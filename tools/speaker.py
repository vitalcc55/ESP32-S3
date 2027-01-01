"""Local speaker maintenance. Python 3.13+ with TLS-PSK support."""
import argparse
from collections.abc import Iterator
from contextlib import contextmanager
from dataclasses import dataclass, fields
import hashlib
import json
from pathlib import Path
import select
import socket
import ssl
import struct
import sys
import time
from typing import BinaryIO

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "firmware/build-realtime/speaker_diagnostics.bin"
SERVICE = b"speaker-ota-v1"
PORT = 3232
PENDING, VALID, ABORTED = 1, 2, 4


def discovery() -> str:
    # Windows may choose the VPN for a global broadcast. Bind each interface.
    interfaces = set(socket.gethostbyname_ex(socket.gethostname())[2]) | {""}
    sockets: list[socket.socket] = []
    try:
        for local in interfaces:
            udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                udp.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
                udp.bind((local, 0))
            except OSError:
                udp.close()
                continue
            sockets.append(udp)
        for _ in range(3):
            for udp in sockets:
                try:
                    udp.sendto(SERVICE, ("255.255.255.255", PORT))
                except OSError:
                    continue
            if not sockets:
                break
            until = time.monotonic() + 1
            while time.monotonic() < until:
                for udp in select.select(sockets, [], [], max(0, until-time.monotonic()))[0]:
                    data, (host, port) = udp.recvfrom(128)
                    if data == SERVICE and port == PORT:
                        return host
    finally:
        for udp in sockets:
            udp.close()
    raise ConnectionError("Speaker not discovered. Check the LAN or use --host.")


def context() -> ssl.SSLContext:
    if not getattr(ssl, "HAS_PSK", False):
        raise RuntimeError("Python 3.13+ with TLS-PSK is required")
    key = (ROOT / ".speaker-ota.key").read_bytes()
    if len(key) != 32:
        raise ValueError("Invalid speaker key")
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.minimum_version = ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    # Mutual authentication uses the device-specific PSK, without X.509.
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    ctx.set_ciphers("PSK-AES128-GCM-SHA256")
    ctx.set_psk_client_callback(lambda hint: (SERVICE.decode(), key))
    return ctx


def line(stream: BinaryIO) -> str:
    data = stream.readline(1024)
    if not data.endswith(b"\n"):
        raise ConnectionError("Incomplete response")
    return data.decode().rstrip()


@dataclass(frozen=True)
class UpdateStatus:
    slot: str
    state: int
    image: str
    boot: int
    audio_ready: bool
    mode: str

    @classmethod
    def from_report(cls, report: dict) -> "UpdateStatus":
        evidence = {}
        for field in fields(cls):
            value = report.get(field.name)
            if type(value) is not field.type:  # JSON booleans are not integer evidence.
                raise ValueError(f"Missing or invalid OTA status field: {field.name}")
            evidence[field.name] = value
        status = cls(**evidence)
        if status.slot not in ("ota_0", "ota_1"):
            raise ValueError("Unexpected OTA slot")
        if len(status.image) != 64 or any(c not in "0123456789abcdef" for c in status.image):
            raise ValueError("Invalid OTA image identifier")
        return status


