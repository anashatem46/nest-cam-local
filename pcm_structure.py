#!/usr/bin/env python3
"""Offline structure test for a corrupted stereo S16_LE capture. Read-only, touches no device.

Question it answers: is the capture consistent with "the serial line, as the receiver saw it,
changes at most about once per 32-bit frame" (one effective bit per frame)?

  python3 pcm_structure.py capture.wav
  python3 pcm_structure.py capture.raw --raw --rate 16000
  python3 pcm_structure.py capture.L --raw --right capture.R --rate 16000

Prints: distinct stereo pairs; which channel is 'clean' (only 0 / -1); the bit pattern of the other
channel's values; which neighbours determine the mixed channel; run lengths of the clean stream in
frames AND milliseconds. Note: a deterministic neighbour mapping is a consistency check only, not
proof of the physical root cause by itself.
"""
import argparse
import array
import sys
import wave
from collections import Counter


def load_s16_mono_or_interleaved(path):
    """Read signed 16-bit little-endian samples from a raw file, ignoring trailing odd bytes."""
    with open(path, "rb") as f:
        raw = f.read()
    data = array.array("h")
    data.frombytes(raw[: (len(raw) // 2) * 2])
    if sys.byteorder == "big":
        data.byteswap()
    return data


def parse_slice(spec, total_frames):
    """Parse START:END frame slice specification."""
    if not spec:
        return 0, total_frames
    s_str, e_str = spec.split(":", 1)
    start = int(s_str) if s_str else 0
    end = int(e_str) if e_str else total_frames
    return max(0, start), min(total_frames, end)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("path")
    ap.add_argument("--raw", action="store_true")
    ap.add_argument("--right", help="optional right-channel raw file for planar S16_LE captures")
    ap.add_argument("--rate", type=int, default=16000)
    ap.add_argument("--slice", help="optional START:END frame slice")
    a = ap.parse_args()

    if a.right and not a.raw:
        ap.error("--right requires --raw")

    if a.raw and a.right:
        L_all = load_s16_mono_or_interleaved(a.path)
        R_all = load_s16_mono_or_interleaved(a.right)
        total = min(len(L_all), len(R_all))
        L = L_all[:total]
        R = R_all[:total]
        rate = a.rate
    elif a.raw:
        with open(a.path, "rb") as f:
            raw = f.read()
        data = array.array("h")
        data.frombytes(raw[: (len(raw) // 4) * 4])
        if sys.byteorder == "big":
            data.byteswap()
        L, R = data[0::2], data[1::2]
        rate = a.rate
    else:
        with wave.open(a.path, "rb") as w:
            assert w.getnchannels() == 2 and w.getsampwidth() == 2, "need 2-channel 16-bit"
            rate = w.getframerate()
            data = array.array("h")
            data.frombytes(w.readframes(w.getnframes()))
        if sys.byteorder == "big":
            data.byteswap()
        L, R = data[0::2], data[1::2]

    start, end = parse_slice(a.slice, len(L))
    L, R = L[start:end], R[start:end]
    N = len(L)
    if N == 0:
        print(f"frames=0 rate={rate} Hz  empty capture")
        return

    pairs = Counter(zip(L, R))
    print(f"frames={N} rate={rate} Hz  distinct stereo pairs={len(pairs)}")
    for (l, r), c in pairs.most_common(8):
        print(f"  L={l:6d} (0x{l & 0xffff:04x})  R={r:6d} (0x{r & 0xffff:04x})  x{c}")

    def clean(ch):
        return set(ch) <= {0, -1}

    # Prefer the channel with fewer distinct values if both are confined to {0, -1}.
    if clean(L) and clean(R):
        cl, mx, name = (L, R, "L") if len(set(L)) <= len(set(R)) else (R, L, "R")
    elif clean(L):
        cl, mx, name = L, R, "L"
    elif clean(R):
        cl, mx, name = R, L, "R"
    else:
        print("neither channel is confined to {0,-1}: the one-bit-per-frame model does not apply")
        return

    print(
        f"clean channel = {name}; other channel values: "
        + ", ".join(f"{v & 0xffff:016b}" for v, _ in Counter(mx).most_common(8))
    )

    cb = [1 if v == -1 else 0 for v in cl]
    if len(pairs) == 1:
        print("constant capture: single stereo pair across all frames (no bit transitions)")
    if N >= 3:
        keys = {
            "prev,cur": lambda n: (cb[n - 1], cb[n]),
            "cur,next": lambda n: (cb[n], cb[n + 1]),
            "cur only": lambda n: (cb[n],),
        }
        for k, f in keys.items():
            table = {}
            for n in range(1, N - 1):
                table.setdefault(f(n), Counter())[mx[n]] += 1
            ok = sum(max(c.values()) for c in table.values())
            print(f"  other channel is a function of ({k}): {ok}/{N-2} frames")
    else:
        print(f"  too few frames (N={N}) for interior neighbour check")

    runs, cur, n0 = [], cb[0], 0
    for i, b in enumerate(cb):
        if b != cur:
            runs.append(i - n0)
            n0, cur = i, b
    runs.append(N - n0)
    h = Counter(runs)
    mean_frames = sum(runs) / len(runs)
    mean_ms = 1000.0 * mean_frames / rate if rate > 0 else 0.0
    print(f"run lengths of clean stream (frames): n={len(runs)} mean={mean_frames:.2f} mean_ms={mean_ms:.3f}")
    print("  histogram: " + ", ".join(f"{k}:{v}" for k, v in sorted(h.items())[:12]))


if __name__ == "__main__":
    main()
