#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

usage() {
    echo "usage: $0 [--sccache-shared] [--sccache-store <dir>] [--sccache-port <n>] [--sccache-max-bytes <n>] [--sccache-env-dir <dir>] [--sccache-bin <path>] -- <podman-run-args...>" >&2
    exit 2
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --sccache-shared)
            SCCACHE_SHARED=1
            shift
            ;;
        --sccache-store)
            [[ $# -ge 2 ]] || usage
            SCCACHE_SHARED_DIR="$2"
            shift 2
            ;;
        --sccache-port)
            [[ $# -ge 2 ]] || usage
            SCCACHE_SHARED_PORT="$2"
            shift 2
            ;;
        --sccache-max-bytes)
            [[ $# -ge 2 ]] || usage
            SCCACHE_SHARED_MAX_BYTES="$2"
            shift 2
            ;;
        --sccache-env-dir)
            [[ $# -ge 2 ]] || usage
            SCCACHE_SHARED_ENV_DIR="$2"
            shift 2
            ;;
        --sccache-bin)
            [[ $# -ge 2 ]] || usage
            SCCACHE_SHARED_BIN="$2"
            shift 2
            ;;
        --help|-h)
            usage
            ;;
        --)
            shift
            break
            ;;
        *)
            usage
            ;;
    esac
done

[[ $# -ge 1 ]] || usage

source "${SCRIPT_DIR}/sccache-store-hook.sh"

cleanup() {
    trap - EXIT INT TERM
    set +e
    sccache_store_post_run
}

trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

sccache_store_pre_run

"${PODMAN_BIN:-podman}" run "${SCCACHE_STORE_PODMAN_ARGS[@]}" "$@" 9>&-
