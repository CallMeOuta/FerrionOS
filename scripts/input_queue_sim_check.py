#!/usr/bin/env python3
"""Deterministic green-only host simulation check for ferrion-wm-backend EventQueue."""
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
    EventQueue, INPUT_QUEUE_HIGH_WATER, INPUT_QUEUE_LOW_WATER, MAX_CURSOR_TIMINGS,
    MAX_INPUT_QUEUE_LEN, MAX_READ_WIRE_EVENTS,
};
use ferrion_wm_backend::flip_drain::DrainOutcome;
use ferrion_wm_backend::{
    AxisEvent, BackendEvent, ButtonEvent, CursorTiming, FlipCompletion, Input, KeyEvent,
    MotionEvent,
};
use std::collections::VecDeque;
use std::sync::Arc;
use std::thread;
use std::time::Duration;

fn motion(i: i32) -> Input {
    Input::Motion(MotionEvent {
        time_us: i as u64,
        x: i,
        y: i + 100,
        width: 3840,
        height: 2160,
    })
}

fn timing(i: i32) -> CursorTiming {
    CursorTiming {
        read_us: i as u64,
        completed_us: i as u64 + 10,
        x: i,
        y: i + 100,
    }
}

fn key(code: u32, pressed: bool, time_us: u64) -> Input {
    Input::Key(KeyEvent {
        time_us,
        code,
        pressed,
        count: u32::from(pressed),
    })
}

fn button(code: u32, pressed: bool, time_us: u64) -> Input {
    Input::Button(ButtonEvent {
        time_us,
        code,
        pressed,
    })
}

fn axis(vertical: i32, time_us: u64) -> Input {
    Input::Axis(AxisEvent {
        time_us,
        horizontal: 0,
        vertical,
    })
}

