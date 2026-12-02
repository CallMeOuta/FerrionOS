import json
import math
import os
import re
import statistics
import tempfile
import time
from fractions import Fraction
from pathlib import Path

from desktop_gpu import parse_json_array
from display_edid_override import (
    poll_wm_outputs,
    query_wm_outputs,
    reboot_to_root,
    write_binary_rle,
)
from display_mode_policy import current_mode_tuple, write_outputs_kdl
from display_modes import set_head_size

PACING_FIXTURES = (
    "refresh-720p-60-120.edid",
    "refresh-1080p-5994-11988.edid",
)
DUAL_BOOT_SIZES = ((640, 480), (640, 480))
INITIAL_WARMUP_S = 4
STEADY_WARMUP_S = 4
STEADY_WINDOW_S = 4
IDLE_WINDOW_S = 3
FRAC_WINDOW_S = 2
VGA_WINDOW_S = 2
INTERVAL_TOL_FRAC = 0.02
TICK_BEAT_FRAMES = 20
COST_LIMIT_FRAC = 0.80
MIN_STEADY_FRAMES = 30
REFRESH_TOL_NS = 1
FLIP_SEQ_COUNT = 41
FLIP_SEQ_INTERVAL_MS = 500
FLIP_SEQ_MAX_COUNT_ERR = 1
WINDOW_POLL_LIMIT = 40
WINDOW_POLL_INTERVAL_S = 0.25
SESSION_POLL_LIMIT = 80
SESSION_POLL_INTERVAL_S = 0.25
WM_LOG_PATH = "/tmp/ferrion-wm.log"
WM_FILTER_RE = "FERRION_FRAME|FERRION_PRESENTER|FERRION_RENDERER|FERRION_MODESET|WARN|ERROR"

EXACT_480P_60 = (25_200, 800, 525)
EXACT_480P_120 = (50_400, 800, 525)
EXACT_1080P_5994 = (148_352, 2200, 1125)
EXACT_1080P_11988 = (296_703, 2200, 1125)


