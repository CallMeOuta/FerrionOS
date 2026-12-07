#[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
use std::arch::asm;
use std::fs::OpenOptions;
use std::os::fd::AsRawFd;
use std::time::{Instant, SystemTime, UNIX_EPOCH};
use std::{env, hint, ptr};

mod engine;

use engine::{wipe, wipe_digest, Engine, MAX_FILL_BYTES, SEED_BYTES};
#[cfg(target_arch = "x86_64")]
use raw_cpuid::CpuId;
use redox_scheme::scheme::SchemeSync;
use redox_scheme::{CallerCtx, OpenResult, Socket};
use scheme_utils::{Blocking, FpathWriter, HandleMap};
use sha2::{Digest, Sha256};
use syscall::data::Stat;
use syscall::flag::{EventFlags, O_ACCMODE, O_CREAT, O_EXCL, O_RDONLY, O_RDWR, O_WRONLY};
use syscall::schemev2::NewFdFlags;
use syscall::{
    Error, Result, EACCES, EBADF, EEXIST, ENOENT, EPERM, MODE_CHR, MODE_FILE, PAGE_SIZE,
};

/// The inputs of the generator's key (FerrionOS). Every source is hashed into one SHA-256
/// digest, each with its name and length, so that no source alone decides the key: a source
/// that fails, or is known to an attacker, leaves the others' contribution intact.
struct Seeder {
    digest: Sha256,
    /// The sources mixed in, in order.
    sources: Vec<&'static str>,
    /// Whether one of them is a hardware or firmware generator.
    strong: bool,
}

impl Seeder {
    fn new() -> Self {
        let mut digest = Sha256::new();
        digest.input(b"FerrionOS randd seed v1");
        Seeder {
            digest,
            sources: Vec::new(),
            strong: false,
        }
    }

    fn add(&mut self, name: &'static str, strong: bool, data: &[u8]) {
        self.digest.input((name.len() as u64).to_le_bytes());
        self.digest.input(name.as_bytes());
        self.digest.input((data.len() as u64).to_le_bytes());
        self.digest.input(data);
        self.sources.push(name);
        self.strong |= strong;
    }

    fn finish(mut self) -> ([u8; SEED_BYTES], Vec<&'static str>, bool) {
        let mut seed = [0; SEED_BYTES];
        let mut hash = self.digest.result_reset();
        wipe_digest(&mut self.digest);
        seed.copy_from_slice(hash.as_slice());
        wipe(hash.as_mut_slice());
        (seed, self.sources, self.strong)
    }
}

#[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
fn read_cpu_words(read: fn() -> Option<u64>) -> Option<[u8; SEED_BYTES]> {
    let mut words = [0u64; SEED_BYTES / 8];
    let mut complete = true;
    for word in &mut words {
        match read() {
            Some(value) => *word = value,
            None => complete = false,
        }
    }
    if !complete || words.iter().all(|word| *word == words[0]) {
        return None;
    }
    let mut bytes = [0; SEED_BYTES];
    for (chunk, word) in bytes.chunks_exact_mut(8).zip(words) {
        chunk.copy_from_slice(&word.to_le_bytes());
    }
    Some(bytes)
}

/// Mixes in four 64-bit values from the CPU instruction `name`. It is left out when a value never
/// came or all four are equal: a broken generator returns one value over and over.
#[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
fn add_cpu_words(seeder: &mut Seeder, name: &'static str, read: fn() -> Option<u64>) {
    let Some(mut bytes) = read_cpu_words(read) else {
        println!("randd: {name} is present but returned no usable values; left out");
        return;
    };
    seeder.add(name, true, &bytes);
    wipe(&mut bytes);
}

/// RDRAND. A clear carry flag means no value was ready; Intel's DRNG Software Implementation
/// Guide has software retry up to 10 times and then report a failure.
#[cfg(target_arch = "x86_64")]
fn rdrand_u64() -> Option<u64> {
    for _ in 0..10 {
        let value: u64;
        let ok: u8;
        unsafe {
            asm!("rdrand {value}", "setc {ok}", value = out(reg) value, ok = out(reg_byte) ok, options(nomem, nostack));
        }
        if ok != 0 {
            return Some(value);
        }
    }
    None
}

