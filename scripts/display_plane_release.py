import json
import os
import re
import time
from pathlib import Path

from guest_read import read_guest

MAX_STOP_POLLS = 40
MAX_READY_POLLS = 60
MAX_FINISH_POLLS = 80
CURSOR_X = 320
CURSOR_Y = 200
CURSOR_SIZE = 64
MIN_MAGENTA_PIXELS = 2000


def parse_size_bytes(num_str, unit):
    val = float(num_str)
    u = unit.upper()
    if u == "B":
        return int(val)
    if u in ("K", "KB", "KIB"):
        return int(val * 1024)
    if u in ("M", "MB", "MIB"):
        return int(val * 1024 * 1024)
    if u in ("G", "GB", "GIB"):
        return int(val * 1024 * 1024 * 1024)
    return int(val)


def parse_ps_memory(ps_text, names):
    out = {}
    for line in ps_text.splitlines():
        m = re.search(
            r"([0-9.]+)\s+([KMGB]+)\s+([0-9.]+)\s+([KMGB]+)\s+(\S+)\s*$",
            line.strip(),
        )
        if not m:
            continue
        priv = parse_size_bytes(m.group(1), m.group(2))
        shared = parse_size_bytes(m.group(3), m.group(4))
        cmd = m.group(5)
        for name in names:
            if name in cmd:
                out.setdefault(name, []).append(
                    {"private_bytes": priv, "shared_bytes": shared, "cmd": cmd}
                )
    return out


def count_magenta_in_box(frame, x0, y0, size):
    w = frame.width
    h = frame.height
    rgb = frame.rgb
    hits = 0
    x1 = min(x0 + size, w)
    y1 = min(y0 + size, h)
    for y in range(max(0, y0), y1):
        row = y * w * 3
        for x in range(max(0, x0), x1):
            idx = row + x * 3
            r = rgb[idx]
            g = rgb[idx + 1]
            b = rgb[idx + 2]
            if r >= 200 and g <= 50 and b >= 200:
                hits += 1
    return hits


def stop_ferrion_wm(vm, run_status):
    run_status(
        vm,
        "/bin/bash -c 'if [ -s /tmp/ferrion-wm.pid ]; then read p < /tmp/ferrion-wm.pid; kill \"$p\" 2>/dev/null || true; fi'",
        30,
    )
    for _ in range(MAX_STOP_POLLS):
        out = read_guest(run_status, vm, "grep -F ferrion-wm /scheme/sys/context", timeout=20, grep=True)
        if not re.search(r"(?m)^\s*\d+\s+\d+\s.*ferrion-wm\b", out):
            return True
        time.sleep(0.25)
    return False


def wait_log_marker(vm, run_status, log_path, marker, max_polls):
    for _ in range(max_polls):
        _, out = run_status(vm, f"/bin/bash -c 'cat {log_path} 2>/dev/null || true'", 20)
        if marker in out:
            return out
        time.sleep(0.25)
    _, out = run_status(vm, f"/bin/bash -c 'cat {log_path} 2>/dev/null || true'", 20)
    return out


