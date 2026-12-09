import base64
import json
import os
import re
from pathlib import Path

from desktop_gpu import wait_for_session
from display_mode_policy import query_wm_outputs

WM_LOG_PATH = "/tmp/ferrion-wm.log"
PHASE_A_ROUNDS = 1
CLOSE_RACE_ROUNDS = 1024
CLOSE_RACE_POLL_TIMEOUT_MS = 2000
MIN_PER_CONN_ACCEPT_ERRS = 1
WAIT_SLICE_S = 0.2
MSG_CONNECT_WAIT_S = 10
MAX_MSG_CONNECT_STEPS = int(MSG_CONNECT_WAIT_S / WAIT_SLICE_S) + 2
POST_UB_SETTLE_S = 0.2
MSG_KILL_WAIT_S = 10
MAX_MSG_KILL_STEPS = int(MSG_KILL_WAIT_S / WAIT_SLICE_S) + 2
POST_CONT_SETTLE_S = 1.0
POST_RACE_SETTLE_S = 1.0
PROBE_TIMEOUT_S = 15
MAX_PROBE_WAIT_STEPS = int(PROBE_TIMEOUT_S / WAIT_SLICE_S) + 2
SCRIPT_CHUNK_BYTES = 240
MAX_SCRIPT_CHUNKS = 64
SCRIPT_TIMEOUT_MARGIN_S = 30
PHASE_A_SCRIPT_TIMEOUT_S = (
    MSG_CONNECT_WAIT_S
    + MSG_KILL_WAIT_S
    + PROBE_TIMEOUT_S
    + int(POST_UB_SETTLE_S + POST_CONT_SETTLE_S + 2)
    + SCRIPT_TIMEOUT_MARGIN_S
)
PHASE_B_SCRIPT_TIMEOUT_S = (
    (CLOSE_RACE_ROUNDS * CLOSE_RACE_POLL_TIMEOUT_MS) // 1000
    + int(POST_RACE_SETTLE_S + 2)
    + PROBE_TIMEOUT_S
    + SCRIPT_TIMEOUT_MARGIN_S
)
LOG_READ_TIMEOUT_S = 30
PER_CONN_ACCEPT_ERR_KINDS = ("BrokenPipe", "ConnectionAborted", "ConnectionReset")

UDSD_NOISE_RE = re.compile(r"^pid=\d+\s+uid=\d+:")
ACCEPT_ERR_RE = re.compile(r"FERRION_IPC_ACCEPT_ERR\s+kind=(\S+)")
PHASE_A_RE = re.compile(
    r"DH18_PHASE_A\s+r=(\d+)\s+msg_ub=(\d+)\s+wm_alive=(\d+)\s+probe_rc=(-?\d+)\s+probe_hung=(\d+)"
)
RACE_RE = re.compile(
    r"WM_IPC_CLOSE_RACE\s+rounds=(\d+)\s+woken=(\d+)\s+timed_out=(\d+)\s+connect_err=(\d+)\s+err_round=(\d+)"
)
PHASE_B_RE = re.compile(
    r"DH18_PHASE_B\s+race_rc=(-?\d+)\s+wm_alive=(\d+)\s+probe_rc=(-?\d+)\s+probe_hung=(\d+)"
)
PROBE_BEGIN_RE = re.compile(r"^DH18_PROBE_BEGIN\s+phase=(\S+)\s+r=(\d+)\s*$")
PROBE_END_RE = re.compile(r"^DH18_PROBE_END\s+phase=(\S+)\s+r=(\d+)\s*$")


