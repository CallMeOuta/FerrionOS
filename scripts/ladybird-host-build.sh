#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE_TAG="${LADYBIRD_HOST_IMAGE:-localhost/ferrion-wt-ladybird:latest}"
WORK_HOST="${LADYBIRD_HOST_WORK:-$ROOT/build/ladybird-host}"
WORK_CONT="/work/${WORK_HOST#"$ROOT"/}"

LADYBIRD_REPO="https://github.com/LadybirdBrowser/ladybird.git"
LADYBIRD_TAG="2026.49.1"
LADYBIRD_REV="621938ed4f505f31384db75d246e44a4b3b0a117"

VCPKG_REPO="https://github.com/microsoft/vcpkg.git"
VCPKG_REV="944dee83774536dd280cf459f41989584b9ef86a"

HSTS_COMMIT="fb47a7d35c023f505f64ffd7af5ace5057d600b7"
HSTS_URL="https://raw.githubusercontent.com/chromium/chromium/${HSTS_COMMIT}/net/http/transport_security_state_static.json"
HSTS_SHA256="fafed0c6c578cd51575a9808137db1268b44c55b31b41dd5a1ff1d5b8e475018"

CC_BIN="${LADYBIRD_HOST_CC:-clang-19}"
CXX_BIN="${LADYBIRD_HOST_CXX:-clang++-19}"
BUILD_JOBS="${LADYBIRD_HOST_JOBS:-8}"

PATCH_VCPKG="$ROOT/scripts/ladybird-host/ferrion-host-vcpkg.patch"
PATCH_X11="$ROOT/scripts/ladybird-host/ferrion-optional-x11.patch"
PATCH_HEADLESS="$ROOT/recipes/wip/web/ladybird/ferrion-headless-no-ui.patch"
PATCH_JIT_OFF="$ROOT/recipes/wip/web/ladybird/ferrion-jit-off-dead-code.patch"

usage() {
    cat >&2 <<EOF
Build the host-side Ladybird L0 container, Wayland-only Qt UI build, and headless no-UI build.

Usage: $0 <image|fetch|build-ui|build-headless|all>
  image           Build Podman image ${IMAGE_TAG} from podman/ladybird-host-containerfile
  fetch           Checkout pinned Ladybird (${LADYBIRD_TAG}), vcpkg (${VCPKG_REV:0:12}), and HSTS JSON; apply patches
  build-ui        Configure, build, and install the Wayland-only Qt build into build/ladybird-host/install-ui
  build-headless  Configure, build, and install the no-UI headless build into build/ladybird-host/install-headless
  all             Run image, fetch, build-ui, and build-headless in order
EOF
}

if [ "$#" -ne 1 ] || [ "$1" = "-h" ] || [ "$1" = "--help" ]; then
    usage
    exit "$([ "$#" -eq 1 ] && echo 0 || echo 2)"
fi

