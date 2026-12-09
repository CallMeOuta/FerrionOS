import json
import os
import re
import time
from pathlib import Path

from display_plane_release import (
    MAX_FINISH_POLLS,
    MAX_READY_POLLS,
    parse_ps_memory,
    stop_ferrion_wm,
    wait_log_marker,
)


def run_new_vt_planes_case(vm, case_out, run_status):
    record = {"load_before": list(os.getloadavg()), "problems": []}
    run_status(vm, "/bin/bash -c 'rm -f /tmp/new-vt-planes.log'", 20)
    st, _ = run_status(
        vm,
        "/bin/bash -c '/usr/bin/display-drm-probe --new-vt-planes >/tmp/new-vt-planes.log 2>&1'",
        60,
    )
    _, log_text = run_status(vm, "/bin/bash -c 'cat /tmp/new-vt-planes.log 2>/dev/null || true'", 20)
    (case_out / "new-vt-planes.log").write_text(log_text)
    m_a = re.search(
        r"NEW_VT_A vt=(\d+) crtc=(\d+) plane=(\d+) fb_a=(\d+) getcrtc=(\d+) getplane=(\d+)",
        log_text,
    )
    m_b = re.search(r"NEW_VT_B vt=(\d+) getcrtc=(\d+) getplane=(\d+)", log_text)
    m_back = re.search(r"NEW_VT_A_BACK getcrtc=(\d+) getplane=(\d+)", log_text)
    if not m_a or not m_b or not m_back:
        record["problems"].append(f"missing probe markers (rc={st}): {log_text!r}")
    else:
        fb_a = int(m_a.group(4))
        record["vt_a"] = {
            "vt": int(m_a.group(1)),
            "crtc": int(m_a.group(2)),
            "plane": int(m_a.group(3)),
            "fb_a": fb_a,
            "getcrtc": int(m_a.group(5)),
            "getplane": int(m_a.group(6)),
        }
        record["vt_b"] = {
            "vt": int(m_b.group(1)),
            "getcrtc": int(m_b.group(2)),
            "getplane": int(m_b.group(3)),
        }
        record["vt_a_back"] = {
            "getcrtc": int(m_back.group(1)),
            "getplane": int(m_back.group(2)),
        }
        if record["vt_b"]["getcrtc"] != 0 or record["vt_b"]["getplane"] != 0:
            record["problems"].append(
                f"new VT reported non-zero fb: getcrtc={record['vt_b']['getcrtc']} getplane={record['vt_b']['getplane']}"
            )
        if record["vt_a_back"]["getcrtc"] != fb_a or record["vt_a_back"]["getplane"] != fb_a:
            record["problems"].append(
                f"first VT state changed after return: getcrtc={record['vt_a_back']['getcrtc']} getplane={record['vt_a_back']['getplane']} expected={fb_a}"
            )
    if st != 0 and not record["problems"]:
        record["problems"].append(f"--new-vt-planes exited {st}")
    record["load_after"] = list(os.getloadavg())
    return record