def write_guest_text(vm, run_status, path, text):
    b64 = base64.b64encode(text.encode("utf-8")).decode("ascii")
    chunks = [b64[i : i + SCRIPT_CHUNK_BYTES] for i in range(0, len(b64), SCRIPT_CHUNK_BYTES)]
    assert len(chunks) <= MAX_SCRIPT_CHUNKS
    tmp_path = f"{path}.b64"
    st, _ = run_status(vm, f"/bin/bash -c ': > {tmp_path}'", 30)
    if st != 0:
        raise RuntimeError(f"truncate {tmp_path} failed ({st})")
    for chunk in chunks:
        st, out = run_status(vm, f"/bin/bash -c 'printf %s {chunk} >> {tmp_path}'", 30)
        if st != 0:
            raise RuntimeError(f"append {tmp_path} failed ({st}): {(out or '')[-120:]}")
    st, out = run_status(vm, f"/bin/bash -c 'base64 -d {tmp_path} > {path} && rm -f {tmp_path}'", 30)
    if st != 0:
        raise RuntimeError(f"decode {path} failed ({st}): {(out or '')[-120:]}")


def read_accept_err_kinds(vm, run_status):
    st, out = run_status(
        vm,
        f"/bin/bash -c 'grep FERRION_IPC_ACCEPT_ERR {WM_LOG_PATH} 2>/dev/null || true'",
        LOG_READ_TIMEOUT_S,
    )
    if st is None:
        return None
    counts = {}
    for line in (out or "").splitlines():
        m = ACCEPT_ERR_RE.search(line)
        if m:
            kind = m.group(1)
            counts[kind] = counts.get(kind, 0) + 1
    return counts


def diff_accept_err_kinds(before, after):
    per_conn = {}
    other = {}
    if before is None or after is None:
        return 0, per_conn, 0, other
    for kind, cnt in after.items():
        delta = cnt - before.get(kind, 0)
        if delta <= 0:
            continue
        if kind in PER_CONN_ACCEPT_ERR_KINDS:
            per_conn[kind] = delta
        else:
            other[kind] = delta
    return sum(per_conn.values()), per_conn, sum(other.values()), other


def extract_probe_payload(text, expected_phase, expected_round):
    lines = (text or "").splitlines()
    idx = 0
    total = len(lines)
    while idx < total:
        m = PROBE_BEGIN_RE.match(lines[idx].strip())
        if not m:
            idx += 1
            continue
        phase = m.group(1)
        rnd = int(m.group(2))
        idx += 1
        body = []
        while idx < total:
            em = PROBE_END_RE.match(lines[idx].strip())
            if em and em.group(1) == phase and int(em.group(2)) == rnd:
                idx += 1
                break
            body.append(lines[idx])
            idx += 1
        if phase == expected_phase and rnd == expected_round:
            return "\n".join(body)
    return ""


def parse_outputs_json(payload):
    cleaned = "\n".join(
        line for line in (payload or "").splitlines() if not UDSD_NOISE_RE.match(line.strip())
    ).strip()
    if not cleaned:
        return False
    try:
        parsed = json.loads(cleaned)
    except ValueError:
        return False
    return isinstance(parsed, dict) and "Virtual-1" in parsed


def extract_panic_line(wm_log):
    lines = (wm_log or "").splitlines()
    for idx, line in enumerate(lines):
        if "panicked at" in line:
            nxt = lines[idx + 1].strip() if idx + 1 < len(lines) else ""
            return f"{line.strip()} | {nxt}" if nxt else line.strip()
    return None


