import json
import math
import os
import re
import statistics
import tempfile
import time
from pathlib import Path

from display_mode_policy import (
    WM_LOG_PATH,
    current_mode_tuple,
    open_qmp,
    query_wm_outputs,
    reboot_to_root,
    run_wm_msg,
    write_binary_rle,
    write_outputs_kdl,
)
from display_modes import GROUND, framebuffer_errors, near, pixel, shot
from wm_display_heads import parse_json_list

NIRI_SCALE_RULE_SOURCE = "FerrionOS SK13 integer scale over niri src/utils/scale.rs @ ef54ab5421d13ffed2b5fc1f0308998cac4808d0"
NIRI_MIN_SCALE = 1
NIRI_MAX_SCALE = 4
NIRI_MIN_LOGICAL_AREA = 800 * 480
NIRI_MOBILE_TARGET_DPI = 135.0
NIRI_LARGE_TARGET_DPI = 110.0
NIRI_LARGE_MIN_SIZE_INCHES = 20.0
SCALE_ROUND_UP_FRACTION = 0.35

STRUT_TOP_LOGICAL = 44
SCALE_EPSILON = 1e-4
FRAME_POLL_LIMIT = 40
FRAME_POLL_INTERVAL_S = 0.25
WINDOW_POLL_LIMIT = 40
WINDOW_POLL_INTERVAL_S = 0.25
WINDOW_MIN_NON_GROUND_SAMPLES = 8
STRUT_GRID_X = 24
STRUT_GRID_Y = 4
TILE_GRID_X = 12
TILE_GRID_Y = 12
CURSOR_BOX_RADIUS_PX = 48
CURSOR_MIN_DIFF_PIXELS = 4
QMP_ABS_MAX = 32767
MAX_CASES = 16
EIGHT_K_MAX_HOSTMEM_DEFAULT = "1G"

FRAME_RE = re.compile(
    r"FERRION_FRAME\s+frame=(\d+)\s+started_us=(\d+)\s+completed_us=(\d+)\s+.*present_us=(\d+).*output=(\S+)"
)
CURSOR_RE = re.compile(r"FERRION_CURSOR\s+read_us=(\d+)\s+completed_us=(\d+)\s+x=(-?\d+)\s+y=(-?\d+)")

STANDARD_PANEL_CASES = (
    ("qemu-default", None, (1280, 800), False, None, None),
    ("2560x1600", "aspect-16x10-2560x1600.edid", (2560, 1600), False, None, None),
    ("3000x2000", "aspect-3x2-3000x2000.edid", (3000, 2000), False, None, None),
    ("3440x1440", "aspect-21x9-3440x1440-144.edid", (3440, 1440), False, None, None),
    ("5120x1440", "qemu-5120x1440.edid", (5120, 1440), False, None, None),
    ("5120x2160", "aspect-21x9-5120x2160-vic126.edid", (5120, 2160), False, None, None),
    ("2160x3840-native-portrait", "aspect-portrait-2160x3840.edid", (2160, 3840), False, None, None),
    ("3840x2160", "refresh-4k-60-120-multi.edid", (3840, 2160), True, None, None),
    (
        "3840x2160-explicit-scale",
        "refresh-4k-60-120-multi.edid",
        (3840, 2160),
        False,
        'output "Virtual-1" { scale 1.5; }\n',
        1.5,
    ),
)

EIGHT_K_CASE = ("7680x4320", "vic-only-8k-50-60-120.edid", (7680, 4320), False, None, None)


def parse_edid_identity(edid_bytes):
    assert len(edid_bytes) >= 128
    raw = (edid_bytes[8] << 8) | edid_bytes[9]
    letters = [(raw >> shift) & 0x1F for shift in (10, 5, 0)]
    make = (
        "".join(chr(v + 64) for v in letters)
        if all(1 <= v <= 26 for v in letters)
        else "Unknown"
    )
    model = None
    serial = None
    for idx in range(4):
        desc = edid_bytes[54 + idx * 18 : 72 + idx * 18]
        if desc[0] == 0 and desc[1] == 0 and desc[2] == 0:
            if desc[3] in (0xFC, 0xFF):
                raw_text = desc[5:18].split(b"\x0a", 1)[0]
                text = "".join(chr(b) for b in raw_text if 0x20 <= b <= 0x7E).strip()
                if text:
                    if desc[3] == 0xFC and model is None:
                        model = text
                    elif desc[3] == 0xFF and serial is None:
                        serial = text
    if serial is None:
        ser32 = int.from_bytes(edid_bytes[12:16], "little")
        if ser32 != 0:
            serial = str(ser32)
    return make, (model or "Unknown"), serial


