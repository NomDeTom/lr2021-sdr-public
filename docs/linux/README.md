# LR2021 on a Linux SPI host

New to this host? Start with the [quickstart](quickstart.md).

This fork adds a native Linux backend for the LR2021. It talks to the radio
over the kernel `spidev` driver and drives BUSY and RESET through `gpiochip`
lines, so no USB bridge or PC SDR front end is needed. The capture path uses a
real-time reader, CPU pinning, `mlockall` and a separate writer thread. It is
not specific to a particular SoC or word size.

The Luckfox Lyra (RK3506B, armv7l) is the host this port has been tested on.
The same code should run on another Linux `spidev` host with a suitable board
preset; see [Other hosts](#other-hosts).

## What the host needs

- `spidev` on the radio bus and chip select (`/dev/spidevX.Y`), with the SPI
  controller at **16 MHz** (the LR2021 datasheet limit, tCP >= 61.5 ns).
- Two `gpiochip` lines: BUSY as an input and RESET as an output. The line
  numbers are board-specific; the tested map is below.
- A 3.3 V supply and a 50 ohm antenna on the sub-GHz port.
- For paced capture: permission to use SCHED_FIFO, a free CPU for the reader,
  and `mlockall` for the ring. On the tested host SCHED_FIFO needs the root
  cgroup.

## Tested hardware: Luckfox Lyra

The tested radio is a **NiceRF LoRa2021 22 dBm module** (LR2021, crystal, no
TCXO). The host is a Luckfox Lyra Zero W running Armbian.

- SPI0 is `/dev/spidev0.0`; RESET is `gpiochip0` line 14 and BUSY is
  `gpiochip0` line 17. The board preset is selected with `lyra=1`.
- The SPI controller needs runtime power management held on:
  `echo on > /sys/bus/platform/devices/ff120000.spi/power/control`.
  Autosuspend otherwise stalls the FIFO.
- Real-time scheduling works only from the root cgroup:
  `echo $$ > /sys/fs/cgroup/cgroup.procs` before `exec`.
- 16 MHz SPI is in spec. 22 and 31.25 MHz measured the same at 1 MB/s but are
  out of spec and are not used for bench captures.

## Wiring

The header numbers are the 40-pin header; the `gpiochip` lines are Linux
offsets.

| Signal | Header | GPIO | gpiochip line | Backend use |
| --- | ---: | --- | --- | --- |
| SPI0 MOSI | 19 | GPIO0_A6 | gpiochip0 6 | kernel SPI |
| SPI0 MISO | 21 | GPIO0_A7 | gpiochip0 7 | kernel SPI |
| SPI0 CLK | 23 | GPIO0_B0 | gpiochip0 8 | kernel SPI |
| CS0 | 24 | GPIO0_B2 | gpiochip0 10 | `/dev/spidev0.0` |
| radio CS | 40 | GPIO0_C2 | gpiochip0 18 | HAT GPIO CS; not used by spidev0.0 |
| BUSY | 38 | GPIO0_C1 | gpiochip0 17 | input |
| RESET | 12 | GPIO0_B6 | gpiochip0 14 | output |
| IRQ | 36 | GPIO1_D1 | gpiochip1 25 | optional; conflicts with the display backlight |
| TXEN | 33 | GPIO1_C2 | gpiochip1 18 | module-dependent; not driven |
| RXEN | 32 | GPIO1_D2 | gpiochip1 26 | module-dependent; not driven |

Use the 3.3 V and GND pins on the same header; check the board schematic for
the exact power pins. The backend uses the kernel chip select on header 24.
If the radio is wired to the HAT's GPIO chip select on header 40, either move
the chip select to header 24 or add a `cs-gpios` overlay; `spidev0.0` cannot
drive header 40 as its chip select. The IRQ line is not required because the
host polls, and header 36 is also the display backlight in the MUI layout.

## Raspberry Pi example

This is an example wiring from a Raspberry Pi LoRa HAT, taken from the pin
choices in meshtasticd's Pi files (the MeshAdv Mini E22-900M22S, and the
RAK6421 and Waveshare HATs). **No Raspberry Pi has run this backend yet.**

| Signal | Header | BCM | Backend use |
| --- | ---: | ---: | --- |
| SPI0 MOSI | 19 | 10 | kernel SPI |
| SPI0 MISO | 21 | 9 | kernel SPI |
| SPI0 SCLK | 23 | 11 | kernel SPI |
| SPI0 CE0 | 24 | 8 | `/dev/spidev0.0` |
| BUSY | 38 | 20 | input |
| RESET | 18 | 24 | output |
| IRQ | 36 | 16 | optional; the host polls |