def build_phase_a_script():
    return (
        "#!/bin/bash\n"
        "source /tmp/ferrion-wm-session\n"
        'r="$1"\n'
        f"WAIT_SLICE={WAIT_SLICE_S}\n"
        f"MSG_CONNECT_WAIT={MSG_CONNECT_WAIT_S}\n"
        f"MAX_CONNECT_STEPS={MAX_MSG_CONNECT_STEPS}\n"
        f"POST_UB_SETTLE={POST_UB_SETTLE_S}\n"
        f"MSG_KILL_WAIT={MSG_KILL_WAIT_S}\n"
        f"MAX_KILL_STEPS={MAX_MSG_KILL_STEPS}\n"
        f"POST_CONT_SETTLE={POST_CONT_SETTLE_S}\n"
        f"PROBE_TIMEOUT={PROBE_TIMEOUT_S}\n"
        f"MAX_PROBE_STEPS={MAX_PROBE_WAIT_STEPS}\n"
        'wm_pid=$(cat /tmp/ferrion-wm.pid 2>/dev/null || true)\n'
        'resume_all() {\n'
        '  if [ -n "$wm_pid" ]; then kill -CONT "$wm_pid" 2>/dev/null || true; fi\n'
        '}\n'
        'trap resume_all EXIT\n'
        'if [ -z "$wm_pid" ] || ! kill -0 "$wm_pid" 2>/dev/null; then\n'
        '  echo "DH18_PHASE_A r=${r} msg_ub=0 wm_alive=0 probe_rc=-1 probe_hung=0"\n'
        '  exit 0\n'
        'fi\n'
        'wait_ub() {\n'
        '  local target="$1"\n'
        '  local step=0\n'
        '  local deadline=$((SECONDS + MSG_CONNECT_WAIT))\n'
        '  while [ "$step" -lt "$MAX_CONNECT_STEPS" ] && [ "$SECONDS" -lt "$deadline" ]; do\n'
        '    cat /scheme/sys/context > /tmp/dh18-a-ctx.txt 2>/dev/null || true\n'
        '    while read -r cpid _ _ cstat rest; do\n'
        '      if [ "$cpid" = "$target" ] && [ "$cstat" = "UB" ]; then\n'
        '        case "$rest" in\n'
        '          *ferrion-wm) return 0 ;;\n'
        '        esac\n'
        '      fi\n'
        '    done < /tmp/dh18-a-ctx.txt\n'
        '    sleep "$WAIT_SLICE"\n'
        '    step=$((step + 1))\n'
        '  done\n'
        '  return 1\n'
        '}\n'
        'kill -STOP "$wm_pid" 2>/dev/null || true\n'
        'ferrion-wm msg --json outputs > "/tmp/dh18-a-r${r}-msg.out" 2>&1 &\n'
        'mp=$!\n'
        'msg_ub=0\n'
        'if wait_ub "$mp"; then\n'
        '  msg_ub=1\n'
        '  sleep "$POST_UB_SETTLE"\n'
        'fi\n'
        'kill -9 "$mp" 2>/dev/null || true\n'
        'kstep=0\n'
        'kdeadline=$((SECONDS + MSG_KILL_WAIT))\n'
        'while [ "$kstep" -lt "$MAX_KILL_STEPS" ] && [ "$SECONDS" -lt "$kdeadline" ]; do\n'
        '  if ! kill -0 "$mp" 2>/dev/null; then break; fi\n'
        '  sleep "$WAIT_SLICE"\n'
        '  kstep=$((kstep + 1))\n'
        'done\n'
        'wait "$mp" 2>/dev/null || true\n'
        'kill -CONT "$wm_pid" 2>/dev/null || true\n'
        'sleep "$POST_CONT_SETTLE"\n'
        'wm_alive=0\n'
        'if kill -0 "$wm_pid" 2>/dev/null; then wm_alive=1; fi\n'
        'probe_rc=-1\n'
        'probe_hung=0\n'
        'rm -f "/tmp/dh18-a-r${r}-probe.out"\n'
        'if [ "$wm_alive" -eq 1 ]; then\n'
        '  ferrion-wm msg --json outputs > "/tmp/dh18-a-r${r}-probe.out" 2>/dev/null &\n'
        '  pp=$!\n'
        '  pstep=0\n'
        '  pdeadline=$((SECONDS + PROBE_TIMEOUT))\n'
        '  while [ "$pstep" -lt "$MAX_PROBE_STEPS" ] && [ "$SECONDS" -lt "$pdeadline" ]; do\n'
        '    if ! kill -0 "$pp" 2>/dev/null; then break; fi\n'
        '    sleep "$WAIT_SLICE"\n'
        '    pstep=$((pstep + 1))\n'
        '  done\n'
        '  if kill -0 "$pp" 2>/dev/null; then\n'
        '    probe_hung=1\n'
        '    kill -9 "$pp" 2>/dev/null || true\n'
        '    wait "$pp" 2>/dev/null || true\n'
        '  else\n'
        '    wait "$pp"\n'
        '    probe_rc=$?\n'
        '  fi\n'
        'fi\n'
        'echo "DH18_PROBE_BEGIN phase=phase_a r=${r}"\n'
        'cat "/tmp/dh18-a-r${r}-probe.out" 2>/dev/null || true\n'
        'echo ""\n'
        'echo "DH18_PROBE_END phase=phase_a r=${r}"\n'
        'echo "DH18_PHASE_A r=${r} msg_ub=${msg_ub} wm_alive=${wm_alive} probe_rc=${probe_rc} probe_hung=${probe_hung}"\n'
    )