def parse_edid_physical_mm(edid_bytes):
    assert len(edid_bytes) >= 128
    for idx in range(4):
        off = 54 + idx * 18
        desc = edid_bytes[off : off + 18]
        pixclk = desc[0] | (desc[1] << 8)
        if pixclk != 0:
            mm_w = desc[12] | ((desc[14] & 0xF0) << 4)
            mm_h = desc[13] | ((desc[14] & 0x0F) << 8)
            if mm_w > 0 and mm_h > 0:
                return mm_w, mm_h
    if edid_bytes[21] > 0 and edid_bytes[22] > 0:
        return edid_bytes[21] * 10, edid_bytes[22] * 10
    return 0, 0


def guess_monitor_scale(mm_w, mm_h, px_w, px_h):
    if mm_w <= 0 or mm_h <= 0:
        return 1.0
    diag_inches = math.hypot(mm_w, mm_h) / 25.4
    target_dpi = NIRI_MOBILE_TARGET_DPI if diag_inches < NIRI_LARGE_MIN_SIZE_INCHES else NIRI_LARGE_TARGET_DPI
    physical_dpi = math.hypot(px_w, px_h) / diag_inches
    perfect_scale = physical_dpi / target_dpi
    desired = int(math.floor(perfect_scale + (1.0 - SCALE_ROUND_UP_FRACTION)))
    desired = max(NIRI_MIN_SCALE, min(NIRI_MAX_SCALE, desired))
    for cand in range(desired, NIRI_MIN_SCALE - 1, -1):
        logical_w = round(px_w / cand)
        logical_h = round(px_h / cand)
        if logical_w * logical_h >= NIRI_MIN_LOGICAL_AREA:
            return float(cand)
    return 1.0


def expected_logical_geometry(px_w, px_h, scale, transform):
    logical_w = int(px_w / scale)
    logical_h = int(px_h / scale)
    if transform in ("90", "270", "Flipped90", "Flipped270"):
        return logical_h, logical_w
    return logical_w, logical_h


def logical_to_physical(lx, ly, px_w, px_h, scale, transform):
    sx = int(round(lx * scale))
    sy = int(round(ly * scale))
    if transform == "Normal":
        x, y = sx, sy
    elif transform == "90":
        x, y = sy, px_h - 1 - sx
    elif transform == "270":
        x, y = px_w - 1 - sy, sx
    elif transform == "180":
        x, y = px_w - 1 - sx, px_h - 1 - sy
    else:
        raise ValueError(f"unsupported transform {transform}")
    return max(0, min(px_w - 1, x)), max(0, min(px_h - 1, y))


def summarize_us(samples):
    if not samples:
        return None
    ordered = sorted(samples)
    p99_idx = min(len(ordered) - 1, max(0, math.ceil(len(ordered) * 0.99) - 1))
    return {
        "count": len(ordered),
        "p50_us": round(statistics.median(ordered), 1),
        "p99_us": round(ordered[p99_idx], 1),
        "max_us": ordered[-1],
    }


def read_wm_metrics(vm, run_status):
    cmd = f"/bin/bash -c 'grep -E \"FERRION_FRAME|FERRION_CURSOR\" {WM_LOG_PATH} 2>/dev/null || true'"
    status, text = run_status(vm, cmd, 60)
    return text if status == 0 else ""


def extract_frame_metrics(log_text, output_name="Virtual-1"):
    render_us = []
    present_us = []
    for match in FRAME_RE.finditer(log_text):
        if match.group(5) == output_name:
            started = int(match.group(2))
            completed = int(match.group(3))
            if completed >= started:
                render_us.append(completed - started)
            present_us.append(int(match.group(4)))
    return {
        "render_us": summarize_us(render_us),
        "present_us": summarize_us(present_us),
    }


def count_cursor_plane_lines(log_text):
    return len(CURSOR_RE.findall(log_text))


