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
    summarize_ctx_submits_per_frame,
    wait_for_session,
)

FRAME_COUNT = 600
MAX_WM_CTX_SUBMITS_PER_FRAME = 4.0
STOP_POLL_LIMIT = 150
WINDOW_POLL_LIMIT = 150
EXIT_POLL_LIMIT = 600
EXIT_TIMEOUT_S = 120.0
REGION_INSET_PX = 16
CHANNEL_DIFF_TOL = 8
MIN_BG_DIFF_PIXELS = 1000
MIN_MOTION_DIFF_PIXELS = 200
MIN_UNIQUE_COLORS = 4
TRACE_EVENTS = (
    "virtio_gpu_cmd_ctx_submit",
    "virtio_gpu_fence_resp",
    "virtio_gpu_cmd_set_scanout_blob",
    "virtio_gpu_cmd_res_create_blob",
)


def region_stats(frame_a, frame_b, rect):
    x0, y0, x1, y1 = rect
    assert 0 <= x0 < x1 <= frame_a.width
    assert 0 <= y0 < y1 <= frame_a.height
    assert (frame_a.width, frame_a.height) == (frame_b.width, frame_b.height)
    diff_pixels = 0
    max_channel_diff = 0
    total = (x1 - x0) * (y1 - y0)
    unique_a = set()
    unique_b = set()
    a_rgb = frame_a.rgb
    b_rgb = frame_b.rgb
    w = frame_a.width
    for y in range(y0, y1):
        row = y * w
        for x in range(x0, x1):
            off = (row + x) * 3
            ar, ag, ab = a_rgb[off], a_rgb[off + 1], a_rgb[off + 2]
            br, bg, bb = b_rgb[off], b_rgb[off + 1], b_rgb[off + 2]
            if len(unique_a) < 64:
                unique_a.add((ar >> 3, ag >> 3, ab >> 3))
            if len(unique_b) < 64:
                unique_b.add((br >> 3, bg >> 3, bb >> 3))
            d = max(abs(ar - br), abs(ag - bg), abs(ab - bb))
            if d > max_channel_diff:
                max_channel_diff = d
            if d > CHANNEL_DIFF_TOL:
                diff_pixels += 1
    return {
        "rect": [x0, y0, x1, y1],
        "total_pixels": total,
        "diff_pixels": diff_pixels,
        "diff_fraction": diff_pixels / total if total else 0.0,
        "max_channel_diff": max_channel_diff,
        "unique_a": len(unique_a),
        "unique_b": len(unique_b),
    }


def extract_ctx_counts(trace_lines):
    counts = {}
    for line in trace_lines:
        match = re.search(r"\bctx(?:_id)?[=\s]+(0x[0-9a-fA-F]+|\d+)", line)
        if match:
            cid = match.group(1)
            counts[cid] = counts.get(cid, 0) + 1
    return counts


def extract_ctx_ids(trace_lines):
    return sorted(extract_ctx_counts(trace_lines).keys())


def window_rect(win, width, height):
    layout = win.get("layout") or {}
    tile_pos = layout.get("tile_pos_in_workspace_view")
    win_off = layout.get("window_offset_in_tile") or [0, 0]
    win_size = layout.get("window_size")
    if tile_pos is None or win_size is None:
        return None
    x0 = int(round(tile_pos[0] + win_off[0]))
    y0 = int(round(tile_pos[1] + win_off[1]))
    x1 = x0 + int(win_size[0])
    y1 = y0 + int(win_size[1])
    ix0 = max(0, min(width - 1, x0 + REGION_INSET_PX))
    iy0 = max(0, min(height - 1, y0 + REGION_INSET_PX))
    ix1 = max(ix0 + 1, min(width, x1 - REGION_INSET_PX))
    iy1 = max(iy0 + 1, min(height, y1 - REGION_INSET_PX))
    if ix1 - ix0 < 32 or iy1 - iy0 < 32:
        return None
    return (ix0, iy0, ix1, iy1)


