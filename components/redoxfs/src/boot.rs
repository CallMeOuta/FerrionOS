use crate::filesystem::PayloadCipher;
use alloc::boxed::Box;
use core::mem::MaybeUninit;
use core::ops::Deref;
use core::ptr;
use core::sync::atomic::{AtomicPtr, AtomicUsize, Ordering, compiler_fence};
use syscall::error::{EBUSY, Error, Result};

pub struct Region<const BYTES: usize>(AtomicPtr<u8>);

impl<const BYTES: usize> Region<BYTES> {
    pub const fn empty() -> Self {
        Self(AtomicPtr::new(ptr::null_mut()))
    }

    pub unsafe fn register(&self, base: *mut u8) -> bool {
        !base.is_null()
            && self
                .0
                .compare_exchange(ptr::null_mut(), base, Ordering::AcqRel, Ordering::Acquire)
                .is_ok()
    }

    pub unsafe fn clear(&self) {
        let base = self.0.swap(ptr::null_mut(), Ordering::AcqRel);
        if !base.is_null() {
            for offset in 0..BYTES {
                unsafe { base.add(offset).write_volatile(0) };
            }
            compiler_fence(Ordering::SeqCst);
        }
    }
}

pub static CIPHER: Region<{ size_of::<PayloadCipher>() }> = Region::empty();

pub const SCRUB_BYTES: usize = 64 * 1024;
static FLOOR: AtomicUsize = AtomicUsize::new(0);
static CEILING: AtomicUsize = AtomicUsize::new(0);

pub unsafe fn set_stack_bounds(floor: usize, ceiling: usize) {
    FLOOR.store(floor, Ordering::Release);
    CEILING.store(ceiling, Ordering::Release);
}

#[inline(always)]
pub fn scrub_stack(bytes: usize) {
    let floor = FLOOR.load(Ordering::Acquire);
    let ceiling = CEILING.load(Ordering::Acquire);
    let here = core::hint::black_box(&raw const floor) as usize;
    if floor < here && here < ceiling {
        unsafe { zero_below(floor, bytes) };
    }
}

#[cfg(target_arch = "x86")]
#[unsafe(naked)]
unsafe extern "C" fn zero_below(floor: usize, bytes: usize) {
    core::arch::naked_asm!(
        "mov ecx, esp",
        "sub ecx, dword ptr [esp + 4]",
        "jbe 4f",
        "mov eax, dword ptr [esp + 8]",
        "cmp ecx, eax",
        "jbe 2f",
        "mov ecx, eax",
        "2:",
        "and ecx, -16",
        "jz 4f",
        "mov edx, esp",
        "sub edx, ecx",
        "xor eax, eax",
        "3:",
        "mov dword ptr [edx], eax",
        "add edx, 4",
        "cmp edx, esp",
        "jb 3b",
        "4:",
        "xor eax, eax",
        "xor ecx, ecx",
        "xor edx, edx",
        "ret",
    )
}

#[cfg(target_arch = "x86_64")]
#[unsafe(naked)]
unsafe extern "sysv64" fn zero_below(floor: usize, bytes: usize) {
    core::arch::naked_asm!(
        "xor eax, eax",
        "xor edx, edx",
        "xor r8d, r8d",
        "xor r9d, r9d",
        "xor r10d, r10d",
        "xor r11d, r11d",
        "mov rcx, rsp",
        "sub rcx, rdi",
        "jbe 2f",
        "cmp rcx, rsi",
        "cmova rcx, rsi",
        "and rcx, -16",
        "jz 2f",
        "mov rdi, rsp",
        "sub rdi, rcx",
        "rep stosb",
        "2:",
        "xor ecx, ecx",
        "xor esi, esi",
        "xor edi, edi",
        "ret",
    )
}

