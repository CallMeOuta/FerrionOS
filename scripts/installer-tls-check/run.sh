#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
MAX_PORT_WAIT_ITERS=50

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/ferrion-installer-tls-XXXXXX")"
TMP_REAL="$(realpath "${TMP_DIR}")"
REPO_REAL="$(realpath "${REPO_ROOT}")"
case "${TMP_REAL}" in
    "${REPO_REAL}"|"${REPO_REAL}"/*)
        echo "error: temporary key directory ${TMP_REAL} must stay outside ${REPO_REAL}" >&2
        rm -rf "${TMP_DIR}"
        exit 1
        ;;
esac

PIDS=()
cleanup() {
    for pid in "${PIDS[@]}"; do
        kill "${pid}" 2>/dev/null || true
    done
    for pid in "${PIDS[@]}"; do
        wait "${pid}" 2>/dev/null || true
    done
    rm -rf "${TMP_DIR}"
}
trap cleanup EXIT

cargo build --manifest-path "${SCRIPT_DIR}/Cargo.toml" --release --locked --offline >/dev/null
BIN="${SCRIPT_DIR}/target/release/installer-tls-check"

openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 \
    -nodes -subj "/CN=127.0.0.1" -days 1 \
    -addext "basicConstraints=CA:FALSE" \
    -addext "subjectAltName=IP:127.0.0.1" \
    -keyout "${TMP_DIR}/srv.key" -out "${TMP_DIR}/srv.pem" >/dev/null 2>&1

pick_port() {
    python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()'
}

wait_port() {
    local port="$1"
    local i=0
    while (( i < MAX_PORT_WAIT_ITERS )); do
        if python3 -c "import socket,sys; s=socket.create_connection(('127.0.0.1', ${port}), timeout=0.2); s.close()" 2>/dev/null; then
            return 0
        fi
        sleep 0.1
        i=$((i + 1))
    done
    echo "error: openssl s_server did not listen on 127.0.0.1:${port}" >&2
    return 1
}

start_server() {
    local port="$1"
    shift
    openssl s_server -accept "127.0.0.1:${port}" \
        -cert "${TMP_DIR}/srv.pem" -key "${TMP_DIR}/srv.key" \
        -www "$@" >/dev/null 2>&1 &
    PIDS+=("$!")
    wait_port "${port}"
}

PORT_TLS12="$(pick_port)"
PORT_AES128="$(pick_port)"
PORT_MLKEM="$(pick_port)"

start_server "${PORT_TLS12}" -no_tls1_3
start_server "${PORT_AES128}" -tls1_3 -ciphersuites TLS_AES_128_GCM_SHA256
start_server "${PORT_MLKEM}" -tls1_3 -groups X25519MLKEM768 \
    -ciphersuites TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256

assert_case() {
    local mode="$1"
    local label="$2"
    local port="$3"
    local expected="$4"
    local out
    set +e
    out="$("${BIN}" "${mode}" "https://127.0.0.1:${port}/" 2>&1)"
    set -e
    echo "${mode} ${label}: ${out}"
    if [[ "${out}" != *"${expected}"* ]]; then
        echo "FAIL: ${mode} ${label} expected '${expected}'" >&2
        exit 1
    fi
}

assert_case red tls12 "${PORT_TLS12}" "UnknownIssuer"
assert_case red aes128 "${PORT_AES128}" "UnknownIssuer"
assert_case red mlkem "${PORT_MLKEM}" "HandshakeFailure"

assert_case green tls12 "${PORT_TLS12}" "ProtocolVersion"
assert_case green aes128 "${PORT_AES128}" "HandshakeFailure"
assert_case green mlkem "${PORT_MLKEM}" "UnknownIssuer"

echo "PASS installer-tls-check: red 3/3, green 3/3"