def parse_surface_buffers(wm_log):
    rows = []
    pattern = re.compile(
        r'FERRION_SURFACE_BUFFERS\s+title="([^"]*)"\s+app_id="([^"]*)"\s+'
        r"dmabuf_commits=(\d+)\s+shm_commits=(\d+)\s+other_commits=(\d+)\s+"
        r"client_dmabuf_imports=(\d+)(?:\s+role=(\S+))?"
    )
    for match in pattern.finditer(wm_log):
        rows.append(
            {
                "title": match.group(1),
                "app_id": match.group(2),
                "dmabuf_commits": int(match.group(3)),
                "shm_commits": int(match.group(4)),
                "other_commits": int(match.group(5)),
                "client_dmabuf_imports": int(match.group(6)),
                "role": match.group(7) or "",
            }
        )
    return rows


def run_vkcube(args, out, vm_cls, root_shell, run_status):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    record = {
        "gpu": "venus",
        "frames": FRAME_COUNT,
        "load_before": [round(x, 2) for x in os.getloadavg()],
        "checks": {},
        "timing": {},
        "vnc": {},
        "trace": {},
        "problems": [],
    }
    directory = None
    vm = None
    qmp_sock = None
    qmp_stream = None
    pre_trace_len = 0
    pre_submit_count = 0
    pre_blob_count = 0
    pre_scanout_count = 0
    pre_ctx_ids = []
    default_submits = 0
    default_scanout_blobs = 0
    try:
        directory, vm, qmp_sock, qmp_stream, _ = open_vm_and_shell(
            args, out, "venus", TRACE_EVENTS, vm_cls, root_shell
        )
        record["checks"]["vk_driver_mode"] = getattr(vm, "vk_driver_mode", None)

        if not wait_for_session(vm, run_status, args.timeout, out):
            record["problems"].append("initial llvmpipe session did not start")
            return False, "initial llvmpipe session did not start"

        _, init_wm_log = run_status(vm, "cat /tmp/ferrion-wm.log 2>/dev/null || true", 20)
        (out / "ferrion-wm-default.log").write_text(init_wm_log)
        _, init_session_env = run_status(vm, "cat /tmp/ferrion-wm-session 2>/dev/null || true", 20)
        if "FERRION_DMABUF global=v3" in init_wm_log:
            record["problems"].append("default llvmpipe session unexpectedly advertised dmabuf v3")
        if "client_device=forced_default" in init_wm_log or "MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE" in init_session_env:
            record["problems"].append("default llvmpipe session unexpectedly set MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE")
        default_submits = len(vm.trace("virtio_gpu_cmd_ctx_submit"))
        default_scanout_blobs = len(vm.trace("virtio_gpu_cmd_set_scanout_blob"))
        record["checks"]["default_llvmpipe"] = {
            "dmabuf_v3_present": "FERRION_DMABUF global=v3" in init_wm_log,
            "client_device_forced": "client_device=forced_default" in init_wm_log
            or "MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE" in init_session_env,
            "ctx_submit_count": default_submits,
            "set_scanout_blob_count": default_scanout_blobs,
        }
        if default_submits != 0 or default_scanout_blobs != 0:
            record["problems"].append(
                f"default llvmpipe session had GPU activity (submits={default_submits} blobs={default_scanout_blobs})"
            )

        def guest_run(command, check=True, timeout=None):
            status, output = run_status(
                vm,
                "bash -c " + shlex.quote("source /tmp/ferrion-wm-session; " + command),
                args.timeout if timeout is None else timeout,
            )
            if check and status != 0:
                raise RuntimeError(f"guest command failed ({status}): {command}: {output[-500:]}")
            return status, output

        old_pid = read_wm_pid(vm, run_status, args.timeout)
        if old_pid is None:
            record["problems"].append("missing /tmp/ferrion-wm.pid before GPU restart")
        else:
            guest_run("ferrion-wm msg action quit --skip-confirmation", check=False)
            st_old, _ = run_status(vm, f"kill -0 {old_pid} 2>/dev/null", args.timeout)
            if st_old == 0:
                run_status(vm, f"kill {old_pid} 2>/dev/null || true", args.timeout)
            stopped = False
            for _ in range(STOP_POLL_LIMIT):
                st_old, _ = run_status(vm, f"kill -0 {old_pid} 2>/dev/null", args.timeout)
                if st_old != 0:
                    stopped = True
                    break
                time.sleep(0.1)
            if not stopped:
                record["problems"].append(f"initial ferrion-wm PID {old_pid} did not exit")

            run_status(vm, "rm -f /tmp/ferrion-wm-session /tmp/ferrion-wm.log /tmp/ferrion-wm.pid", 20)
            run_status(
                vm,
                "(FERRION_WM_GPU=1 /bin/bash /usr/lib/ferrion-wm-test-session </dev/null >/dev/null 2>&1 &)",
                20,
            )
            if not wait_for_session(vm, run_status, args.timeout, out):
                record["problems"].append("FERRION_WM_GPU=1 session did not start")

        if not record["problems"]:
            st_bin, out_bin = run_status(vm, "command -v vkcube", 20)
            record["checks"]["vkcube_binary"] = {"status": st_bin, "path": out_bin.strip()}
            if st_bin != 0:
                record["problems"].append("vkcube binary not installed in image")

        if not record["problems"]:
            run_status(vm, "rm -f /tmp/vkcube-bad.out /tmp/vkcube-bad.rc", 20)
            bad_cmd = (
                "source /tmp/ferrion-wm-session; "
                "env -u MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE "
                "VK_DRIVER_FILES=/usr/share/vulkan/icd.d/virtio_icd.x86_64.json "
                "vkcube --gpu_number 1 --c 60 --wsi wayland > /tmp/vkcube-bad.out 2>&1; "
                "printf '%d\\n' \"$?\" > /tmp/vkcube-bad.rc"
            )
            run_status(vm, "bash -c " + shlex.quote(bad_cmd), 60)
            _, raw_bad_rc = run_status(vm, "cat /tmp/vkcube-bad.rc 2>/dev/null || true", 15)
            _, bad_out = run_status(vm, "cat /tmp/vkcube-bad.out 2>/dev/null || true", 15)
            (out / "vkcube-gpu1.out").write_text(bad_out)
            bad_rc_match = re.search(r"(-?\d+)", raw_bad_rc)
            bad_rc = int(bad_rc_match.group(1)) if bad_rc_match else None
            st_wm_ipc, _ = guest_run("ferrion-wm msg --json outputs >/dev/null", check=False, timeout=20)
            record["checks"]["cross_device_probe"] = {
                "gpu_number": 1,
                "rc": bad_rc,
                "wm_ipc_alive": st_wm_ipc == 0,
            }
            if bad_rc is None or bad_rc == 0:
                record["problems"].append(
                    f"expected vkcube --gpu_number 1 under Venus to fail on its own, got rc={bad_rc}"
                )
            if st_wm_ipc != 0:
                record["problems"].append("ferrion-wm stopped responding after vkcube --gpu_number 1")

        if not record["problems"]:
            bg_frame = vm.screenshot()
            bg_frame.save_png(out / "bg-before.png")
            record["vnc"]["bg_source"] = vm.last_capture_source
            pre_trace_len = len(vm.trace())
            pre_submits = vm.trace("virtio_gpu_cmd_ctx_submit")
            pre_submit_count = len(pre_submits)
            pre_ctx_ids = extract_ctx_ids(pre_submits)
            pre_blob_count = len(vm.trace("virtio_gpu_cmd_res_create_blob"))
            pre_scanout_count = len(vm.trace("virtio_gpu_cmd_set_scanout_blob"))

            run_status(vm, "rm -f /tmp/vkcube.out /tmp/vkcube.rc /tmp/vkcube.t0 /tmp/vkcube.t1 /tmp/vkcube.pid", 20)
            launch_cmd = (
                "(source /tmp/ferrion-wm-session; "
                "date +%s%N > /tmp/vkcube.t0 2>/dev/null || true; "
                f"vkcube --c {FRAME_COUNT} --wsi wayland > /tmp/vkcube.out 2>&1; "
                "rc=$?; "
                "date +%s%N > /tmp/vkcube.t1 2>/dev/null || true; "
                "printf '%d\\n' \"$rc\" > /tmp/vkcube.rc) &"
            )
            t0_host = time.monotonic()
            run_status(vm, "bash -c " + shlex.quote(launch_cmd), 20)

            gpu_wm_pid = read_wm_pid(vm, run_status, 15)
            vk_win = None
            deadline = time.monotonic() + 30.0
            for _ in range(WINDOW_POLL_LIMIT):
                st_rc, _ = run_status(vm, "test -f /tmp/vkcube.rc", 10)
                if st_rc == 0:
                    break
                if gpu_wm_pid is not None:
                    st_wm, _ = run_status(vm, f"kill -0 {gpu_wm_pid} 2>/dev/null", 10)
                    if st_wm != 0:
                        record["problems"].append(f"ferrion-wm PID {gpu_wm_pid} exited while waiting for vkcube")
                        break
                st_w, raw_wins = guest_run(
                    "ferrion-wm msg --json windows", check=False, timeout=35
                )
                if st_w == 0:
                    try:
                        wins = parse_json_array(raw_wins)
                    except RuntimeError:
                        wins = []
                    for w in wins:
                        title = (w.get("title") or "").lower()
                        app_id = (w.get("app_id") or "").lower()
                        if "vkcube" in title or "vkcube" in app_id or "vulkan cube" in title:
                            vk_win = w
                            break
                    if vk_win is None and wins:
                        vk_win = wins[0]
                    if vk_win is not None:
                        break
                if time.monotonic() >= deadline:
                    break
                time.sleep(0.1)

            frame1 = None
            frame2 = None
            rect = None
            if vk_win is None:
                record["problems"].append("vkcube window did not map before exit or timeout")
            else:
                record["checks"]["window"] = vk_win
                rect = window_rect(vk_win, bg_frame.width, bg_frame.height)
                if rect is None:
                    record["problems"].append(f"could not determine vkcube window rect from {vk_win.get('layout')}")
                else:
                    time.sleep(0.25)
                    frame1 = vm.screenshot()
                    frame1.save_png(out / "vkcube-frame1.png")
                    record["vnc"]["frame1_source"] = vm.last_capture_source
                    time.sleep(0.6)
                    st_done_mid, _ = run_status(vm, "test -f /tmp/vkcube.rc", 10)
                    record["checks"]["exited_before_frame2"] = st_done_mid == 0
                    frame2 = vm.screenshot()
                    frame2.save_png(out / "vkcube-frame2.png")
                    record["vnc"]["frame2_source"] = vm.last_capture_source

            finished = False
            exit_deadline = time.monotonic() + EXIT_TIMEOUT_S
            for _ in range(EXIT_POLL_LIMIT):
                st_rc, _ = run_status(vm, "test -f /tmp/vkcube.rc", 10)
                if st_rc == 0:
                    finished = True
                    break
                if time.monotonic() >= exit_deadline:
                    break
                time.sleep(0.2)
            t1_host = time.monotonic()

            if not finished:
                record["problems"].append(f"vkcube --c {FRAME_COUNT} did not exit within {EXIT_TIMEOUT_S}s")

            time.sleep(0.5)

            _, raw_rc = run_status(vm, "cat /tmp/vkcube.rc 2>/dev/null || true", 15)
            _, vk_out = run_status(vm, "cat /tmp/vkcube.out 2>/dev/null || true", 15)
            _, raw_t0 = run_status(vm, "cat /tmp/vkcube.t0 2>/dev/null || true", 15)
            _, raw_t1 = run_status(vm, "cat /tmp/vkcube.t1 2>/dev/null || true", 15)
            (out / "vkcube.out").write_text(vk_out)
            record["checks"]["vkcube_output"] = vk_out.strip()

            rc_match = re.search(r"(-?\d+)", raw_rc)
            vk_rc = int(rc_match.group(1)) if rc_match else None
            record["checks"]["vkcube_rc"] = vk_rc
            if vk_rc != 0:
                record["problems"].append(f"vkcube exited with rc={vk_rc}: {vk_out.strip()[:300]}")

            gpu_match = re.search(r"Selected GPU\s+\d+:\s*(.+?),\s*type:\s*(\S+)", vk_out)
            selected_gpu = gpu_match.group(1).strip() if gpu_match else None
            selected_gpu_type = gpu_match.group(2).strip() if gpu_match else None
            record["checks"]["selected_gpu"] = selected_gpu
            record["checks"]["selected_gpu_type"] = selected_gpu_type
            if not selected_gpu:
                record["problems"].append("vkcube output missing 'Selected GPU' line")
            else:
                low = selected_gpu.lower()
                low_type = (selected_gpu_type or "").lower()
                if "llvmpipe" in low or "lavapipe" in low or "cpu" in low_type:
                    record["problems"].append(
                        f"vkcube ran on CPU/lavapipe instead of Venus: {selected_gpu} ({selected_gpu_type})"
                    )

            host_elapsed_ms = (t1_host - t0_host) * 1000.0
            guest_elapsed_ms = None
            m0 = re.search(r"(\d{15,})", raw_t0)
            m1 = re.search(r"(\d{15,})", raw_t1)
            if m0 and m1:
                dt_ns = int(m1.group(1)) - int(m0.group(1))
                if 0 < dt_ns < 600_000_000_000:
                    guest_elapsed_ms = dt_ns / 1_000_000.0
            elapsed_ms = guest_elapsed_ms if guest_elapsed_ms is not None else host_elapsed_ms
            record["timing"] = {
                "guest_elapsed_ms": round(guest_elapsed_ms, 3) if guest_elapsed_ms is not None else None,
                "host_elapsed_ms": round(host_elapsed_ms, 3),
                "elapsed_ms": round(elapsed_ms, 3),
                "ms_per_frame": round(elapsed_ms / FRAME_COUNT, 4),
                "fps": round(FRAME_COUNT / (elapsed_ms / 1000.0), 2) if elapsed_ms > 0 else 0.0,
            }

            if rect is not None and frame1 is not None and frame2 is not None:
                bg_vs_1 = region_stats(bg_frame, frame1, rect)
                bg_vs_2 = region_stats(bg_frame, frame2, rect)
                f1_vs_f2 = region_stats(frame1, frame2, rect)
                record["vnc"]["bg_vs_frame1"] = bg_vs_1
                record["vnc"]["bg_vs_frame2"] = bg_vs_2
                record["vnc"]["frame1_vs_frame2"] = f1_vs_f2
                if bg_vs_1["diff_pixels"] < MIN_BG_DIFF_PIXELS or bg_vs_1["unique_b"] < MIN_UNIQUE_COLORS:
                    record["problems"].append(
                        f"frame1 window region looks background-only or flat (diff={bg_vs_1['diff_pixels']}, unique={bg_vs_1['unique_b']})"
                    )
                if bg_vs_2["diff_pixels"] < MIN_BG_DIFF_PIXELS or bg_vs_2["unique_b"] < MIN_UNIQUE_COLORS:
                    record["problems"].append(
                        f"frame2 window region looks background-only or flat (diff={bg_vs_2['diff_pixels']}, unique={bg_vs_2['unique_b']})"
                    )
                if f1_vs_f2["diff_pixels"] < MIN_MOTION_DIFF_PIXELS:
                    record["problems"].append(
                        f"vkcube frame1 and frame2 window regions did not differ (diff={f1_vs_f2['diff_pixels']})"
                    )

        _, wm_log = run_status(vm, "cat /tmp/ferrion-wm.log 2>/dev/null || true", 30)
        (out / "ferrion-wm.log").write_text(wm_log)
        wm_parsed = parse_wm_log(wm_log)
        client_dev_match = re.search(r"FERRION_PRESENTER\s+client_device=(\w+)", wm_log)
        client_device_mode = client_dev_match.group(1) if client_dev_match else None
        wm_renderer = wm_parsed.get("renderer")
        selected_gpu = record["checks"].get("selected_gpu")
        same_device = bool(selected_gpu and wm_renderer and selected_gpu in wm_renderer)
        record["checks"]["wm_log"] = {
            "renderer": wm_renderer,
            "presenter_mode": wm_parsed.get("presenter_mode"),
            "presenter_swapchain": wm_parsed.get("presenter_swapchain"),
            "client_device": client_device_mode,
            "same_device_as_vkcube": same_device,
            "frame_count": wm_parsed.get("frame_count"),
            "frame_us": wm_parsed.get("frame_us"),
            "copy_us": wm_parsed.get("copy_us"),
        }
        if client_device_mode != "forced_default":
            record["problems"].append(
                f"expected FERRION_PRESENTER client_device=forced_default, got {client_device_mode!r}"
            )
        if selected_gpu and not same_device:
            record["problems"].append(
                f"vkcube device {selected_gpu!r} does not match ferrion-wm renderer {wm_renderer!r}"
            )
        if "frame presentation failed" in wm_log:
            record["problems"].append("frame presentation failed logged in ferrion-wm.log")
        copy_max = (wm_parsed.get("copy_us") or {}).get("max")
        if copy_max is None or copy_max != 0:
            record["problems"].append(f"expected compositor copy_us max=0, got {copy_max}")

        surf_rows = parse_surface_buffers(wm_log)
        record["checks"]["surface_buffers"] = surf_rows
        vk_rows = [
            row
            for row in surf_rows
            if "vkcube" in row["title"].lower() or "vkcube" in row["app_id"].lower()
        ]
        if not vk_rows:
            record["problems"].append(
                f"ferrion-wm log missing FERRION_SURFACE_BUFFERS for vkcube (saw {surf_rows})"
            )
        else:
            dmabuf_commits = sum(r["dmabuf_commits"] for r in vk_rows)
            shm_commits = sum(r["shm_commits"] for r in vk_rows)
            dmabuf_imports = sum(r["client_dmabuf_imports"] for r in vk_rows)
            record["checks"]["vkcube_buffers"] = {
                "dmabuf_commits": dmabuf_commits,
                "shm_commits": shm_commits,
                "client_dmabuf_imports": dmabuf_imports,
            }
            if dmabuf_imports <= 0:
                record["problems"].append(f"expected vkcube client_dmabuf_imports > 0, got {dmabuf_imports}")
            if dmabuf_commits <= 0:
                record["problems"].append(f"expected vkcube dmabuf_commits > 0, got {dmabuf_commits}")
            if shm_commits != 0:
                record["problems"].append(f"expected vkcube shm_commits == 0, got {shm_commits}")

    except Exception as exc:
        record["problems"].append(str(exc))
    finally:
        if qmp_stream is not None:
            try:
                qmp_stream.close()
            except OSError:
                pass
        if qmp_sock is not None:
            try:
                qmp_sock.close()
            except OSError:
                pass
        if vm is not None:
            vm.close()
            all_trace = vm.trace()
            submits = vm.trace("virtio_gpu_cmd_ctx_submit")
            fences = vm.trace("virtio_gpu_fence_resp")
            scanouts = vm.trace("virtio_gpu_cmd_set_scanout_blob")
            blobs = vm.trace("virtio_gpu_cmd_res_create_blob")
            (out / "qemu-trace-submits.txt").write_text("\n".join(submits) + ("\n" if submits else ""))
            (out / "qemu-trace-blobs.txt").write_text("\n".join(blobs) + ("\n" if blobs else ""))
            all_ctx_counts = extract_ctx_counts(submits)
            all_ctx_ids = sorted(all_ctx_counts.keys())
            new_ctx_ids = sorted(set(all_ctx_ids) - set(pre_ctx_ids))
            submit_delta = len(submits) - pre_submit_count
            blob_delta = len(blobs) - pre_blob_count
            scanout_delta = len(scanouts) - pre_scanout_count
            submit_stats = summarize_ctx_submits_per_frame(
                all_trace[pre_trace_len:], pre_ctx_ids=pre_ctx_ids
            )
            record["trace"] = {
                "ctx_submit_delta": submit_delta,
                "ctx_submit_total": len(submits),
                "submits_by_ctx": all_ctx_counts,
                "fence_resp_total": len(fences),
                "res_create_blob_delta": blob_delta,
                "res_create_blob_total": len(blobs),
                "set_scanout_blob_delta": scanout_delta,
                "set_scanout_blob_total": len(scanouts),
                "pre_ctx_ids": pre_ctx_ids,
                "all_ctx_ids": all_ctx_ids,
                "new_ctx_ids": new_ctx_ids,
                **submit_stats,
            }
            if not record["problems"]:
                if submit_delta <= 0:
                    record["problems"].append(f"expected Venus ctx_submit delta > 0 during vkcube, got {submit_delta}")
                if not new_ctx_ids:
                    record["problems"].append(
                        f"expected vkcube client Venus ctx_id in trace submits (pre={pre_ctx_ids}, all={all_ctx_ids})"
                    )
                if blob_delta < 2:
                    record["problems"].append(f"expected res_create_blob delta >= 2 during vkcube, got {blob_delta}")
                if scanout_delta <= 0:
                    record["problems"].append(
                        f"expected set_scanout_blob delta > 0 during vkcube, got {scanout_delta}"
                    )
                wm_spf = submit_stats.get("wm_ctx_submits_per_frame")
                if wm_spf is None:
                    record["problems"].append(
                        f"expected single wm_ctx in vkcube trace (pre={pre_ctx_ids}, by_ctx={submit_stats.get('ctx_submits_by_ctx')})"
                    )
                elif wm_spf > MAX_WM_CTX_SUBMITS_PER_FRAME:
                    record["problems"].append(
                        f"vkcube wm_ctx submits/frame {wm_spf} > {MAX_WM_CTX_SUBMITS_PER_FRAME} "
                        f"(wm={submit_stats.get('wm_ctx')}, client={submit_stats.get('client_ctx_submits_per_frame')}, "
                        f"trace_frames={submit_stats.get('trace_frames')})"
                    )
        if directory is not None:
            directory.cleanup()

    record["load_after"] = [round(x, 2) for x in os.getloadavg()]
    summary_path = out / "vkcube.json"
    summary_path.write_text(json.dumps(record, indent=2) + "\n")
    if record["problems"]:
        return False, "; ".join(record["problems"]) + f"; see {summary_path}"
    ms = record["timing"].get("ms_per_frame")
    fps = record["timing"].get("fps")
    bufs = record["checks"].get("vkcube_buffers") or {}
    return (
        True,
        f"vkcube --c {FRAME_COUNT} ms/frame={ms} fps={fps} dmabuf={bufs.get('dmabuf_commits')} "
        f"shm={bufs.get('shm_commits')} imports={bufs.get('client_dmabuf_imports')} "
        f"wm={record['trace'].get('wm_ctx_submits_per_frame')}/f "
        f"client={record['trace'].get('client_ctx_submits_per_frame')} "
        f"new_ctx={record['trace'].get('new_ctx_ids')} copy_us=0; see {summary_path}",
    )