/// RDSEED. It runs out of values more often than RDRAND; the same guide has software retry
/// with a pause between attempts.
#[cfg(target_arch = "x86_64")]
fn rdseed_u64() -> Option<u64> {
    for _ in 0..100 {
        let value: u64;
        let ok: u8;
        unsafe {
            asm!("rdseed {value}", "setc {ok}", value = out(reg) value, ok = out(reg_byte) ok, options(nomem, nostack));
        }
        if ok != 0 {
            return Some(value);
        }
        hint::spin_loop();
    }
    None
}

#[cfg(target_arch = "x86_64")]
struct CpuRng {
    has_rdseed: bool,
    has_rdrand: bool,
}

#[cfg(target_arch = "x86_64")]
impl CpuRng {
    fn detect() -> Self {
        let cpuid = CpuId::new();
        let has_rdseed = cpuid
            .get_extended_feature_info()
            .is_some_and(|info| info.has_rdseed());
        let has_rdrand = cpuid
            .get_feature_info()
            .is_some_and(|info| info.has_rdrand());
        Self {
            has_rdseed,
            has_rdrand,
        }
    }

    fn seed_initial(&self, seeder: &mut Seeder) {
        if self.has_rdseed {
            add_cpu_words(seeder, "rdseed", rdseed_u64);
        }
        if self.has_rdrand {
            add_cpu_words(seeder, "rdrand", rdrand_u64);
        }
    }

    fn read_seed(&self) -> Option<[u8; SEED_BYTES]> {
        let mut digest = Sha256::new();
        digest.input(b"FerrionOS randd cpu-reseed v1");
        let mut got = false;
        if self.has_rdseed {
            if let Some(mut bytes) = read_cpu_words(rdseed_u64) {
                digest.input(b"rdseed");
                digest.input(&bytes);
                wipe(&mut bytes);
                got = true;
            }
        }
        if self.has_rdrand {
            if let Some(mut bytes) = read_cpu_words(rdrand_u64) {
                digest.input(b"rdrand");
                digest.input(&bytes);
                wipe(&mut bytes);
                got = true;
            }
        }
        if !got {
            wipe_digest(&mut digest);
            return None;
        }
        let mut hash = digest.result_reset();
        wipe_digest(&mut digest);
        let mut seed = [0u8; SEED_BYTES];
        seed.copy_from_slice(hash.as_slice());
        wipe(hash.as_mut_slice());
        Some(seed)
    }
}

/// RNDRRS, the reseeded random number of FEAT_RNG. A set Z flag means no value was ready.
#[cfg(target_arch = "aarch64")]
fn rndrrs_u64() -> Option<u64> {
    for _ in 0..10 {
        let value: u64;
        let ok: u64;
        unsafe {
            asm!("mrs {value}, s3_3_c2_c4_1", "cset {ok}, ne", value = out(reg) value, ok = out(reg) ok, options(nomem, nostack));
        }
        if ok != 0 {
            return Some(value);
        }
    }
    None
}

#[cfg(target_arch = "aarch64")]
struct CpuRng {
    has_rndrrs: bool,
}

#[cfg(target_arch = "aarch64")]
impl CpuRng {
    fn detect() -> Self {
        let has_rndrrs = std::fs::read_to_string("/scheme/sys/cpu")
            .ok()
            .and_then(|cpu| {
                cpu.lines()
                    .find_map(|s| s.strip_prefix("Features:"))
                    .and_then(|s| s.split(' ').find(|f| *f == "rand"))
                    .map(|_| true)
            })
            .unwrap_or(false);
        Self { has_rndrrs }
    }

    fn seed_initial(&self, seeder: &mut Seeder) {
        if self.has_rndrrs {
            add_cpu_words(seeder, "rndrrs", rndrrs_u64);
        }
    }

    fn read_seed(&self) -> Option<[u8; SEED_BYTES]> {
        if self.has_rndrrs {
            read_cpu_words(rndrrs_u64)
        } else {
            None
        }
    }
}

#[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
struct CpuRng;

#[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
impl CpuRng {
    fn detect() -> Self {
        Self
    }

    fn seed_initial(&self, _seeder: &mut Seeder) {}

    fn read_seed(&self) -> Option<[u8; SEED_BYTES]> {
        None
    }
}

