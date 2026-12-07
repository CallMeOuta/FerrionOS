//! Dynamic loading and linking.

// FIXME(andypython): remove this when #![allow(warnings, unused_variables)] is
// dropped from src/lib.rs.
#![warn(warnings, unused_variables)]

use core::{mem, ptr};
use object::{
    Endianness,
    elf::{self, ProgramHeader32, ProgramHeader64},
    read::elf::ProgramHeader,
};

use self::tcb::{Master, MastersTable, Tcb};
use crate::{
    header::sys_auxv::{AT_NULL, AT_PHDR, AT_PHENT, AT_PHNUM},
    platform::{Pal, Sys},
    start::Stack,
};

pub const PATH_SEP: char = ':';

mod access;
pub mod debug;
pub mod dso;
pub mod linker;
pub mod start;
pub mod tcb;

static mut STATIC_TCB_MASTER: Master = Master {
    ptr: ptr::null_mut(),
    image_size: 0,
    segment_size: 0,
    offset: 0,
    is_static: true,
};

static STATIC_MASTERS_TABLE: MastersTable =
    unsafe { MastersTable::from_static(&raw mut STATIC_TCB_MASTER, 1, 0) };

#[inline(never)]
fn static_init(
    sp: &'static Stack,
    #[cfg(target_os = "redox")] thr_fd: redox_rt::proc::FdGuardUpper,
) {
    const SIZEOF_PHDR64: usize = mem::size_of::<ProgramHeader64<Endianness>>();
    const SIZEOF_PHDR32: usize = mem::size_of::<ProgramHeader32<Endianness>>();
    const MAX_STATIC_AUXV_ENTRIES: usize = 1024;
    const MAX_STATIC_PHDRS: usize = 256;

    let mut phdr_opt = None;
    let mut phent_opt = None;
    let mut phnum_opt = None;

    let mut auxv = sp.auxv();
    for _ in 0..MAX_STATIC_AUXV_ENTRIES {
        let (kind, value) = unsafe { *auxv };
        if kind == AT_NULL {
            break;
        }

        match kind {
            AT_PHDR => phdr_opt = Some(value),
            AT_PHENT => phent_opt = Some(value),
            AT_PHNUM => phnum_opt = Some(value),
            _ => (),
        }

        auxv = unsafe { auxv.add(1) };
    }

    let phdr = phdr_opt.expect("failed to find AT_PHDR");
    let phent = phent_opt.expect("failed to find AT_PHENT");
    let phnum = phnum_opt.expect("failed to find AT_PHNUM");
    assert!(phnum <= MAX_STATIC_PHDRS, "AT_PHNUM exceeds bound");

    let mut pt_phdr_vaddr = None;
    let mut tls_phdr = None;
    let mut relro_phdr = None;

    for i in 0..phnum {
        let ph_addr = phdr + phent * i;
        let endian = Endianness::default();
        let (p_align, p_filesz, p_memsz, p_type, p_vaddr) = match phent {
            SIZEOF_PHDR64 => unsafe {
                let ph = &*(ph_addr as *const ProgramHeader64<Endianness>);
                (
                    usize::try_from(ph.p_align(endian)).expect("always within bounds"),
                    usize::try_from(ph.p_filesz(endian)).expect("always within bounds"),
                    usize::try_from(ph.p_memsz(endian)).expect("always within bounds"),
                    ph.p_type(endian),
                    usize::try_from(ph.p_vaddr(endian)).expect("always within bounds"),
                )
            },

            SIZEOF_PHDR32 => unsafe {
                let ph = &*(ph_addr as *const ProgramHeader32<Endianness>);
                (
                    usize::try_from(ph.p_align(endian)).expect("always within bounds"),
                    usize::try_from(ph.p_filesz(endian)).expect("always within bounds"),
                    usize::try_from(ph.p_memsz(endian)).expect("always within bounds"),
                    ph.p_type(endian),
                    usize::try_from(ph.p_vaddr(endian)).expect("always within bounds"),
                )
            },
            _ => panic!("unknown AT_PHENT size {}", phent),
        };

        match p_type {
            elf::PT_PHDR if pt_phdr_vaddr.is_none() => {
                pt_phdr_vaddr = Some(p_vaddr);
            }
            elf::PT_TLS if tls_phdr.is_none() => {
                tls_phdr = Some((p_align, p_filesz, p_memsz, p_vaddr));
            }
            elf::PT_GNU_RELRO if relro_phdr.is_none() => {
                relro_phdr = Some((p_vaddr, p_memsz));
            }
            _ => (),
        }
    }

    let load_base = pt_phdr_vaddr.map_or(0, |vaddr| {
        phdr.checked_sub(vaddr)
            .expect("PT_PHDR vaddr exceeds AT_PHDR")
    });

    if let Some((p_align, p_filesz, p_memsz, p_vaddr)) = tls_phdr {
        let page_size = Sys::getpagesize();
        let tls_addr = load_base
            .checked_add(p_vaddr)
            .expect("PT_TLS vaddr overflow");
        let voff = tls_addr % page_size;
        let vsize = (p_memsz + voff).div_ceil(page_size) * page_size;
        let valign = if p_align > 0 {
            p_memsz.div_ceil(p_align) * p_align
        } else {
            p_memsz
        };

        unsafe {
            STATIC_TCB_MASTER.ptr = tls_addr as *const u8;
            STATIC_TCB_MASTER.image_size = p_filesz;
            STATIC_TCB_MASTER.segment_size = p_memsz;
            STATIC_TCB_MASTER.offset = valign;
            STATIC_MASTERS_TABLE.set_static_len(1);

            let tcb = Tcb::new(vsize).expect("failed to allocate TCB");
            tcb.masters_table = &raw const STATIC_MASTERS_TABLE;
            tcb.copy_masters().expect("failed to copy TLS master data");
            tcb.activate(
                #[cfg(target_os = "redox")]
                Some(thr_fd),
            );
        }
    }

    if let Some((p_vaddr, p_memsz)) = relro_phdr {
        dso::protect_relro_range(load_base, p_vaddr, p_memsz);
    }
}

