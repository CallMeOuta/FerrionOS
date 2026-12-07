#!/usr/bin/env bash

_SCCACHE_STARTUP_TIMEOUT_POLLS=100
_SCCACHE_STOP_TERM_POLLS=60
_SCCACHE_STOP_KILL_POLLS=40
_SCCACHE_HEALTH_INTERVAL_S=2
_SCCACHE_HEALTH_TIMEOUT_MS=3000
_SCCACHE_HEALTH_MAX_FAILS=2
_SCCACHE_WATCHDOG_DETECT_WORST_S=10
_SCCACHE_WATCHDOG_KILL_WORST_S=12
_SCCACHE_MAX_WATCHDOG_TICKS=43200
_SCCACHE_EXIT_ADDR_IN_USE=98
_SCCACHE_DAEMON_COMM="ferrion-sccache"

SCCACHE_STORE_PODMAN_ARGS=()

_SCCACHE_ACTIVE=0
_SCCACHE_STORE_DIR=""
_SCCACHE_ENV_DIR=""
_SCCACHE_PORT=0
_SCCACHE_MAX_BYTES=42949672960
_SCCACHE_BIN="target/release/ferrion-sccache-store"
_SCCACHE_HOLDERS_LOCK=""
_SCCACHE_DAEMON_LOCK=""
_SCCACHE_PID_FILE=""
_SCCACHE_READY_FILE=""
_SCCACHE_TOKEN_FILE=""
_SCCACHE_DAEMON_LOG=""
_SCCACHE_WATCHDOG_LOG=""
_SCCACHE_ENV_FILE=""
_SCCACHE_WATCHDOG_PID=""
_SCCACHE_HAVE_HOLDER_LOCK=0
_SCCACHE_FALLBACK_PRIVATE=0
_SCCACHE_DAEMON_PID=""
_SCCACHE_DAEMON_TICKS=""
_SCCACHE_DAEMON_DATA_PORT=""
_SCCACHE_DAEMON_HEALTH_PORT=""
_SCCACHE_DAEMON_NONCE=""

_sccache_die() {
    echo "sccache-store: $*" >&2
    exit 1
}

_sccache_pid_start_ticks() {
    local p="$1"
    local stat_line after
    [[ -r "/proc/${p}/stat" ]] || return 1
    stat_line="$(<"/proc/${p}/stat")"
    after="${stat_line##*) }"
    awk '{print $20}' <<<"${after}"
}

_sccache_pid_matches_daemon() {
    local p="$1"
    local want_ticks="$2"
    local comm got_ticks
    [[ "${p}" =~ ^[0-9]+$ ]] || return 1
    [[ -r "/proc/${p}/comm" ]] || return 1
    comm="$(<"/proc/${p}/comm")"
    [[ "${comm}" == "${_SCCACHE_DAEMON_COMM}" ]] || return 1
    got_ticks="$(_sccache_pid_start_ticks "${p}")" || return 1
    [[ "${got_ticks}" == "${want_ticks}" ]]
}

_sccache_wait_pid_gone() {
    local p="$1"
    local want_ticks="$2"
    local max_polls="$3"
    local i=0
    while (( i < max_polls )); do
        _sccache_pid_matches_daemon "${p}" "${want_ticks}" || return 0
        sleep 0.05
        i=$((i + 1))
    done
    ! _sccache_pid_matches_daemon "${p}" "${want_ticks}"
}

_sccache_ensure_token() {
    local had_x=0
    [[ $- == *x* ]] && had_x=1
    { set +x; } 2>/dev/null
    if [[ ! -s "${_SCCACHE_TOKEN_FILE}" ]]; then
        local tmp_tok="${_SCCACHE_TOKEN_FILE}.tmp.$$"
        (
            umask 077
            od -An -tx1 -N32 /dev/urandom | tr -d ' \n' >"${tmp_tok}"
            printf '\n' >>"${tmp_tok}"
            chmod 0600 "${tmp_tok}"
        )
        mv -f "${tmp_tok}" "${_SCCACHE_TOKEN_FILE}"
    fi
    chmod 0600 "${_SCCACHE_TOKEN_FILE}"
    (( had_x )) && set -x || true
}

