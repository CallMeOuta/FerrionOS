import json
import os
import re
import shlex
import time

from desktop_gpu import (
    open_vm_and_shell,
    parse_wm_log,
    read_wm_pid,
    summarize_ctx_submits_per_frame,
    wait_for_session,
)
from gpu_vkcube import (
    extract_ctx_ids,
    parse_surface_buffers,
)

DEFAULT_SW_FRAMES = 16
GPU_FRAMES = 24
OVERRIDE_FRAMES = 8
STOP_POLL_LIMIT = 150
EXPECTED_READBACK = "34,136,204,255"
TRACE_EVENTS = (
    "virtio_gpu_cmd_ctx_submit",
    "virtio_gpu_fence_resp",
    "virtio_gpu_cmd_set_scanout_blob",
    "virtio_gpu_cmd_res_create_blob",
)


def parse_probe_output(output):
    probe_match = re.search(
        r"GPU_WAYLAND_EGL_WINDOW_PROBE get_display_ok=(\d+) dmabuf_global=(\d+) dmabuf_version=(\d+)",
        output,
    )
    win_match = re.search(
        r'GPU_WAYLAND_EGL_WINDOW egl=(\d+\.\d+) vendor="([^"]*)" renderer="([^"]*)" '
        r'gl_version="([^"]*)" device_software=(-?\d+) frames=(\d+) size=(\d+)x(\d+) '
        r"readback=(\d+,\d+,\d+,\d+)",
        output,
    )
    result = {
        "ok_marker": "GPU_WAYLAND_EGL_WINDOW_OK" in output,
        "get_display_ok": int(probe_match.group(1)) if probe_match else None,
        "dmabuf_global": int(probe_match.group(2)) if probe_match else None,
        "dmabuf_version": int(probe_match.group(3)) if probe_match else None,
        "egl_version": win_match.group(1) if win_match else None,
        "vendor": win_match.group(2) if win_match else None,
        "renderer": win_match.group(3) if win_match else None,
        "gl_version": win_match.group(4) if win_match else None,
        "device_software": int(win_match.group(5)) if win_match else None,
        "frames": int(win_match.group(6)) if win_match else None,
        "size": f"{win_match.group(7)}x{win_match.group(8)}" if win_match else None,
        "readback": win_match.group(9) if win_match else None,
    }
    return result


def classify_renderer(renderer):
    if not renderer:
        return "missing"
    low = renderer.lower()
    if "zink" in low and "venus" in low:
        return "zink+venus"
    if "llvmpipe" in low:
        return "llvmpipe"
    if "zink" in low:
        return "zink-other"
    return "other"


def stop_wm(vm, run_status, guest_run, timeout):
    old_pid = read_wm_pid(vm, run_status, timeout)
    if old_pid is None:
        return False, "missing /tmp/ferrion-wm.pid"
    guest_run("ferrion-wm msg action quit --skip-confirmation", check=False)
    st_old, _ = run_status(vm, f"kill -0 {old_pid} 2>/dev/null", timeout)
    if st_old == 0:
        run_status(vm, f"kill {old_pid} 2>/dev/null || true", timeout)
    for _ in range(STOP_POLL_LIMIT):
        st_old, _ = run_status(vm, f"kill -0 {old_pid} 2>/dev/null", timeout)
        if st_old != 0:
            return True, None
        time.sleep(0.1)
    return False, f"ferrion-wm PID {old_pid} did not exit"


def run_case(vm, run_status, guest_run, out, name, env_prefix, frames, prior_buf_count):
    cmd = f"{env_prefix}gpu-probe wayland-egl-window {frames}"
    status, output = guest_run(cmd, check=False, timeout=90)
    (out / f"{name}.txt").write_text(output)
    parsed = parse_probe_output(output)
    parsed["rc"] = status
    parsed["renderer_kind"] = classify_renderer(parsed["renderer"])
    time.sleep(0.3)
    _, wm_log = run_status(vm, "cat /tmp/ferrion-wm.log 2>/dev/null || true", 20)
    all_bufs = parse_surface_buffers(wm_log)
    new_bufs = all_bufs[prior_buf_count:]
    parsed["new_surface_buffers"] = new_bufs
    parsed["total_dmabuf_commits"] = sum(entry["dmabuf_commits"] for entry in new_bufs)
    parsed["total_shm_commits"] = sum(entry["shm_commits"] for entry in new_bufs)
    parsed["total_client_dmabuf_imports"] = sum(entry["client_dmabuf_imports"] for entry in new_bufs)
    return parsed, len(all_bufs), wm_log


