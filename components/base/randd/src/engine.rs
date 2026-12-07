use core::ptr;
use core::sync::atomic;

use rand_chacha::ChaCha20Rng;
use rand_core::{RngCore, SeedableRng};
use sha2::{Digest, Sha256};

pub const SEED_BYTES: usize = 32;
pub const BUFFER_BYTES: usize = 768;
pub const RESEED_AFTER_BYTES: u64 = 1024 * 1024;
pub const RESEED_AFTER_SECS: u64 = 60;

pub fn wipe(buf: &mut [u8]) {
    for byte in buf.iter_mut() {
        unsafe { ptr::write_volatile(byte, 0) };
    }
    atomic::compiler_fence(atomic::Ordering::SeqCst);
}

#[allow(dead_code)]
pub struct StateSnapshot {
    pub live_bytes: Vec<u8>,
    pub key: [u8; SEED_BYTES],
    pub buffer: Vec<u8>,
    pub pos: usize,
    pub stream: Option<u64>,
    pub word_pos: Option<u128>,
}

pub struct Engine {
    prng: ChaCha20Rng,
    last_stream: u64,
    has_read: bool,
}

impl Engine {
    pub fn new(seed: [u8; SEED_BYTES], _now_secs: u64) -> Self {
        Self {
            prng: ChaCha20Rng::from_seed(seed),
            last_stream: 0,
            has_read: false,
        }
    }

    pub fn fill_bytes<F>(&mut self, handle_id: u64, dst: &mut [u8], _now_secs: u64, _hw_source: F)
    where
        F: FnMut() -> Option<[u8; SEED_BYTES]>,
    {
        self.last_stream = handle_id;
        self.prng.set_stream(handle_id);
        self.prng.fill_bytes(dst);
        if !dst.is_empty() {
            self.has_read = true;
        }
    }

    pub fn mix_in(&mut self, buf: &[u8], _hardware: bool, _now_secs: u64) {
        let mut rng_buf: [u8; SEED_BYTES] = [0; SEED_BYTES];
        self.prng.fill_bytes(&mut rng_buf);
        let mut digest = Sha256::new();
        digest.input(&rng_buf);
        digest.input(buf);
        let mut hash = digest.result();
        let mut seed = [0; SEED_BYTES];
        seed.copy_from_slice(hash.as_slice());
        self.prng = ChaCha20Rng::from_seed(seed);
        self.last_stream = 0;
        self.has_read = false;
        wipe(&mut rng_buf);
        wipe(&mut seed);
        wipe(hash.as_mut_slice());
    }

    #[allow(dead_code)]
    pub fn reseeds(&self) -> u64 {
        0
    }

    #[allow(dead_code)]
    pub fn snapshot(&self) -> StateSnapshot {
        let raw = unsafe {
            core::slice::from_raw_parts(
                (&self.prng as *const ChaCha20Rng).cast::<u8>(),
                core::mem::size_of::<ChaCha20Rng>(),
            )
        };
        let mut key = [0u8; SEED_BYTES];
        let magic = b"expand 32-byte k";
        if let Some(pos) = raw.windows(magic.len()).position(|w| w == magic) {
            let start = pos + magic.len();
            if start + SEED_BYTES <= raw.len() {
                key.copy_from_slice(&raw[start..start + SEED_BYTES]);
            }
        }
        StateSnapshot {
            live_bytes: raw.to_vec(),
            key,
            buffer: Vec::new(),
            pos: 0,
            stream: Some(self.last_stream),
            word_pos: if self.has_read {
                Some(self.prng.get_word_pos())
            } else {
                None
            },
        }
    }
}