The HATs do not agree on every pin: the RAK6421 uses RESET BCM 16 and BUSY
BCM 24, and the Waveshare HAT uses RESET BCM 18 and BUSY BCM 20. Use the
values from your HAT's meshtasticd config. Enable SPI with `dtparam=spi=on`
in `/boot/firmware/config.txt`.

The header GPIOs are on `gpiochip0` on a Pi 4, and on a Pi 5 with Raspberry
Pi OS kernel 6.6.47 or newer; the kernel and the Raspberry Pi GPIO usage
white paper move the RP1 header lines there from `gpiochip4` and keep the
system GPIOs at `gpiochip10` and above. A Pi 5 with an older kernel exposes
them on `gpiochip4`. Check with `gpioinfo` before running.

With the MeshAdv Mini wiring, the ready-to-use device string is:

```bash
lr2021_bridge_local -d 'spidev=/dev/spidev0.0,gpiochip=gpiochip0,reset=24,busy=20,spi_hz=16000000,tcxo=off'
```

`tcxo=off` matches the Lyra preset; set `tcxo=` to the module's TCXO
voltage if it has one. `linux/run.sh` takes the same choice as a board name,
and prints the map it will use:

```bash
BOARD=pi linux/run.sh dry-run
```

`BOARD=lyra` remains the default; `DEVICE=` still overrides either preset.

## Build

```sh
# on the target Linux host
linux/build.sh --native --test

# on an x86_64 host with an armhf toolchain
linux/build.sh --cross
```

`linux/build.sh` uses `cmake`, `gcc` and `libgpiod-dev`, and does not need
root. It writes to `build-linux/` and produces:

- `lr2021_bridge_local`: the bridge server on the local radio.
- `lr2021_tcp`: the rtl_tcp-compatible server.
- `lr2021_spi_capture`: the capture and timing tool.
- `lr2021_capture_session`: a thin capture CLI over the shared session.

Pass `CMAKE=...` or `BUILD=...` to override the tools. The cross build uses
`${CROSS_COMPILE:-arm-linux-gnueabihf-}gcc` and targets armv7 hard-float.

## Run

```sh
linux/run.sh check      # print the map and check spidev0.0/gpioinfo
linux/run.sh dry-run    # print the command without opening hardware
linux/run.sh serve      # TCP bridge on 0.0.0.0:51021
linux/run.sh capture    # bridge on loopback plus a local Python capture
```

The systemd unit installs the bridge as a service:

```sh
install -m755 build-linux/lr2021_bridge_local /usr/local/bin/
install -m644 linux/lr2021-bridge.service /etc/systemd/system/
systemctl daemon-reload
systemctl enable --now lr2021-bridge.service
```

The unit runs as the dedicated `lr2021` account in the `gpio` group; adjust
those names if the image uses different ones.

To capture from another machine over a USB network gadget, run the bridge on
the Linux host and point the Python client at it:

```sh
python3 tools/lr2021_lora.py capture tcp:HOST:51021 \
  --freq 910525000 --bandwidth 125 --seconds 60 --out captures/linux
```

`--bandwidth 125` is source 2 at 500 ksps IQ16. Use `--bandwidth 250` for
1 Msps IQ16, or the raw IQ8 tap:

```sh
python3 tools/lr2021_lora.py capture tcp:HOST:51021 \
  --freq 910525000 --route raw0b --bandwidth 250 --rate 1000000 \
  --seconds 60 --out captures/linux-iq8
```

For a serial gadget, serve the tty instead of TCP:

```sh
lr2021_bridge_local -d lyra=1 --serial /dev/ttyGS0
# on the other host
python3 tools/lr2021_lora.py capture /dev/ttyACM0 --bandwidth 125 ...
```

## Capture

The full tool reference is in [Capture and timing](capture.md). A typical
source2 capture at 250 ksps:

```sh
lr2021_spi_capture --mode fixed --route source2 --bw 62500 --gain 10 \
  --hz 16000000 --chunk 512 --seconds 6 --no-flags --no-control \
  --resync-ms 200 --cpu 2 --nice -20 --fifo 50 --rfsw "5:6:2,6:4,8:6" \
  --save cap.wav
```

Start with 250 ksps IQ16 (BW 62.5 kHz) and 500 ksps IQ16 (BW 125 kHz). 1 Msps
IQ8 on the `raw0b` route is the other realistic target. At 1 Msps IQ16
(4 MB/s), the tested host cannot keep up and the FIFO stays at capacity; use
the IQ8 route or a faster host. `--rfsw` is module-specific: the table above
is for the NiceRF LoRa2021 22 dBm module. Receive is verified by reception;
transmit has not been tested. A different module needs its own switch table.

## Capture file format