#[cfg(target_arch = "aarch64")]
#[unsafe(naked)]
unsafe extern "C" fn zero_below(floor: usize, bytes: usize) {
    core::arch::naked_asm!(
        "mov x2, xzr",
        "mov x3, xzr",
        "mov x4, xzr",
        "mov x5, xzr",
        "mov x6, xzr",
        "mov x7, xzr",
        "mov x8, xzr",
        "mov x12, xzr",
        "mov x13, xzr",
        "mov x14, xzr",
        "mov x15, xzr",
        "mov x16, xzr",
        "mov x17, xzr",
        "movi v0.16b, #0",
        "movi v1.16b, #0",
        "movi v2.16b, #0",
        "movi v3.16b, #0",
        "movi v4.16b, #0",
        "movi v5.16b, #0",
        "movi v6.16b, #0",
        "movi v7.16b, #0",
        "movi v16.16b, #0",
        "movi v17.16b, #0",
        "movi v18.16b, #0",
        "movi v19.16b, #0",
        "movi v20.16b, #0",
        "movi v21.16b, #0",
        "movi v22.16b, #0",
        "movi v23.16b, #0",
        "movi v24.16b, #0",
        "movi v25.16b, #0",
        "movi v26.16b, #0",
        "movi v27.16b, #0",
        "movi v28.16b, #0",
        "movi v29.16b, #0",
        "movi v30.16b, #0",
        "movi v31.16b, #0",
        "mov x9, sp",
        "subs x10, x9, x0",
        "b.ls 3f",
        "cmp x10, x1",
        "csel x10, x10, x1, ls",
        "and x10, x10, #0xfffffffffffffff0",
        "cbz x10, 3f",
        "sub x11, x9, x10",
        "2:",
        "stp xzr, xzr, [x11], #16",
        "cmp x11, x9",
        "b.lo 2b",
        "3:",
        "mov x0, xzr",
        "mov x1, xzr",
        "mov x9, xzr",
        "mov x10, xzr",
        "mov x11, xzr",
        "ret",
    )
}

#[cfg(target_arch = "riscv64")]
#[unsafe(naked)]
unsafe extern "C" fn zero_below(floor: usize, bytes: usize) {
    core::arch::naked_asm!(
        "li t3, 0",
        "li t4, 0",
        "li t5, 0",
        "li t6, 0",
        "li a2, 0",
        "li a3, 0",
        "li a4, 0",
        "li a5, 0",
        "li a6, 0",
        "li a7, 0",
        "mv t0, sp",
        "bgeu a0, t0, 3f",
        "sub t1, t0, a0",
        "bgeu a1, t1, 2f",
        "mv t1, a1",
        "2:",
        "andi t1, t1, -16",
        "beqz t1, 3f",
        "sub t2, t0, t1",
        "4:",
        "sd zero, 0(t2)",
        "sd zero, 8(t2)",
        "addi t2, t2, 16",
        "bltu t2, t0, 4b",
        "3:",
        "li t0, 0",
        "li t1, 0",
        "li t2, 0",
        "li a0, 0",
        "li a1, 0",
        "ret",
    )
}

#[cfg(not(any(
    target_arch = "x86",
    target_arch = "x86_64",
    target_arch = "aarch64",
    target_arch = "riscv64"
)))]
compile_error!("boot-wipe has no stack scrub for this architecture");

#[inline(never)]
fn derive(
    header: &crate::Header,
    password: &[u8],
    slot: &mut Option<usize>,
    storage: &mut MaybeUninit<PayloadCipher>,
) -> bool {
    match header.unlock(password) {
        Some((index, keys)) => {
            *slot = Some(index);
            storage.write(PayloadCipher::new(keys.0.into_aes(), keys.1.into_aes()));
            true
        }
        None => false,
    }
}

#[inline(never)]
pub(crate) fn unlock(
    header: &crate::Header,
    password: &[u8],
    slot: &mut Option<usize>,
) -> Result<Option<Cipher>> {
    let mut storage = Box::<PayloadCipher>::new_uninit();
    let unlocked = derive(header, password, slot, &mut storage);
    scrub_stack(SCRUB_BYTES);
    if !unlocked {
        return Ok(None);
    }
    Cipher::register(unsafe { storage.assume_init() }).map(Some)
}

pub(crate) struct Cipher(*mut PayloadCipher);

impl Cipher {
    pub(crate) fn register(value: Box<PayloadCipher>) -> Result<Self> {
        let base = Box::into_raw(value);
        if !unsafe { CIPHER.register(base.cast()) } {
            unsafe { drop(Box::from_raw(base)) };
            return Err(Error::new(EBUSY));
        }
        Ok(Self(base))
    }
}

impl Deref for Cipher {
    type Target = PayloadCipher;

    fn deref(&self) -> &Self::Target {
        unsafe { &*self.0 }
    }
}

impl Drop for Cipher {
    fn drop(&mut self) {
        let _ = CIPHER.0.compare_exchange(
            self.0.cast(),
            ptr::null_mut(),
            Ordering::AcqRel,
            Ordering::Acquire,
        );
        unsafe { drop(Box::from_raw(self.0)) };
    }
}
