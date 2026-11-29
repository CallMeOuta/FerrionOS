"""RU12b check: FerrionOS freedesktop app_icon_rgba, rune-files core listing/sort/filter/history, and live QMP drag-out under user-owned ferrion-wm."""
import base64
import json
import re
import shlex
import struct
import time
import zlib

from rune_window import capture_settled, context_owners, qmp_move_px, run_bash, window_content_rect

LOGIN_TIMEOUT = 90
WM_START_TIMEOUT = 60
WINDOW_MAP_TIMEOUT = 45
SETTLE_TIMEOUT = 20
SETTLE_STILL_S = 0.5
STEP_TIMEOUT = 25
POLL_STEP_S = 0.25

FILES_DEMO_PATH = "/usr/bin/rune-files-demo"
DND_DEMO_PATH = "/usr/bin/rune-dnd-demo"
CHOOSER_PATH = "/usr/libexec/ferrion-file-chooser"
FORBIDDEN_BIN_PATH = "/usr/bin/ferrion-file-chooser"

HOST_PNG_ICON_BLAKE3 = "ca3baf81db749823fff5bed140d91c36bed2c33119e2e9490d4a40912c2bb688"
HOST_SVG_ICON_BLAKE3 = "cee55c2ccb17e2a0ca73353c9fb36cfd091a11ffc2043e1f3962af5f21d84ef3"
FIXTURE_SVG = (
    '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32">'
    '<rect x="2" y="2" width="28" height="28" rx="4" fill="#33aa66"/>'
    "</svg>\n"
)


def make_fixture_png():
    def chunk(tag, data):
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw = b"".join(b"\x00" + bytes((0x24, 0x88, 0xCC, 0xFF)) * 32 for _ in range(32))
    ihdr = struct.pack(">IIBBBBB", 32, 32, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(raw))
        + chunk(b"IEND", b"")
    )


def parse_last_json(text):
    for line in reversed(text.splitlines()):
        stripped = line.strip()
        if stripped.startswith("{") and stripped.endswith("}"):
            try:
                return json.loads(stripped)
            except ValueError:
                pass
    return None


def qmp_drag_px(qmp, x1, y1, x2, y2, width, height):
    qmp_move_px(qmp, x1, y1, width, height)
    time.sleep(0.15)
    qmp("input-send-event", {"events": [
        {"type": "btn", "data": {"button": "left", "down": True}},
    ]})
    time.sleep(0.15)
    steps = 10
    for step in range(1, steps + 1):
        cx = x1 + ((x2 - x1) * step) / steps
        cy = y1 + ((y2 - y1) * step) / steps
        qmp_move_px(qmp, cx, cy, width, height)
        time.sleep(0.06)
    time.sleep(0.2)
    qmp("input-send-event", {"events": [
        {"type": "btn", "data": {"button": "left", "down": False}},
    ]})