`--save FILE.wav` writes a RIFF/WAVE PCM file with two channels (I left,
Q right), and switches to RF64 past 4 GiB. `--save FILE.bin` keeps the raw
stream.

- **Sample formats.** `source2` is int16 IQ (WAV PCM16). `source1`, `raw0b`
  and `source0` are int8 IQ stored as WAV 8-bit unsigned (`value + 128`), which
  is lossless and what SDR tools expect; readers subtract 128.
- **Rate.** The `fmt` rate is an integer in Hz. A non-integer rate (for
  example 8 MHz / 12) is rounded there, and the exact rate is in the `sigm`
  chunk (`core:sample_rate` as a float). Readers prefer `sigm`.
- **Header layout.** The `data` payload starts on a 4096-byte boundary after a
  reserved `JUNK` chunk, so `--odirect` works. The file is upgraded in place to
  RF64 (`ds64`) at close when needed.
- **`auxi` chunk.** Start time (SYSTEMTIME, UTC) and centre frequency, using
  the SDR#/SDRuno/SDR Console/SDR++ convention.
- **`sigm` chunk.** The full SigMF JSON: `core:datatype`, `core:sample_rate`,
  `core:frequency`, `core:datetime`, `core:hw`, and the `lr2021:` extension
  fields (route, bandwidth, gain step, switch table, SPI clock, chunk size,
  tool commit). FIFO drops are `annotations` with label `drop`. A capture with
  gaps of unknown length starts a new `captures[]` segment at each gap; a
  plain WAV reader sees such a file as continuous.

## Reading captures

The Python client writes the usual `iq.bin`, `frames.jsonl` and
`summary.json`. For WAV/RF64 captures, use any SigMF-aware or WAV reader, or
the pure-JavaScript readers in `tools/iq-readers.js`:

```js
const IQ = require('./tools/iq-readers.js');
const r = IQ.parseWav(fs.readFileSync('cap.wav').buffer);
// r.fmt, r.fs, r.centerHz, r.iq, r.drops, r.segments, r.meta
```

The readers undo the 8-bit `+128` offset, read `auxi` and `sigm`, and expose
the drop and segment lists. A zero-filled drop keeps the sample clock aligned:
for each gap, `sample + lost = t x rate`. Read the `.drops.jsonl` sidecar when
exact sample timing matters.

No sample capture is shipped with the repository. If you keep one, document
its format, sample rate, centre frequency and contents. Decrypted Meshtastic
packets can contain node names and positions: remove that payload or replace
it with synthetic data before publishing a capture.

## Other hosts

The capture path should work on a Raspberry Pi or another `spidev` host, with
these changes:

- Enable SPI (on a Pi, `dtparam=spi=on` in `/boot/firmware/config.txt`).
- `gpiochip` numbering depends on the kernel and board; on a Pi 5 the GPIOs
  are behind RP1. Read `gpioinfo` and set the BUSY/RESET lines accordingly.
- About 15.6 MHz is the practical SPI clock on a Pi 4; stay at or below
  16 MHz.
- The `bcm2835` driver switches to DMA for longer transfers, so re-check the
  pacing with `--track-drops`. Record to a USB SSD rather than the SD card
  where possible.

This has not been tested.

## RF switch and IRQ

The switch table `rfsw=5:6:2,6:4,8:6` drives DIO5 (sub-GHz antenna path
select, sleep pull 2), DIO6 (TX enable / high-power PA select) and DIO8 (front
end power enable) on the NiceRF LoRa2021 22 dBm module. Without it the receive
path is dead. The datasheet does not document these functions; the mapping is
empirical and receive-only. The module IRQ is DIO9 (header pin 15), which
reaches header 36 on the tested host. Configure it with `--irq-dio 9`; the
tool still polls, and the check is that the line shows edges while traffic is
present.

## Tools

| Path | Role |
| --- | --- |
| `include/lyra_pins.h`, `src/host/host_lyra.c` | tested board pin map and defaults |
| `src/host/host.c`, `host_internal.h`, `host_server.c`, `host_spidev.c` | host wiring and spidev backend |
| `tools/lr2021_bridge_local.c` | bridge server on the local radio |
| `tools/spi_capture.c` | capture and timing tool |
| `tools/capture_session.c` | thin capture CLI |
| `tools/bench_iq_drift.py`, `tools/bench_offset_timing.py` | carrier drift and offset analysis |
| `tools/grlora_file_decode.py`, `third_party/lr2021-re/tools/lora_decode.py` | LoRa decoders |
| `tools/iq-readers.js` | WAV/SigMF readers for the browser and node |
| `linux/build.sh`, `linux/run.sh`, `linux/long_capture.sh` | build, run and quiet capture |

See [Capture and timing](capture.md) and [Decoder and analysis tools](decode.md)
for the reference pages.