def run_site_a_8k(args, out_dir, vm_cls, root, root_shell, run_status):
    case_out = out_dir / "site-a-8k"
    case_out.mkdir(parents=True, exist_ok=True)
    make_opts = (
        "gpu=virtio",
        "QEMU_GPU_OPTS=,edid=on,xres=1280,yres=800",
        "QEMU_DISPLAY=none",
    )
    record = {"load_before": list(os.getloadavg()), "problems": []}
    vm = None
    try:
        vm = vm_cls(args, case_out, make=make_opts)
        if not root_shell(vm, args.timeout):
            record["problems"].append("no root shell on serial console")
            return record
        stopped = stop_ferrion_wm(vm, run_status)
        record["wm_stopped"] = stopped
        if not stopped:
            record["problems"].append("ferrion-wm did not stop")
            return record
        time.sleep(0.5)
        _, ps_stopped = run_status(vm, "ps", 30)
        (case_out / "ps-after-stop-wm.txt").write_text(ps_stopped)
        record["ps_after_stop_wm"] = parse_ps_memory(
            ps_stopped, ("fbbootlogd", "fbcond", "virtio-gpud")
        )

        run_status(vm, "/bin/bash -c 'rm -f /tmp/plane-go /tmp/plane-release.log'", 20)
        run_status(
            vm,
            "/bin/bash -c '(/usr/bin/display-drm-probe --plane-release --width 6400 --height 4096 "
            "--wait-file /tmp/plane-go --churn </dev/null >/tmp/plane-release.log 2>&1 &)'",
            20,
        )
        ready_log = wait_log_marker(
            vm, run_status, "/tmp/plane-release.log", "PLANE_RELEASE_READY", MAX_READY_POLLS
        )
        m_ready = re.search(
            r"PLANE_RELEASE_READY vt=(\d+) conn=(\d+) crtc=(\d+) primary_plane=(\d+) buf=(\d+)x(\d+)",
            ready_log,
        )
        if not m_ready:
            record["problems"].append(f"probe did not reach PLANE_RELEASE_READY: {ready_log!r}")
            return record
        record["probe_vt"] = int(m_ready.group(1))
        record["crtc"] = int(m_ready.group(3))
        record["primary_plane"] = int(m_ready.group(4))
        time.sleep(0.5)

        _, ps_before = run_status(vm, "ps", 30)
        (case_out / "ps-before-alloc.txt").write_text(ps_before)
        record["ps_before_alloc"] = parse_ps_memory(
            ps_before, ("fbbootlogd", "fbcond", "virtio-gpud", "display-drm-probe")
        )
        vgpu_before = record["ps_after_stop_wm"].get("virtio-gpud", [{}])[0].get("private_bytes")
        vgpu_after = record["ps_before_alloc"].get("virtio-gpud", [{}])[0].get("private_bytes")
        fbcond_before = record["ps_after_stop_wm"].get("fbcond", [{}])[0].get("shared_bytes")
        fbcond_after = record["ps_before_alloc"].get("fbcond", [{}])[0].get("shared_bytes")
        vgpu_drop = (vgpu_before - vgpu_after) if (vgpu_before is not None and vgpu_after is not None) else 0
        record["fbcond_suspend_drop"] = {
            "fbcond_shared_before": fbcond_before,
            "fbcond_shared_after": fbcond_after,
            "virtio_gpud_private_before": vgpu_before,
            "virtio_gpud_private_after": vgpu_after,
            "virtio_gpud_private_drop_bytes": vgpu_drop,
        }
        if vgpu_drop < 3 * 1024 * 1024:
            record["problems"].append(
                f"virtio-gpud private memory did not drop on fbcond suspend: before={vgpu_before} after={vgpu_after} drop={vgpu_drop}"
            )

        run_status(vm, "touch /tmp/plane-go", 20)
        final_log = wait_log_marker(
            vm, run_status, "/tmp/plane-release.log", "display-drm-probe: ", MAX_FINISH_POLLS
        )
        (case_out / "plane-release.log").write_text(final_log)

        m_sc = re.search(
            r"PLANE_RELEASE_SETCRTC getcrtc_fb=(\d+) getplane_fb=(\d+) dumb3_ok=(\d+) dumb3_errno=(\d+)",
            final_log,
        )
        if not m_sc:
            record["problems"].append(f"missing PLANE_RELEASE_SETCRTC line: {final_log!r}")
        else:
            record["setcrtc_clear"] = {
                "getcrtc_fb": int(m_sc.group(1)),
                "getplane_fb": int(m_sc.group(2)),
                "dumb3_ok": int(m_sc.group(3)) == 1,
                "dumb3_errno": int(m_sc.group(4)),
            }
            if record["setcrtc_clear"]["getcrtc_fb"] != 0:
                record["problems"].append(
                    f"SETCRTC(0) left GETCRTC fb_id={record['setcrtc_clear']['getcrtc_fb']}"
                )
            if record["setcrtc_clear"]["getplane_fb"] != 0:
                record["problems"].append(
                    f"SETCRTC(0) left GETPLANE fb_id={record['setcrtc_clear']['getplane_fb']}"
                )
            if not record["setcrtc_clear"]["dumb3_ok"]:
                record["problems"].append(
                    f"SETCRTC(0) leaked hostmem: dumb3 failed errno={record['setcrtc_clear']['dumb3_errno']}"
                )

        m_sp = re.search(
            r"PLANE_RELEASE_SETPLANE getcrtc_fb=(\d+) getplane_fb=(\d+) dumb4_ok=(\d+) dumb4_errno=(\d+)",
            final_log,
        )
        if not m_sp:
            record["problems"].append(f"missing PLANE_RELEASE_SETPLANE line: {final_log!r}")
        else:
            record["setplane_clear"] = {
                "getcrtc_fb": int(m_sp.group(1)),
                "getplane_fb": int(m_sp.group(2)),
                "dumb4_ok": int(m_sp.group(3)) == 1,
                "dumb4_errno": int(m_sp.group(4)),
            }
            if record["setplane_clear"]["getcrtc_fb"] != 0:
                record["problems"].append(
                    f"SETPLANE(0) left GETCRTC fb_id={record['setplane_clear']['getcrtc_fb']}"
                )
            if record["setplane_clear"]["getplane_fb"] != 0:
                record["problems"].append(
                    f"SETPLANE(0) left GETPLANE fb_id={record['setplane_clear']['getplane_fb']}"
                )
            if not record["setplane_clear"]["dumb4_ok"]:
                record["problems"].append(
                    f"SETPLANE(0) leaked hostmem: dumb4 failed errno={record['setplane_clear']['dumb4_errno']}"
                )

        m_ch = re.search(r"PLANE_RELEASE_CHURN ok=(\d+)/(\d+) first_errno=(\d+)", final_log)
        if m_ch:
            record["churn"] = {
                "ok": int(m_ch.group(1)),
                "total": int(m_ch.group(2)),
                "first_errno": int(m_ch.group(3)),
            }
            if record["churn"]["ok"] != record["churn"]["total"]:
                record["problems"].append(
                    f"churn failed {record['churn']['ok']}/{record['churn']['total']} errno={record['churn']['first_errno']}"
                )

        record["load_after"] = list(os.getloadavg())
        return record
    finally:
        if vm is not None:
            vm.close()


