use std::fmt;
use std::fs;
use std::io::{BufRead, BufReader, Write};
use std::process::{Command, ExitCode, Stdio};
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicIsize, AtomicUsize, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::Duration;

use libredox::error::Error;
use libredox::{call, errno, flag, Fd};
use syscall::CallFlags;

const VENDOR: u16 = 0x1B36;
const DEVICE: u16 = 0x0005;
const EDU_VENDOR: u16 = 0x1234;
const EDU_DEVICE: u16 = 0x11E8;
const EDU_ID_REG: usize = 0x00;
const EDU_DMA_SRC: usize = 0x80;
const EDU_DMA_DST: usize = 0x88;
const EDU_DMA_CNT: usize = 0x90;
const EDU_DMA_CMD: usize = 0x98;
const EDU_BUF_OFFSET: u64 = 0x40000;
const EDU_DMA_RUN: u64 = 1;
const EDU_DMA_DIR_TO_RAM: u64 = 1 << 1;
const EDU_DMA_POLLS: usize = 200_000;
const PAGE: usize = 4096;
const BAR0_SIZE: usize = 0x1000;
const BAR0_UNCACHEABLE: u64 = 0b01 << 59;
const DMA_LENGTH: u32 = 64;
const FILL: u32 = 0x5A5A_5A5A;
const PATTERN: u32 = 0x1234_5678;
const EDU_NONCE: u32 = 0xCAFE_BABE;
const RESULT_OK: u32 = 0;
const RESULT_REFUSED: u32 = 0xDEAD_0002;
const RESULT_BUSY: u32 = 0xFFFF_FFFE;
const MAX_RESULT_POLLS: usize = 1000;
const MAX_PCI_ENTRIES: usize = 256;
const MAX_TRIGGER_POLLS: usize = 900;
const MAX_RECLAIM_PAGES: usize = 512;
const MAX_RECLAIM_ROUNDS: usize = 4;
const TARGET_PIN_BOUND: usize = 2048;
const RACE_ROUNDS: usize = 32;
const RACE_MAPS_PER_ROUND: usize = 64;
const RELEASE_RACE_ROUNDS: usize = 96;
const RELEASE_RACE_PAGES: usize = 8;
const THREAD_CHURN_FIRST: usize = 96;
const THREAD_CHURN_SECOND: usize = 960;
const MAX_SPIN_SYNC: usize = 2_000_000;
const MAX_NODOMAIN_RETRIES: usize = 10;
const MAX_SETTLE_POLLS: usize = 16;
const SETTLE_DELTA_FRAMES: u64 = 16;
const FRAME_DRIFT_TOLERANCE: i64 = 16;
const PIN_DRIFT_TOLERANCE: i64 = 16;
const CHILD_HOLD_POLLS: usize = 600;
const CHILD_MAP_LOOP_BOUND: usize = 100_000;
const CLOSE_TRIGGER_PATH: &str = "/tmp/iommu-close.trigger";
const CLOSE_SKIP_PATH: &str = "/tmp/iommu-close.skip";
const HOLD_DIR: &str = "/etc/iommu-hold";
const DMA_VERB_ADDRESS: u64 = 1;
const DMA_VERB_RELEASE: u64 = 2;

const REG_TRIGGER: usize = 0x00;
const REG_GVA_LO: usize = 0x04;
const REG_GVA_HI: usize = 0x08;
const REG_LEN: usize = 0x0C;
const REG_RESULT: usize = 0x10;
const REG_DBELL: usize = 0x14;
const REG_ATTRS: usize = 0x18;
const REG_GPA_LO: usize = 0x1C;
const REG_GPA_HI: usize = 0x20;

extern "C" {
    fn redox_current_thread_fd_unstable_v0() -> usize;
    fn kill(pid: i32, sig: i32) -> i32;
    fn pipe(fds: *mut i32) -> i32;
}

#[derive(Clone, Copy)]
struct Address {
    segment: u16,
    bus: u8,
    device: u8,
    function: u8,
}

impl Address {
    fn parse(name: &str) -> Option<Self> {
        let mut parts = name.split("--");
        let segment = u16::from_str_radix(parts.next()?, 16).ok()?;
        let bus = u8::from_str_radix(parts.next()?, 16).ok()?;
        let (device, function) = parts.next()?.split_once('.')?;
        if parts.next().is_some() {
            return None;
        }
        Some(Self {
            segment,
            bus,
            device: u8::from_str_radix(device, 16).ok()?,
            function: function.parse().ok()?,
        })
    }

    fn config_word(self, offset: u16) -> u64 {
        u64::from(self.segment) << 28
            | u64::from(self.bus) << 20
            | u64::from(self.device & 0x1F) << 15
            | u64::from(self.function & 0x7) << 12
            | u64::from(offset & 0xFFF)
    }

    fn channel_name(self) -> String {
        format!(
            "{:04x}--{:02x}--{:02x}.{}",
            self.segment, self.bus, self.device, self.function
        )
    }

    fn handle_name(self) -> String {
        format!(
            "{:04x}-{:02x}-{:02x}.{}",
            self.segment, self.bus, self.device, self.function
        )
    }
}

impl fmt::Display for Address {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "{:04x}:{:02x}:{:02x}.{}",
            self.segment, self.bus, self.device, self.function
        )
    }
}

struct Failure(String);

impl From<Error> for Failure {
    fn from(err: Error) -> Self {
        Failure(std::io::Error::from(err).to_string())
    }
}

fn fail<T>(text: impl Into<String>) -> Result<T, Failure> {
    Err(Failure(text.into()))
}

fn open(path: &str, flags: i32) -> Result<Fd, Error> {
    Fd::open(path, flags | flag::O_CLOEXEC, 0)
}

fn notify_ready() {
    if let Some(fd) = std::env::var("INIT_NOTIFY")
        .ok()
        .and_then(|value| value.parse::<usize>().ok())
    {
        let _ = call::write(fd, &[0]);
        let _ = call::close(fd);
    }
}

fn find_pci_device(want_vendor: u16, want_device: u16) -> Result<Address, Failure> {
    let access = open("/scheme/pci/access", flag::O_RDWR)?;
    let entries = fs::read_dir("/scheme/pci").map_err(|err| Failure(err.to_string()))?;
    for entry in entries.take(MAX_PCI_ENTRIES) {
        let entry = entry.map_err(|err| Failure(err.to_string()))?;
        let name = entry.file_name();
        let Some(address) = name.to_str().and_then(Address::parse) else {
            continue;
        };
        let mut ids = [0u8; 4];
        access.call_ro(&mut ids, CallFlags::empty(), &[1, address.config_word(0)])?;
        let vendor = u16::from_le_bytes([ids[0], ids[1]]);
        let device = u16::from_le_bytes([ids[2], ids[3]]);
        if vendor == want_vendor && device == want_device {
            return Ok(address);
        }
    }
    fail(format!(
        "no PCI function {want_vendor:04x}:{want_device:04x} in /scheme/pci"
    ))
}

fn find_device() -> Result<Address, Failure> {
    find_pci_device(VENDOR, DEVICE)
}

fn channel(address: Address) -> Result<Fd, Failure> {
    if let Some(value) = std::env::var_os("PCID_CLIENT_CHANNEL") {
        let Some(raw) = value.to_str().and_then(|text| text.parse::<usize>().ok()) else {
            return fail("invalid PCID_CLIENT_CHANNEL");
        };
        let channel = Fd::new(raw);
        channel.fcntl(syscall::F_SETFD, flag::O_CLOEXEC as usize)?;
        return Ok(channel);
    }
    let channel = open(
        &format!("/scheme/pci/{}/channel", address.channel_name()),
        flag::O_RDWR,
    )?;
    enable_device(&channel)?;
    Ok(channel)
}

fn enable_device(channel: &Fd) -> Result<(), Failure> {
    const ENABLE_DEVICE: [u8; 4] = 0u32.to_le_bytes();
    const ENABLED_DEVICE: [u8; 4] = 0u32.to_le_bytes();
    const LENGTH: [u8; 8] = (ENABLED_DEVICE.len() as u64).to_le_bytes();
    const FRAME_LEN: usize = LENGTH.len() + ENABLED_DEVICE.len();

    if channel.write(&ENABLE_DEVICE)? != ENABLE_DEVICE.len() {
        return fail("short pcid EnableDevice request");
    }
    let mut frame = [0; FRAME_LEN];
    let mut filled = 0;
    for _ in 0..FRAME_LEN {
        let count = channel.read(&mut frame[filled..])?;
        if count == 0 {
            return fail("incomplete pcid EnableDevice reply");
        }
        filled += count;
        if filled == FRAME_LEN {
            break;
        }
    }
    let (length, response) = frame.split_at(LENGTH.len());
    if length != LENGTH || response != ENABLED_DEVICE {
        return fail("unexpected pcid EnableDevice reply");
    }
    Ok(())
}

fn open_pci_channel(address: Address) -> Result<Fd, Failure> {
    let channel = open(
        &format!("/scheme/pci/{}/channel", address.channel_name()),
        flag::O_RDWR,
    )?;
    enable_device(&channel)?;
    Ok(channel)
}

fn enable_bus_master(address: Address) -> Result<(), Failure> {
    let access = open("/scheme/pci/access", flag::O_RDWR)?;
    let mut cmd = [0u8; 4];
    access.call_ro(&mut cmd, CallFlags::empty(), &[1, address.config_word(4)])?;
    let val = u32::from_le_bytes(cmd) | 0x6;
    access.call_wo(
        &val.to_le_bytes(),
        CallFlags::empty(),
        &[2, address.config_word(4)],
    )?;
    Ok(())
}

struct Registers(*mut u32);

impl Registers {
    fn map(channel: &Fd) -> Result<Self, Failure> {
        let base = unsafe {
            call::mmap(call::MmapArgs {
                addr: ptr::null_mut(),
                length: BAR0_SIZE,
                prot: flag::PROT_READ | flag::PROT_WRITE,
                flags: flag::MAP_SHARED,
                fd: channel.raw(),
                offset: BAR0_UNCACHEABLE,
            })
        }?;
        Ok(Self(base as *mut u32))
    }

