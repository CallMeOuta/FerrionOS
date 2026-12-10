import json
import os
import re
import shlex
import time
from pathlib import Path

from desktop_gpu import (
    STOP_POLL_INTERVAL_S,
    STOP_POLL_LIMIT,
    WINDOW_POLL_LIMIT,
    open_vm_and_shell,
    parse_json_array,
    read_wm_pid,
    wait_for_session,
)

WM_LOG_PATH = "/tmp/ferrion-wm.log"
PROBE_LOG_PATH = "/tmp/cc-files.log"
TRACE_EVENTS = ("virtio_gpu_cmd_ctx_submit", "virtio_gpu_cmd_set_scanout_blob")
QMP_ABS_MAX = 32767
FRAME_POLL_LIMIT = 80
FRAME_POLL_INTERVAL_S = 0.15
PROBE_POLL_LIMIT = 40
PROBE_POLL_INTERVAL_S = 0.15
STATIONARY_FRAMES = 20
PHASE_FRAMES = 10
POST_ACTION_FRAMES = 3
MOTION_STEPS = 12
MAX_WM_CTX_SUBMITS_PER_FRAME = 6.5

READBACK_RE = re.compile(
    r"FERRION_CURSOR_READBACK\s+output=(\S+)\s+count=(\d+)\s+width=(\d+)\s+height=(\d+)\s+hotspot=(-?\d+),(-?\d+)"
)
CURSOR_ACTION_RE = re.compile(
    r"DD2_CURSOR\s+action=(\w+)\s+serial=(\d+)\s+buf=(\d+)\s+hotspot=(-?\d+),(-?\d+)"
)
CTX_SUBMIT_RE = re.compile(r"\bvirtio_gpu_cmd_ctx_submit\b.*\bctx\s+(0x[0-9a-fA-F]+)")
SCANOUT_BLOB_RE = re.compile(r"\bvirtio_gpu_cmd_set_scanout_blob\b")


def summarize_trace_submits(lines):
    blob_idxs = [i for i, line in enumerate(lines) if SCANOUT_BLOB_RE.search(line)]
    if len(blob_idxs) < 2:
        return {
            "trace_frames": 0,
            "ctx_submits": 0,
            "ctx_submits_per_frame": None,
            "ctx_submits_by_ctx": {},
            "wm_ctx": None,
            "wm_ctx_submits": 0,
            "wm_ctx_submits_per_frame": None,
        }
    segment = lines[blob_idxs[0] : blob_idxs[-1]]
    trace_frames = len(blob_idxs) - 1
    by_ctx = {}
    total = 0
    for line in segment:
        m = CTX_SUBMIT_RE.search(line)
        if not m:
            continue
        ctx_id = m.group(1)
        by_ctx[ctx_id] = by_ctx.get(ctx_id, 0) + 1
        total += 1
    wm_ctx_id = next(iter(by_ctx)) if len(by_ctx) == 1 else None
    wm_submits = by_ctx[wm_ctx_id] if wm_ctx_id is not None else None
    return {
        "trace_frames": trace_frames,
        "ctx_submits": total,
        "ctx_submits_per_frame": round(total / trace_frames, 2),
        "ctx_submits_by_ctx": by_ctx,
        "wm_ctx": wm_ctx_id,
        "wm_ctx_submits": wm_submits,
        "wm_ctx_submits_per_frame": round(wm_submits / trace_frames, 2)
        if wm_submits is not None
        else None,
    }


def parse_frame_lines(text):
    frames = []
    for line in text.splitlines():
        if "FERRION_FRAME " not in line:
            continue
        kv = dict(re.findall(r"(\w+)=([\w-]+)", line.split("FERRION_FRAME ", 1)[1]))
        if "frame" not in kv:
            continue
        entry = {"frame": int(kv["frame"])}
        if "cursor_readbacks" in kv:
            entry["cursor_readbacks"] = int(kv["cursor_readbacks"])
        frames.append(entry)
    return frames


