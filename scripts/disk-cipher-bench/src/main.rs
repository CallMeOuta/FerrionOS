use aes::cipher::KeyInit;
use aes::{Aes128, Aes256};
use aes_gcm::aead::AeadInPlace;
use aes_gcm::{Aes256Gcm, Nonce};
use chacha20poly1305::{XChaCha20Poly1305, XNonce};
use std::env;
use std::hint::black_box;
use std::process;
use std::time::Instant;
use xts_mode::{get_tweak_default, Xts128};

const BLOCK_BYTES: usize = 4096;
const MIN_WARMUP_BLOCKS: usize = 64;
const MAX_WARMUP_BLOCKS: usize = 4096;
const WARMUP_TARGET_NS: u128 = 100_000_000;
const TARGET_SAMPLE_NS: u128 = 500_000_000;
const MIN_SAMPLE_BLOCKS: usize = 256;
const MAX_SAMPLE_BLOCKS: usize = 262_144;
const DEFAULT_RUNS: usize = 5;
const MIN_RUNS: usize = 5;
const MAX_RUNS: usize = 25;
const OPEN_RING_BLOCKS: usize = 8;

struct RowStats {
    name: &'static str,
    op: &'static str,
    blocks: usize,
    median_ns_per_block: f64,
    min_ns_per_block: f64,
    max_ns_per_block: f64,
}

fn fill_pattern(buf: &mut [u8], seed: u8) {
    for (idx, byte) in buf.iter_mut().enumerate() {
        *byte = seed.wrapping_add((idx as u8).wrapping_mul(31));
    }
}

fn gcm_nonce(counter: u64) -> [u8; 12] {
    let mut out = [0u8; 12];
    out[4..12].copy_from_slice(&counter.to_le_bytes());
    out
}

fn xchacha_nonce(counter: u64) -> [u8; 24] {
    let mut out = [0u8; 24];
    out[16..24].copy_from_slice(&counter.to_le_bytes());
    out
}

fn print_header(runs: usize) {
    println!("label: host context for the cipher choice, not a scored row (ADR 0060)");
    println!(
        "cfgs: aes_force_soft={} polyval_force_soft={} chacha20_force_soft={}",
        cfg!(aes_force_soft),
        cfg!(polyval_force_soft),
        cfg!(chacha20_force_soft)
    );
    #[cfg(any(target_arch = "x86", target_arch = "x86_64"))]
    {
        println!(
            "cpu_features: aes={} pclmulqdq={} avx2={}",
            std::arch::is_x86_feature_detected!("aes"),
            std::arch::is_x86_feature_detected!("pclmulqdq"),
            std::arch::is_x86_feature_detected!("avx2")
        );
    }
    #[cfg(not(any(target_arch = "x86", target_arch = "x86_64")))]
    {
        println!("cpu_features: non-x86");
    }
    println!(
        "params: block_bytes={} runs={} target_sample_ms={}",
        BLOCK_BYTES,
        runs,
        TARGET_SAMPLE_NS / 1_000_000
    );
}

fn calibrate_blocks<F: FnMut(u64)>(mut step: F) -> usize {
    let start = Instant::now();
    let mut done: usize = 0;
    while done < MAX_WARMUP_BLOCKS {
        step(done as u64);
        done += 1;
        if done >= MIN_WARMUP_BLOCKS
            && done % 64 == 0
            && start.elapsed().as_nanos() >= WARMUP_TARGET_NS
        {
            break;
        }
    }
    let elapsed_ns = start.elapsed().as_nanos().max(1);
    let est = (done as u128)
        .saturating_mul(TARGET_SAMPLE_NS)
        .checked_div(elapsed_ns)
        .unwrap_or(MIN_SAMPLE_BLOCKS as u128);
    let clamped = est.clamp(MIN_SAMPLE_BLOCKS as u128, MAX_SAMPLE_BLOCKS as u128);
    clamped as usize
}

fn measure_row<F: FnMut(u64)>(
    name: &'static str,
    op: &'static str,
    runs: usize,
    mut step: F,
) -> RowStats {
    assert!((MIN_RUNS..=MAX_RUNS).contains(&runs));
    let blocks = calibrate_blocks(&mut step);
    let mut samples = [0.0f64; MAX_RUNS];
    let mut counter: u64 = 1_000_000;
    for slot in samples.iter_mut().take(runs) {
        let start = Instant::now();
        for _ in 0..blocks {
            step(counter);
            counter = counter.wrapping_add(1);
        }
        let elapsed_ns = start.elapsed().as_nanos() as f64;
        *slot = elapsed_ns / (blocks as f64);
    }
    let slice = &mut samples[..runs];
    slice.sort_by(|a, b| a.total_cmp(b));
    let median = slice[runs / 2];
    RowStats {
        name,
        op,
        blocks,
        median_ns_per_block: median,
        min_ns_per_block: slice[0],
        max_ns_per_block: slice[runs - 1],
    }
}

