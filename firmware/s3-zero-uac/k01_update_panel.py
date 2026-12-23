"""Local Windows USB upgrade dialog. The panel passes a previously identified serial."""
from queue import Empty, Queue
from threading import Thread
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

import hid

from k01_package import verify, version
from k01_update import get_package, update


class UpdateDialog:
    def __init__(self, root, serial, refresh):
        self.serial, self.refresh = serial, refresh
        self.events = Queue()
        self.busy = False
        self.win = tk.Toplevel(root)
        self.win.title("星豚 K01 · USB 在线升级")
        self.win.transient(root)
        self.win.grab_set()
        self.win.protocol("WM_DELETE_WINDOW", self.close)
        box = ttk.Frame(self.win, padding=22)
        box.pack(fill="both", expand=True)
        ttk.Label(box, text=f"S3-Zero + K01    ·    {serial}").pack(anchor="w")
        ttk.Label(box, text="选择签名升级包或粘贴 HTTPS 下载地址").pack(anchor="w", pady=(18, 6))
        row = ttk.Frame(box)
        row.pack(fill="x")
        self.entry = ttk.Entry(row, width=48)
        self.entry.pack(side="left", expand=True, fill="x")
        self.browse = ttk.Button(row, text="选择文件", command=self.choose)
        self.browse.pack(side="right", padx=(6, 0))
        self.status = ttk.Label(box, text="请先保存调音参数并停止录放。升级过程中保持 USB 连接。",
                                wraplength=480)
        self.status.pack(anchor="w", pady=16)
        self.button = ttk.Button(box, text="检查升级包", command=self.start, style="Apply.TButton")
        self.button.pack(anchor="e")

    def choose(self):
        path = filedialog.askopenfilename(parent=self.win, filetypes=[("K01 签名升级包", "*.k01")])
        if path:
            self.entry.delete(0, "end")
            self.entry.insert(0, path)

    def close(self):
        if not self.busy:
            self.win.destroy()
            self.refresh()

    def start(self):
        source = self.entry.get().strip()
        if not source or self.busy:
            return
        self.busy = True
        for widget in (self.entry, self.browse, self.button):
            widget.state(["disabled"])
        self.status.configure(text="正在读取并验证升级包…")
        self.work(source, None)
        self.win.after(100, self.poll)

    def work(self, source, package):
        def run():
            try:
                data = package if package is not None else get_package(source)
                update(hid, self.serial, data, apply=package is not None,
                       progress=lambda text: self.events.put(("progress", text)))
                self.events.put(("ready" if package is None else "done", data))
            except Exception as exc:
                self.events.put(("error", str(exc)))
        Thread(target=run, daemon=True).start()

    def poll(self):
        while True:
            try:
                event, value = self.events.get_nowait()
            except Empty:
                self.win.after(100, self.poll)
                return
            if event == "progress":
                self.status.configure(text=value)
                continue
            if event == "ready":
                release, _ = verify(value)
                if messagebox.askyesno("确认升级", f"设备 {self.serial} 将升级到 {version(release)}。"
                                      "声卡会重启，未保存的调音将丢失。确认继续吗？",
                                      parent=self.win, default="no"):
                    self.work(None, value)
                    continue
                self.status.configure(text="已取消，未写入设备。")
            if event == "error":
                self.status.configure(text=value)
            self.busy = False
            for widget in (self.entry, self.browse, self.button):
                widget.state(["!disabled"])
            return
