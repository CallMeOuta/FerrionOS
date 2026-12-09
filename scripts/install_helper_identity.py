"""SK4 check: install-helper disk identity, confirmation phrase, partition refusal, pre-write source verification, and second-disk boot."""
import hashlib
import json
import os
import re
import shlex
import shutil
import tempfile
import time
from pathlib import Path

TARGET_DISK_BYTES = 2 << 30
EXTRA_DISK_BYTES = 64 << 20
IDENTITY_REGION_BYTES = 1024 * 1024
SHA_CHUNK_BYTES = 4 * 1024 * 1024
INSTALL_TIMEOUT_S = 1500
HELPER_PATH = "/usr/libexec/ferrion-install-helper"
IDENTITY_MISMATCH_ERR = "disk identity changed; rescan and review again"
CONFIRM_MISMATCH_ERR = "confirmation phrase does not match required ERASE <path>"
PARTITIONS_DISABLED_ERR = "partition targets are disabled"


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(SHA_CHUNK_BYTES)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def seed_target_disk(path, tag_byte):
    path.write_bytes(b"")
    os.truncate(path, TARGET_DISK_BYTES)
    block = bytes([tag_byte]) * 512
    with open(path, "r+b") as f:
        f.seek(0)
        f.write(block * 4)
        f.seek(TARGET_DISK_BYTES - 2048)
        f.write(block * 4)


def run_helper_request(vm, run_status, request, timeout=180):
    escaped = request.replace("\\", "\\\\").replace("%", "%%").replace("\t", "\\t")
    inner = f"printf {shlex.quote(escaped + chr(92) + 'n')} | {HELPER_PATH}"
    cmd = f"bash -c {shlex.quote(inner)}"
    return run_status(vm, cmd, timeout)


def parse_disks(output):
    disks = []
    for line in output.splitlines():
        parts = line.strip().split("\t")
        if len(parts) == 4 and parts[0] == "DISK":
            disks.append((parts[1], int(parts[2]), parts[3]))
    return disks


