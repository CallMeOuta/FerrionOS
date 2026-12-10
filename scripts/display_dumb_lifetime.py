import json
import os
import re
from pathlib import Path

from display_plane_release import stop_ferrion_wm


def run_virtio_case(args, out_dir, vm_cls, root_shell, run_status):
    case_out = out_dir / "virtio"
    case_out.mkdir(parents=True, exist_ok=True)
    record = {"load_before": list(os.getloadavg()), "problems": []}
    make_opts = (
        "gpu=virtio",
        "QEMU_GPU_OPTS=,edid=on,xres=1280,yres=800",
        "QEMU_DISPLAY=none",
    )
    vm = None
    try:
        vm = vm_cls(args, case_out, make=make_opts)
        if not root_shell(vm, args.timeout):
            record["problems"].append("no root shell on serial console")
            return record
        if not stop_ferrion_wm(vm, run_status):
            record["problems"].append("ferrion-wm did not stop")
            return record
        run_status(vm, "/bin/bash -c 'rm -f /tmp/dumb-lifetime-virtio.log'", 20)
        st, _ = run_status(
            vm,
            "/bin/bash -c '/usr/bin/display-drm-probe --dumb-map-lifetime --width 6400 --height 4096 >/tmp/dumb-lifetime-virtio.log 2>&1'",
            120,
        )
        _, log_text = run_status(
            vm, "/bin/bash -c 'cat /tmp/dumb-lifetime-virtio.log 2>/dev/null || true'", 20
        )
        (case_out / "dumb-lifetime-virtio.log").write_text(log_text)
        m = re.search(
            r"DUMB_LIFETIME_VIRTIO unmap_then_destroy=(\d+) destroy_then_unmap=(\d+) "
            r"remap_closed_enoent=(\d+) double_destroy_enoent=(\d+) third_while_mapped_enomem=(\d+) "
            r"split_mid_enomem=(\d+) split_first_enomem=(\d+) split_last_freed=(\d+) "
            r"split_small_destroy=(\d+) split_small_gem=(\d+)",
            log_text,
        )
        if not m:
            record["problems"].append(f"missing DUMB_LIFETIME_VIRTIO marker (rc={st}): {log_text!r}")
        else:
            keys = (
                "unmap_then_destroy",
                "destroy_then_unmap",
                "remap_closed_enoent",
                "double_destroy_enoent",
                "third_while_mapped_enomem",
                "split_mid_enomem",
                "split_first_enomem",
                "split_last_freed",
                "split_small_destroy",
                "split_small_gem",
            )
            parsed = {k: int(m.group(i + 1)) == 1 for i, k in enumerate(keys)}
            record["result"] = parsed
            for k, ok in parsed.items():
                if not ok:
                    record["problems"].append(f"{k} failed")
        if st != 0 and not record["problems"]:
            record["problems"].append(f"probe exited {st}")
    finally:
        if vm is not None:
            vm.close()
    record["load_after"] = list(os.getloadavg())
    return record


def run_vesad_case(args, out_dir, vm_cls, root_shell, run_status):
    case_out = out_dir / "vesad"
    case_out.mkdir(parents=True, exist_ok=True)
    record = {"load_before": list(os.getloadavg()), "problems": []}
    make_opts = ("gpu=vga", "QEMU_DISPLAY=none")
    vm = None
    try:
        vm = vm_cls(args, case_out, make=make_opts)
        if not root_shell(vm, args.timeout):
            record["problems"].append("no root shell on serial console")
            return record
        if not stop_ferrion_wm(vm, run_status):
            record["problems"].append("ferrion-wm did not stop")
            return record
        run_status(vm, "/bin/bash -c 'rm -f /tmp/dumb-lifetime-vesad.log'", 20)
        st, _ = run_status(
            vm,
            "/bin/bash -c '/usr/bin/display-drm-probe --dumb-map-lifetime >/tmp/dumb-lifetime-vesad.log 2>&1'",
            90,
        )
        _, log_text = run_status(
            vm, "/bin/bash -c 'cat /tmp/dumb-lifetime-vesad.log 2>/dev/null || true'", 20
        )
        (case_out / "dumb-lifetime-vesad.log").write_text(log_text)
        m = re.search(
            r"DUMB_LIFETIME_VESAD destroy_rc=(-?\d+) other_allocs_ok=(\d+) "
            r"preserved=(\d+) expected=(\d+) split_small_destroy=(\d+) split_small_gem=(\d+)",
            log_text,
        )
        if not m:
            record["problems"].append(f"missing DUMB_LIFETIME_VESAD marker (rc={st}): {log_text!r}")
        else:
            parsed = {
                "destroy_rc": int(m.group(1)),
                "other_allocs_ok": int(m.group(2)) == 1,
                "preserved": int(m.group(3)),
                "expected": int(m.group(4)),
                "split_small_destroy": int(m.group(5)) == 1,
                "split_small_gem": int(m.group(6)) == 1,
            }
            record["result"] = parsed
            if parsed["destroy_rc"] != 0:
                record["problems"].append(f"destroy_rc={parsed['destroy_rc']}")
            if not parsed["other_allocs_ok"]:
                record["problems"].append("other handle allocations failed")
            if parsed["preserved"] != parsed["expected"]:
                record["problems"].append(
                    f"preserved {parsed['preserved']}/{parsed['expected']} words"
                )
            if not parsed["split_small_destroy"]:
                record["problems"].append("split_small_destroy failed")
            if not parsed["split_small_gem"]:
                record["problems"].append("split_small_gem failed")
        if st != 0 and not record["problems"]:
            record["problems"].append(f"probe exited {st}")
    finally:
        if vm is not None:
            vm.close()
    record["load_after"] = list(os.getloadavg())
    return record


def run_display_dumb_lifetime(args, out_dir, vm_cls, root_shell, run_status):
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    virtio = run_virtio_case(args, out_dir, vm_cls, root_shell, run_status)
    vesad = run_vesad_case(args, out_dir, vm_cls, root_shell, run_status)
    summary = {"virtio": virtio, "vesad": vesad}
    (out_dir / "display-dumb-lifetime.json").write_text(json.dumps(summary, indent=2) + "\n")

    problems = []
    for p in virtio.get("problems", []):
        problems.append(f"virtio: {p}")
    for p in vesad.get("problems", []):
        problems.append(f"vesad: {p}")
    if problems:
        return False, "; ".join(problems) + f"; see {out_dir / 'display-dumb-lifetime.json'}"
    vr = virtio["result"]
    sr = vesad["result"]
    note = (
        f"virtio PASS (unmap+destroy={vr['unmap_then_destroy']}, destroy+unmap={vr['destroy_then_unmap']}, "
        f"remap_closed_enoent={vr['remap_closed_enoent']}, split_mid/first/last="
        f"{vr['split_mid_enomem']}/{vr['split_first_enomem']}/{vr['split_last_freed']}); "
        f"vesad PASS (preserved={sr['preserved']}/{sr['expected']}, split={sr['split_small_destroy']}/{sr['split_small_gem']}); "
        f"see {out_dir / 'display-dumb-lifetime.json'}"
    )
    return True, note
