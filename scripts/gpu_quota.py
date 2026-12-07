import json
import os
import re
import shlex
import time
from pathlib import Path

from desktop_gpu import (
    open_vm_and_shell,
    parse_json_array,
    parse_wm_log,
    read_wm_pid,
    wait_for_session,
)

STOP_POLL_LIMIT = 150
READY_POLL_LIMIT = 200
WINDOW_POLL_LIMIT = 150
FLOOD_POLL_LIMIT = 300
MIN_EXHAUST_FRAMES = 8
MIN_HANDOFF_FRAMES = 5
RESIZE_STEPS = 14
TRACE_EVENTS = (
    "virtio_gpu_cmd_ctx_submit",
    "virtio_gpu_cmd_set_scanout_blob",
    "virtio_gpu_cmd_res_create_blob",
)


def read_wm_frame_stats(vm, run_status):
    status, wm_log = run_status(vm, "cat /tmp/ferrion-wm.log 2>/dev/null || true", 20)
    if status != 0:
        return None, ""
    return parse_wm_log(wm_log), wm_log


def stop_ferrion_wm(vm, run_status, guest_run, timeout):
    old_pid = read_wm_pid(vm, run_status, timeout)
    guest_run("ferrion-wm msg action quit --skip-confirmation", check=False, timeout=15)
    if old_pid is not None:
        st_old, _ = run_status(vm, f"kill -0 {old_pid} 2>/dev/null", timeout)
        if st_old == 0:
            run_status(vm, f"kill {old_pid} 2>/dev/null || true", timeout)
        for _ in range(STOP_POLL_LIMIT):
            st_old, _ = run_status(vm, f"kill -0 {old_pid} 2>/dev/null", timeout)
            if st_old != 0:
                break
            time.sleep(0.1)
        run_status(vm, f"kill -9 {old_pid} 2>/dev/null || true", timeout)
    run_status(vm, "rm -f /tmp/ferrion-wm-session /tmp/ferrion-wm.log /tmp/ferrion-wm.pid", 15)
    return old_pid


def start_ferrion_wm_gpu(vm, run_status, timeout, out):
    run_status(
        vm,
        "bash -c 'FERRION_WM_GPU=1 /bin/bash /usr/lib/ferrion-wm-test-session </dev/null >/tmp/ferrion-wm-boot.log 2>&1 &'",
        20,
    )
    if not wait_for_session(vm, run_status, timeout, out):
        return None
    return read_wm_pid(vm, run_status, timeout)


def wait_file_contains(vm, run_status, path, needle, limit=READY_POLL_LIMIT):
    for _ in range(limit):
        st, out = run_status(vm, f"cat {shlex.quote(path)} 2>/dev/null || true", 15)
        if st == 0 and needle in out:
            return out
        time.sleep(0.1)
    return None


def spawn_probe_window(guest_run):
    guest_run("desktop-layout-probe files </dev/null >/tmp/quota-win.log 2>&1 &", check=False, timeout=15)
    for _ in range(WINDOW_POLL_LIMIT):
        st, raw = guest_run("ferrion-wm msg --json windows", check=False, timeout=15)
        if st == 0:
            try:
                wins = parse_json_array(raw)
            except RuntimeError:
                wins = []
            if wins:
                return wins[0].get("id")
        time.sleep(0.1)
    return None


def drive_wm_resizes(guest_run, win_id, steps=RESIZE_STEPS):
    ok = 0
    for i in range(steps):
        width = 360 + (i % 5) * 40
        st, _ = guest_run(
            f"ferrion-wm msg action set-window-width --id {win_id} {width}",
            check=False,
            timeout=15,
        )
        if st == 0:
            ok += 1
        time.sleep(0.05)
    return ok


def copy_us_max(stats):
    if not stats or not stats.get("copy_us"):
        return -1
    return stats["copy_us"]["max"]


