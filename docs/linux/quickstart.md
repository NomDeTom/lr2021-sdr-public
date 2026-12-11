# Linux quickstart

[Guides](../README.md) / [Linux SPI host](README.md) / Quickstart

Get one capture from an LR2021 on a Linux SPI host. The full reference is in
[Capture and timing](capture.md).

## What you need

- A Luckfox Lyra Zero W (tested) or a Raspberry Pi (untested), running Linux
  with SPI enabled. On a Pi, add `dtparam=spi=on` to
  `/boot/firmware/config.txt`.
- An LR2021 module, such as the NiceRF LoRa2021 22 dBm, wired to the host as in
  the [Lyra map](README.md#tested-hardware-luckfox-lyra) or the
  [Pi example](README.md#raspberry-pi-example). Check the board schematic for
  the 3.3 V and GND pins, and fit a 50 ohm antenna on the sub-GHz port.

## Build

On the Linux host:

```sh
linux/build.sh --native --test
```

On an x86_64 host with an armhf toolchain:

```sh
linux/build.sh --cross
```

Both write the tools to `build-linux/`.

## Check the wiring

```sh
linux/run.sh dry-run
linux/run.sh check
```

`dry-run` prints the board map and the command it would run; `check` also
tests for `/dev/spidev0.0` and prints the GPIO lines. For a Raspberry Pi use
`BOARD=pi`:

```sh
BOARD=pi linux/run.sh dry-run
BOARD=pi linux/run.sh check
```

The Pi preset assumes the MeshAdv Mini wiring; adjust `DEVICE=` for your HAT.

## First capture

From the repository root, with the NiceRF LoRa2021 switch table:

```sh
build-linux/lr2021_spi_capture --seconds 6 \
  --rfsw "5:6:2,6:4,8:6" --save cap.wav
```

That is 6 s of source2 at BW 62.5 kHz: 250 ksps int16 IQ, about 1 MB/s, in a
WAV/SigMF file. The defaults are fixed pacing, source2, BW 62.5 kHz, gain 10,
16 MHz SPI and 512-byte chunks, with flag reads and the level servo off. The
default length is 3 s. A different module needs its own switch table in place
of this one; on a module that needs none, the bare command is
`build-linux/lr2021_spi_capture --seconds 6 --save cap.wav`.

`lr2021_spi_capture --help` lists every option with its default.

For the bridge and the Python client:

```sh
linux/run.sh capture
```

`linux/run.sh serve` starts the TCP bridge on port 51021 for the SoapySDR
module and other host clients; see [Use the LR2021 as an SDR](../host-sdr.md).
For rtl_tcp clients (SDR++, SDR#, gqrx), run `lr2021_tcp` instead; see
[rtl_tcp server](../rtl-tcp.md).

## Where to go next

- [Capture and timing](capture.md): routes, pacing, drops, gain, file formats,
  streaming and quiet capture.
- [Use the LR2021 as an SDR](../host-sdr.md): SoapySDR, GNU Radio and the host
  client.
- [Decoder and analysis tools](decode.md): LoRa decode, drift and offset
  analysis.
