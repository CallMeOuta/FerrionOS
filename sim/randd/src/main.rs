use std::collections::HashSet;
use std::env;
use std::fs;
use std::process;

use rand_chacha::ChaCha20Rng;
use rand_core::{RngCore, SeedableRng};

#[path = "../../../components/base/randd/src/engine.rs"]
mod engine;

use engine::{
    chacha20_block, Engine, StateSnapshot, BUFFER_BYTES, RESEED_AFTER_BYTES, RESEED_AFTER_SECS,
    SEED_BYTES,
};

const MAX_SEEDS: u64 = 100_000;
const MAX_STEPS: usize = 100_000;
const MAX_FORWARD_BYTES: usize = 1024;
const MAX_SEEN_WINDOWS: usize = 2_000_000;
const MAX_REGRESSION_SEEDS: usize = 1024;
const BYTE_RESEED_CHUNK: usize = 65_536;
const DIFF_CHACHA_CASES: usize = 1024;

const RFC8439_KEY: [u8; 32] = [
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
];
const RFC8439_NONCE: [u8; 12] = [
    0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x4a, 0x00, 0x00, 0x00, 0x00,
];
const RFC8439_EXPECTED: [u8; 64] = [
    0x10, 0xf1, 0xe7, 0xe4, 0xd1, 0x3b, 0x59, 0x15, 0x50, 0x0f, 0xdd, 0x1f, 0xa3, 0x20, 0x71, 0xc4,
    0xc7, 0xd1, 0xf4, 0xc7, 0x33, 0xc0, 0x68, 0x03, 0x04, 0x22, 0xaa, 0x9a, 0xc3, 0xd4, 0x6c, 0x4e,
    0xd2, 0x82, 0x64, 0x46, 0x07, 0x9f, 0xaa, 0x09, 0x14, 0xc2, 0xd7, 0x05, 0xd9, 0x8b, 0x02, 0xa2,
    0xb5, 0x12, 0x9c, 0xd1, 0xde, 0x16, 0x4e, 0xb9, 0xcb, 0xd0, 0x83, 0xe8, 0xa2, 0x50, 0x3c, 0x4e,
];

struct DetRng {
    state: u64,
}

impl DetRng {
    fn new(seed: u64) -> Self {
        Self {
            state: seed.wrapping_add(0x9E37_79B9_7F4A_7C15),
        }
    }