    fn read(&self, offset: usize) -> u32 {
        assert!(offset % 4 == 0 && offset < BAR0_SIZE);
        unsafe { ptr::read_volatile(self.0.add(offset / 4)) }
    }

    fn write(&self, offset: usize, value: u32) {
        assert!(offset % 4 == 0 && offset < BAR0_SIZE);
        unsafe { ptr::write_volatile(self.0.add(offset / 4), value) }
    }

    fn read64(&self, offset: usize) -> u64 {
        assert!(offset % 8 == 0 && offset + 8 <= BAR0_SIZE);
        let ptr = (self.0 as *const u8).wrapping_add(offset) as *const u64;
        unsafe { ptr::read_volatile(ptr) }
    }

    fn write64(&self, offset: usize, value: u64) {
        assert!(offset % 8 == 0 && offset + 8 <= BAR0_SIZE);
        let ptr = (self.0 as *mut u8).wrapping_add(offset) as *mut u64;
        unsafe { ptr::write_volatile(ptr, value) }
    }

    fn dma_write(&self, device_address: u64, readback: u64) -> u32 {
        self.write(REG_GVA_LO, device_address as u32);
        self.write(REG_GVA_HI, (device_address >> 32) as u32);
        self.write(REG_GPA_LO, readback as u32);
        self.write(REG_GPA_HI, (readback >> 32) as u32);
        self.write(REG_LEN, DMA_LENGTH);
        self.write(REG_ATTRS, 0);
        self.write(REG_DBELL, 1);
        let _ = self.read(REG_TRIGGER);
        let mut result = self.read(REG_RESULT);
        for _ in 0..MAX_RESULT_POLLS {
            if result != RESULT_BUSY {
                break;
            }
            std::hint::spin_loop();
            result = self.read(REG_RESULT);
        }
        result
    }

    fn edu_dma_transfer(&self, src: u64, dst: u64, len: u64, to_ram: bool) -> bool {
        self.write64(EDU_DMA_SRC, src);
        self.write64(EDU_DMA_DST, dst);
        self.write64(EDU_DMA_CNT, len);
        let cmd = EDU_DMA_RUN | if to_ram { EDU_DMA_DIR_TO_RAM } else { 0 };
        self.write64(EDU_DMA_CMD, cmd);
        for _ in 0..EDU_DMA_POLLS {
            if self.read64(EDU_DMA_CMD) & EDU_DMA_RUN == 0 {
                return true;
            }
            std::hint::spin_loop();
        }
        false
    }
}

struct Buffer {
    base: *mut u32,
    device_address: u64,
    physical: u64,
    pages: usize,
}

impl Buffer {
    fn fill(&self, value: u32) {
        for index in 0..(self.pages * PAGE) / 4 {
            unsafe { ptr::write_volatile(self.base.add(index), value) };
        }
    }

    fn first_words(&self) -> [u32; 2] {
        unsafe {
            [
                ptr::read_volatile(self.base),
                ptr::read_volatile(self.base.add(1)),
            ]
        }
    }

    fn untouched(&self) -> bool {
        (0..(self.pages * PAGE) / 4)
            .all(|index| unsafe { ptr::read_volatile(self.base.add(index)) } == FILL)
    }
}

fn free_frames_count() -> Result<u64, Failure> {
    let mem = open("/scheme/memory/", flag::O_RDONLY)?;
    let st = call::fstatvfs(mem.raw())?;
    Ok(st.f_bfree)
}

fn frame_drift(before: u64, after: u64) -> i64 {
    after as i64 - before as i64
}

fn wait_for_memory_settle() -> Result<usize, Failure> {
    let mut prev = free_frames_count()?;
    for poll in 1..=MAX_SETTLE_POLLS {
        thread::sleep(Duration::from_millis(500));
        let cur = free_frames_count()?;
        if cur.abs_diff(prev) <= SETTLE_DELTA_FRAMES {
            return Ok(poll);
        }
        prev = cur;
    }
    Ok(MAX_SETTLE_POLLS)
}

fn map_private_pages_raw(fd: usize, pages: usize, offset: u64) -> Result<*mut u32, Error> {
    let base = unsafe {
        call::mmap(call::MmapArgs {
            addr: ptr::null_mut(),
            length: pages * PAGE,
            prot: flag::PROT_READ | flag::PROT_WRITE,
            flags: flag::MAP_PRIVATE,
            fd,
            offset,
        })
    }?;
    Ok(base as *mut u32)
}

fn map_private_raw(fd: &Fd, offset: u64) -> Result<*mut u32, Error> {
    map_private_pages_raw(fd.raw(), 1, offset)
}

fn map_private(fd: &Fd, offset: u64) -> Result<*mut u32, Failure> {
    Ok(map_private_raw(fd, offset)?)
}

fn unmap_pages(base: *mut u32, pages: usize) {
    let _ = unsafe { call::munmap(base.cast(), pages * PAGE) };
}

fn unmap_page(base: *mut u32) {
    unmap_pages(base, 1);
}

fn translate(translation: &Fd, base: *mut u32) -> Result<u64, Failure> {
    let mut payload = (base as usize).to_ne_bytes();
    translation.call_rw(&mut payload, CallFlags::empty(), &[])?;
    Ok(usize::from_ne_bytes(payload) as u64)
}

fn old_path_buffer(translation: &Fd) -> Result<Buffer, Failure> {
    let memory = open("/scheme/memory/zeroed@wb?phys_contiguous", flag::O_RDWR)?;
    let base = map_private(&memory, 0)?;
    let physical = translate(translation, base)?;
    Ok(Buffer {
        base,
        device_address: physical,
        physical,
        pages: 1,
    })
}

fn reclaim_page_with_buf(
    translation: &Fd,
    target: u64,
    held: &mut Vec<*mut u32>,
) -> Result<Option<Buffer>, Failure> {
    held.clear();
    let memory = open("/scheme/memory/zeroed@wb?phys_contiguous", flag::O_RDWR)?;
    let mut found = None;
    for _ in 0..MAX_RECLAIM_PAGES {
        let base = map_private(&memory, 0)?;
        let physical = translate(translation, base)?;
        if physical == target {
            found = Some(Buffer {
                base,
                device_address: physical,
                physical,
                pages: 1,
            });
            break;
        }
        held.push(base);
    }
    for base in held.drain(..) {
        unmap_page(base);
    }
    Ok(found)
}

fn reclaim_page(translation: &Fd, target: u64) -> Result<Option<Buffer>, Failure> {
    let mut held: Vec<*mut u32> = Vec::with_capacity(MAX_RECLAIM_PAGES);
    reclaim_page_with_buf(translation, target, &mut held)
}

fn handle_buffer_pages(handle: &Fd, translation: &Fd, pages: usize) -> Result<Buffer, Failure> {
    let base = map_private_pages_raw(handle.raw(), pages, 0)?;
    let mut payload = (base as usize).to_ne_bytes();
    handle.call_rw(&mut payload, CallFlags::empty(), &[DMA_VERB_ADDRESS])?;
    Ok(Buffer {
        base,
        device_address: usize::from_ne_bytes(payload) as u64,
        physical: translate(translation, base)?,
        pages,
    })
}

fn handle_buffer(handle: &Fd, translation: &Fd) -> Result<Buffer, Failure> {
    handle_buffer_pages(handle, translation, 1)
}

fn release_bytes(handle_fd: usize, device_address: u64, length: u64) -> Result<(), Error> {
    let mut payload = [0u8; 16];
    payload[..8].copy_from_slice(&device_address.to_ne_bytes());
    payload[8..].copy_from_slice(&length.to_ne_bytes());
    call::call_wo(handle_fd, &payload, CallFlags::empty(), &[DMA_VERB_RELEASE])?;
    Ok(())
}

fn release(handle: &Fd, buffer: &Buffer) -> Result<(), Failure> {
    release_bytes(
        handle.raw(),
        buffer.device_address,
        (buffer.pages * PAGE) as u64,
    )?;
    Ok(())
}

fn print_status_tagged(tag: &str, address: Address) {
    match fs::read_to_string("/scheme/sys/iommu") {
        Ok(text) => {
            for line in text.lines() {
                println!("iommu-probe: {tag}: {line}");
            }
            if !text
                .lines()
                .any(|line| line.starts_with(&address.to_string()))
            {
                println!("iommu-probe: {tag} lists no domain for {address}");
            }
        }
        Err(err) => println!("iommu-probe: {tag}: unreadable: {err}"),
    }
}

fn print_status(address: Address) {
    print_status_tagged("status", address);
}

fn iommu_is_off() -> bool {
    fs::read_to_string("/scheme/sys/iommu")
        .map(|text| text.lines().any(|line| line.trim() == "translation: off"))
        .unwrap_or(true)
}

fn child_exit(handle_name: &str, hold_for_sigkill: bool) -> Result<(), Failure> {
    let translation = open("/scheme/memory/translation", flag::O_RDWR)?;
    let handle = open(&format!("/scheme/memory/dma/{handle_name}"), flag::O_RDWR)?;
    let buf = handle_buffer(&handle, &translation)?;
    buf.fill(FILL);
    let addr = buf.device_address;
    unmap_page(buf.base);
    println!("child-addr {addr:#x}");
    let _ = std::io::stdout().flush();
    std::mem::forget(handle);
    if hold_for_sigkill {
        for _ in 0..CHILD_HOLD_POLLS {
            thread::sleep(Duration::from_millis(50));
        }
    }
    Ok(())
}

fn child_map_loop(handle_name: &str) -> Result<(), Failure> {
    let handle = open(&format!("/scheme/memory/dma/{handle_name}"), flag::O_RDWR)?;
    let raw_fd = handle.raw();
    std::mem::forget(handle);
    let ready = Arc::new(AtomicBool::new(false));
    let worker_ready = Arc::clone(&ready);
    thread::spawn(move || {
        for iter in 0..CHILD_MAP_LOOP_BOUND {
            if let Ok(base) = map_private_pages_raw(raw_fd, 1, 0) {
                unmap_page(base);
            }
            if iter == 2 {
                worker_ready.store(true, Ordering::Release);
            }
        }
    });
    for _ in 0..CHILD_HOLD_POLLS {
        if ready.load(Ordering::Acquire) {
            break;
        }
        thread::sleep(Duration::from_millis(1));
    }
    println!("child-ready");
    let _ = std::io::stdout().flush();
    for _ in 0..CHILD_HOLD_POLLS {
        thread::sleep(Duration::from_millis(50));
    }
    Ok(())
}

