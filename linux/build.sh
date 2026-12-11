#!/bin/sh
# Build the LR2021 host tools on Linux. No sudo. Build natively on the target
# host, or cross-compile for armhf with an arm-linux-gnueabihf toolchain.
set -eu
ROOT=$(cd -P -- "$(dirname -- "$0")/.." && pwd)
MODE=auto
TEST=0
BUILD=${BUILD:-$ROOT/build-linux}
CMAKE=${CMAKE:-cmake}
for arg in "$@"; do
    case "$arg" in
        --native) MODE=native ;;
        --cross) MODE=cross ;;
        --test) TEST=1 ;;
        -h|--help)
            echo "usage: $0 [--native|--cross] [--test]"
            echo "  --native  build for this host"
            echo "  --cross   build armhf with \${CROSS_COMPILE:-arm-linux-gnueabihf-}gcc"
            echo "  --test    run the CTest host tests after building"
            exit 0 ;;
        *) echo "unknown option: $arg" >&2; exit 2 ;;
    esac
done

case "$(uname -m)" in
    armv7l|armv8l|armhf) HOST_NATIVE=1 ;;
    *) HOST_NATIVE=0 ;;
esac
CROSS=${CROSS_COMPILE:-arm-linux-gnueabihf-}
if [ "$MODE" = auto ]; then
    if [ "$HOST_NATIVE" = 1 ]; then MODE=native
    elif command -v "${CROSS}gcc" >/dev/null 2>&1; then MODE=cross
    else
        echo "This host is $(uname -m), not armhf." >&2
        echo "Run this script natively, or install ${CROSS}gcc and use --cross." >&2
        exit 2
    fi
fi
if ! command -v "$CMAKE" >/dev/null 2>&1; then
    echo "cmake not found. Install cmake/gcc/libgpiod-dev with the package manager." >&2
    exit 2
fi
mkdir -p "$BUILD"
CMAKE_ARGS="-DCMAKE_BUILD_TYPE=Release -DLR2021_WITH_SOAPY=OFF -DLR2021_WITH_GPIOD=ON -DBUILD_TESTING=ON"
if [ "$MODE" = cross ]; then
    if ! command -v "${CROSS}gcc" >/dev/null 2>&1; then
        echo "${CROSS}gcc not found; set CROSS_COMPILE or build natively." >&2
        exit 2
    fi
    cat > "$BUILD/armhf-toolchain.cmake" <<TOOLCHAIN
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR armv7l)
set(CMAKE_C_COMPILER ${CROSS}gcc)
set(CMAKE_C_FLAGS_INIT "-march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard")
TOOLCHAIN
    CMAKE_ARGS="$CMAKE_ARGS -DCMAKE_TOOLCHAIN_FILE=$BUILD/armhf-toolchain.cmake"
fi

# shellcheck disable=SC2086
"$CMAKE" -S "$ROOT" -B "$BUILD" $CMAKE_ARGS
# Skip the ESP-IDF-only board_storage test target on a Linux host.
"$CMAKE" --build "$BUILD" --parallel --target lr2021_bridge_local lr2021_tcp lr2021_spi_capture lr2021_capture_session test_wav_roundtrip test_lyra test_host test_bridge lr2021_bridge_sim test_rtl_tcp
if [ "$TEST" = 1 ]; then
    CTEST=${CTEST:-$(dirname "$CMAKE")/ctest}
    if [ ! -x "$CTEST" ]; then CTEST=ctest; fi
    "$CTEST" --test-dir "$BUILD" -R 'lyra_args|host_client|bridge_protocol|rtl_tcp_server|wav_roundtrip|iq_readers_js' --output-on-failure
fi
echo "built: $BUILD/lr2021_bridge_local"
echo "       $BUILD/lr2021_tcp"
echo "       $BUILD/lr2021_spi_capture"
echo "       $BUILD/lr2021_capture_session"