def build_phase_b_script():
    return (
        "#!/bin/bash\n"
        "source /tmp/ferrion-wm-session\n"
        f"RACE_ROUNDS={CLOSE_RACE_ROUNDS}\n"
        f"WAIT_SLICE={WAIT_SLICE_S}\n"
        f"POST_RACE_SETTLE={POST_RACE_SETTLE_S}\n"
        f"PROBE_TIMEOUT={PROBE_TIMEOUT_S}\n"
        f"MAX_PROBE_STEPS={MAX_PROBE_WAIT_STEPS}\n"
        'wm_pid=$(cat /tmp/ferrion-wm.pid 2>/dev/null || true)\n'
        'if [ -z "$wm_pid" ] || ! kill -0 "$wm_pid" 2>/dev/null; then\n'
        '  echo "DH18_PHASE_B race_rc=-1 wm_alive=0 probe_rc=-1 probe_hung=0"\n'
        '  exit 0\n'
        'fi\n'
        'wm-ipc-close-race "$FERRION_WM_SOCKET" "$RACE_ROUNDS"\n'
        'race_rc=$?\n'
        'sleep "$POST_RACE_SETTLE"\n'
        'wm_alive=0\n'
        'if kill -0 "$wm_pid" 2>/dev/null; then wm_alive=1; fi\n'
        'probe_rc=-1\n'
        'probe_hung=0\n'
        'rm -f /tmp/dh18-b-probe.out\n'
        'if [ "$wm_alive" -eq 1 ]; then\n'
        '  ferrion-wm msg --json outputs > /tmp/dh18-b-probe.out 2>/dev/null &\n'
        '  pp=$!\n'
        '  pstep=0\n'
        '  pdeadline=$((SECONDS + PROBE_TIMEOUT))\n'
        '  while [ "$pstep" -lt "$MAX_PROBE_STEPS" ] && [ "$SECONDS" -lt "$pdeadline" ]; do\n'
        '    if ! kill -0 "$pp" 2>/dev/null; then break; fi\n'
        '    sleep "$WAIT_SLICE"\n'
        '    pstep=$((pstep + 1))\n'
        '  done\n'
        '  if kill -0 "$pp" 2>/dev/null; then\n'
        '    probe_hung=1\n'
        '    kill -9 "$pp" 2>/dev/null || true\n'
        '    wait "$pp" 2>/dev/null || true\n'
        '  else\n'
        '    wait "$pp"\n'
        '    probe_rc=$?\n'
        '  fi\n'
        'fi\n'
        'echo "DH18_PROBE_BEGIN phase=phase_b r=1"\n'
        'cat /tmp/dh18-b-probe.out 2>/dev/null || true\n'
        'echo ""\n'
        'echo "DH18_PROBE_END phase=phase_b r=1"\n'
        'echo "DH18_PHASE_B race_rc=${race_rc} wm_alive=${wm_alive} probe_rc=${probe_rc} probe_hung=${probe_hung}"\n'
    )


