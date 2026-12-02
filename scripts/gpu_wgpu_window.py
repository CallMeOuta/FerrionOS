import base64
import json
import os
import re
import shlex
import struct
import time
import zlib
from pathlib import Path

from desktop_gpu import (
    open_vm_and_shell,
    parse_json_array,
    parse_wm_log,
    read_wm_pid,
    wait_for_session,
)
from gpu_vkcube import (
    extract_ctx_counts,
    extract_ctx_ids,
    parse_surface_buffers,
)

WINDOW_FRAMES = 60
WINDOW_HOLD_MS = 1500
STOP_POLL_LIMIT = 150
WINDOW_POLL_LIMIT = 150
EXIT_POLL_LIMIT = 300
EXIT_TIMEOUT_S = 90.0
CHANNEL_DIFF_TOL = 8
MAX_DIFF_FRACTION = 0.02
MIN_UNIQUE_COLORS = 4
MAX_PNG_CHUNKS = 4096
MAX_PNG_B64_BYTES = 16 * 1024 * 1024
TRACE_EVENTS = (
    "virtio_gpu_cmd_ctx_submit",
    "virtio_gpu_fence_resp",
    "virtio_gpu_cmd_set_scanout_blob",
    "virtio_gpu_cmd_res_create_blob",
)


def paeth(a, b, c):
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png_rgb(data):
    if len(data) < 8 or data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("invalid PNG header")
    pos = 8
    width = 0
    height = 0
    bit_depth = 0
    color_type = 0
    idat = bytearray()
    for _ in range(MAX_PNG_CHUNKS):
        if pos + 12 > len(data):
            break
        length, kind = struct.unpack(">I4s", data[pos : pos + 8])
        pos += 8
        chunk = data[pos : pos + length]
        pos += length + 4
        if kind == b"IHDR":
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(
                ">IIBBBBB", chunk
            )
            if bit_depth != 8 or comp != 0 or filt != 0 or interlace != 0:
                raise ValueError(
                    f"unsupported PNG format depth={bit_depth} comp={comp} filt={filt} interlace={interlace}"
                )
            if color_type not in (2, 6):
                raise ValueError(f"unsupported PNG color_type={color_type}")
        elif kind == b"IDAT":
            idat.extend(chunk)
        elif kind == b"IEND":
            break
    if width <= 0 or height <= 0:
        raise ValueError("PNG missing IHDR")
    bpp = 4 if color_type == 6 else 3
    stride = width * bpp
    raw = zlib.decompress(bytes(idat))
    expected = (stride + 1) * height
    if len(raw) != expected:
        raise ValueError(f"unexpected PNG payload size {len(raw)} != {expected}")
    prev = bytearray(stride)
    rgb = bytearray(width * height * 3)
    in_pos = 0
    out_pos = 0
    for _ in range(height):
        ftype = raw[in_pos]
        in_pos += 1
        row = bytearray(raw[in_pos : in_pos + stride])
        in_pos += stride
        if ftype == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                up = prev[i]
                up_left = prev[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + paeth(left, up, up_left)) & 0xFF
        elif ftype != 0:
            raise ValueError(f"unsupported PNG filter type {ftype}")
        prev = row
        if bpp == 4:
            for i in range(0, stride, 4):
                rgb[out_pos] = row[i]
                rgb[out_pos + 1] = row[i + 1]
                rgb[out_pos + 2] = row[i + 2]
                out_pos += 3
        else:
            rgb[out_pos : out_pos + stride] = row
            out_pos += stride
    return width, height, bytes(rgb)


def exact_window_rect(win, screen_w, screen_h):
    layout = win.get("layout") or {}
    tile_pos = layout.get("tile_pos_in_workspace_view")
    win_off = layout.get("window_offset_in_tile") or [0, 0]
    win_size = layout.get("window_size")
    if tile_pos is None or win_size is None:
        return None
    x0 = int(round(tile_pos[0] + win_off[0]))
    y0 = int(round(tile_pos[1] + win_off[1]))
    w = int(win_size[0])
    h = int(win_size[1])
    if w <= 0 or h <= 0 or x0 < 0 or y0 < 0 or x0 + w > screen_w or y0 + h > screen_h:
        return None
    return (x0, y0, w, h)


