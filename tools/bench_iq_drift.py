#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Match captured LoRa bursts to bench sends and measure per-symbol drift.

The bench run folder has sends.jsonl (ts, sender, size). Given one 6 s IQ16
capture and its UTC start, this finds the power bursts, matches each to a send
by time, and reports the dechirped carrier slope (Hz/ms) and start-to-end change.
Decoding is best effort; drift is measured on the preamble and payload symbols.
"""
import argparse, json
from datetime import datetime, timezone
import numpy as np

from lora_drift import chirp, peaks_at, track, fit


def ts(s):
    return datetime.fromisoformat(s.replace('Z', '+00:00')).timestamp()


def load(path, fmt):
    if fmt == 'iq8':
        b = np.fromfile(path, dtype=np.int8)
        return (b[0::2].astype(np.float32) + 1j * b[1::2].astype(np.float32)) / 128.0
    b = np.fromfile(path, dtype='<i2')
    return (b[0::2].astype(np.float32) + 1j * b[1::2].astype(np.float32)) / 32768.0


def bursts(z, fs, min_s=0.05):
    block = max(1, int(fs / 1000))
    nb = len(z) // block
    pw = np.mean(np.abs(z[:nb * block].reshape(nb, block)) ** 2, axis=1)
    noise = np.percentile(pw, 10)
    top = pw.max()
    thr = (noise + top) / 2
    idx = np.flatnonzero(pw > thr)
    runs = np.split(idx, np.where(np.diff(idx) > 50)[0] + 1)
    out = []
    for r in runs:
        if len(r) > 4:
            a, b = int(r[0] * block), int((r[-1] + 1) * block)
            if (b - a) / fs >= min_s:
                out.append((a, b))
    return out, noise


def measure(z, fs, g, bw, sf, count=240):
    m = 1 << sf
    n = int(round(m * fs / bw))
    ref = chirp(fs, bw, sf, 0)
    count = min(count, (len(z) - g) // n)
    peaks = peaks_at(z, g, count, n, m, ref)
    tracked, _ = track(peaks, m)
    t = ((np.arange(len(peaks)) * n) + n / 2.0) / fs + g / fs
    if len(tracked) < 2:
        return None
    slope, _ = fit(t, tracked * (bw / m))
    return dict(slope_hz_per_ms=slope / 1000.0,
                change_hz=float((tracked[-1] - tracked[0]) * (bw / m)),
                bin_hz=bw / m, symbols=int(len(tracked)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('bin')
    ap.add_argument('--fmt', choices=('iq8', 'iq16'), default='iq16')
    ap.add_argument('--fs', type=float, default=250000)
    ap.add_argument('--bw', type=float, default=250000)
    ap.add_argument('--sf', type=int, default=11)
    ap.add_argument('--start', required=True, help='capture start, ISO UTC')
    ap.add_argument('--sends', required=True, help='bench sends.jsonl')
    ap.add_argument('--max-offset', type=float, default=2.0)
    args = ap.parse_args()

    z = load(args.bin, args.fmt)
    t0 = ts(args.start)
    regions, noise = bursts(z, args.fs)
    sends = []
    for line in open(args.sends):
        line = line.strip()
        if not line:
            continue
        r = json.loads(line)
        sends.append((ts(r.get('ts') or r.get('t')), r.get('sender', '?'),
                      r.get('size', r.get('len', '?')), r.get('seq')))
    print(f'{args.bin}: {len(regions)} bursts; {len(sends)} sends; noise {noise:.3g}')
    for a, b in regions:
        bt = t0 + a / args.fs
        best = None
        for st, sender, size, seq in sends:
            dt = bt - st
            if best is None or abs(dt) < abs(best[0]):
                best = (dt, sender, size, seq)
        if best is None or abs(best[0]) > args.max_offset:
            continue
        dt, sender, size, seq = best
        # packet start: first power rise in the burst
        r = measure(z, args.fs, a, args.bw, args.sf)
        if r:
            print(f'  burst {bt:.3f}s dur {(b-a)/args.fs:.3f} -> {sender} size {size} seq {seq} '
                  f'dt {dt:+.3f}s slope {r["slope_hz_per_ms"]:+.3f} Hz/ms change {r["change_hz"]:+.0f} Hz '
                  f'({r["symbols"]} syms)')
        else:
            print(f'  burst {bt:.3f}s -> {sender} size {size} dt {dt:+.3f}s (no drift)')


if __name__ == '__main__':
    main()
