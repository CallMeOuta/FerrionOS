import base64
import json
import re
import shlex
import time


GRANT_VK_RE = re.compile(
    r"GPU_GRANT_VK kind=(gpu|cpu|other) driver=([a-z0-9+_-]+) "
    r"devices=(\d+) venus_devices=(\d+) cpu_devices=(\d+)"
)
GRANT_GL_RE = re.compile(
    r"GPU_GRANT_GL kind=(gpu|cpu|other) driver=([a-z0-9+_-]+)"
)
EXPECTED_VK_PIXELS = "GPU_PIXELS api=grant-vk triangle=17540 mismatches=0 hash=47972063c7a47bfb"
EXPECTED_GL_PIXELS = "GPU_PIXELS api=grant-gl triangle=17540 mismatches=0 hash=47972063c7a47bfb"
TRACE_SETTLE_SECS = 0.5
GRANT_FORBIDDEN_SCHEMES = ("sudo", "file-scope", "pty", "audio")


def parse_grant_exact(output):
    vk_match = GRANT_VK_RE.search(output)
    gl_match = GRANT_GL_RE.search(output)
    return {
        "vk": None if not vk_match else {
            "kind": vk_match.group(1),
            "driver": vk_match.group(2),
            "devices": int(vk_match.group(3)),
            "venus_devices": int(vk_match.group(4)),
            "cpu_devices": int(vk_match.group(5)),
        },
        "gl": None if not gl_match else {
            "kind": gl_match.group(1),
            "driver": gl_match.group(2),
        },
        "vk_pixels_ok": EXPECTED_VK_PIXELS in output,
        "gl_pixels_ok": EXPECTED_GL_PIXELS in output,
        "ok_marker": "GPU_GRANT_EXACT_OK" in output,
        "has_gpu_error": "GPU_ERROR" in output,
    }


def trace_submit_count(vm):
    return len(vm.trace("virtio_gpu_cmd_ctx_submit"))


def check_probe_result(label, status, output, delta_submits, expect_kind, problems):
    parsed = parse_grant_exact(output)
    parsed["rc"] = status
    parsed["delta_submits"] = delta_submits
    if status != 0:
        problems.append(f"{label}: exited {status}")
    if parsed["has_gpu_error"]:
        problems.append(f"{label}: printed GPU_ERROR")
    if not parsed["vk_pixels_ok"]:
        problems.append(f"{label}: missing exact grant-vk pixels")
    if not parsed["gl_pixels_ok"]:
        problems.append(f"{label}: missing exact grant-gl pixels")
    if not parsed["ok_marker"]:
        problems.append(f"{label}: missing GPU_GRANT_EXACT_OK")
    vk = parsed["vk"]
    gl = parsed["gl"]
    if not vk:
        problems.append(f"{label}: missing GPU_GRANT_VK line")
    if not gl:
        problems.append(f"{label}: missing GPU_GRANT_GL line")
    if expect_kind == "gpu":
        if vk and (vk["kind"] != "gpu" or vk["driver"] != "venus" or vk["venus_devices"] < 1):
            problems.append(f"{label}: expected Vulkan gpu/venus, got {vk}")
        if gl and (gl["kind"] != "gpu" or gl["driver"] != "zink+venus"):
            problems.append(f"{label}: expected GL gpu/zink+venus, got {gl}")
        if delta_submits <= 0:
            problems.append(f"{label}: expected new Venus submits, got {delta_submits}")
    else:
        if vk and (
            vk["kind"] != "cpu"
            or vk["driver"] != "lavapipe"
            or vk["venus_devices"] != 0
            or vk["cpu_devices"] < 1
        ):
            problems.append(f"{label}: expected Vulkan cpu/lavapipe with 0 Venus devices, got {vk}")
        if gl and (gl["kind"] != "cpu" or gl["driver"] != "llvmpipe"):
            problems.append(f"{label}: expected GL cpu/llvmpipe, got {gl}")
        if delta_submits != 0:
            problems.append(f"{label}: expected 0 new Venus submits, got {delta_submits}")
    return parsed


