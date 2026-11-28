#!/usr/bin/env python3
"""Deterministic host simulation check for ferrion-wm-backend flip_drain."""
import argparse
import json
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

RUSTC_TIMEOUT_S = 60
HARNESS_TIMEOUT_S = 15

SIM_DRIVER_FIXED = r'''
mod flip_drain;
use flip_drain::{drain_flip_channel, DrainOutcome, FlipEventKind, MAX_PENDING_EVENTS};
use std::collections::VecDeque;
use std::sync::mpsc;
use std::thread;
use std::time::{Duration, Instant};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum SimEvent {
    Pointer(u32),
    Flip(u32),
    DisplayChanged,
}

fn classify(ev: &SimEvent) -> FlipEventKind {
    match ev {
        SimEvent::Flip(1) => FlipEventKind::TargetFlip,
        SimEvent::DisplayChanged => FlipEventKind::DisplayChanged,
        SimEvent::Pointer(_) | SimEvent::Flip(_) => FlipEventKind::Other,
    }
}

fn main() {
    let mut results: Vec<String> = Vec::new();

    {
        let (tx, rx) = mpsc::sync_channel::<SimEvent>(1024);
        let mut pending = VecDeque::new();
        for i in 0..32_u32 {
            tx.send(SimEvent::Pointer(i)).unwrap();
        }
        let tx_flip = tx.clone();
        let producer = thread::spawn(move || {
            thread::sleep(Duration::from_millis(15));
            let _ = tx_flip.send(SimEvent::Flip(1));
        });
        let started = Instant::now();
        let outcome = drain_flip_channel(
            &mut pending,
            &rx,
            Duration::from_millis(500),
            MAX_PENDING_EVENTS,
            classify,
        );
        let elapsed_ms = started.elapsed().as_millis();
        producer.join().unwrap();
        let order_ok = pending.len() == 32
            && pending
                .iter()
                .enumerate()
                .all(|(i, e)| *e == SimEvent::Pointer(i as u32));
        let ok = outcome == DrainOutcome::Completed && order_ok && elapsed_ms < 250;
        results.push(format!(
            "{{\"case\":\"pointer_storm_before_flip\",\"ok\":{},\"outcome\":\"{:?}\",\"pending_len\":{},\"elapsed_ms\":{}}}",
            ok, outcome, pending.len(), elapsed_ms
        ));
    }

    {
        let (tx, rx) = mpsc::sync_channel::<SimEvent>(1024);
        let mut pending = VecDeque::new();
        for i in 0..20_u32 {
            tx.send(SimEvent::Pointer(i)).unwrap();
        }
        tx.send(SimEvent::DisplayChanged).unwrap();
        let outcome = drain_flip_channel(
            &mut pending,
            &rx,
            Duration::from_millis(500),
            MAX_PENDING_EVENTS,
            classify,
        );
        let ok = outcome == DrainOutcome::DisplayChanged
            && pending.len() == 21
            && pending.back() == Some(&SimEvent::DisplayChanged);
        results.push(format!(
            "{{\"case\":\"display_changed_after_storm\",\"ok\":{},\"outcome\":\"{:?}\",\"pending_len\":{}}}",
            ok, outcome, pending.len()
        ));
    }

    {
        let (tx, rx) = mpsc::sync_channel::<SimEvent>(2048);
        let mut pending = VecDeque::new();
        for i in 0..(MAX_PENDING_EVENTS as u32 + 5) {
            tx.send(SimEvent::Pointer(i)).unwrap();
        }
        let outcome = drain_flip_channel(
            &mut pending,
            &rx,
            Duration::from_millis(500),
            MAX_PENDING_EVENTS,
            classify,
        );
        let ok = outcome == DrainOutcome::PendingFull && pending.len() == MAX_PENDING_EVENTS;
        results.push(format!(
            "{{\"case\":\"pending_overflow_bounded\",\"ok\":{},\"outcome\":\"{:?}\",\"pending_len\":{},\"cap\":{}}}",
            ok, outcome, pending.len(), MAX_PENDING_EVENTS
        ));
    }

    {
        let (_tx, rx) = mpsc::sync_channel::<SimEvent>(16);
        let mut pending = VecDeque::new();
        let started = Instant::now();
        let outcome = drain_flip_channel(
            &mut pending,
            &rx,
            Duration::from_millis(80),
            MAX_PENDING_EVENTS,
            classify,
        );
        let elapsed_ms = started.elapsed().as_millis();
        let ok = outcome == DrainOutcome::TimedOut && elapsed_ms >= 75;
        results.push(format!(
            "{{\"case\":\"true_deadline_timeout\",\"ok\":{},\"outcome\":\"{:?}\",\"elapsed_ms\":{}}}",
            ok, outcome, elapsed_ms
        ));
    }

    println!("[{}]", results.join(","));
}
'''

