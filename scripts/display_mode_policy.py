import json
import os
import re
import shlex
import socket
import tempfile
import threading
import time
from pathlib import Path

from display_edid_override import (
    OUTPUT_POLL_INTERVAL_S,
    OUTPUT_POLL_LIMIT,
    poll_wm_outputs,
    query_wm_outputs,
    reboot_to_root,
    write_binary_rle,
)
from display_modes import set_head_size

POLICY_FIXTURES = (
    "refresh-1080p-60-120-240.edid",
    "refresh-1080p-5994-11988.edid",
    "panel-4k-base-1080p-dtd.edid",
)
HOTPLUG_BOOT_SIZES = ((1280, 800), (2560, 1600))
HOTPLUG_ON_SIZE = (1920, 1080)
MODESET_LINE_RE = re.compile(r"FERRION_MODESET\s+output=(\S+)\s+mode=(\d+)x(\d+)@(\d+)\s+reason=(\S+)")
WM_LOG_PATH = "/tmp/ferrion-wm.log"
STRESS_MODE_SEQUENCE = ("1920x1080@60", "1920x1080@120", "1920x1080@240") * 4
STRESS_FINAL_MODE = (1920, 1080, 240000)
WM_LOG_FILTER = "FERRION_MODESET|WARN|ERROR|ferrion-wm-backend|timed out|page flip|outputs\\.kdl|falling back|overflow"
POINTER_BURST_INTERVAL_S = 0.008
POINTER_BREATHER_EVERY = 200
POINTER_BREATHER_S = 0.05
MAX_POINTER_BURST_STEPS = 20_000
MAX_QMP_REPLY_LINES = 64
MAX_ANIM_ITERATIONS = 160
MAX_QMP_CONNECT_ATTEMPTS = 100
QMP_CONNECT_RETRY_S = 0.1


def open_qmp(qmp_path, timeout):
    """Connects to QEMU's QMP Unix socket and negotiates capabilities."""
    last_err = None
    sock = None
    for _ in range(MAX_QMP_CONNECT_ATTEMPTS):
        cand = socket.socket(socket.AF_UNIX)
        cand.settimeout(timeout)
        try:
            cand.connect(str(qmp_path))
            sock = cand
            break
        except OSError as exc:
            cand.close()
            last_err = exc
            time.sleep(QMP_CONNECT_RETRY_S)
    if sock is None:
        raise RuntimeError(f"failed to connect to QMP {qmp_path}: {last_err}")
    stream = sock.makefile("rwb")
    greeting = json.loads(stream.readline())
    if "QMP" not in greeting:
        raise RuntimeError(f"unexpected QMP greeting: {greeting!r}")

    def read_reply(label):
        for _ in range(MAX_QMP_REPLY_LINES):
            reply = json.loads(stream.readline())
            if "return" in reply:
                return reply["return"]
            if "error" in reply:
                raise RuntimeError(f"QMP {label} failed: {reply['error']}")
        raise RuntimeError(f"QMP {label} exceeded {MAX_QMP_REPLY_LINES} event lines")

    def send(command, arguments=None):
        payload = json.dumps({"execute": command, "arguments": arguments or {}}).encode() + b"\n"
        stream.write(payload)
        stream.flush()
        return read_reply(command)

    def send_batch(items):
        payload = b"".join(
            json.dumps({"execute": cmd, "arguments": args or {}}).encode() + b"\n"
            for cmd, args in items
        )
        stream.write(payload)
        stream.flush()
        for cmd, _ in items:
            read_reply(cmd)

    send("qmp_capabilities")
    return sock, stream, send, send_batch