fn print_row(row: &RowStats) {
    let bytes_per_sec = (BLOCK_BYTES as f64) * 1_000_000_000.0 / row.median_ns_per_block;
    let mb_s = bytes_per_sec / 1_000_000.0;
    let mib_s = bytes_per_sec / (1024.0 * 1024.0);
    let spread_pct = if row.median_ns_per_block > 0.0 {
        (row.max_ns_per_block - row.min_ns_per_block) * 100.0 / row.median_ns_per_block
    } else {
        0.0
    };
    println!(
        "{:<18} {:<5} blocks={:<6} ns_per_4k={:>9.1} MB_s={:>8.1} MiB_s={:>8.1} spread_pct={:>5.2}",
        row.name, row.op, row.blocks, row.median_ns_per_block, mb_s, mib_s, spread_pct
    );
}

fn verify_ciphers() {
    let mut pt = [0u8; BLOCK_BYTES];
    fill_pattern(&mut pt, 0x37);

    let key32 = [0x11u8; 32];
    let xts128 = Xts128::<Aes128>::new(
        Aes128::new_from_slice(&key32[..16]).expect("aes128 k1"),
        Aes128::new_from_slice(&key32[16..]).expect("aes128 k2"),
    );
    let mut buf = pt;
    xts128.encrypt_sector(&mut buf, get_tweak_default(7));
    assert_ne!(buf, pt);
    xts128.decrypt_sector(&mut buf, get_tweak_default(7));
    assert_eq!(buf, pt);

    let key64 = [0x22u8; 64];
    let xts256 = Xts128::<Aes256>::new(
        Aes256::new_from_slice(&key64[..32]).expect("aes256 k1"),
        Aes256::new_from_slice(&key64[32..]).expect("aes256 k2"),
    );
    let mut buf = pt;
    xts256.encrypt_sector(&mut buf, get_tweak_default(7));
    assert_ne!(buf, pt);
    xts256.decrypt_sector(&mut buf, get_tweak_default(7));
    assert_eq!(buf, pt);

    let gcm = Aes256Gcm::new_from_slice(&key32).expect("aes256gcm key");
    let nonce = gcm_nonce(9);
    let aad = 9u64.to_le_bytes();
    let mut buf = pt;
    let tag = gcm
        .encrypt_in_place_detached(Nonce::from_slice(&nonce), &aad, &mut buf)
        .expect("gcm seal");
    assert_ne!(buf, pt);
    let mut bad_tag = tag;
    bad_tag[0] ^= 0x01;
    let mut bad_buf = buf;
    assert!(gcm
        .decrypt_in_place_detached(Nonce::from_slice(&nonce), &aad, &mut bad_buf, &bad_tag)
        .is_err());
    gcm.decrypt_in_place_detached(Nonce::from_slice(&nonce), &aad, &mut buf, &tag)
        .expect("gcm open");
    assert_eq!(buf, pt);

    let xchacha = XChaCha20Poly1305::new_from_slice(&key32).expect("xchacha key");
    let xnonce = xchacha_nonce(11);
    let xaad = 11u64.to_le_bytes();
    let mut buf = pt;
    let xtag = xchacha
        .encrypt_in_place_detached(XNonce::from_slice(&xnonce), &xaad, &mut buf)
        .expect("xchacha seal");
    assert_ne!(buf, pt);
    let mut bad_xtag = xtag;
    bad_xtag[0] ^= 0x01;
    let mut bad_xbuf = buf;
    assert!(xchacha
        .decrypt_in_place_detached(XNonce::from_slice(&xnonce), &xaad, &mut bad_xbuf, &bad_xtag)
        .is_err());
    xchacha
        .decrypt_in_place_detached(XNonce::from_slice(&xnonce), &xaad, &mut buf, &xtag)
        .expect("xchacha open");
    assert_eq!(buf, pt);
}

fn parse_runs() -> usize {
    let mut args = env::args().skip(1);
    let Some(first) = args.next() else {
        return DEFAULT_RUNS;
    };
    if args.next().is_some() {
        eprintln!("usage: disk-cipher-bench [runs ({MIN_RUNS}..={MAX_RUNS})]");
        process::exit(2);
    }
    match first.parse::<usize>() {
        Ok(val) if (MIN_RUNS..=MAX_RUNS).contains(&val) => val,
        _ => {
            eprintln!("runs must be an integer in {MIN_RUNS}..={MAX_RUNS}, got {first:?}");
            process::exit(2);
        }
    }
}

