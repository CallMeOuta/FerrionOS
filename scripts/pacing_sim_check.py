#!/usr/bin/env python3
import argparse
import json
import shlex
import subprocess
import sys
import tempfile
from fractions import Fraction
from pathlib import Path

from edid_fixtures import (
    MAX_CORPUS_FIXTURES,
    MAX_FIXTURE_BYTES,
    get_edid_decode_version,
    run_edid_decode,
)
from mode_policy_diff_check import parse_edid_decode_timings

SIM_FRAMES = 10_000
WARMUP_FRAMES = 16
DUAL_HEAD_WINDOW_NS = 5_000_000_000
RENDER_COST_NS = 1_500_000
SPIKE_COST_NS = 3_000_000
MARGIN_NS = 500_000
STALL_PERIODS = 4
MAX_PERIOD_ERROR_NS = 1
MAX_DRIFT_NS = 1
MAX_UNIQUE_TIMINGS = 128
RUSTC_TIMEOUT_S = 60
HARNESS_TIMEOUT_S = 30

BASELINE_ADAPTER_RS = r"""
#[allow(dead_code)]
#[path = "__SCHEDULER_RS__"]
mod scheduler;

use std::env;
use std::fs;
use std::time::Duration;

fn baseline_refresh_mhz(clock_khz: u32, htotal: u32, vtotal: u32) -> u32 {
    let denom = u64::from(htotal).saturating_mul(u64::from(vtotal));
    if clock_khz > 0 && denom > 0 {
        let mhz = (u64::from(clock_khz).saturating_mul(1_000_000) + denom / 2) / denom;
        if mhz > 0 && mhz <= u64::from(u32::MAX) {
            return mhz as u32;
        }
    }
    0
}

fn baseline_period_ns(refresh_mhz: u32) -> u64 {
    if refresh_mhz == 0 {
        return 16_666_667;
    }
    ((1_000_000_000_000_u64 + u64::from(refresh_mhz) / 2) / u64::from(refresh_mhz)).max(1)
}

fn run_one(clock_khz: u32, htotal: u32, vtotal: u32, frames: usize, warmup: usize, render_ns: u64, spike_ns: u64, margin_ns: u64, stall_periods: u64) -> String {
    let mhz = baseline_refresh_mhz(clock_khz, htotal, vtotal);
    let period_ns = baseline_period_ns(mhz);
    let render_dur = Duration::from_nanos(render_ns);
    let render_us = render_ns / 1_000;
    let margin = Duration::from_nanos(margin_ns);
    let mut sched = scheduler::FrameScheduler::new(Duration::from_nanos(period_ns), margin);
    let mut now_us: u64 = 1_000_000;
    for _ in 0..warmup {
        let start = sched.next_start(now_us);
        now_us = start + render_us;
        sched.record_render(render_dur);
    }
    let first_start = sched.next_start(now_us);
    now_us = first_start + render_us;
    sched.record_render(render_dur);
    let mut last_start = first_start;
    for _ in 1..frames {
        let start = sched.next_start(now_us);
        last_start = start;
        now_us = start + render_us;
        sched.record_render(render_dur);
    }
    let span_ns = last_start.saturating_sub(first_start).saturating_mul(1_000);

    let pre_stall = now_us;
    let stall_us = (period_ns / 1_000).saturating_mul(stall_periods) + (period_ns / 2_000);
    let stall_end = pre_stall + stall_us;
    let after_stall_1 = sched.next_start(stall_end);
    let after_stall_now = after_stall_1 + render_us;
    sched.record_render(render_dur);
    let after_stall_2 = sched.next_start(after_stall_now);
    let post_stall_gap_ns = after_stall_2.saturating_sub(after_stall_1).saturating_mul(1_000);

    let adapt_render_ns = render_ns.min(period_ns / 4);
    let adapt_spike_ns = spike_ns.min(period_ns / 3).max(adapt_render_ns);
    let adapt_render_us = adapt_render_ns / 1_000;
    let adapt_spike_us = adapt_spike_ns / 1_000;
    let mut adapt_sched = scheduler::FrameScheduler::new(Duration::from_nanos(period_ns), margin);
    let mut anow: u64 = 1_000_000;
    for _ in 0..warmup {
        let s = adapt_sched.next_start(anow);
        anow = s + adapt_render_us;
        adapt_sched.record_render(Duration::from_nanos(adapt_render_ns));
    }
    let steady_start = adapt_sched.next_start(anow);
    anow = steady_start + adapt_spike_us;
    adapt_sched.record_render(Duration::from_nanos(adapt_spike_ns));
    let after_spike_start = adapt_sched.next_start(anow);
    let spike_shift_ns = steady_start
        .saturating_add(period_ns / 1_000)
        .saturating_sub(after_spike_start)
        .saturating_mul(1_000);

    format!(
        "{{\"period_ns\":{},\"span_ns\":{},\"after_stall_ge_end\":{},\"post_stall_gap_ns\":{},\"spike_shift_ns\":{},\"adapt_expected_shift_ns\":{}}}",
        period_ns,
        span_ns,
        after_stall_1 >= stall_end,
        post_stall_gap_ns,
        spike_shift_ns,
        adapt_spike_ns.saturating_sub(adapt_render_ns)
    )
}

fn run_dual(c1: u32, h1: u32, v1: u32, c2: u32, h2: u32, v2: u32, window_ns: u64, render_ns: u64, margin_ns: u64) -> String {
    let p1 = baseline_period_ns(baseline_refresh_mhz(c1, h1, v1));
    let p2 = baseline_period_ns(baseline_refresh_mhz(c2, h2, v2));
    let render_dur = Duration::from_nanos(render_ns);
    let render_us = render_ns / 1_000;
    let margin = Duration::from_nanos(margin_ns);
    let mut s1 = scheduler::FrameScheduler::new(Duration::from_nanos(p1), margin);
    let mut s2 = scheduler::FrameScheduler::new(Duration::from_nanos(p2), margin);
    let start_us: u64 = 1_000_000;
    let end_us: u64 = start_us + window_ns / 1_000;
    let mut t1 = start_us;
    let mut t2 = start_us;
    let mut n1: u64 = 0;
    let mut n2: u64 = 0;
    loop {
        let next1 = s1.next_start(t1);
        let next2 = s2.next_start(t2);
        if next1 >= end_us && next2 >= end_us {
            break;
        }
        if next1 <= next2 {
            t1 = next1 + render_us;
            s1.record_render(render_dur);
            n1 += 1;
        } else {
            t2 = next2 + render_us;
            s2.record_render(render_dur);
            n2 += 1;
        }
    }
    format!("{{\"count_a\":{},\"count_b\":{}}}", n1, n2)
}

fn main() {
    let path = env::args().nth(1).expect("missing cases file");
    let text = fs::read_to_string(&path).expect("failed to read cases file");
    for line in text.lines() {
        if line.is_empty() {
            continue;
        }
        let cols: Vec<&str> = line.split('\t').collect();
        match cols[0] {
            "single" => {
                let clock_khz: u32 = cols[1].parse().unwrap();
                let htotal: u32 = cols[2].parse().unwrap();
                let vtotal: u32 = cols[3].parse().unwrap();
                let frames: usize = cols[4].parse().unwrap();
                let warmup: usize = cols[5].parse().unwrap();
                let render_ns: u64 = cols[6].parse().unwrap();
                let spike_ns: u64 = cols[7].parse().unwrap();
                let margin_ns: u64 = cols[8].parse().unwrap();
                let stall_periods: u64 = cols[9].parse().unwrap();
                println!(
                    "{}",
                    run_one(clock_khz, htotal, vtotal, frames, warmup, render_ns, spike_ns, margin_ns, stall_periods)
                );
            }
            "dual" => {
                let c1: u32 = cols[1].parse().unwrap();
                let h1: u32 = cols[2].parse().unwrap();
                let v1: u32 = cols[3].parse().unwrap();
                let c2: u32 = cols[4].parse().unwrap();
                let h2: u32 = cols[5].parse().unwrap();
                let v2: u32 = cols[6].parse().unwrap();
                let window_ns: u64 = cols[7].parse().unwrap();
                let render_ns: u64 = cols[8].parse().unwrap();
                let margin_ns: u64 = cols[9].parse().unwrap();
                println!("{}", run_dual(c1, h1, v1, c2, h2, v2, window_ns, render_ns, margin_ns));
            }
            _ => panic!("unknown case kind"),
        }
    }
}
"""