def parse_readbacks(text):
    out = []
    for m in READBACK_RE.finditer(text):
        out.append(
            {
                "output": m.group(1),
                "count": int(m.group(2)),
                "width": int(m.group(3)),
                "height": int(m.group(4)),
                "hotspot": [int(m.group(5)), int(m.group(6))],
            }
        )
    return out


def parse_cursor_actions(text):
    out = []
    for m in CURSOR_ACTION_RE.finditer(text):
        out.append(
            {
                "action": m.group(1),
                "serial": int(m.group(2)),
                "buf": int(m.group(3)),
                "hotspot": [int(m.group(4)), int(m.group(5))],
            }
        )
    return out


def send_abs(qmp_send, fx, fy):
    x_val = max(0, min(QMP_ABS_MAX, int(QMP_ABS_MAX * fx)))
    y_val = max(0, min(QMP_ABS_MAX, int(QMP_ABS_MAX * fy)))
    qmp_send(
        "input-send-event",
        {
            "events": [
                {"type": "abs", "data": {"axis": "x", "value": x_val}},
                {"type": "abs", "data": {"axis": "y", "value": y_val}},
            ]
        },
    )


def send_click(qmp_send, button="left"):
    qmp_send(
        "input-send-event",
        {"events": [{"type": "btn", "data": {"down": True, "button": button}}]},
    )
    time.sleep(0.04)
    qmp_send(
        "input-send-event",
        {"events": [{"type": "btn", "data": {"down": False, "button": button}}]},
    )


def wm_line_count(vm, run_status, timeout):
    st, raw = run_status(
        vm,
        f"wc -l < {WM_LOG_PATH} 2>/dev/null || echo 0",
        timeout,
    )
    if st != 0:
        return 0
    nums = [tok for tok in raw.split() if tok.isdigit()]
    return int(nums[-1]) if nums else 0


def read_wm_slice(vm, run_status, start_line, timeout):
    first = max(1, start_line + 1)
    _, text = run_status(
        vm,
        f"tail -n +{first} {WM_LOG_PATH} | grep -E 'FERRION_FRAME |FERRION_CURSOR_READBACK ' || true",
        timeout,
    )
    return text


def wait_for_frames(vm, run_status, start_line, min_frames, timeout):
    deadline = time.monotonic() + timeout
    last_text = ""
    for _ in range(FRAME_POLL_LIMIT):
        last_text = read_wm_slice(vm, run_status, start_line, timeout)
        if len(parse_frame_lines(last_text)) >= min_frames:
            return last_text
        if time.monotonic() >= deadline:
            break
        time.sleep(FRAME_POLL_INTERVAL_S)
    return last_text


def read_probe_cursor_log(vm, run_status, timeout):
    _, raw = run_status(vm, f"grep '^DD2_CURSOR ' {PROBE_LOG_PATH} 2>/dev/null || true", timeout)
    return raw


def wait_for_probe_actions(vm, run_status, min_actions, timeout):
    deadline = time.monotonic() + timeout
    last_actions = []
    for _ in range(PROBE_POLL_LIMIT):
        raw = read_probe_cursor_log(vm, run_status, timeout)
        last_actions = parse_cursor_actions(raw)
        if len(last_actions) >= min_actions:
            return last_actions
        if time.monotonic() >= deadline:
            break
        time.sleep(PROBE_POLL_INTERVAL_S)
    return last_actions


def query_outputs(guest_run):
    outputs_raw = guest_run("ferrion-wm msg --json outputs")
    decoder = json.JSONDecoder()
    for m in re.finditer(r"\{", outputs_raw):
        try:
            val, _ = decoder.raw_decode(outputs_raw[m.start() :])
            if isinstance(val, dict) and "Virtual-1" in val:
                return val
        except ValueError:
            pass
    raise RuntimeError(f"could not parse outputs JSON: {outputs_raw[-300:]}")


def query_window_rect(guest_run, win_id):
    windows = parse_json_array(guest_run("ferrion-wm msg --json windows"))
    for w in windows:
        if w.get("id") == win_id:
            layout = w.get("layout") or {}
            pos = layout.get("tile_pos_in_workspace_view")
            size = layout.get("tile_size")
            if pos and size:
                return [float(pos[0]), float(pos[1]), float(size[0]), float(size[1])]
    return None


