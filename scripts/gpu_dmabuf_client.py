import json
import os
import re
import shlex
import tempfile
import time
from pathlib import Path

from desktop_gpu import open_vm_and_shell, parse_json_array, read_wm_pid, wait_for_session

SESSION_POLL_LIMIT = 400
STOP_POLL_LIMIT = 150
WINDOW_POLL_LIMIT = 150
STATE_POLL_LIMIT = 200
COLOR_TOL = 8

POS_A = (40, 40)
POS_B = (420, 40)
WIN_W = 320
WIN_H = 240

COLOR_RED = (255, 32, 32)
COLOR_GREEN = (32, 255, 32)
COLOR_CYAN = (32, 255, 255)
COLOR_MAGENTA = (255, 32, 255)
COLOR_BLUE = (32, 64, 255)
COLOR_YELLOW = (255, 224, 32)


def sample_rgb(frame, x, y):
    assert 0 <= x < frame.width and 0 <= y < frame.height
    idx = (y * frame.width + x) * 3
    return (frame.rgb[idx], frame.rgb[idx + 1], frame.rgb[idx + 2])


def color_close(actual, expected, tol=COLOR_TOL):
    return all(abs(int(a) - int(e)) <= tol for a, e in zip(actual, expected))


def wait_state_file(vm, run_status, path, want, timeout):
    deadline = time.monotonic() + timeout
    last = ""
    for _ in range(STATE_POLL_LIMIT):
        st, out = run_status(vm, f"cat {shlex.quote(path)} 2>/dev/null || true", 20)
        if st == 0:
            lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
            last = lines[-1] if lines else ""
            if last == want:
                return True, last
        if time.monotonic() >= deadline:
            break
        time.sleep(0.1)
    return False, last


def write_ctl(vm, run_status, path, cmd):
    st, _ = run_status(
        vm,
        f"printf '%s\\n' {shlex.quote(cmd)} > {shlex.quote(path)}.tmp && mv {shlex.quote(path)}.tmp {shlex.quote(path)}",
        20,
    )
    if st != 0:
        raise RuntimeError(f"failed writing {cmd} to {path}")