EXACT_ADAPTER_RS = r"""
#[allow(dead_code)]
#[path = "__MODE_POLICY_RS__"]
mod mode_policy;
#[allow(dead_code)]
#[path = "__SCHEDULER_RS__"]
mod scheduler;

use std::env;
use std::fs;
use std::time::Duration;

fn run_one(width: u32, height: u32, clock_khz: u32, htotal: u32, vtotal: u32, frames: usize, warmup: usize, render_ns: u64, spike_ns: u64, margin_ns: u64, stall_periods: u64) -> String {
    let mode = mode_policy::OutputMode {
        width,
        height,
        refresh_mhz: 0,
        clock_khz,
        htotal,
        vtotal,
        is_preferred: false,
        reduced_blanking: false,
    };
    let period_ns = mode.period_ns().expect("valid timing period");
    let render_dur = Duration::from_nanos(render_ns);
    let margin = Duration::from_nanos(margin_ns);
    let mut sched = scheduler::FrameScheduler::from_timing(clock_khz, htotal, vtotal, margin)
        .expect("valid timing scheduler");
    let mut now_ns: u64 = 1_000_000_000;
    for _ in 0..warmup {
        let start = sched.next_start_ns(now_ns);
        now_ns = start + render_ns;
        sched.record_render(render_dur);
    }
    let first_start = sched.next_start_ns(now_ns);
    now_ns = first_start + render_ns;
    sched.record_render(render_dur);
    let mut last_start = first_start;
    for _ in 1..frames {
        let start = sched.next_start_ns(now_ns);
        last_start = start;
        now_ns = start + render_ns;
        sched.record_render(render_dur);
    }
    let span_ns = last_start.saturating_sub(first_start);

    let pre_stall = now_ns;
    let stall_ns = period_ns.saturating_mul(stall_periods) + period_ns / 2;
    let stall_end = pre_stall + stall_ns;
    let after_stall_1 = sched.next_start_ns(stall_end);
    let after_stall_now = after_stall_1 + render_ns;
    sched.record_render(render_dur);
    let after_stall_2 = sched.next_start_ns(after_stall_now);
    let post_stall_gap_ns = after_stall_2.saturating_sub(after_stall_1);

    let adapt_render_ns = render_ns.min(period_ns / 4);
    let adapt_spike_ns = spike_ns.min(period_ns / 3).max(adapt_render_ns);
    let mut adapt_sched = scheduler::FrameScheduler::from_timing(clock_khz, htotal, vtotal, margin)
        .expect("valid timing scheduler");
    let mut anow: u64 = 1_000_000_000;
    for _ in 0..warmup {
        let s = adapt_sched.next_start_ns(anow);
        anow = s + adapt_render_ns;
        adapt_sched.record_render(Duration::from_nanos(adapt_render_ns));
    }
    let steady_start = adapt_sched.next_start_ns(anow);
    anow = steady_start + adapt_spike_ns;
    adapt_sched.record_render(Duration::from_nanos(adapt_spike_ns));
    let after_spike_start = adapt_sched.next_start_ns(anow);
    let spike_shift_ns = steady_start
        .saturating_add(period_ns)
        .saturating_sub(after_spike_start);

    format!(
        "{{\"period_ns\":{},\"span_ns\":{},\"after_stall_ge_end\":{},\"post_stall_gap_ns\":{},\"spike_shift_ns\":{},\"adapt_expected_shift_ns\":{}}}",
        period_ns,
        span_ns,
        after_stall_1 >= stall_end,
        post_stall_gap_ns,
        spike_shift_ns,
        adapt_spike_ns.saturating_sub(adapt_render_ns)
    )
}

fn run_dual(c1: u32, h1: u32, v1: u32, c2: u32, h2: u32, v2: u32, window_ns: u64, render_ns: u64, margin_ns: u64) -> String {
    let render_dur = Duration::from_nanos(render_ns);
    let margin = Duration::from_nanos(margin_ns);
    let mut s1 = scheduler::FrameScheduler::from_timing(c1, h1, v1, margin).unwrap();
    let mut s2 = scheduler::FrameScheduler::from_timing(c2, h2, v2, margin).unwrap();
    let start_ns: u64 = 1_000_000_000;
    let end_ns: u64 = start_ns + window_ns;
    let mut t1 = start_ns;
    let mut t2 = start_ns;
    let mut n1: u64 = 0;
    let mut n2: u64 = 0;
    loop {
        let next1 = s1.next_start_ns(t1);
        let next2 = s2.next_start_ns(t2);
        if next1 >= end_ns && next2 >= end_ns {
            break;
        }
        if next1 <= next2 {
            t1 = next1 + render_ns;
            s1.record_render(render_dur);
            n1 += 1;
        } else {
            t2 = next2 + render_ns;
            s2.record_render(render_dur);
            n2 += 1;
        }
    }
    format!("{{\"count_a\":{},\"count_b\":{}}}", n1, n2)
}

fn main() {
    let path = env::args().nth(1).expect("missing cases file");
    let text = fs::read_to_string(&path).expect("failed to read cases file");
    for line in text.lines() {
        if line.is_empty() {
            continue;
        }
        let cols: Vec<&str> = line.split('\t').collect();
        match cols[0] {
            "single" => {
                let width: u32 = cols[1].parse().unwrap();
                let height: u32 = cols[2].parse().unwrap();
                let clock_khz: u32 = cols[3].parse().unwrap();
                let htotal: u32 = cols[4].parse().unwrap();
                let vtotal: u32 = cols[5].parse().unwrap();
                let frames: usize = cols[6].parse().unwrap();
                let warmup: usize = cols[7].parse().unwrap();
                let render_ns: u64 = cols[8].parse().unwrap();
                let spike_ns: u64 = cols[9].parse().unwrap();
                let margin_ns: u64 = cols[10].parse().unwrap();
                let stall_periods: u64 = cols[11].parse().unwrap();
                println!(
                    "{}",
                    run_one(width, height, clock_khz, htotal, vtotal, frames, warmup, render_ns, spike_ns, margin_ns, stall_periods)
                );
            }
            "dual" => {
                let c1: u32 = cols[1].parse().unwrap();
                let h1: u32 = cols[2].parse().unwrap();
                let v1: u32 = cols[3].parse().unwrap();
                let c2: u32 = cols[4].parse().unwrap();
                let h2: u32 = cols[5].parse().unwrap();
                let v2: u32 = cols[6].parse().unwrap();
                let window_ns: u64 = cols[7].parse().unwrap();
                let render_ns: u64 = cols[8].parse().unwrap();
                let margin_ns: u64 = cols[9].parse().unwrap();
                println!("{}", run_dual(c1, h1, v1, c2, h2, v2, window_ns, render_ns, margin_ns));
            }
            _ => panic!("unknown case kind"),
        }
    }
}
"""