def compare_vnc_crop_to_rgb(frame, rect, ref_w, ref_h, ref_rgb):
    x0, y0, w, h = rect
    assert (w, h) == (ref_w, ref_h)
    assert 0 <= x0 and x0 + w <= frame.width
    assert 0 <= y0 and y0 + h <= frame.height
    total = w * h
    diff_pixels = 0
    max_channel_diff = 0
    sum_abs_diff = 0
    unique_vnc = set()
    unique_ref = set()
    v_rgb = frame.rgb
    fw = frame.width
    for y in range(h):
        v_row = (y0 + y) * fw + x0
        r_row = y * w
        for x in range(w):
            vo = (v_row + x) * 3
            ro = (r_row + x) * 3
            vr, vg, vb = v_rgb[vo], v_rgb[vo + 1], v_rgb[vo + 2]
            rr, rg, rb = ref_rgb[ro], ref_rgb[ro + 1], ref_rgb[ro + 2]
            if len(unique_vnc) < 64:
                unique_vnc.add((vr >> 3, vg >> 3, vb >> 3))
            if len(unique_ref) < 64:
                unique_ref.add((rr >> 3, rg >> 3, rb >> 3))
            d = max(abs(vr - rr), abs(vg - rg), abs(vb - rb))
            sum_abs_diff += abs(vr - rr) + abs(vg - rg) + abs(vb - rb)
            if d > max_channel_diff:
                max_channel_diff = d
            if d > CHANNEL_DIFF_TOL:
                diff_pixels += 1
    return {
        "rect": [x0, y0, x0 + w, y0 + h],
        "width": w,
        "height": h,
        "total_pixels": total,
        "channel_tolerance": CHANNEL_DIFF_TOL,
        "max_diff_fraction_allowed": MAX_DIFF_FRACTION,
        "diff_pixels": diff_pixels,
        "diff_fraction": diff_pixels / total if total else 0.0,
        "max_channel_diff": max_channel_diff,
        "mean_channel_diff": round(sum_abs_diff / (total * 3), 4) if total else 0.0,
        "unique_vnc": len(unique_vnc),
        "unique_ref": len(unique_ref),
    }