/// The seed the UEFI bootloader read from the firmware's EFI_RNG_PROTOCOL (FerrionOS). The
/// bootloader leaves it in a reserved page of physical memory and passes the page's address and
/// the seed's size as RNG_SEED_ADDR and RNG_SEED_SIZE, which init hands to randd alone; the
/// bytes themselves are in no environment. randd copies them once and overwrites the page with
/// zeros, so nothing that maps physical memory later finds them.
fn firmware_seed() -> Option<[u8; SEED_BYTES]> {
    let hex = |name: &str| {
        env::var(name)
            .ok()
            .and_then(|value| usize::from_str_radix(&value, 16).ok())
    };
    let (addr, size) = (hex("RNG_SEED_ADDR")?, hex("RNG_SEED_SIZE")?);
    if addr == 0 || addr % PAGE_SIZE != 0 || size != SEED_BYTES {
        println!("randd: ignoring a firmware seed of {size} bytes at {addr:#x}");
        return None;
    }
    let file = match OpenOptions::new()
        .read(true)
        .write(true)
        .open("/scheme/memory/physical")
    {
        Ok(file) => file,
        Err(err) => {
            println!("randd: cannot open physical memory for the firmware seed: {err}");
            return None;
        }
    };
    unsafe {
        let page = match libredox::call::mmap(libredox::call::MmapArgs {
            addr: ptr::null_mut(),
            length: PAGE_SIZE,
            prot: libredox::flag::PROT_READ | libredox::flag::PROT_WRITE,
            flags: libredox::flag::MAP_SHARED,
            fd: file.as_raw_fd() as usize,
            offset: addr as u64,
        }) {
            Ok(page) => page as *mut u8,
            Err(err) => {
                println!("randd: cannot map the firmware seed: {err}");
                return None;
            }
        };
        let bytes = std::slice::from_raw_parts_mut(page, size);
        let mut seed = [0; SEED_BYTES];
        seed.copy_from_slice(bytes);
        wipe(bytes);
        let _ = libredox::call::munmap(page.cast(), PAGE_SIZE);
        Some(seed)
    }
}

/// A cycle or tick counter for timing jitter.
#[cfg(target_arch = "x86_64")]
fn counter() -> u64 {
    let (low, high): (u32, u32);
    unsafe { asm!("rdtsc", out("eax") low, out("edx") high, options(nomem, nostack)) };
    (u64::from(high) << 32) | u64::from(low)
}

#[cfg(target_arch = "aarch64")]
fn counter() -> u64 {
    let value: u64;
    unsafe { asm!("mrs {}, cntvct_el0", out(reg) value, options(nomem, nostack)) };
    value
}

#[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
fn counter() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |time| time.as_nanos() as u64)
}

/// Timing jitter: how long a memory-bound loop takes, measured many times, plus the counter and
/// the clock at the start. It differs between boots and machines but is no generator: alone it
/// does not make the output secure, so it never counts as a hardware or firmware source.
fn jitter() -> Vec<u8> {
    const ROUNDS: usize = 4096;
    let mut samples = Vec::with_capacity((ROUNDS + 2) * 8);
    samples.extend_from_slice(&counter().to_le_bytes());
    let clock = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |time| time.as_nanos() as u64);
    samples.extend_from_slice(&clock.to_le_bytes());
    let mut memory = vec![0u8; 64 * 1024];
    let mut index = 0usize;
    for round in 0..ROUNDS {
        let before = counter();
        for step in 0..64 {
            index = (index.wrapping_mul(31) + step + usize::from(memory[index])) % memory.len();
            memory[index] = memory[index].wrapping_add(round as u8);
        }
        hint::black_box(&memory);
        let delta = counter().wrapping_sub(before);
        // The time taken steers the next round's memory accesses.
        index = (index + delta as usize) % memory.len();
        samples.extend_from_slice(&delta.to_le_bytes());
    }
    samples
}

/// Builds the generator's key from every source this machine has, and logs which. Without a
/// hardware or firmware source the key rests on timing jitter alone, which is logged loudly.
fn create_seed(cpu_rng: &CpuRng) -> ([u8; SEED_BYTES], Vec<&'static str>, bool) {
    let mut seeder = Seeder::new();
    cpu_rng.seed_initial(&mut seeder);
    if let Some(mut seed) = firmware_seed() {
        seeder.add("firmware", true, &seed);
        wipe(&mut seed);
    }
    let mut samples = jitter();
    seeder.add("jitter", false, &samples);
    wipe(&mut samples);
    let (seed, sources, strong) = seeder.finish();
    if strong {
        println!(
            "randd: seeded from a hardware or firmware source: {}",
            sources.join(", ")
        );
    } else {
        println!(
            "randd: NOT SEEDED from a hardware or firmware source, only from {}. Random numbers on this platform are NOT SECURE until a hardware source writes to /scheme/rand/hardware",
            sources.join(", ")
        );
    }
    (seed, sources, strong)
}

