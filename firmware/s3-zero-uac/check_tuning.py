"""Local single-device acoustic check. Explicit --play, no PCM files, restore startup trims."""
import argparse
import time

import hid
import numpy as np
import sounddevice as sd

from check_duplex import endpoint
from k01_status import query
from k01_tune import tune

DEFAULT = dict(mic_db=0, speaker_db=0, mic_mute=False, speaker_mute=False)


def check(serial):
    mic = endpoint("XingTunAI 4-Mic Array", "input", 4)
    speaker = endpoint("XingTunAI K01 Speaker", "output", 1)
    info = query(hid, serial)
    initial = tune(hid, serial)
    if info["playing"] or info["capturing"] or any(initial[k] != v for k, v in DEFAULT.items()):
        raise RuntimeError("Start idle with neutral HID gains and mutes off")
    parts, faults = [], []
    phase = 0
    t = np.arange(12800) / 32000
    envelope = np.minimum(1, np.minimum(t, .4 - t) / .025)
    tone = np.rint(1640 * envelope * np.sin(2 * np.pi * 1190 * t)).astype("int16")

    def capture(buf, n, timing, status):
        if status:
            faults.append(str(status))
        if len(parts) < 600:
            parts.append(buf.copy())

    def play(buf, n, timing, status):
        nonlocal phase
        if status:
            faults.append(str(status))
        buf.fill(0)
        count = min(n, len(tone) - phase)
        buf[:count, 0] = tone[phase:phase + count]
        phase += count

    def measure(name, **changes):
        nonlocal phase
        settings = tune(hid, serial, **(DEFAULT | changes))
        time.sleep(.18)
        start = len(parts)
        phase = 0
        with sd.OutputStream(device=speaker, channels=1, samplerate=32000, dtype="int16",
                             blocksize=640, callback=play):
            time.sleep(.55)
        time.sleep(.12)
        data = np.concatenate(parts[start:]).astype(float)
        if len(data) < 8000 or phase != len(tone):
            raise RuntimeError("Short stream")
        if changes.get("mic_mute") and np.any(data):
            raise RuntimeError("Nonzero samples with microphone muted")
        win = np.hanning(1600)
        ref = win * np.exp(-2j * np.pi * 1190 * np.arange(1600) / 16000)
        levels = np.array([np.abs(ref @ data[i:i+1600]) for i in range(0, len(data)-1599, 320)])
        db = 20 * np.log10(np.maximum(1e-7, np.percentile(levels, 75, axis=0) / (16384 * win.sum())))
        print(name, "revision", settings["revision"], "1190 Hz dBFS", db.round(1))
        return db

    try:
        with sd.InputStream(device=mic, channels=4, samplerate=16000, dtype="int16",
                            blocksize=320, callback=capture):
            time.sleep(.2)
            if not query(hid, serial)["capturing"]:
                raise RuntimeError("Input not active on the selected K01")
            base = measure("reference")
            boost = measure("mic +6", mic_db=6) - base
            atten = measure("speaker -6", speaker_db=-6) - base
            silent = measure("speaker mute", speaker_mute=True) - base
            measure("mic mute", mic_mute=True)
    finally:
        restored = tune(hid, serial, **DEFAULT)
        print("Restored", restored)
    print("mic change", boost.round(1), "speaker change", atten.round(1), "mute change", silent.round(1))
    if faults or np.any(abs(boost - 6) > 2) or np.any(abs(atten + 6) > 2) or np.any(silent > -12):
        raise RuntimeError(f"Acoustic result not confirmed, stream warnings {faults[:4]}")
    print("PASS: all four channels, playback trim and both mutes")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", required=True)
    parser.add_argument("--play", action="store_true", required=True)
    check(parser.parse_args().serial)
