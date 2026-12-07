import json
import os
import re
import time
import tempfile
from pathlib import Path

from desktop_gpu import wait_for_session
from display_mode_policy import open_qmp, query_wm_outputs, write_binary_rle
from wm_display_modes import poll_window_open

WM_LOG_PATH = "/tmp/ferrion-wm.log"
PROBE_LOG_PATH = "/tmp/i08-files.log"
QMP_ABS_MAX = 32767
MOTION_BATCHES = 40
MOVES_PER_BATCH = 50
HIGH_WATER_KEY_REPS = 600
MAX_DRAIN_WAIT_S = 45.0
MAX_POLL_RETRIES = 40
POLL_INTERVAL_S = 0.25
FINAL_POINTER_TOL_PX = 24.0

INTERLEAVED_KEYS = (
    ("a", 30),
    ("b", 48),
    ("c", 46),
    ("d", 32),
    ("e", 18),
)
BURST_KEY = ("f", 33)
SENTINEL_KEY = ("ret", 28)

KEY_EVENT_RE = re.compile(r"DD2_INPUT_KEY\s+code=(\d+)\s+pressed=(\d+)")
BTN_EVENT_RE = re.compile(r"DD2_INPUT_BTN\s+button=(\d+)\s+pressed=(\d+)\s+x=([0-9.-]+)\s+y=([0-9.-]+)")
STATE_EVENT_RE = re.compile(r"DD2_INPUT_STATE\s+x=([0-9.-]+)\s+y=([0-9.-]+)\s+moves=(\d+)")
QUEUE_LOG_RE = re.compile(r"input queue coalesced=(\d+)\s+pauses=(\d+)\s+resumes=(\d+)")


def abs_event(fx, fy):
    return (
        "input-send-event",
        {
            "events": [
                {"type": "abs", "data": {"axis": "x", "value": int(QMP_ABS_MAX * fx)}},
                {"type": "abs", "data": {"axis": "y", "value": int(QMP_ABS_MAX * fy)}},
            ]
        },
    )


def key_events(qcode):
    return [
        (
            "input-send-event",
            {"events": [{"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": qcode}}}]},
        ),
        (
            "input-send-event",
            {"events": [{"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": qcode}}}]},
        ),
    ]


def btn_events(button="left"):
    return [
        (
            "input-send-event",
            {"events": [{"type": "btn", "data": {"down": True, "button": button}}]},
        ),
        (
            "input-send-event",
            {"events": [{"type": "btn", "data": {"down": False, "button": button}}]},
        ),
    ]


def wm_alive(vm, run_status):
    st, _ = run_status(
        vm,
        "bash -c 'test -f /tmp/ferrion-wm.pid && kill -0 $(cat /tmp/ferrion-wm.pid)'",
        30,
    )
    return st == 0


