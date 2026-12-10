import json
import os
import re
from pathlib import Path

from display_plane_release import stop_ferrion_wm


def run_display_fb_access(args, out_dir, vm_cls, root_shell, run_status):
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    record = {"load_before": list(os.getloadavg()), "problems": []}
    make_opts = (
        "gpu=virtio",
        "QEMU_GPU_OPTS=,edid=on,xres=1280,yres=800",
        "QEMU_DISPLAY=none",
    )
    vm = None
    try:
        vm = vm_cls(args, out_dir, make=make_opts)
        if not root_shell(vm, args.timeout):
            record["problems"].append("no root shell on serial console")
            return False, f"no root shell; see {out_dir}"
        if not stop_ferrion_wm(vm, run_status):
            record["problems"].append("ferrion-wm did not stop")
            return False, f"ferrion-wm did not stop; see {out_dir}"
        run_status(vm, "/bin/bash -c 'rm -f /tmp/fb-access.log'", 20)
        st, _ = run_status(
            vm,
            "/bin/bash -c '/usr/bin/display-drm-probe --fb-handle-access >/tmp/fb-access.log 2>&1'",
            60,
        )
        _, log_text = run_status(
            vm, "/bin/bash -c 'cat /tmp/fb-access.log 2>/dev/null || true'", 20
        )
        (out_dir / "fb-access.log").write_text(log_text)
        m = re.search(
            r"FB_HANDLE_ACCESS owner_getfb=(\d+) owner_getfb2=(\d+) "
            r"other_vt_getfb_enoent=(\d+) other_vt_getfb2_enoent=(\d+) "
            r"same_vt_getfb_enoent=(\d+) same_vt_getfb2_enoent=(\d+) "
            r"ro_direct=(\d+) ro_getfb=(\d+) ro_getfb2=(\d+)",
            log_text,
        )
        if not m:
            record["problems"].append(f"missing FB_HANDLE_ACCESS marker (rc={st}): {log_text!r}")
        else:
            keys = (
                "owner_getfb",
                "owner_getfb2",
                "other_vt_getfb_enoent",
                "other_vt_getfb2_enoent",
                "same_vt_getfb_enoent",
                "same_vt_getfb2_enoent",
                "ro_direct",
                "ro_getfb",
                "ro_getfb2",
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
    (out_dir / "display-fb-access.json").write_text(json.dumps(record, indent=2) + "\n")
    if record["problems"]:
        return False, "; ".join(record["problems"]) + f"; see {out_dir / 'display-fb-access.json'}"
    r = record["result"]
    note = (
        f"PASS (owner={r['owner_getfb']}/{r['owner_getfb2']}, "
        f"other_vt_enoent={r['other_vt_getfb_enoent']}/{r['other_vt_getfb2_enoent']}, "
        f"same_vt_enoent={r['same_vt_getfb_enoent']}/{r['same_vt_getfb2_enoent']}, "
        f"ro={r['ro_direct']}/{r['ro_getfb']}/{r['ro_getfb2']}); "
        f"see {out_dir / 'display-fb-access.json'}"
    )
    return True, note