def exact_period_ns(clock_khz, htotal, vtotal):
    frac = Fraction(htotal * vtotal * 1_000_000, clock_khz)
    return (frac.numerator + frac.denominator // 2) // frac.denominator


def summarize(samples):
    ordered = sorted(samples)
    if not ordered:
        return None
    return {
        "p50": round(statistics.median(ordered), 1),
        "mean": round(statistics.mean(ordered), 1),
        "p99": round(ordered[math.ceil(len(ordered) * 0.99) - 1], 1),
        "max": round(ordered[-1], 1),
        "min": round(ordered[0], 1),
        "count": len(ordered),
    }


def run_guest_bash(vm, run_status, script_body, timeout=60):
    script_path = "/tmp/r3-step.sh"
    write_binary_rle(vm, run_status, script_path, script_body.encode("utf-8"))
    return run_status(vm, f"/bin/bash {script_path}", timeout)


def stage_pacing_fixtures(vm, run_status, root):
    status, out = run_status(
        vm,
        "mkdir -p /var/lib/edid-stage /usr/lib/firmware/edid /root/.config/ferrion-wm",
        60,
    )
    if status != 0:
        raise RuntimeError(f"mkdir failed ({status}): {out[-400:]}")
    corpus = Path(root) / "scripts" / "edid-corpus"
    for name in PACING_FIXTURES:
        write_binary_rle(vm, run_status, f"/var/lib/edid-stage/{name}", (corpus / name).read_bytes())


def measure_window(vm, run_status, paths, duration_s):
    lines = []
    for k, p in paths.items():
        lines.append(f'if [ -f "{p}" ]; then S_{k}=$(wc -l < "{p}"); else S_{k}=0; fi')
    lines.append(f"sleep {int(duration_s)}")
    for k, p in paths.items():
        lines.append(f'if [ -f "{p}" ]; then E_{k}=$(wc -l < "{p}"); else E_{k}=0; fi')
    for k in paths:
        lines.append(f'printf "S_{k}=%s E_{k}=%s\\n" "$S_{k}" "$E_{k}"')
    status, out = run_guest_bash(vm, run_status, "\n".join(lines) + "\n", int(duration_s) + 60)
    starts = {key: 0 for key in paths}
    ends = {key: 0 for key in paths}
    if status != 0:
        return starts, ends
    for key in paths:
        ms = re.findall(rf"S_{re.escape(key)}=\s*(\d+)", out)
        me = re.findall(rf"E_{re.escape(key)}=\s*(\d+)", out)
        if ms:
            starts[key] = int(ms[-1])
        if me:
            ends[key] = int(me[-1])
    return starts, ends


def read_line_counts(vm, run_status, paths):
    lines = []
    for key, path in paths.items():
        lines.append(
            f'if [ -f "{path}" ]; then printf "LC_{key}=%s\\n" "$(wc -l < "{path}")"; '
            f'else printf "LC_{key}=0\\n"; fi'
        )
    status, out = run_guest_bash(vm, run_status, "\n".join(lines) + "\n", 30)
    counts = {key: 0 for key in paths}
    if status != 0:
        return counts
    for key in paths:
        matches = re.findall(rf"LC_{re.escape(key)}=\s*(\d+)", out)
        if matches:
            counts[key] = int(matches[-1])
    return counts


def read_log_slice(vm, run_status, path, start_line, end_line, pattern=None):
    if end_line <= start_line:
        return ""
    if pattern:
        body = (
            f'head -n {end_line} "{path}" 2>/dev/null | tail -n +{start_line + 1} '
            f'| grep -E "{pattern}" || true\n'
        )
    else:
        body = f'head -n {end_line} "{path}" 2>/dev/null | tail -n +{start_line + 1} || true\n'
    status, out = run_guest_bash(vm, run_status, body, 120)
    return out if status == 0 else ""


def parse_frames_by_output(text):
    by_output = {}
    for line in text.splitlines():
        if "FERRION_FRAME " not in line:
            continue
        kv = dict(re.findall(r"(\w+)=([\w.-]+)", line.split("FERRION_FRAME ", 1)[1]))
        if "frame" not in kv or "completed_us" not in kv:
            continue
        out_name = kv.get("output", "default")
        row = {"frame": int(kv["frame"]), "completed_us": int(kv["completed_us"])}
        for key in ("started_us", "composite_us", "sync_wait_us", "copy_us", "readback_us", "present_us"):
            if key in kv:
                row[key] = int(kv[key])
        if "mode" in kv:
            row["mode"] = kv["mode"]
        by_output.setdefault(out_name, []).append(row)
    result = {}
    for out_name, rows in sorted(by_output.items()):
        intervals = [
            b["completed_us"] - a["completed_us"]
            for a, b in zip(rows, rows[1:])
            if b["completed_us"] >= a["completed_us"]
        ]
        win_periods = [
            (rows[i + TICK_BEAT_FRAMES]["completed_us"] - rows[i]["completed_us"]) / float(TICK_BEAT_FRAMES)
            for i in range(0, max(0, len(rows) - TICK_BEAT_FRAMES))
            if rows[i + TICK_BEAT_FRAMES]["completed_us"] >= rows[i]["completed_us"]
        ]
        costs = [
            r.get("composite_us", 0) + r.get("readback_us", 0) + r.get("present_us", 0)
            for r in rows
            if "composite_us" in r
        ]
        result[out_name] = {
            "frames": len(rows),
            "interval_us": summarize(intervals),
            "win20_period_us": summarize(win_periods),
            "cost_us": summarize(costs),
            "modes": sorted({r.get("mode", "unknown") for r in rows}),
        }
    return result


def parse_clock_by_output(text):
    by_output = {}
    for line in text.splitlines():
        if "FERRION_FRAME " not in line:
            continue
        kv = dict(re.findall(r"(\w+)=([\w.-]+)", line.split("FERRION_FRAME ", 1)[1]))
        if "output" not in kv or "clock_now_ns" not in kv or "target_ns" not in kv:
            continue
        row = {
            "frame": int(kv.get("frame", "0")),
            "now_ns": int(kv["clock_now_ns"]),
            "target_ns": int(kv["target_ns"]),
            "period_ns": int(kv.get("period_ns", "0")),
        }
        row["lead_ns"] = row["target_ns"] - row["now_ns"]
        by_output.setdefault(kv["output"], []).append(row)
    return by_output


def parse_dd2_present(text):
    rows = []
    for line in text.splitlines():
        m = re.search(
            r"DD2_PRESENT role=(\w+) frame=(\d+) key=(\d+) commit_ns=(\d+) presented_ns=(\d+) output_frame=(\d+)(?:\s+refresh_ns=(\d+))?",
            line,
        )
        if not m:
            continue
        commit_ns = int(m.group(4))
        presented_ns = int(m.group(5))
        rows.append(
            {
                "role": m.group(1),
                "frame": int(m.group(2)),
                "commit_ns": commit_ns,
                "presented_ns": presented_ns,
                "commit_to_present_us": (presented_ns - commit_ns) / 1000.0,
                "output_frame": int(m.group(6)),
                "refresh_ns": int(m.group(7)) if m.group(7) is not None else None,
            }
        )
    return rows


def query_windows(vm, run_status):
    status, out = run_guest_bash(
        vm,
        run_status,
        "source /tmp/ferrion-wm-session\nferrion-wm msg --json windows\n",
        30,
    )
    if status != 0:
        return []
    try:
        return parse_json_array(out)
    except RuntimeError:
        return []


def wait_for_probe_roles(vm, run_status, expected_roles):
    for _ in range(WINDOW_POLL_LIMIT):
        wins = query_windows(vm, run_status)
        ids = {
            w["app_id"].removeprefix("ferrion-desktop-"): w["id"]
            for w in wins
            if (w.get("app_id") or "").startswith("ferrion-desktop-")
        }
        if all(r in ids for r in expected_roles):
            return ids
        time.sleep(WINDOW_POLL_INTERVAL_S)
    raise RuntimeError(f"timed out waiting for probe roles {expected_roles}")


def stop_probes(vm, run_status):
    run_guest_bash(
        vm,
        run_status,
        "for f in /tmp/probe-*.pid; do [ -f \"$f\" ] && kill \"$(cat \"$f\")\" 2>/dev/null || true; rm -f \"$f\"; done\n",
        30,
    )
    time.sleep(0.3)


def start_probe(vm, run_status, role, slow=False):
    slow_flag = " --slow" if slow else ""
    body = (
        "source /tmp/ferrion-wm-session\n"
        f"rm -f /tmp/probe-{role}.log /tmp/probe-{role}.pid\n"
        f"desktop-layout-probe {role}{slow_flag} > /tmp/probe-{role}.log 2>&1 &\n"
        f"echo $! > /tmp/probe-{role}.pid\n"
    )
    status, out = run_guest_bash(vm, run_status, body, 30)
    if status != 0:
        raise RuntimeError(f"failed to start probe {role}: {out[-300:]}")


def stop_wm(vm, run_status):
    body = (
        "if [ -f /tmp/ferrion-wm.pid ]; then\n"
        "  pid=$(cat /tmp/ferrion-wm.pid)\n"
        "  kill \"$pid\" 2>/dev/null || true\n"
        "  for _ in $(seq 1 40); do\n"
        "    kill -0 \"$pid\" 2>/dev/null || break\n"
        "    sleep 0.1\n"
        "  done\n"
        "fi\n"
        "rm -f /tmp/ferrion-wm-session\n"
    )
    run_guest_bash(vm, run_status, body, 30)


def start_wm(vm, run_status, use_gpu=False):
    gpu_val = "1" if use_gpu else "0"
    body = (
        "rm -f /tmp/ferrion-wm-session /tmp/ferrion-wm.log\n"
        f"FERRION_WM_GPU={gpu_val} /bin/bash /usr/lib/ferrion-wm-test-session > /tmp/ferrion-wm-start.log 2>&1 &\n"
    )
    status, out = run_guest_bash(vm, run_status, body, 30)
    if status != 0:
        raise RuntimeError(f"failed to start ferrion-wm: {out[-300:]}")
    for _ in range(SESSION_POLL_LIMIT):
        st, _ = run_guest_bash(vm, run_status, "test -s /tmp/ferrion-wm-session\n", 15)
        if st == 0:
            return
        time.sleep(SESSION_POLL_INTERVAL_S)
    raise RuntimeError("timed out waiting for /tmp/ferrion-wm-session")


def check_head_pacing(label, head_stats, dd2_rows, expected_period_ns, problems):
    expected_period_us = expected_period_ns / 1000.0
    if head_stats is None or head_stats["interval_us"] is None:
        problems.append(f"{label}: no FERRION_FRAME samples")
        return {"ok": False, "reason": "no frames"}
    interval = head_stats["interval_us"]
    win20 = head_stats.get("win20_period_us")
    cost = head_stats["cost_us"]
    cost_p50 = cost["p50"] if cost else 0.0
    cost_limit_us = expected_period_us * COST_LIMIT_FRAC
    if cost_p50 > cost_limit_us:
        msg = (
            f"{label}: frame cost exceeds period "
            f"(cost p50={cost_p50}us > 80% of {expected_period_us:.1f}us; interval p50={interval['p50']}us)"
        )
        problems.append(msg)
        return {
            "ok": False,
            "reason": "frame cost exceeds period",
            "interval_us": interval,
            "win20_period_us": win20,
            "cost_us": cost,
        }
    if interval["count"] < MIN_STEADY_FRAMES:
        problems.append(f"{label}: only {interval['count']} intervals (need >= {MIN_STEADY_FRAMES})")
    measured_us = win20["p50"] if win20 else interval["p50"]
    err_frac = abs(measured_us - expected_period_us) / expected_period_us
    if err_frac > INTERVAL_TOL_FRAC:
        problems.append(
            f"{label}: 20-frame period p50={measured_us}us (frame p50={interval['p50']}us, "
            f"p99={interval['p99']}us, cost p50={cost_p50}us) differs by {err_frac * 100:.2f}% "
            f"from {expected_period_us:.1f}us (> {INTERVAL_TOL_FRAC * 100:.0f}%)"
        )
    refresh_vals = sorted({r["refresh_ns"] for r in dd2_rows if r["refresh_ns"] is not None})
    if not refresh_vals:
        problems.append(f"{label}: no DD2_PRESENT refresh_ns samples")
    else:
        bad = [v for v in refresh_vals if abs(v - expected_period_ns) > REFRESH_TOL_NS]
        if bad:
            problems.append(
                f"{label}: presentation refresh_ns={refresh_vals}, expected {expected_period_ns}±{REFRESH_TOL_NS}"
            )
    return {
        "ok": True,
        "expected_period_ns": expected_period_ns,
        "interval_us": interval,
        "win20_period_us": win20,
        "cost_us": cost,
        "refresh_ns_values": refresh_vals,
        "dd2_count": len(dd2_rows),
    }


def check_frame_clock(clock_rows, expected_period_ns, label, problems):
    if not clock_rows:
        problems.append(f"{label}: no target_ns fields on FERRION_FRAME (frame_clock.presented not wired)")
        return {"ok": False, "samples": 0}
    first = clock_rows[0]
    later = [r for r in clock_rows[1:] if r["lead_ns"] > 0]
    in_period = [r for r in later if 0 < r["lead_ns"] <= expected_period_ns + 500_000]
    if not in_period:
        problems.append(
            f"{label}: frame_clock target_ns never advanced to now+period after first presentation "
            f"(first lead={first['lead_ns']}ns, max later lead={max((r['lead_ns'] for r in clock_rows[1:]), default=0)}ns)"
        )
        return {"ok": False, "samples": len(clock_rows), "first_lead_ns": first["lead_ns"]}
    return {
        "ok": True,
        "samples": len(clock_rows),
        "first_lead_ns": first["lead_ns"],
        "later_lead_p50_ns": int(statistics.median(r["lead_ns"] for r in in_period)),
        "period_ns": expected_period_ns,
    }


def run_dual_720p_case(args, out, vm_cls, root_shell, run_status, login, root, problems):
    rec = {"load_before": list(os.getloadavg())}
    dual_out = out / "dual-720p"
    dual_out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="r3-dual-vnc-") as tmp:
        sockets = [Path(tmp) / f"head{head}.sock" for head in range(2)]
        flags = " ".join(
            f"-vnc unix:{path},display=gpu0,head={head}" for head, path in enumerate(sockets)
        )
        vm = vm_cls(args, dual_out, qemu_flags=flags, make=("gpu=multi",))
        try:
            for path, size in zip(sockets, DUAL_BOOT_SIZES):
                set_head_size(path, *size)
            if not root_shell(vm, args.timeout):
                problems.append("dual-720p: root shell unavailable")
                return rec
            stage_pacing_fixtures(vm, run_status, root)
            run_status(
                vm,
                "cp /var/lib/edid-stage/refresh-720p-60-120.edid /usr/lib/firmware/edid/Virtual-1.edid "
                "&& cp /var/lib/edid-stage/refresh-720p-60-120.edid /usr/lib/firmware/edid/Virtual-2.edid",
                60,
            )
            write_outputs_kdl(
                vm,
                run_status,
                'output "Virtual-1" {\n    mode "640x480@60"\n}\noutput "Virtual-2" {\n    mode "640x480@120"\n}\n',
            )
            reboot_to_root(vm, login, args.timeout)
            outputs, ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                dual_out,
                lambda o: (
                    current_mode_tuple(o.get("Virtual-1", {})) == (640, 480, 60000)
                    and current_mode_tuple(o.get("Virtual-2", {})) == (640, 480, 120000)
                ),
            )
            rec["initial_modes"] = {
                "Virtual-1": current_mode_tuple(outputs.get("Virtual-1", {})),
                "Virtual-2": current_mode_tuple(outputs.get("Virtual-2", {})),
            }
            if not ok:
                problems.append(f"dual-60-120: unexpected initial modes {rec['initial_modes']}")
                return rec

            start_probe(vm, run_status, "files")
            start_probe(vm, run_status, "editor")
            ids = wait_for_probe_roles(vm, run_status, ("files", "editor"))
            run_guest_bash(
                vm,
                run_status,
                "source /tmp/ferrion-wm-session\n"
                f"ferrion-wm msg action focus-window --id {ids['editor']}\n"
                "ferrion-wm msg action move-window-to-monitor-right\n",
                30,
            )
            time.sleep(INITIAL_WARMUP_S)

            start_counts, end_counts = measure_window(
                vm,
                run_status,
                {"wm": WM_LOG_PATH, "f": "/tmp/probe-files.log", "e": "/tmp/probe-editor.log"},
                STEADY_WINDOW_S,
            )

            wm_slice = read_log_slice(vm, run_status, WM_LOG_PATH, start_counts["wm"], end_counts["wm"], WM_FILTER_RE)
            f_slice = read_log_slice(vm, run_status, "/tmp/probe-files.log", start_counts["f"], end_counts["f"], "DD2_PRESENT")
            e_slice = read_log_slice(vm, run_status, "/tmp/probe-editor.log", start_counts["e"], end_counts["e"], "DD2_PRESENT")

            frames = parse_frames_by_output(wm_slice)
            clocks = parse_clock_by_output(wm_slice)
            p60 = exact_period_ns(*EXACT_480P_60)
            p120 = exact_period_ns(*EXACT_480P_120)
            rec["steady_60_120"] = {
                "Virtual-1": check_head_pacing(
                    "dual-60-120 Virtual-1@60", frames.get("Virtual-1"), parse_dd2_present(f_slice), p60, problems
                ),
                "Virtual-2": check_head_pacing(
                    "dual-60-120 Virtual-2@120", frames.get("Virtual-2"), parse_dd2_present(e_slice), p120, problems
                ),
                "frame_clock_v2": check_frame_clock(
                    clocks.get("Virtual-2", []), p120, "dual-60-120 Virtual-2 frame_clock", problems
                ),
            }

            run_guest_bash(
                vm,
                run_status,
                "source /tmp/ferrion-wm-session\nferrion-wm msg output Virtual-2 mode 640x480@60\n",
                30,
            )
            poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                dual_out,
                lambda o: current_mode_tuple(o.get("Virtual-2", {})) == (640, 480, 60000),
            )
            time.sleep(STEADY_WARMUP_S)
            s2, e2 = measure_window(
                vm,
                run_status,
                {"wm": WM_LOG_PATH, "e": "/tmp/probe-editor.log"},
                STEADY_WINDOW_S,
            )
            frames2 = parse_frames_by_output(read_log_slice(vm, run_status, WM_LOG_PATH, s2["wm"], e2["wm"], WM_FILTER_RE))
            e_slice2 = read_log_slice(vm, run_status, "/tmp/probe-editor.log", s2["e"], e2["e"], "DD2_PRESENT")
            rec["switch_v2_to_60"] = check_head_pacing(
                "dual-60-120 switch Virtual-2->60", frames2.get("Virtual-2"), parse_dd2_present(e_slice2), p60, problems
            )

            run_guest_bash(
                vm,
                run_status,
                "source /tmp/ferrion-wm-session\nferrion-wm msg output Virtual-2 mode 640x480@120\n",
                30,
            )
            poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                dual_out,
                lambda o: current_mode_tuple(o.get("Virtual-2", {})) == (640, 480, 120000),
            )
            time.sleep(STEADY_WARMUP_S)
            s3, e3 = measure_window(
                vm,
                run_status,
                {"wm": WM_LOG_PATH, "e": "/tmp/probe-editor.log"},
                STEADY_WINDOW_S,
            )
            frames3 = parse_frames_by_output(read_log_slice(vm, run_status, WM_LOG_PATH, s3["wm"], e3["wm"], WM_FILTER_RE))
            e_slice3 = read_log_slice(vm, run_status, "/tmp/probe-editor.log", s3["e"], e3["e"], "DD2_PRESENT")
            rec["switch_v2_back_120"] = check_head_pacing(
                "dual-60-120 switch Virtual-2->120", frames3.get("Virtual-2"), parse_dd2_present(e_slice3), p120, problems
            )

            stop_probes(vm, run_status)
            start_probe(vm, run_status, "terminal", slow=True)
            slow_ids = wait_for_probe_roles(vm, run_status, ("terminal",))
            run_guest_bash(
                vm,
                run_status,
                "source /tmp/ferrion-wm-session\n"
                f"ferrion-wm msg action focus-window --id {slow_ids['terminal']}\n"
                "ferrion-wm msg action move-window-to-monitor-right\n",
                30,
            )
            time.sleep(0.5)
            ts, te = measure_window(vm, run_status, {"t": "/tmp/probe-terminal.log"}, IDLE_WINDOW_S)
            t_rows = parse_dd2_present(read_log_slice(vm, run_status, "/tmp/probe-terminal.log", ts["t"], te["t"], "DD2_PRESENT"))
            c2p = summarize([r["commit_to_present_us"] for r in t_rows])
            rec["idle_resume_v2"] = {"commit_to_present_us": c2p, "samples": len(t_rows)}
            if c2p is None or c2p["count"] < 5:
                problems.append(f"idle-resume Virtual-2: too few samples ({len(t_rows)})")
            elif c2p["p50"] > (p120 / 1000.0):
                problems.append(
                    f"idle-resume Virtual-2: commit_to_present p50={c2p['p50']}us > 1 period ({p120 / 1000.0:.1f}us)"
                )
            stop_probes(vm, run_status)
        finally:
            vm.close()
    rec["load_after"] = list(os.getloadavg())
    return rec