def test_gpu_grant(vm, args, fenced_run, read_user_uid, scope_schemes):
    if not vm.wait_serial(r"login: ", args.timeout):
        return False, f"no serial login prompt within {args.timeout}s"
    vm.type("user\n")
    time.sleep(3)

    transcript = []
    problems = []
    record = {"cases": {}}

    def run_cmd(tag, cmd, timeout=120, sudo=False):
        status, output = fenced_run(vm, cmd, timeout, tag=f"gp12c-{tag}", shell="bash_shlex", sudo=sudo)
        transcript.append(f"$ {cmd}\nexit {status}\n{output}\n")
        return status, output

    def run_traced_probe(tag, cmd, expect_kind):
        time.sleep(TRACE_SETTLE_SECS)
        before = trace_submit_count(vm)
        status, output = run_cmd(tag, cmd, timeout=120)
        time.sleep(TRACE_SETTLE_SECS)
        after = trace_submit_count(vm)
        delta = after - before
        parsed = check_probe_result(tag, status, output, delta, expect_kind, problems)
        parsed["submits_before"] = before
        parsed["submits_after"] = after
        record["cases"][tag] = parsed
        return parsed

    def write_root_file(tag, path, content):
        encoded = base64.b64encode(content.encode("utf-8")).decode("ascii")
        script = (
            f"mkdir -p {shlex.quote(path.rsplit('/', 1)[0])} && "
            f"printf '%s' {shlex.quote(encoded)} | base64 -d > {shlex.quote(path)} && "
            f"chmod 644 {shlex.quote(path)}"
        )
        return run_cmd(tag, "sudo bash -c " + shlex.quote(script), timeout=30, sudo=True)[0]

    def parse_schemes(output):
        match = re.search(r"SCHEMES (.*)", output)
        return match.group(1).split() if match else None

    time.sleep(TRACE_SETTLE_SECS)
    baseline_submits = trace_submit_count(vm)
    record["baseline_submits"] = baseline_submits
    if baseline_submits != 0:
        problems.append(f"non-zero Venus submits before any probe ran: {baseline_submits}")

    features_trace = [line for line in vm.trace() if "virtio_gpu_features" in line]
    if not any(re.search(r"\bvirtio_gpu_features\b.*\bvirgl 1\b", line) for line in features_trace):
        problems.append("QEMU trace missing virtio_gpu_features virgl 1")

    st, out = run_cmd("user-schemes", "ferrion-run-probe schemes", timeout=30)
    user_schemes = parse_schemes(out)
    record["user_schemes_has_gpu"] = bool(user_schemes and any(s.startswith("gpu.") for s in user_schemes))
    if st != 0 or not user_schemes or "gpu.virtio-gpu" not in user_schemes:
        problems.append(f"plain user login missing gpu.virtio-gpu in /scheme: {user_schemes}")

    run_traced_probe("user-plain", "gpu-probe grant-exact", "gpu")

    st, out = run_cmd("default-schemes", "ferrion-run ferrion-run-probe schemes", timeout=30)
    default_schemes = parse_schemes(out)
    record["default_schemes"] = default_schemes
    if st != 0 or not default_schemes:
        problems.append(f"ferrion-run default schemes failed (exit {st})")
    else:
        if any(s.startswith("gpu.") for s in default_schemes):
            problems.append(f"ferrion-run default leaked gpu scheme: {default_schemes}")
        extra = sorted(set(default_schemes) - scope_schemes)
        if extra:
            problems.append(f"ferrion-run default had unexpected schemes: {extra}")

    run_cmd("agent-mkdir", "mkdir -p /home/user/scope", timeout=30)
    run_traced_probe("agent-default", "ferrion-run --files /home/user/scope gpu-probe grant-exact", "cpu")
    run_traced_probe("run-default", "ferrion-run gpu-probe grant-exact", "cpu")

    st, out = run_cmd("gpu-flag-schemes", "ferrion-run --gpu ferrion-run-probe schemes", timeout=30)
    gpu_flag_schemes = parse_schemes(out)
    record["gpu_flag_schemes"] = gpu_flag_schemes
    if st != 0 or not gpu_flag_schemes:
        problems.append(f"ferrion-run --gpu schemes failed (exit {st})")
    else:
        if "gpu.virtio-gpu" not in gpu_flag_schemes:
            problems.append(f"ferrion-run --gpu missing gpu.virtio-gpu: {gpu_flag_schemes}")
        leaked_disp = [s for s in gpu_flag_schemes if s.startswith("display")]
        leaked_other = [s for s in gpu_flag_schemes if s in GRANT_FORBIDDEN_SCHEMES]
        if leaked_disp or leaked_other:
            problems.append(f"ferrion-run --gpu leaked forbidden schemes: {leaked_disp + leaked_other}")

    run_traced_probe("run-gpu-flag", "ferrion-run --gpu gpu-probe grant-exact", "gpu")

    st, out = run_cmd(
        "nested-widen-flag",
        "ferrion-run --files /home/user/scope bash -c 'ferrion-run --gpu true'",
        timeout=60,
    )
    record["cases"]["nested-widen-flag"] = {"rc": st, "wider_msg": "wider-than-parent: gpu" in out}
    if st != 125 or "wider-than-parent: gpu" not in out:
        problems.append(f"nested --gpu from agent session not refused with 125 wider-than-parent: gpu (exit {st})")

    run_traced_probe(
        "nested-narrow",
        "ferrion-run --gpu bash -c 'ferrion-run gpu-probe grant-exact'",
        "cpu",
    )

    user_uid = read_user_uid(vm, "grant-uid")
    if user_uid is None:
        problems.append("could not read user uid")
    else:
        setup_bins = (
            "mkdir -p /usr/share/ferrion/apps /var/lib/ferrion/grants && "
            "chmod 755 /usr/share/ferrion/apps /var/lib/ferrion/grants && "
            "cp /usr/bin/gpu-probe /usr/bin/gp12c-gpu-none && "
            "cp /usr/bin/gpu-probe /usr/bin/gp12c-gpu-app && "
            "chmod 755 /usr/bin/gp12c-gpu-none /usr/bin/gp12c-gpu-app && "
            f"rm -f /var/lib/ferrion/grants/{user_uid}.toml"
        )
        st, _ = run_cmd("man-bins", "sudo bash -c " + shlex.quote(setup_bins), timeout=30, sudo=True)
        if st != 0:
            problems.append(f"manifest binary setup failed (exit {st})")
        else:
            man_none = (
                'format = 1\n'
                'id = "gp12c-gpu-none"\n'
                'name = "GP12c No GPU"\n'
                'kind = "native"\n'
                'exec = "/usr/bin/gp12c-gpu-none"\n'
            )
            man_app = (
                'format = 1\n'
                'id = "gp12c-gpu-app"\n'
                'name = "GP12c With GPU"\n'
                'kind = "native"\n'
                'exec = "/usr/bin/gp12c-gpu-app"\n'
                '\n'
                '[capabilities.gpu]\n'
                'reason = "Renders the exact scene on the GPU when granted."\n'
            )
            st1 = write_root_file("man-none", "/usr/share/ferrion/apps/gp12c-gpu-none.toml", man_none)
            st2 = write_root_file("man-app", "/usr/share/ferrion/apps/gp12c-gpu-app.toml", man_app)
            if st1 != 0 or st2 != 0:
                problems.append(f"manifest write failed ({st1}, {st2})")
            else:
                run_traced_probe("manifest-none", "ferrion-run gp12c-gpu-none grant-exact", "cpu")

                st, out = run_cmd("manifest-cli-gpu", "ferrion-run --gpu gp12c-gpu-none grant-exact", timeout=60)
                record["cases"]["manifest-cli-gpu"] = {
                    "rc": st,
                    "grant_record_msg": "come from the grant record" in out,
                }
                if st != 125 or "come from the grant record" not in out:
                    problems.append(f"--gpu under manifest not refused with 125 (exit {st})")

                run_traced_probe("manifest-gpu-auto", "ferrion-run gp12c-gpu-app grant-exact", "gpu")

                revoke_toml = (
                    "format = 1\n\n"
                    "[apps.gp12c-gpu-app]\n"
                    "gpu = false\n"
                )
                st3 = write_root_file(
                    "man-revoke",
                    f"/var/lib/ferrion/grants/{user_uid}.toml",
                    revoke_toml,
                )
                if st3 != 0:
                    problems.append(f"grant revoke write failed (exit {st3})")
                else:
                    run_traced_probe("manifest-gpu-revoked", "ferrion-run gp12c-gpu-app grant-exact", "cpu")

                st4, _ = run_cmd(
                    "man-restore",
                    "sudo rm -f " + shlex.quote(f"/var/lib/ferrion/grants/{user_uid}.toml"),
                    timeout=30,
                    sudo=True,
                )
                if st4 != 0:
                    problems.append(f"grant restore failed (exit {st4})")
                else:
                    st, out = run_cmd(
                        "nested-widen-manifest",
                        "ferrion-run --files /home/user/scope bash -c 'ferrion-run gp12c-gpu-app grant-exact'",
                        timeout=60,
                    )
                    record["cases"]["nested-widen-manifest"] = {
                        "rc": st,
                        "wider_msg": "wider-than-parent: gpu" in out,
                    }
                    if st != 125 or "wider-than-parent: gpu" not in out:
                        problems.append(
                            f"nested manifest gpu from agent session not refused with 125 wider-than-parent: gpu (exit {st})"
                        )

    record["problems"] = problems
    (vm.out / "gpu-grant.txt").write_text("".join(transcript))
    (vm.out / "gpu-grant.json").write_text(json.dumps(record, indent=2) + "\n")
    trace = [line for line in vm.trace() if "virtio_gpu" in line]
    (vm.out / "gpu-grant-trace.txt").write_text("\n".join(trace) + ("\n" if trace else ""))

    if problems:
        return False, "; ".join(problems) + f"; see {vm.out}"
    summary = (
        f"baseline_submits={baseline_submits} "
        f"user_gpu={record['cases']['user-plain']['delta_submits']} "
        f"agent_cpu={record['cases']['agent-default']['delta_submits']} "
        f"flag_gpu={record['cases']['run-gpu-flag']['delta_submits']} "
        f"nested_cpu={record['cases']['nested-narrow']['delta_submits']} "
        f"man_auto={record['cases']['manifest-gpu-auto']['delta_submits']} "
        f"man_revoked={record['cases']['manifest-gpu-revoked']['delta_submits']}"
    )
    return True, summary
