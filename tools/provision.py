"""Provision the verified Waveshare layout via USB, without a disk image."""
import argparse
from contextlib import redirect_stderr, redirect_stdout
import hashlib
import os
from pathlib import Path
import re
import struct
import tkinter as tk
from tkinter import ttk
import zlib

import esptool

ROOT = Path(__file__).resolve().parents[1]
OFFSET = 0x10000
MAGIC = b"SPKR_CFG"
RECORD = struct.Struct("<8s33s65s256s")
BACKUP_SHA256 = "f265af15f299399a33dd59ba248efcf009596c9b8919924255760f7caa2b511d"
PARTITION_TABLE_SHA256 = "4811619cacae08ef2e0e71b7220c6033a346ca5da7ca179082408c963ef530b5"


def valid(data: bytes) -> bool:
    return (data.startswith(MAGIC) and
            data[RECORD.size:RECORD.size+4] == struct.pack("<I", zlib.crc32(data[:RECORD.size]))
            and data[RECORD.size+4:] == b"\xff" * (4092 - RECORD.size))


def board_mac(value: str) -> bytes:
    if not re.fullmatch(r"[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}", value):
        raise argparse.ArgumentTypeError("expected six colon-separated hexadecimal octets")
    return bytes.fromhex(value.replace(":", " "))


def provision(port: str, backup: Path, expected_mac: bytes, ssid: bytes, password: bytes) -> None:
    if hashlib.sha256(backup.read_bytes()).hexdigest() != BACKUP_SHA256:
        raise ValueError("backup")
    secret = ROOT / ".env.local"
    if secret.is_symlink():
        raise ValueError("secret path")
    match = re.search(rb"(?m)^OPENAI_API_KEY=(sk-[A-Za-z0-9_-]{25,252})\r?$", secret.read_bytes())
    if not match:
        raise ValueError("secret format")
    data = RECORD.pack(MAGIC, ssid, password, match[1])
    data += struct.pack("<I", zlib.crc32(data))
    expected = data.ljust(4096, b"\xff")
    with esptool.detect_chip(port) as chip:
        try:
            info = chip.get_security_info()
            if (chip.CHIP_NAME != "ESP32-S3" or bytes(chip.read_mac()) != expected_mac
                    or info["flags"] or info["flash_crypt_cnt"]):
                raise ValueError("device")
            esp = chip.run_stub()
            esptool.attach_flash(esp)
            if hashlib.sha256(esp.read_flash(0x8000, 3072)).hexdigest() != PARTITION_TABLE_SHA256:
                raise ValueError("partition table")
            previous = esp.read_flash(OFFSET, 4096)
            if previous != b"\xff" * 4096 and not valid(previous):
                raise ValueError("occupied sector")
            if previous != expected:
                esptool.write_flash(esp, [(OFFSET, expected)])
            if esp.read_flash(OFFSET, 4096) != expected:
                raise OSError("readback")
        finally:
            esptool.reset_chip(chip)


def main() -> int:
    if not esptool.__version__.startswith("5."):
        print("Provisioning requires esptool 5.x in a separate Python environment")
        return 2
    parser = argparse.ArgumentParser()
    parser.add_argument("port")
    parser.add_argument("--backup", required=True, type=Path, help="Verified full backup for this speaker")
    parser.add_argument("--board-mac", required=True, type=board_mac,
                        help="Expected MAC from the previously verified board record (aa:bb:cc:dd:ee:ff)")
    args = parser.parse_args()
    window = tk.Tk()
    window.title("ESP32-S3 • Настройка Wi-Fi 2,4 ГГц")
    window.attributes("-topmost", True)
    status = tk.StringVar(value="Ключ из .env.local и сеть будут сохранены на колонке.")
    fields = []
    success = False

    def paste(field: ttk.Entry) -> None:
        try:
            value = window.clipboard_get()
        except tk.TclError:
            status.set("В буфере обмена нет текста.")
            return
        field.delete(0, tk.END)
        field.insert(0, value.rstrip("\r\n"))

    for i, label in enumerate(["Имя сети", "Пароль"]):
        ttk.Label(window, text=label).grid(row=i, column=0, padx=10)
        field = ttk.Entry(window, width=36, show="*" if i else "")
        fields.append(field)
        field.grid(row=i, column=1, pady=10)
        ttk.Button(window, text="Вставить", command=lambda f=field: paste(f)).grid(row=i, column=2, padx=10)

    def save() -> None:
        nonlocal success
        ssid, password = (field.get().encode() for field in fields)
        if not (1 <= len(ssid) <= 32 and 8 <= len(password) <= 63) or b"\0" in ssid + password:
            status.set("Имя сети от 1 до 32 байт, пароль от 8 до 63 байт.")
            return
        status.set("Записываю и проверяю… Не отключайте USB.")
        window.update_idletasks()
        try:
            with open(os.devnull, "w") as sink, redirect_stdout(sink), redirect_stderr(sink):
                provision(args.port, args.backup, args.board_mac, ssid, password)
        except (Exception, SystemExit) as exc:
            print("Provisioning failed", type(exc).__name__, flush=True)
            status.set("Ошибка проверки или записи. Сообщите агенту.")
            return
        success = True
        print("Settings verified", flush=True)
        window.destroy()

    ttk.Label(window, textvariable=status).grid(row=2, columnspan=3, padx=12)
    ttk.Button(window, text="Сохранить на колонке", command=save).grid(row=3, columnspan=3, pady=14)
    fields[0].focus_set()
    window.mainloop()
    return 0 if success else 1


if __name__ == "__main__":
    raise SystemExit(main())