SIM_DRIVER_LEGACY = r'''
use std::collections::VecDeque;
use std::sync::mpsc;
use std::thread;
use std::time::{Duration, Instant};

const MAX_DRAIN_POLL_ROUNDS: usize = 16;
const DRAIN_POLL_TIMEOUT_MS: u64 = 100;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum SimEvent {
    Pointer(u32),
    Flip(u32),
    DisplayChanged,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum DrainOutcome {
    Completed,
    DisplayChanged,
    PendingFull,
    TimedOut,
    Disconnected,
}

fn legacy_drain_flip(pending: &mut VecDeque<SimEvent>, receiver: &mpsc::Receiver<SimEvent>) -> DrainOutcome {
    if let Some(pos) = pending.iter().position(|e| matches!(e, SimEvent::Flip(1))) {
        pending.remove(pos);
        return DrainOutcome::Completed;
    }
    for _ in 0..MAX_DRAIN_POLL_ROUNDS {
        match receiver.recv_timeout(Duration::from_millis(DRAIN_POLL_TIMEOUT_MS)) {
            Ok(SimEvent::Flip(1)) => return DrainOutcome::Completed,
            Ok(SimEvent::DisplayChanged) => {
                pending.push_back(SimEvent::DisplayChanged);
                return DrainOutcome::DisplayChanged;
            }
            Ok(event) => {
                pending.push_back(event);
            }
            Err(mpsc::RecvTimeoutError::Timeout) => continue,
            Err(mpsc::RecvTimeoutError::Disconnected) => return DrainOutcome::Disconnected,
        }
    }
    DrainOutcome::TimedOut
}

fn main() {
    let mut results: Vec<String> = Vec::new();

    {
        let (tx, rx) = mpsc::sync_channel::<SimEvent>(1024);
        let mut pending = VecDeque::new();
        for i in 0..32_u32 {
            tx.send(SimEvent::Pointer(i)).unwrap();
        }
        let tx_flip = tx.clone();
        let producer = thread::spawn(move || {
            thread::sleep(Duration::from_millis(15));
            let _ = tx_flip.send(SimEvent::Flip(1));
        });
        let started = Instant::now();
        let outcome = legacy_drain_flip(&mut pending, &rx);
        let elapsed_ms = started.elapsed().as_millis();
        producer.join().unwrap();
        let ok = outcome == DrainOutcome::Completed && pending.len() == 32 && elapsed_ms < 250;
        results.push(format!(
            "{{\"case\":\"pointer_storm_before_flip\",\"ok\":{},\"outcome\":\"{:?}\",\"pending_len\":{},\"elapsed_ms\":{}}}",
            ok, outcome, pending.len(), elapsed_ms
        ));
    }

    {
        let (tx, rx) = mpsc::sync_channel::<SimEvent>(1024);
        let mut pending = VecDeque::new();
        for i in 0..20_u32 {
            tx.send(SimEvent::Pointer(i)).unwrap();
        }
        tx.send(SimEvent::DisplayChanged).unwrap();
        let outcome = legacy_drain_flip(&mut pending, &rx);
        let ok = outcome == DrainOutcome::DisplayChanged
            && pending.len() == 21
            && pending.back() == Some(&SimEvent::DisplayChanged);
        results.push(format!(
            "{{\"case\":\"display_changed_after_storm\",\"ok\":{},\"outcome\":\"{:?}\",\"pending_len\":{}}}",
            ok, outcome, pending.len()
        ));
    }

    {
        let (tx, rx) = mpsc::sync_channel::<SimEvent>(2048);
        let mut pending = VecDeque::new();
        for i in 0..1029_u32 {
            tx.send(SimEvent::Pointer(i)).unwrap();
        }
        let outcome = legacy_drain_flip(&mut pending, &rx);
        let ok = outcome == DrainOutcome::PendingFull && pending.len() == 1024;
        results.push(format!(
            "{{\"case\":\"pending_overflow_bounded\",\"ok\":{},\"outcome\":\"{:?}\",\"pending_len\":{},\"cap\":1024}}",
            ok, outcome, pending.len()
        ));
    }

    println!("[{}]", results.join(","));
}
'''


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mode", choices=("fixed", "before"), default="fixed")
    parser.add_argument(
        "--flip-drain-rs",
        default="recipes/core/ferrion-wm-backend/crate/src/flip_drain.rs",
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

    work_parent = repo_root / "build"
    work_parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="flip-drain-sim-", dir=work_parent) as td:
        work_dir = Path(td)
        driver = work_dir / "main.rs"
        bin_path = work_dir / "flip_drain_sim"
        if args.mode == "fixed":
            src = (repo_root / args.flip_drain_rs).read_text(encoding="utf-8")
            (work_dir / "flip_drain.rs").write_text(src, encoding="utf-8")
            driver.write_text(SIM_DRIVER_FIXED, encoding="utf-8")
        else:
            driver.write_text(SIM_DRIVER_LEGACY, encoding="utf-8")

        if cmd_prefix:
            rel_driver = driver.relative_to(repo_root)
            rel_bin = bin_path.relative_to(repo_root)
            build_cmd = cmd_prefix + [
                "rustc",
                "--edition=2021",
                f"/mnt/redox/{rel_driver}",
                "-o",
                f"/mnt/redox/{rel_bin}",
            ]
            run_cmd = cmd_prefix + [f"/mnt/redox/{rel_bin}"]
        else:
            build_cmd = ["rustc", "--edition=2021", str(driver), "-o", str(bin_path)]
            run_cmd = [str(bin_path)]

        subprocess.run(build_cmd, check=True, timeout=RUSTC_TIMEOUT_S)
        out = subprocess.check_output(run_cmd, timeout=HARNESS_TIMEOUT_S)
        cases = json.loads(out.decode("utf-8").strip())

    failed = [c for c in cases if not c["ok"]]
    report = {
        "mode": args.mode,
        "total": len(cases),
        "failed": len(failed),
        "cases": cases,
    }
    if args.report:
        Path(args.report).write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"flip_drain_sim ({args.mode}): {len(cases) - len(failed)}/{len(cases)} passed, {len(failed)} failed")
    for c in cases:
        print(f"  {c['case']}: ok={c['ok']} outcome={c['outcome']} { {k: v for k, v in c.items() if k not in ('case', 'ok', 'outcome')} }")
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