def run_rune_files(vm, args, helpers):
    root_shell = helpers["root_shell"]
    run_status = helpers["run_status"]
    sendkeys = helpers["sendkeys"]
    settle = helpers["settle"]
    qmp = helpers["qmp"]

    problems = []
    record = {
        "timeouts": {
            "login": LOGIN_TIMEOUT,
            "wm_start": WM_START_TIMEOUT,
            "window_map": WINDOW_MAP_TIMEOUT,
            "step": STEP_TIMEOUT,
        },
        "install_check": {},
        "user_uid": None,
        "o3_scan": None,
        "fixture": {},
        "icons": {},
        "listing": {},
        "drag": {},
        "problems": problems,
    }

    def save_record():
        (vm.out / "rune-files.json").write_text(json.dumps(record, indent=2) + "\n")

    deadline = time.monotonic() + LOGIN_TIMEOUT
    login_frame = None
    while time.monotonic() < deadline:
        frame = vm.screenshot()
        if frame.kind() == "text":
            login_frame = settle(vm, 10, still=1.0)
            break
        time.sleep(0.5)
    if login_frame is None:
        vm.screenshot().save_png(vm.out / "no-text-login.png")
        return False, f"no text login on VT 3 within {LOGIN_TIMEOUT}s; see {vm.out}"

    if not root_shell(vm, LOGIN_TIMEOUT):
        return False, f"no root serial shell within {LOGIN_TIMEOUT}s; see {vm.out}"

    bash_mark = vm.mark()
    vm.type('exec env PS1="RUNEBASH# " bash --norc --noprofile\n')
    if not vm.wait_serial(r"RUNEBASH# ", 30, bash_mark):
        return False, f"could not switch root serial shell to bash; see {vm.out}"

    st_files, _ = run_bash(vm, run_status, f"test -x {shlex.quote(FILES_DEMO_PATH)}")
    st_dnd, _ = run_bash(vm, run_status, f"test -x {shlex.quote(DND_DEMO_PATH)}")
    st_ch, _ = run_bash(vm, run_status, f"test -x {shlex.quote(CHOOSER_PATH)}")
    st_no_bin, _ = run_bash(vm, run_status, f"test ! -e {shlex.quote(FORBIDDEN_BIN_PATH)}")
    record["install_check"] = {
        "files_demo_present": st_files == 0,
        "dnd_demo_present": st_dnd == 0,
        "libexec_chooser_present": st_ch == 0,
        "usr_bin_chooser_absent": st_no_bin == 0,
    }
    if st_files != 0 or st_dnd != 0 or st_ch != 0 or st_no_bin != 0:
        problems.append(
            f"install layout check failed: files_demo={st_files == 0} dnd_demo={st_dnd == 0} "
            f"libexec={st_ch == 0} usr_bin_absent={st_no_bin == 0}"
        )
        save_record()
        return False, "; ".join(problems) + f"; see {vm.out / 'rune-files.json'}"

    _, passwd_line = run_bash(vm, run_status, "grep '^user;' /etc/passwd")
    uid_match = re.search(r"user;(\d+);(\d+);[^;]*;([^;\r\n]+);", passwd_line)
    if not uid_match:
        return False, f"could not read user uid from /etc/passwd: {passwd_line!r}"
    user_uid = int(uid_match.group(1))
    runtime_dir = f"/var/run/user/{user_uid}"
    record["user_uid"] = user_uid

    sendkeys(vm.command, "user\n")

    wm_deadline = time.monotonic() + WM_START_TIMEOUT
    owners = []
    while time.monotonic() < wm_deadline:
        owners = context_owners(vm, run_status, "ferrion-wm")
        if user_uid in owners:
            break
        time.sleep(0.5)
    if user_uid not in owners:
        vm.screenshot().save_png(vm.out / "no-wm.png")
        return False, f"ferrion-wm not running as euid {user_uid} within {WM_START_TIMEOUT}s (saw {owners})"
    record["ferrion_wm_euids"] = owners

    wm_sock = None
    sock_deadline = time.monotonic() + WM_START_TIMEOUT
    while time.monotonic() < sock_deadline:
        st, out = run_bash(vm, run_status, f"ls -1 {runtime_dir}/*.sock 2>/dev/null | head -n 1")
        cand = out.strip().splitlines()[-1].strip() if out.strip() else ""
        if st == 0 and cand.endswith(".sock"):
            wm_sock = cand
            break
        time.sleep(0.5)
    if not wm_sock:
        return False, f"no ferrion-wm IPC socket in {runtime_dir} within {WM_START_TIMEOUT}s"
    record["wm_socket"] = wm_sock

    screen_deadline = time.monotonic() + WM_START_TIMEOUT
    while time.monotonic() < screen_deadline:
        frame = vm.screenshot()
        if frame.has_ground_row() and frame.rgb != login_frame.rgb:
            break
        time.sleep(0.5)
    session_frame = capture_settled(vm, timeout=SETTLE_TIMEOUT, still=SETTLE_STILL_S)
    if session_frame is None:
        return False, f"session frame never settled within {SETTLE_TIMEOUT}s"
    screen_w, screen_h = session_frame.width, session_frame.height
    record["screen_size"] = [screen_w, screen_h]

    def wm_msg(subcmd, timeout=45):
        return run_bash(vm, run_status, f"FERRION_WM_SOCKET={shlex.quote(wm_sock)} ferrion-wm msg {subcmd}", timeout)

    def wm_spawn_sh(script):
        cmd = (
            f"FERRION_WM_SOCKET={shlex.quote(wm_sock)} "
            f"ferrion-wm msg action spawn -- /bin/bash -c {shlex.quote(script)}"
        )
        return run_bash(vm, run_status, cmd, 45)

    def wm_windows():
        st, out = wm_msg("--json windows")
        if st != 0:
            return []
        for match in re.finditer(r"\[", out):
            try:
                val, _ = json.JSONDecoder().raw_decode(out[match.start():])
                if isinstance(val, list) and all(isinstance(w, dict) and "id" in w for w in val):
                    return val
            except ValueError:
                pass
        return []

    def wait_for_file(path, marker, timeout):
        dl = time.monotonic() + timeout
        last = ""
        while time.monotonic() < dl:
            st, out = run_bash(vm, run_status, f"cat {shlex.quote(path)} 2>/dev/null")
            last = out
            if st == 0 and marker in out:
                return True, out
            time.sleep(POLL_STEP_S)
        return False, last

    def wait_for_title(substr, timeout):
        dl = time.monotonic() + timeout
        while time.monotonic() < dl:
            for win in wm_windows():
                if substr in (win.get("title") or ""):
                    return win
            time.sleep(POLL_STEP_S)
        return None

    o3_out = f"{runtime_dir}/o3-files.txt"
    o3_done = f"{runtime_dir}/o3-files.done"
    run_bash(vm, run_status, f"rm -f {o3_out} {o3_done}")
    wm_spawn_sh(f"wayland-deny-probe --scan > {o3_out} 2>&1; echo O3_DONE > {o3_done}")
    o3_ok, _ = wait_for_file(o3_done, "O3_DONE", WINDOW_MAP_TIMEOUT)
    _, o3_text = run_bash(vm, run_status, f"cat {o3_out} 2>/dev/null")
    (vm.out / "o3-scan.txt").write_text(o3_text)
    o3_core = re.findall(r"(?m)^CORE \d+ (\S+) \d+$", o3_text)
    o3_restricted = re.findall(r"(?m)^RESTRICTED \S+ \d+ (\S+) \d+$", o3_text)
    record["o3_scan"] = {"ok": o3_ok, "core": o3_core, "restricted": o3_restricted}
    if not o3_ok or o3_restricted or not {"wl_compositor", "wl_shm", "xdg_wm_base"}.issubset(set(o3_core)):
        problems.append(f"O3 scan failed: core={o3_core} restricted={o3_restricted}")

    base_dir = f"{runtime_dir}/ru12b"
    xdg_dir = f"{base_dir}/xdg"
    fix_dir = f"{base_dir}/fix"
    fix_done = f"{base_dir}/fix.done"
    png_b64 = base64.b64encode(make_fixture_png()).decode("ascii")
    svg_b64 = base64.b64encode(FIXTURE_SVG.encode("utf-8")).decode("ascii")

    run_bash(vm, run_status, f"rm -rf {base_dir}")
    wm_spawn_sh(
        f"mkdir -p {xdg_dir}/icons/hicolor/32x32/apps {xdg_dir}/icons/hicolor/scalable/apps {fix_dir}/sub && "
        f"printf '%s' {shlex.quote(png_b64)} | base64 -d > {xdg_dir}/icons/hicolor/32x32/apps/demo-app.png && "
        f"printf '%s' {shlex.quote(svg_b64)} | base64 -d > {xdg_dir}/icons/hicolor/scalable/apps/demo-vec.svg && "
        f"printf 'nested\\n' > {fix_dir}/sub/nested.txt && "
        f"printf '%100s' '' | tr ' ' 'A' > {fix_dir}/Alpha.txt && "
        f"printf '%100s' '' | tr ' ' 'a' > {fix_dir}/alpha.txt && "
        f"printf '%10s' '' | tr ' ' 'S' > {fix_dir}/small.txt && "
        f"printf '%500s' '' | tr ' ' 'L' > {fix_dir}/large.bin && "
        f"ln -sf large.bin {fix_dir}/link-to-large.txt && "
        f"printf 'hidden\\n' > {fix_dir}/.hidden.txt && "
        f"printf '[Desktop Entry]\\nName=DemoApp\\nIcon=demo-app\\n' > {fix_dir}/app.desktop && "
        f"printf '[Desktop Entry]\\nName=DemoVec\\nIcon=demo-vec\\n' > {fix_dir}/vec.desktop && "
        f"touch -t 202311142215 {fix_dir}/large.bin && "
        f"touch -t 202311142216 {fix_dir}/Alpha.txt {fix_dir}/alpha.txt && "
        f"touch -t 202311142217 {fix_dir}/small.txt && "
        f"touch -t 202311142218 {fix_dir}/app.desktop && "
        f"touch -t 202311142219 {fix_dir}/vec.desktop && "
        f"ln -sf {fix_dir}/sub {base_dir}/symdir && "
        f"{{ printf '[Desktop Entry]\\nIcon=demo-app\\n'; printf '%70000s' '' | tr ' ' '#'; }} > {base_dir}/huge.desktop && "
        f"printf '[Desktop Entry]\\nIcon=../../etc/passwd\\n' > {base_dir}/traversal.desktop && "
        f"printf 'FIX_UID=%s\\n' \"$(id -u)\" > {fix_done}"
    )
    fix_ok, fix_text = wait_for_file(fix_done, f"FIX_UID={user_uid}", STEP_TIMEOUT)
    record["fixture"] = {"dir": fix_dir, "ok": fix_ok, "meta": fix_text.strip()}
    if not fix_ok:
        problems.append(f"failed to create RU12b fixture as uid {user_uid}: {fix_text!r}")

    def run_user_cli(tag, cli_args):
        out_path = f"{base_dir}/{tag}.out"
        rc_path = f"{base_dir}/{tag}.rc"
        run_bash(vm, run_status, f"rm -f {out_path} {rc_path}")
        wm_spawn_sh(
            f"XDG_DATA_HOME={xdg_dir} XDG_DATA_DIRS={xdg_dir} "
            f"{FILES_DEMO_PATH} {cli_args} > {out_path} 2>&1; "
            f"printf 'RC=%s\\n' \"$?\" > {rc_path}"
        )
        ok, rc_text = wait_for_file(rc_path, "RC=", STEP_TIMEOUT)
        _, body = run_bash(vm, run_status, f"cat {out_path} 2>/dev/null")
        m = re.search(r"RC=(\d+)", rc_text)
        rc = int(m.group(1)) if (ok and m) else None
        return rc, body

    if not problems:
        for key, fname, expected_hash in (
            ("png", f"{fix_dir}/app.desktop", HOST_PNG_ICON_BLAKE3),
            ("svg", f"{fix_dir}/vec.desktop", HOST_SVG_ICON_BLAKE3),
        ):
            rc, body = run_user_cli(f"icon-{key}", f"--dump-icon={shlex.quote(fname)} --icon-px=32")
            parsed = parse_last_json(body)
            record["icons"][key] = {"rc": rc, "parsed": parsed, "raw": body.strip()}
            if (
                rc != 0
                or not parsed
                or not parsed.get("ok")
                or parsed.get("width") != 32
                or parsed.get("height") != 32
                or parsed.get("len") != 4096
                or parsed.get("blake3") != expected_hash
            ):
                problems.append(
                    f"icon {key} check failed (rc={rc}, expected blake3={expected_hash}, got={parsed or body.strip()!r})"
                )

        for key, fname in (("huge", f"{base_dir}/huge.desktop"), ("traversal", f"{base_dir}/traversal.desktop")):
            rc, body = run_user_cli(f"icon-{key}", f"--dump-icon={shlex.quote(fname)} --icon-px=32")
            parsed = parse_last_json(body)
            record["icons"][key] = {"rc": rc, "parsed": parsed}
            if rc == 0 or (parsed and parsed.get("ok")):
                problems.append(f"icon bound {key} should have been rejected: rc={rc} parsed={parsed}")

        for sk in ("name", "size", "modified"):
            for order in ("asc", "desc"):
                rc, body = run_user_cli(
                    f"list-{sk}-{order}",
                    f"--dump-listing --dir={shlex.quote(fix_dir)} --sort={sk} --order={order}",
                )
                parsed = parse_last_json(body)
                entries = (parsed or {}).get("entries") or []
                names = [e.get("name") for e in entries]
                record["listing"][f"{sk}_{order}"] = {"rc": rc, "names": names}
                if rc != 0 or not (parsed and parsed.get("loaded")):
                    problems.append(f"listing {sk}/{order} failed: rc={rc}")
                    continue
                if not names or names[0] != "sub":
                    problems.append(f"listing {sk}/{order} dirs_first broken: {names}")
                if "Alpha.txt" not in names or "alpha.txt" not in names or names.index("Alpha.txt") >= names.index("alpha.txt"):
                    problems.append(f"listing {sk}/{order} tie-break broken: {names}")
                sym = next((e for e in entries if e.get("name") == "link-to-large.txt"), None)
                if not sym or sym.get("kind") != "symlink" or sym.get("size") == 500:
                    problems.append(f"listing {sk}/{order} symlink followed: {sym}")
                if ".hidden.txt" in names:
                    problems.append(f"listing {sk}/{order} leaked hidden file")

        rc_f, body_f = run_user_cli(
            "list-filter",
            f"--dump-listing --dir={shlex.quote(fix_dir)} --filter=alp",
        )
        p_f = parse_last_json(body_f) or {}
        f_names = [e.get("name") for e in p_f.get("entries") or []]
        rc_g, body_g = run_user_cli(
            "list-glob",
            f"--dump-listing --dir={shlex.quote(fix_dir)} --filter='*'",
        )
        p_g = parse_last_json(body_g) or {}
        rc_h, body_h = run_user_cli(
            "list-hist",
            f"--dump-listing --dir={shlex.quote(base_dir + '/symdir')} --check-history",
        )
        p_h = parse_last_json(body_h) or {}
        hc = p_h.get("history_check") or {}
        crumbs = p_h.get("breadcrumbs") or []
        record["listing"]["filter"] = {"rc": rc_f, "names": f_names, "glob_count": len(p_g.get("entries") or [])}
        record["listing"]["breadcrumbs_history"] = {"rc": rc_h, "last_crumb": crumbs[-1] if crumbs else None, "history": hc}
        if rc_f != 0 or f_names != ["Alpha.txt", "alpha.txt"] or rc_g != 0 or (p_g.get("entries") or []):
            problems.append(f"filter check failed: alp={f_names} glob={p_g.get('entries')}")
        if (
            rc_h != 0
            or not crumbs
            or crumbs[-1].get("label") != "symdir"
            or hc.get("back_len_after_overflow") != 64
            or hc.get("oldest_back") != "/step-9"
            or hc.get("backed") != 64
            or hc.get("forwarded") != 64
        ):
            problems.append(f"breadcrumbs/history check failed: crumb={crumbs[-1] if crumbs else None} hc={hc}")

    if not problems:
        files_out = f"{base_dir}/files-live.out"
        files_err = f"{base_dir}/files-live.err"
        dnd_out = f"{base_dir}/dnd-target.out"
        dnd_err = f"{base_dir}/dnd-target.err"
        wm_spawn_sh(
            f"exec env RUNE_GPU_BACKEND=cpu XDG_DATA_HOME={xdg_dir} XDG_DATA_DIRS={xdg_dir} "
            f"{FILES_DEMO_PATH} --dir={fix_dir} --view=list --sort=name --order=asc --filter=Alpha "
            f"> {files_out} 2> {files_err}"
        )
        files_ready, _ = wait_for_file(files_out, "FILES_DEMO_READY", WINDOW_MAP_TIMEOUT)
        files_win = wait_for_title("Rune Files Demo", WINDOW_MAP_TIMEOUT)

        wm_spawn_sh(
            f"exec env RUNE_GPU_BACKEND=cpu {DND_DEMO_PATH} --mode=target "
            f"> {dnd_out} 2> {dnd_err}"
        )
        dnd_win = wait_for_title("DnD Demo", WINDOW_MAP_TIMEOUT)

        if not files_ready or files_win is None or dnd_win is None:
            problems.append(
                f"live windows did not map: files_ready={files_ready} files_win={bool(files_win)} dnd_win={bool(dnd_win)}"
            )
        else:
            fid = files_win["id"]
            did = dnd_win["id"]
            wm_msg(f"action move-window-to-floating --id {fid}")
            wm_msg(f"action set-window-width --id {fid} 560")
            wm_msg(f"action set-window-height --id {fid} 420")
            wm_msg(f"action move-floating-window --id {fid} --x 20 --y 20")
            wm_msg(f"action move-window-to-floating --id {did}")
            wm_msg(f"action set-window-width --id {did} 320")
            wm_msg(f"action set-window-height --id {did} 240")
            wm_msg(f"action move-floating-window --id {did} --x 620 --y 20")
            wm_msg(f"action focus-window --id {fid}")
            time.sleep(0.8)
            capture_settled(vm, timeout=SETTLE_TIMEOUT, still=SETTLE_STILL_S)

            wins = wm_windows()
            f_now = next((w for w in wins if w.get("id") == fid), files_win)
            d_now = next((w for w in wins if w.get("id") == did), dnd_win)
            fx, fy, fw, fh = window_content_rect(f_now, screen_w, screen_h)
            dx, dy, dw, dh = window_content_rect(d_now, screen_w, screen_h)
            x1 = fx + min(120, fw // 2)
            y1 = fy + 96
            x2 = dx + min(80, dw // 4)
            y2 = dy + min(120, dh // 2)

            qmp_drag_px(qmp, x1, y1, x2, y2, screen_w, screen_h)
            expected_path = f"{fix_dir}/Alpha.txt"
            drag_start_ok, _ = wait_for_file(files_out, f"DRAG_START:{expected_path}|starts=1", STEP_TIMEOUT)
            drop_ok, d_log = wait_for_file(dnd_out, f"DROP:left|count=1|paths={expected_path}|", STEP_TIMEOUT)

            wm_msg(f"action focus-window --id {fid}")
            time.sleep(0.3)
            vm.command("sendkey shift")
            drag_end_ok, f_log = wait_for_file(files_out, "DRAG_END:Copied|ends=1", STEP_TIMEOUT)

            vm.command("sendkey v")
            time.sleep(0.4)
            vm.command("sendkey r")
            time.sleep(0.4)
            still_mapped = any(w.get("id") == fid for w in wm_windows())
            _, f_log = run_bash(vm, run_status, f"cat {files_out} 2>/dev/null")

            (vm.out / "files-demo.out").write_text(f_log)
            (vm.out / "dnd-target.out").write_text(d_log)
            _, f_err_text = run_bash(vm, run_status, f"cat {files_err} 2>/dev/null")
            (vm.out / "files-demo.err").write_text(f_err_text)
            record["drag"] = {
                "files_rect": [fx, fy, fw, fh],
                "dnd_rect": [dx, dy, dw, dh],
                "coords": [x1, y1, x2, y2],
                "expected_path": expected_path,
                "drag_start_ok": drag_start_ok,
                "drag_end_ok": drag_end_ok,
                "drop_ok": drop_ok,
                "still_mapped_after_keys": still_mapped,
            }
            if not (drag_start_ok and drag_end_ok and drop_ok and still_mapped):
                problems.append(
                    f"guest drag-out failed: start={drag_start_ok} end={drag_end_ok} "
                    f"drop={drop_ok} still_mapped={still_mapped}"
                )

    save_record()
    if problems:
        return False, "; ".join(problems) + f"; see {vm.out / 'rune-files.json'}"
    return (
        True,
        f"euid={user_uid} icons=png+svg(blake3=exact)+bounds=ok listing=6sorts+symlink+filter+history=ok "
        f"drag_out={fix_dir}/Alpha.txt(qmp=ok); see {vm.out / 'rune-files.json'}",
    )