class Speaker:
    def __init__(self, host: str | None):
        self.ctx = context()
        self.address = host
        self.fixed = bool(host)

    @contextmanager
    def connect(self, request: bytes) -> Iterator[tuple[ssl.SSLSocket, BinaryIO]]:
        if not self.address:
            self.address = discovery()
        try:
            with socket.create_connection((self.address, PORT), timeout=4) as raw:
                with self.ctx.wrap_socket(raw) as sock, sock.makefile("rb") as stream:
                    sock.sendall(request)
                    yield sock, stream
        except OSError:
            if not self.fixed:
                self.address = None
            raise

    def status(self) -> dict:
        with self.connect(b"S") as (_, stream):
            report = json.loads(line(stream))
            if not isinstance(report, dict):
                raise ValueError("Expected a speaker status object")
            return report

    def logs(self, follow: bool) -> None:
        boot, cursor = None, 0
        while True:
            try:
                # Replay one row so a reboot is visible even at equal sequence numbers.
                with self.connect(b"L" + struct.pack("!I", max(0, cursor - 1))) as (_, stream):
                    while (row := line(stream)) != "OK":
                        generation, number, event = row.split(" ", 2)
                        if generation != boot:
                            if boot is not None:
                                print("Speaker rebooted", file=sys.stderr)
                                boot, cursor = generation, 0
                                break  # Fetch the new generation from its first retained event.
                            boot, cursor = generation, 0
                        seq = int(number)
                        if seq == cursor:
                            continue
                        if seq != cursor + 1:
                            print(f"Log gap: {seq-cursor-1} events", file=sys.stderr)
                        print(event, flush=True)
                        cursor = seq
            except OSError:
                if not follow:
                    raise
                print("Reconnecting...", file=sys.stderr)
            if not follow:
                return
            time.sleep(2)

    def update(self, path: Path, test_rollback: bool) -> None:
        app = path.read_bytes()
        digest = app[-32:]
        if not (4096 <= len(app) <= 0x3F0000 and app[0] == 0xE9 and app[12:14] == b"\x09\x00"
                and app[23] == 1 and app[80:112].rstrip(b"\0") == b"speaker_diagnostics"
                and SERVICE in app and hashlib.sha256(app[:-32]).digest() == digest):
            raise ValueError("Expected a complete OTA-capable ESP32-S3 speaker app")
        old = UpdateStatus.from_report(self.status())
        if old.state != VALID or old.mode != "idle" or not old.audio_ready:
            raise RuntimeError("Speaker is busy or unhealthy")
        target = {"ota_0": "ota_1", "ota_1": "ota_0"}[old.slot]
        print(f"{old.slot} -> {target}, {len(app)} bytes", flush=True)
        with self.connect(b"U" + struct.pack("!I", len(app)) + digest) as (sock, stream):
            if line(stream) != "READY":
                raise RuntimeError("Upload not admitted")
            sock.settimeout(180)
            try:
                sock.sendall(app)
                if line(stream) != "REBOOT":
                    raise RuntimeError("Image rejected")
                print("Verified on flash. Waiting for trial boot...", flush=True)
            except OSError:
                if not self.fixed:
                    self.address = None
                print("Upload connection lost. Checking for trial boot...", flush=True)
        deadline = time.monotonic() + 110
        seen_trial = False
        while time.monotonic() < deadline:
            time.sleep(2)
            try:
                report = self.status()
                current = UpdateStatus.from_report(report)
                if current.boot == old.boot:
                    continue
                if current.slot == old.slot:
                    if (test_rollback and seen_trial and current.image == old.image and
                            current.state == VALID and type(report.get("other_state")) is int and
                            report["other_state"] == ABORTED):
                        if not current.audio_ready:
                            continue
                        print("Rollback verified", report)
                        return
                    raise RuntimeError("New app did not stay active")
                if current.slot != target or current.image != digest.hex():
                    raise RuntimeError("Unexpected running image")
                if current.state == PENDING:
                    if not seen_trial:
                        print("PENDING_VERIFY", report, flush=True)
                    seen_trial = True
                    if test_rollback or not current.audio_ready or time.monotonic() >= deadline:
                        continue
                    with self.connect(b"C" + digest) as (_, stream):
                        result = line(stream)
                        if result == "NOT_READY":
                            continue  # Recheck the trial and health before retrying confirmation.
                        if result != "OK":
                            raise RuntimeError("Trial confirmation refused")
                elif current.state == VALID and not test_rollback and seen_trial and current.audio_ready:
                    print("Update verified", report)
                    return
            except OSError:
                continue
        raise TimeoutError("Update outcome unknown. Check status before retrying.")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", help="Override automatic LAN discovery")
    commands = parser.add_subparsers(dest="action", required=True)
    commands.add_parser("status")
    commands.add_parser("logs").add_argument("--follow", action="store_true")
    update = commands.add_parser("update")
    update.add_argument("image", nargs="?", type=Path, default=APP)
    update.add_argument("--test-rollback", action="store_true",
                        help="Install the app but withhold confirmation to test bootloader rollback")
    args = parser.parse_args()
    speaker = Speaker(args.host)
    if args.action == "status":
        print(json.dumps(speaker.status(), indent=2))
    elif args.action == "logs":
        speaker.logs(args.follow)
    else:
        speaker.update(args.image, args.test_rollback)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError) as error:
        sys.exit(f"Speaker: {error}")
