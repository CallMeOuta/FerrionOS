import json
import os
import re
import shlex
import tempfile
import time
from pathlib import Path

from display_edid_override import (
    poll_wm_outputs,
    query_wm_outputs,
    reboot_to_root,
    write_binary_rle,
)
from display_mode_policy import (
    current_mode_tuple,
    modesets_for,
    run_wm_msg,
    write_outputs_kdl,
)
from display_modes import desktop_drawn, set_head_size
from wm_display_heads import wait_size_and_pred

V1_EDID_NAME = "panel-4k-base-1080p-dtd.edid"
V2_EDID_NAME = "refresh-1080p-60-120-240.edid"
BOOT_HEAD_SIZES = ((1280, 800), (2560, 1600))
HOTPLUG_ON_SIZE = (1920, 1080)
V1_CONFIRMED_SIZE = (3840, 2160)
V1_TRIAL_SIZE = (1920, 1080)
V1_TRIAL_MODE = "1920x1080@60"
V2_CONFIRMED_MODE = (1920, 1080, 240000)
V2_TRIAL_MODE = (1920, 1080, 60000)
V2_TRIAL_MODE_STR = "1920x1080@60"
REVERT_MIN_S = 14.0
REVERT_MAX_S = 20.0
REVERT_POLL_INTERVAL_S = 0.25
REVERT_POLL_MAX_STEPS = 100
KEEP_TIMER_SECS = 10
KEEP_WAIT_S = 12.0
CHAIN_FIRST_TIMER_SECS = 15
CHAIN_SECOND_TIMER_SECS = 8
OFF_RESCUE_TIMER_SECS = 6
SHORT_REVERT_WAIT_S = 14.0
MASTER_STAY_WAIT_S = 20.0
HOTPLUG_TIMEOUT_S = 30
HOTPLUG_PAST_DEADLINE_S = 17.0
SCALE_EPSILON = 1e-4
WM_LOG_PATH = "/tmp/ferrion-wm.log"
REVERT_LOG_FILTER = (
    "FERRION_MODESET|FERRION_OUTPUT_REVERT|WARN|ERROR|ferrion-wm-backend"
)
REVERT_LINE_RE = re.compile(
    r"FERRION_OUTPUT_REVERT\s+output=(\S+)\s+reason=(\S+)"
)


def read_revert_log(vm, run_status):
    cmd = f"/bin/bash -c 'grep -E \"{REVERT_LOG_FILTER}\" {WM_LOG_PATH} 2>/dev/null || true'"
    status, text = run_status(vm, cmd, 60)
    return text if status == 0 else ""


def revert_events_for(log_text, output_name):
    return [
        m.group(2)
        for m in REVERT_LINE_RE.finditer(log_text)
        if m.group(1) == output_name
    ]


def output_scale(output_obj):
    logical = output_obj.get("logical")
    if not isinstance(logical, dict) or logical.get("scale") is None:
        return None
    return float(logical["scale"])


def scale_matches(actual, expected):
    return actual is not None and abs(actual - expected) <= SCALE_EPSILON


def poll_until_mode(vm, run_status, timeout, out_dir, output_name, pred, deadline_s):
    start = time.monotonic()
    last_outputs = {}
    for _ in range(REVERT_POLL_MAX_STEPS):
        outputs, alive = query_wm_outputs(vm, run_status, timeout, out_dir)
        last_outputs = outputs
        if alive and pred(outputs):
            return outputs, True, time.monotonic() - start
        if time.monotonic() - start >= deadline_s:
            break
        time.sleep(REVERT_POLL_INTERVAL_S)
    return last_outputs, False, time.monotonic() - start


def run_raw_request(vm, run_status, payload_json, timeout):
    cmd = (
        "bash -c "
        + shlex.quote(
            f"source /tmp/ferrion-wm-session; printf '%s\\n' {shlex.quote(payload_json)} | ferrion-wm msg raw-request"
        )
    )
    return run_status(vm, cmd, timeout)