def point_in_rect(px, py, rect):
    wx0, wy0, ww, wh = rect
    return wx0 < px < (wx0 + ww) and wy0 < py < (wy0 + wh)


def check_frame_telemetry(label, frames, expected_readbacks, problems):
    missing = sum(1 for f in frames if "cursor_readbacks" not in f)
    total_rb = sum(f.get("cursor_readbacks", 0) for f in frames)
    if missing > 0:
        problems.append(f"{label}: missing cursor_readbacks telemetry on {missing}/{len(frames)} frames")
    elif expected_readbacks == 0 and total_rb != 0:
        problems.append(f"{label}: expected 0 frame cursor_readbacks, got {total_rb} across {len(frames)} frames")
    rb_per_frame = round(total_rb / len(frames), 3) if frames and missing == 0 else None
    return {
        "frames": len(frames),
        "missing_telemetry": missing,
        "frame_cursor_readbacks": total_rb,
        "readbacks_per_frame": rb_per_frame,
    }


def run_cursor_cache(args, out, vm_cls, root_shell, run_status):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    problems = []
    report = {
        "load_before": [round(x, 2) for x in os.getloadavg()],
        "phases": {},
        "problems": problems,
    }
    directory = vm = qmp_sock = qmp_stream = None
    try:
        directory, vm, qmp_sock, qmp_stream, qmp_send = open_vm_and_shell(
            args, out, "venus", TRACE_EVENTS, vm_cls, root_shell
        )
        if not wait_for_session(vm, run_status, args.timeout, out):
            return False, "cursor-cache: initial ferrion-wm session not ready"

        old_pid = read_wm_pid(vm, run_status, args.timeout)
        if old_pid is None:
            return False, "cursor-cache: missing /tmp/ferrion-wm.pid"

        run_status(
            vm,
            "bash -c "
            + shlex.quote("source /tmp/ferrion-wm-session; ferrion-wm msg action quit --skip-confirmation"),
            args.timeout,
        )
        st_alive, _ = run_status(vm, f"kill -0 {old_pid} 2>/dev/null", args.timeout)
        if st_alive == 0:
            run_status(vm, f"kill {old_pid} 2>/dev/null || true", args.timeout)
        exited = False
        for _ in range(STOP_POLL_LIMIT):
            st_alive, _ = run_status(vm, f"kill -0 {old_pid} 2>/dev/null", args.timeout)
            if st_alive != 0:
                exited = True
                break
            time.sleep(STOP_POLL_INTERVAL_S)
        if not exited:
            return False, f"cursor-cache: initial ferrion-wm PID {old_pid} did not exit"

        run_status(
            vm,
            f"rm -f /tmp/ferrion-wm-session {WM_LOG_PATH} /tmp/ferrion-wm.pid {PROBE_LOG_PATH}",
            args.timeout,
        )
        run_status(
            vm,
            "(FERRION_WM_GPU=1 /bin/bash /usr/lib/ferrion-wm-test-session </dev/null >/dev/null 2>&1 &)",
            args.timeout,
        )
        if not wait_for_session(vm, run_status, args.timeout, out):
            return False, "cursor-cache: GPU ferrion-wm session not ready"

        def guest_run(command):
            status, output = run_status(
                vm,
                "bash -c " + shlex.quote("source /tmp/ferrion-wm-session; " + command),
                args.timeout,
            )
            if status != 0:
                raise RuntimeError(f"guest command failed ({status}): {command}: {output[-400:]}")
            return output

        _, init_log = run_status(vm, f"cat {WM_LOG_PATH} 2>/dev/null || true", args.timeout)
        renderer_m = re.search(r'FERRION_RENDERER\s+renderer="([^"]*)"', init_log)
        presenter_m = re.search(r"FERRION_PRESENTER\b[^\n]*\bswapchain=(\w+)", init_log)
        renderer = renderer_m.group(1) if renderer_m else None
        swapchain = presenter_m.group(1) if presenter_m else None
        report["renderer"] = renderer
        report["swapchain"] = swapchain
        if not renderer or "zink" not in renderer.lower():
            problems.append(f"expected zink renderer, got {renderer!r}")
        if swapchain != "gbm":
            problems.append(f"expected gbm swapchain, got {swapchain!r}")

        outputs = query_outputs(guest_run)
        logical = outputs["Virtual-1"].get("logical") or {}
        lw = float(logical.get("width") or 1280)
        lh = float(logical.get("height") or 800)
        report["logical"] = logical

        send_abs(qmp_send, (lw - 60.0) / lw, (lh - 60.0) / lh)
        time.sleep(0.2)

        guest_run(f"FERRION_PROBE_CURSOR_SURFACE=1 desktop-layout-probe files > {PROBE_LOG_PATH} 2>&1 &")
        win = None
        win_deadline = time.monotonic() + args.timeout
        for _ in range(WINDOW_POLL_LIMIT):
            windows = parse_json_array(guest_run("ferrion-wm msg --json windows"))
            for w in windows:
                if w.get("app_id") == "ferrion-desktop-files":
                    win = w
                    break
            if win is not None or time.monotonic() >= win_deadline:
                break
            time.sleep(0.2)
        if win is None:
            return False, "cursor-cache: files probe window did not open"

        win_id = win["id"]
        guest_run(f"ferrion-wm msg action move-window-to-floating --id {win_id}")
        guest_run(f"ferrion-wm msg action set-window-width --id {win_id} 320")
        guest_run(f"ferrion-wm msg action set-window-height --id {win_id} 240")
        guest_run(f"ferrion-wm msg action move-floating-window --id {win_id} --x 40 --y 60")
        time.sleep(0.3)

        rect = query_window_rect(guest_run, win_id)
        if rect is None:
            return False, f"cursor-cache: window {win_id} layout missing after floating"
        wx0, wy0, ww, wh = rect
        in_x = wx0 + ww * 0.5
        in_y = wy0 + wh * 0.5
        bg_x = min(lw - 80.0, wx0 + ww + 200.0)
        bg_y = min(lh - 80.0, wy0 + wh * 0.5)
        report["window_rect"] = rect
        report["points"] = {"inside": [in_x, in_y], "background": [bg_x, bg_y]}

        send_abs(qmp_send, bg_x / lw, bg_y / lh)
        time.sleep(0.3)
        settle_line = wm_line_count(vm, run_status, args.timeout)
        wait_for_frames(vm, run_status, settle_line, 3, args.timeout)

        _, pre_log = run_status(vm, f"cat {WM_LOG_PATH} 2>/dev/null || true", args.timeout)
        initial_rbs = parse_readbacks(pre_log)
        report["initial_readbacks"] = initial_rbs
        if not initial_rbs:
            problems.append("initial: expected >= 1 FERRION_CURSOR_READBACK on startup")

        pre_probe = read_probe_cursor_log(vm, run_status, args.timeout)
        action_base = len(parse_cursor_actions(pre_probe))

        def record_phase(
            name,
            start_line,
            min_frames,
            expected_rb_count,
            expected_wh=None,
            expected_hs=None,
            wait_after_line=None,
            min_post_frames=0,
        ):
            if wait_after_line is not None and min_post_frames > 0:
                wait_for_frames(vm, run_status, wait_after_line, min_post_frames, args.timeout)
            text = wait_for_frames(vm, run_status, start_line, min_frames, args.timeout)
            frames = parse_frame_lines(text)
            rbs = parse_readbacks(text)
            entry = check_frame_telemetry(name, frames, expected_rb_count, problems)
            entry["readbacks"] = rbs
            if len(frames) < min_frames:
                problems.append(f"{name}: only {len(frames)}/{min_frames} frames rendered")
            if len(rbs) != expected_rb_count:
                problems.append(
                    f"{name}: expected {expected_rb_count} FERRION_CURSOR_READBACK, got {len(rbs)} ({rbs})"
                )
            elif expected_rb_count > 0:
                last_rb = rbs[-1]
                if expected_wh is not None and (last_rb["width"], last_rb["height"]) != expected_wh:
                    problems.append(
                        f"{name}: readback size {(last_rb['width'], last_rb['height'])} != {expected_wh}"
                    )
                if expected_hs is not None and tuple(last_rb["hotspot"]) != expected_hs:
                    problems.append(
                        f"{name}: readback hotspot {tuple(last_rb['hotspot'])} != {expected_hs}"
                    )
            report["phases"][name] = entry
            return entry

        trace_before_stat = len(vm.trace())
        l0 = wm_line_count(vm, run_status, args.timeout)
        stat_entry = record_phase("stationary_default", l0, STATIONARY_FRAMES, 0)
        stat_trace = summarize_trace_submits(vm.trace()[trace_before_stat:])
        stat_entry.update(stat_trace)
        if stat_trace["trace_frames"] < 1:
            problems.append("stationary_default: trace had < 2 set_scanout_blob events")
        elif stat_trace["wm_ctx"] is None:
            problems.append(
                f"stationary_default: expected 1 GPU context, got {stat_trace['ctx_submits_by_ctx']}"
            )
        elif stat_trace["wm_ctx_submits_per_frame"] > MAX_WM_CTX_SUBMITS_PER_FRAME:
            problems.append(
                f"stationary_default: wm_ctx submits/frame {stat_trace['wm_ctx_submits_per_frame']} "
                f"> {MAX_WM_CTX_SUBMITS_PER_FRAME} ({stat_trace['wm_ctx']}, {stat_trace['trace_frames']} trace f)"
            )

        trace_before_motion = len(vm.trace())
        l1 = wm_line_count(vm, run_status, args.timeout)
        for step in range(MOTION_STEPS):
            mx = bg_x + (step - MOTION_STEPS // 2) * 8.0
            my = bg_y + ((step % 4) - 2) * 8.0
            send_abs(qmp_send, mx / lw, my / lh)
            time.sleep(0.03)
        l1_post = wm_line_count(vm, run_status, args.timeout)
        motion_entry = record_phase(
            "motion_only_default",
            l1,
            PHASE_FRAMES,
            0,
            wait_after_line=l1_post,
            min_post_frames=POST_ACTION_FRAMES,
        )
        motion_trace = summarize_trace_submits(vm.trace()[trace_before_motion:])
        motion_entry.update(motion_trace)
        if motion_trace["trace_frames"] < 1:
            problems.append("motion_only_default: trace had < 2 set_scanout_blob events")
        elif motion_trace["wm_ctx"] is None:
            problems.append(
                f"motion_only_default: expected 1 GPU context, got {motion_trace['ctx_submits_by_ctx']}"
            )
        elif motion_trace["wm_ctx_submits_per_frame"] > MAX_WM_CTX_SUBMITS_PER_FRAME:
            problems.append(
                f"motion_only_default: wm_ctx submits/frame {motion_trace['wm_ctx_submits_per_frame']} "
                f"> {MAX_WM_CTX_SUBMITS_PER_FRAME} ({motion_trace['wm_ctx']}, {motion_trace['trace_frames']} trace f)"
            )

        l2 = wm_line_count(vm, run_status, args.timeout)
        send_abs(qmp_send, in_x / lw, in_y / lh)
        actions = wait_for_probe_actions(vm, run_status, action_base + 1, args.timeout)
        if len(actions) < action_base + 1 or actions[-1]["action"] != "enter":
            problems.append(f"surface_enter: probe did not log enter action ({actions})")
        l2_post = wm_line_count(vm, run_status, args.timeout)
        record_phase(
            "surface_enter",
            l2,
            POST_ACTION_FRAMES,
            1,
            expected_wh=(16, 16),
            expected_hs=(2, 2),
            wait_after_line=l2_post,
            min_post_frames=POST_ACTION_FRAMES,
        )

        l2b = wm_line_count(vm, run_status, args.timeout)
        record_phase("stationary_surface", l2b, PHASE_FRAMES, 0)

        l3 = wm_line_count(vm, run_status, args.timeout)
        send_click(qmp_send, "left")
        actions = wait_for_probe_actions(vm, run_status, action_base + 2, args.timeout)
        if len(actions) < action_base + 2 or actions[-1]["action"] != "hotspot":
            problems.append(f"hotspot_change: probe did not log hotspot action ({actions})")
        l3_post = wm_line_count(vm, run_status, args.timeout)
        record_phase(
            "hotspot_change",
            l3,
            POST_ACTION_FRAMES,
            1,
            expected_wh=(16, 16),
            expected_hs=(8, 8),
            wait_after_line=l3_post,
            min_post_frames=POST_ACTION_FRAMES,
        )

        l3b = wm_line_count(vm, run_status, args.timeout)
        record_phase("stationary_after_hotspot", l3b, PHASE_FRAMES, 0)

        l4 = wm_line_count(vm, run_status, args.timeout)
        send_click(qmp_send, "left")
        actions = wait_for_probe_actions(vm, run_status, action_base + 3, args.timeout)
        if len(actions) < action_base + 3 or actions[-1]["action"] != "commit":
            problems.append(f"surface_commit: probe did not log commit action ({actions})")
        l4_post = wm_line_count(vm, run_status, args.timeout)
        record_phase(
            "surface_commit",
            l4,
            POST_ACTION_FRAMES,
            1,
            expected_wh=(16, 16),
            expected_hs=(8, 8),
            wait_after_line=l4_post,
            min_post_frames=POST_ACTION_FRAMES,
        )

        l4b = wm_line_count(vm, run_status, args.timeout)
        record_phase("stationary_after_commit", l4b, PHASE_FRAMES, 0)

        pre_scale_probe = read_probe_cursor_log(vm, run_status, args.timeout)
        actions_before_scale = len(parse_cursor_actions(pre_scale_probe))

        l5 = wm_line_count(vm, run_status, args.timeout)
        guest_run("ferrion-wm msg output Virtual-1 scale 2")
        l5_post = wm_line_count(vm, run_status, args.timeout)
        s2_entry = record_phase(
            "scale_to_2",
            l5,
            POST_ACTION_FRAMES,
            1,
            expected_wh=(32, 32),
            expected_hs=(16, 16),
            wait_after_line=l5_post,
            min_post_frames=POST_ACTION_FRAMES,
        )
        s2_logical = query_outputs(guest_run)["Virtual-1"].get("logical") or {}
        s2_rect = query_window_rect(guest_run, win_id)
        s2_entry["logical"] = s2_logical
        s2_entry["window_rect"] = s2_rect
        if abs(float(s2_logical.get("scale") or 0.0) - 2.0) > 0.01:
            problems.append(f"scale_to_2: expected logical scale 2.0, got {s2_logical}")
        if s2_rect is None or not point_in_rect(in_x, in_y, s2_rect):
            problems.append(
                f"scale_to_2: pointer ({in_x}, {in_y}) outside window rect {s2_rect} after scale 2"
            )

        l5b = wm_line_count(vm, run_status, args.timeout)
        record_phase("stationary_scale_2", l5b, PHASE_FRAMES, 0)

        l6 = wm_line_count(vm, run_status, args.timeout)
        guest_run("ferrion-wm msg output Virtual-1 scale 1")
        l6_post = wm_line_count(vm, run_status, args.timeout)
        s1_entry = record_phase(
            "scale_to_1",
            l6,
            POST_ACTION_FRAMES,
            1,
            expected_wh=(16, 16),
            expected_hs=(8, 8),
            wait_after_line=l6_post,
            min_post_frames=POST_ACTION_FRAMES,
        )
        s1_logical = query_outputs(guest_run)["Virtual-1"].get("logical") or {}
        s1_rect = query_window_rect(guest_run, win_id)
        s1_entry["logical"] = s1_logical
        s1_entry["window_rect"] = s1_rect
        if abs(float(s1_logical.get("scale") or 0.0) - 1.0) > 0.01:
            problems.append(f"scale_to_1: expected logical scale 1.0, got {s1_logical}")
        if s1_rect is None or not point_in_rect(in_x, in_y, s1_rect):
            problems.append(
                f"scale_to_1: pointer ({in_x}, {in_y}) outside window rect {s1_rect} after scale 1"
            )

        l6b = wm_line_count(vm, run_status, args.timeout)
        record_phase("stationary_scale_1", l6b, PHASE_FRAMES, 0)

        post_scale_probe = read_probe_cursor_log(vm, run_status, args.timeout)
        scale_actions = parse_cursor_actions(post_scale_probe)[actions_before_scale:]
        report["scale_phase_probe_actions"] = scale_actions
        if scale_actions:
            problems.append(
                f"scale_guard: unexpected probe cursor actions during scale_to_2..stationary_scale_1: {scale_actions}"
            )

        l7 = wm_line_count(vm, run_status, args.timeout)
        send_click(qmp_send, "left")
        actions = wait_for_probe_actions(vm, run_status, action_base + 4, args.timeout)
        if len(actions) < action_base + 4 or actions[-1]["action"] != "hide":
            problems.append(f"cursor_hide: probe did not log hide action ({actions})")
        l7_post = wm_line_count(vm, run_status, args.timeout)
        record_phase(
            "cursor_hide",
            l7,
            PHASE_FRAMES,
            0,
            wait_after_line=l7_post,
            min_post_frames=POST_ACTION_FRAMES,
        )

        l8 = wm_line_count(vm, run_status, args.timeout)
        send_click(qmp_send, "left")
        actions = wait_for_probe_actions(vm, run_status, action_base + 5, args.timeout)
        if len(actions) < action_base + 5 or actions[-1]["action"] != "show":
            problems.append(f"cursor_show: probe did not log show action ({actions})")
        l8_post = wm_line_count(vm, run_status, args.timeout)
        record_phase(
            "cursor_show",
            l8,
            POST_ACTION_FRAMES,
            1,
            expected_wh=(16, 16),
            expected_hs=(2, 2),
            wait_after_line=l8_post,
            min_post_frames=POST_ACTION_FRAMES,
        )

        l9 = wm_line_count(vm, run_status, args.timeout)
        send_abs(qmp_send, bg_x / lw, bg_y / lh)
        l9_post = wm_line_count(vm, run_status, args.timeout)
        record_phase(
            "leave_to_default",
            l9,
            POST_ACTION_FRAMES,
            1,
            expected_wh=(64, 64),
            expected_hs=(1, 1),
            wait_after_line=l9_post,
            min_post_frames=POST_ACTION_FRAMES,
        )

        l9b = wm_line_count(vm, run_status, args.timeout)
        record_phase("stationary_default_final", l9b, PHASE_FRAMES, 0)

        _, full_wm_log = run_status(vm, f"cat {WM_LOG_PATH} 2>/dev/null || true", args.timeout)
        full_probe_log = read_probe_cursor_log(vm, run_status, args.timeout)
        (out / "ferrion-wm.log").write_text(full_wm_log)
        (out / "probe.log").write_text(full_probe_log)
        report["probe_actions"] = parse_cursor_actions(full_probe_log)
    finally:
        if qmp_stream is not None:
            qmp_stream.close()
        if qmp_sock is not None:
            qmp_sock.close()
        if vm is not None:
            vm.close()
        if directory is not None:
            directory.cleanup()

    report["load_after"] = [round(x, 2) for x in os.getloadavg()]
    report_path = out / "cursor-cache.json"
    report_path.write_text(json.dumps(report, indent=2) + "\n")
    stat = report["phases"].get("stationary_default", {})
    if problems:
        return (
            False,
            f"stationary_rb={stat.get('frame_cursor_readbacks')}/{stat.get('frames')}f "
            f"({stat.get('readbacks_per_frame')}/f) submits/f={stat.get('ctx_submits_per_frame')} "
            f"wm={stat.get('wm_ctx_submits_per_frame')} "
            f"problems={len(problems)}: {'; '.join(problems[:4])}; see {report_path}",
        )
    return (
        True,
        f"stationary_rb=0/{stat.get('frames')}f (0.0/f) submits/f={stat.get('ctx_submits_per_frame')} "
        f"wm={stat.get('wm_ctx_submits_per_frame')} ({stat.get('wm_ctx')}, {stat.get('trace_frames')} trace f) "
        f"all 16 phases green; see {report_path}",
    )
