"""Windows ABBA speech check. No recording is stored. Use a 32 kHz mono test sentence."""
import argparse
import time
import wave

import hid
import numpy as np
import sounddevice as sd

from check_duplex import endpoint
from k01_status import query
from k01_tune import tune


def level(x):
    return 10 * np.log10(np.maximum(1e-10, x / 32768**2))


def measure(mic, speaker, signal, serial):
    parts, errors = [], []
    pos = 0

    def rx(data, n, timing, status):
        if status or n != 320:
            errors.append(str(status))
        if len(parts) < 800:
            parts.append(data.copy())

    def tx(data, n, timing, status):
        nonlocal pos
        if status:
            errors.append(str(status))
        count = min(n, len(signal) - pos)
        data.fill(0)
        data[:count, 0] = signal[pos:pos + count]
        pos += count

    with sd.InputStream(device=mic, channels=4, samplerate=16000, dtype="int16",
                        blocksize=320, callback=rx):
        time.sleep(1.85)
        if not query(hid, serial)["capturing"]:
            raise RuntimeError("Wrong device")
        start = len(parts)
        with sd.OutputStream(device=speaker, channels=1, samplerate=32000, dtype="int16",
                             blocksize=640, callback=tx):
            time.sleep(len(signal) / 32000 + .55)
        time.sleep(.15)
    x = np.concatenate(parts).astype(float).reshape(-1, 320, 4)
    if (errors or pos != len(signal) or start < 80 or len(x) < start + len(signal)//640 + 15
            or np.any(np.all(x[10:] == 0, axis=(1, 2)))):
        raise RuntimeError(f"Short or interrupted stream {errors[:3]}")
    energy = (x ** 2).mean(axis=1)
    bg = level(np.median(energy[start - 55:start - 5], axis=0))
    # Align to the source envelope using all microphones, not an individual loud frame.
    ref = np.sqrt((signal.astype(float).reshape(-1, 640)**2).mean(axis=1))
    offsets = range(start, start + 16)
    corr = [np.corrcoef(ref, np.sqrt(energy[i:i+len(ref)].mean(axis=1)))[0, 1] for i in offsets]
    i = offsets[np.argmax(corr)]
    active = level(np.median(energy[i:i+len(ref)][ref > np.percentile(ref, 60)], axis=0))
    print("blocks", len(x), "offset_ms", (i-start)*20, "corr", round(max(corr), 2),
          "peak", level((x*x).max(axis=(0, 1))).round(1), "clip", int((abs(x) >= 32767).sum()))
    print("background", bg.round(1), "speech", active.round(1), "contrast", (active-bg).round(1))
    return np.array([bg, active, active - bg])


def check(serial, filename):
    with wave.open(filename, "rb") as wav:
        if wav.getparams()[:3] != (1, 2, 32000):
            raise ValueError("Expected 32 kHz mono s16")
        signal = np.frombuffer(wav.readframes(4*32000), "<i2").astype(float)
    signal = signal[:len(signal)//640*640]
    if len(signal) < 64000 or abs(signal).max() < 1:
        raise ValueError("Expected at least two seconds of test speech")
    signal = np.rint(signal * (2200 / abs(signal).max())).astype("int16")
    mic = endpoint("XingTunAI 4-Mic Array", "input", 4)
    speaker = endpoint("XingTunAI K01 Speaker", "output", 1)
    info = query(hid, serial)
    init = tune(hid, serial)
    if (info["capturing"] or info["playing"] or "meeting" not in init
            or init["mic_mute"] or init["speaker_mute"] or init["mic_db"] or init["speaker_db"]):
        raise RuntimeError("Expected idle K01, neutral trims and unmuted channels")
    results = []
    state = init
    try:
        for enabled in (False, True, True, False):
            state = tune(hid, serial, meeting=enabled, expected_revision=state["revision"])
            print("meeting" if enabled else "raw")
            results.append(measure(mic, speaker, signal, serial))
    finally:
        tune(hid, serial, meeting=init["meeting"], expected_revision=state["revision"])
    delta = (results[1]+results[2]-results[0]-results[3])/2
    print("Change (dB) for background, speech and contrast by mic", delta.round(1))
    print("Mean", delta.mean(axis=1).round(1))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", required=True)
    parser.add_argument("--play", required=True, metavar="WAV")
    args = parser.parse_args()
    check(args.serial, args.play)
