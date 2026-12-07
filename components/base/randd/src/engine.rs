use core::sync::atomic;
use core::{mem, ptr};

use sha2::{Digest, Sha256};

pub const SEED_BYTES: usize = 32;
pub const CHACHA_BLOCK_BYTES: usize = 64;
pub const BLOCKS_PER_REFILL: usize = 12;
pub const BUFFER_BYTES: usize = CHACHA_BLOCK_BYTES * BLOCKS_PER_REFILL;
pub const RESEED_AFTER_BYTES: u64 = 1024 * 1024;
pub const RESEED_AFTER_SECS: u64 = 60;
pub const MAX_FILL_BYTES: usize = 64 * 1024 * 1024;

const CHACHA_CONSTANTS: [u32; 4] = [0x6170_7865, 0x3320_646e, 0x7962_2d32, 0x6b20_6574];
const CHACHA_DOUBLE_ROUNDS: usize = 10;

pub fn wipe(buf: &mut [u8]) {
    for byte in buf.iter_mut() {
        unsafe { ptr::write_volatile(byte, 0) };
    }
    atomic::compiler_fence(atomic::Ordering::SeqCst);
}

fn wipe_u32(buf: &mut [u32]) {
    for word in buf.iter_mut() {
        unsafe { ptr::write_volatile(word, 0) };
    }
    atomic::compiler_fence(atomic::Ordering::SeqCst);
}

pub fn wipe_digest(digest: &mut Sha256) {
    let ptr = (digest as *mut Sha256).cast::<u8>();
    let len = mem::size_of::<Sha256>();
    for i in 0..len {
        unsafe { ptr::write_volatile(ptr.add(i), 0) };
    }
    atomic::compiler_fence(atomic::Ordering::SeqCst);
}

#[inline(always)]
fn quarter_round(state: &mut [u32; 16], a: usize, b: usize, c: usize, d: usize) {
    state[a] = state[a].wrapping_add(state[b]);
    state[d] = (state[d] ^ state[a]).rotate_left(16);
    state[c] = state[c].wrapping_add(state[d]);
    state[b] = (state[b] ^ state[c]).rotate_left(12);
    state[a] = state[a].wrapping_add(state[b]);
    state[d] = (state[d] ^ state[a]).rotate_left(8);
    state[c] = state[c].wrapping_add(state[d]);
    state[b] = (state[b] ^ state[c]).rotate_left(7);
}

pub fn chacha20_block(key: &[u8; SEED_BYTES], counter: u32, nonce: &[u8; 12]) -> [u8; 64] {
    let mut initial = [0u32; 16];
    initial[0] = CHACHA_CONSTANTS[0];
    initial[1] = CHACHA_CONSTANTS[1];
    initial[2] = CHACHA_CONSTANTS[2];
    initial[3] = CHACHA_CONSTANTS[3];
    for i in 0..8 {
        let off = i * 4;
        initial[4 + i] = u32::from_le_bytes([key[off], key[off + 1], key[off + 2], key[off + 3]]);
    }
    initial[12] = counter;
    for i in 0..3 {
        let off = i * 4;
        initial[13 + i] =
            u32::from_le_bytes([nonce[off], nonce[off + 1], nonce[off + 2], nonce[off + 3]]);
    }

    let mut working = initial;
    for _ in 0..CHACHA_DOUBLE_ROUNDS {
        quarter_round(&mut working, 0, 4, 8, 12);
        quarter_round(&mut working, 1, 5, 9, 13);
        quarter_round(&mut working, 2, 6, 10, 14);
        quarter_round(&mut working, 3, 7, 11, 15);
        quarter_round(&mut working, 0, 5, 10, 15);
        quarter_round(&mut working, 1, 6, 11, 12);
        quarter_round(&mut working, 2, 7, 8, 13);
        quarter_round(&mut working, 3, 4, 9, 14);
    }

    let mut out = [0u8; CHACHA_BLOCK_BYTES];
    for i in 0..16 {
        let word = working[i].wrapping_add(initial[i]).to_le_bytes();
        let off = i * 4;
        out[off..off + 4].copy_from_slice(&word);
    }
    wipe_u32(&mut working);
    wipe_u32(&mut initial);
    out
}

#[allow(dead_code)]
pub struct StateSnapshot {
    pub live_bytes: Vec<u8>,
    pub key: [u8; SEED_BYTES],
    pub buffer: Vec<u8>,
    pub pos: usize,
}

pub struct Engine {
    key: [u8; SEED_BYTES],
    buf: [u8; BUFFER_BYTES],
    pos: usize,
    bytes_since_reseed: u64,
    last_reseed_secs: u64,
    reseeds: u64,
}

impl Drop for Engine {
    fn drop(&mut self) {
        wipe(&mut self.key);
        wipe(&mut self.buf);
    }
}