def query_wm_windows(vm, run_status, timeout):
    st, text = run_wm_msg(vm, run_status, "--json windows", timeout)
    if st != 0:
        return []
    try:
        return parse_json_list(text)
    except RuntimeError:
        return []


def poll_window_open(vm, run_status, timeout, app_id):
    for _ in range(WINDOW_POLL_LIMIT):
        windows = query_wm_windows(vm, run_status, timeout)
        for win in windows:
            if win.get("app_id") == app_id:
                return win
        time.sleep(WINDOW_POLL_INTERVAL_S)
    return None


def wait_scanout_size(vm, expected_size):
    last = None
    for _ in range(FRAME_POLL_LIMIT):
        last = shot(vm, head=0)
        if (last.width, last.height) == expected_size:
            return last, True
        time.sleep(FRAME_POLL_INTERVAL_S)
    return last, False


def window_tile_rect(win, logical_w, logical_h):
    layout = (win or {}).get("layout") or {}
    pos = layout.get("tile_pos_in_workspace_view")
    size = layout.get("tile_size")
    if (
        isinstance(pos, list)
        and len(pos) == 2
        and isinstance(size, list)
        and len(size) == 2
        and size[0] > 4
        and size[1] > 4
    ):
        x0 = max(0.0, float(pos[0]))
        y0 = max(float(STRUT_TOP_LOGICAL), float(pos[1]))
        x1 = min(float(logical_w), float(pos[0]) + float(size[0]))
        y1 = min(float(logical_h), float(pos[1]) + float(size[1]))
        if x1 > x0 + 4 and y1 > y0 + 4:
            return x0, y0, x1, y1
    work_y0 = float(STRUT_TOP_LOGICAL + 16)
    work_y1 = max(work_y0 + 16.0, float(logical_h - 16))
    return 12.0, work_y0, float(logical_w - 12), work_y1


def check_strut_and_window_pixels(frame, logical_w, logical_h, scale, transform, win=None):
    strut_non_ground = 0
    strut_total = 0
    strut_y_max = max(4, STRUT_TOP_LOGICAL - 4)
    for ix in range(1, STRUT_GRID_X):
        lx = (logical_w * ix) / STRUT_GRID_X
        for iy in range(1, STRUT_GRID_Y):
            ly = (strut_y_max * iy) / STRUT_GRID_Y
            px, py = logical_to_physical(lx, ly, frame.width, frame.height, scale, transform)
            strut_total += 1
            if not near(pixel(frame, px, py), GROUND):
                strut_non_ground += 1

    work_non_ground = 0
    work_total = 0
    wx0, wy0, wx1, wy1 = window_tile_rect(win, logical_w, logical_h)
    for ix in range(1, TILE_GRID_X + 1):
        lx = wx0 + (wx1 - wx0) * ix / (TILE_GRID_X + 1)
        for iy in range(1, TILE_GRID_Y + 1):
            ly = wy0 + (wy1 - wy0) * iy / (TILE_GRID_Y + 1)
            px, py = logical_to_physical(lx, ly, frame.width, frame.height, scale, transform)
            work_total += 1
            if not near(pixel(frame, px, py), GROUND):
                work_non_ground += 1

    return {
        "strut_non_ground": strut_non_ground,
        "strut_total": strut_total,
        "work_non_ground": work_non_ground,
        "work_total": work_total,
        "tile_rect": [round(wx0, 1), round(wy0, 1), round(wx1, 1), round(wy1, 1)],
    }


def count_box_diff_pixels(frame_a, frame_b, cx, cy, radius):
    if (frame_a.width, frame_a.height) != (frame_b.width, frame_b.height):
        return 0
    x0 = max(0, cx - radius)
    x1 = min(frame_a.width - 1, cx + radius)
    y0 = max(0, cy - radius)
    y1 = min(frame_a.height - 1, cy + radius)
    diff = 0
    for y in range(y0, y1 + 1, 2):
        for x in range(x0, x1 + 1, 2):
            if not near(pixel(frame_a, x, y), pixel(frame_b, x, y)):
                diff += 1
    return diff