fn main() {
    let mut results: Vec<String> = Vec::new();

    {
        let queue = EventQueue::new();
        for i in 0..10_000_i32 {
            queue.push_cursor_timing(timing(i));
            queue.push_input(motion(i));
        }
        let len_after = queue.input_len();
        let stats = queue.stats();
        let mut popped = Vec::new();
        while let Some(ev) = queue.pop_event().unwrap().event {
            popped.push(ev);
        }
        let ok = len_after == 1
            && stats.coalesced_motion == 9_999
            && stats.coalesced_timing == (10_000 - MAX_CURSOR_TIMINGS) as u64
            && stats.pauses == 0
            && popped.len() == 1 + MAX_CURSOR_TIMINGS
            && popped[0] == BackendEvent::Input(motion(9_999))
            && popped.last() == Some(&BackendEvent::CursorTiming(timing(9_999)));
        results.push(format!(
            "{{\"case\":\"motion_coalescing\",\"ok\":{},\"len_after\":{},\"coalesced_motion\":{},\"coalesced_timing\":{},\"pauses\":{}}}",
            ok, len_after, stats.coalesced_motion, stats.coalesced_timing, stats.pauses
        ));
    }

    {
        let queue = EventQueue::new();
        for i in 1..=50_i32 {
            queue.push_input(motion(i));
        }
        queue.push_input(key(30, true, 100));
        for i in 51..=100_i32 {
            queue.push_input(motion(i));
        }
        queue.push_input(button(272, true, 200));
        for i in 101..=150_i32 {
            queue.push_input(motion(i));
        }
        queue.push_input(key(30, false, 300));
        queue.push_input(axis(-1, 350));
        for i in 151..=200_i32 {
            queue.push_input(motion(i));
        }
        let mut popped = Vec::new();
        while let Some(ev) = queue.pop_event().unwrap().event {
            popped.push(ev);
        }
        let expected = vec![
            BackendEvent::Input(motion(50)),
            BackendEvent::Input(key(30, true, 100)),
            BackendEvent::Input(motion(100)),
            BackendEvent::Input(button(272, true, 200)),
            BackendEvent::Input(motion(150)),
            BackendEvent::Input(key(30, false, 300)),
            BackendEvent::Input(axis(-1, 350)),
            BackendEvent::Input(motion(200)),
        ];
        let ok = popped == expected;
        results.push(format!(
            "{{\"case\":\"order_across_motion_boundaries\",\"ok\":{},\"events\":{}}}",
            ok,
            popped.len()
        ));
    }

    {
        let queue = EventQueue::new();
        let total = 2_000_u32;
        let mut upstream: VecDeque<u32> = (0..total).collect();
        let mut received: Vec<u32> = Vec::with_capacity(total as usize);
        let mut max_len = 0usize;
        let mut resume_signals = 0u64;

        let mut steps = 0usize;
        while !upstream.is_empty() || queue.input_len() > 0 {
            steps += 1;
            assert!(steps <= 100_000);
            if queue.can_read_input_batch() && !upstream.is_empty() {
                for _ in 0..MAX_READ_WIRE_EVENTS {
                    let Some(id) = upstream.pop_front() else {
                        break;
                    };
                    queue.push_input(key(id, id % 2 == 0, u64::from(id)));
                }
                max_len = max_len.max(queue.input_len());
            } else {
                for _ in 0..64 {
                    let outcome = queue.pop_event().unwrap();
                    if outcome.resume_reader {
                        resume_signals += 1;
                    }
                    if let Some(BackendEvent::Input(Input::Key(k))) = outcome.event {
                        received.push(k.code);
                    } else {
                        break;
                    }
                }
            }
        }
        let stats = queue.stats();
        let expected: Vec<u32> = (0..total).collect();
        let ok = received == expected
            && max_len < MAX_INPUT_QUEUE_LEN
            && max_len >= INPUT_QUEUE_HIGH_WATER
            && stats.pauses >= 2
            && stats.resumes == stats.pauses
            && resume_signals == stats.resumes
            && INPUT_QUEUE_LOW_WATER < INPUT_QUEUE_HIGH_WATER;
        results.push(format!(
            "{{\"case\":\"high_water_pause_and_low_water_resume\",\"ok\":{},\"delivered\":{},\"max_len\":{},\"pauses\":{},\"resumes\":{},\"resume_signals\":{}}}",
            ok,
            received.len(),
            max_len,
            stats.pauses,
            stats.resumes,
            resume_signals
        ));
    }

    {
        let queue = EventQueue::new();
        for i in 0..INPUT_QUEUE_HIGH_WATER as u32 {
            queue.push_input(key(i, true, u64::from(i)));
        }
        let paused = !queue.can_read_input_batch();
        queue.push_flip(FlipCompletion {
            crtc: 3,
            completed_us: 1234,
            sequence: 9,
            tv_us: 1234,
        });
        let (flip_outcome, flip_more) = queue.drain_flip(3, Duration::from_millis(200));
        queue.push_display_changed();
        let (dc_outcome, dc_more) = queue.drain_flip(3, Duration::from_millis(200));
        let first = queue.pop_event().unwrap().event;
        let mut keys_out = Vec::new();
        while let Some(ev) = queue.pop_event().unwrap().event {
            if let BackendEvent::Input(Input::Key(k)) = ev {
                keys_out.push(k.code);
            }
        }
        let expected_keys: Vec<u32> = (0..INPUT_QUEUE_HIGH_WATER as u32).collect();
        let ok = paused
            && flip_outcome == DrainOutcome::Completed
            && flip_more
            && dc_outcome == DrainOutcome::DisplayChanged
            && dc_more
            && first == Some(BackendEvent::DisplayChanged)
            && keys_out == expected_keys;
        results.push(format!(
            "{{\"case\":\"flip_and_handoff_at_high_water\",\"ok\":{},\"paused\":{},\"keys_preserved\":{}}}",
            ok,
            paused,
            keys_out.len()
        ));
    }

    {
        let queue = Arc::new(EventQueue::new());
        let q_close = Arc::clone(&queue);
        let closer = thread::spawn(move || {
            thread::sleep(Duration::from_millis(15));
            q_close.close();
        });
        let (outcome, _) = queue.drain_flip(5, Duration::from_millis(500));
        closer.join().unwrap();
        let closed_err = queue.pop_event().is_err();
        let ok = outcome == DrainOutcome::Disconnected && closed_err;
        results.push(format!(
            "{{\"case\":\"shutdown_wakes_drain_flip\",\"ok\":{},\"outcome\":\"{:?}\",\"closed_err\":{}}}",
            ok, outcome, closed_err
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
    with tempfile.TemporaryDirectory(prefix="input-queue-sim-", dir=work_parent) as td:
        work_dir = Path(td)
        rlib_path = work_dir / "libferrion_wm_backend.rlib"
        driver = work_dir / "main.rs"
        bin_path = work_dir / "input_queue_sim"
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
    print(f"input_queue_sim: {len(cases) - len(failed)}/{len(cases)} passed, {len(failed)} failed")
    for c in cases:
        extra = {k: v for k, v in c.items() if k not in ("case", "ok")}
        print(f"  {c['case']}: ok={c['ok']} {extra}")
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