_sccache_write_env_file() {
    local mode="$1"
    local had_x=0
    [[ $- == *x* ]] && had_x=1
    { set +x; } 2>/dev/null
    _SCCACHE_ENV_FILE="$(umask 077 && mktemp "${_SCCACHE_ENV_DIR}/sccache-shared.XXXXXX.env")"
    chmod 0600 "${_SCCACHE_ENV_FILE}"
    if [[ "${mode}" == "shared" ]]; then
        local tok
        tok="$(tr -d '\r\n' <"${_SCCACHE_TOKEN_FILE}")"
        printf 'SCCACHE_WEBDAV_ENDPOINT=http://127.0.0.1:%s\nSCCACHE_WEBDAV_TOKEN=%s\n' \
            "${_SCCACHE_DAEMON_DATA_PORT}" "${tok}" >"${_SCCACHE_ENV_FILE}"
    else
        : >"${_SCCACHE_ENV_FILE}"
    fi
    (( had_x )) && set -x || true
}

_sccache_read_pid_record() {
    local file="$1"
    [[ -r "${file}" ]] || return 1
    read -r _SCCACHE_DAEMON_PID _SCCACHE_DAEMON_TICKS _SCCACHE_DAEMON_DATA_PORT \
        _SCCACHE_DAEMON_HEALTH_PORT _SCCACHE_DAEMON_NONCE <"${file}" || return 1
    [[ "${_SCCACHE_DAEMON_PID}" =~ ^[0-9]+$ ]] || return 1
    [[ "${_SCCACHE_DAEMON_TICKS}" =~ ^[0-9]+$ ]] || return 1
    [[ "${_SCCACHE_DAEMON_DATA_PORT}" =~ ^[0-9]+$ ]] || return 1
    [[ "${_SCCACHE_DAEMON_HEALTH_PORT}" =~ ^[0-9]+$ ]] || return 1
    [[ -n "${_SCCACHE_DAEMON_NONCE}" ]] || return 1
}

_sccache_kill_existing_if_daemon() {
    if _sccache_read_pid_record "${_SCCACHE_PID_FILE}"; then
        if _sccache_pid_matches_daemon "${_SCCACHE_DAEMON_PID}" "${_SCCACHE_DAEMON_TICKS}"; then
            kill -KILL "${_SCCACHE_DAEMON_PID}" 2>/dev/null || true
            _sccache_wait_pid_gone "${_SCCACHE_DAEMON_PID}" "${_SCCACHE_DAEMON_TICKS}" "${_SCCACHE_STOP_KILL_POLLS}" || true
        fi
    fi
    rm -f "${_SCCACHE_PID_FILE}" "${_SCCACHE_READY_FILE}"
}

_sccache_run_watchdog() {
    local parent_pid="$1"
    local caller_cwd="$2"
    local target_pid="$3"
    local target_ticks="$4"
    local health_port="$5"
    local target_nonce="$6"
    local fails=0
    local ticks=0
    local max_ms=-1
    local lat_file="${SCCACHE_SHARED_LATENCY_FILE:-}"
    local sleeper_pid=""

    trap '[[ -n "${sleeper_pid}" ]] && kill "${sleeper_pid}" 2>/dev/null || true; exit 0' TERM INT

    while (( ticks < _SCCACHE_MAX_WATCHDOG_TICKS )); do
        sleep "${_SCCACHE_HEALTH_INTERVAL_S}" &
        sleeper_pid=$!
        wait "${sleeper_pid}" 2>/dev/null || true
        sleeper_pid=""
        kill -0 "${parent_pid}" 2>/dev/null || exit 0
        ticks=$((ticks + 1))

        local ms_out=""
        if ms_out="$("${_SCCACHE_BIN}" probe --port "${health_port}" --token-file "${_SCCACHE_TOKEN_FILE}" \
            --timeout-ms "${_SCCACHE_HEALTH_TIMEOUT_MS}" --expect-nonce "${target_nonce}" 2>/dev/null)"; then
            fails=0
            if [[ -n "${lat_file}" && "${ms_out}" =~ ^[0-9]+$ ]] && (( ms_out > max_ms )); then
                max_ms="${ms_out}"
                printf '%s\n' "${max_ms}" >"${lat_file}" 2>/dev/null || true
            fi
            continue
        fi

        fails=$((fails + 1))
        if (( fails < _SCCACHE_HEALTH_MAX_FAILS )); then
            continue
        fi

        (
            exec 7>"${_SCCACHE_DAEMON_LOCK}"
            flock -x 7
            local cur_pid="" cur_ticks="" cur_dp="" cur_hp="" cur_nonce=""
            if [[ -r "${_SCCACHE_PID_FILE}" ]] \
                && read -r cur_pid cur_ticks cur_dp cur_hp cur_nonce <"${_SCCACHE_PID_FILE}" \
                && [[ "${cur_pid}" == "${target_pid}" && "${cur_ticks}" == "${target_ticks}" && "${cur_nonce}" == "${target_nonce}" ]] \
                && _sccache_pid_matches_daemon "${cur_pid}" "${cur_ticks}"; then
                printf 'ts=%s action=sigkill caller_pid=%s watchdog_pid=%s caller_cwd=%s target_pid=%s target_ticks=%s health_port=%s reason=consecutive_health_probe_failures fails=%s timeout_ms=%s\n' \
                    "$(date +%s)" "${parent_pid}" "${BASHPID}" "${caller_cwd}" "${cur_pid}" "${cur_ticks}" "${cur_hp}" "${fails}" "${_SCCACHE_HEALTH_TIMEOUT_MS}" \
                    >>"${_SCCACHE_WATCHDOG_LOG}"
                kill -KILL "${cur_pid}" 2>/dev/null || true
                _sccache_wait_pid_gone "${cur_pid}" "${cur_ticks}" "${_SCCACHE_STOP_KILL_POLLS}" || true
                rm -f "${_SCCACHE_PID_FILE}" "${_SCCACHE_READY_FILE}"
            fi
            flock -u 7
            exec 7>&-
        )
        exit 0
    done
}