def exact_period_fraction(clock_khz: int, htotal: int, vtotal: int) -> Fraction:
    assert clock_khz > 0 and htotal > 0 and vtotal > 0
    return Fraction(htotal * vtotal * 1_000_000, clock_khz)


def round_half_up(frac: Fraction) -> int:
    return (frac.numerator + frac.denominator // 2) // frac.denominator


def collect_corpus_timings(corpus_dir: Path, edid_decode_cmd: list[str]) -> tuple[str, list[dict]]:
    manifest = json.loads((corpus_dir / "manifest.json").read_text(encoding="utf-8"))
    fixtures = manifest["fixtures"]
    assert len(fixtures) <= MAX_CORPUS_FIXTURES
    version = get_edid_decode_version(edid_decode_cmd)
    seen: set[tuple[int, int, int, int, int]] = set()
    timings: list[dict] = []
    for entry in fixtures:
        if entry.get("malformed") is not None:
            continue
        edid_path = corpus_dir / entry["file"]
        raw = edid_path.read_bytes()
        assert len(raw) <= MAX_FIXTURE_BYTES
        decoded, _rc = run_edid_decode(edid_decode_cmd, raw)
        for m in parse_edid_decode_timings(decoded):
            if m["clock_khz"] <= 0 or m["htotal"] <= 0 or m["vtotal"] <= 0:
                continue
            key = (m["width"], m["height"], m["clock_khz"], m["htotal"], m["vtotal"])
            if key in seen:
                continue
            if len(timings) >= MAX_UNIQUE_TIMINGS:
                break
            seen.add(key)
            timings.append(
                {
                    "fixture": entry["name"],
                    "width": m["width"],
                    "height": m["height"],
                    "clock_khz": m["clock_khz"],
                    "htotal": m["htotal"],
                    "vtotal": m["vtotal"],
                }
            )
    assert len(timings) > 0
    return version, timings


def git_show_file(repo_root: Path, rev: str, rel_path: str) -> str:
    proc = subprocess.run(
        ["git", "-C", str(repo_root), "show", f"{rev}:{rel_path}"],
        capture_output=True,
        text=True,
        timeout=HARNESS_TIMEOUT_S,
        check=True,
    )
    return proc.stdout


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mode", choices=("baseline", "exact"), required=True)
    parser.add_argument("--rev", default="c6fd5013b")
    parser.add_argument("--corpus-dir", type=Path, default=Path("scripts/edid-corpus"))
    parser.add_argument("--container-cmd", default="./build/r1c-container-cmd.sh")
    parser.add_argument("--edid-decode-cmd", default=None)
    parser.add_argument("--out", type=Path, default=None)
    args = parser.parse_args()

    repo_root = Path.cwd().resolve()
    container_cmd = shlex.split(args.container_cmd) if args.container_cmd else []
    if args.edid_decode_cmd:
        edid_cmd = shlex.split(args.edid_decode_cmd)
    elif container_cmd:
        edid_cmd = container_cmd + ["edid-decode"]
    else:
        edid_cmd = ["edid-decode"]

    oracle_version, timings = collect_corpus_timings(args.corpus_dir, edid_cmd)

    dual_pairs = [
        (
            "720p_60_vs_120",
            {"clock_khz": 74_250, "htotal": 1650, "vtotal": 750},
            {"clock_khz": 148_500, "htotal": 1650, "vtotal": 750},
        ),
        (
            "1080p_5994_vs_11988",
            {"clock_khz": 148_352, "htotal": 2200, "vtotal": 1125},
            {"clock_khz": 296_703, "htotal": 2200, "vtotal": 1125},
        ),
    ]

    with tempfile.TemporaryDirectory(prefix="pacing-sim-") as tmp:
        tmp_dir = Path(tmp)
        adapter_path = tmp_dir / "adapter.rs"
        bin_path = tmp_dir / "adapter"
        cases_path = tmp_dir / "cases.tsv"

        if args.mode == "baseline":
            sched_src = git_show_file(
                repo_root,
                args.rev,
                "recipes/core/ferrion-wm-backend/crate/src/scheduler.rs",
            )
            sched_path = tmp_dir / "scheduler.rs"
            sched_path.write_text(sched_src, encoding="utf-8")
            adapter_src = BASELINE_ADAPTER_RS.replace("__SCHEDULER_RS__", str(sched_path))
        else:
            sched_path = repo_root / "recipes/core/ferrion-wm-backend/crate/src/scheduler.rs"
            policy_path = repo_root / "recipes/core/ferrion-wm-backend/crate/src/mode_policy.rs"
            adapter_src = EXACT_ADAPTER_RS.replace("__SCHEDULER_RS__", str(sched_path)).replace(
                "__MODE_POLICY_RS__", str(policy_path)
            )
        adapter_path.write_text(adapter_src, encoding="utf-8")

        compile_proc = subprocess.run(
            ["rustc", "--edition=2021", "-O", str(adapter_path), "-o", str(bin_path)],
            capture_output=True,
            text=True,
            timeout=RUSTC_TIMEOUT_S,
        )
        if compile_proc.returncode != 0:
            sys.stderr.write(compile_proc.stderr)
            return 2

        rows: list[str] = []
        for t in timings:
            if args.mode == "baseline":
                rows.append(
                    f"single\t{t['clock_khz']}\t{t['htotal']}\t{t['vtotal']}\t{SIM_FRAMES}\t{WARMUP_FRAMES}\t{RENDER_COST_NS}\t{SPIKE_COST_NS}\t{MARGIN_NS}\t{STALL_PERIODS}"
                )
            else:
                rows.append(
                    f"single\t{t['width']}\t{t['height']}\t{t['clock_khz']}\t{t['htotal']}\t{t['vtotal']}\t{SIM_FRAMES}\t{WARMUP_FRAMES}\t{RENDER_COST_NS}\t{SPIKE_COST_NS}\t{MARGIN_NS}\t{STALL_PERIODS}"
                )
        for _name, a, b in dual_pairs:
            rows.append(
                f"dual\t{a['clock_khz']}\t{a['htotal']}\t{a['vtotal']}\t{b['clock_khz']}\t{b['htotal']}\t{b['vtotal']}\t{DUAL_HEAD_WINDOW_NS}\t{RENDER_COST_NS}\t{MARGIN_NS}"
            )
        cases_path.write_text("\n".join(rows) + "\n", encoding="utf-8")

        run_proc = subprocess.run(
            [str(bin_path), str(cases_path)],
            capture_output=True,
            text=True,
            timeout=HARNESS_TIMEOUT_S,
            check=True,
        )
        lines = [ln for ln in run_proc.stdout.splitlines() if ln.strip()]
        assert len(lines) == len(timings) + len(dual_pairs)

    single_results = []
    failing_timings = 0
    period_mismatches = 0
    drift_failures = 0
    stall_failures = 0
    adapt_failures = 0
    max_abs_period_err = 0
    max_abs_drift_ns = 0

    for t, raw_line in zip(timings, lines[: len(timings)]):
        obs = json.loads(raw_line)
        exact_frac = exact_period_fraction(t["clock_khz"], t["htotal"], t["vtotal"])
        expected_period_ns = round_half_up(exact_frac)
        expected_span_ns = round_half_up(exact_frac * (SIM_FRAMES - 1))
        period_err_ns = obs["period_ns"] - expected_period_ns
        drift_ns = obs["span_ns"] - expected_span_ns
        stall_ok = obs["after_stall_ge_end"] and abs(obs["post_stall_gap_ns"] - expected_period_ns) <= 2_000
        adapt_render_ns = min(RENDER_COST_NS, expected_period_ns // 4)
        adapt_spike_ns = max(min(SPIKE_COST_NS, expected_period_ns // 3), adapt_render_ns)
        expected_spike_shift = adapt_spike_ns - adapt_render_ns
        adapt_ok = abs(obs["spike_shift_ns"] - expected_spike_shift) <= 2_000

        max_abs_period_err = max(max_abs_period_err, abs(period_err_ns))
        max_abs_drift_ns = max(max_abs_drift_ns, abs(drift_ns))

        failed = []
        if abs(period_err_ns) > MAX_PERIOD_ERROR_NS:
            period_mismatches += 1
            failed.append("period")
        if abs(drift_ns) > MAX_DRIFT_NS:
            drift_failures += 1
            failed.append("drift")
        if not stall_ok:
            stall_failures += 1
            failed.append("stall")
        if not adapt_ok:
            adapt_failures += 1
            failed.append("adapt")
        if failed:
            failing_timings += 1

        single_results.append(
            {
                "fixture": t["fixture"],
                "mode": f"{t['width']}x{t['height']}",
                "clock_khz": t["clock_khz"],
                "htotal": t["htotal"],
                "vtotal": t["vtotal"],
                "expected_period_ns": expected_period_ns,
                "observed_period_ns": obs["period_ns"],
                "period_err_ns": period_err_ns,
                "expected_span_ns": expected_span_ns,
                "observed_span_ns": obs["span_ns"],
                "drift_ns": drift_ns,
                "stall_ok": stall_ok,
                "adapt_ok": adapt_ok,
                "failed": failed,
            }
        )

    dual_results = []
    dual_failures = 0
    for (name, a, b), raw_line in zip(dual_pairs, lines[len(timings) :]):
        obs = json.loads(raw_line)
        pa = exact_period_fraction(a["clock_khz"], a["htotal"], a["vtotal"])
        pb = exact_period_fraction(b["clock_khz"], b["htotal"], b["vtotal"])
        exp_a = int(Fraction(DUAL_HEAD_WINDOW_NS, 1) / pa)
        exp_b = int(Fraction(DUAL_HEAD_WINDOW_NS, 1) / pb)
        ok = abs(obs["count_a"] - exp_a) <= 1 and abs(obs["count_b"] - exp_b) <= 1
        if not ok:
            dual_failures += 1
        dual_results.append(
            {
                "pair": name,
                "expected_a": exp_a,
                "observed_a": obs["count_a"],
                "expected_b": exp_b,
                "observed_b": obs["count_b"],
                "ok": ok,
            }
        )

    report = {
        "mode": args.mode,
        "rev": args.rev if args.mode == "baseline" else "working-tree",
        "oracle": oracle_version,
        "thresholds": {
            "sim_frames": SIM_FRAMES,
            "max_period_error_ns": MAX_PERIOD_ERROR_NS,
            "max_drift_ns": MAX_DRIFT_NS,
            "stall_periods": STALL_PERIODS,
        },
        "total_timings": len(timings),
        "failing_timings": failing_timings,
        "period_mismatches": period_mismatches,
        "drift_failures": drift_failures,
        "stall_failures": stall_failures,
        "adapt_failures": adapt_failures,
        "dual_failures": dual_failures,
        "max_abs_period_err_ns": max_abs_period_err,
        "max_abs_drift_ns": max_abs_drift_ns,
        "timings": single_results,
        "dual": dual_results,
    }
    if args.out:
        args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(f"oracle: {oracle_version}")
    print(
        f"mode: {args.mode} (SIM_FRAMES={SIM_FRAMES}, MAX_PERIOD_ERROR_NS={MAX_PERIOD_ERROR_NS}, MAX_DRIFT_NS={MAX_DRIFT_NS})"
    )
    print(
        f"timings: {failing_timings}/{len(timings)} failed "
        f"(period={period_mismatches}, drift={drift_failures}, stall={stall_failures}, adapt={adapt_failures}, "
        f"max_period_err_ns={max_abs_period_err}, max_drift_ns={max_abs_drift_ns})"
    )
    for row in single_results:
        if row["failed"]:
            print(
                f"  DIFF {row['fixture']} {row['mode']} clk={row['clock_khz']} {row['htotal']}x{row['vtotal']}: "
                f"period_err={row['period_err_ns']}ns drift_10k={row['drift_ns']}ns failed={','.join(row['failed'])}"
            )
    for row in dual_results:
        print(
            f"  DUAL {row['pair']}: a={row['observed_a']} (exp {row['expected_a']}), "
            f"b={row['observed_b']} (exp {row['expected_b']}) ok={row['ok']}"
        )

    return 0 if (failing_timings == 0 and dual_failures == 0) else 1


if __name__ == "__main__":
    raise SystemExit(main())
