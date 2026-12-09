"""O2a check: Wayland COSMIC apps, clipboard roundtrip, installer-gui, and install helper on wm-session."""
import json
import re
import shlex
import time


KEY_MAP = {
    " ": "spc",
    "-": "minus",
    "_": "shift-minus",
    ".": "dot",
    ">": "shift-dot",
    "/": "slash",
    "$": "shift-4",
    "\n": "ret",
}


def send_text(command, text):
    for ch in text:
        key = KEY_MAP.get(ch) or (f"shift-{ch.lower()}" if ch.isupper() else ch)
        command(f"sendkey {key}")
        time.sleep(0.04)


def context_owners(vm, run_status, pattern):
    _, output = run_status(vm, f"grep '{pattern}' /scheme/sys/context")
    return [int(m) for m in re.findall(rf"(?m)^\s*\d+\s+(\d+)\s.*{re.escape(pattern)}\b", output)]


def parse_json_array(output):
    for match in re.finditer(r"\[", output):
        try:
            value, _ = json.JSONDecoder().raw_decode(output[match.start():])
            if isinstance(value, list) and all(isinstance(w, dict) and "id" in w for w in value):
                return value
        except ValueError:
            pass
    return None


def run_wayland_apps(vm, args, helpers):
    root_shell = helpers["root_shell"]
    run_status = helpers["run_status"]
    sendkeys = helpers["sendkeys"]
    settle = helpers["settle"]

    problems = []
    record = {"windows": {}, "clipboard": {}, "helper": {}}

    def save_record():
        (vm.out / "o2a-record.json").write_text(json.dumps(record, indent=2) + "\n")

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

    if not root_shell(vm, args.timeout):
        return False, f"no root shell on serial console; see {vm.out}"

    _, passwd_line = run_status(vm, "grep '^user;' /etc/passwd")
    uid_match = re.search(r"user;(\d+);(\d+);[^;]*;([^;\r\n]+);", passwd_line)
    if not uid_match:
        return False, f"could not determine user uid/gid/home: {passwd_line!r}"
    user_uid = int(uid_match.group(1))
    user_gid = int(uid_match.group(2))
    runtime_dir = f"/var/run/user/{user_uid}"

    run_status(vm, "usermod -s /usr/bin/ion user")
    run_status(
        vm,
        f"bash -c {shlex.quote(f'rm -f {runtime_dir}/clip')}",
    )

    sendkeys(vm.command, "user\n")

    wm_deadline = time.monotonic() + args.timeout
    owners = []
    while time.monotonic() < wm_deadline:
        owners = context_owners(vm, run_status, "ferrion-wm")
        if user_uid in owners:
            break
        time.sleep(1.0)
    if user_uid not in owners:
        vm.screenshot().save_png(vm.out / "no-session.png")
        return False, f"no ferrion-wm running as euid {user_uid} after VT 3 login (saw {owners}); see {vm.out}"

    session_frame = None
    screen_deadline = time.monotonic() + 30
    while time.monotonic() < screen_deadline:
        frame = vm.screenshot()
        if frame.has_ground_row() and frame.rgb != login_frame.rgb:
            session_frame = settle(vm, 10, still=1.5)
            break
        time.sleep(0.5)
    if session_frame is None:
        return False, f"ferrion-wm session did not appear on screen; see {vm.out}"
    session_frame.save_png(vm.out / "session.png")

    wm_sock = None
    sock_deadline = time.monotonic() + 20
    while time.monotonic() < sock_deadline:
        _, ls_out = run_status(vm, f"ls {runtime_dir}")
        m = re.search(r"(?m)(ferrion-wm\.[^\s]+\.sock|niri\.[^\s]+\.sock)", ls_out)
        if m:
            wm_sock = f"{runtime_dir}/{m.group(1)}"
            break
        time.sleep(0.5)
    if not wm_sock:
        _, ls_out = run_status(vm, f"ls -la {runtime_dir}")
        return False, f"no ferrion-wm IPC socket in {runtime_dir}: {ls_out!r}"
    record["wm_socket"] = wm_sock

    def wm_cmd(subcmd):
        inner = f"FERRION_WM_SOCKET={shlex.quote(wm_sock)} ferrion-wm msg {subcmd}"
        return run_status(vm, f"bash -c {shlex.quote(inner)}", timeout=30)

    def get_windows():
        st, out = wm_cmd("--json windows")
        if st != 0:
            return None, out
        arr = parse_json_array(out)
        return arr, out

    def wait_new_window(before_ids, match_sub, timeout=30):
        end = time.monotonic() + timeout
        last_wins = []
        while time.monotonic() < end:
            wins, _ = get_windows()
            if wins is not None:
                last_wins = wins
                for w in wins:
                    if w["id"] not in before_ids:
                        if match_sub is None:
                            return w, wins
                        aid = (w.get("app_id") or "").lower()
                        title = (w.get("title") or "").lower()
                        if match_sub.lower() in aid or match_sub.lower() in title:
                            return w, wins
            time.sleep(0.5)
        return None, last_wins

    wins0, raw0 = get_windows()
    if wins0 is None:
        return False, f"ferrion-wm msg --json windows failed: {raw0!r}"
    seen_ids = {w["id"] for w in wins0}

    wm_cmd("action spawn -- /usr/bin/cosmic-edit")
    edit_win, wins = wait_new_window(seen_ids, "cosmicedit", timeout=90)
    if edit_win is None:
        _, slog = run_status(vm, f"tail -n 60 {runtime_dir}/session.log")
        (vm.out / "session-fail.log").write_text(slog)
        vm.screenshot().save_png(vm.out / "cosmic-edit-missing.png")
        return False, f"cosmic-edit window did not appear (windows={wins}); see {vm.out}"
    seen_ids.add(edit_win["id"])
    record["windows"]["cosmic-edit"] = edit_win
    wm_cmd(f"action focus-window --id {edit_win['id']}")
    time.sleep(2.0)
    settle(vm, 5, still=1.0).save_png(vm.out / "cosmic-edit.png")

    nonce = "FERRION-CLIP-7391"
    send_text(vm.command, nonce)
    time.sleep(1.0)
    settle(vm, 5, still=0.8).save_png(vm.out / "cosmic-edit-typed.png")
    vm.command("sendkey ctrl-a")
    time.sleep(0.5)
    vm.command("sendkey ctrl-c")
    time.sleep(0.8)

    wm_cmd("action spawn -- /usr/bin/cosmic-term")
    term_win, wins = wait_new_window(seen_ids, "cosmicterm", timeout=90)
    if term_win is None:
        _, slog = run_status(vm, f"tail -n 60 {runtime_dir}/session.log")
        (vm.out / "session-fail.log").write_text(slog)
        vm.screenshot().save_png(vm.out / "cosmic-term-missing.png")
        return False, f"cosmic-term window did not appear (windows={wins}); see {vm.out}"
    seen_ids.add(term_win["id"])
    record["windows"]["cosmic-term"] = term_win
    wm_cmd(f"action focus-window --id {term_win['id']}")
    time.sleep(4.0)
    settle(vm, 5, still=1.0).save_png(vm.out / "cosmic-term.png")

    send_text(vm.command, "bash\n")
    time.sleep(1.5)
    send_text(vm.command, "echo ")
    time.sleep(0.4)
    vm.command("sendkey ctrl-shift-v")
    time.sleep(0.8)
    send_text(vm.command, " > $XDG_RUNTIME_DIR/clip\n")
    time.sleep(1.0)
    settle(vm, 5, still=0.8).save_png(vm.out / "cosmic-term-pasted.png")

    clip_val = None
    clip_deadline = time.monotonic() + 20
    while time.monotonic() < clip_deadline:
        st, out = run_status(vm, f"bash -c {shlex.quote(f'cat {runtime_dir}/clip 2>/dev/null')}")
        if st == 0:
            lines = [ln.strip() for ln in out.splitlines() if nonce in ln]
            if lines:
                clip_val = lines[-1]
                break
            cleaned = [ln.strip() for ln in out.splitlines() if ln.strip() and "cat " not in ln and "vm-test-status" not in ln and not ln.startswith("root:")]
            if cleaned:
                clip_val = cleaned[-1]
                break
        time.sleep(0.5)
    record["clipboard"] = {"expected": nonce, "got": clip_val}
    if clip_val != nonce:
        vm.screenshot().save_png(vm.out / "clipboard-fail.png")
        problems.append(f"clipboard roundtrip mismatch: expected {nonce!r}, got {clip_val!r}")

    wm_cmd("action spawn -- /usr/bin/cosmic-files")
    files_win, wins = wait_new_window(seen_ids, "cosmicfiles", timeout=90)
    if files_win is None:
        vm.screenshot().save_png(vm.out / "cosmic-files-missing.png")
        problems.append(f"cosmic-files window did not appear (windows={wins})")
    else:
        seen_ids.add(files_win["id"])
        record["windows"]["cosmic-files"] = files_win
        wm_cmd(f"action focus-window --id {files_win['id']}")
        time.sleep(2.0)
        settle(vm, 5, still=1.0).save_png(vm.out / "cosmic-files.png")

    wm_cmd("action spawn -- /usr/bin/redox_installer_gui")
    inst_win, wins = wait_new_window(seen_ids, None, timeout=90)
    if inst_win is None:
        _, slog = run_status(vm, f"tail -n 60 {runtime_dir}/session.log")
        (vm.out / "installer-fail.log").write_text(slog)
        vm.screenshot().save_png(vm.out / "installer-gui-missing.png")
        problems.append(f"redox_installer_gui window did not appear (windows={wins})")
    else:
        seen_ids.add(inst_win["id"])
        record["windows"]["redox_installer_gui"] = inst_win
        wm_cmd(f"action focus-window --id {inst_win['id']}")
        time.sleep(1.5)
        settle(vm, 5, still=1.0).save_png(vm.out / "installer-gui.png")

    inst_owners = context_owners(vm, run_status, "redox_installer_gui")
    record["installer_gui_euids"] = inst_owners
    if not inst_owners or any(uid != user_uid for uid in inst_owners):
        problems.append(f"redox_installer_gui euid mismatch: expected [{user_uid}], got {inst_owners}")

    _, stat_out = run_status(vm, "ls -l /usr/libexec/ferrion-install-helper")
    record["helper"]["ls"] = stat_out.strip()
    if "-rwxr-xr-x" not in stat_out:
        problems.append(f"ferrion-install-helper mode is not 0755 (non-setuid): {stat_out.strip()!r}")

    since = vm.mark()
    vm.type("passwd user\n")
    if not vm.wait_serial(r"new password: ", 20, since):
        problems.append("passwd user did not prompt for new password")
    else:
        time.sleep(0.5)
        since = vm.mark()
        vm.type("ferrion-o2a-pw\n")
        vm.wait_serial(r"confirm password: ", 20, since)
        time.sleep(0.5)
        since = vm.mark()
        vm.type("ferrion-o2a-pw\n")
        vm.wait_serial(r"root:.*# ", 30, since)

    since = vm.mark()
    vm.type("exit\n")
    if not vm.wait_serial(r"login: ", 30, since):
        problems.append("no serial login prompt after root exit")
    else:
        time.sleep(2)
        since = vm.mark()
        vm.type("user\n")
        vm.wait_serial(r"(?i)password: ", 20, since)
        time.sleep(0.5)
        since = vm.mark()
        vm.type("ferrion-o2a-pw\n")
        if not vm.wait_serial(r"user:\S*\$ |bash-[\d.]+\$ ", 30, since):
            problems.append("user serial login failed for helper tests")
        else:
            time.sleep(1)
            helper_script = (
                "bash -c '"
                "printf \"LIST\\n\" | /usr/libexec/ferrion-install-helper > /tmp/h_noroot 2>&1; echo NOROOT_RC=$?; cat /tmp/h_noroot; "
                "printf \"ferrion-o2a-pw\\nLIST\\n\" | sudo -S -- /usr/libexec/ferrion-install-helper > /tmp/h_list 2>&1; echo LIST_RC=$?; cat /tmp/h_list; "
                "FIRST_DISK=$(gawk -F\"\\t\" \"\\$1==\\\"DISK\\\"{print \\$2; exit}\" /tmp/h_list); "
                "FIRST_ID=$(gawk -F\"\\t\" \"\\$1==\\\"DISK\\\"{print \\$4; exit}\" /tmp/h_list); "
                "printf \"ferrion-o2a-pw\\nINSTALL\\t/tmp/evil.img\\t%s\\tERASE /tmp/evil.img\\t0\\t0\\t\\t\\n\" \"$FIRST_ID\" | sudo -S -- /usr/libexec/ferrion-install-helper > /tmp/h_evil 2>&1; echo EVIL_RC=$?; cat /tmp/h_evil; "
                "printf \"ferrion-o2a-pw\\nINSTALL\\t/scheme/disk.live/0\\t%s\\tERASE /scheme/disk.live/0\\t0\\t0\\t\\t\\n\" \"$FIRST_ID\" | sudo -S -- /usr/libexec/ferrion-install-helper > /tmp/h_live 2>&1; echo LIVE_RC=$?; cat /tmp/h_live; "
                "printf \"ferrion-o2a-pw\\nINSTALL\\t%sp1\\t%s\\tERASE %sp1\\t0\\t0\\t\\t\\n\" \"$FIRST_DISK\" \"$FIRST_ID\" \"$FIRST_DISK\" | sudo -S -- /usr/libexec/ferrion-install-helper > /tmp/h_part 2>&1; echo PART_RC=$?; cat /tmp/h_part; "
                "printf \"ferrion-o2a-pw\\nINSTALL\\t%s\\t%s\\tWRONG\\t0\\t0\\t\\t\\n\" \"$FIRST_DISK\" \"$FIRST_ID\" | sudo -S -- /usr/libexec/ferrion-install-helper > /tmp/h_confirm 2>&1; echo CONFIRM_RC=$?; cat /tmp/h_confirm; "
                "printf \"ferrion-o2a-pw\\nINSTALL\\t%s\\t%s\\tERASE %s\\t0\\t1\\troot\\tupw\\n\" \"$FIRST_DISK\" \"$FIRST_ID\" \"$FIRST_DISK\" | sudo -S -- /usr/libexec/ferrion-install-helper > /tmp/h_root 2>&1; echo ROOT_RC=$?; cat /tmp/h_root; "
                "(printf \"ferrion-o2a-pw\\n\"; printf \"%65600s\\n\" \"\" | tr \" \" a) | sudo -S -- /usr/libexec/ferrion-install-helper > /tmp/h_big 2>&1; echo BIG_RC=$?; cat /tmp/h_big; "
                "echo helper-checks-end-$((40+2))'\n"
            )
            since = vm.mark()
            vm.type(helper_script)
            found = vm.wait_serial(r"helper-checks-end-42", 90, since)
            hout = vm.text(since)
            (vm.out / "helper-checks.txt").write_text(hout)
            if not found:
                problems.append(f"helper checks did not finish within 90s; see {vm.out / 'helper-checks.txt'}")
            else:
                def rc_of(tag):
                    m = re.search(rf"(?m)^{tag}=(\d+)\r?$", hout)
                    return int(m.group(1)) if m else None
                rcs = {k: rc_of(k) for k in ("NOROOT_RC", "LIST_RC", "EVIL_RC", "LIVE_RC", "PART_RC", "CONFIRM_RC", "ROOT_RC", "BIG_RC")}
                record["helper"]["rcs"] = rcs
                if rcs["NOROOT_RC"] in (None, 0) or "ERR\tnot running as root" not in hout:
                    problems.append(f"helper did not refuse non-root caller: {rcs}")
                if rcs["LIST_RC"] != 0 or not re.search(r"(?m)^DISK\t/scheme/disk[^\t]+\t\d+\tv1:[0-9a-f]{64}\r?$", hout) or not re.search(r"(?m)^OK\r?$", hout):
                    problems.append(f"helper LIST via sudo -S failed: {rcs}")
                if rcs["EVIL_RC"] in (None, 0) or "ERR\ttarget is not an enumerated disk" not in hout:
                    problems.append(f"helper EVIL_RC check failed: {rcs}")
                if rcs["LIVE_RC"] in (None, 0) or "ERR\ttarget is not an enumerated disk" not in hout:
                    problems.append(f"helper LIVE_RC check failed: {rcs}")
                if rcs["PART_RC"] in (None, 0) or "ERR\tpartition targets are disabled" not in hout:
                    problems.append(f"helper PART_RC check failed: {rcs}")
                if rcs["CONFIRM_RC"] in (None, 0) or "ERR\tconfirmation phrase does not match required ERASE <path>" not in hout:
                    problems.append(f"helper CONFIRM_RC check failed: {rcs}")
                if rcs["ROOT_RC"] in (None, 0) or "ERR\tinvalid account name" not in hout:
                    problems.append(f"helper ROOT_RC check failed: {rcs}")
                if rcs["BIG_RC"] in (None, 0) or "ERR\trequest exceeds 65536 bytes" not in hout:
                    problems.append(f"helper BIG_RC check failed: {rcs}")

    save_record()
    if problems:
        return False, "; ".join(problems) + f"; see {vm.out}"
    app_ids = {k: v.get("app_id") for k, v in record["windows"].items()}
    return True, f"4 Wayland apps opened (app_ids={app_ids}), clipboard={nonce}, installer euid={inst_owners}, helper checks passed"