fn run_close_after_close(
    address: Address,
    registers: &Registers,
    translation: &Fd,
) -> Result<(), Failure> {
    let mut while_open = RESULT_BUSY;
    let mut target: Option<Buffer> = None;
    let mut reclaimed = false;
    for round in 1..=MAX_RECLAIM_ROUNDS {
        let handle = open(
            &format!("/scheme/memory/dma/{}", address.handle_name()),
            flag::O_RDWR,
        )?;
        let buf = handle_buffer(&handle, translation)?;
        buf.fill(FILL);
        let addr = buf.device_address;
        unmap_page(buf.base);
        while_open = registers.dma_write(addr, addr);
        drop(handle);
        if let Some(owned) = reclaim_page(translation, addr)? {
            println!("iommu-probe: close-after-close-round: n={round} reclaimed=true");
            reclaimed = true;
            target = Some(owned);
            break;
        }
        println!("iommu-probe: close-after-close-round: n={round} reclaimed=false");
    }
    let target = match target {
        Some(owned) => owned,
        None => old_path_buffer(translation)?,
    };
    target.fill(FILL);
    let after = registers.dma_write(target.physical, target.physical);
    let words = target.first_words();
    let untouched = target.untouched();
    println!(
        "iommu-probe: close-after-close: reclaimed={reclaimed} addr={:#x} while_open={while_open:#x} after={after:#x} untouched={untouched} words={:#x} {:#x}",
        target.physical, words[0], words[1]
    );
    print_status_tagged("status-after-close", address);
    unmap_page(target.base);
    Ok(())
}

fn spawn_child_exit(address: Address, sigkill: bool) -> Result<u64, Failure> {
    let flag_arg = if sigkill {
        "--child-exit-sigkill"
    } else {
        "--child-exit"
    };
    let mut child = Command::new("/usr/bin/iommu-probe")
        .arg(flag_arg)
        .arg(address.handle_name())
        .env_remove("INIT_NOTIFY")
        .stdout(Stdio::piped())
        .spawn()
        .map_err(|err| Failure(err.to_string()))?;
    let stdout = child
        .stdout
        .take()
        .ok_or_else(|| Failure("missing child stdout".into()))?;
    let mut reader = BufReader::new(stdout);
    let mut line = String::new();
    let _ = reader.read_line(&mut line);
    if sigkill {
        let _ = child.kill();
    }
    let status = child.wait().map_err(|err| Failure(err.to_string()))?;
    if !sigkill && !status.success() {
        return fail(format!("child-exit failed: {status}"));
    }
    if let Some(hex) = line.strip_prefix("child-addr 0x") {
        return u64::from_str_radix(hex.trim(), 16).map_err(|err| Failure(err.to_string()));
    }
    fail(format!("child-exit printed no address: {}", line.trim()))
}

fn run_close_after_exit(
    address: Address,
    registers: &Registers,
    translation: &Fd,
    sigkill: bool,
    tag: &str,
) -> Result<(), Failure> {
    let mut target: Option<Buffer> = None;
    let mut reclaimed = false;
    for _ in 0..MAX_RECLAIM_ROUNDS {
        let addr = spawn_child_exit(address, sigkill)?;
        if let Some(owned) = reclaim_page(translation, addr)? {
            reclaimed = true;
            target = Some(owned);
            break;
        }
    }
    let target = match target {
        Some(owned) => owned,
        None => old_path_buffer(translation)?,
    };
    target.fill(FILL);
    let after = registers.dma_write(target.physical, target.physical);
    let words = target.first_words();
    let untouched = target.untouched();
    println!(
        "iommu-probe: {tag}: reclaimed={reclaimed} addr={:#x} after={after:#x} untouched={untouched} words={:#x} {:#x}",
        target.physical, words[0], words[1]
    );
    print_status_tagged(&format!("status-{tag}"), address);
    unmap_page(target.base);
    Ok(())
}

fn run_close_reopen(
    address: Address,
    registers: &Registers,
    translation: &Fd,
) -> Result<(), Failure> {
    let handle = open(
        &format!("/scheme/memory/dma/{}", address.handle_name()),
        flag::O_RDWR,
    )?;
    let buf = handle_buffer(&handle, translation)?;
    buf.fill(FILL);
    let result = registers.dma_write(buf.device_address, buf.physical);
    let words = buf.first_words();
    let ok = result == RESULT_OK && words == [PATTERN, PATTERN];
    let _ = release(&handle, &buf);
    unmap_page(buf.base);
    drop(handle);
    println!(
        "iommu-probe: close-reopen: ok={ok} result={result:#x} words={:#x} {:#x}",
        words[0], words[1]
    );
    Ok(())
}

fn run_second_handle(address: Address) -> Result<(), Failure> {
    let path = format!("/scheme/memory/dma/{}", address.handle_name());
    let first = open(&path, flag::O_RDWR)?;
    let busy_errno = match open(&path, flag::O_RDWR) {
        Ok(_) => 0,
        Err(err) => err.errno(),
    };
    drop(first);
    let reopen_ok = open(&path, flag::O_RDWR).is_ok();
    println!(
        "iommu-probe: close-second-handle: busy_errno={busy_errno} ebusy={} reopen_ok={reopen_ok}",
        errno::EBUSY
    );
    Ok(())
}

fn edu_roundtrip(edu: &Registers, src: &Buffer, dst: &Buffer, nonce: u32) -> bool {
    src.fill(nonce);
    dst.fill(FILL);
    if !edu.edu_dma_transfer(src.device_address, EDU_BUF_OFFSET, DMA_LENGTH as u64, false) {
        return false;
    }
    if !edu.edu_dma_transfer(EDU_BUF_OFFSET, dst.device_address, DMA_LENGTH as u64, true) {
        return false;
    }
    dst.first_words() == [nonce, nonce]
}

fn run_neighbours(
    testdev_addr: Address,
    testdev: &Registers,
    translation: &Fd,
) -> Result<(), Failure> {
    let edu_addr = find_pci_device(EDU_VENDOR, EDU_DEVICE)?;
    let _ = enable_bus_master(edu_addr);
    let edu_chan = open_pci_channel(edu_addr)?;
    let edu_regs = Registers::map(&edu_chan)?;
    let id = edu_regs.read(EDU_ID_REG);

    let src1 = old_path_buffer(translation)?;
    let dst1 = old_path_buffer(translation)?;
    let identity_ok = edu_roundtrip(&edu_regs, &src1, &dst1, EDU_NONCE);
    unmap_page(src1.base);
    unmap_page(dst1.base);

    let h_a = open(
        &format!("/scheme/memory/dma/{}", testdev_addr.handle_name()),
        flag::O_RDWR,
    )?;
    let h_b = open(
        &format!("/scheme/memory/dma/{}", edu_addr.handle_name()),
        flag::O_RDWR,
    )?;
    let src2 = handle_buffer(&h_b, translation)?;
    let dst2 = handle_buffer(&h_b, translation)?;
    drop(h_a);

    let b_ok_after_a_close = edu_roundtrip(&edu_regs, &src2, &dst2, EDU_NONCE ^ 0x1111_1111);
    let probe_buf = old_path_buffer(translation)?;
    probe_buf.fill(FILL);
    let a_after = testdev.dma_write(probe_buf.physical, probe_buf.physical);
    let a_untouched = probe_buf.untouched();
    unmap_page(probe_buf.base);
    let _ = release(&h_b, &src2);
    let _ = release(&h_b, &dst2);
    unmap_page(src2.base);
    unmap_page(dst2.base);
    drop(h_b);

    println!(
        "iommu-probe: close-neighbours: edu={edu_addr} id={id:#x} identity_ok={identity_ok} b_ok={b_ok_after_a_close} a_after={a_after:#x} a_untouched={a_untouched}"
    );
    print_status_tagged("status-neighbours", testdev_addr);
    Ok(())
}

fn spin_wait_usize(atom: &AtomicUsize, want: usize) {
    for iter in 0..MAX_SPIN_SYNC {
        if atom.load(Ordering::Acquire) == want {
            return;
        }
        if iter & 0xFFF == 0xFFF {
            thread::yield_now();
        } else {
            std::hint::spin_loop();
        }
    }
}

