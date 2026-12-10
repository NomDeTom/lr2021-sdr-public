#!/bin/sh
# Run the LR2021 bridge or a local capture on Linux. The radio backend is the
# repository's spidev/libgpiod code; the client is tools/lr2021_lora.py.
set -eu
ROOT=$(cd -P -- "$(dirname -- "$0")/.." && pwd)
BIN=${BIN:-$ROOT/build-linux/lr2021_bridge_local}
PORT=${PORT:-51021}
ADDR=${ADDR:-0.0.0.0}
BOARD=${BOARD:-lyra}
case "$BOARD" in
    lyra) BOARD_DEVICE='lyra=1' ;;
    pi) BOARD_DEVICE='spidev=/dev/spidev0.0,gpiochip=gpiochip0,reset=24,busy=20,spi_hz=16000000,tcxo=off' ;;
    *) echo "unknown BOARD: $BOARD (lyra or pi)" >&2; exit 2 ;;
esac
DEVICE=${DEVICE:-$BOARD_DEVICE}
YAML=${YAML:-}
ACTION=serve
FREQ=${FREQ:-910525000}
BW=${BW:-62.5}
ROUTE=${ROUTE:-source2}
RATE=${RATE:-250000}
SECONDS_RUN=${SECONDS_RUN:-60}
OUT=${OUT:-$ROOT/captures/linux}
CS12=
DECODE=
for arg in "$@"; do
    case "$arg" in
        serve|capture|check|dry-run) ACTION=$arg ;;
        --cs12) CS12=--cs12 ;;
        --decode) DECODE=--decode ;;
        -h|--help)
            echo "usage: $0 [serve|capture|check|dry-run] [--cs12] [--decode]"
            echo "env: PORT ADDR BOARD DEVICE YAML FREQ BW ROUTE RATE SECONDS_RUN OUT BIN"
            exit 0 ;;
        *) echo "unknown argument: $arg" >&2; exit 2 ;;
    esac
done

if [ -n "$YAML" ]; then
    DEVICE=$(python3 "$ROOT/tools/meshtastic_yaml_to_device.py" "$YAML") || exit 2
fi

print_map() {
    case "$BOARD" in
    lyra) cat <<'MAP'
Luckfox Lyra Zero W SPI0 / GPIO map (40-pin header; gpiochip lines are Linux offsets)
  SPI0 MOSI  header 19  GPIO0_A6  gpiochip0 line 6
  SPI0 MISO  header 21  GPIO0_A7  gpiochip0 line 7
  SPI0 CLK   header 23  GPIO0_B0  gpiochip0 line 8
  CS0        header 24  GPIO0_B2  gpiochip0 line 10  spidev0.0 (backend CS)
  radio CS   header 40  GPIO0_C2  gpiochip0 line 18  HAT GPIO CS; not spidev0.0
  BUSY       header 38  GPIO0_C1  gpiochip0 line 17  backend input
  RESET      header 12  GPIO0_B6  gpiochip0 line 14  backend output
  IRQ        header 36  GPIO1_D1  gpiochip1 line 25  optional; display BL conflict
  TXEN       header 33  GPIO1_C2  gpiochip1 line 18  module-dependent; not driven
  RXEN       header 32  GPIO1_D2  gpiochip1 line 26  module-dependent; not driven
  Use the 3.3V/GND pins on the header; check the board schematic.
MAP
        ;;
    pi) cat <<'MAP'
Raspberry Pi SPI0 / GPIO map for a Pi LoRa HAT (40-pin header; BCM numbers)
  SPI0 MOSI  header 19  BCM 10  kernel SPI
  SPI0 MISO  header 21  BCM 9   kernel SPI
  SPI0 SCLK  header 23  BCM 11  kernel SPI
  SPI0 CE0   header 24  BCM 8   spidev0.0 (backend CS)
  BUSY       header 38  BCM 20  backend input
  RESET      header 18  BCM 24  backend output
  IRQ        header 36  BCM 16  optional; the host polls
  MeshAdv Mini E22-900M22S HAT shown; the RAK6421 HAT uses RESET BCM16, BUSY BCM24.
  Pi 4 and Pi 5 with Raspberry Pi OS kernel 6.6.47 or newer: gpiochip0.
  Pi 5 with an older kernel: the header GPIOs are gpiochip4.
  Untested: no Raspberry Pi has run this backend yet.
MAP
        ;;
    esac
}

check_backend() {
    case "$DEVICE" in sim=*|*,sim=*) return 0 ;; esac
    if [ ! -e /dev/spidev0.0 ]; then
        echo "missing /dev/spidev0.0: install the SPI0 1CS spidev overlay" >&2
        return 1
    fi
    if command -v gpiodetect >/dev/null 2>&1; then gpiodetect; else echo "gpiodetect not installed" >&2; fi
    if command -v gpioinfo >/dev/null 2>&1; then
        echo "gpiochip0 lines 14 (RESET) and 17 (BUSY):"
        gpioinfo gpiochip0 2>/dev/null | sed -n '15p;18p' || true
    fi
    return 0
}

case "$ACTION" in
    check)
        print_map
        check_backend
        ;;
    dry-run)
        print_map
        echo "device: $DEVICE"
        echo "command: $BIN -d $DEVICE -a $ADDR -p $PORT"
        ;;
    serve)
        if ! check_backend; then exit 1; fi
        exec "$BIN" -d "$DEVICE" -a "$ADDR" -p "$PORT"
        ;;
    capture)
        if ! check_backend; then exit 1; fi
        if ! python3 -c 'import numpy' >/dev/null 2>&1; then
            echo "python3 numpy missing; capture over TCP from another host instead" >&2
            exit 1
        fi
        "$BIN" -d "$DEVICE" -a 127.0.0.1 -p "$PORT" >"${TMPDIR:-/tmp}/lr2021-bridge.log" 2>&1 &
        SRV=$!
        trap 'kill "$SRV" 2>/dev/null || true' EXIT INT TERM
        sleep 0.3
        set -- --freq "$FREQ" --bandwidth "$BW" --seconds "$SECONDS_RUN" --out "$OUT"
        [ "$ROUTE" = source2 ] || set -- "$@" --route "$ROUTE" --rate "$RATE"
        [ -n "$CS12" ] && set -- "$@" $CS12
        [ -n "$DECODE" ] && set -- "$@" $DECODE
        python3 "$ROOT/tools/lr2021_lora.py" capture "tcp:127.0.0.1:$PORT" "$@"
        ;;
esac