def stage_edids(vm, run_status, root, fixture_names):
    corpus_dir = root / "scripts" / "edid-corpus"
    run_status(vm, "mkdir -p /var/lib/edid-stage /usr/lib/firmware/edid", 60)
    for name in sorted(set(fixture_names)):
        data = (corpus_dir / name).read_bytes()
        write_binary_rle(vm, run_status, f"/var/lib/edid-stage/{name}", data)


def check_one_head(
    vm,
    run_status,
    args,
    out_dir,
    root,
    label,
    edid_name,
    expected_size,
    do_transform_90,
    qmp_send,
    scale_override=None,
):
    case_out = Path(out_dir) / label
    case_out.mkdir(parents=True, exist_ok=True)
    px_w, px_h = expected_size
    if edid_name is not None:
        edid_bytes = (root / "scripts" / "edid-corpus" / edid_name).read_bytes()
        edid_mm_w, edid_mm_h = parse_edid_physical_mm(edid_bytes)
        exp_make, exp_model, exp_serial = parse_edid_identity(edid_bytes)
        exp_scale = (
            scale_override
            if scale_override is not None
            else guess_monitor_scale(edid_mm_w, edid_mm_h, px_w, px_h)
        )
    else:
        edid_mm_w, edid_mm_h = None, None
        exp_make, exp_model, exp_serial = "RHT", "QEMU Monitor", None
        exp_scale = scale_override if scale_override is not None else 1.0
    exp_lw, exp_lh = expected_logical_geometry(px_w, px_h, exp_scale, "Normal")

    problems = []
    record = {
        "label": label,
        "edid": edid_name,
        "edid_mm": [edid_mm_w, edid_mm_h] if edid_mm_w is not None else None,
        "expected_identity": {"make": exp_make, "model": exp_model, "serial": exp_serial},
        "expected_physical": [px_w, px_h],
        "expected_scale": exp_scale,
        "expected_logical": [exp_lw, exp_lh],
        "scale_rule": NIRI_SCALE_RULE_SOURCE,
    }

    outputs, alive = query_wm_outputs(vm, run_status, args.timeout, case_out)
    v1 = outputs.get("Virtual-1", {})
    cur = current_mode_tuple(v1)
    logical = v1.get("logical") or {}
    record["wm_alive"] = alive
    record["identity_ipc"] = {
        "make": v1.get("make"),
        "model": v1.get("model"),
        "serial": v1.get("serial"),
    }
    record["physical_size_ipc"] = v1.get("physical_size")
    record["current_mode"] = list(cur) if cur else None
    record["logical"] = logical

    if not alive:
        problems.append(f"{label}: ferrion-wm not alive")
    if cur is None or (cur[0], cur[1]) != expected_size:
        problems.append(f"{label}: expected mode {px_w}x{px_h}, got {cur}")
    if edid_mm_w is not None and v1.get("physical_size") != [edid_mm_w, edid_mm_h]:
        problems.append(f"{label}: physical_size {v1.get('physical_size')} != {[edid_mm_w, edid_mm_h]}")
    if (v1.get("make"), v1.get("model"), v1.get("serial")) != (exp_make, exp_model, exp_serial):
        problems.append(
            f"{label}: identity {(v1.get('make'), v1.get('model'), v1.get('serial'))} "
            f"!= {(exp_make, exp_model, exp_serial)}"
        )
    got_scale = logical.get("scale")
    if got_scale is None or abs(float(got_scale) - exp_scale) > SCALE_EPSILON:
        problems.append(f"{label}: scale {got_scale} != expected {exp_scale}")
    if (logical.get("width"), logical.get("height")) != (exp_lw, exp_lh):
        problems.append(f"{label}: logical {(logical.get('width'), logical.get('height'))} != {(exp_lw, exp_lh)}")
    if logical.get("transform") != "Normal":
        problems.append(f"{label}: transform {logical.get('transform')} != Normal")

    run_status(
        vm,
        "bash -c 'source /tmp/ferrion-wm-session; desktop-layout-probe files > /tmp/r4-files.log 2>&1 & echo $! > /tmp/r4-files.pid'",
        30,
    )
    win = poll_window_open(vm, run_status, args.timeout, "ferrion-desktop-files")
    record["window"] = win
    if win is None:
        problems.append(f"{label}: tiled window did not appear in IPC")
    time.sleep(0.5)

    frame, size_ok = wait_scanout_size(vm, expected_size)
    record["scanout_size"] = [frame.width, frame.height] if frame is not None else None
    if not size_ok:
        problems.append(f"{label}: scanout size {record['scanout_size']} != {[px_w, px_h]}")
    else:
        pix = check_strut_and_window_pixels(frame, exp_lw, exp_lh, exp_scale, "Normal", win=win)
        record["pixels"] = pix
        if pix["strut_non_ground"] != 0:
            problems.append(f"{label}: top strut edge polluted ({pix['strut_non_ground']}/{pix['strut_total']} non-ground)")
        if pix["work_non_ground"] < WINDOW_MIN_NON_GROUND_SAMPLES:
            problems.append(f"{label}: tiled window not visible in work area ({pix['work_non_ground']}/{pix['work_total']})")
        if problems:
            frame.save_png(case_out / f"fail-{label}.png")

    wm_log = read_wm_metrics(vm, run_status)
    record["frame_metrics"] = extract_frame_metrics(wm_log)

    if do_transform_90 and alive and size_ok:
        exp_t90_lw, exp_t90_lh = expected_logical_geometry(px_w, px_h, exp_scale, "90")
        t90_rec = {
            "expected_logical": [exp_t90_lw, exp_t90_lh],
            "expected_transform": "90",
        }
        st_t90, _ = run_wm_msg(vm, run_status, "output Virtual-1 transform 90", args.timeout)
        t90_rec["ipc_status"] = st_t90
        time.sleep(0.6)
        outputs_t90, alive_t90 = query_wm_outputs(vm, run_status, args.timeout, case_out)
        v1_t90 = outputs_t90.get("Virtual-1", {})
        log_t90 = v1_t90.get("logical") or {}
        t90_rec["wm_alive"] = alive_t90
        t90_rec["logical"] = log_t90
        if not alive_t90:
            problems.append(f"{label}-transform90: ferrion-wm died")
        if log_t90.get("transform") != "90":
            problems.append(f"{label}-transform90: stale IPC transform {log_t90.get('transform')} != 90")
        if (log_t90.get("width"), log_t90.get("height")) != (exp_t90_lw, exp_t90_lh):
            problems.append(
                f"{label}-transform90: stale IPC logical {(log_t90.get('width'), log_t90.get('height'))} != {(exp_t90_lw, exp_t90_lh)}"
            )

        qmp_send(
            "input-send-event",
            {
                "events": [
                    {"type": "abs", "data": {"axis": "x", "value": int(QMP_ABS_MAX * 0.95)}},
                    {"type": "abs", "data": {"axis": "y", "value": int(QMP_ABS_MAX * 0.95)}},
                ]
            },
        )
        time.sleep(0.4)
        win_t90 = poll_window_open(vm, run_status, args.timeout, "ferrion-desktop-files")
        t90_rec["window"] = win_t90
        frame_t90_before = shot(vm, head=0)
        pix_t90 = check_strut_and_window_pixels(frame_t90_before, exp_t90_lw, exp_t90_lh, exp_scale, "90", win=win_t90)
        t90_rec["pixels"] = pix_t90
        if pix_t90["strut_non_ground"] != 0:
            problems.append(
                f"{label}-transform90: rotated top strut edge polluted ({pix_t90['strut_non_ground']}/{pix_t90['strut_total']})"
            )
        if pix_t90["work_non_ground"] < WINDOW_MIN_NON_GROUND_SAMPLES:
            problems.append(
                f"{label}-transform90: tiled window not visible in rotated work area ({pix_t90['work_non_ground']}/{pix_t90['work_total']})"
            )

        wm_log_before_cursor = read_wm_metrics(vm, run_status)
        cursor_lines_before = count_cursor_plane_lines(wm_log_before_cursor)

        target_fx = 0.75
        target_fy = 0.50
        qmp_send(
            "input-send-event",
            {
                "events": [
                    {"type": "abs", "data": {"axis": "x", "value": int(QMP_ABS_MAX * target_fx)}},
                    {"type": "abs", "data": {"axis": "y", "value": int(QMP_ABS_MAX * target_fy)}},
                ]
            },
        )
        time.sleep(0.5)
        frame_t90_after = shot(vm, head=0)
        wm_log_after_cursor = read_wm_metrics(vm, run_status)
        cursor_lines_after = count_cursor_plane_lines(wm_log_after_cursor)
        cursor_plane_events = cursor_lines_after - cursor_lines_before

        target_lx = exp_t90_lw * target_fx
        target_ly = exp_t90_lh * target_fy
        rot_px, rot_py = logical_to_physical(target_lx, target_ly, px_w, px_h, exp_scale, "90")
        unrot_px = int(round(px_w * target_fx))
        unrot_py = int(round(px_h * target_fy))
        rot_diff = count_box_diff_pixels(frame_t90_before, frame_t90_after, rot_px, rot_py, CURSOR_BOX_RADIUS_PX)
        unrot_diff = count_box_diff_pixels(frame_t90_before, frame_t90_after, unrot_px, unrot_py, CURSOR_BOX_RADIUS_PX)

        t90_rec["cursor"] = {
            "cursor_plane_events": cursor_plane_events,
            "rotated_pos": [rot_px, rot_py],
            "unrotated_pos": [unrot_px, unrot_py],
            "rotated_diff_pixels": rot_diff,
            "unrotated_diff_pixels": unrot_diff,
        }
        if cursor_plane_events > 0:
            problems.append(
                f"{label}-transform90: hardware cursor plane still active ({cursor_plane_events} FERRION_CURSOR events)"
            )
        if rot_diff < CURSOR_MIN_DIFF_PIXELS:
            problems.append(
                f"{label}-transform90: software cursor not drawn at rotated position {[rot_px, rot_py]} (diff={rot_diff})"
            )
        if problems:
            frame_t90_before.save_png(case_out / f"fail-{label}-t90-before.png")
            frame_t90_after.save_png(case_out / f"fail-{label}-t90-after.png")
        record["transform_90"] = t90_rec

    run_status(
        vm,
        "/bin/bash -c 'if [ -f /tmp/r4-files.pid ]; then read p < /tmp/r4-files.pid; kill \"$p\" 2>/dev/null || true; rm -f /tmp/r4-files.pid; fi'",
        30,
    )
    record["errors"] = framebuffer_errors(vm)
    if record["errors"]:
        problems.append(f"{label}: framebuffer errors {record['errors']}")
    if problems:
        _, full_log = run_status(vm, f"/bin/bash -c 'tail -n 200 {WM_LOG_PATH} 2>/dev/null || true'", 30)
        (case_out / "ferrion-wm.log").write_text(full_log)
    record["problems"] = problems
    return record, problems