fn run_close_race_syscall(
    address: Address,
    registers: &Registers,
    translation: &Fd,
) -> Result<(), Failure> {
    let path = format!("/scheme/memory/dma/{}", address.handle_name());
    let fd_slot = Arc::new(AtomicIsize::new(-1));
    let start_epoch = Arc::new(AtomicUsize::new(0));
    let worker_go = Arc::new(AtomicUsize::new(0));
    let done_epoch = Arc::new(AtomicUsize::new(0));
    let stop_round = Arc::new(AtomicBool::new(false));
    let exit_worker = Arc::new(AtomicBool::new(false));
    let mapping = Arc::new(AtomicBool::new(false));
    let closing = Arc::new(AtomicBool::new(false));
    let count = Arc::new(AtomicUsize::new(0));
    let ebadf = Arc::new(AtomicUsize::new(0));
    let overlap = Arc::new(AtomicUsize::new(0));
    let inflight = Arc::new(AtomicUsize::new(0));

    let f1 = Arc::clone(&fd_slot);
    let se1 = Arc::clone(&start_epoch);
    let wg1 = Arc::clone(&worker_go);
    let de1 = Arc::clone(&done_epoch);
    let sr1 = Arc::clone(&stop_round);
    let ew1 = Arc::clone(&exit_worker);
    let m1 = Arc::clone(&mapping);
    let cl1 = Arc::clone(&closing);
    let c1 = Arc::clone(&count);
    let e1 = Arc::clone(&ebadf);
    let o1 = Arc::clone(&overlap);
    let inf1 = Arc::clone(&inflight);
    let mapper = thread::spawn(move || {
        for round in 1..=RACE_ROUNDS + 1 {
            spin_wait_usize(&se1, round);
            if ew1.load(Ordering::Acquire) {
                break;
            }
            let fd = f1.load(Ordering::Acquire) as usize;
            wg1.store(round, Ordering::Release);
            for _ in 0..RACE_MAPS_PER_ROUND {
                if sr1.load(Ordering::Acquire) {
                    break;
                }
                m1.store(true, Ordering::Release);
                let hit_before = cl1.load(Ordering::Acquire);
                let res = map_private_pages_raw(fd, 1, 0);
                let hit_after = cl1.load(Ordering::Acquire);
                m1.store(false, Ordering::Release);
                if hit_before || hit_after {
                    o1.fetch_add(1, Ordering::Relaxed);
                }
                if !hit_before && hit_after {
                    inf1.fetch_add(1, Ordering::Relaxed);
                }
                match res {
                    Ok(base) => {
                        c1.fetch_add(1, Ordering::Relaxed);
                        unmap_page(base);
                    }
                    Err(err) => {
                        if err.errno() == errno::EBADF {
                            e1.fetch_add(1, Ordering::Relaxed);
                        }
                    }
                }
            }
            de1.store(round, Ordering::Release);
        }
    });

    for round in 1..=RACE_ROUNDS {
        let handle = open(&path, flag::O_RDWR)?;
        let raw_fd = handle.raw();
        std::mem::forget(handle);
        fd_slot.store(raw_fd as isize, Ordering::Release);
        stop_round.store(false, Ordering::Release);
        start_epoch.store(round, Ordering::Release);
        spin_wait_usize(&worker_go, round);
        for _ in 0..(round & 7) {
            std::hint::spin_loop();
        }
        closing.store(true, Ordering::Release);
        if mapping.load(Ordering::Acquire) {
            overlap.fetch_add(1, Ordering::Relaxed);
            inflight.fetch_add(1, Ordering::Relaxed);
        }
        let _ = call::close(raw_fd);
        closing.store(false, Ordering::Release);
        thread::yield_now();
        stop_round.store(true, Ordering::Release);
        spin_wait_usize(&done_epoch, round);
    }
    exit_worker.store(true, Ordering::Release);
    start_epoch.store(RACE_ROUNDS + 1, Ordering::Release);
    let _ = mapper.join();

    let mapped_ok = count.load(Ordering::Relaxed);
    let ebadf_hits = ebadf.load(Ordering::Relaxed);
    let overlap_hits = overlap.load(Ordering::Relaxed);
    let inflight_hits = inflight.load(Ordering::Relaxed);

    let probe = old_path_buffer(translation)?;
    probe.fill(FILL);
    let after = registers.dma_write(probe.physical, probe.physical);
    let untouched = probe.untouched();
    unmap_page(probe.base);
    let reopen_ok = {
        let h = open(&path, flag::O_RDWR)?;
        let b = handle_buffer(&h, translation)?;
        b.fill(FILL);
        let r = registers.dma_write(b.device_address, b.physical);
        let ok = r == RESULT_OK && b.first_words() == [PATTERN, PATTERN];
        let _ = release(&h, &b);
        unmap_page(b.base);
        drop(h);
        ok
    };
    println!(
        "iommu-probe: close-race-syscall: rounds={RACE_ROUNDS} mapped_ok={mapped_ok} ebadf_hits={ebadf_hits} overlap_hits={overlap_hits} inflight={inflight_hits} after={after:#x} untouched={untouched} reopen_ok={reopen_ok}"
    );
    Ok(())
}

fn proc_addrspace_mmap(addrspace_fd: usize, target_fd: usize) -> Result<*mut u32, Error> {
    let words: [usize; 6] = [
        syscall::flag::ADDRSPACE_OP_MMAP,
        target_fd,
        0,
        0,
        PAGE,
        (flag::MAP_PRIVATE | flag::PROT_READ | flag::PROT_WRITE) as usize,
    ];
    let bytes = unsafe {
        std::slice::from_raw_parts(
            words.as_ptr() as *const u8,
            words.len() * std::mem::size_of::<usize>(),
        )
    };
    let addr = call::write(addrspace_fd, bytes)?;
    Ok(addr as *mut u32)
}

fn run_close_race_proc(
    address: Address,
    registers: &Registers,
    translation: &Fd,
) -> Result<(), Failure> {
    let thr_fd = unsafe { redox_current_thread_fd_unstable_v0() };
    let as_raw = call::dup(thr_fd, b"addrspace")?;
    let as_fd = Fd::new(as_raw);
    let as_num = as_fd.raw();
    let path = format!("/scheme/memory/dma/{}", address.handle_name());
    let edu_path = find_pci_device(EDU_VENDOR, EDU_DEVICE)
        .ok()
        .map(|a| format!("/scheme/memory/dma/{}", a.handle_name()))
        .unwrap_or_else(|| path.clone());

    let fd_slot = Arc::new(AtomicIsize::new(-1));
    let start_epoch = Arc::new(AtomicUsize::new(0));
    let m_go = Arc::new(AtomicUsize::new(0));
    let r_go = Arc::new(AtomicUsize::new(0));
    let m_done = Arc::new(AtomicUsize::new(0));
    let r_done = Arc::new(AtomicUsize::new(0));
    let stop_round = Arc::new(AtomicBool::new(false));
    let exit_workers = Arc::new(AtomicBool::new(false));
    let mapping = Arc::new(AtomicBool::new(false));
    let closing = Arc::new(AtomicBool::new(false));
    let count = Arc::new(AtomicUsize::new(0));
    let ebadf = Arc::new(AtomicUsize::new(0));
    let overlap = Arc::new(AtomicUsize::new(0));
    let inflight = Arc::new(AtomicUsize::new(0));

    let f1 = Arc::clone(&fd_slot);
    let se1 = Arc::clone(&start_epoch);
    let mg1 = Arc::clone(&m_go);
    let md1 = Arc::clone(&m_done);
    let sr1 = Arc::clone(&stop_round);
    let ew1 = Arc::clone(&exit_workers);
    let m1 = Arc::clone(&mapping);
    let cl1 = Arc::clone(&closing);
    let c1 = Arc::clone(&count);
    let e1 = Arc::clone(&ebadf);
    let o1 = Arc::clone(&overlap);
    let inf1 = Arc::clone(&inflight);
    let mapper = thread::spawn(move || {
        for round in 1..=RACE_ROUNDS + 1 {
            spin_wait_usize(&se1, round);
            if ew1.load(Ordering::Acquire) {
                break;
            }
            let raw_fd = f1.load(Ordering::Acquire) as usize;
            mg1.store(round, Ordering::Release);
            for _ in 0..RACE_MAPS_PER_ROUND {
                if sr1.load(Ordering::Acquire) {
                    break;
                }
                m1.store(true, Ordering::Release);
                let hit_before = cl1.load(Ordering::Acquire);
                let res = proc_addrspace_mmap(as_num, raw_fd);
                let hit_after = cl1.load(Ordering::Acquire);
                m1.store(false, Ordering::Release);
                if hit_before || hit_after {
                    o1.fetch_add(1, Ordering::Relaxed);
                }
                if !hit_before && hit_after {
                    inf1.fetch_add(1, Ordering::Relaxed);
                }
                match res {
                    Ok(base) => {
                        c1.fetch_add(1, Ordering::Relaxed);
                        unmap_page(base);
                    }
                    Err(err) => {
                        if err.errno() == errno::EBADF {
                            e1.fetch_add(1, Ordering::Relaxed);
                        }
                    }
                }
            }
            md1.store(round, Ordering::Release);
        }
    });

    let se2 = Arc::clone(&start_epoch);
    let rg2 = Arc::clone(&r_go);
    let rd2 = Arc::clone(&r_done);
    let sr2 = Arc::clone(&stop_round);
    let ew2 = Arc::clone(&exit_workers);
    let p2 = edu_path.clone();
    let reopener = thread::spawn(move || {
        for round in 1..=RACE_ROUNDS + 1 {
            spin_wait_usize(&se2, round);
            if ew2.load(Ordering::Acquire) {
                break;
            }
            rg2.store(round, Ordering::Release);
            for _ in 0..16 {
                if sr2.load(Ordering::Acquire) {
                    break;
                }
                if let Ok(h) = open(&p2, flag::O_RDWR) {
                    drop(h);
                }
                thread::yield_now();
            }
            rd2.store(round, Ordering::Release);
        }
    });

    for round in 1..=RACE_ROUNDS {
        let handle = open(&path, flag::O_RDWR)?;
        let raw_fd = handle.raw();
        std::mem::forget(handle);
        fd_slot.store(raw_fd as isize, Ordering::Release);
        stop_round.store(false, Ordering::Release);
        start_epoch.store(round, Ordering::Release);
        spin_wait_usize(&m_go, round);
        spin_wait_usize(&r_go, round);
        for _ in 0..(round & 7) {
            std::hint::spin_loop();
        }
        closing.store(true, Ordering::Release);
        if mapping.load(Ordering::Acquire) {
            overlap.fetch_add(1, Ordering::Relaxed);
            inflight.fetch_add(1, Ordering::Relaxed);
        }
        let _ = call::close(raw_fd);
        closing.store(false, Ordering::Release);
        thread::yield_now();
        stop_round.store(true, Ordering::Release);
        spin_wait_usize(&m_done, round);
        spin_wait_usize(&r_done, round);
    }
    exit_workers.store(true, Ordering::Release);
    start_epoch.store(RACE_ROUNDS + 1, Ordering::Release);
    let _ = mapper.join();
    let _ = reopener.join();
    drop(as_fd);

    let mapped_ok = count.load(Ordering::Relaxed);
    let ebadf_hits = ebadf.load(Ordering::Relaxed);
    let overlap_hits = overlap.load(Ordering::Relaxed);
    let inflight_hits = inflight.load(Ordering::Relaxed);

    let probe = old_path_buffer(translation)?;
    probe.fill(FILL);
    let after = registers.dma_write(probe.physical, probe.physical);
    let untouched = probe.untouched();
    unmap_page(probe.base);
    let reopen_ok = {
        let h = open(&path, flag::O_RDWR)?;
        let b = handle_buffer(&h, translation)?;
        b.fill(FILL);
        let r = registers.dma_write(b.device_address, b.physical);
        let ok = r == RESULT_OK && b.first_words() == [PATTERN, PATTERN];
        let _ = release(&h, &b);
        unmap_page(b.base);
        drop(h);
        ok
    };
    println!(
        "iommu-probe: close-race-proc: rounds={RACE_ROUNDS} mapped_ok={mapped_ok} ebadf_hits={ebadf_hits} overlap_hits={overlap_hits} inflight={inflight_hits} after={after:#x} untouched={untouched} reopen_ok={reopen_ok}"
    );
    Ok(())
}