def parse_cursor_trace(trace_path):
    entries = []
    if not trace_path.exists():
        return entries
    for line in trace_path.read_text(errors="replace").splitlines():
        if "virtio_gpu_update_cursor" not in line:
            continue
        m = re.search(
            r"scanout\s+(\d+),\s+x\s+(-?\d+),\s+y\s+(-?\d+),\s+(\S+),\s+res\s+0x([0-9a-fA-F]+)",
            line,
        )
        if m:
            entries.append(
                {
                    "scanout": int(m.group(1)),
                    "x": int(m.group(2)),
                    "y": int(m.group(3)),
                    "type": m.group(4),
                    "res_id": int(m.group(5), 16),
                }
            )
    return entries


def run_site_b_cursor(args, out_dir, vm_cls, root_shell, run_status):
    case_out = out_dir / "site-b-cursor"
    case_out.mkdir(parents=True, exist_ok=True)
    trace_path = case_out / "qemu-cursor-trace.log"
    trace_path.unlink(missing_ok=True)
    make_opts = (
        "gpu=virtio",
        "QEMU_GPU_OPTS=,edid=on,xres=1280,yres=800",
        "QEMU_DISPLAY=none",
    )
    record = {"load_before": list(os.getloadavg()), "problems": []}
    vm = None
    try:
        vm = vm_cls(
            args,
            case_out,
            qemu_flags=f"-trace virtio_gpu_update_cursor,file={trace_path}",
            make=make_opts,
        )
        if not root_shell(vm, args.timeout):
            record["problems"].append("no root shell on serial console")
            return record
        stopped = stop_ferrion_wm(vm, run_status)
        record["wm_stopped"] = stopped
        if not stopped:
            record["problems"].append("ferrion-wm did not stop")
            return record
        time.sleep(0.5)
        trace_after_wm_stop = parse_cursor_trace(trace_path)
        record["trace_after_wm_stop"] = trace_after_wm_stop

        run_status(vm, "/bin/bash -c 'rm -f /tmp/cursor-vt-check /tmp/cursor-vt-restore /tmp/cursor-vt.log'", 20)
        run_status(
            vm,
            "/bin/bash -c '(/usr/bin/display-drm-probe --cursor-vt-leak "
            "--wait-file /tmp/cursor-vt-check </dev/null >/tmp/cursor-vt.log 2>&1 &)'",
            20,
        )
        ready_log = wait_log_marker(
            vm, run_status, "/tmp/cursor-vt.log", "CURSOR_READY_VT3", MAX_READY_POLLS
        )
        m_vt3 = re.search(r"CURSOR_VT3 vt=(\d+) plane=(\d+) crtc=(\d+) fb=(\d+)", ready_log)
        if not m_vt3:
            record["problems"].append(f"probe did not reach CURSOR_READY_VT3: {ready_log!r}")
            return record
        probe_vt = int(m_vt3.group(1))
        record["vt3"] = {
            "vt": probe_vt,
            "plane": int(m_vt3.group(2)),
            "crtc": int(m_vt3.group(3)),
            "fb": int(m_vt3.group(4)),
        }
        time.sleep(0.5)
        trace_before_vt2 = parse_cursor_trace(trace_path)
        record["vt3"]["cursor_trace_count"] = len(trace_before_vt2)
        record["vt3"]["cursor_trace_last"] = trace_before_vt2[-1] if trace_before_vt2 else None
        if not trace_before_vt2 or trace_before_vt2[-1]["x"] != CURSOR_X or trace_before_vt2[-1]["y"] != CURSOR_Y:
            record["problems"].append(
                f"QEMU did not receive VT3 cursor at ({CURSOR_X},{CURSOR_Y}): {record['vt3']['cursor_trace_last']!r}"
            )
        vt3_res_id = trace_before_vt2[-1]["res_id"] if trace_before_vt2 else None

        run_status(vm, '/bin/bash -c \'printf "\\033[2J\\033[H" > /scheme/fbcon.2\'', 20)
        sw_rc, _ = run_status(vm, "inputd -A 2", 20)
        record["switch_vt2_rc"] = sw_rc
        time.sleep(1.0)
        trace_after_vt2 = parse_cursor_trace(trace_path)
        vt2_updates = trace_after_vt2[len(trace_before_vt2):]

        run_status(vm, "touch /tmp/cursor-vt-check", 20)
        vt2_log = wait_log_marker(
            vm, run_status, "/tmp/cursor-vt.log", "CURSOR_VT2", MAX_READY_POLLS
        )
        m_vt2 = re.search(r"CURSOR_VT2 plane=(\d+) crtc=(\d+) fb=(\d+)", vt2_log)
        if not m_vt2:
            record["problems"].append(f"missing CURSOR_VT2 line: {vt2_log!r}")
        else:
            disabled_on_device = any(
                u["x"] == 0 and u["y"] == 0 and u["res_id"] != vt3_res_id for u in vt2_updates
            )
            record["vt2"] = {
                "plane": int(m_vt2.group(1)),
                "crtc": int(m_vt2.group(2)),
                "fb": int(m_vt2.group(3)),
                "cursor_trace_after_vt2": vt2_updates,
                "disabled_on_device": disabled_on_device,
            }
            if record["vt2"]["crtc"] != 0 or record["vt2"]["fb"] != 0:
                record["problems"].append(
                    f"cursor plane stayed stale on VT2: crtc={record['vt2']['crtc']} fb={record['vt2']['fb']}"
                )
            if not disabled_on_device:
                record["problems"].append(
                    f"QEMU hardware cursor not disabled on VT2 (updates={vt2_updates!r}, active res_id={vt3_res_id})"
                )

        sw_back_rc, _ = run_status(vm, f"inputd -A {probe_vt}", 20)
        record["switch_back_rc"] = sw_back_rc
        time.sleep(1.0)
        trace_after_restore = parse_cursor_trace(trace_path)
        restore_updates = trace_after_restore[len(trace_after_vt2):]

        run_status(vm, "touch /tmp/cursor-vt-restore", 20)
        final_log = wait_log_marker(
            vm, run_status, "/tmp/cursor-vt.log", "display-drm-probe: ", MAX_FINISH_POLLS
        )
        (case_out / "cursor-vt.log").write_text(final_log)
        m_vt4 = re.search(r"CURSOR_VT4_RESTORED plane=(\d+) crtc=(\d+) fb=(\d+)", final_log)
        if not m_vt4:
            record["problems"].append(f"missing CURSOR_VT4_RESTORED line: {final_log!r}")
        else:
            restored_on_device = any(
                u["x"] == CURSOR_X and u["y"] == CURSOR_Y and u["res_id"] == vt3_res_id
                for u in restore_updates
            )
            record["vt4_restored"] = {
                "plane": int(m_vt4.group(1)),
                "crtc": int(m_vt4.group(2)),
                "fb": int(m_vt4.group(3)),
                "cursor_trace_after_restore": restore_updates,
                "restored_on_device": restored_on_device,
            }
            if record["vt4_restored"]["crtc"] != record["vt3"]["crtc"] or record["vt4_restored"]["fb"] != record["vt3"]["fb"]:
                record["problems"].append(
                    f"cursor plane did not restore on VT{probe_vt}: got crtc={record['vt4_restored']['crtc']} fb={record['vt4_restored']['fb']}"
                )
            if not restored_on_device:
                record["problems"].append(
                    f"QEMU hardware cursor did not restore res_id={vt3_res_id} at ({CURSOR_X},{CURSOR_Y}): updates={restore_updates!r}"
                )

        record["load_after"] = list(os.getloadavg())
        return record
    finally:
        if vm is not None:
            vm.close()