def run_wm_display_revert(args, out, vm_cls, root_shell, run_status, login_fn, root):
    """Tests R4c/SK12 15-second compositor display-revert timer, keep/revert actions, chained unconfirmed changes, off rescue, hotplug disconnect, modeset counts, and legacy IPC compatibility."""
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    problems = []
    record = {
        "load_before": list(os.getloadavg()),
        "cases": {},
        "problems": problems,
    }

    with tempfile.TemporaryDirectory(prefix="ferrion-wm-revert-") as directory:
        sockets = [Path(directory) / f"head{head}.sock" for head in range(2)]
        flags = " ".join(
            f"-vnc unix:{path},display=gpu0,head={head}"
            for head, path in enumerate(sockets)
        )
        vm = vm_cls(args, out, qemu_flags=flags, make=("gpu=multi",))
        try:
            for path, size in zip(sockets, BOOT_HEAD_SIZES):
                set_head_size(path, *size)
            if not root_shell(vm, args.timeout):
                return False, "boot 1: no root serial login"

            status, setup_out = run_status(
                vm,
                "mkdir -p /usr/lib/firmware/edid /root/.config/ferrion-wm",
                60,
            )
            if status != 0:
                return False, f"mkdir failed ({status}): {setup_out[-300:]}"

            corpus = Path(root) / "scripts" / "edid-corpus"
            write_binary_rle(
                vm,
                run_status,
                "/usr/lib/firmware/edid/Virtual-1.edid",
                (corpus / V1_EDID_NAME).read_bytes(),
            )
            write_binary_rle(
                vm,
                run_status,
                "/usr/lib/firmware/edid/Virtual-2.edid",
                (corpus / V2_EDID_NAME).read_bytes(),
            )
            write_outputs_kdl(vm, run_status, None)
            reboot_to_root(vm, login_fn, args.timeout)

            outputs, boot_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: (
                    (current_mode_tuple(o.get("Virtual-1", {})) or (0, 0, 0))[:2]
                    == V1_CONFIRMED_SIZE
                    and current_mode_tuple(o.get("Virtual-2", {})) == V2_CONFIRMED_MODE
                ),
            )
            boot_h0, boot_h0_ok = wait_size_and_pred(
                vm, 0, V1_CONFIRMED_SIZE, desktop_drawn
            )
            boot_h0.save_png(out / "boot-head0.png")
            v1_boot_mode = current_mode_tuple(outputs.get("Virtual-1", {}))
            v1_boot_scale = output_scale(outputs.get("Virtual-1", {}))
            record["cases"]["boot"] = {
                "ipc_ok": boot_ok,
                "v1_mode": v1_boot_mode,
                "v1_scale": v1_boot_scale,
                "v2_mode": current_mode_tuple(outputs.get("Virtual-2", {})),
                "head0_size": [boot_h0.width, boot_h0.height],
                "head0_drawn": boot_h0_ok,
            }
            if not boot_ok or not boot_h0_ok or not scale_matches(v1_boot_scale, 2.0):
                problems.append(f"boot baseline failed: {record['cases']['boot']}")
                (out / "wm-display-revert.json").write_text(
                    json.dumps(record, indent=2) + "\n"
                )
                return False, "; ".join(problems)

            log_base = read_revert_log(vm, run_status)
            v1_ms_base = len(modesets_for(log_base, "Virtual-1"))

            st_revert, out_revert = run_wm_msg(
                vm,
                run_status,
                f"output Virtual-1 --revert-after 15 mode {V1_TRIAL_MODE}",
                args.timeout,
            )
            t_trial_returned = time.monotonic()
            if st_revert != 0:
                problems.append(
                    f"case1_unconfirmed_15s: --revert-after rejected (status={st_revert}): {out_revert[-200:]}"
                )
                st_plain, out_plain = run_wm_msg(
                    vm,
                    run_status,
                    f"output Virtual-1 mode {V1_TRIAL_MODE}",
                    args.timeout,
                )
                _, plain_switched = poll_wm_outputs(
                    vm,
                    run_status,
                    args.timeout,
                    out,
                    lambda o: (current_mode_tuple(o.get("Virtual-1", {})) or (0, 0, 0))[:2]
                    == V1_TRIAL_SIZE,
                )
                plain_h0, plain_h0_ok = wait_size_and_pred(
                    vm, 0, V1_TRIAL_SIZE, desktop_drawn
                )
                plain_h0.save_png(out / "red-plain-trial-head0.png")
                time.sleep(MASTER_STAY_WAIT_S)
                after_outputs, after_alive = query_wm_outputs(
                    vm, run_status, args.timeout, out
                )
                after_mode = current_mode_tuple(after_outputs.get("Virtual-1", {}))
                after_h0, after_h0_ok = wait_size_and_pred(
                    vm, 0, V1_TRIAL_SIZE, desktop_drawn
                )
                after_h0.save_png(out / "red-plain-after-20s-head0.png")
                record["cases"]["red_unpatched"] = {
                    "revert_flag_status": st_revert,
                    "revert_flag_output": out_revert[-300:],
                    "plain_mode_status": st_plain,
                    "plain_switched": plain_switched,
                    "plain_head0_drawn": plain_h0_ok,
                    "after_20s_alive": after_alive,
                    "after_20s_mode": after_mode,
                    "after_20s_head0_size": [after_h0.width, after_h0.height],
                    "after_20s_stayed_trial": (after_mode or (0, 0, 0))[:2]
                    == V1_TRIAL_SIZE
                    and after_h0_ok,
                }
                problems.append(
                    f"red_user_visible: plain mode {V1_TRIAL_MODE} stayed at {after_mode} ({after_h0.width}x{after_h0.height}) after {MASTER_STAY_WAIT_S}s"
                )
                record["load_after"] = list(os.getloadavg())
                (out / "wm-display-revert.json").write_text(
                    json.dumps(record, indent=2) + "\n"
                )
                return False, "; ".join(problems)

            _, trial_ipc_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: (current_mode_tuple(o.get("Virtual-1", {})) or (0, 0, 0))[:2]
                == V1_TRIAL_SIZE,
            )
            trial_h0, trial_h0_ok = wait_size_and_pred(
                vm, 0, V1_TRIAL_SIZE, desktop_drawn
            )
            trial_h0.save_png(out / "case1-trial-head0.png")
            log_after_trial = read_revert_log(vm, run_status)
            v1_ms_after_trial = len(modesets_for(log_after_trial, "Virtual-1"))

            rev_outputs, rev_ok, _ = poll_until_mode(
                vm,
                run_status,
                args.timeout,
                out,
                "Virtual-1",
                lambda o: (current_mode_tuple(o.get("Virtual-1", {})) or (0, 0, 0))[:2]
                == V1_CONFIRMED_SIZE,
                REVERT_MAX_S + 2.0,
            )
            revert_elapsed_s = round(time.monotonic() - t_trial_returned, 2)
            rev_h0, rev_h0_ok = wait_size_and_pred(
                vm, 0, V1_CONFIRMED_SIZE, desktop_drawn
            )
            rev_h0.save_png(out / "case1-reverted-head0.png")
            log_after_rev = read_revert_log(vm, run_status)
            v1_ms_after_rev = modesets_for(log_after_rev, "Virtual-1")
            v1_rev_events = revert_events_for(log_after_rev, "Virtual-1")
            v1_rev_scale = output_scale(rev_outputs.get("Virtual-1", {}))
            trial_modeset_delta = v1_ms_after_trial - v1_ms_base
            revert_modeset_delta = len(v1_ms_after_rev) - v1_ms_after_trial
            revert_reason_ok = (
                len(v1_ms_after_rev) > 0 and v1_ms_after_rev[-1][3] == "runtime"
            )
            timing_ok = REVERT_MIN_S <= revert_elapsed_s <= REVERT_MAX_S
            record["cases"]["unconfirmed_15s"] = {
                "trial_ipc_ok": trial_ipc_ok,
                "trial_head0_ok": trial_h0_ok,
                "trial_modeset_delta": trial_modeset_delta,
                "reverted_ipc_ok": rev_ok,
                "reverted_scale": v1_rev_scale,
                "reverted_head0_size": [rev_h0.width, rev_h0.height],
                "reverted_head0_ok": rev_h0_ok,
                "revert_elapsed_s": revert_elapsed_s,
                "timing_ok": timing_ok,
                "revert_modeset_delta": revert_modeset_delta,
                "revert_reason_ok": revert_reason_ok,
                "revert_events": v1_rev_events,
            }
            if (
                not trial_ipc_ok
                or not trial_h0_ok
                or trial_modeset_delta != 1
                or not rev_ok
                or not scale_matches(v1_rev_scale, 2.0)
                or not rev_h0_ok
                or not timing_ok
                or revert_modeset_delta != 1
                or not revert_reason_ok
                or "timeout" not in v1_rev_events
            ):
                problems.append(
                    f"case1_unconfirmed_15s failed: {record['cases']['unconfirmed_15s']}"
                )

            v1_timeouts_before_keep = len(
                [e for e in revert_events_for(log_after_rev, "Virtual-1") if e == "timeout"]
            )
            st_k1, _ = run_wm_msg(
                vm,
                run_status,
                f"output Virtual-1 --revert-after {KEEP_TIMER_SECS} mode {V1_TRIAL_MODE}",
                args.timeout,
            )
            _, k_switched = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: (current_mode_tuple(o.get("Virtual-1", {})) or (0, 0, 0))[:2]
                == V1_TRIAL_SIZE,
            )
            st_keep, _ = run_wm_msg(vm, run_status, "output Virtual-1 keep", args.timeout)
            time.sleep(KEEP_WAIT_S)
            keep_outputs, keep_alive = query_wm_outputs(vm, run_status, args.timeout, out)
            keep_h0, keep_h0_ok = wait_size_and_pred(vm, 0, V1_TRIAL_SIZE, desktop_drawn)
            keep_mode = current_mode_tuple(keep_outputs.get("Virtual-1", {}))
            keep_scale = output_scale(keep_outputs.get("Virtual-1", {}))
            log_after_keep = read_revert_log(vm, run_status)
            keep_timeout_delta = (
                len([e for e in revert_events_for(log_after_keep, "Virtual-1") if e == "timeout"])
                - v1_timeouts_before_keep
            )
            record["cases"]["keep_confirms"] = {
                "apply_status": st_k1,
                "switched": k_switched,
                "keep_status": st_keep,
                "alive": keep_alive,
                "mode_after_wait": keep_mode,
                "scale_after_wait": keep_scale,
                "head0_ok": keep_h0_ok,
                "timeout_delta": keep_timeout_delta,
            }
            if (
                st_k1 != 0
                or not k_switched
                or st_keep != 0
                or not keep_alive
                or (keep_mode or (0, 0, 0))[:2] != V1_TRIAL_SIZE
                or not keep_h0_ok
                or keep_timeout_delta != 0
            ):
                problems.append(
                    f"case2_keep_confirms failed: {record['cases']['keep_confirms']}"
                )

            confirmed_scale = keep_scale if keep_scale is not None else 1.0
            st_r1, _ = run_wm_msg(
                vm, run_status, "output Virtual-1 --revert-after 15 scale 1.5", args.timeout
            )
            _, r1_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: scale_matches(output_scale(o.get("Virtual-1", {})), 1.5),
            )
            st_rev_now, _ = run_wm_msg(
                vm, run_status, "output Virtual-1 revert", args.timeout
            )
            rev_now_outputs, rev_now_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: scale_matches(
                    output_scale(o.get("Virtual-1", {})), confirmed_scale
                ),
            )
            record["cases"]["explicit_revert"] = {
                "apply_status": st_r1,
                "applied_1_5": r1_ok,
                "revert_status": st_rev_now,
                "reverted_ok": rev_now_ok,
                "scale_after": output_scale(rev_now_outputs.get("Virtual-1", {})),
            }
            if st_r1 != 0 or not r1_ok or st_rev_now != 0 or not rev_now_ok:
                problems.append(
                    f"case3_explicit_revert failed: {record['cases']['explicit_revert']}"
                )

            log_before_chain = read_revert_log(vm, run_status)
            v1_ms_before_chain = len(modesets_for(log_before_chain, "Virtual-1"))
            v1_timeouts_before_chain = len(
                [e for e in revert_events_for(log_before_chain, "Virtual-1") if e == "timeout"]
            )
            st_c1, _ = run_wm_msg(
                vm,
                run_status,
                f"output Virtual-1 --revert-after {CHAIN_FIRST_TIMER_SECS} scale 1.5",
                args.timeout,
            )
            _, c1_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: scale_matches(output_scale(o.get("Virtual-1", {})), 1.5),
            )
            st_c2, _ = run_wm_msg(
                vm,
                run_status,
                f"output Virtual-1 --revert-after {CHAIN_SECOND_TIMER_SECS} scale 2.0",
                args.timeout,
            )
            _, c2_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: scale_matches(output_scale(o.get("Virtual-1", {})), 2.0),
            )
            chain_outputs, chain_rev_ok, chain_elapsed_s = poll_until_mode(
                vm,
                run_status,
                args.timeout,
                out,
                "Virtual-1",
                lambda o: scale_matches(
                    output_scale(o.get("Virtual-1", {})), confirmed_scale
                ),
                SHORT_REVERT_WAIT_S,
            )
            log_after_chain = read_revert_log(vm, run_status)
            chain_modeset_delta = (
                len(modesets_for(log_after_chain, "Virtual-1")) - v1_ms_before_chain
            )
            chain_timeout_delta = (
                len([e for e in revert_events_for(log_after_chain, "Virtual-1") if e == "timeout"])
                - v1_timeouts_before_chain
            )
            record["cases"]["chained_scale_revert"] = {
                "st_c1": st_c1,
                "c1_ok": c1_ok,
                "st_c2": st_c2,
                "c2_ok": c2_ok,
                "reverted_to_confirmed": chain_rev_ok,
                "scale_after": output_scale(chain_outputs.get("Virtual-1", {})),
                "elapsed_s": round(chain_elapsed_s, 2),
                "modeset_delta": chain_modeset_delta,
                "timeout_delta": chain_timeout_delta,
            }
            if (
                st_c1 != 0
                or not c1_ok
                or st_c2 != 0
                or not c2_ok
                or not chain_rev_ok
                or chain_modeset_delta != 0
                or chain_timeout_delta != 1
            ):
                problems.append(
                    f"case4_chained_scale_revert failed: {record['cases']['chained_scale_revert']}"
                )

            st_off, _ = run_wm_msg(
                vm,
                run_status,
                f"output Virtual-1 --revert-after {OFF_RESCUE_TIMER_SECS} off",
                args.timeout,
            )
            _, off_ipc_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: current_mode_tuple(o.get("Virtual-1", {})) is None,
            )
            on_outputs, off_rev_ok, off_elapsed_s = poll_until_mode(
                vm,
                run_status,
                args.timeout,
                out,
                "Virtual-1",
                lambda o: (current_mode_tuple(o.get("Virtual-1", {})) or (0, 0, 0))[:2]
                == V1_TRIAL_SIZE,
                SHORT_REVERT_WAIT_S + 2.0,
            )
            off_h0, off_h0_ok = wait_size_and_pred(vm, 0, V1_TRIAL_SIZE, desktop_drawn)
            record["cases"]["off_rescue"] = {
                "off_status": st_off,
                "went_off": off_ipc_ok,
                "came_back_on": off_rev_ok,
                "mode_after": current_mode_tuple(on_outputs.get("Virtual-1", {})),
                "elapsed_s": round(off_elapsed_s, 2),
                "head0_ok": off_h0_ok,
            }
            if st_off != 0 or not off_ipc_ok or not off_rev_ok or not off_h0_ok:
                problems.append(
                    f"case5_off_rescue failed: {record['cases']['off_rescue']}"
                )

            st_v2, _ = run_wm_msg(
                vm,
                run_status,
                f"output Virtual-2 --revert-after 15 mode {V2_TRIAL_MODE_STR}",
                args.timeout,
            )
            t_v2_armed = time.monotonic()
            _, v2_trial_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: current_mode_tuple(o.get("Virtual-2", {})) == V2_TRIAL_MODE,
            )
            since_v2_off = vm.mark()
            set_head_size(sockets[1], 0, 0)
            v2_off_serial = bool(
                vm.wait_serial(r"virtio-gpu: display 1 \(0x0px\)", HOTPLUG_TIMEOUT_S, since_v2_off)
            )
            _, v2_gone_ipc = poll_wm_outputs(
                vm, run_status, args.timeout, out, lambda o: "Virtual-2" not in o
            )
            log_after_v2_off = read_revert_log(vm, run_status)
            v2_events_off = revert_events_for(log_after_v2_off, "Virtual-2")
            since_v2_on = vm.mark()
            set_head_size(sockets[1], *HOTPLUG_ON_SIZE)
            v2_on_serial = bool(
                vm.wait_serial(
                    rf"virtio-gpu: display 1 \({HOTPLUG_ON_SIZE[0]}x{HOTPLUG_ON_SIZE[1]}px\)",
                    HOTPLUG_TIMEOUT_S,
                    since_v2_on,
                )
            )
            v2_replug_outputs, v2_replug_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: current_mode_tuple(o.get("Virtual-2", {}))
                == V2_CONFIRMED_MODE,
            )
            remaining = HOTPLUG_PAST_DEADLINE_S - (time.monotonic() - t_v2_armed)
            if remaining > 0:
                time.sleep(remaining)
            v2_late_outputs, v2_late_alive = query_wm_outputs(
                vm, run_status, args.timeout, out
            )
            log_after_v2_late = read_revert_log(vm, run_status)
            v2_events_late = revert_events_for(log_after_v2_late, "Virtual-2")
            v2_late_mode = current_mode_tuple(v2_late_outputs.get("Virtual-2", {}))
            record["cases"]["hotplug_disconnect"] = {
                "apply_status": st_v2,
                "trial_ok": v2_trial_ok,
                "off_serial": v2_off_serial,
                "gone_ipc": v2_gone_ipc,
                "events_on_disconnect": v2_events_off,
                "on_serial": v2_on_serial,
                "replug_confirmed_ok": v2_replug_ok,
                "replug_mode": current_mode_tuple(
                    v2_replug_outputs.get("Virtual-2", {})
                ),
                "after_deadline_alive": v2_late_alive,
                "after_deadline_mode": v2_late_mode,
                "events_after_deadline": v2_events_late,
            }
            if (
                st_v2 != 0
                or not v2_trial_ok
                or not v2_off_serial
                or not v2_gone_ipc
                or "disconnect" not in v2_events_off
                or not v2_on_serial
                or not v2_replug_ok
                or not v2_late_alive
                or v2_late_mode != V2_CONFIRMED_MODE
                or "timeout" in v2_events_late
            ):
                problems.append(
                    f"case6_hotplug_disconnect failed: {record['cases']['hotplug_disconnect']}"
                )

            legacy_json = json.dumps(
                {
                    "Output": {
                        "output": "Virtual-1",
                        "action": {"Mode": {"mode": "Automatic"}},
                    }
                }
            )
            st_legacy, out_legacy = run_raw_request(
                vm, run_status, legacy_json, args.timeout
            )
            _, legacy_ok = poll_wm_outputs(
                vm,
                run_status,
                args.timeout,
                out,
                lambda o: (current_mode_tuple(o.get("Virtual-1", {})) or (0, 0, 0))[:2]
                == V1_CONFIRMED_SIZE,
            )
            bad_cmds = (
                "output Virtual-1 --revert-after 0 scale 1.5",
                "output Virtual-1 --revert-after 61 scale 1.5",
                "output Virtual-1 --revert-after 5 keep",
                "output Virtual-1 --revert-after 5 revert",
            )
            bound_results = {}
            for bad in bad_cmds:
                st_bad, _ = run_wm_msg(vm, run_status, bad, args.timeout)
                bound_results[bad] = st_bad
            record["cases"]["legacy_ipc_and_bounds"] = {
                "legacy_status": st_legacy,
                "legacy_output": out_legacy[-200:],
                "legacy_applied": legacy_ok,
                "bound_rejections": bound_results,
            }
            if (
                st_legacy != 0
                or not legacy_ok
                or any(st == 0 for st in bound_results.values())
            ):
                problems.append(
                    f"case7_legacy_ipc_and_bounds failed: {record['cases']['legacy_ipc_and_bounds']}"
                )

            record["load_after"] = list(os.getloadavg())
            (out / "wm-display-revert.json").write_text(
                json.dumps(record, indent=2) + "\n"
            )
            if problems:
                return False, "; ".join(problems)
            c1 = record["cases"]["unconfirmed_15s"]
            return (
                True,
                f"7/7 PASS: 15s revert in {c1['revert_elapsed_s']}s "
                f"(modesets +{c1['trial_modeset_delta']}/+{c1['revert_modeset_delta']}), "
                f"keep/revert/chained(0 modesets)/off-rescue/hotplug-disconnect/legacy-json+bounds PASS; "
                f"see {out / 'wm-display-revert.json'}",
            )
        finally:
            vm.close()