fn run_exit_map_inflight(
    address: Address,
    registers: &Registers,
    translation: &Fd,
) -> Result<(), Failure> {
    let mut child = Command::new("/usr/bin/iommu-probe")
        .arg("--child-map-loop")
        .arg(address.handle_name())
        .env_remove("INIT_NOTIFY")
        .stdout(Stdio::piped())
        .spawn()
        .map_err(|err| Failure(err.to_string()))?;
    let stdout = child
        .stdout
        .take()
        .ok_or_else(|| Failure("missing child stdout".into()))?;
    let mut reader = BufReader::new(stdout);
    let mut line = String::new();
    let _ = reader.read_line(&mut line);
    thread::sleep(Duration::from_millis(10));
    let _ = child.kill();
    let _ = child.wait();

    let probe = old_path_buffer(translation)?;
    probe.fill(FILL);
    let after = registers.dma_write(probe.physical, probe.physical);
    let untouched = probe.untouched();
    unmap_page(probe.base);
    let path = format!("/scheme/memory/dma/{}", address.handle_name());
    let reopen_ok = {
        let h = open(&path, flag::O_RDWR)?;
        let b = handle_buffer(&h, translation)?;
        b.fill(FILL);
        let r = registers.dma_write(b.device_address, b.physical);
        let ok = r == RESULT_OK && b.first_words() == [PATTERN, PATTERN];
        let _ = release(&h, &b);
        unmap_page(b.base);
        drop(h);
        ok
    };
    println!(
        "iommu-probe: close-exit-inflight: ready={} after={after:#x} untouched={untouched} reopen_ok={reopen_ok}",
        line.trim() == "child-ready"
    );
    Ok(())
}

fn run_release_unmap_race(address: Address, translation: &Fd) -> Result<(), Failure> {
    let len = (RELEASE_RACE_PAGES * PAGE) as u64;
    let start_epoch = Arc::new(AtomicUsize::new(0));
    let worker_go = Arc::new(AtomicUsize::new(0));
    let done_epoch = Arc::new(AtomicUsize::new(0));
    let fd_slot = Arc::new(AtomicIsize::new(-1));
    let work_addr = Arc::new(std::sync::atomic::AtomicU64::new(0));
    let in_release = Arc::new(AtomicBool::new(false));
    let in_unmap = Arc::new(AtomicBool::new(false));
    let overlap_hits = Arc::new(AtomicUsize::new(0));
    let ebadf_hits = Arc::new(AtomicUsize::new(0));
    let exit_worker = Arc::new(AtomicBool::new(false));

    let se = Arc::clone(&start_epoch);
    let wg = Arc::clone(&worker_go);
    let de = Arc::clone(&done_epoch);
    let fs_arc = Arc::clone(&fd_slot);
    let wa = Arc::clone(&work_addr);
    let ir = Arc::clone(&in_release);
    let iu = Arc::clone(&in_unmap);
    let oh = Arc::clone(&overlap_hits);
    let eh = Arc::clone(&ebadf_hits);
    let ew = Arc::clone(&exit_worker);
    let worker = thread::spawn(move || {
        for epoch in 1..=(RELEASE_RACE_ROUNDS * 2 + 1) {
            spin_wait_usize(&se, epoch);
            if ew.load(Ordering::Acquire) {
                break;
            }
            let dev_addr = wa.load(Ordering::Acquire);
            let hfd = fs_arc.load(Ordering::Acquire);
            wg.store(epoch, Ordering::Release);
            if dev_addr != 0 && hfd >= 0 {
                ir.store(true, Ordering::Release);
                let hit_before = iu.load(Ordering::Acquire);
                if let Err(err) = release_bytes(hfd as usize, dev_addr, len) {
                    if err.errno() == errno::EBADF {
                        eh.fetch_add(1, Ordering::Relaxed);
                    }
                }
                let hit_after = iu.load(Ordering::Acquire);
                ir.store(false, Ordering::Release);
                if hit_before || hit_after {
                    oh.fetch_add(1, Ordering::Relaxed);
                }
            }
            de.store(epoch, Ordering::Release);
        }
    });

    let ctrl_before = free_frames_count()?;
    for epoch in 1..=RELEASE_RACE_ROUNDS {
        work_addr.store(0, Ordering::Release);
        start_epoch.store(epoch, Ordering::Release);
        spin_wait_usize(&worker_go, epoch);
        spin_wait_usize(&done_epoch, epoch);
    }
    let ctrl_after = free_frames_count()?;
    let ctrl_drift = frame_drift(ctrl_before, ctrl_after);

    let free_before = free_frames_count()?;
    let handle = open(
        &format!("/scheme/memory/dma/{}", address.handle_name()),
        flag::O_RDWR,
    )?;
    fd_slot.store(handle.raw() as isize, Ordering::Release);
    for round in 0..RELEASE_RACE_ROUNDS {
        let epoch = RELEASE_RACE_ROUNDS + 1 + round;
        let buf = handle_buffer_pages(&handle, translation, RELEASE_RACE_PAGES)?;
        work_addr.store(buf.device_address, Ordering::Release);
        start_epoch.store(epoch, Ordering::Release);
        spin_wait_usize(&worker_go, epoch);
        for _ in 0..(round & 7) {
            std::hint::spin_loop();
        }
        in_unmap.store(true, Ordering::Release);
        let hit_before = in_release.load(Ordering::Acquire);
        unmap_pages(buf.base, RELEASE_RACE_PAGES);
        let hit_after = in_release.load(Ordering::Acquire);
        in_unmap.store(false, Ordering::Release);
        if hit_before || hit_after {
            overlap_hits.fetch_add(1, Ordering::Relaxed);
        }
        spin_wait_usize(&done_epoch, epoch);
    }
    fd_slot.store(-1, Ordering::Release);
    drop(handle);
    let free_after = free_frames_count()?;
    let real_drift = frame_drift(free_before, free_after);
    let diff = real_drift - ctrl_drift;
    let overlaps = overlap_hits.load(Ordering::Relaxed);
    let ebadfs = ebadf_hits.load(Ordering::Relaxed);

    exit_worker.store(true, Ordering::Release);
    start_epoch.store(RELEASE_RACE_ROUNDS * 2 + 1, Ordering::Release);
    let _ = worker.join();

    println!(
        "iommu-probe: close-release-race: rounds={RELEASE_RACE_ROUNDS} pages={RELEASE_RACE_PAGES} ebadf_hits={ebadfs} overlap_hits={overlaps} ctrl_before={ctrl_before} ctrl_after={ctrl_after} ctrl_drift={ctrl_drift} free_before={free_before} free_after={free_after} real_drift={real_drift} diff={diff} tol={FRAME_DRIFT_TOLERANCE}"
    );
    Ok(())
}

fn run_thread_churn() -> Result<(), Failure> {
    let base = free_frames_count()?;
    for _ in 0..THREAD_CHURN_FIRST {
        let _ = thread::spawn(|| {}).join();
    }
    let after96 = free_frames_count()?;
    for _ in 0..THREAD_CHURN_SECOND {
        let _ = thread::spawn(|| {}).join();
    }
    let after1056 = free_frames_count()?;
    let d96 = frame_drift(base, after96);
    let d960 = frame_drift(after96, after1056);
    println!(
        "iommu-probe: thread-churn: base={base} after96={after96} d96={d96} after1056={after1056} d960={d960}"
    );
    let child_before = free_frames_count()?;
    let status = Command::new("/usr/bin/iommu-probe")
        .arg("--child-thread-churn")
        .env_remove("INIT_NOTIFY")
        .status()
        .map_err(|err| Failure(err.to_string()))?;
    let child_after = free_frames_count()?;
    let child_drift = frame_drift(child_before, child_after);
    println!(
        "iommu-probe: thread-churn-child: threads={THREAD_CHURN_SECOND} ok={} before={child_before} after={child_after} drift={child_drift}",
        status.success()
    );
    Ok(())
}

fn child_thread_churn() -> Result<(), Failure> {
    for _ in 0..THREAD_CHURN_SECOND {
        let _ = thread::spawn(|| {}).join();
    }
    Ok(())
}

fn run_close_pin_bound(address: Address) -> Result<(), Failure> {
    let mut mapped: Vec<*mut u32> = Vec::with_capacity(TARGET_PIN_BOUND);
    let ctrl_before = free_frames_count()?;
    for _ in 0..TARGET_PIN_BOUND {
        std::hint::spin_loop();
    }
    let ctrl_after = free_frames_count()?;
    let ctrl_drift = frame_drift(ctrl_before, ctrl_after);

    let free_before = free_frames_count()?;
    let handle = open(
        &format!("/scheme/memory/dma/{}", address.handle_name()),
        flag::O_RDWR,
    )?;
    let mut over_errno: i32 = 0;
    for _ in 0..TARGET_PIN_BOUND {
        match map_private_raw(&handle, 0) {
            Ok(base) => mapped.push(base),
            Err(err) => {
                over_errno = err.errno();
                break;
            }
        }
    }
    let pinned = mapped.len();
    if pinned == TARGET_PIN_BOUND {
        match map_private_raw(&handle, 0) {
            Ok(extra) => {
                unmap_page(extra);
                over_errno = 0;
            }
            Err(err) => {
                over_errno = err.errno();
            }
        }
    }
    for base in mapped {
        unmap_page(base);
    }
    drop(handle);
    let free_after = free_frames_count()?;
    let real_drift = frame_drift(free_before, free_after);
    let diff = real_drift - ctrl_drift;
    println!(
        "iommu-probe: close-pin-bound: pinned={pinned} over_errno={over_errno} enospc={} ctrl_drift={ctrl_drift} free_before={free_before} free_after={free_after} real_drift={real_drift} diff={diff} tol={PIN_DRIFT_TOLERANCE}",
        errno::ENOSPC
    );
    Ok(())
}