def run_wm_display_modes(
    args,
    out,
    vm_cls,
    root,
    root_shell,
    login_fn,
    run_status,
    eight_k_max_hostmem=EIGHT_K_MAX_HOSTMEM_DEFAULT,
    eight_k_qemu_mem=None,
    cases_filter=None,
):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    all_problems = []
    report = {
        "load_before": list(os.getloadavg()),
        "scale_rule": NIRI_SCALE_RULE_SOURCE,
        "cases": {},
        "problems": all_problems,
    }

    std_cases = [
        c for c in STANDARD_PANEL_CASES
        if cases_filter is None or c[0] in cases_filter
    ]
    run_8k = cases_filter is None or EIGHT_K_CASE[0] in cases_filter
    assert len(std_cases) + int(run_8k) <= MAX_CASES

    if std_cases:
        std_out = out / "standard"
        std_out.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="ferrion-wm-modes-std-") as qmp_dir:
            qmp_path = Path(qmp_dir) / "qmp.sock"
            vm = vm_cls(
                args,
                std_out,
                qemu_flags=f"-qmp unix:{qmp_path},server=on,wait=off",
                make=("gpu=virtio", "QEMU_GPU_OPTS=,edid=on,xres=1280,yres=800"),
            )
            qmp_sock = None
            try:
                qmp_sock, _stream, qmp_send, _ = open_qmp(qmp_path, args.timeout)
                if not root_shell(vm, args.timeout):
                    return False, "standard VM: no root serial login"
                stage_edids(vm, run_status, root, [c[1] for c in std_cases if c[1] is not None])
                for label, edid_name, expected_size, do_t90, kdl_text, scale_override in std_cases:
                    if edid_name is not None:
                        run_status(
                            vm,
                            f"cp /var/lib/edid-stage/{edid_name} /usr/lib/firmware/edid/Virtual-1.edid",
                            60,
                        )
                    else:
                        run_status(vm, "rm -f /usr/lib/firmware/edid/Virtual-1.edid", 60)
                    write_outputs_kdl(vm, run_status, kdl_text)
                    reboot_to_root(vm, login_fn, args.timeout)
                    rec, probs = check_one_head(
                        vm,
                        run_status,
                        args,
                        std_out,
                        root,
                        label,
                        edid_name,
                        expected_size,
                        do_t90,
                        qmp_send,
                        scale_override=scale_override,
                    )
                    report["cases"][label] = rec
                    all_problems.extend(probs)
                    print(
                        f"{'PASS' if not probs else 'FAIL'} wm-display-modes {label}: "
                        f"mode={rec.get('current_mode')} scale={rec.get('logical', {}).get('scale')} "
                        f"frame_metrics={rec.get('frame_metrics')} problems={probs}",
                        flush=True,
                    )
            finally:
                if qmp_sock is not None:
                    try:
                        qmp_sock.close()
                    except Exception:
                        pass
                vm.close()

    if run_8k:
        label, edid_name, expected_size, do_t90, kdl_text, scale_override = EIGHT_K_CASE
        k8_out = out / "8k"
        k8_out.mkdir(parents=True, exist_ok=True)
        hostmem_opt = f",max_hostmem={eight_k_max_hostmem}" if eight_k_max_hostmem else ""
        make_args = ["gpu=virtio", f"QEMU_GPU_OPTS=,edid=on,xres=1280,yres=800{hostmem_opt}"]
        if eight_k_qemu_mem is not None:
            make_args.append(f"QEMU_MEM={eight_k_qemu_mem}")
        with tempfile.TemporaryDirectory(prefix="ferrion-wm-modes-8k-") as qmp_dir:
            qmp_path = Path(qmp_dir) / "qmp.sock"
            vm = vm_cls(
                args,
                k8_out,
                qemu_flags=f"-qmp unix:{qmp_path},server=on,wait=off",
                make=tuple(make_args),
            )
            qmp_sock = None
            try:
                qmp_sock, _stream, qmp_send, _ = open_qmp(qmp_path, args.timeout)
                if not root_shell(vm, args.timeout):
                    return False, "8K VM: no root serial login"
                stage_edids(vm, run_status, root, [edid_name])
                run_status(
                    vm,
                    f"cp /var/lib/edid-stage/{edid_name} /usr/lib/firmware/edid/Virtual-1.edid",
                    60,
                )
                write_outputs_kdl(vm, run_status, kdl_text)
                reboot_to_root(vm, login_fn, args.timeout)
                rec, probs = check_one_head(
                    vm,
                    run_status,
                    args,
                    k8_out,
                    root,
                    label,
                    edid_name,
                    expected_size,
                    do_t90,
                    qmp_send,
                    scale_override=scale_override,
                )
                rec["max_hostmem"] = eight_k_max_hostmem or "default(256M)"
                rec["qemu_mem"] = eight_k_qemu_mem or "default(2048)"
                report["cases"][label] = rec
                all_problems.extend(probs)
                print(
                    f"{'PASS' if not probs else 'FAIL'} wm-display-modes {label}: "
                    f"mode={rec.get('current_mode')} scale={rec.get('logical', {}).get('scale')} "
                    f"frame_metrics={rec.get('frame_metrics')} problems={probs}",
                    flush=True,
                )
            finally:
                if qmp_sock is not None:
                    try:
                        qmp_sock.close()
                    except Exception:
                        pass
                vm.close()

    report["load_after"] = list(os.getloadavg())
    report_path = out / "wm-display-modes.json"
    report_path.write_text(json.dumps(report, indent=2) + "\n")
    passed = sum(1 for rec in report["cases"].values() if not rec.get("problems"))
    total = len(report["cases"])
    if all_problems:
        return False, f"{passed}/{total} sizes passed ({len(all_problems)} problems): {'; '.join(all_problems[:5])}; see {report_path}"
    return True, f"{passed}/{total} sizes + transform-90 PASS; see {report_path}"