def run_fractional_and_flip_seq_case(args, out, vm_cls, root_shell, run_status, login, root, problems):
    rec = {"load_before": list(os.getloadavg())}
    frac_out = out / "fractional-11988"
    frac_out.mkdir(parents=True, exist_ok=True)
    vm = vm_cls(args, frac_out, make=("gpu=virtio",))
    try:
        if not root_shell(vm, args.timeout):
            problems.append("fractional-11988: root shell unavailable")
            return rec
        stage_pacing_fixtures(vm, run_status, root)
        run_status(
            vm,
            "cp /var/lib/edid-stage/refresh-1080p-5994-11988.edid /usr/lib/firmware/edid/Virtual-1.edid",
            60,
        )
        write_outputs_kdl(vm, run_status, 'output "Virtual-1" {\n    mode "1920x1080@59.94"\n}\n')
        reboot_to_root(vm, login, args.timeout)

        outputs, _ = poll_wm_outputs(
            vm,
            run_status,
            args.timeout,
            frac_out,
            lambda o: current_mode_tuple(o.get("Virtual-1", {})) == (1920, 1080, 59940),
        )
        rec["mode_5994"] = current_mode_tuple(outputs.get("Virtual-1", {}))
        start_probe(vm, run_status, "files")
        wait_for_probe_roles(vm, run_status, ("files",))
        time.sleep(0.8)
        fs, fe = measure_window(vm, run_status, {"f": "/tmp/probe-files.log"}, FRAC_WINDOW_S)
        rows_5994 = parse_dd2_present(read_log_slice(vm, run_status, "/tmp/probe-files.log", fs["f"], fe["f"], "DD2_PRESENT"))
        expected_5994_ns = exact_period_ns(*EXACT_1080P_5994)
        vals_5994 = sorted({r["refresh_ns"] for r in rows_5994 if r["refresh_ns"] is not None})
        rec["fractional_5994_refresh"] = {
            "expected_ns": expected_5994_ns,
            "observed_ns": vals_5994,
            "samples": len(rows_5994),
        }
        if not vals_5994 or any(abs(v - expected_5994_ns) > REFRESH_TOL_NS for v in vals_5994):
            problems.append(
                f"fractional-59.94: DD2_PRESENT refresh_ns={vals_5994}, expected {expected_5994_ns}±{REFRESH_TOL_NS}"
            )

        run_guest_bash(
            vm,
            run_status,
            "source /tmp/ferrion-wm-session\nferrion-wm msg output Virtual-1 mode 1920x1080@119.88\n",
            30,
        )
        poll_wm_outputs(
            vm,
            run_status,
            args.timeout,
            frac_out,
            lambda o: current_mode_tuple(o.get("Virtual-1", {})) == (1920, 1080, 119880),
        )
        time.sleep(0.8)
        ws, we = measure_window(vm, run_status, {"wm": WM_LOG_PATH}, FRAC_WINDOW_S)
        frames_1080 = parse_frames_by_output(read_log_slice(vm, run_status, WM_LOG_PATH, ws["wm"], we["wm"], WM_FILTER_RE))
        rec["diag_1080p_cpu_11988"] = frames_1080.get("Virtual-1")

        stop_probes(vm, run_status)
        stop_wm(vm, run_status)
        st_flip, out_flip = run_status(
            vm,
            f"display-drm-probe --flip-seq {FLIP_SEQ_COUNT} --interval-ms {FLIP_SEQ_INTERVAL_MS} --mode-idx 1",
            120,
        )
        m_mode = re.search(
            r"FLIP_MODE conn=(\d+) crtc=(\d+) idx=(\d+) (\d+)x(\d+) clock=(\d+) htotal=(\d+) vtotal=(\d+) vrefresh=(\d+)",
            out_flip,
        )
        seq_rows = [
            (int(i), int(seq), int(sec) * 1_000_000 + int(usec))
            for i, seq, sec, usec in re.findall(
                r"FLIP_SEQ idx=(\d+) seq=(\d+) tv_sec=(\d+) tv_usec=(\d+)",
                out_flip,
            )
        ]
        flip_rec = {"exit_status": st_flip, "samples": len(seq_rows)}
        if m_mode and len(seq_rows) >= 2:
            clk = int(m_mode.group(6))
            ht = int(m_mode.group(7))
            vt = int(m_mode.group(8))
            vref = int(m_mode.group(9))
            dseq = seq_rows[-1][1] - seq_rows[0][1]
            dt_us = seq_rows[-1][2] - seq_rows[0][2]
            exact_p_ns = Fraction(ht * vt * 1_000_000, clk)
            expected_dseq = float(Fraction(dt_us * 1_000, 1) / exact_p_ns)
            count_err = abs(dseq - expected_dseq)
            observed_hz = (dseq * 1_000_000.0 / dt_us) if dt_us > 0 else 0.0
            flip_rec.update(
                {
                    "clock_khz": clk,
                    "htotal": ht,
                    "vtotal": vt,
                    "vrefresh": vref,
                    "dt_us": dt_us,
                    "dseq": dseq,
                    "expected_dseq": round(expected_dseq, 3),
                    "count_err": round(count_err, 3),
                    "observed_hz": round(observed_hz, 3),
                }
            )
            if count_err > FLIP_SEQ_MAX_COUNT_ERR:
                problems.append(
                    f"flip-seq 119.88Hz: dseq={dseq} vs exact {expected_dseq:.2f} "
                    f"(err={count_err:.2f} > {FLIP_SEQ_MAX_COUNT_ERR}, observed={observed_hz:.3f}Hz)"
                )
        else:
            problems.append(f"flip-seq 119.88Hz: probe failed (status={st_flip}, samples={len(seq_rows)})")
        rec["flip_seq_11988"] = flip_rec
    finally:
        vm.close()
    rec["load_after"] = list(os.getloadavg())
    return rec


