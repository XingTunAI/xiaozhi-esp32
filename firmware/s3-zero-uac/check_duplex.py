"""Local Windows test: play two quiet tones, look for both on each K01 microphone."""
import argparse
import time

import numpy as np
import sounddevice as sd


def endpoint(name, direction, channels):
    matches = [i for i, d in enumerate(sd.query_devices())
               if name in d["name"] and d["max_" + direction + "_channels"] == channels
               and sd.query_hostapis(d["hostapi"])["name"] == "Windows WDM-KS"]
    if len(matches) != 1:
        raise RuntimeError(f"Expected one {name} {direction} endpoint, got {matches}")
    return matches[0]


def peaks(samples):
    # 100 ms periodic windows, 10 Hz bins. Compare each tone with nearby bins
    # and the same bin during the other tone. Never write microphone data to disk.
    win = np.hanning(1600)[:, None]
    spectra = np.array([abs(np.fft.rfft(samples[i:i+1600] * win, axis=0))
                        for i in range(0, len(samples)-1599, 400)])
    levels = 20 * np.log10(np.maximum(spectra / (win.sum() * 16384), 1e-7))
    found = []
    for freq in (730, 1190):
        j = freq // 10
        track = levels[:, j, :]
        center = int(np.argmax(np.mean(track, axis=1)))
        span = slice(max(0, center-2), center+3)
        level = np.median(track[span], axis=0)
        floor = np.median(levels[span, j-10:j+11], axis=(0, 1))
        baseline = np.percentile(track, 20, axis=0)
        margin = level - np.maximum(floor, baseline)
        print(freq, "Hz at", round(center * .025, 3), "s, dBFS", level.round(1),
              "contrast dB", margin.round(1))
        found.append((center, bool(np.all(margin > 10))))
    return all(x[1] for x in found) and 8 < found[1][0] - found[0][0] < 32


def check():
    mic = endpoint("XingTunAI 4-Mic Array", "input", 4)
    speaker = endpoint("XingTunAI K01 Speaker", "output", 1)
    data = []
    faults = []
    t = np.arange(11200) / 32000
    env = np.minimum(1, np.minimum(t, .35-t) / .025)
    # -26 dBFS peak, plus the DAC's fixed attenuation.
    def tone(hz):
        return np.round(1640 * env * np.sin(2*np.pi*hz*t)).astype("int16")
    wave = np.concatenate([np.zeros(6400, "int16"), tone(730), np.zeros(4800, "int16"),
                           tone(1190), np.zeros(9600, "int16")])
    pos = 0

    def rx(buf, count, timing, status):
        if status:
            faults.append(str(status))
        if len(data) < 200:
            data.append(buf.copy())

    def tx(buf, count, timing, status):
        nonlocal pos
        if status:
            faults.append(str(status))
        size = min(count, len(wave) - pos)
        buf.fill(0)
        buf[:size, 0] = wave[pos:pos+size]
        pos += size

    with sd.InputStream(device=mic, channels=4, samplerate=16000,
                        dtype="int16", blocksize=320, callback=rx):
        time.sleep(.3)
        with sd.OutputStream(device=speaker, channels=1, samplerate=32000,
                             dtype="int16", blocksize=640, callback=tx):
            time.sleep(1.7)
        time.sleep(.35)
    x = np.concatenate(data)
    print("Played", pos, "frames. Captured", x.shape, "peak", np.max(abs(x.astype(float)), axis=0))
    print("Stream warnings", faults[:6])
    if len(x) < 32000 or pos != len(wave) or not peaks(x) or faults:
        raise SystemExit("Duplex check not confirmed")
    print("PASS: both tones detected on all four inputs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--play", action="store_true", help="emit sound and capture locally for about 2.4s")
    if parser.parse_args().play:
        check()
    else:
        for i, d in enumerate(sd.query_devices()):
            if "XingTunAI" in d["name"]:
                print(i, sd.query_hostapis(d["hostapi"])["name"], d["name"],
                      d["max_input_channels"], d["max_output_channels"], d["default_samplerate"])