def run_gpu_dmabuf_client(args, out, vm_cls, root_shell, run_status):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    record = {
        "gpu": "venus",
        "load_before": [round(x, 2) for x in os.getloadavg()],
        "checks": {},
        "pixels": {},
        "problems": [],
    }
    directory = None
    vm = None
    qmp_sock = None
    qmp_stream = None
    try:
        directory, vm, qmp_sock, qmp_stream, _ = open_vm_and_shell(
            args, out, "venus", (), vm_cls, root_shell
        )

        if not wait_for_session(vm, run_status, args.timeout, out):
            record["problems"].append("initial llvmpipe session did not start")
            return False, "initial llvmpipe session did not start"

        def guest_run(command, check=True):
            status, output = run_status(
                vm,
                "bash -c " + shlex.quote("source /tmp/ferrion-wm-session; " + command),
                args.timeout,
            )
            if check and status != 0:
                raise RuntimeError(f"guest command failed ({status}): {command}: {output[-500:]}")
            return status, output

        st_abs, out_abs = guest_run("gpu-dmabuf-client --check-absent", check=False)
        record["checks"]["llvmpipe_absent"] = {"status": st_abs, "output": out_abs.strip()}
        if st_abs != 0:
            record["problems"].append(f"llvmpipe check-absent failed ({st_abs}): {out_abs.strip()}")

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
            run_status(
                vm,
                "rm -f /tmp/db-a.ctl /tmp/db-a.state /tmp/db-a.log /tmp/db-b.ctl /tmp/db-b.state /tmp/db-b.log /tmp/db-kill.state /tmp/db-kill.log /tmp/db-kill.pid",
                20,
            )
            guest_run(
                "gpu-dmabuf-client --role surface-a --ctl /tmp/db-a.ctl --state /tmp/db-a.state > /tmp/db-a.log 2>&1 &"
            )
            guest_run(
                "gpu-dmabuf-client --role surface-b --ctl /tmp/db-b.ctl --state /tmp/db-b.state > /tmp/db-b.log 2>&1 &"
            )

            ok_a1, got_a1 = wait_state_file(vm, run_status, "/tmp/db-a.state", "READY frame=1", 40)
            ok_b1, got_b1 = wait_state_file(vm, run_status, "/tmp/db-b.state", "READY frame=1", 40)
            if not ok_a1 or not ok_b1:
                _, log_a = run_status(vm, "cat /tmp/db-a.log 2>/dev/null || true", 20)
                _, log_b = run_status(vm, "cat /tmp/db-b.log 2>/dev/null || true", 20)
                record["checks"]["surface_a_log"] = log_a
                record["checks"]["surface_b_log"] = log_b
                record["problems"].append(
                    f"initial dmabuf frames failed: a=({ok_a1},{got_a1!r}) b=({ok_b1},{got_b1!r}); log_a={log_a.strip()[:200]!r}"
                )

        ids = {}
        if not record["problems"]:
            deadline = time.monotonic() + 30
            for _ in range(WINDOW_POLL_LIMIT):
                _, raw_wins = guest_run("ferrion-wm msg --json windows")
                wins = parse_json_array(raw_wins)
                ids = {
                    w["app_id"]: w["id"]
                    for w in wins
                    if w.get("app_id") in ("gpu-dmabuf-a", "gpu-dmabuf-b")
                }
                if len(ids) == 2 or time.monotonic() >= deadline:
                    break
                time.sleep(0.2)
            if len(ids) != 2:
                record["problems"].append(f"expected windows gpu-dmabuf-a and gpu-dmabuf-b, got {ids}")

        if not record["problems"]:
            guest_run("ferrion-wm msg action load-config-file --path /etc/ferrion-wm/config.kdl")
            for app_id, (px, py) in (("gpu-dmabuf-a", POS_A), ("gpu-dmabuf-b", POS_B)):
                wid = ids[app_id]
                guest_run(f"ferrion-wm msg action move-window-to-floating --id {wid}")
                guest_run(f"ferrion-wm msg action set-window-width --id {wid} {WIN_W}")
                guest_run(f"ferrion-wm msg action set-window-height --id {wid} {WIN_H}")
                guest_run(f"ferrion-wm msg action move-floating-window --id {wid} --x {px} --y {py}")
            time.sleep(0.5)

            ax, ay = POS_A[0] + WIN_W // 2, POS_A[1] + WIN_H // 2
            bx, by = POS_B[0] + WIN_W // 2, POS_B[1] + WIN_H // 2

            frame1 = vm.screenshot()
            frame1.save_png(out / "step1-initial.png")
            rgb_a1 = sample_rgb(frame1, ax, ay)
            rgb_b1 = sample_rgb(frame1, bx, by)
            record["pixels"]["step1"] = {
                "source": vm.last_capture_source,
                "a": list(rgb_a1),
                "b": list(rgb_b1),
            }
            if not color_close(rgb_a1, COLOR_RED):
                record["problems"].append(f"step1 A expected RED {COLOR_RED}, got {rgb_a1}")
            if not color_close(rgb_b1, COLOR_BLUE):
                record["problems"].append(f"step1 B expected BLUE {COLOR_BLUE}, got {rgb_b1}")

            write_ctl(vm, run_status, "/tmp/db-b.ctl", "stall")
            ok_bs, got_bs = wait_state_file(vm, run_status, "/tmp/db-b.state", "STALLED frame=2", 20)
            if not ok_bs:
                record["problems"].append(f"surface B did not enter STALLED state ({got_bs!r})")

            write_ctl(vm, run_status, "/tmp/db-a.ctl", "step2")
            ok_a2, got_a2 = wait_state_file(vm, run_status, "/tmp/db-a.state", "READY frame=2", 20)
            if not ok_a2:
                record["problems"].append(f"surface A did not advance to frame 2 while B stalled ({got_a2!r})")
            time.sleep(0.3)

            frame2 = vm.screenshot()
            frame2.save_png(out / "step2-b-stalled-a-green.png")
            rgb_a2 = sample_rgb(frame2, ax, ay)
            rgb_b2 = sample_rgb(frame2, bx, by)
            record["pixels"]["step2"] = {
                "source": vm.last_capture_source,
                "a": list(rgb_a2),
                "b": list(rgb_b2),
            }
            if not color_close(rgb_a2, COLOR_GREEN):
                record["problems"].append(f"step2 A expected GREEN {COLOR_GREEN}, got {rgb_a2}")
            if not color_close(rgb_b2, COLOR_BLUE):
                record["problems"].append(f"step2 B expected held BLUE {COLOR_BLUE}, got {rgb_b2}")

            write_ctl(vm, run_status, "/tmp/db-b.ctl", "unblock")
            ok_bu, got_bu = wait_state_file(vm, run_status, "/tmp/db-b.state", "UNBLOCKED frame=2", 20)
            if not ok_bu:
                record["problems"].append(f"surface B did not unblock after acquire signal ({got_bu!r})")
            time.sleep(0.3)

            frame3 = vm.screenshot()
            frame3.save_png(out / "step3-b-unblocked-yellow.png")
            rgb_a3 = sample_rgb(frame3, ax, ay)
            rgb_b3 = sample_rgb(frame3, bx, by)
            record["pixels"]["step3"] = {
                "source": vm.last_capture_source,
                "a": list(rgb_a3),
                "b": list(rgb_b3),
            }
            if not color_close(rgb_a3, COLOR_GREEN):
                record["problems"].append(f"step3 A expected GREEN {COLOR_GREEN}, got {rgb_a3}")
            if not color_close(rgb_b3, COLOR_YELLOW):
                record["problems"].append(f"step3 B expected YELLOW {COLOR_YELLOW}, got {rgb_b3}")

            st_bi, out_bi = guest_run("gpu-dmabuf-client --test-bad-import", check=False)
            record["checks"]["bad_import"] = {"status": st_bi, "output": out_bi.strip()}
            if st_bi != 0:
                record["problems"].append(f"bad-import failed ({st_bi}): {out_bi.strip()}")

            st_db, out_db = guest_run("gpu-dmabuf-client --test-dmabuf-bound", check=False)
            record["checks"]["dmabuf_bound"] = {"status": st_db, "output": out_db.strip()}
            if st_db != 0:
                record["problems"].append(f"dmabuf-bound failed ({st_db}): {out_db.strip()}")

            st_wb, out_wb = guest_run("gpu-dmabuf-client --test-waiter-bound", check=False)
            record["checks"]["waiter_bound"] = {"status": st_wb, "output": out_wb.strip()}
            if st_wb != 0:
                record["problems"].append(f"waiter-bound failed ({st_wb}): {out_wb.strip()}")

            write_ctl(vm, run_status, "/tmp/db-a.ctl", "step3")
            ok_a3, got_a3 = wait_state_file(vm, run_status, "/tmp/db-a.state", "READY frame=3", 20)
            if not ok_a3:
                record["problems"].append(f"surface A failed frame 3 after waiter-bound ({got_a3!r})")
            time.sleep(0.3)

            frame4 = vm.screenshot()
            frame4.save_png(out / "step4-after-waiter-bound-cyan.png")
            rgb_a4 = sample_rgb(frame4, ax, ay)
            record["pixels"]["step4"] = {"source": vm.last_capture_source, "a": list(rgb_a4)}
            if not color_close(rgb_a4, COLOR_CYAN):
                record["problems"].append(f"step4 A expected CYAN {COLOR_CYAN}, got {rgb_a4}")

            guest_run(
                "(gpu-dmabuf-client --test-kill-mid-wait --state /tmp/db-kill.state > /tmp/db-kill.log 2>&1 & echo $! > /tmp/db-kill.pid)"
            )
            ok_kw, got_kw = wait_state_file(vm, run_status, "/tmp/db-kill.state", "WAITING_FOR_KILL", 20)
            if not ok_kw:
                record["problems"].append(f"kill-mid-wait client did not reach WAITING_FOR_KILL ({got_kw!r})")
            else:
                _, raw_kpid = run_status(vm, "cat /tmp/db-kill.pid 2>/dev/null || true", 20)
                kmatch = re.search(r"(\d+)", raw_kpid)
                if not kmatch:
                    record["problems"].append("missing /tmp/db-kill.pid")
                else:
                    kpid = int(kmatch.group(1))
                    run_status(vm, f"kill -9 {kpid} 2>/dev/null || true", 20)
                    time.sleep(0.5)

            write_ctl(vm, run_status, "/tmp/db-a.ctl", "step4")
            ok_a4, got_a4 = wait_state_file(vm, run_status, "/tmp/db-a.state", "READY frame=4", 20)
            if not ok_a4:
                record["problems"].append(f"surface A failed frame 4 after mid-wait SIGKILL ({got_a4!r})")
            time.sleep(0.3)

            frame5 = vm.screenshot()
            frame5.save_png(out / "step5-after-kill-magenta.png")
            rgb_a5 = sample_rgb(frame5, ax, ay)
            record["pixels"]["step5"] = {"source": vm.last_capture_source, "a": list(rgb_a5)}
            if not color_close(rgb_a5, COLOR_MAGENTA):
                record["problems"].append(f"step5 A expected MAGENTA {COLOR_MAGENTA}, got {rgb_a5}")

            write_ctl(vm, run_status, "/tmp/db-a.ctl", "quit")
            write_ctl(vm, run_status, "/tmp/db-b.ctl", "quit")
            time.sleep(0.6)

            st_alive, _ = guest_run("ferrion-wm msg outputs", check=False)
            if st_alive != 0:
                record["problems"].append("ferrion-wm IPC unavailable after dmabuf client checks")

        _, wm_log = run_status(vm, "cat /tmp/ferrion-wm.log 2>/dev/null || true", 30)
        (out / "ferrion-wm.log").write_text(wm_log)
        _, log_a = run_status(vm, "cat /tmp/db-a.log 2>/dev/null || true", 20)
        _, log_b = run_status(vm, "cat /tmp/db-b.log 2>/dev/null || true", 20)
        (out / "surface-a.log").write_text(log_a)
        (out / "surface-b.log").write_text(log_b)

        if "frame presentation failed" in wm_log:
            record["problems"].append("frame presentation failed logged in ferrion-wm.log")
        nonzero_copy = [
            int(v)
            for v in re.findall(r"FERRION_FRAME\b[^\n]*\bcopy_us=(\d+)", wm_log)
            if int(v) != 0
        ]
        if nonzero_copy:
            record["problems"].append(f"expected copy_us=0, saw {len(nonzero_copy)} nonzero frames")

        cleanup_lines = re.findall(
            r"FERRION_SYNCOBJ\s+client_cleanup\s+waiters_removed=(\d+)\s+dmabufs_removed=(\d+)\s+active_waiters=(\d+)\s+total_dmabufs=(\d+)",
            wm_log,
        )
        record["checks"]["syncobj_cleanups"] = [
            {
                "waiters_removed": int(a),
                "dmabufs_removed": int(b),
                "active_waiters": int(c),
                "total_dmabufs": int(d),
            }
            for a, b, c, d in cleanup_lines
        ]
        if not any(int(a) >= 2 and int(c) == 0 for a, _, c, _ in cleanup_lines):
            record["problems"].append(
                f"expected FERRION_SYNCOBJ client_cleanup with waiters_removed>=2 and active_waiters=0, saw {cleanup_lines}"
            )
        if not cleanup_lines or int(cleanup_lines[-1][2]) != 0 or int(cleanup_lines[-1][3]) != 0:
            record["problems"].append(
                f"expected final active_waiters=0 and total_dmabufs=0 after clients exit, saw {cleanup_lines[-1] if cleanup_lines else None}"
            )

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
        if directory is not None:
            directory.cleanup()

    record["load_after"] = [round(x, 2) for x in os.getloadavg()]
    summary_path = out / "gpu-dmabuf-client.json"
    summary_path.write_text(json.dumps(record, indent=2) + "\n")
    if record["problems"]:
        return False, "; ".join(record["problems"]) + f"; see {summary_path}"
    return (
        True,
        f"llvmpipe_absent=ok A(red->green->cyan->magenta) B(blue->held->yellow) bad_import=ok dmabuf_bound=64 waiter_bound=4 kill_cleanup=ok; see {summary_path}",
    )