def stage_policy_fixtures(vm, run_status, root):
    """Copies the R2 corpus EDID fixtures into /var/lib/edid-stage for persistence across reboots."""
    status, out = run_status(
        vm,
        "mkdir -p /var/lib/edid-stage /usr/lib/firmware/edid /root/.config/ferrion-wm",
        60,
    )
    if status != 0:
        raise RuntimeError(f"mkdir failed ({status}): {out[-400:]}")
    corpus = Path(root) / "scripts" / "edid-corpus"
    for name in POLICY_FIXTURES:
        write_binary_rle(vm, run_status, f"/var/lib/edid-stage/{name}", (corpus / name).read_bytes())


def read_wm_log(vm, run_status):
    """Reads relevant modeset, warning, and error lines from /tmp/ferrion-wm.log."""
    cmd = f"/bin/bash -c 'grep -E \"{WM_LOG_FILTER}\" {WM_LOG_PATH} 2>/dev/null || true'"
    status, text = run_status(vm, cmd, 60)
    return text if status == 0 else ""


def modesets_for(log_text, output_name):
    """Returns parsed (width, height, refresh_mhz, reason) entries for an output."""
    out = []
    for m in MODESET_LINE_RE.finditer(log_text):
        if m.group(1) == output_name:
            out.append((int(m.group(2)), int(m.group(3)), int(m.group(4)), m.group(5)))
    return out


def current_mode_tuple(output_obj):
    """Returns (width, height, refresh_rate) for current_mode in ferrion-wm msg --json outputs."""
    idx = output_obj.get("current_mode")
    modes = output_obj.get("modes", [])
    if idx is None or not (0 <= idx < len(modes)):
        return None
    m = modes[idx]
    return (m.get("width"), m.get("height"), m.get("refresh_rate"))


def write_outputs_kdl(vm, run_status, content):
    """Writes /root/.config/ferrion-wm/outputs.kdl cleanly without multiline shell quoting."""
    if content is None:
        status, out = run_status(vm, "rm -f /root/.config/ferrion-wm/outputs.kdl", 60)
        if status != 0:
            raise RuntimeError(f"rm outputs.kdl failed ({status}): {out[-400:]}")
    else:
        status, out = run_status(vm, "mkdir -p /root/.config/ferrion-wm", 60)
        if status != 0:
            raise RuntimeError(f"mkdir outputs.kdl dir failed ({status}): {out[-400:]}")
        write_binary_rle(vm, run_status, "/root/.config/ferrion-wm/outputs.kdl", content.encode("utf-8"))


def run_wm_msg(vm, run_status, args_str, timeout):
    """Executes ferrion-wm msg <args_str> inside the active session environment."""
    cmd = f"bash -c {shlex.quote('source /tmp/ferrion-wm-session; ferrion-wm msg ' + args_str)}"
    return run_status(vm, cmd, timeout)