def run_wm_ipc_accept_err(args, out, vm_cls, root_shell, run_status):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    problems = []
    phase_a_rounds = []
    report = {
        "load_before": list(os.getloadavg()),
        "bounds": {
            "phase_a_rounds": PHASE_A_ROUNDS,
            "close_race_rounds": CLOSE_RACE_ROUNDS,
            "close_race_poll_timeout_ms": CLOSE_RACE_POLL_TIMEOUT_MS,
            "min_per_conn_accept_errs": MIN_PER_CONN_ACCEPT_ERRS,
            "wait_slice_s": WAIT_SLICE_S,
            "msg_connect_wait_s": MSG_CONNECT_WAIT_S,
            "max_msg_connect_steps": MAX_MSG_CONNECT_STEPS,
            "post_ub_settle_s": POST_UB_SETTLE_S,
            "msg_kill_wait_s": MSG_KILL_WAIT_S,
            "max_msg_kill_steps": MAX_MSG_KILL_STEPS,
            "post_cont_settle_s": POST_CONT_SETTLE_S,
            "post_race_settle_s": POST_RACE_SETTLE_S,
            "probe_timeout_s": PROBE_TIMEOUT_S,
            "max_probe_wait_steps": MAX_PROBE_WAIT_STEPS,
            "script_timeout_margin_s": SCRIPT_TIMEOUT_MARGIN_S,
            "phase_a_script_timeout_s": PHASE_A_SCRIPT_TIMEOUT_S,
            "phase_b_script_timeout_s": PHASE_B_SCRIPT_TIMEOUT_S,
            "per_conn_accept_err_kinds": list(PER_CONN_ACCEPT_ERR_KINDS),
        },
        "phase_a_rounds": phase_a_rounds,
        "phase_b": None,
        "phase_a_passed": 0,
        "phase_b_passed": False,
        "phase_b_per_conn_accept_err_total": 0,
        "phase_b_per_conn_accept_err_kinds": {},
        "phase_b_other_accept_err_total": 0,
        "phase_b_other_accept_err_kinds": {},
        "wm_died": False,
        "wm_died_phase": None,
        "wm_died_round": None,
        "wm_panic_line": None,
        "problems": problems,
    }

    vm = vm_cls(
        args,
        out,
        make=("gpu=virtio", "QEMU_GPU_OPTS=,edid=on,xres=1920,yres=1080"),
    )
    try:
        if not root_shell(vm, args.timeout):
            return False, "wm-ipc-accept-err: no root serial login"
        if not wait_for_session(vm, run_status, args.timeout, out):
            return False, "wm-ipc-accept-err: ferrion-wm session not ready"

        outputs, alive = query_wm_outputs(vm, run_status, args.timeout, out)
        report["initial_alive"] = alive
        report["initial_outputs"] = sorted(outputs.keys())
        if not alive or "Virtual-1" not in outputs:
            return False, f"wm-ipc-accept-err: ferrion-wm not ready at start (alive={alive})"

        write_guest_text(vm, run_status, "/tmp/dh18-phase-a.sh", build_phase_a_script())
        write_guest_text(vm, run_status, "/tmp/dh18-phase-b.sh", build_phase_b_script())

        for r in range(1, PHASE_A_ROUNDS + 1):
            before_errs = read_accept_err_kinds(vm, run_status)
            st, text = run_status(vm, f"/bin/bash /tmp/dh18-phase-a.sh {r}", PHASE_A_SCRIPT_TIMEOUT_S)
            after_errs = read_accept_err_kinds(vm, run_status)
            pc_delta, pc_kinds, oth_delta, oth_kinds = diff_accept_err_kinds(before_errs, after_errs)
            m = PHASE_A_RE.search(text or "")
            if st is None or m is None:
                msg_ub = False
                wm_alive = False
                probe_rc = -1
                probe_hung = True
                probe_json_ok = False
            else:
                msg_ub = int(m.group(2)) == 1
                wm_alive = int(m.group(3)) == 1
                probe_rc = int(m.group(4))
                probe_hung = int(m.group(5)) == 1
                payload = extract_probe_payload(text, "phase_a", r)
                probe_json_ok = probe_rc == 0 and not probe_hung and parse_outputs_json(payload)
            round_ok = wm_alive and probe_json_ok
            phase_a_rounds.append(
                {
                    "round": r,
                    "load1": round(os.getloadavg()[0], 2),
                    "script_rc": st,
                    "msg_ub": msg_ub,
                    "wm_alive": wm_alive,
                    "probe_rc": probe_rc,
                    "probe_hung": probe_hung,
                    "probe_json_ok": probe_json_ok,
                    "per_conn_accept_err_delta": pc_delta,
                    "per_conn_accept_err_kinds": pc_kinds,
                    "other_accept_err_delta": oth_delta,
                    "other_accept_err_kinds": oth_kinds,
                    "passed": round_ok,
                }
            )
            if round_ok:
                report["phase_a_passed"] += 1
            else:
                problems.append(
                    f"phase_a round {r}: msg_ub={msg_ub} wm_alive={wm_alive} "
                    f"probe_rc={probe_rc} probe_hung={probe_hung} probe_json_ok={probe_json_ok}"
                )
            if not wm_alive:
                report["wm_died"] = True
                report["wm_died_phase"] = "phase_a"
                report["wm_died_round"] = r
                break

        if not report["wm_died"]:
            before_errs = read_accept_err_kinds(vm, run_status)
            st, text = run_status(vm, "/bin/bash /tmp/dh18-phase-b.sh", PHASE_B_SCRIPT_TIMEOUT_S)
            after_errs = read_accept_err_kinds(vm, run_status)
            pc_delta, pc_kinds, oth_delta, oth_kinds = diff_accept_err_kinds(before_errs, after_errs)
            rm = RACE_RE.search(text or "")
            bm = PHASE_B_RE.search(text or "")
            if rm is None:
                race_rounds = 0
                race_woken = 0
                race_timed_out = 0
                race_connect_err = -1
                race_err_round = 0
            else:
                race_rounds = int(rm.group(1))
                race_woken = int(rm.group(2))
                race_timed_out = int(rm.group(3))
                race_connect_err = int(rm.group(4))
                race_err_round = int(rm.group(5))
            if st is None or bm is None:
                race_rc = -1
                wm_alive = False
                probe_rc = -1
                probe_hung = True
                probe_json_ok = False
            else:
                race_rc = int(bm.group(1))
                wm_alive = int(bm.group(2)) == 1
                probe_rc = int(bm.group(3))
                probe_hung = int(bm.group(4)) == 1
                payload = extract_probe_payload(text, "phase_b", 1)
                probe_json_ok = probe_rc == 0 and not probe_hung and parse_outputs_json(payload)
            report["phase_b_per_conn_accept_err_total"] = pc_delta
            report["phase_b_per_conn_accept_err_kinds"] = pc_kinds
            report["phase_b_other_accept_err_total"] = oth_delta
            report["phase_b_other_accept_err_kinds"] = oth_kinds
            b_ok = (
                race_rc == 0
                and race_connect_err == 0
                and race_rounds == CLOSE_RACE_ROUNDS
                and wm_alive
                and probe_json_ok
            )
            report["phase_b"] = {
                "load1": round(os.getloadavg()[0], 2),
                "script_rc": st,
                "race_rc": race_rc,
                "rounds": race_rounds,
                "woken": race_woken,
                "timed_out": race_timed_out,
                "connect_err": race_connect_err,
                "err_round": race_err_round,
                "wm_alive": wm_alive,
                "probe_rc": probe_rc,
                "probe_hung": probe_hung,
                "probe_json_ok": probe_json_ok,
                "per_conn_accept_err_delta": pc_delta,
                "per_conn_accept_err_kinds": pc_kinds,
                "other_accept_err_delta": oth_delta,
                "other_accept_err_kinds": oth_kinds,
                "passed": b_ok,
            }
            report["phase_b_passed"] = b_ok
            if not b_ok:
                problems.append(
                    f"phase_b: race_rc={race_rc} rounds={race_rounds}/{CLOSE_RACE_ROUNDS} "
                    f"woken={race_woken} timed_out={race_timed_out} connect_err={race_connect_err} "
                    f"err_round={race_err_round} wm_alive={wm_alive} probe_rc={probe_rc} "
                    f"probe_hung={probe_hung} probe_json_ok={probe_json_ok}"
                )
            if not wm_alive:
                report["wm_died"] = True
                report["wm_died_phase"] = "phase_b"
                report["wm_died_round"] = race_err_round if race_err_round > 0 else race_rounds

        _, wm_log = run_status(
            vm,
            f"/bin/bash -c 'tail -n 120 {WM_LOG_PATH} 2>/dev/null || true'",
            LOG_READ_TIMEOUT_S,
        )
        (out / "ferrion-wm-tail.log").write_text(wm_log or "")
        report["wm_panic_line"] = extract_panic_line(wm_log)
        _, accept_log = run_status(
            vm,
            f"/bin/bash -c 'grep FERRION_IPC_ACCEPT_ERR {WM_LOG_PATH} 2>/dev/null || true'",
            LOG_READ_TIMEOUT_S,
        )
        (out / "ferrion-wm-accept-err.log").write_text(accept_log or "")
    finally:
        vm.close()

    serial_path = out / "serial.log"
    vanished = 0
    if serial_path.is_file():
        serial_text = serial_path.read_bytes().decode("utf-8", "replace")
        vanished = serial_text.count("has vanished")
    report["udsd_vanished_count"] = vanished
    report["load_after"] = list(os.getloadavg())

    if report["phase_b_per_conn_accept_err_total"] < MIN_PER_CONN_ACCEPT_ERRS:
        problems.append(
            f"phase_b per_conn_accept_err_total={report['phase_b_per_conn_accept_err_total']} "
            f"(expected >= {MIN_PER_CONN_ACCEPT_ERRS}, kinds={report['phase_b_per_conn_accept_err_kinds']}, "
            f"other={report['phase_b_other_accept_err_kinds']})"
        )

    ok = (
        not problems
        and not report["wm_died"]
        and report["phase_a_passed"] == PHASE_A_ROUNDS
        and report["phase_b_passed"]
        and report["phase_b_per_conn_accept_err_total"] >= MIN_PER_CONN_ACCEPT_ERRS
    )
    report["passed"] = ok
    (out / "wm-ipc-accept-err.json").write_text(json.dumps(report, indent=2) + "\n")
    pb = report["phase_b"] or {}
    summary = (
        f"phase_a={report['phase_a_passed']}/{PHASE_A_ROUNDS} "
        f"phase_b=(ok={report['phase_b_passed']},rounds={pb.get('rounds')}/{CLOSE_RACE_ROUNDS},"
        f"woken={pb.get('woken')},timed_out={pb.get('timed_out')},"
        f"connect_err={pb.get('connect_err')}@r{pb.get('err_round')}) "
        f"per_conn_accept_err={report['phase_b_per_conn_accept_err_total']} "
        f"({report['phase_b_per_conn_accept_err_kinds']}) "
        f"other_accept_err={report['phase_b_other_accept_err_total']} "
        f"wm_died=({report['wm_died']},{report['wm_died_phase']},{report['wm_died_round']}) "
        f"vanished={vanished} panic={report['wm_panic_line']!r}; "
        f"see {out / 'wm-ipc-accept-err.json'}"
    )
    if not ok:
        return False, f"{summary}; problems={problems[:5]}"
    return True, summary