impl Engine {
    pub fn new(seed: [u8; SEED_BYTES], now_secs: u64) -> Self {
        Self {
            key: seed,
            buf: [0u8; BUFFER_BYTES],
            pos: BUFFER_BYTES,
            bytes_since_reseed: 0,
            last_reseed_secs: now_secs,
            reseeds: 0,
        }
    }

    fn refill(&mut self) {
        assert!(self.pos <= BUFFER_BYTES);
        let nonce = [0u8; 12];
        for block_idx in 0..BLOCKS_PER_REFILL {
            let mut block = chacha20_block(&self.key, block_idx as u32, &nonce);
            let off = block_idx * CHACHA_BLOCK_BYTES;
            self.buf[off..off + CHACHA_BLOCK_BYTES].copy_from_slice(&block);
            wipe(&mut block);
        }
        let mut new_key = [0u8; SEED_BYTES];
        new_key.copy_from_slice(&self.buf[..SEED_BYTES]);
        assert!(new_key != self.key);
        wipe(&mut self.key);
        self.key.copy_from_slice(&new_key);
        wipe(&mut new_key);
        wipe(&mut self.buf[..SEED_BYTES]);
        self.pos = SEED_BYTES;
        assert!(self.pos <= BUFFER_BYTES);
    }

    fn mix_key(&mut self, domain: &[u8], data: &[u8]) {
        let mut old_key = self.key;
        let mut digest = Sha256::new();
        digest.input(domain);
        digest.input((old_key.len() as u64).to_le_bytes());
        digest.input(&old_key);
        digest.input((data.len() as u64).to_le_bytes());
        digest.input(data);
        let mut hash = digest.result_reset();
        wipe_digest(&mut digest);
        wipe(&mut old_key);
        wipe(&mut self.key);
        self.key.copy_from_slice(hash.as_slice());
        wipe(hash.as_mut_slice());
        wipe(&mut self.buf);
        self.pos = BUFFER_BYTES;
        assert!(self.pos <= BUFFER_BYTES);
    }

    fn maybe_reseed<F>(&mut self, now_secs: u64, hw_source: &mut F)
    where
        F: FnMut() -> Option<[u8; SEED_BYTES]>,
    {
        let due_bytes = self.bytes_since_reseed >= RESEED_AFTER_BYTES;
        let due_time = now_secs.saturating_sub(self.last_reseed_secs) >= RESEED_AFTER_SECS;
        if !due_bytes && !due_time {
            return;
        }
        if let Some(mut hw) = hw_source() {
            self.mix_key(b"FerrionOS randd reseed v1", &hw);
            wipe(&mut hw);
            self.reseeds = self.reseeds.saturating_add(1);
        }
        self.bytes_since_reseed = 0;
        self.last_reseed_secs = now_secs;
    }

    pub fn fill_bytes<F>(&mut self, dst: &mut [u8], now_secs: u64, mut hw_source: F)
    where
        F: FnMut() -> Option<[u8; SEED_BYTES]>,
    {
        assert!(dst.len() <= MAX_FILL_BYTES);
        self.maybe_reseed(now_secs, &mut hw_source);
        let mut written = 0usize;
        while written < dst.len() {
            assert!(self.pos <= BUFFER_BYTES);
            if self.pos == BUFFER_BYTES {
                self.refill();
            }
            let avail = BUFFER_BYTES - self.pos;
            let take = avail.min(dst.len() - written);
            dst[written..written + take].copy_from_slice(&self.buf[self.pos..self.pos + take]);
            wipe(&mut self.buf[self.pos..self.pos + take]);
            self.pos += take;
            assert!(self.pos <= BUFFER_BYTES);
            written += take;
            self.bytes_since_reseed = self.bytes_since_reseed.saturating_add(take as u64);
            if self.bytes_since_reseed >= RESEED_AFTER_BYTES {
                self.maybe_reseed(now_secs, &mut hw_source);
            }
        }
    }

    pub fn mix_in(&mut self, buf: &[u8], hardware: bool, now_secs: u64) {
        let domain: &[u8] = if hardware {
            b"FerrionOS randd hw-write v1"
        } else {
            b"FerrionOS randd write v1"
        };
        self.mix_key(domain, buf);
        if hardware && buf.len() >= SEED_BYTES {
            self.reseeds = self.reseeds.saturating_add(1);
            self.bytes_since_reseed = 0;
            self.last_reseed_secs = now_secs;
        }
    }

    pub fn reseeds(&self) -> u64 {
        self.reseeds
    }

    #[allow(dead_code)]
    pub fn snapshot(&self) -> StateSnapshot {
        let mut live_bytes = Vec::with_capacity(SEED_BYTES + BUFFER_BYTES);
        live_bytes.extend_from_slice(&self.key);
        live_bytes.extend_from_slice(&self.buf);
        StateSnapshot {
            live_bytes,
            key: self.key,
            buffer: self.buf.to_vec(),
            pos: self.pos,
        }
    }
}