def run_gpu_quota(args, out, vm_cls, root_shell, run_status):
    if args.arch != "x86_64":
        return False, f"gpu-quota requires x86_64 (got {args.arch})"
    if not os.path.exists("/dev/dri"):
        return False, "host has no /dev/dri for Venus 3D"

    out_dir = Path(out)
    out_dir.mkdir(parents=True, exist_ok=True)
    result = {
        "config": args.config,
        "arch": args.arch,
        "checks": {},
        "problems": [],
    }

    directory = None
    vm = None
    qmp_sock = None
    qmp_stream = None
    try:
        directory, vm, qmp_sock, qmp_stream, _ = open_vm_and_shell(
            args, out_dir, "venus", TRACE_EVENTS, vm_cls, root_shell
        )
        result["vk_driver_mode"] = getattr(vm, "vk_driver_mode", None)

        st_bin, _ = run_status(vm, "command -v gpu-probe-quota", 20)
        if st_bin != 0:
            result["problems"].append("gpu-probe-quota binary not installed in image")
            (out_dir / "gpu-quota.json").write_text(json.dumps(result, indent=2) + "\n")
            return False, f"gpu-probe-quota binary not installed in image; see {out_dir / 'gpu-quota.json'}"

        if not wait_for_session(vm, run_status, args.timeout, out_dir):
            result["problems"].append("initial ferrion-wm session did not start")
            (out_dir / "gpu-quota.json").write_text(json.dumps(result, indent=2) + "\n")
            return False, "; ".join(result["problems"])

        def guest_run(command, check=True, timeout=None):
            status, output = run_status(
                vm,
                "bash -c " + shlex.quote("source /tmp/ferrion-wm-session; " + command),
                args.timeout if timeout is None else timeout,
            )
            if check and status != 0:
                raise RuntimeError(f"guest command failed ({status}): {command}: {output[-500:]}")
            return status, output

        stop_ferrion_wm(vm, run_status, guest_run, args.timeout)
        wm_pid_1 = start_ferrion_wm_gpu(vm, run_status, args.timeout, out_dir)
        result["wm_pid_initial"] = wm_pid_1
        if wm_pid_1 is None:
            result["problems"].append("GPU ferrion-wm session did not start")
            (out_dir / "gpu-quota.json").write_text(json.dumps(result, indent=2) + "\n")
            return False, "; ".join(result["problems"])

        st_a, out_a = run_status(vm, "gpu-probe-quota --user-spoof", 90)
        (out_dir / "check-a-user-spoof.txt").write_text(out_a)
        a_ok = st_a == 0 and "gpu-probe-quota: PASS user-spoof" in out_a
        result["checks"]["user_schemeroot_no_reserve"] = {"ok": a_ok, "rc": st_a}
        if not a_ok:
            result["problems"].append(f"check (a) user-spoof failed (rc={st_a})")

        run_status(vm, "rm -f /tmp/spawned-quota.txt", 15)
        st_sp, _ = guest_run(
            "ferrion-wm msg action spawn -- gpu-probe-quota --spawned-client /tmp/spawned-quota.txt",
            check=False,
            timeout=20,
        )
        out_c = wait_file_contains(vm, run_status, "/tmp/spawned-quota.txt", "spawned-client", limit=200) or ""
        (out_dir / "check-c-spawned-client.txt").write_text(out_c)
        c_ok = st_sp == 0 and "gpu-probe-quota: PASS spawned-client" in out_c
        result["checks"]["spawned_client_no_display_no_reserve"] = {"ok": c_ok, "spawn_rc": st_sp}
        if not c_ok:
            result["problems"].append("check (c) spawned client failed")

        win_id = spawn_probe_window(guest_run)
        if win_id is None:
            result["problems"].append("could not open quota-win before exhaustion")
        else:
            run_status(
                vm,
                "rm -f /tmp/hold0.ready /tmp/hold1.ready /tmp/hold0.log /tmp/hold1.log /tmp/flood.log /tmp/flood.rc",
                15,
            )
            run_status(
                vm,
                "bash -c 'gpu-probe-quota --exhaust-hold 0 1024 /tmp/hold0.ready </dev/null >/tmp/hold0.log 2>&1 &'",
                15,
            )
            run_status(
                vm,
                "bash -c 'gpu-probe-quota --exhaust-hold 1000 768 /tmp/hold1.ready </dev/null >/tmp/hold1.log 2>&1 &'",
                15,
            )
            r0 = wait_file_contains(vm, run_status, "/tmp/hold0.ready", "READY ", limit=200) or ""
            r1 = wait_file_contains(vm, run_status, "/tmp/hold1.ready", "READY ", limit=200) or ""
            m0 = re.search(r"pid=(\d+)", r0)
            m1 = re.search(r"pid=(\d+)", r1)
            hold0_pid = int(m0.group(1)) if m0 else None
            hold1_pid = int(m1.group(1)) if m1 else None
            result["hold_pids"] = [hold0_pid, hold1_pid]
            if not hold0_pid or not hold1_pid:
                _, h0_log = run_status(vm, "cat /tmp/hold0.log /tmp/hold1.log 2>/dev/null || true", 15)
                (out_dir / "holders-diag.txt").write_text(h0_log)
                result["problems"].append("shared-pool exhaust holders did not become ready")
            else:
                st_oom, out_oom = run_status(vm, "gpu-probe-quota --expect-oom 1001", 30)
                (out_dir / "check-b-expect-oom.txt").write_text(out_oom)
                oom_ok = st_oom == 0 and "gpu-probe-quota: PASS expect-oom-uid1001" in out_oom
                result["checks"]["shared_pool_exhausted"] = {"ok": oom_ok, "rc": st_oom}
                if not oom_ok:
                    result["problems"].append(f"shared pool exhaustion check failed (rc={st_oom})")

                before_stats, _ = read_wm_frame_stats(vm, run_status)
                before_frames = before_stats["flip_frame_count"] if before_stats else 0

                run_status(
                    vm,
                    "bash -c '(gpu-probe-quota --flood 1002 256 >/tmp/flood.log 2>&1; echo $? >/tmp/flood.rc) &'",
                    15,
                )
                resize_ok = drive_wm_resizes(guest_run, win_id, steps=RESIZE_STEPS)
                flood_rc_txt = wait_file_contains(vm, run_status, "/tmp/flood.rc", "\n", limit=FLOOD_POLL_LIMIT)
                if flood_rc_txt is None:
                    _, flood_rc_txt = run_status(vm, "cat /tmp/flood.rc 2>/dev/null || true", 15)
                _, flood_log = run_status(vm, "cat /tmp/flood.log 2>/dev/null || true", 15)
                (out_dir / "check-e-flood.txt").write_text(flood_log)
                flood_ok = flood_rc_txt.strip() == "0" and "gpu-probe-quota: PASS flood" in flood_log

                after_stats, wm_log_b = read_wm_frame_stats(vm, run_status)
                (out_dir / "wm-during-exhaust.log").write_text(wm_log_b)
                after_frames = after_stats["flip_frame_count"] if after_stats else 0
                delta_frames = after_frames - before_frames
                cmax_b = copy_us_max(after_stats)
                b_ok = (
                    oom_ok
                    and resize_ok >= MIN_EXHAUST_FRAMES
                    and delta_frames >= MIN_EXHAUST_FRAMES
                    and cmax_b == 0
                    and after_stats is not None
                    and after_stats.get("presenter_swapchain") == "gbm"
                )
                result["checks"]["compositor_flip_under_exhaustion"] = {
                    "ok": b_ok,
                    "resize_ok": resize_ok,
                    "delta_frames": delta_frames,
                    "copy_us_max": cmax_b,
                    "frame_p50_us": after_stats["frame_us"]["p50"] if after_stats and after_stats.get("frame_us") else None,
                    "swapchain": after_stats.get("presenter_swapchain") if after_stats else None,
                }
                result["checks"]["flood_stalls_without_crash"] = {
                    "ok": flood_ok,
                    "rc": flood_rc_txt.strip(),
                }
                if not b_ok:
                    result["problems"].append(
                        f"check (b) compositor under exhaustion failed (delta_frames={delta_frames}, copy_max={cmax_b})"
                    )
                if not flood_ok:
                    result["problems"].append(f"check (e) submit flood failed (rc={flood_rc_txt.strip()})")

                stop_ferrion_wm(vm, run_status, guest_run, args.timeout)
                wm_pid_2 = start_ferrion_wm_gpu(vm, run_status, args.timeout, out_dir)
                result["wm_pid_after_handoff"] = wm_pid_2
                win_id_2 = spawn_probe_window(guest_run) if wm_pid_2 is not None else None
                handoff_resize_ok = drive_wm_resizes(guest_run, win_id_2, steps=8) if win_id_2 is not None else 0
                handoff_stats, wm_log_d = read_wm_frame_stats(vm, run_status)
                (out_dir / "wm-after-handoff.log").write_text(wm_log_d)
                st_oom2, out_oom2 = run_status(vm, "gpu-probe-quota --expect-oom 1001", 30)
                cmax_d = copy_us_max(handoff_stats)
                d_frames = handoff_stats["flip_frame_count"] if handoff_stats else 0
                d_ok = (
                    wm_pid_2 is not None
                    and wm_pid_2 != wm_pid_1
                    and win_id_2 is not None
                    and handoff_resize_ok >= MIN_HANDOFF_FRAMES
                    and handoff_stats is not None
                    and handoff_stats.get("presenter_swapchain") == "gbm"
                    and d_frames >= MIN_HANDOFF_FRAMES
                    and cmax_d == 0
                    and st_oom2 == 0
                    and "PASS expect-oom-uid1001" in out_oom2
                )
                result["checks"]["handoff_follows_new_control_handle"] = {
                    "ok": d_ok,
                    "new_wm_pid": wm_pid_2,
                    "frames": d_frames,
                    "copy_us_max": cmax_d,
                    "swapchain": handoff_stats.get("presenter_swapchain") if handoff_stats else None,
                    "still_exhausted": st_oom2 == 0,
                }
                if not d_ok:
                    result["problems"].append("check (d) post-handoff reserve failed")

                run_status(vm, f"kill -9 {hold0_pid} {hold1_pid} 2>/dev/null || true", 15)
                for _ in range(STOP_POLL_LIMIT):
                    st_k, out_k = run_status(
                        vm,
                        f"bash -c '(kill -0 {hold0_pid} 2>/dev/null || kill -0 {hold1_pid} 2>/dev/null) && echo ALIVE || echo DEAD'",
                        15,
                    )
                    if st_k == 0 and "DEAD" in out_k:
                        break
                    time.sleep(0.1)

                st_f1, out_f1 = run_status(vm, "gpu-probe-quota --exhaust-once 1000", 90)
                st_f0, out_f0 = run_status(vm, "gpu-probe-quota --exhaust-once 0", 90)
                (out_dir / "check-f-refund.txt").write_text(
                    f"[uid 1000 rc={st_f1}]\n{out_f1}\n[uid 0 rc={st_f0}]\n{out_f0}\n"
                )
                f_ok = (
                    st_f1 == 0
                    and "gpu-probe-quota: PASS post-kill-refund" in out_f1
                    and st_f0 == 0
                    and "gpu-probe-quota: PASS post-kill-refund" in out_f0
                )
                result["checks"]["sigkill_refunds_100pct"] = {
                    "ok": f_ok,
                    "rc_uid1000": st_f1,
                    "rc_uid0": st_f0,
                }
                if not f_ok:
                    result["problems"].append(f"check (f) SIGKILL refund failed (rc1000={st_f1}, rc0={st_f0})")

        (out_dir / "gpu-quota.json").write_text(json.dumps(result, indent=2) + "\n")
        if result["problems"]:
            return False, "; ".join(result["problems"]) + f"; see {out_dir / 'gpu-quota.json'}"
        b = result["checks"]["compositor_flip_under_exhaustion"]
        d = result["checks"]["handoff_follows_new_control_handle"]
        return True, (
            f"user_spoof=ok spawned=ok shared_exhaust=1792MiB "
            f"wm_frames={b['delta_frames']}(copy=0,gbm) flood=512(0err) "
            f"handoff_frames={d['frames']}(copy=0,gbm) sigkill_refund=100%; "
            f"see {out_dir / 'gpu-quota.json'}"
        )
    finally:
        if qmp_stream is not None:
            qmp_stream.close()
        if qmp_sock is not None:
            qmp_sock.close()
        if vm is not None:
            vm.close()
        if directory is not None:
            directory.cleanup()