def run_dirtyfb_vga_case(args, out, vm_cls, root_shell, run_status, problems):
    rec = {"load_before": list(os.getloadavg())}
    vga_out = out / "dirtyfb-vga"
    vga_out.mkdir(parents=True, exist_ok=True)
    vm = vm_cls(args, vga_out, make=("gpu=vga",))
    try:
        if not root_shell(vm, args.timeout):
            problems.append("dirtyfb-vga: root shell unavailable")
            return rec
        outputs, alive = query_wm_outputs(vm, run_status, args.timeout, vga_out)
        first_out_name = next(iter(outputs.keys()), None)
        first_out = outputs.get(first_out_name) if first_out_name else None
        mode_tuple = current_mode_tuple(first_out) if first_out else None
        rec["vga_output"] = first_out_name
        rec["vga_mode"] = mode_tuple
        rec["wm_alive"] = alive
        start_probe(vm, run_status, "files")
        wait_for_probe_roles(vm, run_status, ("files",))
        time.sleep(0.8)
        vs, ve = measure_window(vm, run_status, {"f": "/tmp/probe-files.log", "wm": WM_LOG_PATH}, VGA_WINDOW_S)
        rows = parse_dd2_present(read_log_slice(vm, run_status, "/tmp/probe-files.log", vs["f"], ve["f"], "DD2_PRESENT"))
        wm_hdr = read_log_slice(vm, run_status, WM_LOG_PATH, 0, 200, "FERRION_PRESENTER|FERRION_RENDERER")
        wm_vga = read_log_slice(vm, run_status, WM_LOG_PATH, vs["wm"], ve["wm"], "FERRION_FRAME")
        presenter_match = re.search(r"FERRION_PRESENTER\s+mode=(\w+)", wm_hdr)
        presenter_mode = presenter_match.group(1) if presenter_match else None
        refresh_vals = sorted({r["refresh_ns"] for r in rows if r["refresh_ns"] is not None})
        rec["presenter_mode"] = presenter_mode
        rec["refresh_ns_values"] = refresh_vals
        rec["samples"] = len(rows)
        if presenter_mode != "dirtyfb":
            problems.append(f"dirtyfb-vga: expected presenter mode=dirtyfb, got {presenter_mode!r}")
        if not mode_tuple or mode_tuple[2] <= 0:
            problems.append(f"dirtyfb-vga: invalid VGA mode {mode_tuple!r}")
        else:
            expected_ns = (1_000_000_000_000 + mode_tuple[2] // 2) // mode_tuple[2]
            rec["expected_ns_approx"] = expected_ns
            if not refresh_vals or any(v <= 0 or abs(v - expected_ns) > 500 for v in refresh_vals):
                problems.append(
                    f"dirtyfb-vga: DD2_PRESENT refresh_ns={refresh_vals}, expected non-zero near {expected_ns}"
                )
            if first_out_name:
                clocks = parse_clock_by_output(wm_vga)
                rec["frame_clock"] = check_frame_clock(
                    clocks.get(first_out_name, []), expected_ns, f"dirtyfb-vga {first_out_name} frame_clock", problems
                )
        stop_probes(vm, run_status)
    finally:
        vm.close()
    rec["load_after"] = list(os.getloadavg())
    return rec


def run_venus_diag_case(args, out, vm_cls, root_shell, run_status, login, root):
    rec = {"load_before": list(os.getloadavg())}
    venus_out = out / "venus-diag"
    venus_out.mkdir(parents=True, exist_ok=True)
    vm = vm_cls(args, venus_out, make=("gpu=venus",))
    try:
        if not root_shell(vm, args.timeout):
            rec["error"] = "root shell unavailable"
            return rec
        stage_pacing_fixtures(vm, run_status, root)
        run_status(
            vm,
            "cp /var/lib/edid-stage/refresh-720p-60-120.edid /usr/lib/firmware/edid/Virtual-1.edid",
            60,
        )
        write_outputs_kdl(vm, run_status, 'output "Virtual-1" {\n    mode "1280x720@120"\n}\n')
        reboot_to_root(vm, login, args.timeout)
        stop_wm(vm, run_status)
        start_wm(vm, run_status, use_gpu=True)
        poll_wm_outputs(
            vm,
            run_status,
            args.timeout,
            venus_out,
            lambda o: current_mode_tuple(o.get("Virtual-1", {})) == (1280, 720, 120000),
        )
        start_probe(vm, run_status, "files")
        wait_for_probe_roles(vm, run_status, ("files",))
        time.sleep(STEADY_WARMUP_S)
        ws, we = measure_window(vm, run_status, {"wm": WM_LOG_PATH}, STEADY_WINDOW_S)
        hdr = read_log_slice(vm, run_status, WM_LOG_PATH, 0, 200, "FERRION_RENDERER|FERRION_PRESENTER")
        frames = parse_frames_by_output(read_log_slice(vm, run_status, WM_LOG_PATH, ws["wm"], we["wm"], WM_FILTER_RE))
        rec["header"] = hdr.strip().splitlines()[:4]
        rec["Virtual-1"] = frames.get("Virtual-1")
        stop_probes(vm, run_status)
    except Exception as exc:
        rec["error"] = str(exc)
    finally:
        vm.close()
    rec["load_after"] = list(os.getloadavg())
    return rec


def run_display_pacing(args, out, vm_cls, root_shell, run_status, login, root):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    problems = []
    report = {
        "load_before": list(os.getloadavg()),
        "cases": {},
        "problems": problems,
    }
    report["cases"]["dual_720p_60_120"] = run_dual_720p_case(
        args, out, vm_cls, root_shell, run_status, login, root, problems
    )
    report["cases"]["fractional_and_flip_seq"] = run_fractional_and_flip_seq_case(
        args, out, vm_cls, root_shell, run_status, login, root, problems
    )
    report["cases"]["dirtyfb_vga"] = run_dirtyfb_vga_case(
        args, out, vm_cls, root_shell, run_status, problems
    )
    if os.environ.get("DISPLAY_PACING_PROBE_VENUS") == "1":
        report["cases"]["venus_diag"] = run_venus_diag_case(
            args, out, vm_cls, root_shell, run_status, login, root
        )
    report["load_after"] = list(os.getloadavg())
    (out / "display-pacing.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    dual = report["cases"]["dual_720p_60_120"].get("steady_60_120", {})
    v1 = dual.get("Virtual-1", {})
    v2 = dual.get("Virtual-2", {})
    v1_i = (v1.get("interval_us") or {}).get("p50")
    v1_w = (v1.get("win20_period_us") or {}).get("p50")
    v1_p99 = (v1.get("interval_us") or {}).get("p99")
    v1_c = (v1.get("cost_us") or {}).get("p50")
    v2_i = (v2.get("interval_us") or {}).get("p50")
    v2_w = (v2.get("win20_period_us") or {}).get("p50")
    v2_p99 = (v2.get("interval_us") or {}).get("p99")
    v2_c = (v2.get("cost_us") or {}).get("p50")
    summary_text = (
        f"V1@60 win20={v1_w}us p50={v1_i}us p99={v1_p99}us(cost={v1_c}us), "
        f"V2@120 win20={v2_w}us p50={v2_i}us p99={v2_p99}us(cost={v2_c}us); "
        f"problems={len(problems)}; see {out / 'display-pacing.json'}"
    )
    if problems:
        return False, summary_text + " | " + "; ".join(problems[:6])
    return True, summary_text
