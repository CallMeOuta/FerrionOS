"""O4 check: GTK GSettings persistence across Mod+Shift+E logout and re-login."""
import base64
import json
import re
import time
import zlib

from loupe_view import (
    MIN_IMAGE_PIXELS,
    SIDEBAR_MAX_MATCH_DIFF,
    SIDEBAR_MIN_DIFF,
    WAYLAND_SOCKET_WAIT_ITERS,
    WINDOW_POLL_ITERS,
    count_rgb_box,
    parse_json_array,
    sidebar_mean_abs_diff,
    window_rect,
)

from guest_read import read_guest

FIXTURE_RGB = (220, 40, 40)
FIXTURE_SIZE = 256
EXIT_POLL_ITERS = 30
RECOVERY_POLL_ITERS = 60


def make_solid_png_bytes(rgb, width=FIXTURE_SIZE, height=FIXTURE_SIZE):
    r, g, b = rgb
    row = b"\x00" + bytes((r, g, b)) * width
    raw = row * height

    def chunk(kind, body):
        return (
            len(body).to_bytes(4, "big")
            + kind
            + body
            + zlib.crc32(kind + body).to_bytes(4, "big")
        )

    header = width.to_bytes(4, "big") + height.to_bytes(4, "big") + b"\x08\x02\x00\x00\x00"
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", header)
        + chunk(b"IDAT", zlib.compress(raw, 6))
        + chunk(b"IEND", b"")
    )