_sccache_ensure_store_dir() {
    local target="$1"
    if [[ -d "${target}" ]]; then
        return 0
    fi
    local parent
    parent="$(dirname "${target}")"
    mkdir -p "${parent}"
    local fs_type
    fs_type="$(stat -f -c %T "${parent}" 2>/dev/null || true)"
    if [[ "${fs_type}" == "btrfs" ]] && command -v btrfs >/dev/null 2>&1; then
        if btrfs subvolume create "${target}" >/dev/null 2>&1; then
            return 0
        fi
        if [[ -d "${target}" ]]; then
            return 0
        fi
        mkdir -p "${target}"
        echo "sccache-store: btrfs subvolume create failed for ${target}; using plain directory" >&2
        return 0
    fi
    mkdir -p "${target}"
    echo "sccache-store: ${target} parent is ${fs_type:-unknown} (not btrfs); using plain directory" >&2
}

sccache_store_pre_run() {
    SCCACHE_STORE_PODMAN_ARGS=()
    _SCCACHE_ACTIVE=0
    _SCCACHE_ENV_FILE=""
    _SCCACHE_WATCHDOG_PID=""
    _SCCACHE_HAVE_HOLDER_LOCK=0
    _SCCACHE_FALLBACK_PRIVATE=0

    if [[ "${SCCACHE_SHARED:-0}" != "1" ]]; then
        return 0
    fi

    _SCCACHE_STORE_DIR="${SCCACHE_SHARED_DIR:-build/sccache-shared}"
    _SCCACHE_ENV_DIR="${SCCACHE_SHARED_ENV_DIR:-build}"
    _SCCACHE_PORT="${SCCACHE_SHARED_PORT:-0}"
    _SCCACHE_MAX_BYTES="${SCCACHE_SHARED_MAX_BYTES:-42949672960}"
    _SCCACHE_BIN="${SCCACHE_SHARED_BIN:-target/release/ferrion-sccache-store}"

    [[ "${_SCCACHE_PORT}" =~ ^[0-9]+$ ]] || _sccache_die "invalid SCCACHE_SHARED_PORT '${_SCCACHE_PORT}'"
    [[ "${_SCCACHE_MAX_BYTES}" =~ ^[0-9]+$ ]] && (( _SCCACHE_MAX_BYTES > 0 )) \
        || _sccache_die "invalid SCCACHE_SHARED_MAX_BYTES '${_SCCACHE_MAX_BYTES}'"

    _sccache_ensure_store_dir "${_SCCACHE_STORE_DIR}"
    mkdir -p "${_SCCACHE_ENV_DIR}"
    _SCCACHE_STORE_DIR="$(cd "${_SCCACHE_STORE_DIR}" && pwd)"
    _SCCACHE_ENV_DIR="$(cd "${_SCCACHE_ENV_DIR}" && pwd)"

    _SCCACHE_HOLDERS_LOCK="${_SCCACHE_STORE_DIR}/holders.lock"
    _SCCACHE_DAEMON_LOCK="${_SCCACHE_STORE_DIR}/daemon.lock"
    _SCCACHE_PID_FILE="${_SCCACHE_STORE_DIR}/daemon.pid"
    _SCCACHE_READY_FILE="${_SCCACHE_STORE_DIR}/daemon.ready"
    _SCCACHE_TOKEN_FILE="${_SCCACHE_STORE_DIR}/token"
    _SCCACHE_DAEMON_LOG="${_SCCACHE_STORE_DIR}/daemon.log"
    _SCCACHE_WATCHDOG_LOG="${_SCCACHE_STORE_DIR}/watchdog.log"
    _SCCACHE_ACTIVE=1

    if [[ ! -x "${_SCCACHE_BIN}" ]]; then
        echo "sccache-store: ${_SCCACHE_BIN} not built yet; falling back to private cache" >&2
        _SCCACHE_FALLBACK_PRIVATE=1
        _sccache_write_env_file "private"
        SCCACHE_STORE_PODMAN_ARGS=(--env-file "${_SCCACHE_ENV_FILE}")
        return 0
    fi

    exec 9>"${_SCCACHE_HOLDERS_LOCK}"
    flock -s 9
    _SCCACHE_HAVE_HOLDER_LOCK=1

    exec 8>"${_SCCACHE_DAEMON_LOCK}"
    flock -x 8

    _sccache_ensure_token

    if _sccache_read_pid_record "${_SCCACHE_PID_FILE}" \
        && _sccache_pid_matches_daemon "${_SCCACHE_DAEMON_PID}" "${_SCCACHE_DAEMON_TICKS}"; then
        if "${_SCCACHE_BIN}" probe --port "${_SCCACHE_DAEMON_HEALTH_PORT}" --token-file "${_SCCACHE_TOKEN_FILE}" \
            --timeout-ms "${_SCCACHE_HEALTH_TIMEOUT_MS}" --expect-nonce "${_SCCACHE_DAEMON_NONCE}" >/dev/null 2>&1; then
            flock -u 8
            exec 8>&-
            _sccache_write_env_file "shared"
            _sccache_run_watchdog "$$" "$(pwd)" "${_SCCACHE_DAEMON_PID}" "${_SCCACHE_DAEMON_TICKS}" \
                "${_SCCACHE_DAEMON_HEALTH_PORT}" "${_SCCACHE_DAEMON_NONCE}" </dev/null >/dev/null 2>&1 9>&- &
            _SCCACHE_WATCHDOG_PID=$!
            SCCACHE_STORE_PODMAN_ARGS=(--env-file "${_SCCACHE_ENV_FILE}")
            return 0
        fi
    fi

    _sccache_kill_existing_if_daemon

    local fresh_nonce
    fresh_nonce="$(od -An -tx1 -N16 /dev/urandom | tr -d ' \n')"
    rm -f "${_SCCACHE_READY_FILE}"

    setsid "${_SCCACHE_BIN}" serve \
        --store "${_SCCACHE_STORE_DIR}" \
        --token-file "${_SCCACHE_TOKEN_FILE}" \
        --port "${_SCCACHE_PORT}" \
        --health-port 0 \
        --max-bytes "${_SCCACHE_MAX_BYTES}" \
        --ready-file "${_SCCACHE_READY_FILE}" \
        --nonce "${fresh_nonce}" \
        </dev/null >>"${_SCCACHE_DAEMON_LOG}" 2>&1 9>&- 8>&- &
    local launch_pid=$!

    local poll=0
    local started=0
    while (( poll < _SCCACHE_STARTUP_TIMEOUT_POLLS )); do
        if [[ -s "${_SCCACHE_READY_FILE}" ]]; then
            mv -f "${_SCCACHE_READY_FILE}" "${_SCCACHE_PID_FILE}"
            if _sccache_read_pid_record "${_SCCACHE_PID_FILE}" \
                && _sccache_pid_matches_daemon "${_SCCACHE_DAEMON_PID}" "${_SCCACHE_DAEMON_TICKS}" \
                && "${_SCCACHE_BIN}" probe --port "${_SCCACHE_DAEMON_HEALTH_PORT}" --token-file "${_SCCACHE_TOKEN_FILE}" \
                    --timeout-ms "${_SCCACHE_HEALTH_TIMEOUT_MS}" --expect-nonce "${_SCCACHE_DAEMON_NONCE}" >/dev/null 2>&1; then
                disown "${launch_pid}" 2>/dev/null || true
                started=1
                break
            fi
        fi
        if ! kill -0 "${launch_pid}" 2>/dev/null; then
            local rc=0
            wait "${launch_pid}" || rc=$?
            if (( rc == _SCCACHE_EXIT_ADDR_IN_USE )); then
                echo "sccache-store: port ${_SCCACHE_PORT} is already in use; falling back to private cache" >&2
            else
                echo "sccache-store: daemon failed to start (exit ${rc}); falling back to private cache" >&2
            fi
            rm -f "${_SCCACHE_READY_FILE}" "${_SCCACHE_PID_FILE}"
            _SCCACHE_FALLBACK_PRIVATE=1
            flock -u 8
            exec 8>&-
            _sccache_write_env_file "private"
            SCCACHE_STORE_PODMAN_ARGS=(--env-file "${_SCCACHE_ENV_FILE}")
            return 0
        fi
        sleep 0.05
        poll=$((poll + 1))
    done

    if (( started == 0 )); then
        echo "sccache-store: daemon startup timed out after 5s; falling back to private cache" >&2
        kill -KILL "${launch_pid}" 2>/dev/null || true
        wait "${launch_pid}" 2>/dev/null || true
        rm -f "${_SCCACHE_READY_FILE}" "${_SCCACHE_PID_FILE}"
        _SCCACHE_FALLBACK_PRIVATE=1
    fi

    flock -u 8
    exec 8>&-

    if (( _SCCACHE_FALLBACK_PRIVATE == 0 )); then
        _sccache_write_env_file "shared"
        _sccache_run_watchdog "$$" "$(pwd)" "${_SCCACHE_DAEMON_PID}" "${_SCCACHE_DAEMON_TICKS}" \
            "${_SCCACHE_DAEMON_HEALTH_PORT}" "${_SCCACHE_DAEMON_NONCE}" </dev/null >/dev/null 2>&1 9>&- &
        _SCCACHE_WATCHDOG_PID=$!
    else
        _sccache_write_env_file "private"
    fi
    SCCACHE_STORE_PODMAN_ARGS=(--env-file "${_SCCACHE_ENV_FILE}")
}

