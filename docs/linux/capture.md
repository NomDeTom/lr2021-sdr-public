# Capture and timing

`tools/spi_capture.c` is the reference capture tool for the LR2021 on a Linux
SPI host. It drives the `spidev` backend directly, reads the RX FIFO in a paced
loop, streams IQ to a file or TCP, and records FIFO drops and gain steps. The
build target is `lr2021_spi_capture`.

With no options it uses the verified operating point from [Receive gain](#receive-gain):
`--mode fixed --route source2 --bw 62500 --gain 10 --hz 16000000 --chunk 512`,
with the level servo and flag reads off. `--control` and `--flags` turn them
back on; `--mode level`, `--route raw0b` and `--gain 0` (AGC) select the older
settings.

`lr2021_spi_capture --help` prints every option the parser accepts, with its
argument and default, grouped as below.

## Host requirements

- `spidev` on the radio bus and chip select, and a board preset that names the
  BUSY and RESET `gpiochip` lines.
- 16 MHz SPI (the LR2021 datasheet limit, tCP >= 61.5 ns).
- For paced capture, SCHED_FIFO (`--fifo`) needs whatever permission the host
  requires. On the tested host it works only from the root cgroup, so the
  wrapper enters that cgroup before `exec`.
- CPU pinning (`--cpu`), real-time priority (`--nice -20`, `--fifo`) and
  `--mlock` keep the reader off the page-fault and scheduler paths. The writer
  runs on another core (`--writer-cpu`, default `(cpu+1) % ncpu`).

## Routes

| Route | Packet type / route bytes | Format | Rate |
| --- | --- | --- | --- |
| `source2` | `FF 00 00 00 00 0A 00 00 00 00 01` | int16 IQ | 4x LoRa bandwidth, fixed (the `0x0290` rate field is ignored) |
| `source1` | `code, rate BE32, 09, 00,00,00,00, 01` | int8 IQ | `8 MHz / divider(code)` |
| `raw0b` | type `0x0B`, `FF, rate BE32, 08, ...` | int8 IQ | programmable, nominally 4x bandwidth |
| `source0` | input code 17, 576k preset | int8 IQ | 576 ksps |

- **source2** is the bench route. Rates: BW62.5 -> 250 ksps IQ16 (1 MB/s),
  BW125 -> 500 ksps (2 MB/s), BW250 -> 1 Msps (4 MB/s). `--bw HZ` sets the
  LoRa bandwidth (default 62500) and source2 runs at 4x that; `--route-rate`
  is written into the rate field but source2 ignores it.
- **source1** presets via `--input-code` (alias `--code`): `0x1A` 500 kHz,
  `0x12` 666,667, `0x21` 800 kHz, `0x19` 1 MHz. The default `0xFF` selects
  no preset; the rate is derived from the code when `--route-rate` is omitted.
- **raw0b** is the hidden raw DMA tap; it is IQ8 at 4x bandwidth and comes
  before the chip's image rejection, so the mirror is real.

`--fifo-base ADDR` and `--fifo-size BYTES` are the FIFO mapping written to
`0xF30028` and `0xF30030` and read back (defaults `0x804400` and `0x3E8`).
`--capacity BYTES` is the FIFO capacity the pacing loop expects (default
1024). The chip mapping is written only while `--capacity` is at its default,
so a different capacity leaves the chip's current mapping alone.

Measured on the tested host, source2 BW62.5 is drop-free (0.011-0.021 % short)
with 55 dB image rejection. Source2 BW125 is near-gapless but clips a strong
packet opening at gain 10. Source2 BW250 is SPI-capped: the host keeps only
50-60 % of the samples and the FIFO stays at capacity. Source1 IQ8 and raw0b
IQ8 carry 1 MB/s and 2 MB/s respectively; both show the real mirror
(6-8 dB and 4-8 dB image rejection).

![source2 BW125 spectrogram](images/source2-bw125-spectrogram.png)

## SPI clock

`--hz` sets the setup clock and `--fast-hz` the large-read clock. Use **16 MHz**
(`--hz 16000000 --fast-hz 0`), the datasheet limit. 22 and 31.25 MHz measured
the same at 1 MB/s but are out of spec and are not used.

## Pacing modes

`--mode` selects how much is read per pass:

| Mode | Behaviour |
| --- | --- |
| `level` | Read the FIFO level every pass (baseline; the level read dominates) |
| `fixed` | Read a fixed `--chunk` and pace it to the nominal rate (bench mode; the default) |
| `predict` | Read the level every `--level-every` passes and estimate the rest |

In `fixed`, the pace is exactly one chunk of production time,
`chunk * 1e6 / rate_bytes` microseconds. The first saved read and the startup
drain are rounded down to whole IQ pairs, because an odd count swaps I and Q.
Do not use a faster pace: a read larger than the FIFO level returns stale or
extra bytes from the chip, which inserts a two-byte I/Q slip and repeated or
short samples. Exact pacing removes it. The level servo that nudges the pace
is off by default (`--no-control`); `--control` turns it on. `--pace-us`
overrides the pace. `--resync-ms MS` sets the level read interval (default
200) and, with the servo on, how often the pace is nudged. `--drain PASSES`
reads that many full chunks un-paced at startup before the fixed loop begins
(default 0).

## Drops and stalls

- `--track-drops N` checks the FIFO flags every N passes; `--drop-log PATH`
  sets the JSONL file (defaults to `<save>.drops.jsonl`).
- `--flags` enables a separate periodic `0x011B` read every `--flag-ms` ms
  (default 10); the default `--no-flags` leaves that read off.
  `--level-trace` prints `LV t=... level=N` at each resync.
- A **confirmed drop** is a `0x011B` loss bit with the FIFO level at capacity.
  The `0x011B` bits also rise on internal periodic events while the FIFO is
  not full; those are counted as **status flag events**, not drops.
- On a confirmed drop the tool estimates the missing pairs
  (`elapsed x rate - output pairs`), inserts that many **zero pairs** into the
  stream so the output sample index keeps tracking wall time, and logs the gap.
- `--stall-us N` (default 2000) logs a pass longer than N microseconds as a
  stall record even without an overflow.

Drop log records are one JSON object per line:

```json
{"t_us":314914938,"sample":78720068,"lost":8665,"zero_filled":1,"level":1028,"flags":28}
{"t_us":316000000,"sample":78730000,"lost":0,"stall_us":11226}
```

`sample` is the **output** sample index where the gap starts (after any earlier
zero-fill); `lost` is the number of estimated pairs inserted. A stall record
has `lost: 0` and `stall_us`.

## Gain and RF

- `--gain STEP` sets a manual gain step. `--gain-every N` reads the gain
  (`0xF30154`: step, manual, gain value, RSSI) every N passes and appends to
  `--gain-log`.
- `--rfsw "5:6:2,6:4,8:6"` sets the chip's DIO switch lines. The table is
  specific to the NiceRF LoRa2021 22 dBm module; receive is verified by
  reception and transmit has not been tested.
- `--tcxo`, `--path`, `--freq` (default 869,525,000) and `--calib` are also
  available.
- `--dio` / `--dio-state` drive DIO5..DIO8 as plain outputs.
- `--dio-force DIO:LEVEL` drives one DIO5..DIO11 static HIGH or LOW as a plain
  output over the reference switch table; this is the receive-state sweep.
- `--irq-dio N` and `--irq-mask M` configure DIO N as the chip IRQ (function
  IRQ, pull down; DIO5 pull up) with the given mask (default
  `RX_DONE | PREAMBLE_DETECTED`) for the host-side IRQ-pin check. The tool
  itself still polls. `--irq-clear-ms MS` re-arms the IRQ every MS (default
  0 = never).

### Receive gain

`--gain STEP` sets the LR2021 receive gain. Step 0 enables the chip AGC;
1..13 are fixed steps. The tool parses the option at `tools/spi_capture.c:465`
and stores it in `lr2021_iq_rx.gain_step` at `tools/spi_capture.c:521`.
`src/lr2021_iq_dev.c:136` sends SetRxGain (`0x021A`) with that step. The
readback path in `src/lr2021_iq.c:22-28` reads `0xF30154`, `0xF3012C` and
`0xF301A8` for step, gain and RSSI. The samples are the chip's raw int8/int16
values; there is no digital scaling in the capture path.

The 2026-12-08 rxrep run (1 Msps ci8) and rfsw run (250 ksps ci16) both used
fixed gain 10. Measured on the delivered files: rxrep-ref1 has 1.0001 % of
8-bit samples at the rails inside a burst (0.1760 % over the whole file),
rfsw-ref2 0.0000 % and rfsw-fd11 0.0025 %. The rxrep captures were also
over-read: the log records `pace_us=50` for a 2 MB/s stream and the FIFO
stayed at 1028, so their 1 Msps data is not a clean operating point.

Gain steps against the bench sends, 2026-12-09:

| Run | Mode | Gain | Burst | Clip in burst | Dechirp |
| --- | --- | ---: | --- | ---: | --- |
| rxrep-ref1, 2026-12-08 | 1 Msps ci8 | 10 | no clean SFD | 1.0001 % | poor; over-read |
| rfsw-ref2, 2026-12-08 | 250 ksps ci16 | 10 | MeshCore 62.5 kHz SF8 | 0.0000 % | clean |
| rfsw-fd11, 2026-12-08 | 250 ksps ci16 | 10 | 250 kHz | 0.0025 % | clean |
| B 22 dBm, 2026-12-09 | source2, 250 ksps ci16 | 10 | LONG_FAST 250 kHz SF11 | 0.0000 % | peak/mean 286 |
| B 21 dBm, 2026-12-09 | source2, 250 ksps ci16 | 10 | LONG_FAST 250 kHz SF11 | 0.0000 % | peak/mean 296-319 |
| P1 19 dBm, 2026-12-09 | source2, 250 ksps ci16 | 10 | LONG_FAST 250 kHz SF11 | 0.0003 % | peak/mean 244 |
| P1 19 dBm, 2026-12-09 | source2, 250 ksps ci16 | 8 | LONG_FAST 250 kHz SF11 | 0.0000 % | peak/mean 277 |
| P1 19 dBm, 2026-12-09 | source2, 250 ksps ci16 | 6 | LONG_FAST 250 kHz SF11 | 0.0000 % | peak/mean 268 |
| P1 22 dBm, 2026-12-09 | 1 Msps ci8 | 10, 13 | no SFD | 0.0035 % | poor; over-read |
| general traffic | source2, 250 ksps ci16 | 0 (AGC) | mixed | 0.2 % | pumping; reject |


Chosen setting: source2, BW62.5, 250 ksps IQ16, fixed gain 10, 16 MHz SPI,
exact fixed pace with no level control. This is the highest gain verified on a
clean bench packet: P1 at 19 dBm also stayed clean at gain 10, 8 and 6. The 1 Msps raw0b path is not a clean operating point: with
exact pacing it still over-reads and the P1 22 dBm packet has no SFD (dechirp
prominence 8), while source2 at 250 ksps gives a clean LONG_FAST packet and
covers the full 250 kHz channel. ci16 at 1 Msps is not possible at 4 MB/s.
Gain 13 did not clip on general traffic but was not verified on a strong bench
packet, so it is not selected. AGC (gain 0) pumped and reached 0.2 % clipping.

## File formats

`--save FILE.wav` writes a self-describing RIFF/WAVE file; `--save FILE.bin`
keeps the raw stream. The WAV layout is described in the
[overview](README.md#capture-file-format). In short:

- Two channels, I left and Q right.
- `source2` is PCM16; `source1`, `raw0b` and `source0` are PCM8 unsigned
  (`int8 + 128`), lossless; readers subtract 128.
- The exact rate is in the `sigm` chunk when the `fmt` rate is rounded.
- `auxi` carries the start time and centre frequency.
- `sigm` carries the SigMF metadata, including the switch table and the drop
  annotations.
- Past 4 GiB the file is RF64 with a `ds64` chunk.

The `sigm` datatype is `ci16_le` for 16-bit and `cu8` for 8-bit. Plain WAV
readers treat a file with segments as continuous; the `captures[]` list in
`sigm` gives the true segment starts.

## Streaming

With `--save PATH` the stream passes through a fixed ring drained by a writer
thread on another core, so length is bounded by disk, not RAM.

| Option | Effect |
| --- | --- |
| `--seconds S` | Capture length; `0` runs until SIGINT/SIGTERM; fractional values allowed |
| `--ring-mb N` | Ring size (default 16) |
| `--writer-cpu N` | Writer thread CPU (default `(cpu+1) % ncpu`) |
| `--flush-mb N` | `sync_file_range` + `fadvise(DONTNEED)` every N MiB |
| `--odirect` | Open the file `O_DIRECT` with a 4096-aligned ring and writes |
| `--tcp-listen PORT` | Listen on PORT, accept one client and stream the ring over TCP (no file) |

The tool prints a `STREAM` line with `ring_mb`, `cap`, `highwater`, `pushed`,
`written`, `zero_pairs`, `overflow` and `err`. If the writer cannot keep up,
it prints `RING_OVERFLOW at sample N` and stops; it never drops silently.

## Logging

Every 60 s the tool prints:

```
MINUTE t_s=60 max_gap_us=131 max_pass_us=830 passes=117188 level_max=716
```

`max_gap_us` is the largest gap between passes, `max_pass_us` the longest pass
(where a block-layer stall shows), and `level_max` the FIFO high-water mark.

## Quiet mode

Long captures run in quiet mode so maintenance I/O does not land in the
capture: stop `cron` and the maintenance timers, keep the SPI/DMA IRQ on the
reader's core and the SD/USB IRQs off it, and use the O_DIRECT writer with
`--mlock`. `linux/long_capture.sh` wraps this: it stops and restores the
timers in an `EXIT`/`INT`/`TERM` trap, runs the capture with a zero-filling
drop log, and leaves the files under `${CAPTURE_DIR:-$HOME/captures}/NAME/`.

```sh
linux/long_capture.sh plain 600     # one 10 min run
linux/long_capture.sh plain 3600    # one continuous block
```

Override `TIMERS`, `IRQ_LIST` and `READER_CPU` for a different host.

## Sample drops

Drops are not eliminated. Each confirmed overflow is logged in the
`.drops.jsonl` sidecar and zero-filled, so the output sample index keeps
tracking wall time. Read the sidecar when exact sample timing matters.

1. **Startup drop.** In the first millisecond the FIFO can be full while the
   capture primes. This is expected; one record at the start (a few hundred
   pairs) is normal.
2. **Read-thread histograms.** The per-pass timing histograms are fixed-size
   reservoirs; they must not be reallocated on the read thread, because a
   large copy stalls the reader and overflows the FIFO.
3. **Host system activity.** SSH logins, `cron`, maintenance timers, network
   manager events and `systemd` reloads stall the reader. The wrapper stops
   cron and the timers and moves the IRQs, but cannot remove all host activity.
   Run timing-critical captures with no new logins for their duration.
4. **Overflow with `lost: 0`.** The `0x011B` overflow bit can be set when the
   elapsed-time estimate finds no gap (the reader had caught up). The record is
   written with `lost: 0` and no zeros are inserted; it is an overflow flag,
   not a measured gap.

The zero-fill estimate is `elapsed x rate - output pairs`. It over-inserts by
about 0.005 % because it includes the cumulative read deficit and the nominal
rate offset. For every gap, `sample + lost = t x rate`: the sample index and
wall time agree after the fill.

## Chunked grids

A chunked capture runs `--seconds 11` in each 12 s slot (more than 90 %
coverage) and writes one file per slot. `bench_iq_drift.py` and
`bench_offset_timing.py` match the slot files to a bench `sends.jsonl` by
capture-start UTC.

## Reference commands

```sh
# source2 BW62.5, 6 s, the bench route
lr2021_spi_capture --mode fixed --route source2 --bw 62500 --gain 10 \
  --hz 16000000 --fast-hz 0 --chunk 512 --seconds 6 --no-flags --no-control \
  --resync-ms 200 --cpu 2 --nice -20 --fifo 50 --rfsw "5:6:2,6:4,8:6" \
  --save cap.wav

# source1 500 kHz, IQ8
lr2021_spi_capture --mode fixed --route source1 --code 0x1A --bw 250000 \
  --gain 10 --hz 16000000 --chunk 512 --seconds 6 --no-flags --no-control \
  --save s1.wav

# continuous streaming with a zero-filling drop log
lr2021_spi_capture --mode fixed --route source2 --bw 62500 --gain 10 \
  --hz 16000000 --chunk 512 --seconds 0 --odirect --mlock --no-flags \
  --no-control --resync-ms 200 --cpu 2 --nice -20 --fifo 50 \
  --rfsw "5:6:2,6:4,8:6" --track-drops 100 --drop-log cap.drops.jsonl \
  --save cap.wav
```

![source2 and raw0b spectrograms](images/source2-vs-raw0b-spectrogram.png)