def run_gtk_gsettings_persist(vm, args, helpers):
    sendkeys = helpers["sendkeys"]
    settle = helpers["settle"]

    record = {"mode": "Mod+Shift+E logout and re-login"}

    def save_record():
        (vm.out / "gtk-gsettings-persist.json").write_text(
            json.dumps(record, indent=2) + "\n", encoding="utf-8"
        )

    deadline = time.monotonic() + args.timeout
    login_frame = None
    while time.monotonic() < deadline:
        frame = vm.screenshot()
        if frame.kind() == "text":
            login_frame = settle(vm, 10, still=1.5)
            break
        time.sleep(0.5)
    if login_frame is None:
        vm.screenshot().save_png(vm.out / "no-text-login.png")
        return False, f"no text login on VT 3 within {args.timeout}s; see {vm.out}"
    login_frame.save_png(vm.out / "login.png")

    if not vm.wait_serial(r"login: ", args.timeout):
        return False, f"no serial login prompt within {args.timeout}s; see {vm.out}"
    vm.type("user\n")
    time.sleep(3)

    seq = 0
    timed_out = False

    def run_user(line, timeout=45):
        nonlocal seq, timed_out
        if timed_out:
            return None, ""
        assert "'" not in line, f"single quote disallowed in bash -c payload: {line!r}"
        seq += 1
        tag = seq
        since = vm.mark()
        vm.type(f"bash -c '{line}; echo gp-end-{tag}-$((40+2))-$?'\n")
        found = vm.wait_serial(rf"(?s)\n(.*)gp-end-{tag}-42-(\d+)", timeout, since)
        if not found:
            timed_out = vm.no_answer(line, timeout)
            return None, vm.text(since)
        return int(found.group(2)), found.group(1)

    rc_bin, _ = run_user("command -v loupe", timeout=30)
    if rc_bin != 0:
        save_record()
        return False, f"loupe is not installed in guest; see {vm.out}"

    rc_uid, uid_out = run_user('echo "UID:$(id -u)"', timeout=20)
    uid_match = re.search(r"UID:(\d+)", uid_out)
    if rc_uid != 0 or not uid_match:
        return False, f"could not determine user uid: rc={rc_uid} out={uid_out!r}"
    user_uid = int(uid_match.group(1))
    runtime_dir = f"/var/run/user/{user_uid}"
    record["user_uid"] = user_uid

    fixture_path = "/tmp/gsettings-persist.png"
    png_b64 = base64.b64encode(make_solid_png_bytes(FIXTURE_RGB)).decode("ascii")
    rc_png, png_out = run_user(
        f'printf "%s" "{png_b64}" | base64 -d > {fixture_path} && test -s {fixture_path}',
        timeout=20,
    )
    if rc_png != 0:
        save_record()
        return False, f"failed to stage PNG fixture in guest: rc={rc_png} out={png_out!r}"

    def wait_for_session(tag):
        sendkeys(vm.command, "user\n")
        wm_sock = None
        wayland_sock = None
        for _ in range(WAYLAND_SOCKET_WAIT_ITERS):
            rc_s, out_s = run_user(
                f'for p in {runtime_dir}/wayland-* {runtime_dir}/ferrion-wm.*.sock; do '
                f'[ -e "$p" ] || continue; b=$(basename "$p"); '
                f'case "$b" in *.lock) ;; wayland-[0-9]*) echo "WL:$b";; ferrion-wm.*.sock) echo "WM:$p";; esac; done',
                timeout=15,
            )
            m_wl = re.search(r"WL:(wayland-[0-9]+)\b", out_s)
            m_wm = re.search(r"WM:(\S+\.sock)\b", out_s)
            if rc_s == 0 and m_wl and m_wm:
                wayland_sock = m_wl.group(1)
                wm_sock = m_wm.group(1)
                break
            time.sleep(1.0)
        if not wayland_sock or not wm_sock:
            vm.screenshot().save_png(vm.out / f"no-wm-socket-{tag}.png")
            return None, None
        settle(vm, 10, still=1.0).save_png(vm.out / f"session-{tag}.png")
        return wayland_sock, wm_sock

    def logout_session(tag):
        vm.command("sendkey meta_l-shift-e")
        exited = False
        for _ in range(EXIT_POLL_ITERS):
            ctx = read_guest(run_user, "grep ferrion-wm /scheme/sys/context", timeout=15, grep=True)
            if not re.search(r"(?m)^\s*\d+\s+\d+\s.*ferrion-wm\b", ctx):
                exited = True
                break
            time.sleep(1.0)
        if not exited:
            return False, f"ferrion-wm did not exit on Mod+Shift+E ({tag})"
        recovered = False
        for _ in range(RECOVERY_POLL_ITERS):
            if vm.screenshot().kind() == "text":
                settle(vm, 10, still=1.5).save_png(vm.out / f"vt3-after-{tag}.png")
                recovered = True
                break
            time.sleep(0.5)
        if not recovered:
            vm.screenshot().save_png(vm.out / f"no-vt3-after-{tag}.png")
            return False, f"VT 3 text login did not return after Mod+Shift+E ({tag})"
        return True, None

    def query_loupe(wm_sock):
        rc_w, out_w = run_user(
            f"FERRION_WM_SOCKET={wm_sock} ferrion-wm msg --json windows",
            timeout=20,
        )
        if rc_w != 0:
            return []
        return [
            w for w in parse_json_array(out_w)
            if isinstance(w, dict) and w.get("app_id") in ("org.gnome.Loupe", "loupe")
        ]

    def spawn_loupe(wm_sock, env_file, log_file, gsettings_override=None):
        run_user(f"rm -f {env_file} {log_file}", timeout=15)
        wrapper = "/tmp/gsettings-loupe-launch.sh"
        if gsettings_override is not None:
            script_body = (
                f"export GSETTINGS_BACKEND={gsettings_override}\n"
                f"env > {env_file}\n"
                f"exec env GSETTINGS_BACKEND={gsettings_override} GSK_RENDERER=cairo /usr/bin/loupe {fixture_path} > {log_file} 2>&1"
            )
        else:
            script_body = (
                f"env > {env_file}\n"
                f"exec env GSK_RENDERER=cairo /usr/bin/loupe {fixture_path} > {log_file} 2>&1"
            )
        rc_w, out_w = run_user(
            f"cat > {wrapper} <<EOF\n#!/bin/sh\n{script_body}\nEOF\nchmod +x {wrapper}",
            timeout=15,
        )
        if rc_w != 0:
            raise RuntimeError(f"failed writing launcher wrapper: {out_w!r}")
        rc_sp, out_sp = run_user(
            f"FERRION_WM_SOCKET={wm_sock} ferrion-wm msg action spawn -- {wrapper}",
            timeout=20,
        )
        if rc_sp != 0:
            raise RuntimeError(f"ferrion-wm msg action spawn failed (rc={rc_sp}): {out_sp!r}")

    def wait_loupe_window(wm_sock):
        for _ in range(WINDOW_POLL_ITERS):
            wins = query_loupe(wm_sock)
            frame = vm.screenshot()
            if wins and count_rgb_box(frame, FIXTURE_RGB) >= MIN_IMAGE_PIXELS:
                return wins[0], settle(vm, 5, still=0.8)
            time.sleep(0.25)
        return None, None

    wl1, wm1 = wait_for_session("keyfile-1")
    if not wm1:
        save_record()
        return False, f"ferrion-wm sockets missing on initial login; see {vm.out}"

    run_user("rm -f ~/.config/glib-2.0/settings/keyfile", timeout=15)
    spawn_loupe(wm1, "/tmp/gp-k1.env", "/tmp/gp-k1.log")
    win1, closed_frame = wait_loupe_window(wm1)
    if win1 is None:
        save_record()
        return False, f"Loupe did not open in first session; see {vm.out}"
    closed_frame.save_png(vm.out / "keyfile-closed.png")
    rect1 = window_rect(win1, closed_frame.width, closed_frame.height)

    _, env1_txt = run_user("cat /tmp/gp-k1.env 2>/dev/null || true", timeout=15)
    m_env1 = re.search(r"^GSETTINGS_BACKEND=(\S+)$", env1_txt, re.MULTILINE)
    backend1 = m_env1.group(1) if m_env1 else "<unset>"
    if backend1 != "keyfile":
        record["keyfile_phase"] = {"session_backend": backend1}
        save_record()
        return False, f"expected GSETTINGS_BACKEND=keyfile from session, got {backend1!r}; see {vm.out}"

    vm.command("sendkey f9")
    open_frame = None
    open_diff = 0.0
    keyfile_txt = ""
    for _ in range(WINDOW_POLL_ITERS):
        _, keyfile_txt = run_user("cat ~/.config/glib-2.0/settings/keyfile 2>/dev/null || true", timeout=15)
        frame = vm.screenshot()
        diff = sidebar_mean_abs_diff(closed_frame, frame, rect1)
        if "show-properties=true" in keyfile_txt and diff >= SIDEBAR_MIN_DIFF:
            open_frame = settle(vm, 5, still=0.8)
            open_diff = sidebar_mean_abs_diff(closed_frame, open_frame, rect1)
            open_frame.save_png(vm.out / "keyfile-open.png")
            break
        time.sleep(0.25)
    if open_frame is None:
        save_record()
        return False, f"F9 did not toggle properties sidebar / write keyfile: {keyfile_txt!r}; see {vm.out}"

    ok_out, err_out = logout_session("keyfile-1")
    if not ok_out:
        save_record()
        return False, f"{err_out}; see {vm.out}"

    wl2, wm2 = wait_for_session("keyfile-2")
    if not wm2:
        save_record()
        return False, f"ferrion-wm sockets missing after Mod+Shift+E re-login; see {vm.out}"

    spawn_loupe(wm2, "/tmp/gp-k2.env", "/tmp/gp-k2.log")
    win2, relogin_frame = wait_loupe_window(wm2)
    if win2 is None:
        save_record()
        return False, f"Loupe did not open after Mod+Shift+E re-login; see {vm.out}"
    relogin_frame.save_png(vm.out / "keyfile-relogin.png")

    vs_closed = sidebar_mean_abs_diff(relogin_frame, closed_frame, rect1)
    vs_open = sidebar_mean_abs_diff(relogin_frame, open_frame, rect1)
    record["keyfile_across_logout"] = {
        "session_backend": backend1,
        "socket_before": wm1,
        "socket_after": wm2,
        "keyfile": keyfile_txt.strip(),
        "open_vs_closed_diff": open_diff,
        "relogin_vs_closed_diff": vs_closed,
        "relogin_vs_open_diff": vs_open,
    }
    if vs_closed < SIDEBAR_MIN_DIFF or vs_open > SIDEBAR_MAX_MATCH_DIFF:
        save_record()
        return False, (
            f"show-properties did not persist across Mod+Shift+E logout/re-login "
            f"(vs_closed={vs_closed}, vs_open={vs_open}); see {vm.out}"
        )

    ok_out, err_out = logout_session("keyfile-2")
    if not ok_out:
        save_record()
        return False, f"{err_out}; see {vm.out}"

    wl3, wm3 = wait_for_session("memory-1")
    if not wm3:
        save_record()
        return False, f"ferrion-wm sockets missing for memory-backend control; see {vm.out}"

    run_user("rm -f ~/.config/glib-2.0/settings/keyfile", timeout=15)
    spawn_loupe(wm3, "/tmp/gp-m1.env", "/tmp/gp-m1.log", gsettings_override="memory")
    mwin1, mclosed = wait_loupe_window(wm3)
    if mwin1 is None:
        save_record()
        return False, f"Loupe did not open for memory-backend control; see {vm.out}"
    mclosed.save_png(vm.out / "memory-closed.png")
    mrect = window_rect(mwin1, mclosed.width, mclosed.height)

    vm.command("sendkey f9")
    mopen = None
    for _ in range(WINDOW_POLL_ITERS):
        frame = vm.screenshot()
        if sidebar_mean_abs_diff(mclosed, frame, mrect) >= SIDEBAR_MIN_DIFF:
            mopen = settle(vm, 5, still=0.8)
            mopen.save_png(vm.out / "memory-open.png")
            break
        time.sleep(0.25)
    if mopen is None:
        save_record()
        return False, f"F9 did not open properties sidebar under GSETTINGS_BACKEND=memory; see {vm.out}"
    _, mkeyfile = run_user("cat ~/.config/glib-2.0/settings/keyfile 2>/dev/null || true", timeout=15)

    ok_out, err_out = logout_session("memory-1")
    if not ok_out:
        save_record()
        return False, f"{err_out}; see {vm.out}"

    wl4, wm4 = wait_for_session("memory-2")
    if not wm4:
        save_record()
        return False, f"ferrion-wm sockets missing after memory-control Mod+Shift+E re-login; see {vm.out}"

    spawn_loupe(wm4, "/tmp/gp-m2.env", "/tmp/gp-m2.log", gsettings_override="memory")
    mwin2, mrelogin = wait_loupe_window(wm4)
    if mwin2 is None:
        save_record()
        return False, f"Loupe did not reopen after memory-control re-login; see {vm.out}"
    mrelogin.save_png(vm.out / "memory-relogin.png")

    m_vs_closed = sidebar_mean_abs_diff(mrelogin, mclosed, mrect)
    m_vs_open = sidebar_mean_abs_diff(mrelogin, mopen, mrect)
    record["memory_control_across_logout"] = {
        "keyfile_after_f9": mkeyfile.strip(),
        "relogin_vs_closed_diff": m_vs_closed,
        "relogin_vs_open_diff": m_vs_open,
    }
    if m_vs_closed > SIDEBAR_MAX_MATCH_DIFF or m_vs_open < SIDEBAR_MIN_DIFF or "show-properties=true" in mkeyfile:
        save_record()
        return False, (
            f"GSETTINGS_BACKEND=memory unexpectedly persisted across logout/re-login "
            f"(vs_closed={m_vs_closed}, vs_open={m_vs_open}); see {vm.out}"
        )

    save_record()
    return True, (
        f"GSETTINGS_BACKEND=keyfile persisted Loupe F9 across Mod+Shift+E logout/re-login "
        f"(vs_closed={vs_closed}, vs_open={vs_open}); memory control did not "
        f"(vs_closed={m_vs_closed}, vs_open={m_vs_open}); see {vm.out}"
    )