/// Contains information about an open file
struct OpenFileInfo {
    o_flags: usize,
}

impl OpenFileInfo {
    fn o_flag_set(&self, f: usize) -> bool {
        (f & self.o_flags) == f
    }
}

enum Handle {
    File(OpenFileInfo),
    /// `/scheme/rand/hardware`: root writes the output of a hardware generator here, such as a
    /// TPM's (FerrionOS).
    Hardware,
    /// `/scheme/rand/status`: which sources the key came from (FerrionOS).
    Status,
    SchemeRoot,
}

impl Handle {
    fn as_file(&self) -> Option<&OpenFileInfo> {
        match self {
            Self::File(info) => Some(info),
            _ => None,
        }
    }
}

struct RandScheme {
    engine: Engine,
    cpu_rng: CpuRng,
    started: Instant,
    handles: HandleMap<Handle>,
    sources: Vec<&'static str>,
    seeded: bool,
    writes: u64,
}

impl RandScheme {
    fn new() -> RandScheme {
        let cpu_rng = CpuRng::detect();
        let (mut seed, sources, seeded) = create_seed(&cpu_rng);
        let started = Instant::now();
        let engine = Engine::new(seed, 0);
        wipe(&mut seed);
        RandScheme {
            engine,
            cpu_rng,
            started,
            handles: HandleMap::new(),
            sources,
            seeded,
            writes: 0,
        }
    }

    fn status(&self) -> String {
        format!(
            "seeded: {}\nsources: {}\nwrites: {}\nreseeds: {}\n",
            if self.seeded { "yes" } else { "no" },
            self.sources.join(" "),
            self.writes,
            self.engine.reseeds()
        )
    }

    fn mix_in(&mut self, buf: &[u8], hardware: bool) {
        let now = self.started.elapsed().as_secs();
        self.engine.mix_in(buf, hardware, now);
    }

    /// Gets the open file info for a file descriptor if it is open - error otherwise.
    fn get_fd(&self, fd: usize) -> Result<&OpenFileInfo> {
        // Check we've got a valid file descriptor
        let handle = self.handles.get(fd)?;
        handle.as_file().ok_or(Error::new(EBADF))
    }
    /// Checks to see if the op (MODE_READ, MODE_WRITE) can be performed on the open file
    /// descriptor - Will return the open file info if successful, and error if the file
    /// descriptor is invalid, or the permission is denied.
    fn can_perform_op_on_fd(&self, fd: usize, f: usize) -> Result<()> {
        if !self.get_fd(fd)?.o_flag_set(f) {
            return Err(Error::new(EPERM));
        }
        Ok(())
    }

    fn open_inner(&mut self, path: &str, flags: usize, ctx: &CallerCtx) -> Result<OpenResult> {
        if flags & (O_CREAT | O_EXCL) == O_CREAT | O_EXCL {
            return Err(Error::new(EEXIST));
        }

        // We are only allowing
        // reads/writes from /scheme/rand/ and /scheme/rand/urandom - the root directory on its own is passed as an empty slice
        // FerrionOS adds /scheme/rand/status, read-only, and /scheme/rand/hardware, write-only
        // and for root alone. An open without an access mode is relibc's O_STAT or O_PATH lookup.
        let access = flags & O_ACCMODE;
        let handle = match path.trim_matches('/') {
            "" | "urandom" => None,
            "status" if access == O_RDONLY || access == 0 => Some(Handle::Status),
            "hardware" if access == O_WRONLY || access == 0 => Some(Handle::Hardware),
            "status" | "hardware" => return Err(Error::new(EACCES)),
            _ => return Err(Error::new(ENOENT)),
        };
        if let Some(handle) = handle {
            if matches!(handle, Handle::Hardware) && ctx.uid != 0 {
                return Err(Error::new(EPERM));
            }
            // The status text is a file read from the offset the kernel keeps.
            let flags = match handle {
                Handle::Status => NewFdFlags::POSITIONED,
                _ => NewFdFlags::empty(),
            };
            return Ok(OpenResult::ThisScheme {
                number: self.handles.insert(handle),
                flags,
            });
        }

        let open_file_info = OpenFileInfo { o_flags: flags };

        if (open_file_info.o_flag_set(O_WRONLY) || open_file_info.o_flag_set(O_RDWR))
            && ctx.uid != 0
        {
            return Err(Error::new(EPERM));
        }

        let id = self.handles.insert(Handle::File(open_file_info));

        Ok(OpenResult::ThisScheme {
            number: id,
            flags: NewFdFlags::empty(),
        })
    }
}

