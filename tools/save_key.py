"""Save an existing OpenAI project key locally, without logging or sending it."""

from pathlib import Path
import re
import subprocess
import tkinter as tk
from tkinter import ttk

TARGET = Path(__file__).resolve().parents[1] / ".env.local"


def ignored() -> bool:
    return subprocess.run(
        ["git", "check-ignore", "-q", "--", TARGET.name], cwd=TARGET.parent
    ).returncode == 0


def main() -> None:
    root = tk.Tk()
    root.title("ESP32-S3-Speaker · Сохранение ключа")
    root.resizable(False, False)
    root.attributes("-topmost", True)
    panel = ttk.Frame(root, padding=20)
    panel.grid()
    ttk.Label(panel, text="OPENAI_API_KEY", font=("Segoe UI", 12, "bold")).grid(
        columnspan=3, sticky="w")
    ttk.Label(panel, text=str(TARGET)).grid(columnspan=3, sticky="w", pady=(4, 12))
    entry = ttk.Entry(panel, show="*", width=58, exportselection=False)
    entry.grid(columnspan=3, sticky="ew")
    status = ttk.Label(panel, text="Файл хранится на этом ПК в открытом виде. В Git не попадёт.")
    status.grid(columnspan=3, sticky="w", pady=12)

    def paste() -> None:
        try:
            text = root.clipboard_get().strip()
        except tk.TclError:
            status.configure(text="Не удалось прочитать текст. Скопируйте ключ ещё раз.")
            return
        entry.delete(0, tk.END)
        entry.insert(0, text)
        status.configure(text="Проверьте источник ключа и нажмите «Сохранить».")

    def save() -> None:
        key = entry.get().strip()
        if not re.fullmatch(r"sk-[A-Za-z0-9_-]{25,}", key):
            status.configure(text="Нужен только ключ OpenAI, без кавычек и имени переменной.")
            return
        try:
            if not ignored():
                status.configure(text="Git не игнорирует файл. Сохранение остановлено.")
                return
            with TARGET.open("x", encoding="utf-8", newline="\n") as out:
                out.write(f"OPENAI_API_KEY={key}\n")
        except FileExistsError:
            status.configure(text="Файл уже существует. Перезапись отключена.")
            return
        except OSError:
            status.configure(text="Не удалось записать файл. Проверьте доступ к папке.")
            return
        entry.delete(0, tk.END)
        root.destroy()

    ttk.Button(panel, text="Вставить из буфера", command=paste).grid(row=4, column=0, sticky="w")
    ttk.Button(panel, text="Отмена", command=root.destroy).grid(row=4, column=1, padx=10)
    ttk.Button(panel, text="Сохранить", command=save).grid(row=4, column=2, sticky="e")
    root.update_idletasks()
    root.geometry(f"+{(root.winfo_screenwidth()-root.winfo_width())//2}"
                  f"+{(root.winfo_screenheight()-root.winfo_height())//2}")
    entry.focus_set()
    root.mainloop()


if __name__ == "__main__":
    main()
