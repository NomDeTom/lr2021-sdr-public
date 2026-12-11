#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Dechirp helpers for within-packet carrier-drift analysis."""
import numpy as np


def chirp(fs, bw, sf, symbol):
    m = 1 << sf
    n = int(round(m * fs / bw))
    t = np.arange(n, dtype=np.float64) / fs
    duration = n / fs
    f0 = -bw / 2 + symbol * bw / m
    rate = bw / duration
    return np.exp(1j * 2 * np.pi * (f0 * t + 0.5 * rate * t * t))


def fine_peak(mag):
    m = len(mag)
    best = int(np.argmax(mag))
    ym = mag[(best - 1) % m]; y0 = mag[best]; yp = mag[(best + 1) % m]
    den = ym - 2 * y0 + yp
    delta = 0.5 * (ym - yp) / den if den else 0.0
    return best + float(np.clip(delta, -0.5, 0.5))


def peaks_at(z, start, count, n, m, ref, pad=8):
    out = []
    for s in range(count):
        a = start + s * n
        if a < 0 or a + n > len(z):
            break
        block = z[a:a + n]
        mag = np.abs(np.fft.fft(block * np.conj(ref), n=pad * n)[:m * pad])
        out.append((fine_peak(mag) / pad) % m)
    return np.array(out)


def track(peaks, m):
    if len(peaks) == 0:
        return np.array([]), 0.0
    first = float(peaks[0])
    anchor = first if first <= m / 2 else first - m
    out, prev = [], anchor
    for p in peaks:
        frac = p - np.floor(p)
        cur = round(prev - frac) + frac
        out.append(cur); prev = cur
    return np.array(out), anchor


def fit(t, y):
    slope, intercept = np.polyfit(t, y, 1)
    return float(slope), float(intercept)