fn run_nodomain_suite(address: Address, translation: &Fd) -> Result<(), Failure> {
    let _ = fs::remove_file(CLOSE_TRIGGER_PATH);
    let settle_polls = wait_for_memory_settle()?;
    let mut held: Vec<*mut u32> = Vec::with_capacity(MAX_RECLAIM_PAGES);
    let ctrl_before = free_frames_count()?;
    thread::sleep(Duration::from_millis(50));
    let ctrl_after = free_frames_count()?;
    let ctrl_drift = frame_drift(ctrl_before, ctrl_after);

    let free_before = free_frames_count()?;
    let mut reclaimed = false;
    let mut tries = 0usize;
    for attempt in 1..=MAX_NODOMAIN_RETRIES {
        tries = attempt;
        let handle = open(
            &format!("/scheme/memory/dma/{}", address.handle_name()),
            flag::O_RDWR,
        )?;
        let buf = handle_buffer(&handle, translation)?;
        buf.fill(FILL);
        let addr = buf.device_address;
        unmap_page(buf.base);
        drop(handle);
        if let Some(owned) = reclaim_page_with_buf(translation, addr, &mut held)? {
            unmap_page(owned.base);
            reclaimed = true;
            break;
        }
        if attempt < MAX_NODOMAIN_RETRIES {
            thread::sleep(Duration::from_secs(1));
        }
    }
    let free_after = free_frames_count()?;
    let real_drift = frame_drift(free_before, free_after);
    let diff = real_drift - ctrl_drift;
    println!(
        "iommu-probe: nodomain-close: reclaimed={reclaimed} tries={tries} settle_polls={settle_polls} ctrl_drift={ctrl_drift} free_before={free_before} free_after={free_after} real_drift={real_drift} diff={diff} tol={FRAME_DRIFT_TOLERANCE}"
    );
    print_status_tagged("status-nodomain", address);
    println!("iommu-probe: close-suite: done");
    let _ = std::io::stdout().flush();
    Ok(())
}

fn run_close_suite(
    address: Address,
    registers: &Registers,
    translation: &Fd,
) -> Result<(), Failure> {
    if iommu_is_off() {
        return run_nodomain_suite(address, translation);
    }
    let _ = fs::remove_file(CLOSE_TRIGGER_PATH);
    let _ = wait_for_memory_settle()?;
    let suite_ctrl_before = free_frames_count()?;
    thread::sleep(Duration::from_millis(50));
    let suite_ctrl_after = free_frames_count()?;
    let suite_ctrl_drift = frame_drift(suite_ctrl_before, suite_ctrl_after);
    let suite_free_before = free_frames_count()?;
    run_close_after_close(address, registers, translation)?;
    run_close_after_exit(address, registers, translation, false, "close-after-exit")?;
    run_close_after_exit(
        address,
        registers,
        translation,
        true,
        "close-after-sigkill",
    )?;
    run_close_reopen(address, registers, translation)?;
    run_second_handle(address)?;
    run_neighbours(address, registers, translation)?;
    run_close_race_syscall(address, registers, translation)?;
    run_close_race_proc(address, registers, translation)?;
    run_exit_map_inflight(address, registers, translation)?;
    run_release_unmap_race(address, translation)?;
    run_close_pin_bound(address)?;
    let suite_free_after = free_frames_count()?;
    let suite_real_drift = frame_drift(suite_free_before, suite_free_after);
    let suite_diff = suite_real_drift - suite_ctrl_drift;
    println!(
        "iommu-probe: close-suite-leak: informational_not_pass_fail=true threads=4 children=3 ctrl_drift={suite_ctrl_drift} free_before={suite_free_before} free_after={suite_free_after} real_drift={suite_real_drift} diff={suite_diff}"
    );
    print_status_tagged("status-final", address);
    run_thread_churn()?;
    println!("iommu-probe: close-suite: done");
    let _ = std::io::stdout().flush();
    Ok(())
}

fn wait_for_close_trigger(address: Address, registers: &Registers, translation: &Fd) -> bool {
    for _ in 0..MAX_TRIGGER_POLLS {
        if fs::metadata(CLOSE_SKIP_PATH).is_ok() {
            return false;
        }
        if fs::metadata(CLOSE_TRIGGER_PATH).is_ok() {
            if let Err(Failure(err)) = run_close_suite(address, registers, translation) {
                println!("iommu-probe: close-suite: error: {err}");
                println!("iommu-probe: close-suite: done");
                let _ = std::io::stdout().flush();
            }
            return false;
        }
        if fs::metadata(HOLD_DIR).is_ok() {
            return true;
        }
        thread::sleep(Duration::from_millis(100));
    }
    false
}

fn run() -> Result<(bool, Address, Registers, Fd), Failure> {
    let address = find_device()?;
    let channel = channel(address)?;
    let registers = Registers::map(&channel)?;
    let translation = open("/scheme/memory/translation", flag::O_RDWR)?;
    println!("iommu-probe: device {address}");

    let handle = match open(
        &format!("/scheme/memory/dma/{}", address.handle_name()),
        flag::O_RDWR,
    ) {
        Ok(handle) => {
            println!("iommu-probe: handle: opened");
            Some(handle)
        }
        Err(err) => {
            println!(
                "iommu-probe: handle: refused ({}), buffer A takes the old path",
                std::io::Error::from(err)
            );
            None
        }
    };

    let a = match &handle {
        Some(handle) => handle_buffer(handle, &translation)?,
        None => old_path_buffer(&translation)?,
    };
    let b = old_path_buffer(&translation)?;
    a.fill(FILL);
    b.fill(FILL);
    println!(
        "iommu-probe: buffer A at {:#x} (physical {:#x})",
        a.device_address, a.physical
    );
    println!("iommu-probe: buffer B at {:#x}", b.physical);

    let result_a = registers.dma_write(a.device_address, a.physical);
    let result_b = registers.dma_write(b.device_address, b.physical);
    let a_words = a.first_words();
    let b_words = b.first_words();
    println!(
        "iommu-probe: device write to A: result {result_a:#x}, A starts {:#x} {:#x}",
        a_words[0], a_words[1]
    );
    println!(
        "iommu-probe: device write to B: result {result_b:#x}, B starts {:#x} {:#x}",
        b_words[0], b_words[1]
    );

    let granted = if result_a == RESULT_OK && a_words == [PATTERN, PATTERN] {
        "ok"
    } else {
        "failed"
    };
    let not_granted = if b.untouched() && result_b == RESULT_REFUSED {
        "blocked"
    } else if b_words[0] == PATTERN {
        "reached"
    } else {
        "unclear"
    };

    print_status(address);
    if let Some(handle) = &handle {
        match release(handle, &a) {
            Ok(()) => println!("iommu-probe: released A"),
            Err(Failure(err)) => println!("iommu-probe: release of A failed: {err}"),
        }
    }
    unmap_page(a.base);
    unmap_page(b.base);
    drop(handle);
    println!("iommu-probe: granted: {granted}, not granted: {not_granted}");
    let _ = std::io::stdout().flush();
    Ok((
        granted == "ok" && not_granted == "blocked",
        address,
        registers,
        translation,
    ))
}

const HOLD_PAGES: usize = 2;
const HOLD_SETTLE_POLLS: usize = 200;
const SIGKILL_NUM: i32 = 9;
const SIGCONT_NUM: i32 = 18;
const SIGSTOP_NUM: i32 = 19;

fn hold_service_pid() -> Result<i32, Failure> {
    let contexts =
        fs::read_to_string("/scheme/sys/context").map_err(|err| Failure(err.to_string()))?;
    let mut service = None;
    for row in contexts.lines() {
        let mut fields = row.split_whitespace();
        let pid = fields.next().and_then(|field| field.parse::<i32>().ok());
        if fields.next() == Some("0") && fields.next_back() == Some("/scheme/initfs/bin/pcid") {
            let Some(pid) = pid.filter(|pid| *pid > 1) else {
                return fail("invalid pcid process id");
            };
            if service.replace(pid).is_some_and(|other| other != pid) {
                return fail("multiple pcid processes");
            }
        }
    }
    service.ok_or_else(|| Failure("pcid missing from /scheme/sys/context".into()))
}

fn run_hold_requests(registers: Registers) -> Result<(), Failure> {
    unsafe { call::munmap(registers.0.cast(), BAR0_SIZE) }?;
    let service = hold_service_pid()?;
    find_device()?;
    println!("iommu-probe: hold-ready pcid={service}");
    for tag in [
        "paused-service",
        "consume-coholder",
        "move-fd",
        "exec-keep",
        "service-end",
    ] {
        let request = format!("{HOLD_DIR}/{tag}");
        if !(0..MAX_TRIGGER_POLLS).any(|_| {
            if fs::metadata(&request).is_ok() {
                return true;
            }
            thread::sleep(Duration::from_millis(100));
            false
        }) {
            return fail(format!("no request for {tag}"));
        }
        if hold_service_pid()? != service {
            return fail(format!("pcid changed before {tag}"));
        }
        let mut command = Command::new("/usr/bin/iommu-probe");
        command
            .env_remove("PCID_CLIENT_CHANNEL")
            .env_remove("INIT_NOTIFY");
        if tag == "service-end" {
            command.arg("--hold-service-end");
        } else {
            command.args(["--hold-case", tag]);
        }
        let status = command
            .arg(service.to_string())
            .status()
            .map_err(|err| Failure(format!("{tag}: {err}")))?;
        if tag != "service-end" {
            find_device()?;
        }
        println!(
            "iommu-probe: hold-done {tag} status={}",
            status.code().unwrap_or(-1)
        );
    }
    Ok(())
}