    fn next_u64(&mut self) -> u64 {
        self.state = self.state.wrapping_add(0x9E37_79B9_7F4A_7C15);
        let mut z = self.state;
        z = (z ^ (z >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
        z ^ (z >> 31)
    }

    fn fill(&mut self, buf: &mut [u8]) {
        for chunk in buf.chunks_mut(8) {
            let v = self.next_u64().to_le_bytes();
            chunk.copy_from_slice(&v[..chunk.len()]);
        }
    }

    fn next_seed(&mut self) -> [u8; SEED_BYTES] {
        let mut s = [0u8; SEED_BYTES];
        self.fill(&mut s);
        s
    }
}

#[derive(Default)]
struct Failures {
    reproduced_output: u64,
    unwiped_buffer: u64,
    prev_key_in_state: u64,
    repeated_window: u64,
    reseed_rule: u64,
}

impl Failures {
    fn total(&self) -> u64 {
        self.reproduced_output
            + self.unwiped_buffer
            + self.prev_key_in_state
            + self.repeated_window
            + self.reseed_rule
    }
}

fn contains_subslice(haystack: &[u8], needle: &[u8]) -> bool {
    if needle.is_empty() || needle.len() > haystack.len() {
        return false;
    }
    haystack.windows(needle.len()).any(|w| w == needle)
}

fn attacker_reproduces_output(snap: &StateSnapshot, out: &[u8]) -> bool {
    if out.len() < 16 {
        return false;
    }
    if contains_subslice(&snap.buffer, out) {
        return true;
    }
    let mut keys = Vec::new();
    keys.push(snap.key);
    let mut off = 0usize;
    while off + SEED_BYTES <= snap.live_bytes.len() {
        let mut cand = [0u8; SEED_BYTES];
        cand.copy_from_slice(&snap.live_bytes[off..off + SEED_BYTES]);
        if cand != [0u8; SEED_BYTES] && !keys.contains(&cand) {
            keys.push(cand);
        }
        off += 16;
    }
    let mut forward = vec![0u8; MAX_FORWARD_BYTES.max(out.len())];
    for key in &keys {
        let mut fwd_rng = ChaCha20Rng::from_seed(*key);
        fwd_rng.fill_bytes(&mut forward);
        if contains_subslice(&forward, out) {
            return true;
        }
    }
    false
}

fn check_snapshot_properties(
    snap: &StateSnapshot,
    out: &[u8],
    prev_key: &[u8; SEED_BYTES],
    seen: &mut HashSet<[u8; 32]>,
    failures: &mut Failures,
) {
    if attacker_reproduces_output(snap, out) {
        failures.reproduced_output += 1;
    }
    if snap.buffer.len() != BUFFER_BYTES
        || snap.pos > snap.buffer.len()
        || !snap.buffer[..snap.pos].iter().all(|&b| b == 0)
    {
        failures.unwiped_buffer += 1;
    }
    if snap.key == *prev_key || contains_subslice(&snap.live_bytes, prev_key) {
        failures.prev_key_in_state += 1;
    }
    for chunk in out.chunks_exact(32) {
        let mut w = [0u8; 32];
        w.copy_from_slice(chunk);
        if seen.len() < MAX_SEEN_WINDOWS && !seen.insert(w) {
            failures.repeated_window += 1;
        }
    }
}

fn run_seed(seed: u64, steps: usize, failures: &mut Failures) {
    let mut rng = DetRng::new(seed);
    let init_seed = rng.next_seed();
    let mut sim_time: u64 = 100;
    let mut engine = Engine::new(init_seed, sim_time);
    let mut seen: HashSet<[u8; 32]> = HashSet::new();
    let mut prev_key = init_seed;
    let mut out = Vec::new();

    for step in 0..steps {
        let len = match rng.next_u64() % 5 {
            0 => 1 + (rng.next_u64() as usize % 31),
            1 => 32,
            2 => 64,
            3 => 1 + (rng.next_u64() as usize % 1024),
            _ => 768 + (rng.next_u64() as usize % 2048),
        };
        out.resize(len, 0);
        let key_before = engine.snapshot().key;
        let hw_ok = (rng.next_u64() % 3) != 0;
        let hw_val = rng.next_seed();
        sim_time = sim_time.saturating_add(rng.next_u64() % 5);
        engine.fill_bytes(
            &mut out,
            sim_time,
            || {
                if hw_ok {
                    Some(hw_val)
                } else {
                    None
                }
            },
        );
        let snap = engine.snapshot();
        let check_key = if step == 0 { &prev_key } else { &key_before };
        if step == 0 || snap.key != key_before {
            check_snapshot_properties(&snap, &out, check_key, &mut seen, failures);
            prev_key = snap.key;
        } else {
            if attacker_reproduces_output(&snap, &out) {
                failures.reproduced_output += 1;
            }
            if snap.buffer.len() != BUFFER_BYTES
                || snap.pos > snap.buffer.len()
                || !snap.buffer[..snap.pos].iter().all(|&b| b == 0)
            {
                failures.unwiped_buffer += 1;
            }
            if contains_subslice(&snap.live_bytes, &init_seed) {
                failures.prev_key_in_state += 1;
            }
            for chunk in out.chunks_exact(32) {
                let mut w = [0u8; 32];
                w.copy_from_slice(chunk);
                if seen.len() < MAX_SEEN_WINDOWS && !seen.insert(w) {
                    failures.repeated_window += 1;
                }
            }
        }
    }

    let before_short_hw = engine.reseeds();
    let key_before_short = engine.snapshot().key;
    engine.mix_in(&[0x5a], true, sim_time);
    let snap_after_short = engine.snapshot();
    if engine.reseeds() != before_short_hw
        || snap_after_short.key == key_before_short
        || contains_subslice(&snap_after_short.live_bytes, &key_before_short)
        || snap_after_short.pos != BUFFER_BYTES
        || !snap_after_short.buffer.iter().all(|&b| b == 0)
    {
        failures.reseed_rule += 1;
    }

    let before_mix = engine.reseeds();
    let mix_seed = rng.next_seed();
    let key_before_mix = engine.snapshot().key;
    engine.mix_in(&mix_seed, true, sim_time);
    let snap_after_mix = engine.snapshot();
    if engine.reseeds() != before_mix + 1
        || snap_after_mix.key == key_before_mix
        || contains_subslice(&snap_after_mix.live_bytes, &key_before_mix)
        || snap_after_mix.buffer.len() != BUFFER_BYTES
        || snap_after_mix.pos != BUFFER_BYTES
        || !snap_after_mix.buffer.iter().all(|&b| b == 0)
    {
        failures.reseed_rule += 1;
    }

    let mut small = [0u8; 32];
    engine.fill_bytes(&mut small, sim_time, || Some(rng.next_seed()));
    let before_time_fail = engine.reseeds();
    sim_time = sim_time.saturating_add(RESEED_AFTER_SECS);
    engine.fill_bytes(&mut small, sim_time, || None);
    if engine.reseeds() != before_time_fail {
        failures.reseed_rule += 1;
    }

    let before_time_ok = engine.reseeds();
    sim_time = sim_time.saturating_add(RESEED_AFTER_SECS);
    let pre_reseed_buf = engine.snapshot().buffer;
    let hw_time = rng.next_seed();
    engine.fill_bytes(&mut small, sim_time, || Some(hw_time));
    if engine.reseeds() != before_time_ok + 1
        || (!pre_reseed_buf.is_empty() && contains_subslice(&pre_reseed_buf, &small))
    {
        failures.reseed_rule += 1;
    }

    let before_bytes_fail = engine.reseeds();
    let mut chunk = vec![0u8; BYTE_RESEED_CHUNK];
    let chunks_needed = (RESEED_AFTER_BYTES as usize / BYTE_RESEED_CHUNK) + 1;
    for _ in 0..chunks_needed {
        engine.fill_bytes(&mut chunk, sim_time, || None);
    }
    if engine.reseeds() != before_bytes_fail {
        failures.reseed_rule += 1;
    }

    let before_bytes_ok = engine.reseeds();
    for _ in 0..chunks_needed {
        let hw_b = rng.next_seed();
        engine.fill_bytes(&mut chunk, sim_time, || Some(hw_b));
    }
    if engine.reseeds() < before_bytes_ok + 1 {
        failures.reseed_rule += 1;
    }
}

fn verify_chacha20(first_seed: u64) {
    let actual = chacha20_block(&RFC8439_KEY, 1, &RFC8439_NONCE);
    assert_eq!(actual, RFC8439_EXPECTED, "RFC 8439 2.3.2 vector mismatch");

    let mut rng = DetRng::new(first_seed ^ 0x4368_6143_6861_3230);
    let zero_nonce = [0u8; 12];
    for case in 0..DIFF_CHACHA_CASES {
        let key = rng.next_seed();
        let counter = if case < 32 {
            case as u32
        } else {
            (rng.next_u64() as u32) & 0x00FF_FFFF
        };
        let ours = chacha20_block(&key, counter, &zero_nonce);
        let mut ref_rng = ChaCha20Rng::from_seed(key);
        ref_rng.set_stream(0);
        ref_rng.set_word_pos(u128::from(counter) * 16);
        let mut reference = [0u8; 64];
        ref_rng.fill_bytes(&mut reference);
        assert_eq!(
            ours, reference,
            "ChaCha20 differential mismatch at case={case} counter={counter}"
        );
    }
}

fn load_regressions() -> Vec<u64> {
    let Ok(text) = fs::read_to_string("regressions.txt") else {
        return Vec::new();
    };
    let mut seeds = Vec::new();
    for line in text.lines() {
        let trimmed = line.trim();
        if trimmed.is_empty() {
            continue;
        }
        let seed: u64 = trimmed.parse().unwrap_or_else(|e| {
            eprintln!("randd-sim: invalid seed in regressions.txt ({trimmed}): {e}");
            process::exit(2);
        });
        seeds.push(seed);
        assert!(seeds.len() <= MAX_REGRESSION_SEEDS);
    }
    seeds
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 3 || args.len() > 4 {
        eprintln!("usage: randd-sim SEEDS STEPS [FIRST_SEED]");
        process::exit(2);
    }
    let seeds: u64 = args[1].parse().unwrap_or_else(|_| process::exit(2));
    let steps: usize = args[2].parse().unwrap_or_else(|_| process::exit(2));
    let first_seed: u64 = args
        .get(3)
        .map(|s| s.parse().unwrap_or_else(|_| process::exit(2)))
        .unwrap_or(0);
    assert!(seeds <= MAX_SEEDS);
    assert!(steps <= MAX_STEPS);

    verify_chacha20(first_seed);

    let mut all_seeds = load_regressions();
    let reg_count = all_seeds.len();
    for offset in 0..seeds {
        all_seeds.push(first_seed.wrapping_add(offset));
    }

    let mut failures = Failures::default();
    let mut failed_seeds: u64 = 0;
    for &seed in &all_seeds {
        let before = failures.total();
        run_seed(seed, steps, &mut failures);
        if failures.total() > before {
            failed_seeds += 1;
        }
    }

    println!(
        "randd-sim: seeds={} (regressions={}) steps={} failed_seeds={} reproduced_output={} unwiped_buffer={} prev_key_in_state={} repeated_window={} reseed_rule={}",
        all_seeds.len(),
        reg_count,
        steps,
        failed_seeds,
        failures.reproduced_output,
        failures.unwiped_buffer,
        failures.prev_key_in_state,
        failures.repeated_window,
        failures.reseed_rule,
    );

    if failures.total() > 0 {
        process::exit(1);
    }
}