def run_install_helper_identity(args, out, helpers):
    boot_copy = helpers["boot_copy"]
    root_shell = helpers["root_shell"]
    run_status = helpers["run_status"]
    sendkeys = helpers["sendkeys"]
    root = helpers["root"]

    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    record = {"cases": {}, "problems": []}
    problems = record["problems"]

    live_src = root / "build" / args.arch / args.config / "redox-live.iso"
    if not live_src.exists():
        return False, f"missing live ISO {live_src}; build with make live CONFIG_NAME={args.config}"

    scratch = Path(tempfile.mkdtemp(prefix="ferrion-sk4-identity-"))
    live = scratch / "live.iso"
    target = scratch / "target.img"
    target_ok = scratch / "target-ok.img"
    extra = scratch / "extra.img"
    password = "ferrion-sk4-pass"

    try:
        shutil.copyfile(live_src, live)
        extra.write_bytes(b"")
        os.truncate(extra, EXTRA_DISK_BYTES)
        seed_target_disk(target, 0x41)
        seed_target_disk(target_ok, 0x52)

        vm = boot_copy(args, out / "negative-list", [f"DISK={live}", f"EXTRA_DISK={target}"])
        try:
            if not root_shell(vm, args.timeout * 2):
                return False, f"negative-list: no root shell; see {vm.out}"
            st_list, out_list = run_helper_request(vm, run_status, "LIST", 60)
            (vm.out / "list.txt").write_text(out_list)
            disks = parse_disks(out_list)
            if st_list != 0 or not disks:
                return False, f"LIST failed ({st_list}): {out_list[-300:]!r}"
            target_entry = next((d for d in disks if d[1] == TARGET_DISK_BYTES), None)
            if target_entry is None:
                return False, f"LIST did not report 2 GiB target disk: {disks!r}"
            target_path, target_size, token_before_swap = target_entry
            if any("p" in Path(d[0]).name for d in disks):
                problems.append(f"LIST included partition entries: {disks!r}")
            record["cases"]["list"] = {
                "path": target_path,
                "size": target_size,
                "identity": token_before_swap,
            }
        finally:
            vm.close()

        seed_target_disk(target, 0x42)
        swapped_sha_before = sha256_file(target)

        vm = boot_copy(args, out / "negative-checks", [f"DISK={live}", f"EXTRA_DISK={target}"])
        try:
            if not root_shell(vm, args.timeout * 2):
                return False, f"negative-checks: no root shell; see {vm.out}"
            st_list2, out_list2 = run_helper_request(vm, run_status, "LIST", 60)
            disks2 = parse_disks(out_list2)
            target_entry2 = next((d for d in disks2 if d[0] == target_path), None)
            if st_list2 != 0 or target_entry2 is None:
                return False, f"post-swap LIST failed: {out_list2[-300:]!r}"
            token_after_swap = target_entry2[2]
            if token_after_swap == token_before_swap:
                problems.append("host-side first-MiB mutation did not change LIST identity token")

            exact_phrase = f"ERASE {target_path}"
            st_swap, out_swap = run_helper_request(
                vm,
                run_status,
                f"INSTALL\t{target_path}\t{token_before_swap}\t{exact_phrase}\t0\t0\t\t",
                120,
            )
            (vm.out / "swap.txt").write_text(out_swap)
            record["cases"]["swap"] = {
                "method": "host-side first+last MiB mutation between LIST and INSTALL",
                "rc": st_swap,
                "output": out_swap.strip()[-300:],
            }
            if st_swap == 0 or IDENTITY_MISMATCH_ERR not in out_swap:
                problems.append(f"swap check expected {IDENTITY_MISMATCH_ERR!r}, got rc={st_swap}: {out_swap.strip()[-200:]!r}")

            for label, bad_phrase in (
                ("missing_phrase", ""),
                ("wrong_case_phrase", f"erase {target_path}"),
                ("trailing_space_phrase", f"ERASE {target_path} "),
            ):
                st_p, out_p = run_helper_request(
                    vm,
                    run_status,
                    f"INSTALL\t{target_path}\t{token_after_swap}\t{bad_phrase}\t0\t0\t\t",
                    60,
                )
                record["cases"][label] = {"rc": st_p, "output": out_p.strip()[-240:]}
                if st_p == 0 or CONFIRM_MISMATCH_ERR not in out_p:
                    problems.append(f"{label} expected {CONFIRM_MISMATCH_ERR!r}, got rc={st_p}: {out_p.strip()[-200:]!r}")

            part_path = f"{target_path}p1"
            st_part, out_part = run_helper_request(
                vm,
                run_status,
                f"INSTALL\t{part_path}\t{token_after_swap}\tERASE {part_path}\t0\t0\t\t",
                60,
            )
            record["cases"]["partition_refused"] = {"rc": st_part, "output": out_part.strip()[-240:]}
            if st_part == 0 or PARTITIONS_DISABLED_ERR not in out_part:
                problems.append(f"partition target expected {PARTITIONS_DISABLED_ERR!r}, got rc={st_part}: {out_part.strip()[-200:]!r}")

            st_corrupt_prep, out_corrupt_prep = run_status(
                vm,
                "bash -c 'f=/usr/lib/boot/bootloader-live.bios; cp \"$f\" /tmp/corrupt-orig.bin; echo CORRUPT_TARGET=$f; printf CORRUPT >> \"$f\"'",
                30,
            )
            st_corrupt, out_corrupt = run_helper_request(
                vm,
                run_status,
                f"INSTALL\t{target_path}\t{token_after_swap}\t{exact_phrase}\t0\t0\t\t",
                180,
            )
            run_status(vm, "bash -c 'mv -f /tmp/corrupt-orig.bin /usr/lib/boot/bootloader-live.bios'", 30)
            (vm.out / "corrupt-source.txt").write_text(out_corrupt_prep + "\n" + out_corrupt)
            record["cases"]["corrupted_source"] = {
                "prep_rc": st_corrupt_prep,
                "rc": st_corrupt,
                "output": out_corrupt.strip()[-300:],
            }
            if st_corrupt == 0 or "source verification failed" not in out_corrupt:
                problems.append(f"corrupted source did not stop before write (rc={st_corrupt}): {out_corrupt.strip()[-200:]!r}")
        finally:
            vm.close()

        swapped_sha_after = sha256_file(target)
        record["cases"]["negative_disk_unchanged"] = {
            "before": swapped_sha_before,
            "after": swapped_sha_after,
            "unchanged": swapped_sha_before == swapped_sha_after,
        }
        if swapped_sha_before != swapped_sha_after:
            problems.append(f"negative checks modified target disk: {swapped_sha_before} != {swapped_sha_after}")

        vm = boot_copy(args, out / "install-ok", [f"DISK={live}", f"EXTRA_DISK={target_ok}"])
        try:
            if not root_shell(vm, args.timeout * 2):
                return False, f"install-ok: no root shell; see {vm.out}"
            st_l, out_l = run_helper_request(vm, run_status, "LIST", 60)
            disks_ok = parse_disks(out_l)
            entry_ok = next((d for d in disks_ok if d[1] == TARGET_DISK_BYTES), None)
            if st_l != 0 or entry_ok is None:
                return False, f"install-ok LIST failed: {out_l[-300:]!r}"
            ok_path, _, ok_token = entry_ok
            st_inst, out_inst = run_helper_request(
                vm,
                run_status,
                f"INSTALL\t{ok_path}\t{ok_token}\tERASE {ok_path}\t0\t1\tuser\t{password}",
                INSTALL_TIMEOUT_S,
            )
            (vm.out / "install-ok.txt").write_text(out_inst)
            m_ver = re.search(r"Verified (\d+) packages \((\d+) files, (\d+) bytes\) in (\d+) ms", out_inst)
            m_rec = re.search(r"(?m)^RECOVERY\t([^\t]+)\t(.+)$", out_inst)
            record["cases"]["install_ok"] = {
                "rc": st_inst,
                "verified_line": m_ver.group(0) if m_ver else None,
                "verify_ms": int(m_ver.group(4)) if m_ver else None,
                "has_recovery": m_rec is not None,
            }
            if st_inst != 0 or m_ver is None or m_rec is None:
                problems.append(f"unchanged INSTALL failed (rc={st_inst}, verified={bool(m_ver)}, recovery={bool(m_rec)})")
        finally:
            vm.close()

        if not problems:
            vm = boot_copy(args, out / "boot-installed", [f"DISK={target_ok}", f"EXTRA_DISK={extra}"])
            try:
                if not vm.wait_serial(r"user[\s\S]{0,400}Password \(1/\d+\)", args.timeout):
                    problems.append("installed second disk did not show one-password bootloader prompt naming user")
                else:
                    sendkeys(vm.command, password + "\n")
                    if not root_shell(vm, args.timeout * 2):
                        problems.append("installed second disk did not reach root shell after unlock")
                    else:
                        record["cases"]["boot_installed"] = {"ok": True}
            finally:
                vm.close()

        (out / "install-helper-identity.json").write_text(json.dumps(record, indent=2) + "\n")
        if problems:
            return False, "; ".join(problems) + f"; see {out}"
        v_note = record["cases"]["install_ok"].get("verified_line", "")
        return True, f"swap/phrase/partition/corrupt-source refused with disk SHA-256 unchanged; install+boot passed ({v_note}); see {out}"
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
