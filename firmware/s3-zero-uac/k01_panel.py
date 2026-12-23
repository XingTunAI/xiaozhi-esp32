"""Local K01 mixer. Reading and moving sliders never send a SET_REPORT."""
import argparse
import tkinter as tk
from tkinter import ttk

import hid

from k01_tune import SCENES, tune

LABELS = ("标准会议", "近讲 · 小会议室", "远讲 · 大会议室", "嘈杂 · 稳定底噪")
HINTS = ("沿用 1.24 的会议处理，适合多人轮流发言。", "降低人声增益，保留更多环境细节。",
         "提高人声增益，弱声和混响也可能一起变响。", "加强持续噪声抑制，注意检查轻声和句尾。")


class Panel:
    def __init__(self, root, serial, transport=None):
        self.transport = transport or hid
        self.serial = serial
        self.revision = None
        root.title("星豚 K01 · USB 调音")
        root.resizable(False, False)
        root.configure(bg="#103a2c")
        font = "Microsoft YaHei UI"
        style = ttk.Style(root)
        style.theme_use("clam")
        style.configure(".", font=(font, 10), background="#f6f9f7", foreground="#153929")
        style.configure("TButton", padding=(14, 7))
        style.configure("Apply.TButton", background="#17694c", foreground="white")
        style.map("Apply.TButton", background=[("disabled", "#78998a"), ("active", "#12553e")])
        tk.Label(root, text="K01   /   四麦 USB 声卡", font=(font, 15, "bold"),
                 bg="#103a2c", fg="white", anchor="w", padx=25, pady=17).pack(fill="x")
        box = ttk.Frame(root, padding=(24, 20))
        box.pack(fill="both")
        self.fields = {}
        self.identity = ttk.Label(box, foreground="#32634e")
        self.identity.grid(row=0, column=0, columnspan=2, sticky="w", pady=(0, 18))
        self.upgrade = ttk.Button(box, text="USB 升级", command=lambda: self.open_update(root))
        self.upgrade.grid(row=0, column=2, sticky="e", pady=(0, 18))
        for row, key, title, lo, hi in [(1, "mic", "四麦数字增益", -24, 12),
                                        (2, "speaker", "扬声器衰减", -60, 0)]:
            level, mute = tk.IntVar(), tk.BooleanVar()
            self.fields[key + "_db"], self.fields[key + "_mute"] = level, mute
            ttk.Label(box, text=title).grid(row=row, column=0, sticky="w")
            tk.Scale(box, from_=lo, to=hi, resolution=1, orient="horizontal", length=270,
                     variable=level, label="", bg="#f6f9f7", troughcolor="#c8ded3",
                     activebackground="#17694c", highlightthickness=0, borderwidth=0,
                     font=(font, 10), fg="#153929").grid(row=row, column=1, padx=15, pady=5)
            ttk.Checkbutton(box, variable=mute, text="静音").grid(row=row, column=2)
        ttk.Label(box, text="单位为 dB。0 表示原音量。断电保存需先停止录放。系统音量仍有效。",
                  foreground="#526a5f").grid(row=3, column=0, columnspan=3, sticky="w", pady=(18, 10))
        self.meeting = tk.BooleanVar()
        self.mode = ttk.Checkbutton(box, variable=self.meeting,
                                    text="会议模式 · 降低底噪、增强人声（取消勾选旁路增强）")
        self.mode.grid(row=4, column=0, columnspan=3, sticky="w", pady=(0, 12))
        self.extra = extra = ttk.Frame(box)
        extra.grid(row=5, column=0, columnspan=3, sticky="ew")
        ttk.Label(extra, text="板载场景").grid(row=0, column=0, sticky="w")
        self.scene = ttk.Combobox(extra, values=LABELS, state="readonly", width=21)
        self.scene.grid(row=0, column=1, sticky="w", padx=10)
        self.scene.current(0)
        self.scene.bind("<<ComboboxSelected>>", self.hint)
        self.hint_label = ttk.Label(extra, foreground="#32634e")
        self.hint_label.grid(row=1, column=0, columnspan=3, sticky="w", pady=5)
        self.mode.configure(command=self.hint)
        self.eq = tk.IntVar()
        ttk.Label(extra, text="人声 EQ").grid(row=2, column=0, sticky="w")
        self.eq_slider = tk.Scale(extra, from_=-3, to=3, variable=self.eq, orient="horizontal",
                                  length=205, bg="#f6f9f7", highlightthickness=0)
        self.eq_slider.grid(row=2, column=1, sticky="w", padx=10)
        ttk.Label(extra, text="2 – 3.25 kHz · ±3 dB").grid(row=2, column=2, sticky="w")
        self.trims = [tk.IntVar() for _ in range(4)]
        row = ttk.Frame(extra)
        row.grid(row=3, column=0, columnspan=3, sticky="w", pady=(10, 6))
        for i, var in enumerate(self.trims, 1):
            ttk.Label(row, text=f"MIC {i}").pack(side="left")
            ttk.Spinbox(row, from_=-6, to=6, textvariable=var, width=4, state="readonly",
                        wrap=False).pack(side="left", padx=(5, 12))
        ttk.Label(extra, text="四路微调 ±6 dB，原声也生效。录音 16 kHz × 4    播放 32 kHz × 1",
                  foreground="#526a5f").grid(row=4, column=0, columnspan=3, sticky="w", pady=(0, 10))
        self.extra.grid_remove()
        self.has_scenes = False
        self.status = ttk.Label(box, wraplength=460)
        self.status.grid(row=6, column=0, columnspan=3, sticky="w", pady=(0, 18))
        buttons = ttk.Frame(box)
        buttons.grid(row=7, column=0, columnspan=3, sticky="ew")
        ttk.Button(buttons, text="重新读取", command=self.load).pack(side="left")
        ttk.Button(buttons, text="填入默认值", command=self.reset).pack(side="left", padx=8)
        self.persist = ttk.Button(buttons, text="应用并断电保存", style="Apply.TButton",
                                  command=lambda: self.save(True))
        self.persist.pack(side="right")
        self.apply = ttk.Button(buttons, text="临时应用", command=self.save)
        self.apply.pack(side="right")
        if transport is not None:
            self.upgrade.grid_remove()
        self.load()

    def open_update(self, root):
        try:
            from k01_update_panel import UpdateDialog
            UpdateDialog(root, self.serial, self.load)
        except ImportError:
            self.status.configure(text="升级需要 cryptography 和 hidapi，请使用新版面板启动器。")

    def hint(self, event=None):
        on = self.meeting.get()
        self.scene.configure(state="readonly" if on else "disabled")
        self.eq_slider.configure(state="normal" if on else "disabled")
        self.hint_label.configure(text=HINTS[self.scene.current()] if on else "原声旁路，场景和人声 EQ 暂停。")

    def reset(self):
        if self.has_scenes:
            self.scene.current(0)
            self.eq.set(0)
            self.meeting.set(True)
            for var in self.trims:
                var.set(0)
            self.hint()
        for key in ("mic_db", "speaker_db"):
            self.fields[key].set(0)
        self.status.configure(text="已填入默认增益，保留静音。应用前请检查扬声器音量。")

    def load(self, changes=None, save=False):
        try:
            result = tune(self.transport, self.serial, expected_revision=self.revision if changes else None,
                          save=save, **(changes or {}))
        except (ValueError, OSError) as exc:
            self.status.configure(text=str(exc), foreground="#a13d1f")
            self.apply.state(["disabled"])
            self.persist.state(["disabled"])
            self.upgrade.state(["disabled"])
            return
        self.serial, self.revision = result["serial"], result["revision"]
        if "meeting" in result:
            self.fields["meeting"] = self.meeting
            self.mode.grid()
        else:
            self.fields.pop("meeting", None)
            self.mode.grid_remove()
        for name, var in self.fields.items():
            var.set(result[name])
        self.has_scenes = "scene" in result
        if self.has_scenes:
            self.scene.current(SCENES.index(result["scene"]))
            self.eq.set(result["presence_db"])
            for var, value in zip(self.trims, result["trim_db"]):
                var.set(value)
            self.extra.grid()
            self.hint()
        else:
            self.extra.grid_remove()
        fw = result.get("firmware", "1.12-tune")
        self.identity.configure(text=f"{fw}    ·    {self.serial}    ·    参数版本 {self.revision}")
        self.persist.state(["!disabled" if result.get("storage_ready") else "disabled"])
        self.upgrade.state(["!disabled" if result.get("storage_ready") else "disabled"])
        message = "当前设置与开机值一致。" if result.get("saved") else "当前设置未断电保存。"
        if "storage_ready" not in result:
            message = "此版本只支持临时调音。"
        elif not result["storage_ready"]:
            message = "参数存储不可用，当前只支持临时调音。"
        self.status.configure(text=message, foreground="#17694c")
        self.apply.state(["!disabled"])

    def save(self, save=False):
        if self.serial and self.revision is not None:
            changes = {name: var.get() for name, var in self.fields.items()}
            if self.has_scenes:
                changes.update(trim_db=[v.get() for v in self.trims], presence_db=self.eq.get())
                if self.meeting.get():
                    changes["scene"] = SCENES[self.scene.current()]
            self.load(changes, save=save)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial")
    root = tk.Tk()
    Panel(root, parser.parse_args().serial)
    root.mainloop()