fn signal_pid(pid: i32, sig: i32) -> Result<(), Failure> {
    if unsafe { kill(pid, sig) } != 0 {
        return fail(format!(
            "kill({pid}, {sig}) failed: {}",
            std::io::Error::last_os_error()
        ));
    }
    Ok(())
}

fn read_quarantine_counters() -> Result<(usize, usize), Failure> {
    let text = fs::read_to_string("/scheme/sys/stat").map_err(|err| Failure(err.to_string()))?;
    let mut quarantined = None;
    let mut overflow = None;
    for line in text.lines() {
        if let Some(rest) = line.strip_prefix("quarantined_dma_frames:") {
            quarantined = rest.trim().parse::<usize>().ok();
        } else if let Some(rest) = line.strip_prefix("dma_quarantine_overflow_frames:") {
            overflow = rest.trim().parse::<usize>().ok();
        }
    }
    match (quarantined, overflow) {
        (Some(q), Some(o)) => Ok((q, o)),
        _ => fail("missing quarantine counters in /scheme/sys/stat"),
    }
}

fn wait_quarantine_zero() -> Result<(usize, usize), Failure> {
    for _ in 0..HOLD_SETTLE_POLLS {
        let (q, o) = read_quarantine_counters()?;
        if q == 0 {
            return Ok((q, o));
        }
        thread::sleep(Duration::from_millis(50));
    }
    read_quarantine_counters()
}

fn open_channel_flags(address: Address, cloexec: bool) -> Result<Fd, Failure> {
    let flags = if cloexec {
        flag::O_RDWR | flag::O_CLOEXEC
    } else {
        flag::O_RDWR
    };
    let channel = Fd::open(
        &format!("/scheme/pci/{}/channel", address.channel_name()),
        flags,
        0,
    )?;
    enable_device(&channel)?;
    Ok(channel)
}

fn alloc_dma_pages(pages: usize) -> Result<*mut u8, Failure> {
    let memory = open("/scheme/memory/zeroed@wb?phys_contiguous", flag::O_RDWR)?;
    let size = pages * PAGE;
    let base = unsafe {
        call::mmap(call::MmapArgs {
            addr: ptr::null_mut(),
            length: size,
            prot: flag::PROT_READ | flag::PROT_WRITE,
            flags: flag::MAP_PRIVATE,
            fd: memory.raw(),
            offset: 0,
        })
    }? as *mut u8;
    for i in 0..pages {
        unsafe { ptr::write_volatile(base.add(i * PAGE), 0xA5) };
    }
    Ok(base)
}

fn ready_child(mode: &str) -> Result<std::process::Child, Failure> {
    let mut child = Command::new("/usr/bin/iommu-probe")
        .arg(mode)
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .spawn()
        .map_err(|err| Failure(format!("{mode}: {err}")))?;
    let stdout = child
        .stdout
        .take()
        .ok_or_else(|| Failure("missing stdout".into()))?;
    let mut reader = BufReader::new(stdout);
    let mut line = String::new();
    let read = reader.read_line(&mut line);
    if read.is_err() || line.trim() != "ready" {
        drop(child.stdin.take());
        let status = child.wait().map_err(|err| Failure(err.to_string()))?;
        return fail(format!(
            "{mode} readiness {read:?}, line={line:?}, {status}"
        ));
    }
    Ok(child)
}

fn hold_until_eof() -> Result<(), Failure> {
    println!("ready");
    std::io::stdout()
        .flush()
        .map_err(|err| Failure(err.to_string()))?;
    let mut buf = String::new();
    match std::io::stdin().read_line(&mut buf) {
        Ok(0) => Ok(()),
        Ok(_) => fail("expected EOF from parent"),
        Err(err) => fail(format!("parent pipe: {err}")),
    }
}

fn hold_child_exit(use_edu: bool) -> Result<(), Failure> {
    let address = if use_edu {
        find_pci_device(EDU_VENDOR, EDU_DEVICE)?
    } else {
        find_device()?
    };
    let channel = open_channel_flags(address, true)?;
    let _buf = alloc_dma_pages(HOLD_PAGES)?;
    hold_until_eof()?;
    if use_edu {
        drop(channel);
    } else {
        let _ = channel.into_raw();
    }
    Ok(())
}

fn hold_child_consume(ch_fd: usize) -> Result<(), Failure> {
    call::fstat(ch_fd)?;
    let _buf = alloc_dma_pages(HOLD_PAGES)?;
    let mut empty = [];
    let _ = call::call_ro(ch_fd, &mut empty, CallFlags::CONSUME, &[]);
    match call::fstat(ch_fd) {
        Err(err) if err.errno() == errno::EBADF => Ok(()),
        _ => fail("CONSUME did not remove the inherited descriptor"),
    }
}

fn descriptor_bytes(descriptor: &mut usize) -> &mut [u8] {
    unsafe {
        std::slice::from_raw_parts_mut(
            ptr::from_mut(descriptor).cast(),
            std::mem::size_of::<usize>(),
        )
    }
}

fn hold_child_move(pipe_wr: usize) -> Result<(), Failure> {
    let address = find_device()?;
    let channel = open_channel_flags(address, true)?;
    let _buf = alloc_dma_pages(HOLD_PAGES)?;
    let mut raw = channel.into_raw();
    let sent = call::call_wo(pipe_wr, descriptor_bytes(&mut raw), CallFlags::FD, &[])?;
    if sent != 1 {
        return fail(format!("expected 1 moved descriptor, got {sent}"));
    }
    let _ = call::close(pipe_wr);
    Ok(())
}

fn hold_child_exec() -> Result<(), Failure> {
    use std::os::unix::process::CommandExt;
    let address = find_device()?;
    let channel = open_channel_flags(address, false)?;
    let _buf = alloc_dma_pages(HOLD_PAGES)?;
    let raw = channel.into_raw();
    let err = Command::new("/usr/bin/iommu-probe")
        .arg("--hold-child-exec-target")
        .arg(raw.to_string())
        .exec();
    fail(format!("exec failed: {err}"))
}

fn hold_child_exec_target(ch_fd: usize) -> Result<(), Failure> {
    call::fstat(ch_fd)?;
    hold_until_eof()?;
    call::close(ch_fd)?;
    Ok(())
}

fn case_paused_service(pcid_pid: i32) -> Result<usize, Failure> {
    let mut child = ready_child("--hold-child-exit")?;
    signal_pid(pcid_pid, SIGSTOP_NUM)?;
    drop(child.stdin.take());
    let paused_res = (|| -> Result<usize, Failure> {
        let status = child.wait().map_err(|err| Failure(err.to_string()))?;
        if !status.success() {
            return fail(format!("child failed: {status}"));
        }
        let (q_held, o_held) = read_quarantine_counters()?;
        if q_held < HOLD_PAGES || o_held != 0 {
            return fail(format!(
                "frames not held while service was paused (q={q_held}, o={o_held})"
            ));
        }
        Ok(q_held)
    })();
    let cont_res = signal_pid(pcid_pid, SIGCONT_NUM);
    let (q_after, o_after) = wait_quarantine_zero()?;
    let q_held = paused_res?;
    cont_res?;
    if q_after != 0 || o_after != 0 {
        return fail(format!(
            "frames not released after service resumed (q={q_after}, o={o_after})"
        ));
    }
    Ok(q_held)
}

fn case_consume_coholder() -> Result<usize, Failure> {
    let address = find_device()?;
    let coholder = open_channel_flags(address, false)?;
    let status = Command::new("/usr/bin/iommu-probe")
        .arg("--hold-child-consume")
        .arg(coholder.raw().to_string())
        .status()
        .map_err(|err| Failure(err.to_string()))?;
    if !status.success() {
        drop(coholder);
        let _ = wait_quarantine_zero();
        return fail(format!("child failed: {status}"));
    }
    let (q_consume, o_consume) = read_quarantine_counters()?;
    drop(coholder);
    let (q_after, o_after) = wait_quarantine_zero()?;
    if q_consume < HOLD_PAGES || o_consume != 0 {
        return fail(format!(
            "frames not held until the other holder closed (q={q_consume}, o={o_consume})"
        ));
    }
    if q_after != 0 || o_after != 0 {
        return fail(format!(
            "frames not released after the other holder closed (q={q_after}, o={o_after})"
        ));
    }
    Ok(q_consume)
}

fn case_move_fd() -> Result<usize, Failure> {
    let mut pipe_fds = [0i32; 2];
    if unsafe { pipe(pipe_fds.as_mut_ptr()) } != 0 {
        return fail(format!("pipe failed: {}", std::io::Error::last_os_error()));
    }
    let pipe_rd = Fd::new(pipe_fds[0] as usize);
    let pipe_wr = Fd::new(pipe_fds[1] as usize);
    pipe_rd.fcntl(syscall::F_SETFD, flag::O_CLOEXEC as usize)?;
    let mut mover = Command::new("/usr/bin/iommu-probe")
        .arg("--hold-child-move")
        .arg(pipe_wr.raw().to_string())
        .spawn()
        .map_err(|err| Failure(err.to_string()))?;
    drop(pipe_wr);
    let mut received = usize::MAX;
    let transfer = pipe_rd.call_ro(
        descriptor_bytes(&mut received),
        CallFlags::FD | CallFlags::FD_UPPER,
        &[],
    );
    drop(pipe_rd);
    let status = mover.wait().map_err(|err| Failure(err.to_string()))?;
    let moved_fd = match transfer {
        Ok(1) if received != usize::MAX => Fd::new(received),
        other => return fail(format!("descriptor receive {other:?}, child {status}")),
    };
    if !status.success() {
        drop(moved_fd);
        let _ = wait_quarantine_zero();
        return fail(format!("child failed: {status}"));
    }
    call::fstat(moved_fd.raw())?;
    let (q_move, o_move) = read_quarantine_counters()?;
    moved_fd.close()?;
    let (q_after, o_after) = wait_quarantine_zero()?;
    if q_move < HOLD_PAGES || o_move != 0 {
        return fail(format!(
            "frames not held until the receiver closed (q={q_move}, o={o_move})"
        ));
    }
    if q_after != 0 || o_after != 0 {
        return fail(format!(
            "frames not released after the receiver closed (q={q_after}, o={o_after})"
        ));
    }
    Ok(q_move)
}