def run_display_mode_policy(args, out, vm_cls, root_shell, run_status, login_fn, root):
    """Verifies R2 mode policy, outputs.kdl override + live reload + MAX_OUTPUTS bound, IPC mode/off/on, unknown-mode fallback, and 1 modeset per startup/hotplug-on."""
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    problems = []
    record = {
        "load_before": list(os.getloadavg()),
        "cases": {},
        "hotplug": {},
        "problems": problems,
    }

    single_out = out / "single"
    single_out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ferrion-policy-qmp-") as qmp_dir:
        qmp_path = Path(qmp_dir) / "qmp.sock"
        vm = vm_cls(
            args,
            single_out,
            qemu_flags=f"-device virtio-gpu-pci,edid=on,xres=1280,yres=800,max_hostmem=1G -qmp unix:{qmp_path},server=on,wait=off",
            make=("gpu=none",),
        )
        qmp_sock = None
        qmp_stream = None
        try:
            qmp_sock, qmp_stream, qmp_send, _qmp_send_batch = open_qmp(qmp_path, args.timeout)
            if not root_shell(vm, args.timeout):
                return False, "single-head boot 1: no root serial login"
            stage_policy_fixtures(vm, run_status, root)

            run_status(
                vm,
                "cp /var/lib/edid-stage/refresh-1080p-60-120-240.edid /usr/lib/firmware/edid/Virtual-1.edid",
                60,
            )
            write_outputs_kdl(vm, run_status, None)
            reboot_to_root(vm, login_fn, args.timeout)
            outputs, alive = query_wm_outputs(vm, run_status, args.timeout, single_out)
            log_text = read_wm_log(vm, run_status)
            v1 = outputs.get("Virtual-1", {})
            ms_startup = modesets_for(log_text, "Virtual-1")
            cur_default = current_mode_tuple(v1)
            case1 = {
                "wm_alive": alive,
                "mode_count": len(v1.get("modes", [])),
                "modes": v1.get("modes", []),
                "current": cur_default,
                "startup_modesets": ms_startup,
            }
            if not alive:
                problems.append("multi_refresh_240: ferrion-wm not alive")
            if len(v1.get("modes", [])) != 3:
                problems.append(f"multi_refresh_240: expected 3 modes, got {len(v1.get('modes', []))}")
            if cur_default != (1920, 1080, 240000):
                problems.append(f"multi_refresh_240: expected (1920, 1080, 240000), got {cur_default}")
            if len(ms_startup) != 1:
                problems.append(f"multi_refresh_240: expected 1 startup modeset, got {ms_startup}")

            ipc_120_st, _ = run_wm_msg(vm, run_status, "output Virtual-1 mode 1920x1080@120", args.timeout)
            outputs_120, ok_120 = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                single_out,
                lambda o: current_mode_tuple(o.get("Virtual-1", {})) == (1920, 1080, 120000),
            )
            ipc_auto_st, _ = run_wm_msg(vm, run_status, "output Virtual-1 mode auto", args.timeout)
            outputs_auto, ok_auto = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                single_out,
                lambda o: current_mode_tuple(o.get("Virtual-1", {})) == (1920, 1080, 240000),
            )
            case1["ipc_120"] = {"status": ipc_120_st, "ok": ok_120, "current": current_mode_tuple(outputs_120.get("Virtual-1", {}))}
            case1["ipc_auto"] = {"status": ipc_auto_st, "ok": ok_auto, "current": current_mode_tuple(outputs_auto.get("Virtual-1", {}))}
            if ipc_120_st != 0 or not ok_120:
                problems.append(f"multi_refresh_240: IPC mode 1920x1080@120 failed: {case1['ipc_120']}")
            if ipc_auto_st != 0 or not ok_auto:
                problems.append(f"multi_refresh_240: IPC mode auto failed: {case1['ipc_auto']}")
            record["cases"]["multi_refresh_240"] = case1

            run_status(
                vm,
                "bash -c 'source /tmp/ferrion-wm-session; rm -f /tmp/r2-anim.stop; "
                "desktop-layout-probe files > /tmp/r2-files.log 2>&1 & echo $! > /tmp/r2-files.pid; "
                "desktop-layout-probe editor > /tmp/r2-editor.log 2>&1 & echo $! > /tmp/r2-editor.pid'",
                60,
            )
            time.sleep(0.8)
            _, fb_text = run_status(
                vm,
                f"/bin/bash -c 'grep -c FERRION_FRAME {WM_LOG_PATH} 2>/dev/null || echo 0'",
                30,
            )
            frames_before = int((fb_text.strip().splitlines() or ["0"])[-1])
            anim_script = (
                "#!/bin/bash\n"
                "source /tmp/ferrion-wm-session\n"
                "i=0\n"
                f"while [ $i -lt {MAX_ANIM_ITERATIONS} ] && [ ! -f /tmp/r2-anim.stop ]; do\n"
                "  i=$((i + 1))\n"
                "  w=$((400 + (i % 5) * 60))\n"
                '  ferrion-wm msg action set-column-width "$w" >/dev/null 2>&1 || true\n'
                "  sleep 0.12\n"
                "done\n"
            )
            write_binary_rle(vm, run_status, "/tmp/r2-anim.sh", anim_script.encode("utf-8"))
            run_status(vm, "/bin/bash -c '/bin/bash /tmp/r2-anim.sh > /tmp/r2-anim.log 2>&1 &'", 30)
            time.sleep(0.2)
            stop_pointer = threading.Event()
            pointer_errors = []
            pointer_sent = [0]

            def pump_pointer():
                for step in range(MAX_POINTER_BURST_STEPS):
                    if stop_pointer.is_set():
                        break
                    x = 2000 + (step % 200) * 100
                    y = 2000 + ((step * 7) % 200) * 100
                    try:
                        qmp_send(
                            "input-send-event",
                            {
                                "events": [
                                    {"type": "abs", "data": {"axis": "x", "value": x}},
                                    {"type": "abs", "data": {"axis": "y", "value": y}},
                                ]
                            },
                        )
                        pointer_sent[0] += 1
                    except Exception as exc:
                        pointer_errors.append(str(exc))
                        break
                    if (step + 1) % POINTER_BREATHER_EVERY == 0:
                        time.sleep(POINTER_BREATHER_S)
                    else:
                        time.sleep(POINTER_BURST_INTERVAL_S)

            pointer_thread = threading.Thread(target=pump_pointer, daemon=True)
            pointer_thread.start()
            modes_list = " ".join(STRESS_MODE_SEQUENCE)
            burst_script = (
                "#!/bin/bash\n"
                "source /tmp/ferrion-wm-session\n"
                f"for m in {modes_list}; do\n"
                '  ferrion-wm msg output Virtual-1 mode "$m" || exit 1\n'
                "  sleep 0.06\n"
                "done\n"
            )
            write_binary_rle(vm, run_status, "/tmp/r2-burst.sh", burst_script.encode("utf-8"))
            try:
                burst_st, _ = run_status(vm, "/bin/bash /tmp/r2-burst.sh", args.timeout)
            finally:
                stop_pointer.set()
                pointer_thread.join(timeout=5)
                run_status(
                    vm,
                    "/bin/bash -c 'touch /tmp/r2-anim.stop; "
                    "for p in /tmp/r2-files.pid /tmp/r2-editor.pid; do "
                    "if [ -f \"$p\" ]; then read pid < \"$p\"; kill \"$pid\" 2>/dev/null || true; rm -f \"$p\"; fi; done'",
                    30,
                )

            stress_out, stress_final_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                single_out,
                lambda o: current_mode_tuple(o.get("Virtual-1", {})) == STRESS_FINAL_MODE,
            )
            _, stress_alive = query_wm_outputs(vm, run_status, args.timeout, single_out)
            _, fa_text = run_status(
                vm,
                f"/bin/bash -c 'grep -c FERRION_FRAME {WM_LOG_PATH} 2>/dev/null || echo 0'",
                30,
            )
            frames_after = int((fa_text.strip().splitlines() or ["0"])[-1])
            frames_delta = max(0, frames_after - frames_before)
            stress_log = read_wm_log(vm, run_status)
            drain_timeouts = [l.strip() for l in stress_log.splitlines() if "timed out draining page flip" in l]
            flip_errors = [
                l.strip()
                for l in stress_log.splitlines()
                if "unexpected page flip completion" in l
                or "page flip completion failed" in l
                or "ignoring stale page flip" in l
                or "pending event buffer full" in l
            ]
            stress_rec = {
                "wm_alive": stress_alive,
                "burst_status": burst_st,
                "final_ok": stress_final_ok,
                "final_current": current_mode_tuple(stress_out.get("Virtual-1", {})),
                "pointer_events_sent": pointer_sent[0],
                "pointer_errors": pointer_errors,
                "frames_delta": frames_delta,
                "switches": len(STRESS_MODE_SEQUENCE),
                "drain_timeouts": drain_timeouts,
                "flip_errors": flip_errors,
            }
            record["cases"]["modeset_under_input"] = stress_rec
            if (
                not stress_alive
                or burst_st != 0
                or not stress_final_ok
                or pointer_errors
                or pointer_sent[0] < 32
                or frames_delta < 5
                or drain_timeouts
                or flip_errors
            ):
                problems.append(f"modeset_under_input failed: {stress_rec}")

            run_status(
                vm,
                "cp /var/lib/edid-stage/refresh-1080p-5994-11988.edid /usr/lib/firmware/edid/Virtual-1.edid",
                60,
            )
            write_outputs_kdl(vm, run_status, None)
            reboot_to_root(vm, login_fn, args.timeout)
            outputs, alive = query_wm_outputs(vm, run_status, args.timeout, single_out)
            log_text = read_wm_log(vm, run_status)
            v1 = outputs.get("Virtual-1", {})
            ms_frac = modesets_for(log_text, "Virtual-1")
            cur_frac = current_mode_tuple(v1)
            record["cases"]["fractional_default"] = {
                "wm_alive": alive,
                "mode_count": len(v1.get("modes", [])),
                "current": cur_frac,
                "startup_modesets": ms_frac,
            }
            if not alive or len(v1.get("modes", [])) != 2 or cur_frac != (1920, 1080, 119880) or len(ms_frac) != 1:
                problems.append(f"fractional_default failed: {record['cases']['fractional_default']}")

            write_outputs_kdl(vm, run_status, 'output "Virtual-1" {\n    mode "1920x1080@59.940"\n}\n')
            reboot_to_root(vm, login_fn, args.timeout)
            outputs, alive = query_wm_outputs(vm, run_status, args.timeout, single_out)
            log_text = read_wm_log(vm, run_status)
            v1 = outputs.get("Virtual-1", {})
            ms_ov = modesets_for(log_text, "Virtual-1")
            cur_ov = current_mode_tuple(v1)
            record["cases"]["fractional_override"] = {
                "wm_alive": alive,
                "current": cur_ov,
                "startup_modesets": ms_ov,
            }
            if not alive or cur_ov != (1920, 1080, 59940) or len(ms_ov) != 1:
                problems.append(f"fractional_override failed: {record['cases']['fractional_override']}")

            run_status(
                vm,
                "cp /var/lib/edid-stage/panel-4k-base-1080p-dtd.edid /usr/lib/firmware/edid/Virtual-1.edid",
                60,
            )
            write_outputs_kdl(vm, run_status, 'output "Virtual-1" {\n    mode "3840x2160"\n}\n')
            reboot_to_root(vm, login_fn, args.timeout)
            outputs, alive = query_wm_outputs(vm, run_status, args.timeout, single_out)
            log_text = read_wm_log(vm, run_status)
            v1 = outputs.get("Virtual-1", {})
            ms_ms = modesets_for(log_text, "Virtual-1")
            cur_ms = current_mode_tuple(v1)
            write_outputs_kdl(vm, run_status, 'output "Virtual-1" {\n    mode "1920x1080@60"\n}\n')
            outputs_reload, ok_reload = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                single_out,
                lambda o: current_mode_tuple(o.get("Virtual-1", {})) is not None
                and current_mode_tuple(o.get("Virtual-1", {}))[:2] == (1920, 1080),
            )
            record["cases"]["multi_size_and_reload"] = {
                "wm_alive": alive,
                "mode_count": len(v1.get("modes", [])),
                "startup_current": cur_ms,
                "startup_modesets": ms_ms,
                "reload_ok": ok_reload,
                "reload_current": current_mode_tuple(outputs_reload.get("Virtual-1", {})),
            }
            if not alive or len(v1.get("modes", [])) != 2 or not cur_ms or cur_ms[:2] != (3840, 2160) or len(ms_ms) != 1 or not ok_reload:
                problems.append(f"multi_size_and_reload failed: {record['cases']['multi_size_and_reload']}")

            run_status(
                vm,
                "cp /var/lib/edid-stage/refresh-1080p-60-120-240.edid /usr/lib/firmware/edid/Virtual-1.edid",
                60,
            )
            extra_blocks = "".join(f'output "Dummy-{idx}" {{ scale 1; }}\n' for idx in range(1, 10))
            write_outputs_kdl(
                vm,
                run_status,
                'output "Virtual-1" {\n    mode "9999x9999@60"\n}\n' + extra_blocks,
            )
            reboot_to_root(vm, login_fn, args.timeout)
            outputs, alive = query_wm_outputs(vm, run_status, args.timeout, single_out)
            log_text = read_wm_log(vm, run_status)
            v1 = outputs.get("Virtual-1", {})
            ms_fb = modesets_for(log_text, "Virtual-1")
            cur_fb = current_mode_tuple(v1)
            unlisted_warns = [l.strip() for l in log_text.splitlines() if "9999x9999" in l and "falling back" in l.lower()]
            cap_warns = [l.strip() for l in log_text.splitlines() if "outputs.kdl" in l and "ignoring" in l.lower()]
            record["cases"]["unknown_and_cap"] = {
                "wm_alive": alive,
                "current": cur_fb,
                "startup_modesets": ms_fb,
                "unlisted_warns": unlisted_warns,
                "cap_warns": cap_warns,
            }
            if not alive or cur_fb != (1920, 1080, 240000) or len(ms_fb) != 1 or len(unlisted_warns) != 1 or len(cap_warns) != 1:
                problems.append(f"unknown_and_cap failed: {record['cases']['unknown_and_cap']}")
        finally:
            if qmp_stream is not None:
                qmp_stream.close()
            if qmp_sock is not None:
                qmp_sock.close()
            vm.close()

    with tempfile.TemporaryDirectory(prefix="ferrion-policy-hotplug-") as directory:
        sockets = [Path(directory) / f"head{head}.sock" for head in range(2)]
        flags = " ".join(
            f"-vnc unix:{path},display=gpu0,head={head}" for head, path in enumerate(sockets)
        )
        hotplug_out = out / "hotplug"
        hotplug_out.mkdir(parents=True, exist_ok=True)
        vm2 = vm_cls(args, hotplug_out, qemu_flags=flags, make=("gpu=multi",))
        try:
            for path, size in zip(sockets, HOTPLUG_BOOT_SIZES):
                set_head_size(path, *size)
            if not root_shell(vm2, args.timeout):
                problems.append("hotplug boot 1: no root serial login")
            else:
                stage_policy_fixtures(vm2, run_status, root)
                run_status(
                    vm2,
                    "cp /var/lib/edid-stage/refresh-1080p-60-120-240.edid /usr/lib/firmware/edid/Virtual-2.edid",
                    60,
                )
                write_outputs_kdl(vm2, run_status, 'output "Virtual-2" {\n    mode "1920x1080@120"\n}\n')
                reboot_to_root(vm2, login_fn, args.timeout)
                boot_outputs, boot_ok = poll_wm_outputs(
                    vm2,
                    run_status,
                    args.timeout,
                    hotplug_out,
                    lambda o: current_mode_tuple(o.get("Virtual-2", {})) == (1920, 1080, 120000),
                )
                boot_ms = modesets_for(read_wm_log(vm2, run_status), "Virtual-2")
                record["hotplug"]["boot"] = {
                    "wm_ok": boot_ok,
                    "v2_current": current_mode_tuple(boot_outputs.get("Virtual-2", {})),
                    "v2_modesets": boot_ms,
                }
                if not boot_ok or len(boot_ms) != 1:
                    problems.append(f"hotplug boot failed: {record['hotplug']['boot']}")

                since_off = vm2.mark()
                set_head_size(sockets[1], 0, 0)
                off_logged = vm2.wait_serial(r"virtio-gpu: display 1 \(0x0px\)", 30, since_off) is not None
                off_outputs, off_ok = poll_wm_outputs(
                    vm2,
                    run_status,
                    args.timeout,
                    hotplug_out,
                    lambda o: "Virtual-2" not in o,
                )
                record["hotplug"]["hotplug_off"] = {
                    "logged": off_logged,
                    "wm_ok": off_ok,
                    "outputs": sorted(off_outputs.keys()),
                }
                if not off_logged or not off_ok:
                    problems.append(f"hotplug off failed: {record['hotplug']['hotplug_off']}")

                ms_before_on = len(modesets_for(read_wm_log(vm2, run_status), "Virtual-2"))
                since_on = vm2.mark()
                set_head_size(sockets[1], *HOTPLUG_ON_SIZE)
                on_logged = (
                    vm2.wait_serial(
                        rf"virtio-gpu: display 1 \({HOTPLUG_ON_SIZE[0]}x{HOTPLUG_ON_SIZE[1]}px\)",
                        30,
                        since_on,
                    )
                    is not None
                )
                on_outputs, on_ok = poll_wm_outputs(
                    vm2,
                    run_status,
                    args.timeout,
                    hotplug_out,
                    lambda o: current_mode_tuple(o.get("Virtual-2", {})) == (1920, 1080, 120000),
                )
                ms_after_on = modesets_for(read_wm_log(vm2, run_status), "Virtual-2")
                delta_on = ms_after_on[ms_before_on:]
                record["hotplug"]["hotplug_on"] = {
                    "logged": on_logged,
                    "wm_ok": on_ok,
                    "v2_current": current_mode_tuple(on_outputs.get("Virtual-2", {})),
                    "v2_modesets_delta": delta_on,
                }
                if not on_logged or not on_ok or len(delta_on) != 1:
                    problems.append(f"hotplug on failed: {record['hotplug']['hotplug_on']}")

                off_st, _ = run_wm_msg(vm2, run_status, "output Virtual-2 off", args.timeout)
                ipc_off_out, ipc_off_ok = poll_wm_outputs(
                    vm2,
                    run_status,
                    args.timeout,
                    hotplug_out,
                    lambda o: "Virtual-1" in o
                    and (
                        "Virtual-2" not in o
                        or (
                            o["Virtual-2"].get("current_mode") is None
                            and o["Virtual-2"].get("logical") is None
                        )
                    ),
                )
                on_st, _ = run_wm_msg(vm2, run_status, "output Virtual-2 on", args.timeout)
                ipc_on_out, ipc_on_ok = poll_wm_outputs(
                    vm2,
                    run_status,
                    args.timeout,
                    hotplug_out,
                    lambda o: current_mode_tuple(o.get("Virtual-2", {})) == (1920, 1080, 120000),
                )
                record["hotplug"]["ipc_off_on"] = {
                    "off_status": off_st,
                    "off_ok": ipc_off_ok,
                    "off_outputs": sorted(ipc_off_out.keys()),
                    "on_status": on_st,
                    "on_ok": ipc_on_ok,
                    "v2_current": current_mode_tuple(ipc_on_out.get("Virtual-2", {})),
                }
                if off_st != 0 or not ipc_off_ok or on_st != 0 or not ipc_on_ok:
                    problems.append(f"hotplug ipc off/on failed: {record['hotplug']['ipc_off_on']}")
        finally:
            vm2.close()

    record["load_after"] = list(os.getloadavg())
    report_path = out / "display-mode-policy.json"
    report_path.write_text(json.dumps(record, indent=2) + "\n")
    if problems:
        return False, "; ".join(problems) + f"; see {report_path}"
    return (
        True,
        f"5/5 single-head + Virtual-2 hotplug/off-on PASS; "
        f"240Hz={record['cases']['multi_refresh_240']['current']}, "
        f"119.88Hz={record['cases']['fractional_default']['current']}, "
        f"override={record['cases']['fractional_override']['current']}, "
        f"reload={record['cases']['multi_size_and_reload']['reload_current']}; see {report_path}",
    )
