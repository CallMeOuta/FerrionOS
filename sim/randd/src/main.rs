use std::collections::HashSet;
use std::env;
use std::fs;
use std::process;

use rand_chacha::ChaCha20Rng;
use rand_core::{RngCore, SeedableRng};

#[path = "../../../components/base/randd/src/engine.rs"]
mod engine;

use engine::{
    Engine, StateSnapshot, BUFFER_BYTES, RESEED_AFTER_BYTES, RESEED_AFTER_SECS, SEED_BYTES,
};

const MAX_SEEDS: u64 = 100_000;
const MAX_STEPS: usize = 100_000;
const MAX_SEARCH_WORDS: u128 = 4096;
const MAX_FORWARD_BYTES: usize = 1024;
const MAX_SEEN_WINDOWS: usize = 2_000_000;
const MAX_REGRESSION_SEEDS: usize = 1024;
const BYTE_RESEED_CHUNK: usize = 65_536;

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
        if let (Some(stream), Some(word_pos)) = (snap.stream, snap.word_pos) {
            let start_word = word_pos.saturating_sub(MAX_SEARCH_WORDS);
            let word_count = (word_pos - start_word) as usize;
            let mut search_buf = vec![0u8; (word_count + 16) * 4];
            let mut rng = ChaCha20Rng::from_seed(*key);
            rng.set_stream(stream);
            rng.set_word_pos(start_word);
            rng.fill_bytes(&mut search_buf);
            if contains_subslice(&search_buf, out) {
                return true;
            }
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
        let handle_id = (rng.next_u64() % 16) + 1;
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
        engine.fill_bytes(handle_id, &mut out, sim_time, || {
            if hw_ok {
                Some(hw_val)
            } else {
                None
            }
        });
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
    engine.fill_bytes(1, &mut small, sim_time, || Some(rng.next_seed()));
    let before_time_fail = engine.reseeds();
    sim_time = sim_time.saturating_add(RESEED_AFTER_SECS);
    engine.fill_bytes(1, &mut small, sim_time, || None);
    if engine.reseeds() != before_time_fail {
        failures.reseed_rule += 1;
    }

    let before_time_ok = engine.reseeds();
    sim_time = sim_time.saturating_add(RESEED_AFTER_SECS);
    let pre_reseed_buf = engine.snapshot().buffer;
    let hw_time = rng.next_seed();
    engine.fill_bytes(1, &mut small, sim_time, || Some(hw_time));
    if engine.reseeds() != before_time_ok + 1
        || (!pre_reseed_buf.is_empty() && contains_subslice(&pre_reseed_buf, &small))
    {
        failures.reseed_rule += 1;
    }

    let before_bytes_fail = engine.reseeds();
    let mut chunk = vec![0u8; BYTE_RESEED_CHUNK];
    let chunks_needed = (RESEED_AFTER_BYTES as usize / BYTE_RESEED_CHUNK) + 1;
    for _ in 0..chunks_needed {
        engine.fill_bytes(2, &mut chunk, sim_time, || None);
    }
    if engine.reseeds() != before_bytes_fail {
        failures.reseed_rule += 1;
    }

    let before_bytes_ok = engine.reseeds();
    for _ in 0..chunks_needed {
        let hw_b = rng.next_seed();
        engine.fill_bytes(2, &mut chunk, sim_time, || Some(hw_b));
    }
    if engine.reseeds() < before_bytes_ok + 1 {
        failures.reseed_rule += 1;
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