#[cfg(any(target_os = "linux", target_os = "redox"))]
pub unsafe fn init(
    sp: &'static Stack,
    #[cfg(target_os = "redox")] thr_fd: redox_rt::proc::FdGuardUpper,
) {
    let tp: usize;

    #[cfg(all(target_os = "linux", target_arch = "x86_64"))]
    {
        const ARCH_GET_FS: usize = 0x1003;
        let mut val = 0usize;
        syscall!(ARCH_PRCTL, ARCH_GET_FS, &raw mut val);
        tp = val;
    }
    #[cfg(target_arch = "aarch64")]
    unsafe {
        core::arch::asm!(
            "mrs {}, tpidr_el0",
            out(reg) tp,
        );
    }
    #[cfg(all(target_os = "redox", target_arch = "x86"))]
    {
        let mut env = syscall::EnvRegisters::default();

        {
            let file = thr_fd
                .dup_into_upper(b"regs/env")
                .expect("failed to open handle for process registers");

            file.read(&mut env).expect("failed to read gsbase");
        }

        tp = env.gsbase as usize;
    }
    #[cfg(all(target_os = "redox", target_arch = "x86_64"))]
    {
        let mut env = syscall::EnvRegisters::default();

        {
            let file = thr_fd
                .dup_into_upper(b"regs/env")
                .expect("failed to open handle for process registers");

            file.read(&mut env).expect("failed to read fsbase");
        }

        tp = env.fsbase as usize;
    }
    #[cfg(all(target_os = "redox", target_arch = "riscv64"))]
    unsafe {
        core::arch::asm!(
            "mv {}, tp",
            out(reg) tp,
        );
    }

    if tp == 0 {
        static_init(
            sp,
            #[cfg(target_os = "redox")]
            thr_fd,
        );
    } else {
        // The thread fd must already be present in the already existing TCB. Don't close it.
        #[cfg(target_os = "redox")]
        core::mem::forget(thr_fd);
    }
}

pub unsafe fn fini() {
    if let Some(tcb) = unsafe { Tcb::current() }
        && !tcb.linker_ptr.is_null()
    {
        let _serial = linker::lock_loader();
        let objects = unsafe { (*tcb.linker_ptr).lock() }.loaded_objects();
        for obj in &objects {
            unsafe { obj.run_fini() };
        }
    }
}