def run_wm_input_flood(args, out, vm_cls, root_shell, run_status):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    problems = []
    report = {
        "load_before": list(os.getloadavg()),
        "overflow_detected": False,
        "problems": problems,
    }

    with tempfile.TemporaryDirectory(prefix="ferrion-input-flood-") as qmp_dir:
        qmp_path = Path(qmp_dir) / "qmp.sock"
        vm = vm_cls(
            args,
            out,
            qemu_flags=f"-qmp unix:{qmp_path},server=on,wait=off",
            make=("gpu=virtio", "QEMU_GPU_OPTS=,edid=on,xres=3840,yres=2160"),
        )
        qmp_sock = None
        try:
            qmp_sock, _stream, qmp_send, qmp_send_batch = open_qmp(qmp_path, args.timeout)
            if not root_shell(vm, args.timeout):
                return False, "wm-input-flood: no root serial login"
            if not wait_for_session(vm, run_status, args.timeout, out):
                return False, "wm-input-flood: ferrion-wm session not ready"

            outputs, alive = query_wm_outputs(vm, run_status, args.timeout, out)
            v1 = outputs.get("Virtual-1", {})
            logical = v1.get("logical") or {}
            lw = float(logical.get("width") or 3840)
            lh = float(logical.get("height") or 2160)
            report["initial_alive"] = alive
            report["logical"] = logical
            if not alive:
                return False, "wm-input-flood: ferrion-wm not alive at start"

            run_status(
                vm,
                "bash -c 'source /tmp/ferrion-wm-session; rm -f /tmp/i08-anim.stop; "
                f"FERRION_PROBE_LOG_INPUT=1 desktop-layout-probe files > {PROBE_LOG_PATH} 2>&1 & echo $! > /tmp/i08-files.pid; "
                "desktop-layout-probe editor > /tmp/i08-editor.log 2>&1 & echo $! > /tmp/i08-editor.pid'",
                60,
            )
            win = poll_window_open(vm, run_status, args.timeout, "ferrion-desktop-files")
            report["window"] = win
            if win is None:
                return False, "wm-input-flood: files probe window did not open"

            layout = (win.get("layout") or {})
            pos = layout.get("tile_pos_in_workspace_view") or [12.0, 56.0]
            size = layout.get("tile_size") or [409.0, 1000.0]
            wx0 = float(pos[0])
            wy0 = float(pos[1])
            ww = float(size[0])
            wh = float(size[1])

            cx_fx = (wx0 + ww * 0.5) / lw
            cy_fy = (wy0 + wh * 0.5) / lh
            qmp_send_batch([abs_event(cx_fx, cy_fy)] + btn_events("left"))
            time.sleep(0.4)

            anim_script = (
                "#!/bin/bash\n"
                "source /tmp/ferrion-wm-session\n"
                "i=0\n"
                "while [ $i -lt 200 ] && [ ! -f /tmp/i08-anim.stop ]; do\n"
                "  i=$((i + 1))\n"
                "  w=$((420 + (i % 5) * 40))\n"
                '  ferrion-wm msg action set-column-width "$w" >/dev/null 2>&1 || break\n'
                "done\n"
            )
            write_binary_rle(vm, run_status, "/tmp/i08-anim.sh", anim_script.encode("utf-8"))
            run_status(vm, "/bin/bash -c '/bin/bash /tmp/i08-anim.sh > /tmp/i08-anim.log 2>&1 &'", 30)
            time.sleep(0.15)

            moves_sent = 0
            key_idx = 0
            click_points = (
                ((wx0 + ww * 0.35) / lw, (wy0 + wh * 0.35) / lh),
                ((wx0 + ww * 0.65) / lw, (wy0 + wh * 0.65) / lh),
            )
            for batch in range(MOTION_BATCHES):
                cmds = []
                for step in range(MOVES_PER_BATCH):
                    t = ((batch * MOVES_PER_BATCH + step) % 100) / 100.0
                    fx = (wx0 + 24.0 + (ww - 48.0) * t) / lw
                    fy = (wy0 + 24.0 + (wh - 48.0) * ((step % 25) / 25.0)) / lh
                    cmds.append(abs_event(fx, fy))
                    moves_sent += 1
                if batch in (5, 12, 20, 28, 35) and key_idx < len(INTERLEAVED_KEYS):
                    cmds.extend(key_events(INTERLEAVED_KEYS[key_idx][0]))
                    key_idx += 1
                if batch == 15:
                    cmds.append(abs_event(*click_points[0]))
                    cmds.extend(btn_events("left"))
                if batch == 30:
                    cmds.append(abs_event(*click_points[1]))
                    cmds.extend(btn_events("left"))
                qmp_send_batch(cmds)

            final_rel_x = ww * 0.72
            final_rel_y = wh * 0.62
            final_fx = (wx0 + final_rel_x) / lw
            final_fy = (wy0 + final_rel_y) / lh
            qmp_send_batch([abs_event(final_fx, final_fy)] + key_events(SENTINEL_KEY[0]))

            run_status(vm, "touch /tmp/i08-anim.stop", 30)
            run_status(
                vm,
                "/bin/bash -c 'test -f /tmp/ferrion-wm.pid && kill -STOP $(cat /tmp/ferrion-wm.pid)'",
                30,
            )
            burst_cmds = []
            for _ in range(HIGH_WATER_KEY_REPS):
                burst_cmds.extend(key_events(BURST_KEY[0]))
            for idx in range(0, len(burst_cmds), 40):
                qmp_send_batch(burst_cmds[idx : idx + 40])
                time.sleep(0.015)
            run_status(
                vm,
                "/bin/bash -c 'test -f /tmp/ferrion-wm.pid && kill -CONT $(cat /tmp/ferrion-wm.pid)'",
                30,
            )
            time.sleep(0.3)
            qmp_send_batch(key_events(SENTINEL_KEY[0]))

            drain_deadline = time.monotonic() + MAX_DRAIN_WAIT_S
            while time.monotonic() < drain_deadline:
                if not wm_alive(vm, run_status):
                    break
                _, state_cnt = run_status(
                    vm,
                    f"/bin/bash -c 'grep -c DD2_INPUT_STATE {PROBE_LOG_PATH} 2>/dev/null || echo 0'",
                    30,
                )
                lines = [l.strip() for l in state_cnt.splitlines() if l.strip().isdigit()]
                if lines and int(lines[-1]) >= 2:
                    break
                time.sleep(0.5)
            time.sleep(0.5)

            alive_after = wm_alive(vm, run_status)
            _, wm_log_err = run_status(
                vm,
                f"/bin/bash -c 'grep -E \"input queue|input reader failed|frame presentation failed|ERROR\" {WM_LOG_PATH} 2>/dev/null || true'",
                60,
            )
            _, probe_log = run_status(
                vm,
                f"/bin/bash -c 'cat {PROBE_LOG_PATH} 2>/dev/null || true'",
                60,
            )
            (out / "wm-errors.log").write_text(wm_log_err)
            (out / "probe.log").write_text(probe_log)

            overflow = "input queue overflow" in wm_log_err
            report["overflow_detected"] = overflow
            report["alive_after"] = alive_after
            report["moves_sent"] = moves_sent
            report["high_water_keys_sent"] = HIGH_WATER_KEY_REPS
            report["wm_error_lines"] = [l.strip() for l in wm_log_err.splitlines() if l.strip()]

            if overflow:
                problems.append("ferrion-wm hit input queue overflow")
            if not alive_after:
                problems.append("ferrion-wm died during input flood")

            keys_pressed = [
                int(m.group(1))
                for m in KEY_EVENT_RE.finditer(probe_log)
                if int(m.group(2)) == 1
            ]
            btns_pressed = [
                (int(m.group(1)), float(m.group(3)), float(m.group(4)))
                for m in BTN_EVENT_RE.finditer(probe_log)
                if int(m.group(2)) == 1
            ]
            states = [
                (float(m.group(1)), float(m.group(2)), int(m.group(3)))
                for m in STATE_EVENT_RE.finditer(probe_log)
            ]
            queue_logs = [
                (int(m.group(1)), int(m.group(2)), int(m.group(3)))
                for m in QUEUE_LOG_RE.finditer(wm_log_err)
            ]

            expected_interleaved = [code for _, code in INTERLEAVED_KEYS]
            got_interleaved = [c for c in keys_pressed if c in expected_interleaved]
            burst_count = sum(1 for c in keys_pressed if c == BURST_KEY[1])

            report["probe"] = {
                "interleaved_keys_expected": expected_interleaved,
                "interleaved_keys_got": got_interleaved,
                "burst_keys_got": burst_count,
                "burst_keys_expected": HIGH_WATER_KEY_REPS,
                "buttons_pressed_count": len(btns_pressed),
                "states": states,
                "expected_final_surface_pos": [round(final_rel_x, 1), round(final_rel_y, 1)],
                "queue_log_counts": queue_logs,
            }

            if got_interleaved != expected_interleaved:
                problems.append(f"interleaved keys mismatch: got {got_interleaved} != {expected_interleaved}")
            if burst_count != HIGH_WATER_KEY_REPS:
                problems.append(f"burst key count {burst_count} != {HIGH_WATER_KEY_REPS}")
            if len(btns_pressed) < 2:
                problems.append(f"expected >= 2 flood button clicks, got {len(btns_pressed)}")
            if not states:
                problems.append("no DD2_INPUT_STATE sentinel logged by probe client")
            else:
                fx_got, fy_got, _moves_got = states[-1]
                if (
                    abs(fx_got - final_rel_x) > FINAL_POINTER_TOL_PX
                    or abs(fy_got - final_rel_y) > FINAL_POINTER_TOL_PX
                ):
                    problems.append(
                        f"final pointer ({fx_got:.1f},{fy_got:.1f}) != expected ({final_rel_x:.1f},{final_rel_y:.1f})"
                    )
            if not queue_logs or max(c[0] for c in queue_logs) == 0:
                problems.append(f"expected coalescing summary log, got {queue_logs}")
            if not queue_logs or max(c[1] for c in queue_logs) < 1 or max(c[2] for c in queue_logs) < 1:
                problems.append(f"expected high-water pause/resume cycle (pauses>=1, resumes>=1), got {queue_logs}")

            run_status(
                vm,
                "/bin/bash -c 'for p in /tmp/i08-files.pid /tmp/i08-editor.pid; do "
                "if [ -f \"$p\" ]; then read pid < \"$p\"; kill \"$pid\" 2>/dev/null || true; rm -f \"$p\"; fi; done'",
                30,
            )
        finally:
            if qmp_sock is not None:
                try:
                    qmp_sock.close()
                except Exception:
                    pass
            vm.close()

    report["load_after"] = list(os.getloadavg())
    report_path = out / "wm-input-flood.json"
    report_path.write_text(json.dumps(report, indent=2) + "\n")
    if problems:
        return (
            False,
            f"overflow={report['overflow_detected']} alive={report.get('alive_after')} "
            f"problems={len(problems)}: {'; '.join(problems[:4])}; see {report_path}",
        )
    return (
        True,
        f"alive=True overflow=False keys={len(expected_interleaved)}+{burst_count}/{HIGH_WATER_KEY_REPS} "
        f"buttons={len(btns_pressed)} queue={queue_logs}; see {report_path}",
    )
