# Decoder and analysis tools

This fork carries a LoRa decoder change and three analysis tools. The decoder
is in `third_party/lr2021-re/tools/lora_decode.py`; the tools are
`tools/grlora_file_decode.py`, `tools/bench_iq_drift.py` and
`tools/bench_offset_timing.py`.

## Decoder changes

- **Sync word.** `decode(..., sync_word=0x12)` takes a LoRa network id byte.
  The symbols are `[(w >> 4) << 3, (w & 0xF) << 3]`, so Meshtastic `0x2B` maps
  to `[16, 88]`. The CLI takes `--sync`. The default stays `0x12` so MeshCore
  use is unchanged.
- **Coarse sync.** For sync words other than `0x12`, one preamble dechirp gives
  the timing and carrier offset, and the search is a fine sweep one step either
  side instead of the exhaustive 2N-phase walk. A failed `0x2B` sync returns in
  about 0.4-0.5 s on a 2.2 s BW125 capture. The `0x12` path keeps the
  exhaustive sweep so the MeshCore decoder tests stay bit-exact.
- **CFO tracking.** `decode(..., cfo_track=True)` / `--cfo-track` is an opt-in
  decision-directed tracker: each symbol is dechirped with the running carrier
  offset, the fractional residual of the peak updates it (alpha 0.15), and the
  integer value is remapped. It is off by default.
- **Physical detail.** `decode(..., return_phy=True)` returns
  `grid_start_chips`, `data_start_chips`, `up_symbols` and `raw_symbols`, which
  the analysis tools use to place payload symbols exactly. The payload starts
  `up_symbols + 2.25` symbols after the grid; the 0.25 is the SFD offset.

## `lora_decode.py`

```sh
python3 third_party/lr2021-re/tools/lora_decode.py cap.bin 250000 11 250000 \
  --sync 0x2B --cfo-track
```

The arguments are the IQ8 file, sample rate, spreading factor and bandwidth.
`--sync` and `--cfo-track` are optional. The decoder prints the header, CRC,
length and physical fields. Use `decode_continuous.py` for a long file: it
scans the stream in windows and emits packets as they complete. It accepts
`sf`, `bw`, `window_s` and `stride_s`.

## `grlora_file_decode.py`

Wraps gr-lora_sdr. Run it with a Python environment that provides GNU Radio and
gr-lora_sdr. Input is an IQ8 (int8 I,Q) or IQ16 (CS16 LE) file, converted to
complex64 and fed to gr-lora_sdr's LoRa RX chain at the file's own sample rate,
which must be an integer multiple of the bandwidth. It prints each `RX` frame
and the frame count.

Options: `--fmt`, `--fs`, `--sf`, `--bw`, `--sync` (default `0x2B`), `--cr`
(1 = 4/5), `--center`, `--start`, `--duration`, `--no-crc`, `--ldro 0|1|2`,
`--hard`, `--impl-head` and `--pay-len`.

```sh
python3 tools/grlora_file_decode.py cap.wav --fmt iq16 --fs 500000 --sf 11 \
  --bw 250000 --sync 0x2B --cr 1 --start 2.15 --duration 2.05
```

## `bench_iq_drift.py`

Matches the power bursts in a capture to a bench `sends.jsonl` by capture-start
UTC, dechirps the preamble and payload, and reports the per-symbol fractional
peak slope (Hz/ms) and the start-to-end change (Hz). The dechirp is a
zero-padded FFT with a fractional peak interpolation; the slope is the trend
over the preamble and payload.

The send log has one JSON object per line with `ts` (or `t`), `sender` and
`size` (or `len`), and optional `seq`.

```sh
python3 tools/bench_iq_drift.py cap.bin --fmt iq16 --fs 250000 --bw 250000 \
  --sf 11 --start 2026-12-08T09:23:36Z --sends sends.jsonl
```

## `bench_offset_timing.py`

Reports the per-sender static carrier offset and symbol-rate error from bench
captures. For each matched burst it dechirps the preamble up-chirps and the two
SFD down-chirps: an up-chirp tone sits at `CFO - rate*tau`, a down-chirp at
`CFO + rate*tau`, so their mean is the absolute carrier offset and their
difference the residual timing offset. This cancels the chirp time/frequency
degeneracy. The symbol-rate error is the robust slope of the fractional
dechirped peak over the preamble and sync symbols; payload symbols are not used
because their fractional peak is data-dependent. Bursts are matched to sends by
a positive transmit latency of 0.4-1.8 s, which excludes unrelated traffic.

```sh
python3 tools/bench_offset_timing.py capture_dir --sends sends.jsonl
```

The capture directory needs a `times.jsonl` with one line per file
(`{"file": "...", "start": "<ISO UTC>"}`). Output is one line per burst and a
per-sender summary (`cfo_Hz`, `carrier_ppm`, `timing_ppm`, `carrier - timing`).
The receiver LO and sample clock are the reference, so both offsets carry a
common instrument term; compare the relative values across senders.

## What decodes today

- **LoRa header.** A BW62.5 capture of a LoRa preamble can produce a valid
  header (payload length, CRC flag, coding rate and header checksum) even when
  the payload does not reach the CRC block. That is a payload-handoff or
  encoding question for the sender, not a capture-format problem.
- **Bench frame.** `lora_decode` with the right sync word returns a header and
  raw symbols; the symbol decisions match an independent dechirp closely. The
  offset and timing tables come from these captures.
- **Per-symbol payload residual.** The residual of the dechirped payload peak
  against the known symbols was not below the acceptance gate on the captures
  tried. Treat the payload residual as experimental.

No capture data is included in the repository. If you add an example, remove
decrypted Meshtastic payloads: they can contain node names and positions.