def run_wgpu_window(args, out, vm_cls, root_shell, run_status):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    record = {
        "gpu": "venus",
        "frames": WINDOW_FRAMES,
        "channel_tolerance": CHANNEL_DIFF_TOL,
        "max_diff_fraction_allowed": MAX_DIFF_FRACTION,
        "load_before": [round(x, 2) for x in os.getloadavg()],
        "checks": {},
        "vnc": {},
        "trace": {},
        "problems": [],
    }
    directory = None
    vm = None
    qmp_sock = None
    qmp_stream = None
    pre_submit_count = 0
    pre_blob_count = 0
    pre_scanout_count = 0
    pre_ctx_ids = []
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
        default_submits = len(vm.trace("virtio_gpu_cmd_ctx_submit"))
        default_scanout_blobs = len(vm.trace("virtio_gpu_cmd_set_scanout_blob"))
        record["checks"]["default_llvmpipe"] = {
            "dmabuf_v3_present": "FERRION_DMABUF global=v3" in init_wm_log,
            "client_device_forced": "client_device=forced_default" in init_wm_log
            or "MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE" in init_session_env,
            "ctx_submit_count": default_submits,
            "set_scanout_blob_count": default_scanout_blobs,
        }
        if "FERRION_DMABUF global=v3" in init_wm_log:
            record["problems"].append("default llvmpipe session unexpectedly advertised dmabuf v3")
        if record["checks"]["default_llvmpipe"]["client_device_forced"]:
            record["problems"].append("default llvmpipe session unexpectedly set device-select override")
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
            st_win, out_win = run_status(vm, "command -v wgpu-hello-window", 20)
            st_hd, out_hd = run_status(vm, "command -v wgpu-hello-headless", 20)
            record["checks"]["binaries"] = {
                "window_status": st_win,
                "window_path": out_win.strip(),
                "headless_status": st_hd,
                "headless_path": out_hd.strip(),
            }
            if st_win != 0:
                record["problems"].append("wgpu-hello-window binary not installed in image")
            if st_hd != 0:
                record["problems"].append("wgpu-hello-headless binary not installed in image")

        if not record["problems"]:
            pre_submits = vm.trace("virtio_gpu_cmd_ctx_submit")
            pre_submit_count = len(pre_submits)
            pre_ctx_ids = extract_ctx_ids(pre_submits)
            pre_blob_count = len(vm.trace("virtio_gpu_cmd_res_create_blob"))
            pre_scanout_count = len(vm.trace("virtio_gpu_cmd_set_scanout_blob"))

            run_status(vm, "rm -f /tmp/wgpu-win.out /tmp/wgpu-win.rc /tmp/wgpu-ref.png /tmp/wgpu-ref.out", 20)
            launch_cmd = (
                "(source /tmp/ferrion-wm-session; "
                f"wgpu-hello-window --static --frames {WINDOW_FRAMES} --hold-ms {WINDOW_HOLD_MS} "
                "> /tmp/wgpu-win.out 2>&1; "
                "printf '%d\\n' \"$?\" > /tmp/wgpu-win.rc) &"
            )
            run_status(vm, "bash -c " + shlex.quote(launch_cmd), 20)

            win_obj = None
            deadline = time.monotonic() + 30.0
            for _ in range(WINDOW_POLL_LIMIT):
                st_rc, _ = run_status(vm, "test -f /tmp/wgpu-win.rc", 10)
                if st_rc == 0:
                    break
                st_w, raw_wins = guest_run("ferrion-wm msg --json windows", check=False, timeout=30)
                if st_w == 0:
                    try:
                        wins = parse_json_array(raw_wins)
                    except RuntimeError:
                        wins = []
                    for w in wins:
                        title = (w.get("title") or "").lower()
                        if "wgpu-hello" in title:
                            win_obj = w
                            break
                    if win_obj is None and wins:
                        win_obj = wins[0]
                    if win_obj is not None:
                        break
                if time.monotonic() >= deadline:
                    break
                time.sleep(0.1)

            win_frame = None
            rect = None
            if win_obj is None:
                record["problems"].append("wgpu-hello-window did not map before exit or timeout")
            else:
                record["checks"]["window"] = win_obj
                time.sleep(0.5)
                win_frame = vm.screenshot()
                win_frame.save_png(out / "wgpu-window.png")
                record["vnc"]["window_source"] = vm.last_capture_source
                rect = exact_window_rect(win_obj, win_frame.width, win_frame.height)
                if rect is None:
                    record["problems"].append(
                        f"could not determine wgpu-hello window rect from {win_obj.get('layout')}"
                    )

            finished = False
            exit_deadline = time.monotonic() + EXIT_TIMEOUT_S
            for _ in range(EXIT_POLL_LIMIT):
                st_rc, _ = run_status(vm, "test -f /tmp/wgpu-win.rc", 10)
                if st_rc == 0:
                    finished = True
                    break
                if time.monotonic() >= exit_deadline:
                    break
                time.sleep(0.2)
            if not finished:
                record["problems"].append(f"wgpu-hello-window did not exit within {EXIT_TIMEOUT_S}s")

            time.sleep(0.5)
            _, raw_rc = run_status(vm, "cat /tmp/wgpu-win.rc 2>/dev/null || true", 15)
            _, win_out = run_status(vm, "cat /tmp/wgpu-win.out 2>/dev/null || true", 15)
            (out / "wgpu-window.out").write_text(win_out)
            record["checks"]["window_output"] = win_out.strip()

            rc_match = re.search(r"(-?\d+)", raw_rc)
            win_rc = int(rc_match.group(1)) if rc_match else None
            record["checks"]["window_rc"] = win_rc
            if win_rc != 0:
                record["problems"].append(f"wgpu-hello-window exited with rc={win_rc}: {win_out.strip()[:300]}")

            adapter_match = re.search(
                r"adapter:\s*(.+)\s+\(([^,()]+),\s*([^,()]+),\s*driver\s+",
                win_out,
            )
            selected_gpu = adapter_match.group(1).strip() if adapter_match else None
            selected_type = adapter_match.group(2).strip() if adapter_match else None
            selected_backend = adapter_match.group(3).strip() if adapter_match else None
            record["checks"]["selected_gpu"] = selected_gpu
            record["checks"]["selected_gpu_type"] = selected_type
            record["checks"]["selected_backend"] = selected_backend
            if not selected_gpu:
                record["problems"].append("wgpu-hello-window output missing 'adapter:' line")
            else:
                low = selected_gpu.lower()
                low_type = (selected_type or "").lower()
                if "llvmpipe" in low or "lavapipe" in low or "cpu" in low_type:
                    record["problems"].append(
                        f"wgpu-hello-window ran on CPU instead of Venus: {selected_gpu} ({selected_type})"
                    )

            if rect is not None and win_frame is not None and not record["problems"]:
                _, _, rw, rh = rect
                st_ref, ref_out = guest_run(
                    f"wgpu-hello-headless /tmp/wgpu-ref.png {rw} {rh} > /tmp/wgpu-ref.out 2>&1; cat /tmp/wgpu-ref.out",
                    check=False,
                    timeout=90,
                )
                (out / "wgpu-headless.out").write_text(ref_out)
                record["checks"]["headless_rc"] = st_ref
                if st_ref != 0:
                    record["problems"].append(f"wgpu-hello-headless failed ({st_ref}): {ref_out.strip()[:300]}")
                else:
                    st_b64, b64_text = run_status(vm, "base64 /tmp/wgpu-ref.png | tr -d '\\r\\n'", 60)
                    if st_b64 != 0 or not b64_text.strip() or len(b64_text) > MAX_PNG_B64_BYTES:
                        record["problems"].append(
                            f"failed to transfer headless reference PNG (st={st_b64}, len={len(b64_text)})"
                        )
                    else:
                        png_bytes = base64.b64decode(b64_text.strip())
                        (out / "headless-ref.png").write_bytes(png_bytes)
                        ref_w, ref_h, ref_rgb = decode_png_rgb(png_bytes)
                        cmp_stats = compare_vnc_crop_to_rgb(win_frame, rect, ref_w, ref_h, ref_rgb)
                        record["vnc"]["window_vs_headless"] = cmp_stats
                        if cmp_stats["unique_vnc"] < MIN_UNIQUE_COLORS:
                            record["problems"].append(
                                f"window capture looks flat (unique_vnc={cmp_stats['unique_vnc']})"
                            )
                        if cmp_stats["unique_ref"] < MIN_UNIQUE_COLORS:
                            record["problems"].append(
                                f"headless reference looks flat (unique_ref={cmp_stats['unique_ref']})"
                            )
                        if cmp_stats["diff_fraction"] > MAX_DIFF_FRACTION:
                            record["problems"].append(
                                f"window frame differs from headless reference by {cmp_stats['diff_fraction']:.4%} "
                                f"(limit {MAX_DIFF_FRACTION:.2%}, channel_tol={CHANNEL_DIFF_TOL}, "
                                f"diff_px={cmp_stats['diff_pixels']}/{cmp_stats['total_pixels']})"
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
            "same_device_as_wgpu": same_device,
            "frame_count": wm_parsed.get("frame_count"),
            "copy_us": wm_parsed.get("copy_us"),
        }
        if client_device_mode != "forced_default":
            record["problems"].append(
                f"expected FERRION_PRESENTER client_device=forced_default, got {client_device_mode!r}"
            )
        if selected_gpu and not same_device:
            record["problems"].append(
                f"wgpu adapter {selected_gpu!r} does not match ferrion-wm renderer {wm_renderer!r}"
            )
        if "frame presentation failed" in wm_log:
            record["problems"].append("frame presentation failed logged in ferrion-wm.log")
        copy_max = (wm_parsed.get("copy_us") or {}).get("max")
        if copy_max is None or copy_max != 0:
            record["problems"].append(f"expected compositor copy_us max=0, got {copy_max}")

        surf_rows = parse_surface_buffers(wm_log)
        record["checks"]["surface_buffers"] = surf_rows
        wg_rows = [
            row
            for row in surf_rows
            if "wgpu-hello" in row["title"].lower() or "wgpu-hello" in row["app_id"].lower()
        ]
        if not wg_rows:
            record["problems"].append(
                f"ferrion-wm log missing FERRION_SURFACE_BUFFERS for wgpu-hello (saw {surf_rows})"
            )
        else:
            dmabuf_commits = sum(r["dmabuf_commits"] for r in wg_rows)
            shm_commits = sum(r["shm_commits"] for r in wg_rows)
            dmabuf_imports = sum(r["client_dmabuf_imports"] for r in wg_rows)
            record["checks"]["wgpu_buffers"] = {
                "dmabuf_commits": dmabuf_commits,
                "shm_commits": shm_commits,
                "client_dmabuf_imports": dmabuf_imports,
            }
            if dmabuf_imports <= 0:
                record["problems"].append(f"expected wgpu client_dmabuf_imports > 0, got {dmabuf_imports}")
            if dmabuf_commits <= 0:
                record["problems"].append(f"expected wgpu dmabuf_commits > 0, got {dmabuf_commits}")
            if shm_commits != 0:
                record["problems"].append(f"expected wgpu shm_commits == 0, got {shm_commits}")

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
            submits = vm.trace("virtio_gpu_cmd_ctx_submit")
            fences = vm.trace("virtio_gpu_fence_resp")
            scanouts = vm.trace("virtio_gpu_cmd_set_scanout_blob")
            blobs = vm.trace("virtio_gpu_cmd_res_create_blob")
            all_ctx_counts = extract_ctx_counts(submits)
            all_ctx_ids = sorted(all_ctx_counts.keys())
            new_ctx_ids = sorted(set(all_ctx_ids) - set(pre_ctx_ids))
            submit_delta = len(submits) - pre_submit_count
            blob_delta = len(blobs) - pre_blob_count
            scanout_delta = len(scanouts) - pre_scanout_count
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
            }
            if not record["problems"]:
                if submit_delta <= 0:
                    record["problems"].append(f"expected Venus ctx_submit delta > 0, got {submit_delta}")
                if not new_ctx_ids:
                    record["problems"].append(
                        f"expected wgpu client Venus ctx_id in trace submits (pre={pre_ctx_ids}, all={all_ctx_ids})"
                    )
                if blob_delta < 2:
                    record["problems"].append(f"expected res_create_blob delta >= 2, got {blob_delta}")
                if scanout_delta <= 0:
                    record["problems"].append(f"expected set_scanout_blob delta > 0, got {scanout_delta}")
        if directory is not None:
            directory.cleanup()

    record["load_after"] = [round(x, 2) for x in os.getloadavg()]
    summary_path = out / "wgpu-window.json"
    summary_path.write_text(json.dumps(record, indent=2) + "\n")
    if record["problems"]:
        return False, "; ".join(record["problems"]) + f"; see {summary_path}"
    bufs = record["checks"].get("wgpu_buffers") or {}
    cmp_s = record["vnc"].get("window_vs_headless") or {}
    return (
        True,
        f"wgpu-hello-window diff={cmp_s.get('diff_fraction', 0.0):.4%} "
        f"(px={cmp_s.get('diff_pixels')}/{cmp_s.get('total_pixels')}, tol={CHANNEL_DIFF_TOL}) "
        f"dmabuf={bufs.get('dmabuf_commits')} shm={bufs.get('shm_commits')} "
        f"imports={bufs.get('client_dmabuf_imports')} new_ctx={record['trace'].get('new_ctx_ids')} "
        f"copy_us=0; see {summary_path}",
    )
