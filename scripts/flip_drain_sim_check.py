#!/usr/bin/env python3
"""Deterministic host simulation check for ferrion-wm-backend EventQueue::drain_flip."""
import argparse
import json
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

RUSTC_TIMEOUT_S = 60
HARNESS_TIMEOUT_S = 15

SIM_DRIVER = r'''
use ferrion_wm_backend::event_queue::{
    EventQueue, INPUT_QUEUE_HIGH_WATER, MAX_INPUT_QUEUE_LEN,
};
use ferrion_wm_backend::flip_drain::DrainOutcome;
use ferrion_wm_backend::{
    BackendEvent, CursorTiming, FlipCompletion, Input, KeyEvent, MotionEvent,
};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

fn motion(i: i32) -> Input {
    Input::Motion(MotionEvent {
        time_us: i as u64,
        x: i,
        y: i * 2,
        width: 3840,
        height: 2160,
    })
}

fn key(i: u32) -> Input {
    Input::Key(KeyEvent {
        time_us: u64::from(i),
        code: i,
        pressed: true,
        count: 1,
    })
}

fn main() {
    let mut results: Vec<String> = Vec::new();

    {
        let queue = Arc::new(EventQueue::new());
        for i in 0..2000_i32 {
            queue.push_cursor_timing(CursorTiming {
                read_us: i as u64,
                completed_us: i as u64 + 5,
                x: i,
                y: i * 2,
            });
            queue.push_input(motion(i));
        }
        let q_flip = Arc::clone(&queue);
        let producer = thread::spawn(move || {
            thread::sleep(Duration::from_millis(15));
            q_flip.push_flip(FlipCompletion {
                crtc: 1,
                completed_us: 15_000,
                sequence: 42,
                tv_us: 15_000,
            });
        });
        let started = Instant::now();
        let (outcome, has_more) = queue.drain_flip(1, Duration::from_millis(500));
        let elapsed_ms = started.elapsed().as_millis();
        producer.join().unwrap();
        let ev1 = queue.pop_event().unwrap().event;
        let mut timings = Vec::new();
        while let Some(ev) = queue.pop_event().unwrap().event {
            timings.push(ev);
        }
        let last_ok = matches!(ev1, Some(BackendEvent::Input(Input::Motion(m))) if m.x == 1999)
            && !timings.is_empty()
            && matches!(timings.last(), Some(BackendEvent::CursorTiming(t)) if t.x == 1999);
        let ok = outcome == DrainOutcome::Completed && has_more && last_ok && elapsed_ms < 250;
        results.push(format!(
            "{{\"case\":\"pointer_storm_before_flip\",\"ok\":{},\"outcome\":\"{:?}\",\"has_more\":{},\"elapsed_ms\":{}}}",
            ok, outcome, has_more, elapsed_ms
        ));
    }

    {
        let queue = EventQueue::new();
        for i in 0..20_i32 {
            queue.push_input(motion(i));
        }
        queue.push_display_changed();
        let (outcome, has_more) = queue.drain_flip(1, Duration::from_millis(500));
        let first = queue.pop_event().unwrap().event;
        let second = queue.pop_event().unwrap().event;
        let ok = outcome == DrainOutcome::DisplayChanged
            && has_more
            && first == Some(BackendEvent::DisplayChanged)
            && matches!(second, Some(BackendEvent::Input(Input::Motion(m))) if m.x == 19);
        results.push(format!(
            "{{\"case\":\"display_changed_after_storm\",\"ok\":{},\"outcome\":\"{:?}\",\"has_more\":{}}}",
            ok, outcome, has_more
        ));
    }

    {
        let queue = EventQueue::new();
        for i in 0..INPUT_QUEUE_HIGH_WATER as u32 {
            queue.push_input(key(i));
        }
        assert!(queue.is_input_paused());
        assert!(queue.input_len() < MAX_INPUT_QUEUE_LEN);
        queue.push_flip(FlipCompletion {
            crtc: 7,
            completed_us: 99,
            sequence: 7,
            tv_us: 99,
        });
        let (outcome, has_more) = queue.drain_flip(7, Duration::from_millis(500));
        let ok = outcome == DrainOutcome::Completed
            && has_more
            && queue.input_len() == INPUT_QUEUE_HIGH_WATER;
        results.push(format!(
            "{{\"case\":\"flip_during_high_water_keys\",\"ok\":{},\"outcome\":\"{:?}\",\"input_len\":{}}}",
            ok, outcome, queue.input_len()
        ));
    }

    {
        let queue = EventQueue::new();
        let started = Instant::now();
        let (outcome, has_more) = queue.drain_flip(1, Duration::from_millis(80));
        let elapsed_ms = started.elapsed().as_millis();
        let ok = outcome == DrainOutcome::TimedOut && !has_more && elapsed_ms >= 75;
        results.push(format!(
            "{{\"case\":\"true_deadline_timeout\",\"ok\":{},\"outcome\":\"{:?}\",\"elapsed_ms\":{}}}",
            ok, outcome, elapsed_ms
        ));
    }

    {
        let queue = Arc::new(EventQueue::new());
        let q_close = Arc::clone(&queue);
        let closer = thread::spawn(move || {
            thread::sleep(Duration::from_millis(15));
            q_close.close();
        });
        let (outcome, _) = queue.drain_flip(1, Duration::from_millis(500));
        closer.join().unwrap();
        let ok = outcome == DrainOutcome::Disconnected;
        results.push(format!(
            "{{\"case\":\"disconnected_on_close\",\"ok\":{},\"outcome\":\"{:?}\"}}",
            ok, outcome
        ));
    }

    println!("[{}]", results.join(","));
}
'''


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--backend-lib-rs",
        default="recipes/core/ferrion-wm-backend/crate/src/lib.rs",
    )
    parser.add_argument(
        "--container-cmd",
        default="",
        help="Command prefix to execute inside the build container; empty runs rustc directly on host.",
    )
    parser.add_argument("--report", default="")
    args = parser.parse_args()

    repo_root = Path.cwd().resolve()
    cmd_prefix = shlex.split(args.container_cmd) if args.container_cmd else []
    backend_lib = (repo_root / args.backend_lib_rs).resolve()

    work_parent = repo_root / "build"
    work_parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="flip-drain-sim-", dir=work_parent) as td:
        work_dir = Path(td)
        rlib_path = work_dir / "libferrion_wm_backend.rlib"
        driver = work_dir / "main.rs"
        bin_path = work_dir / "flip_drain_sim"
        driver.write_text(SIM_DRIVER, encoding="utf-8")

        if cmd_prefix:
            rel_lib = backend_lib.relative_to(repo_root)
            rel_rlib = rlib_path.relative_to(repo_root)
            rel_driver = driver.relative_to(repo_root)
            rel_bin = bin_path.relative_to(repo_root)
            lib_cmd = cmd_prefix + [
                "rustc",
                "--edition=2024",
                "--crate-type=lib",
                "--crate-name=ferrion_wm_backend",
                f"/mnt/redox/{rel_lib}",
                "-o",
                f"/mnt/redox/{rel_rlib}",
            ]
            bin_cmd = cmd_prefix + [
                "rustc",
                "--edition=2024",
                f"/mnt/redox/{rel_driver}",
                "--extern",
                f"ferrion_wm_backend=/mnt/redox/{rel_rlib}",
                "-o",
                f"/mnt/redox/{rel_bin}",
            ]
            run_cmd = cmd_prefix + [f"/mnt/redox/{rel_bin}"]
        else:
            lib_cmd = [
                "rustc",
                "--edition=2024",
                "--crate-type=lib",
                "--crate-name=ferrion_wm_backend",
                str(backend_lib),
                "-o",
                str(rlib_path),
            ]
            bin_cmd = [
                "rustc",
                "--edition=2024",
                str(driver),
                "--extern",
                f"ferrion_wm_backend={rlib_path}",
                "-o",
                str(bin_path),
            ]
            run_cmd = [str(bin_path)]

        subprocess.run(lib_cmd, check=True, timeout=RUSTC_TIMEOUT_S)
        subprocess.run(bin_cmd, check=True, timeout=RUSTC_TIMEOUT_S)
        out = subprocess.check_output(run_cmd, timeout=HARNESS_TIMEOUT_S)
        cases = json.loads(out.decode("utf-8").strip())

    failed = [c for c in cases if not c["ok"]]
    report = {
        "total": len(cases),
        "failed": len(failed),
        "cases": cases,
    }
    if args.report:
        Path(args.report).write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"flip_drain_sim: {len(cases) - len(failed)}/{len(cases)} passed, {len(failed)} failed")
    for c in cases:
        extra = {k: v for k, v in c.items() if k not in ("case", "ok", "outcome")}
        print(f"  {c['case']}: ok={c['ok']} outcome={c['outcome']} {extra}")
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