impl SchemeSync for RandScheme {
    fn scheme_root(&mut self) -> Result<usize> {
        Ok(self.handles.insert(Handle::SchemeRoot))
    }

    fn openat(
        &mut self,
        dirfd: usize,
        path: &str,
        flags: usize,
        _fcntl_flags: u32,
        ctx: &CallerCtx,
    ) -> Result<OpenResult> {
        if !matches!(self.handles.get(dirfd)?, Handle::SchemeRoot) {
            return Err(Error::new(EACCES));
        }

        self.open_inner(path, flags, ctx)
    }

    /* Resource operations */
    fn read(
        &mut self,
        id: usize,
        buf: &mut [u8],
        offset: u64,
        _fcntl_flags: u32,
        _ctx: &CallerCtx,
    ) -> Result<usize> {
        if let Handle::Status = self.handles.get(id)? {
            let status = self.status();
            let start = usize::try_from(offset)
                .unwrap_or(usize::MAX)
                .min(status.len());
            let count = buf.len().min(status.len() - start);
            buf[..count].copy_from_slice(&status.as_bytes()[start..start + count]);
            return Ok(count);
        }

        self.can_perform_op_on_fd(id, O_RDONLY)?;

        let now = self.started.elapsed().as_secs();
        for chunk in buf.chunks_mut(MAX_FILL_BYTES) {
            self.engine
                .fill_bytes(chunk, now, || self.cpu_rng.read_seed());
        }

        Ok(buf.len())
    }

    fn write(
        &mut self,
        id: usize,
        buf: &[u8],
        _offset: u64,
        _fcntl_flags: u32,
        _ctx: &CallerCtx,
    ) -> Result<usize> {
        if let Handle::Hardware = self.handles.get(id)? {
            self.mix_in(buf, true);
            if !self.sources.contains(&"hardware") {
                self.sources.push("hardware");
            }
            if !self.seeded && buf.len() >= SEED_BYTES {
                self.seeded = true;
                println!(
                    "randd: seeded from a hardware or firmware source: {}",
                    self.sources.join(", ")
                );
            }
            return Ok(buf.len());
        }

        self.can_perform_op_on_fd(id, O_WRONLY)?;

        self.mix_in(buf, false);
        self.writes += 1;
        Ok(buf.len())
    }

    fn fcntl(&mut self, _id: usize, _cmd: usize, _arg: usize, _ctx: &CallerCtx) -> Result<usize> {
        // Just ignore this.
        Ok(0)
    }

    fn fevent(&mut self, _id: usize, _flags: EventFlags, _ctx: &CallerCtx) -> Result<EventFlags> {
        Ok(EventFlags::EVENT_READ)
    }
    fn fpath(&mut self, _file: usize, buf: &mut [u8], _ctx: &CallerCtx) -> Result<usize> {
        FpathWriter::with(buf, "rand", |_| Ok(()))
    }

    fn fstat(&mut self, file: usize, stat: &mut Stat, _ctx: &CallerCtx) -> Result<()> {
        stat.st_mode = match self.handles.get(file)? {
            Handle::Status => {
                stat.st_size = self.status().len() as u64;
                0o444 | MODE_FILE
            }
            Handle::Hardware => 0o200 | MODE_CHR,
            _ => 0o644 | MODE_CHR,
        };
        stat.st_uid = 0;
        stat.st_gid = 0;

        Ok(())
    }

    fn on_close(&mut self, file: usize) {
        // just remove the file descriptor from the open descriptors
        self.handles.remove(file);
    }
}

fn daemon(daemon: daemon::SchemeDaemon) -> ! {
    let socket = Socket::create().expect("randd: failed to create rand scheme");

    let mut scheme = RandScheme::new();
    let handler = Blocking::new(Box::new(socket), 16);

    let _ = daemon.ready_sync_scheme(handler.socket(), &mut scheme);

    libredox::call::setrens(0, 0).expect("randd: failed to enter null namespace");

    handler
        .process_requests_blocking(scheme)
        .expect("randd: failed to process events from zero scheme");
}

fn main() {
    daemon::SchemeDaemon::new(daemon);
}