def run_closefb_alloc_case(vm, case_out, run_status):
    record = {"load_before": list(os.getloadavg()), "problems": []}
    run_status(vm, "/bin/bash -c 'rm -f /tmp/closefb-alloc-go /tmp/closefb-alloc.log'", 20)
    run_status(
        vm,
        "/bin/bash -c '(/usr/bin/display-drm-probe --closefb-alloc --width 6400 --height 4096 "
        "--wait-file /tmp/closefb-alloc-go </dev/null >/tmp/closefb-alloc.log 2>&1 &)'",
        20,
    )
    ready_log = wait_log_marker(
        vm, run_status, "/tmp/closefb-alloc.log", "CLOSEFB_ALLOC_READY", MAX_READY_POLLS
    )
    m_r = re.search(r"CLOSEFB_ALLOC_READY vt=(\d+) crtc=(\d+) buf=(\d+)x(\d+)", ready_log)
    if not m_r:
        record["problems"].append(f"missing CLOSEFB_ALLOC_READY: {ready_log!r}")
        return record
    record["vt_a"] = int(m_r.group(1))
    record["crtc"] = int(m_r.group(2))
    time.sleep(0.5)
    _, ps_before = run_status(vm, "ps", 30)
    (case_out / "ps-before-alloc.txt").write_text(ps_before)
    record["ps_before_alloc"] = parse_ps_memory(
        ps_before, ("fbbootlogd", "fbcond", "virtio-gpud", "display-drm-probe")
    )

    run_status(vm, "touch /tmp/closefb-alloc-go", 20)
    final_log = wait_log_marker(
        vm, run_status, "/tmp/closefb-alloc.log", "display-drm-probe: ", MAX_FINISH_POLLS
    )
    (case_out / "closefb-alloc.log").write_text(final_log)
    m_res = re.search(
        r"CLOSEFB_ALLOC_RESULT fb1=(\d+) size1=(\d+) size2=(\d+) closefb_rc=(-?\d+) closefb_errno=(\d+) dumb3_ok=(\d+) dumb3_errno=(\d+)",
        final_log,
    )
    if not m_res:
        record["problems"].append(f"missing CLOSEFB_ALLOC_RESULT: {final_log!r}")
    else:
        record["result"] = {
            "fb1": int(m_res.group(1)),
            "size1": int(m_res.group(2)),
            "size2": int(m_res.group(3)),
            "closefb_rc": int(m_res.group(4)),
            "closefb_errno": int(m_res.group(5)),
            "dumb3_ok": int(m_res.group(6)) == 1,
            "dumb3_errno": int(m_res.group(7)),
        }
        if record["result"]["closefb_rc"] != 0:
            record["problems"].append(
                f"MODE_CLOSEFB failed rc={record['result']['closefb_rc']} errno={record['result']['closefb_errno']}"
            )
        if not record["result"]["dumb3_ok"]:
            record["problems"].append(
                f"dumb3 allocation failed after CLOSEFB: errno={record['result']['dumb3_errno']}"
            )
    record["load_after"] = list(os.getloadavg())
    return record


def run_display_new_vt_planes(args, out_dir, vm_cls, root_shell, run_status):
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    make_opts = (
        "gpu=virtio",
        "QEMU_GPU_OPTS=,edid=on,xres=1280,yres=800",
        "QEMU_DISPLAY=none",
    )
    vm = None
    try:
        vm = vm_cls(args, out_dir, make=make_opts)
        if not root_shell(vm, args.timeout):
            return False, "no root shell on serial console"
        if not stop_ferrion_wm(vm, run_status):
            return False, "ferrion-wm did not stop"
        case1 = run_new_vt_planes_case(vm, out_dir, run_status)
        case2 = run_closefb_alloc_case(vm, out_dir, run_status)
    finally:
        if vm is not None:
            vm.close()

    summary = {"new_vt_planes": case1, "closefb_alloc": case2}
    (out_dir / "display-new-vt-planes.json").write_text(json.dumps(summary, indent=2) + "\n")

    problems = []
    for p in case1.get("problems", []):
        problems.append(f"new-vt-planes: {p}")
    for p in case2.get("problems", []):
        problems.append(f"closefb-alloc: {p}")
    if problems:
        return False, "; ".join(problems) + f"; see {out_dir / 'display-new-vt-planes.json'}"
    va = case1["vt_a"]
    vb = case1["vt_b"]
    vab = case1["vt_a_back"]
    r2 = case2["result"]
    note = (
        f"new-vt-planes PASS (VT{va['vt']} fb={va['fb_a']}, VT{vb['vt']} getcrtc=0 getplane=0, "
        f"return VT{va['vt']} getcrtc={vab['getcrtc']} getplane={vab['getplane']}); "
        f"closefb-alloc PASS (CLOSEFB rc=0, dumb3_ok={r2['dumb3_ok']}); "
        f"see {out_dir / 'display-new-vt-planes.json'}"
    )
    return True, note
