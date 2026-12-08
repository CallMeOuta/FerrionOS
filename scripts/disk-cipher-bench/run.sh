#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"

MODE="run"
RUNS="${DISK_CIPHER_RUNS:-5}"
CORE="${DISK_CIPHER_CORE:-4}"

for arg in "$@"; do
    case "$arg" in
        --build-only)
            MODE="build-only"
            ;;
        --runs=*)
            RUNS="${arg#--runs=}"
            ;;
        --core=*)
            CORE="${arg#--core=}"
            ;;
        *)
            echo "usage: $0 [--build-only] [--runs=N] [--core=C]" >&2
            exit 2
            ;;
    esac
done

HW_TARGET="target/hw"
SOFT_TARGET="target/soft"
SOFT_FLAGS="--cfg aes_force_soft --cfg polyval_force_soft --cfg chacha20_force_soft"

cargo build --release --locked --offline --target-dir "$HW_TARGET" --quiet
RUSTFLAGS="$SOFT_FLAGS" cargo build --release --locked --offline --target-dir "$SOFT_TARGET" --quiet

if [ "$MODE" = "build-only" ]; then
    echo "built: $HW_TARGET/release/disk-cipher-bench $SOFT_TARGET/release/disk-cipher-bench"
    exit 0
fi

echo "=== PQ-P0 disk cipher probe (host context for cipher choice, not a scored row, ADR 0060) ==="
echo "core: $CORE"
if [ -r "/sys/devices/system/cpu/cpu${CORE}/cpufreq/scaling_governor" ]; then
    echo "cpufreq_governor: $(cat "/sys/devices/system/cpu/cpu${CORE}/cpufreq/scaling_governor")"
fi
if [ -r "/sys/devices/system/cpu/cpu${CORE}/cpufreq/scaling_max_freq" ]; then
    echo "cpufreq_max_khz: $(cat "/sys/devices/system/cpu/cpu${CORE}/cpufreq/scaling_max_freq")"
fi
echo "kernel: $(uname -r)"
echo "cryptsetup: $(cryptsetup --version)"
echo "openssl: $(openssl version)"
echo "load_before: $(cat /proc/loadavg)"

echo "--- rustcrypto baseline x86-64 (hw runtime detection) ---"
taskset -c "$CORE" "$HW_TARGET/release/disk-cipher-bench" "$RUNS"

echo "--- rustcrypto baseline x86-64 (force_soft) ---"
taskset -c "$CORE" "$SOFT_TARGET/release/disk-cipher-bench" "$RUNS"

echo "--- kernel crypto API via AF_ALG (cryptsetup benchmark, default 512 B sector) ---"
taskset -c "$CORE" cryptsetup benchmark -c aes-xts-plain64 -s 256
taskset -c "$CORE" cryptsetup benchmark -c aes-xts-plain64 -s 512

echo "--- kernel crypto API via AF_ALG (cryptsetup benchmark, --sector-size 4096) ---"
if ! taskset -c "$CORE" cryptsetup benchmark --sector-size 4096 -c aes-xts-plain64 -s 256; then
    echo "cryptsetup_sector_4096_256: unsupported"
fi
if ! taskset -c "$CORE" cryptsetup benchmark --sector-size 4096 -c aes-xts-plain64 -s 512; then
    echo "cryptsetup_sector_4096_512: unsupported"
fi

echo "--- openssl speed ceiling (-elapsed -bytes 4096) ---"
taskset -c "$CORE" openssl speed -elapsed -evp aes-256-gcm -bytes 4096
taskset -c "$CORE" openssl speed -elapsed -evp chacha20-poly1305 -bytes 4096
if ! taskset -c "$CORE" openssl speed -elapsed -evp aes-256-xts -bytes 4096; then
    echo "openssl_aes_256_xts: unsupported"
fi

echo "load_after: $(cat /proc/loadavg)"
