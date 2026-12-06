#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

NDK_DIR="${NDK_DIR:-/home/dwiprdn/.gemini/antigravity-cli/brain/d13a77ce-bbce-4652-984e-30e29680583c/scratch/ndk/android-ndk-r27c}"
if [[ ! -d "$NDK_DIR" ]]; then
    echo "ERROR: Android NDK not found at $NDK_DIR. Set NDK_DIR=/path/to/android-ndk-r27c" >&2
    exit 1
fi

BINDER_NDK="${BINDER_NDK:-/home/dwiprdn/Downloads/MIO-KITCHEN-4.2.1-linux/modified_cos/system/system/lib64/libbinder_ndk.so}"
if [[ ! -f "$BINDER_NDK" ]]; then
    echo "ERROR: System libbinder_ndk.so not found at $BINDER_NDK" >&2
    echo "Pull it from a device/ROM image: adb pull /system/lib64/libbinder_ndk.so && export BINDER_NDK=./libbinder_ndk.so" >&2
    exit 1
fi

TOOLCHAIN="$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin"
CXX="$TOOLCHAIN/aarch64-linux-android31-clang++"
STRIP="$TOOLCHAIN/llvm-strip"
READELF="$TOOLCHAIN/llvm-readelf"

build_bin() {
    local src="$1"
    local out="$2"
    mkdir -p "$(dirname "$out")"

    "$CXX" \
        -O2 -std=c++20 \
        -Wall -Wextra \
        -fPIE -pie \
        -static-libstdc++ \
        -Wl,--allow-shlib-undefined \
        -I"$SCRIPT_DIR/src" \
        "$src" \
        "$BINDER_NDK" \
        -llog -pthread \
        -o "$out"

    "$STRIP" --strip-unneeded "$out"

    if "$READELF" -d "$out" | grep -q 'libc++_shared'; then
        echo "ERROR: $out unexpectedly links against libc++_shared.so" >&2
        exit 1
    fi

    echo "Built cleanly (no libc++_shared.so): $out ($(stat -c%s "$out") bytes)"
}

build_bin \
    "$SCRIPT_DIR/src/urcc_bridge.cpp" \
    "$SCRIPT_DIR/vendor/odm/bin/hw/vendor.oplus.hardware.urcc-service"

build_bin \
    "$SCRIPT_DIR/src/performance_bridge.cpp" \
    "$SCRIPT_DIR/vendor/odm/bin/hw/vendor-oplus-hardware-performance-V1-service"