sccache_store_post_run() {
    if (( _SCCACHE_ACTIVE == 0 )); then
        return 0
    fi
    _SCCACHE_ACTIVE=0
    if [[ -n "${_SCCACHE_WATCHDOG_PID}" ]]; then
        kill "${_SCCACHE_WATCHDOG_PID}" 2>/dev/null || true
        wait "${_SCCACHE_WATCHDOG_PID}" 2>/dev/null || true
        _SCCACHE_WATCHDOG_PID=""
    fi
    if [[ -n "${_SCCACHE_ENV_FILE}" ]]; then
        rm -f "${_SCCACHE_ENV_FILE}"
        _SCCACHE_ENV_FILE=""
    fi
    if (( _SCCACHE_HAVE_HOLDER_LOCK == 1 )); then
        _SCCACHE_HAVE_HOLDER_LOCK=0
        flock -u 9
        if flock -x -n 9; then
            exec 8>"${_SCCACHE_DAEMON_LOCK}"
            flock -x 8
            if _sccache_read_pid_record "${_SCCACHE_PID_FILE}"; then
                if _sccache_pid_matches_daemon "${_SCCACHE_DAEMON_PID}" "${_SCCACHE_DAEMON_TICKS}"; then
                    kill -TERM "${_SCCACHE_DAEMON_PID}" 2>/dev/null || true
                    if ! _sccache_wait_pid_gone "${_SCCACHE_DAEMON_PID}" "${_SCCACHE_DAEMON_TICKS}" "${_SCCACHE_STOP_TERM_POLLS}"; then
                        if _sccache_pid_matches_daemon "${_SCCACHE_DAEMON_PID}" "${_SCCACHE_DAEMON_TICKS}"; then
                            kill -KILL "${_SCCACHE_DAEMON_PID}" 2>/dev/null || true
                            _sccache_wait_pid_gone "${_SCCACHE_DAEMON_PID}" "${_SCCACHE_DAEMON_TICKS}" "${_SCCACHE_STOP_KILL_POLLS}" || true
                        fi
                    fi
                fi
                rm -f "${_SCCACHE_PID_FILE}" "${_SCCACHE_READY_FILE}"
            fi
            flock -u 8
            exec 8>&-
            flock -u 9
        fi
        exec 9>&-
    fi
}