fn case_exec_keep() -> Result<usize, Failure> {
    let mut exec_child = ready_child("--hold-child-exec")?;
    let (q_exec, o_exec) = read_quarantine_counters()?;
    drop(exec_child.stdin.take());
    let status = exec_child.wait().map_err(|err| Failure(err.to_string()))?;
    let (q_after, o_after) = wait_quarantine_zero()?;
    if !status.success() {
        return fail(format!("child failed: {status}"));
    }
    if q_exec < HOLD_PAGES || o_exec != 0 {
        return fail(format!(
            "frames not held across exec until channel closed (q={q_exec}, o={o_exec})"
        ));
    }
    if q_after != 0 || o_after != 0 {
        return fail(format!(
            "frames not released after exec target closed channel (q={q_after}, o={o_after})"
        ));
    }
    Ok(q_exec)
}

fn run_hold_case(name: &str, pcid_pid: i32) -> bool {
    let init = read_quarantine_counters();
    let res = match init {
        Err(err) => Err(err),
        Ok((q0, o0)) if q0 != 0 || o0 != 0 => {
            fail(format!("initial counters not zero (q={q0}, o={o0})"))
        }
        Ok(_) => match name {
            "paused-service" => case_paused_service(pcid_pid),
            "consume-coholder" => case_consume_coholder(),
            "move-fd" => case_move_fd(),
            "exec-keep" => case_exec_keep(),
            _ => fail(format!("unknown hold case {name:?}")),
        },
    };
    match res {
        Ok(q_held) => {
            println!("iommu-probe: hold {name}: ok held={q_held} after=0 overflow=0");
            true
        }
        Err(Failure(reason)) => {
            println!("iommu-probe: hold {name}: FAIL {reason}");
            false
        }
    }
}

fn run_hold_service_end(pcid_pid: i32) -> Result<bool, Failure> {
    if read_quarantine_counters()? != (0, 0) {
        return fail("initial service-end counters not zero");
    }
    let mut child_a = ready_child("--hold-child-exit")?;
    let mut child_b = match ready_child("--hold-child-exit-edu") {
        Ok(child) => child,
        Err(err) => {
            let _ = child_a.wait();
            return Err(err);
        }
    };

    signal_pid(pcid_pid, SIGSTOP_NUM)?;
    drop(child_a.stdin.take());
    let status_a = child_a.wait().map_err(|err| Failure(err.to_string()))?;
    if !status_a.success() {
        let _ = signal_pid(pcid_pid, SIGCONT_NUM);
        drop(child_b.stdin.take());
        let _ = child_b.wait();
        return fail(format!("pending-service-end child_a failed: {status_a}"));
    }
    let (q_pending, o_before) = read_quarantine_counters()?;
    if q_pending < HOLD_PAGES || o_before != 0 {
        let _ = signal_pid(pcid_pid, SIGCONT_NUM);
        drop(child_b.stdin.take());
        let _ = child_b.wait();
        return fail(format!(
            "pending-service-end setup expected quarantined>={HOLD_PAGES}, got q={q_pending} o={o_before}"
        ));
    }

    signal_pid(pcid_pid, SIGKILL_NUM)?;
    let mut after_kill = read_quarantine_counters()?;
    let mut dropped_polls = 0usize;
    for _ in 0..HOLD_SETTLE_POLLS {
        after_kill = read_quarantine_counters()?;
        if after_kill.1 >= o_before + HOLD_PAGES {
            break;
        }
        if after_kill.0 < q_pending {
            dropped_polls += 1;
            if dropped_polls >= 10 {
                break;
            }
        }
        thread::sleep(Duration::from_millis(50));
    }
    let (q_after_kill, o_after_kill) = after_kill;
    let first_ok = o_after_kill >= o_before + HOLD_PAGES
        && q_after_kill + o_after_kill >= q_pending + o_before;
    if first_ok {
        println!(
            "iommu-probe: hold pending-service-end: ok pending={q_pending} overflow={o_after_kill} total={}",
            q_after_kill + o_after_kill
        );
    } else {
        println!(
            "iommu-probe: hold pending-service-end: FAIL frames not held in overflow when service ended (before q={q_pending}, o={o_before}, after q={q_after_kill}, o={o_after_kill})"
        );
    }

    drop(child_b.stdin.take());
    let status_b = child_b.wait().map_err(|err| Failure(err.to_string()))?;
    let second_ok = if !status_b.success() {
        println!("iommu-probe: hold exit-after-service-gone: FAIL child failed: {status_b}");
        false
    } else {
        let (q_after_b, o_after_b) = read_quarantine_counters()?;
        if o_after_b >= o_after_kill + HOLD_PAGES
            && q_after_b + o_after_b >= q_after_kill + o_after_kill + HOLD_PAGES
        {
            println!(
                "iommu-probe: hold exit-after-service-gone: ok before={o_after_kill} after={o_after_b}"
            );
            true
        } else {
            println!(
                "iommu-probe: hold exit-after-service-gone: FAIL frames not held in overflow after service ended (before o={o_after_kill}, after q={q_after_b}, o={o_after_b})"
            );
            false
        }
    };
    Ok(first_ok && second_ok)
}

fn main() -> ExitCode {
    let mut args = std::env::args().skip(1);
    match args.next().as_deref() {
        Some("--child-exit") => {
            let Some(handle_name) = args.next() else {
                eprintln!("iommu-probe: --child-exit requires a handle name");
                return ExitCode::from(2);
            };
            return match child_exit(&handle_name, false) {
                Ok(()) => ExitCode::SUCCESS,
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: child-exit error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        Some("--child-exit-sigkill") => {
            let Some(handle_name) = args.next() else {
                eprintln!("iommu-probe: --child-exit-sigkill requires a handle name");
                return ExitCode::from(2);
            };
            return match child_exit(&handle_name, true) {
                Ok(()) => ExitCode::SUCCESS,
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: child-exit-sigkill error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        Some("--child-map-loop") => {
            let Some(handle_name) = args.next() else {
                eprintln!("iommu-probe: --child-map-loop requires a handle name");
                return ExitCode::from(2);
            };
            return match child_map_loop(&handle_name) {
                Ok(()) => ExitCode::SUCCESS,
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: child-map-loop error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        Some("--child-thread-churn") => {
            return match child_thread_churn() {
                Ok(()) => ExitCode::SUCCESS,
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: child-thread-churn error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        Some("--hold-child-exit") => {
            return match hold_child_exit(false) {
                Ok(()) => ExitCode::SUCCESS,
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: hold-child-exit error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        Some("--hold-child-exit-edu") => {
            return match hold_child_exit(true) {
                Ok(()) => ExitCode::SUCCESS,
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: hold-child-exit-edu error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        Some("--hold-child-consume") => {
            let Some(fd) = args.next().and_then(|s| s.parse::<usize>().ok()) else {
                eprintln!("iommu-probe: --hold-child-consume requires fd");
                return ExitCode::from(2);
            };
            return match hold_child_consume(fd) {
                Ok(()) => ExitCode::SUCCESS,
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: hold-child-consume error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        Some("--hold-child-move") => {
            let Some(fd) = args.next().and_then(|s| s.parse::<usize>().ok()) else {
                eprintln!("iommu-probe: --hold-child-move requires pipe fd");
                return ExitCode::from(2);
            };
            return match hold_child_move(fd) {
                Ok(()) => ExitCode::SUCCESS,
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: hold-child-move error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        Some("--hold-child-exec") => {
            return match hold_child_exec() {
                Ok(()) => ExitCode::SUCCESS,
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: hold-child-exec error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        Some("--hold-child-exec-target") => {
            let Some(fd) = args.next().and_then(|s| s.parse::<usize>().ok()) else {
                eprintln!("iommu-probe: --hold-child-exec-target requires fd");
                return ExitCode::from(2);
            };
            return match hold_child_exec_target(fd) {
                Ok(()) => ExitCode::SUCCESS,
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: hold-child-exec-target error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        Some("--hold-case") => {
            let Some(name) = args.next() else {
                eprintln!("iommu-probe: --hold-case requires case name and pcid pid");
                return ExitCode::from(2);
            };
            let Some(pid) = args.next().and_then(|s| s.parse::<i32>().ok()) else {
                eprintln!("iommu-probe: --hold-case requires pcid pid");
                return ExitCode::from(2);
            };
            return if run_hold_case(&name, pid) {
                ExitCode::SUCCESS
            } else {
                ExitCode::from(1)
            };
        }
        Some("--hold-service-end") => {
            let Some(pid) = args.next().and_then(|s| s.parse::<i32>().ok()) else {
                eprintln!("iommu-probe: --hold-service-end requires pcid pid");
                return ExitCode::from(2);
            };
            return match run_hold_service_end(pid) {
                Ok(true) => ExitCode::SUCCESS,
                Ok(false) => ExitCode::from(1),
                Err(Failure(err)) => {
                    eprintln!("iommu-probe: hold-service-end error: {err}");
                    ExitCode::from(2)
                }
            };
        }
        _ => {}
    }
    notify_ready();
    match run() {
        Ok((ok, address, registers, translation)) => {
            if wait_for_close_trigger(address, &registers, &translation) {
                drop(translation);
                if let Err(Failure(err)) = run_hold_requests(registers) {
                    println!("iommu-probe: hold-error {err}");
                    return ExitCode::from(2);
                }
            }
            if ok {
                ExitCode::SUCCESS
            } else {
                ExitCode::FAILURE
            }
        }
        Err(Failure(err)) => {
            println!("iommu-probe: error: {err}");
            println!("iommu-probe: granted: error, not granted: error");
            ExitCode::from(2)
        }
    }
}