fn main() {
    let runs = parse_runs();
    verify_ciphers();
    print_header(runs);

    let key32 = [0x42u8; 32];
    let key64 = [0x53u8; 64];

    let xts128 = Xts128::<Aes128>::new(
        Aes128::new_from_slice(&key32[..16]).expect("aes128 k1"),
        Aes128::new_from_slice(&key32[16..]).expect("aes128 k2"),
    );
    let mut buf = [0u8; BLOCK_BYTES];
    fill_pattern(&mut buf, 0x11);
    print_row(&measure_row("aes-128-xts", "seal", runs, |ctr| {
        xts128.encrypt_sector(black_box(&mut buf), get_tweak_default(ctr as u128));
        black_box(buf[0]);
    }));
    print_row(&measure_row("aes-128-xts", "open", runs, |ctr| {
        xts128.decrypt_sector(black_box(&mut buf), get_tweak_default(ctr as u128));
        black_box(buf[0]);
    }));

    let xts256 = Xts128::<Aes256>::new(
        Aes256::new_from_slice(&key64[..32]).expect("aes256 k1"),
        Aes256::new_from_slice(&key64[32..]).expect("aes256 k2"),
    );
    fill_pattern(&mut buf, 0x22);
    print_row(&measure_row("aes-256-xts", "seal", runs, |ctr| {
        xts256.encrypt_sector(black_box(&mut buf), get_tweak_default(ctr as u128));
        black_box(buf[0]);
    }));
    print_row(&measure_row("aes-256-xts", "open", runs, |ctr| {
        xts256.decrypt_sector(black_box(&mut buf), get_tweak_default(ctr as u128));
        black_box(buf[0]);
    }));

    let gcm = Aes256Gcm::new_from_slice(&key32).expect("aes256gcm key");
    fill_pattern(&mut buf, 0x33);
    print_row(&measure_row("aes-256-gcm", "seal", runs, |ctr| {
        let nonce = gcm_nonce(ctr);
        let aad = ctr.to_le_bytes();
        let tag = gcm
            .encrypt_in_place_detached(Nonce::from_slice(&nonce), &aad, black_box(&mut buf))
            .expect("gcm seal");
        black_box(tag);
    }));
    let mut gcm_ring = [[0u8; BLOCK_BYTES]; OPEN_RING_BLOCKS];
    let mut gcm_nonces = [[0u8; 12]; OPEN_RING_BLOCKS];
    let mut gcm_aads = [[0u8; 8]; OPEN_RING_BLOCKS];
    let mut gcm_tags = [aes_gcm::Tag::default(); OPEN_RING_BLOCKS];
    for idx in 0..OPEN_RING_BLOCKS {
        fill_pattern(&mut gcm_ring[idx], 0x34u8.wrapping_add(idx as u8));
        gcm_nonces[idx] = gcm_nonce(77 + idx as u64);
        gcm_aads[idx] = (77 + idx as u64).to_le_bytes();
        gcm_tags[idx] = gcm
            .encrypt_in_place_detached(
                Nonce::from_slice(&gcm_nonces[idx]),
                &gcm_aads[idx],
                &mut gcm_ring[idx],
            )
            .expect("gcm prep");
    }
    let mut gcm_work = [0u8; BLOCK_BYTES];
    print_row(&measure_row("aes-256-gcm", "open", runs, |ctr| {
        let slot = (ctr as usize) % OPEN_RING_BLOCKS;
        gcm_work.copy_from_slice(black_box(&gcm_ring[slot]));
        gcm.decrypt_in_place_detached(
            Nonce::from_slice(black_box(&gcm_nonces[slot])),
            black_box(&gcm_aads[slot]),
            black_box(&mut gcm_work),
            black_box(&gcm_tags[slot]),
        )
        .expect("gcm open");
        black_box(gcm_work[0]);
    }));

    let xchacha = XChaCha20Poly1305::new_from_slice(&key32).expect("xchacha key");
    fill_pattern(&mut buf, 0x44);
    print_row(&measure_row("xchacha20-poly1305", "seal", runs, |ctr| {
        let nonce = xchacha_nonce(ctr);
        let aad = ctr.to_le_bytes();
        let tag = xchacha
            .encrypt_in_place_detached(XNonce::from_slice(&nonce), &aad, black_box(&mut buf))
            .expect("xchacha seal");
        black_box(tag);
    }));
    let mut xch_ring = [[0u8; BLOCK_BYTES]; OPEN_RING_BLOCKS];
    let mut xch_nonces = [[0u8; 24]; OPEN_RING_BLOCKS];
    let mut xch_aads = [[0u8; 8]; OPEN_RING_BLOCKS];
    let mut xch_tags = [chacha20poly1305::Tag::default(); OPEN_RING_BLOCKS];
    for idx in 0..OPEN_RING_BLOCKS {
        fill_pattern(&mut xch_ring[idx], 0x45u8.wrapping_add(idx as u8));
        xch_nonces[idx] = xchacha_nonce(88 + idx as u64);
        xch_aads[idx] = (88 + idx as u64).to_le_bytes();
        xch_tags[idx] = xchacha
            .encrypt_in_place_detached(
                XNonce::from_slice(&xch_nonces[idx]),
                &xch_aads[idx],
                &mut xch_ring[idx],
            )
            .expect("xchacha prep");
    }
    let mut xch_work = [0u8; BLOCK_BYTES];
    print_row(&measure_row("xchacha20-poly1305", "open", runs, |ctr| {
        let slot = (ctr as usize) % OPEN_RING_BLOCKS;
        xch_work.copy_from_slice(black_box(&xch_ring[slot]));
        xchacha
            .decrypt_in_place_detached(
                XNonce::from_slice(black_box(&xch_nonces[slot])),
                black_box(&xch_aads[slot]),
                black_box(&mut xch_work),
                black_box(&xch_tags[slot]),
            )
            .expect("xchacha open");
        black_box(xch_work[0]);
    }));
}
