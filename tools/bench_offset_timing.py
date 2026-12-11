#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Per-sender static carrier offset and symbol-rate error from bench IQ captures.

For each captured burst this dechirps the preamble and the two SFD down-chirps.
An up-chirp tone sits at f = CFO - rate*tau, a down-chirp tone at CFO + rate*tau,
so their mean is the absolute carrier offset and the difference the residual
symbol-timing offset (this cancels the chirp time/frequency degeneracy). The
symbol-rate error comes from the fractional dechirped peak across the preamble
and sync symbols, whose peaks are clean; payload-symbol fractional peaks are
data-dependent and are not used.

Bursts are matched to bench sends.jsonl by a positive transmit latency
(0.4-1.8 s), which excludes unrelated traffic. The receiver LO and sample clock are
the reference, so both offsets carry a common instrument term; compare the
relative values across senders.
"""
import argparse, json
from datetime import datetime
from statistics import median
import numpy as np

import bench_iq_drift as B
from lora_drift import chirp, fine_peak


def ts(s):
    return datetime.fromisoformat(s.replace('Z', '+00:00')).timestamp()


def detect(z, fs):
    blk = int(fs / 1000)
    nb = len(z) // blk
    pw = np.mean(np.abs(z[:nb * blk].reshape(nb, blk)) ** 2, axis=1)
    d = 10 * np.log10(pw + 1e-15)
    idx = np.flatnonzero(d > np.percentile(d, 10) + 10)
    if idx.size == 0:
        return []
    runs = np.split(idx, np.where(np.diff(idx) > 100)[0] + 1)
    out = []
    for r in runs:
        a, b = int(r[0] * blk), int(min(len(z), (r[-1] + 1) * blk))
        if b - a >= 1.4 * fs:
            out.append((a, b))
    return out


def peak(z, s0, n, m, ref, pad, down=False):
    mix = z[s0:s0 + n] * (ref if down else np.conj(ref))
    mag = np.abs(np.fft.fft(mix, n=pad * n)[:m * pad])
    return fine_peak(mag) / pad, float(mag.max())


def align(z, a, fs, bw, sf):
    m = 1 << sf
    n = int(round(m * fs / bw))
    ref = chirp(fs, bw, sf, 0)

    def score(delta, pad=2):
        tot = 0.0
        for k in range(8):
            s0 = a + delta + k * n
            if s0 < 0 or s0 + n > len(z):
                return -1e9
            mag = np.abs(np.fft.fft(z[s0:s0 + n] * np.conj(ref), n=pad * n)[:m * pad])
            tot += mag.max()
        return tot

    ds = np.arange(-n // 2, n // 2, 4)
    v = np.array([score(int(x)) for x in ds])
    i = int(np.argmax(v))
    ds2 = np.arange(ds[i] - 6, ds[i] + 7)
    v2 = np.array([score(int(x)) for x in ds2])
    return int(ds2[int(np.argmax(v2))])


def robust_slope(t, y):
    sel = np.ones(len(y), bool)
    sl = ic = 0.0
    for _ in range(5):
        if sel.sum() < 5:
            break
        sl, ic = np.polyfit(t[sel], y[sel], 1)
        res = y - (sl * t + ic)
        md = np.median(res[sel])
        mad = np.median(np.abs(res[sel] - md))
        new = np.abs(res - md) < 3 * (mad + 1e-9)
        if new.sum() < 5 or np.array_equal(new, sel):
            break
        sel = new
    return sl, mad, sel


def analyse_burst(z, a, b, fs, bw, sf):
    m = 1 << sf
    n = int(round(m * fs / bw))
    bin_hz = bw / m
    ref = chirp(fs, bw, sf, 0)
    s0 = a + align(z, a, fs, bw, sf)

    # Find the two full SFD down-chirps (a down dechirp peaks, an up does not).
    dns = []
    for k in range(min(34, (b - s0) // n)):
        s = s0 + k * n
        if s + n > len(z):
            break
        _, su = peak(z, s, n, m, ref, 4, False)
        pd, sd = peak(z, s, n, m, ref, 4, True)
        if sd > su * 1.5 and sd > 3.0:
            dns.append((k, pd))
    dk = None
    for i in range(len(dns) - 1):
        if dns[i + 1][0] == dns[i][0] + 1:
            dk = dns[i][0]
            break
    if dk is None:
        return None

    def signed(p):
        return p - m if p > m / 2 else p

    up = []
    for k in range(8):
        p, _ = peak(z, s0 + k * n, n, m, ref, 8, False)
        up.append(signed(p))
    dn = [signed(pd) for k, pd in dns if k in (dk, dk + 1)]
    cfo_bins = (median(up) + median(dn)) / 2.0
    tau_samples = (median(dn) - median(up)) / 2.0

    # Preamble + sync are clean up-chirps; the payload fractional peak is not.
    bins, scs = [], []
    for k in range(dk):
        p, s = peak(z, s0 + k * n, n, m, ref, 8, False)
        bins.append(p)
        scs.append(s)
    bins = np.array(bins)
    scs = np.array(scs)
    if len(bins) < 10:
        return None
    keep = scs > 0.5 * np.median(scs)
    bins = bins[keep]
    if len(bins) < 10:
        return None
    frac = bins - np.floor(bins)
    t = (np.arange(len(frac)) * n + n / 2.0) / fs
    sl, mad, sel = robust_slope(t, frac)
    ppm = sl * bin_hz * (2 ** sf) / bw ** 2 * 1e6
    return dict(cfo_hz=cfo_bins * bin_hz, tau_samples=tau_samples,
                ppm=ppm, slope_hz_s=sl * bin_hz, n_sym=len(bins),
                mad=mad, kept=float(sel.mean()), dk=dk, dur=(b - a) / fs)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dir', help='capture dir with times.jsonl')
    ap.add_argument('--sends', required=True, help='bench sends.jsonl')
    ap.add_argument('--fs', type=float, default=250000)
    ap.add_argument('--bw', type=float, default=250000)
    ap.add_argument('--sf', type=int, default=11)
    ap.add_argument('--lat-lo', type=float, default=0.4)
    ap.add_argument('--lat-hi', type=float, default=1.8)
    ap.add_argument('--csv')
    args = ap.parse_args()

    times = [json.loads(l) for l in open(args.dir + '/times.jsonl') if l.strip()]
    sends = []
    for line in open(args.sends):
        if line.strip():
            r = json.loads(line)
            sends.append((ts(r['ts']), r['sender']))
    rows = []
    for t in times:
        try:
            z = B.load(args.dir + '/' + t['file'], 'iq16')
        except FileNotFoundError:
            continue
        t0 = ts(t['start'])
        for a, b in detect(z, args.fs):
            on = t0 + a / args.fs
            cand = [(on - st, s) for st, s in sends if args.lat_lo <= on - st <= args.lat_hi]
            if not cand:
                continue
            lat, snd = min(cand)
            r = analyse_burst(z, a, b, args.fs, args.bw, args.sf)
            if not r:
                continue
            r.update(file=t['file'], sender=snd, latency=round(lat, 3))
            rows.append(r)
            print(f"{t['file']} {snd} lat {lat:.2f} dur {r['dur']:.2f} "
                  f"cfo {r['cfo_hz']:+.0f}Hz tau {r['tau_samples']:+.1f} "
                  f"ppm {r['ppm']:+.2f} n {r['n_sym']} mad {r['mad']:.3f}")

    fc = 869.525e6
    print('\nper-sender (good SFD only for carrier; clean timing rows for ppm):')
    print(f"{'snd':>3} {'nC':>3} {'cfo_Hz':>9} {'carrier_ppm':>11} "
          f"{'nT':>3} {'timing_ppm':>10} {'diff':>6}")
    for snd in sorted(set(r['sender'] for r in rows)):
        c = [r['cfo_hz'] for r in rows if r['sender'] == snd and abs(r['tau_samples']) < 4]
        p = [r['ppm'] for r in rows if r['sender'] == snd
             and r['mad'] < 0.02 and r['kept'] >= 0.55]
        if not c or not p:
            continue
        cm, tm = median(c), median(p)
        print(f"{snd:>3} {len(c):>3} {cm:>+9.0f} {cm / fc * 1e6:>+11.2f} "
              f"{len(p):>3} {tm:>+10.2f} {cm / fc * 1e6 - tm:>+6.2f}")
        if args.csv:
            with open(args.csv, 'a') as f:
                f.write(f"{snd},{len(c)},{cm:.1f},{cm / fc * 1e6:.3f},"
                        f"{len(p)},{tm:.3f},{cm / fc * 1e6 - tm:.3f}\n")


if __name__ == '__main__':
    main()