def run_wayland_egl_gpu(args, out, vm_cls, root_shell, run_status):
    if args.arch != "x86_64":
        return False, f"wayland-egl-gpu requires x86_64 (got {args.arch})"
    if not os.path.exists("/dev/dri"):
        return False, "host has no /dev/dri for Venus 3D"

    record = {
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
            args, out, "venus", TRACE_EVENTS, vm_cls, root_shell
        )
        record["vk_driver_mode"] = getattr(vm, "vk_driver_mode", None)
        if not wait_for_session(vm, run_status, args.timeout, out):
            record["problems"].append("initial default ferrion-wm session did not start")
            (out / "wayland-egl-gpu.json").write_text(json.dumps(record, indent=2) + "\n")
            return False, "; ".join(record["problems"])

        def guest_run(command, check=True, timeout=None):
            status, output = run_status(
                vm,
                "bash -c " + shlex.quote("source /tmp/ferrion-wm-session; " + command),
                args.timeout if timeout is None else timeout,
            )
            if check and status != 0:
                raise RuntimeError(f"guest command failed ({status}): {command}: {output[-500:]}")
            return status, output

        _, init_wm_log = run_status(vm, "cat /tmp/ferrion-wm.log 2>/dev/null || true", 20)
        _, init_session_env = run_status(vm, "cat /tmp/ferrion-wm-session 2>/dev/null || true", 20)
        init_buf_count = len(parse_surface_buffers(init_wm_log))

        default_case, _, init_wm_log = run_case(
            vm, run_status, guest_run, out, "default-llvmpipe-probe", "", DEFAULT_SW_FRAMES, init_buf_count
        )
        default_submits = len(vm.trace("virtio_gpu_cmd_ctx_submit"))
        default_scanout_blobs = len(vm.trace("virtio_gpu_cmd_set_scanout_blob"))
        (out / "init-ferrion-wm.log").write_text(init_wm_log)

        record["checks"]["default_llvmpipe"] = {
            "dmabuf_v3_present": "FERRION_DMABUF global=v3" in init_wm_log,
            "client_device_forced": "client_device=forced_default" in init_wm_log
            or "MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE" in init_session_env,
            "ctx_submit_count": default_submits,
            "set_scanout_blob_count": default_scanout_blobs,
            "probe": default_case,
        }
        if "FERRION_DMABUF global=v3" in init_wm_log:
            record["problems"].append("default llvmpipe session unexpectedly advertised dmabuf v3")
        if record["checks"]["default_llvmpipe"]["client_device_forced"]:
            record["problems"].append("default llvmpipe session unexpectedly set device-select override")
        if default_submits != 0 or default_scanout_blobs != 0:
            record["problems"].append(
                f"default llvmpipe session had GPU activity (submits={default_submits} blobs={default_scanout_blobs})"
            )
        if default_case["rc"] != 0 or not default_case["ok_marker"]:
            record["problems"].append(f"default llvmpipe Wayland EGL probe failed (rc={default_case['rc']})")
        else:
            if default_case["dmabuf_global"] != 0:
                record["problems"].append("default llvmpipe probe unexpectedly saw zwp_linux_dmabuf_v1")
            if default_case["get_display_ok"] != 1:
                record["problems"].append("default llvmpipe eglGetDisplay(wl_display) returned EGL_NO_DISPLAY")
            if default_case["renderer_kind"] != "llvmpipe":
                record["problems"].append(
                    f"default llvmpipe probe got renderer_kind={default_case['renderer_kind']}"
                )
            if default_case["device_software"] != 1:
                record["problems"].append(
                    f"default llvmpipe probe device_software={default_case['device_software']} (expected 1)"
                )
            if default_case["readback"] != EXPECTED_READBACK:
                record["problems"].append(
                    f"default llvmpipe probe readback={default_case['readback']} != {EXPECTED_READBACK}"
                )
            if default_case["total_shm_commits"] < DEFAULT_SW_FRAMES:
                record["problems"].append(
                    f"default llvmpipe probe shm_commits={default_case['total_shm_commits']} < {DEFAULT_SW_FRAMES}"
                )
            if default_case["total_dmabuf_commits"] != 0:
                record["problems"].append(
                    f"default llvmpipe probe unexpectedly committed {default_case['total_dmabuf_commits']} dmabufs"
                )

        stopped, stop_err = stop_wm(vm, run_status, guest_run, args.timeout)
        if not stopped:
            record["problems"].append(stop_err)
        else:
            run_status(vm, "rm -f /tmp/ferrion-wm-session /tmp/ferrion-wm.log /tmp/ferrion-wm.pid", 20)
            run_status(
                vm,
                "(FERRION_WM_GPU=1 /bin/bash /usr/lib/ferrion-wm-test-session </dev/null >/dev/null 2>&1 &)",
                20,
            )
            if not wait_for_session(vm, run_status, args.timeout, out):
                record["problems"].append("FERRION_WM_GPU=1 session did not start")

        if not record["problems"] or (stopped and wait_for_session(vm, run_status, 5, out)):
            _, pre_wm_log = run_status(vm, "cat /tmp/ferrion-wm.log 2>/dev/null || true", 20)
            buf_cursor = len(parse_surface_buffers(pre_wm_log))
            pre_trace_len = len(vm.trace())
            pre_submits = vm.trace("virtio_gpu_cmd_ctx_submit")
            pre_submit_count = len(pre_submits)
            pre_ctx_ids = extract_ctx_ids(pre_submits)

            gpu_case, buf_cursor, wm_log_after_gpu = run_case(
                vm, run_status, guest_run, out, "gpu-default-probe", "", GPU_FRAMES, buf_cursor
            )
            post_trace = vm.trace()[pre_trace_len:]
            post_submits = vm.trace("virtio_gpu_cmd_ctx_submit")
            post_ctx_ids = extract_ctx_ids(post_submits)
            new_ctx_ids = sorted(set(post_ctx_ids) - set(pre_ctx_ids))
            submit_stats = summarize_ctx_submits_per_frame(post_trace, pre_ctx_ids=pre_ctx_ids)

            sw_env_case, buf_cursor, _ = run_case(
                vm,
                run_status,
                guest_run,
                out,
                "gpu-always-sw-probe",
                "LIBGL_ALWAYS_SOFTWARE=1 ",
                OVERRIDE_FRAMES,
                buf_cursor,
            )
            override_case, buf_cursor, final_wm_log = run_case(
                vm,
                run_status,
                guest_run,
                out,
                "gpu-override-llvmpipe-probe",
                "MESA_LOADER_DRIVER_OVERRIDE=llvmpipe ",
                OVERRIDE_FRAMES,
                buf_cursor,
            )
            (out / "gpu-ferrion-wm.log").write_text(final_wm_log)

            wm_parsed = parse_wm_log(wm_log_after_gpu)
            wm_renderer = wm_parsed.get("renderer") or ""
            same_device = bool(
                gpu_case["renderer"]
                and wm_renderer
                and gpu_case["renderer"].strip() == wm_renderer.strip()
            )
            copy_us_stats = wm_parsed.get("copy_us")
            copy_us_max = copy_us_stats.get("max") if isinstance(copy_us_stats, dict) else None
            record["checks"]["wm_gpu"] = {
                "dmabuf_v3_present": "FERRION_DMABUF global=v3" in wm_log_after_gpu,
                "client_dmabuf_imports": gpu_case["total_client_dmabuf_imports"],
                "copy_us_max": copy_us_max,
                "renderer_kind": classify_renderer(wm_renderer),
                "same_device_as_probe": same_device,
                "submits_before_probe": pre_submit_count,
                "submits_after_probe": len(post_submits),
                "new_ctx_ids": new_ctx_ids,
                **submit_stats,
            }
            record["checks"]["gpu_default"] = gpu_case
            record["checks"]["gpu_always_sw"] = sw_env_case
            record["checks"]["gpu_override_llvmpipe"] = override_case

            if not record["checks"]["wm_gpu"]["dmabuf_v3_present"]:
                record["problems"].append("FERRION_WM_GPU=1 session did not advertise dmabuf v3")
            if gpu_case["rc"] != 0 or not gpu_case["ok_marker"]:
                record["problems"].append(f"FERRION_WM_GPU=1 Wayland EGL probe failed (rc={gpu_case['rc']})")
            else:
                if gpu_case["dmabuf_global"] != 1:
                    record["problems"].append("GPU Wayland EGL probe did not see zwp_linux_dmabuf_v1")
                if gpu_case["get_display_ok"] != 1:
                    record["problems"].append("GPU eglGetDisplay(wl_display) returned EGL_NO_DISPLAY")
                if gpu_case["renderer_kind"] != "zink+venus":
                    record["problems"].append(
                        f"GPU Wayland EGL probe got renderer_kind={gpu_case['renderer_kind']} (expected zink+venus)"
                    )
                if gpu_case["device_software"] != 0:
                    record["problems"].append(
                        f"GPU Wayland EGL probe device_software={gpu_case['device_software']} (expected 0)"
                    )
                if gpu_case["readback"] != EXPECTED_READBACK:
                    record["problems"].append(
                        f"GPU Wayland EGL probe readback={gpu_case['readback']} != {EXPECTED_READBACK}"
                    )
                if not same_device:
                    record["problems"].append("GPU Wayland EGL probe renderer did not match compositor renderer")
                if gpu_case["total_dmabuf_commits"] < GPU_FRAMES:
                    record["problems"].append(
                        f"GPU Wayland EGL probe dmabuf_commits={gpu_case['total_dmabuf_commits']} < {GPU_FRAMES}"
                    )
                if gpu_case["total_shm_commits"] != 0:
                    record["problems"].append(
                        f"GPU Wayland EGL probe committed {gpu_case['total_shm_commits']} shm buffers (expected 0)"
                    )
                if record["checks"]["wm_gpu"]["client_dmabuf_imports"] < 1:
                    record["problems"].append("compositor recorded 0 client dmabuf imports")
                copy_max = record["checks"]["wm_gpu"]["copy_us_max"]
                if copy_max is not None and copy_max != 0:
                    record["problems"].append(f"compositor copy_us_max={copy_max} (expected 0)")
                if len(post_submits) <= pre_submit_count:
                    record["problems"].append("no new virtio_gpu_cmd_ctx_submit events during GPU probe")
                if not new_ctx_ids:
                    record["problems"].append("no new client Venus ctx_id observed during GPU probe")

            for label, case in (
                ("LIBGL_ALWAYS_SOFTWARE=1", sw_env_case),
                ("MESA_LOADER_DRIVER_OVERRIDE=llvmpipe", override_case),
            ):
                if case["rc"] != 0 or not case["ok_marker"]:
                    record["problems"].append(f"{label} probe failed (rc={case['rc']})")
                    continue
                if case["get_display_ok"] != 1:
                    record["problems"].append(f"{label} eglGetDisplay(wl_display) returned EGL_NO_DISPLAY")
                if case["renderer_kind"] != "llvmpipe":
                    record["problems"].append(
                        f"{label} got renderer_kind={case['renderer_kind']} (expected llvmpipe)"
                    )
                if case["device_software"] != 1:
                    record["problems"].append(
                        f"{label} device_software={case['device_software']} (expected 1)"
                    )
                if case["readback"] != EXPECTED_READBACK:
                    record["problems"].append(
                        f"{label} readback={case['readback']} != {EXPECTED_READBACK}"
                    )
                if case["total_shm_commits"] < OVERRIDE_FRAMES:
                    record["problems"].append(
                        f"{label} shm_commits={case['total_shm_commits']} < {OVERRIDE_FRAMES}"
                    )
                if case["total_dmabuf_commits"] != 0:
                    record["problems"].append(
                        f"{label} unexpectedly committed {case['total_dmabuf_commits']} dmabufs"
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

    (out / "wayland-egl-gpu.json").write_text(json.dumps(record, indent=2) + "\n")
    if record["problems"]:
        return False, "; ".join(record["problems"])

    gpu_c = record["checks"]["gpu_default"]
    sw_c = record["checks"]["default_llvmpipe"]["probe"]
    wm_g = record["checks"]["wm_gpu"]
    return (
        True,
        f"gpu={gpu_c['renderer_kind']} get_display_ok={gpu_c['get_display_ok']} "
        f"device_software={gpu_c['device_software']} same_device={wm_g['same_device_as_probe']} "
        f"dmabuf={gpu_c['total_dmabuf_commits']} shm={gpu_c['total_shm_commits']} "
        f"imports={wm_g['client_dmabuf_imports']} wm={wm_g.get('wm_ctx_submits_per_frame')}/f "
        f"client={wm_g.get('client_ctx_submits_per_frame')} copy_us_max={wm_g['copy_us_max']}; "
        f"default={sw_c['renderer_kind']} shm={sw_c['total_shm_commits']} dmabuf={sw_c['total_dmabuf_commits']}; "
        f"overrides=llvmpipe/shm",
    )