def run_display_plane_release(args, out_dir, vm_cls, root, root_shell, run_status):
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    site_a = run_site_a_8k(args, out_dir, vm_cls, root, root_shell, run_status)
    site_b = run_site_b_cursor(args, out_dir, vm_cls, root_shell, run_status)
    summary = {"site_a_8k": site_a, "site_b_cursor": site_b}
    (out_dir / "display-plane-release.json").write_text(json.dumps(summary, indent=2) + "\n")

    problems = []
    for p in site_a.get("problems", []):
        problems.append(f"site-a: {p}")
    for p in site_b.get("problems", []):
        problems.append(f"site-b: {p}")
    if problems:
        return False, "; ".join(problems) + f"; see {out_dir / 'display-plane-release.json'}"
    sc = site_a["setcrtc_clear"]
    sp = site_a["setplane_clear"]
    drop = site_a["fbcond_suspend_drop"]["virtio_gpud_private_drop_bytes"]
    v3 = site_b["vt3"]
    v2 = site_b["vt2"]
    v4 = site_b["vt4_restored"]
    note = (
        f"site-a PASS (vgpu_drop={drop}B, SETCRTC(0) fb=0 dumb3_ok={sc['dumb3_ok']}, "
        f"SETPLANE(0) fb=0 dumb4_ok={sp['dumb4_ok']}); "
        f"site-b PASS (VT{v3['vt']} res={v3['cursor_trace_last']['res_id']}, "
        f"VT2 disabled={v2['disabled_on_device']} crtc={v2['crtc']} fb={v2['fb']}, "
        f"VT{v3['vt']} restored={v4['restored_on_device']} crtc={v4['crtc']} fb={v4['fb']}); "
        f"see {out_dir / 'display-plane-release.json'}"
    )
    return True, note