case "$WORK_HOST" in
    "$ROOT"/build/*) ;;
    *)
        echo "LADYBIRD_HOST_WORK must stay inside $ROOT/build/" >&2
        exit 2
        ;;
esac

ensure_dirs() {
    mkdir -p \
        "$WORK_HOST/cargo-home" \
        "$WORK_HOST/caches/HSTSPreload" \
        "$WORK_HOST/caches/vcpkg-binary-cache" \
        "$WORK_HOST/vcpkg-downloads" \
        "$WORK_HOST/ccache" \
        "$WORK_HOST/home/.config" \
        "$WORK_HOST/home/.cache" \
        "$WORK_HOST/home/.local/share" \
        "$WORK_HOST/home/.runtime"
}

run_in_container() {
    ensure_dirs
    podman run --rm --userns=keep-id \
        -v "$ROOT:/work" \
        --workdir /work \
        -e "HOME=$WORK_CONT/home" \
        -e "XDG_CONFIG_HOME=$WORK_CONT/home/.config" \
        -e "XDG_CACHE_HOME=$WORK_CONT/home/.cache" \
        -e "XDG_DATA_HOME=$WORK_CONT/home/.local/share" \
        -e "XDG_RUNTIME_DIR=$WORK_CONT/home/.runtime" \
        -e "CARGO_HOME=$WORK_CONT/cargo-home" \
        -e "RUSTUP_TOOLCHAIN=1.98.0" \
        -e "VCPKG_ROOT=$WORK_CONT/vcpkg" \
        -e "VCPKG_DOWNLOADS=$WORK_CONT/vcpkg-downloads" \
        -e "VCPKG_DEFAULT_BINARY_CACHE=$WORK_CONT/caches/vcpkg-binary-cache" \
        -e "VCPKG_MAX_CONCURRENCY=$BUILD_JOBS" \
        -e "CCACHE_DIR=$WORK_CONT/ccache" \
        -e "LADYBIRD_CACHE_DIR=$WORK_CONT/caches" \
        "$IMAGE_TAG" \
        "$@"
}

record_metrics_start() {
    local name="$1"
    local out="$WORK_HOST/metrics-${name}.txt"
    {
        echo "job=${name}"
        echo "started_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
        echo "loadavg_before=$(cat /proc/loadavg)"
    } > "$out"
}

record_metrics_end() {
    local name="$1"
    local time_log="$2"
    local out="$WORK_HOST/metrics-${name}.txt"
    {
        echo "finished_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
        echo "loadavg_after=$(cat /proc/loadavg)"
        echo "work_disk_bytes=$(du -sb "$WORK_HOST" | awk '{print $1}')"
        if [ -f "$time_log" ]; then
            cat "$time_log"
        fi
    } >> "$out"
}

do_image() {
    ensure_dirs
    record_metrics_start "image"
    local time_log="$WORK_HOST/time-image.txt"
    local t0 t1
    t0="$(date +%s)"
    podman build \
        --file "$ROOT/podman/ladybird-host-containerfile" \
        --tag "$IMAGE_TAG" \
        "$ROOT/podman"
    t1="$(date +%s)"
    printf 'wall_seconds=%d\n' "$((t1 - t0))" > "$time_log"
    record_metrics_end "image" "$time_log"
}

do_fetch() {
    ensure_dirs
    local src="$WORK_HOST/src"
    if [ ! -d "$src/.git" ]; then
        mkdir -p "$src"
        git -C "$src" init -q
        git -C "$src" remote add origin "$LADYBIRD_REPO"
    fi
    if [ "$(git -C "$src" rev-parse HEAD 2>/dev/null || true)" != "$LADYBIRD_REV" ]; then
        git -C "$src" fetch --depth 1 origin "$LADYBIRD_REV"
        git -C "$src" checkout --force --detach "$LADYBIRD_REV"
    else
        git -C "$src" checkout --force -- .
        git -C "$src" clean -fd
    fi
    test "$(git -C "$src" rev-parse HEAD)" = "$LADYBIRD_REV"

    for p in "$PATCH_VCPKG" "$PATCH_X11" "$PATCH_HEADLESS" "$PATCH_JIT_OFF"; do
        git -C "$src" apply "$p"
    done

    local vcpkg="$WORK_HOST/vcpkg"
    if [ ! -d "$vcpkg/.git" ]; then
        git clone "$VCPKG_REPO" "$vcpkg"
    elif [ -f "$vcpkg/.git/shallow" ]; then
        git -C "$vcpkg" fetch --unshallow origin
    fi
    if [ "$(git -C "$vcpkg" rev-parse HEAD 2>/dev/null || true)" != "$VCPKG_REV" ]; then
        git -C "$vcpkg" fetch origin
        git -C "$vcpkg" checkout --force --detach "$VCPKG_REV"
    fi
    test "$(git -C "$vcpkg" rev-parse HEAD)" = "$VCPKG_REV"

    if [ ! -x "$vcpkg/vcpkg" ]; then
        run_in_container bash -euo pipefail -c "cd '$WORK_CONT/vcpkg' && ./bootstrap-vcpkg.sh -disableMetrics"
    fi

    local hsts="$WORK_HOST/caches/HSTSPreload/transport_security_state_static.json"
    if [ ! -s "$hsts" ]; then
        curl -fLsS --retry 3 --retry-delay 1 "$HSTS_URL" -o "${hsts}.partial"
        printf '%s  %s\n' "$HSTS_SHA256" "${hsts}.partial" | sha256sum --check --quiet -
        mv "${hsts}.partial" "$hsts"
    else
        printf '%s  %s\n' "$HSTS_SHA256" "$hsts" | sha256sum --check --quiet -
    fi
}

do_build() {
    local mode="$1"
    local enable_ui="$2"
    local build_qt="$3"
    local build_dir_host="$WORK_HOST/build-${mode}"
    local build_dir_cont="$WORK_CONT/build-${mode}"
    local install_dir_host="$WORK_HOST/install-${mode}"
    local install_dir_cont="$WORK_CONT/install-${mode}"
    local time_log="$WORK_HOST/time-${mode}.txt"

    ensure_dirs
    rm -rf "$install_dir_host"
    record_metrics_start "$mode"

    run_in_container /usr/bin/time -v -o "$WORK_CONT/time-${mode}.txt" \
        bash -euo pipefail -c '
            src="$1"
            bdir="$2"
            idir="$3"
            enable_ui="$4"
            build_qt="$5"
            cc_bin="$6"
            cxx_bin="$7"
            jobs="$8"
            cache_dir="$9"
            cmake -G Ninja \
                -S "$src" \
                -B "$bdir" \
                -DCMAKE_BUILD_TYPE=RelWithDebInfo \
                -DCMAKE_C_COMPILER="$cc_bin" \
                -DCMAKE_CXX_COMPILER="$cxx_bin" \
                -DLAGOM_USE_LINKER=lld \
                -DLADYBIRD_VCPKG_TYPE=release \
                -DLADYBIRD_CACHE_DIR="$cache_dir" \
                -DLADYBIRD_ENABLE_CCACHE=OFF \
                -DENABLE_JS_JIT=OFF \
                -DLADYBIRD_ENABLE_UPDATE_CHECK=OFF \
                -DENABLE_NETWORK_DOWNLOADS=OFF \
                -DLADYBIRD_ENABLE_CPPTRACE=OFF \
                -DLADYBIRD_ENABLE_X11=OFF \
                -DLADYBIRD_ENABLE_UI="$enable_ui" \
                -DLADYBIRD_BUILD_QT="$build_qt" \
                -DBUILD_TESTING=OFF \
                -DCMAKE_INSTALL_PREFIX="$idir"
            cmake --build "$bdir" --parallel "$jobs"
            cmake --install "$bdir"
        ' -- \
        "$WORK_CONT/src" \
        "$build_dir_cont" \
        "$install_dir_cont" \
        "$enable_ui" \
        "$build_qt" \
        "$CC_BIN" \
        "$CXX_BIN" \
        "$BUILD_JOBS" \
        "$WORK_CONT/caches"

    if [ -f "$build_dir_host/vcpkg_installed/vcpkg/status" ]; then
        cp "$build_dir_host/vcpkg_installed/vcpkg/status" "$WORK_HOST/vcpkg-status-${mode}.txt"
    fi
    record_metrics_end "$mode" "$time_log"
}

case "$1" in
    image) do_image ;;
    fetch) do_fetch ;;
    build-ui) do_build "ui" "ON" "ON" ;;
    build-headless) do_build "headless" "OFF" "OFF" ;;
    all)
        do_image
        do_fetch
        do_build "ui" "ON" "ON"
        do_build "headless" "OFF" "OFF"
        ;;
    *)
        usage
        exit 2
        ;;
esac
