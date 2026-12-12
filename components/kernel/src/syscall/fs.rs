//! Filesystem syscalls

use core::num::NonZeroUsize;

use alloc::{string::String, sync::Arc, vec::Vec};

use crate::{
    context::{
        self,
        dma::DmaTrackTarget,
        file::{
            release_user_detach_slot, reserve_user_close_slot, reserve_user_detach_slot,
            track_dma_detach_desc, ConsumedFile, FileDescLease, FileDescription,
            FileDescriptionSnapshot, FileDescriptor, InternalFlags, LockedFileDescription,
        },
        memory::{
            handle_notify_files, AddrSpace, GenericFlusher, Grant, PageSpan, TlbShootdownActions,
            UnmapVec,
        },
    },
    memory::{Page, VirtualAddress, PAGE_SIZE},
    scheme::{
        proc::ProcScheme, user::UserTodoSlot, CallerCtx, FileHandle, KernelScheme, KernelSchemes,
        OpenResult, StrOrBytes,
    },
    sync::{CleanLockToken, LockToken, L4},
    syscall::{error::*, flag::*},
};
use ::syscall::data::GlobalSchemes;

use super::usercopy::{UserSliceRo, UserSliceRw, UserSliceWo};

fn with_current_ctx<T>(
    token: &mut CleanLockToken,
    f: impl FnOnce(&crate::context::Context, &mut LockToken<L4>) -> Result<T>,
) -> Result<T> {
    let current_lock = context::current();
    let mut current = current_lock.read(token.token());
    let (context, mut split_token) = current.token_split();
    f(context, &mut split_token)
}

pub fn file_op_generic<T>(
    fd: FileHandle,
    token: &mut CleanLockToken,
    op: impl FnOnce(&dyn KernelScheme, usize, &mut CleanLockToken) -> Result<T>,
) -> Result<T> {
    file_op_generic_ext(fd, token, |s, _, desc, token| op(s, desc.number, token))
}
pub fn file_op_generic_ext<T>(
    fd: FileHandle,
    token: &mut CleanLockToken,
    op: impl FnOnce(
        &dyn KernelScheme,
        &LockedFileDescription,
        FileDescriptionSnapshot,
        &mut CleanLockToken,
    ) -> Result<T>,
) -> Result<T> {
    let (file, desc) = with_current_ctx(token, |context, token| {
        let file = context.get_file(fd, token).ok_or(Error::new(EBADF))?;
        let desc = file.description.read(token.token()).snapshot();
        Ok((file, desc))
    })?;

    FileDescLease::with_lease(file, token, |desc_arc, token| {
        let scheme = desc.scheme_ref.upgrade()?;
        op(&*scheme, desc_arc, desc, token)
    })
}
pub fn copy_path_to_buf(raw_path: UserSliceRo, max_len: usize) -> Result<String> {
    let raw_len = raw_path.len();
    if raw_len > max_len {
        return Err(Error::new(ENAMETOOLONG));
    }
    let mut path_buf = Vec::new();
    crate::percpu::user_charged(|| path_buf.try_reserve_exact(raw_len))
        .map_err(|_| Error::new(ENOMEM))?;
    assert!(path_buf.capacity() >= raw_len);
    path_buf.resize(raw_len, 0);
    let path_len = raw_path.copy_common_bytes_to_slice(&mut path_buf)?;
    path_buf.truncate(path_len);
    String::from_utf8(path_buf).map_err(|_| Error::new(EINVAL))
}
// TODO: Define elsewhere
const PATH_MAX: usize = PAGE_SIZE;

fn new_scheme_local_description(
    scheme: &KernelSchemes,
    number: usize,
    flags: u32,
    internal_flags: InternalFlags,
    close_slot: UserTodoSlot,
    token: &mut CleanLockToken,
) -> Result<Arc<LockedFileDescription>> {
    match FileDescription::try_new_locked_with_slot(
        0,
        scheme.downgrade(),
        number,
        flags,
        internal_flags,
        close_slot,
    ) {
        Ok(desc) => Ok(desc),
        Err((err, close_slot)) => {
            match scheme {
                KernelSchemes::User(user) => {
                    let _ = user.close_with_slot(number, close_slot, token);
                }
                _ => {
                    let _ = scheme.close(number, token);
                }
            }
            Err(err)
        }
    }
}

/// Open file descriptor to specified index
pub fn openat_into(
    fh: FileHandle,
    raw_path: UserSliceRo,
    flags: usize,
    fcntl_flags: u32,
    new_fd: FileHandle,
    token: &mut CleanLockToken,
) -> Result<FileHandle> {
    let path_buf = copy_path_to_buf(raw_path, PATH_MAX)?;

    let (caller_ctx, pipe, number) = with_current_ctx(token, |context, token| {
        let caller_ctx = context.caller_ctx();
        let pipe = context.get_file(fh, token).ok_or(Error::new(EBADF))?;
        let number = pipe.description.read(token.token()).number;
        Ok((caller_ctx, pipe, number))
    })?;

    let new_description = FileDescLease::with_lease(pipe, token, |pipe_desc, token| {
        let scheme = { pipe_desc.read(token.token()).scheme_ref.upgrade()? };
        let close_slot = reserve_user_close_slot(&scheme, &mut token.token().downgrade())?;
        let res = scheme.kopenat(
            number,
            StrOrBytes::from_str(&path_buf),
            flags,
            fcntl_flags,
            caller_ctx,
            token,
        );

        match res? {
            OpenResult::SchemeLocal(number, internal_flags) => new_scheme_local_description(
                &scheme,
                number,
                flags as u32,
                internal_flags,
                close_slot,
                token,
            ),
            OpenResult::External(desc) => Ok(desc),
        }
    })?;

    let detach_slot = match reserve_user_detach_slot(&new_description, &mut token.token().downgrade()) {
        Ok(slot) => slot,
        Err(err) => {
            FileDescriptor {
                description: new_description,
            }
            .close_in_flight(token);
            return Err(err);
        }
    };

    let inserted = with_current_ctx(token, |context, token| {
        context
            .insert_file(
                new_fd,
                FileDescriptor {
                    description: new_description,
                },
                token,
            )
            .ok_or(Error::new(EEXIST))
    })?;
    detach_slot.commit();
    Ok(inserted)
}

/// Close syscall
pub fn close(fd: FileHandle, token: &mut CleanLockToken) -> Result<()> {
    let file = with_current_ctx(token, |context, token| {
        context.remove_file(fd, token).ok_or(Error::new(EBADF))
    })?;

    file.close(token)
}

fn duplicate_file(
    file: &Arc<LockedFileDescription>,
    user_buf: UserSliceRo,
    caller_ctx: CallerCtx,
    token: &mut CleanLockToken,
) -> Result<FileDescriptor> {
    if user_buf.is_empty() {
        return Ok(FileDescriptor {
            description: Arc::clone(file),
        });
    }

    let description = { file.read(token.token()).snapshot() };
    let scheme = description.scheme_ref.upgrade()?;

    let close_slot = reserve_user_close_slot(&scheme, &mut token.token().downgrade())?;

    let new_description = match scheme.kdup(description.number, user_buf, caller_ctx, token)? {
        OpenResult::SchemeLocal(number, internal_flags) => new_scheme_local_description(
            &scheme,
            number,
            description.flags,
            internal_flags,
            close_slot,
            token,
        )?,
        OpenResult::External(desc) => desc,
    };

    Ok(FileDescriptor {
        description: new_description,
    })
}

/// Duplicate file descriptor to specified index
pub fn dup_into(
    fd: FileHandle,
    new_fd: FileHandle,
    buf: UserSliceRo,
    token: &mut CleanLockToken,
) -> Result<FileHandle> {
    let (caller_ctx, file) = with_current_ctx(token, |context, token| {
        let file = context.get_file(fd, token).ok_or(Error::new(EBADF))?;
        Ok((context.caller_ctx(), file))
    })?;
    let new_file = FileDescLease::with_lease(file, token, |desc_arc, token| {
        duplicate_file(desc_arc, buf, caller_ctx, token)
    })?;
    let detach_slot =
        match reserve_user_detach_slot(&new_file.description, &mut token.token().downgrade()) {
            Ok(slot) => slot,
            Err(err) => {
                new_file.close_in_flight(token);
                return Err(err);
            }
        };
    let inserted = with_current_ctx(token, |context, token| {
        context
            .insert_file(new_fd, new_file, token)
            .ok_or(Error::new(EEXIST))
    })?;
    detach_slot.commit();
    Ok(inserted)
}

pub fn call(
    fds: &[usize],
    payload: UserSliceRw,
    flags: CallFlags,
    metadata: UserSliceRo,
    token: &mut CleanLockToken,
) -> Result<usize> {
    let mut meta = [0_u64; 3];

    // TODO: bytemuck/plain
    let copied = metadata.copy_common_bytes_to_slice(unsafe {
        core::slice::from_raw_parts_mut(meta.as_mut_ptr().cast(), meta.len() * 8)
    })?;

    match flags {
        f if f.contains(CallFlags::WRITE | CallFlags::FD) => {
            if fds.len() != 1 {
                return Err(Error::new(EINVAL));
            }
            call_fdwrite(
                FileHandle::from(fds[0]),
                payload,
                flags,
                &meta[..copied / 8],
                token,
            )
        }
        f if f.contains(CallFlags::READ | CallFlags::FD) => {
            if fds.len() != 1 {
                return Err(Error::new(EINVAL));
            }
            call_fdread(
                FileHandle::from(fds[0]),
                payload,
                flags,
                &meta[..copied / 8],
                token,
            )
        }
        _ => call_normal(fds, payload, flags, &meta[..copied / 8], token),
    }
}

fn call_normal(
    fds: &[usize],
    payload: UserSliceRw,
    flags: CallFlags,
    metadata: &[u64],
    token: &mut CleanLockToken,
) -> Result<usize> {
    if fds.len() > 2 || fds.is_empty() {
        return Err(Error::new(EINVAL));
    }

    let consume = flags.contains(CallFlags::CONSUME);
    if consume {
        if fds.len() != 1 || flags.contains(CallFlags::STD_FS) {
            return Err(Error::new(EINVAL));
        }

        let fd = FileHandle::from(fds[0]);
        let (target_file, scheme, number) = with_current_ctx(token, |context, token| {
            let mut files_guard = context.files.write(token.token());
            let (files, mut ftoken) = files_guard.token_split();
            let (scheme, number) = {
                let file = files.get_file(fd).ok_or(Error::new(EBADF))?;
                let desc = file.description.read(ftoken.token());
                (desc.scheme_ref.upgrade()?, desc.number)
            };
            let file = files
                .remove_file(fd)
                .expect("validated descriptor missing from file table");
            Ok((file, scheme, number))
        })?;

        release_user_detach_slot(&target_file.description, &mut token.token().downgrade());
        let consumed = match target_file.into_last_or_lease() {
            Ok(desc) => ConsumedFile::Last(desc),
            Err(lease) => {
                track_dma_detach_desc(lease.description(), DmaTrackTarget::Current, token);
                ConsumedFile::Lease(lease)
            }
        };
        let call_flags = if matches!(consumed, ConsumedFile::Last(_)) {
            flags
        } else {
            flags - CallFlags::CONSUME
        };
        let nums = [number];
        if let KernelSchemes::Global(GlobalSchemes::Proc) = scheme {
            return ProcScheme::kcall_consumed(
                &nums, payload, call_flags, metadata, consumed, token,
            );
        }
        let res = scheme.kcall(&nums, payload, call_flags, metadata, token);
        consumed.finish(token);
        return res;
    }

    let mut nums = arrayvec::ArrayVec::<_, 2>::new();
    let mut fds = fds.iter();

    let fd = FileHandle::from(fds.next().copied().unwrap());
    let target_file = with_current_ctx(token, |context, token| {
        context.get_file(fd, token).ok_or(Error::new(EBADF))
    })?;

    FileDescLease::with_lease(target_file, token, |target_desc, token| {
        let scheme = {
            let desc = target_desc.read(token.token());
            let scheme = desc.scheme_ref.upgrade()?;
            nums.push(desc.number);
            scheme
        };

        let second_file = match fds.next() {
            Some(&second_fd) => {
                let second_fd = FileHandle::from(second_fd);
                Some(with_current_ctx(token, |context, token| {
                    context.get_file(second_fd, token).ok_or(Error::new(EBADF))
                })?)
            }
            None => None,
        };
        assert!(fds.next().is_none());

        let run_call = |nums: &[usize], token: &mut CleanLockToken| {
            if flags.contains(CallFlags::STD_FS) {
                scheme.translate_std_fs_call(nums, target_desc, payload, flags, metadata, token)
            } else {
                scheme.kcall(nums, payload, flags, metadata, token)
            }
        };

        if let Some(second_file) = second_file {
            FileDescLease::with_lease(second_file, token, |second_desc, token| {
                {
                    let desc = second_desc.read(token.token());
                    if !desc.scheme_ref.same_ref_as(&scheme) {
                        return Err(Error::new(EXDEV));
                    }
                    nums.push(desc.number);
                }
                run_call(&nums, token)
            })
        } else {
            run_call(&nums, token)
        }
    })
}

fn call_fdwrite(
    fd: FileHandle,
    payload: UserSliceRw,
    flags: CallFlags,
    metadata: &[u64],
    token: &mut CleanLockToken,
) -> Result<usize> {
    let max_payload_bytes = crate::context::CONTEXT_MAX_FILES * size_of::<usize>();
    if !payload.len().is_multiple_of(size_of::<usize>()) || payload.len() > max_payload_bytes {
        return Err(Error::new(EINVAL));
    }
    let fd_count = payload.len() / size_of::<usize>();
    let mut fds = Vec::new();
    crate::percpu::user_charged(|| fds.try_reserve_exact(fd_count))
        .map_err(|_| Error::new(ENOMEM))?;
    for chunk in payload.in_exact_chunks(size_of::<usize>()) {
        let fd = chunk.read_usize()?;
        fds.push(FileHandle::from(fd));
    }
    assert_eq!(fds.len(), fd_count);

    let is_clone = flags.contains(CallFlags::FD_CLONE);
    let is_exclusive = flags.contains(CallFlags::FD_EXCLUSIVE);
    let flags_to_scheme = if is_exclusive {
        CallFlags::FD_EXCLUSIVE
    } else {
        CallFlags::empty()
    };

    let file_descriptor = with_current_ctx(token, |context, token| {
        context.get_file(fd, token).ok_or(Error::new(EBADF))
    })?;

    FileDescLease::with_lease(file_descriptor, token, |target_desc, token| {
        let (scheme, number) = {
            let desc = target_desc.read(token.token());
            (desc.scheme_ref.upgrade()?, desc.number)
        };

        let mut descs_to_send: Vec<Arc<LockedFileDescription>> = Vec::new();
        crate::percpu::user_charged(|| descs_to_send.try_reserve_exact(fds.len()))
            .map_err(|_| Error::new(ENOMEM))?;
        let mut sent_user_schemes: Vec<Option<alloc::sync::Weak<crate::scheme::user::UserInner>>> =
            Vec::new();
        if !is_clone {
            crate::percpu::user_charged(|| sent_user_schemes.try_reserve_exact(fds.len()))
                .map_err(|_| Error::new(ENOMEM))?;
        }
        with_current_ctx(token, |context, token| {
            let files = if is_clone {
                if is_exclusive && !fds.is_empty() {
                    context.files.read(token.token()).validate_handles(&fds)?;
                    return Err(Error::new(EBUSY));
                }
                context.bulk_get_files(&fds, token)?
            } else {
                context
                    .files
                    .write(token.token())
                    .bulk_remove_files_checked(&fds, is_exclusive)?
            };
            assert!(descs_to_send.capacity() >= files.len());
            if !is_clone {
                for f in &files {
                    let weak = match f.description.read(token.token()).scheme_ref {
                        crate::context::file::KernelSchemeRef::User(ref w) => Some(w.clone()),
                        _ => None,
                    };
                    sent_user_schemes.push(weak);
                }
            }
            descs_to_send.extend(files.into_iter().map(|f| f.description));
            Ok(())
        })?;

        if !is_clone {
            for desc in &descs_to_send {
                track_dma_detach_desc(desc, DmaTrackTarget::Current, token);
            }
        }

        let res = scheme.kfdwrite(number, &mut descs_to_send, flags_to_scheme, metadata, token);

        if !is_clone {
            let sent_count = fds.len() - descs_to_send.len();
            for weak in sent_user_schemes.into_iter().take(sent_count).flatten() {
                if let Some(user) = weak.upgrade() {
                    user.release_reserved_slots(1);
                }
            }
        }

        if !descs_to_send.is_empty() {
            assert!(descs_to_send.len() <= fds.len());
            if is_clone {
                crate::context::file::close_items(
                    descs_to_send.into_iter().map(|description| {
                        crate::context::file::CloseItem::Descriptor {
                            file: FileDescriptor { description },
                            detach: false,
                        }
                    }),
                    token,
                );
            } else {
                let start = fds.len() - descs_to_send.len();
                let mut to_close = Vec::new();
                let _ = with_current_ctx(token, |context, token| {
                    let mut files = context.files.write(token.token());
                    for (&old_fd, description) in fds[start..].iter().zip(descs_to_send.into_iter())
                    {
                        if let Err(unrestored) =
                            files.try_insert_free_file(old_fd, FileDescriptor { description })
                        {
                            to_close.push(crate::context::file::CloseItem::Descriptor {
                                file: unrestored,
                                detach: true,
                            });
                        }
                    }
                    Ok(())
                });
                if !to_close.is_empty() {
                    crate::context::file::close_items(to_close, token);
                }
            }
        }

        res
    })
}

fn call_fdread(
    fd: FileHandle,
    payload: UserSliceRw,
    flags: CallFlags,
    metadata: &[u64],
    token: &mut CleanLockToken,
) -> Result<usize> {
    let file_descriptor = with_current_ctx(token, |context, token| {
        context.get_file(fd, token).ok_or(Error::new(EBADF))
    })?;

    FileDescLease::with_lease(file_descriptor, token, |desc_arc, token| {
        let (scheme, number) = {
            let desc = desc_arc.read(token.token());
            (desc.scheme_ref.upgrade()?, desc.number)
        };
        scheme.kfdread(number, payload, flags, metadata, token)
    })
}

/// File descriptor controls
pub fn fcntl(fd: FileHandle, cmd: usize, arg: usize, token: &mut CleanLockToken) -> Result<usize> {
    let file = with_current_ctx(token, |context, token| {
        context.get_file(fd, token).ok_or(Error::new(EBADF))
    })?;

    FileDescLease::with_lease(file, token, |desc_arc, token| {
        let (scheme, number, flags) = {
            let desc = desc_arc.read(token.token());
            (desc.scheme_ref.upgrade()?, desc.number, desc.flags)
        };

        if cmd != F_GET_SCHEMEID {
            scheme.fcntl(number, cmd, arg, token)?;
        }

        with_current_ctx(token, |context, token| {
            let mut files = context.files.write(token.token());
            let (files, mut token) = files.token_split();
            match files.get_file_mut(fd) {
                Some(ref mut slot) if Arc::ptr_eq(&slot.description, desc_arc) => match cmd {
                    F_GETFL => Ok(flags as usize),
                    F_SETFL => {
                        let new_flags =
                            (flags & O_ACCMODE as u32) | (arg as u32 & !O_ACCMODE as u32);
                        slot.description.write(token.token()).flags = new_flags;
                        Ok(0)
                    }
                    F_GET_SCHEMEID => Ok(slot
                        .description
                        .read(token.token())
                        .scheme_ref
                        .upgrade()?
                        .scheme_id()
                        .get()),
                    _ => Err(Error::new(EINVAL)),
                },
                _ => Err(Error::new(EBADF)),
            }
        })
    })
}

pub fn funmap(virtual_address: usize, length: usize, token: &mut CleanLockToken) -> Result<usize> {
    // Partial lengths in funmap are allowed according to POSIX, but not particularly meaningful;
    // since the memory needs to SIGSEGV if later read, the entire page needs to disappear.
    //
    // Thus, while (temporarily) allowing unaligned lengths for compatibility, aligning the length
    // should be done by libc.

    let length_aligned = length.next_multiple_of(PAGE_SIZE);
    if length != length_aligned {
        warn!(
            "funmap passed length {:#x} instead of {:#x}",
            length, length_aligned
        );
    }

    let addr_space = AddrSpace::current()?;
    let span = PageSpan::validate_nonempty(VirtualAddress::new(virtual_address), length_aligned)
        .ok_or(Error::new(EINVAL))?;
    let unpin = false;
    let notify = addr_space.munmap(span, unpin, token)?;
    handle_notify_files(notify, token);

    Ok(0)
}

pub fn mremap(
    old_address: usize,
    old_size: usize,
    new_address: usize,
    new_size: usize,
    flags: usize,
    token: &mut CleanLockToken,
) -> Result<usize> {
    if !old_address.is_multiple_of(PAGE_SIZE)
        || !old_size.is_multiple_of(PAGE_SIZE)
        || !new_address.is_multiple_of(PAGE_SIZE)
        || !new_size.is_multiple_of(PAGE_SIZE)
    {
        return Err(Error::new(EINVAL));
    }
    if old_size == 0 || new_size == 0 {
        return Err(Error::new(EINVAL));
    }

    let old_base = Page::containing_address(VirtualAddress::new(old_address));
    let new_base = Page::containing_address(VirtualAddress::new(new_address));

    let mremap_flags = MremapFlags::from_bits_truncate(flags);
    let prot_flags = MapFlags::from_bits_truncate(flags)
        & (MapFlags::PROT_READ | MapFlags::PROT_WRITE | MapFlags::PROT_EXEC);

    let map_flags = if mremap_flags.contains(MremapFlags::FIXED_REPLACE) {
        MapFlags::MAP_FIXED
    } else if mremap_flags.contains(MremapFlags::FIXED) {
        MapFlags::MAP_FIXED_NOREPLACE
    } else {
        MapFlags::empty()
    } | prot_flags;

    let addr_space = AddrSpace::current()?;
    let src_span = PageSpan::new(old_base, old_size.div_ceil(PAGE_SIZE));
    let new_page_count = new_size.div_ceil(PAGE_SIZE);
    let fixed = map_flags.contains(MapFlags::MAP_FIXED)
        || map_flags.contains(MapFlags::MAP_FIXED_NOREPLACE);
    let requested_dst_base = (new_address != 0 || fixed).then_some(new_base);

    if mremap_flags.contains(MremapFlags::KEEP_OLD) {
        // TODO: This is a hack! Find a better interface for replacing this, perhaps a capability
        // for non-CoW-borrowed i.e. owned frames, that can be inserted into address spaces.
        if new_page_count != 1 {
            return Err(Error::new(EOPNOTSUPP));
        }

        let raii_frame = addr_space.borrow_frame_enforce_rw_allocated(src_span.base, token)?;

        let mut notify_files = UnmapVec::new();
        let base_res = {
            let mut lock_token = token.token();
            addr_space.acquire_write(lock_token.downgrade()).mmap(
                &addr_space,
                requested_dst_base,
                NonZeroUsize::new(1).expect("value specified is not zero"),
                map_flags,
                &mut notify_files,
                |page, page_flags, mapper, flusher| {
                    let frame = raii_frame.take();
                    // XXX: add_ref(RefKind::Shared) is internally done by borrow_frame_enforce_rw_allocated(src_span.base).
                    // The page does not get unref-ed as we call take() on the `raii_frame`.
                    unsafe {
                        mapper
                            .map_phys(page.start_address(), frame.base(), page_flags, 0)
                            .ok_or(Error::new(ENOMEM))?
                            .ignore();

                        flusher.queue(frame, None, TlbShootdownActions::NEW_MAPPING);
                    }

                    Ok(Grant::allocated_one_page_nomap(page, page_flags))
                },
            )
        };
        handle_notify_files(notify_files, token);
        let base = base_res?;

        Ok(base.start_address().data())
    } else {
        let mut notify_files = UnmapVec::new();
        let base_res = {
            let mut lock_token = token.token();
            addr_space.r#move(
                src_span,
                requested_dst_base,
                new_page_count,
                map_flags,
                &mut notify_files,
                lock_token.downgrade(),
            )
        };
        handle_notify_files(notify_files, token);
        let base = base_res?;

        Ok(base.start_address().data())
    }
}

pub fn lseek(fd: FileHandle, pos: i64, whence: usize, token: &mut CleanLockToken) -> Result<usize> {
    file_op_generic_ext(fd, token, |scheme, desc_lock, desc, token| {
        let fsize = if whence == SEEK_END {
            Some(scheme.fsize(desc.number, token)?)
        } else {
            None
        };

        let mut guard = desc_lock.write(token.token());

        let new_pos = match whence {
            SEEK_SET => pos,
            SEEK_CUR => pos
                .checked_add_unsigned(guard.offset)
                .ok_or(Error::new(EOVERFLOW))?,
            SEEK_END => pos
                .checked_add_unsigned(fsize.expect("fsize not None as whence is SEEK_END"))
                .ok_or(Error::new(EOVERFLOW))?,
            _ => return Err(Error::new(EINVAL)),
        };
        guard.offset = new_pos.try_into().map_err(|_| Error::new(EINVAL))?;

        Ok(guard.offset as usize)
    })
}
pub fn sys_read(fd: FileHandle, buf: UserSliceWo, token: &mut CleanLockToken) -> Result<usize> {
    file_op_generic_ext(fd, token, |scheme, desc_lock, desc, token| {
        let offset = if desc.internal_flags.contains(InternalFlags::POSITIONED) {
            desc.offset
        } else {
            u64::MAX
        };
        let bytes_read =
            scheme.kreadoff(desc.number, buf, offset, desc.flags, desc.flags, token)?;
        if desc.internal_flags.contains(InternalFlags::POSITIONED) {
            let offset = &mut desc_lock.write(token.token()).offset;
            *offset = offset.saturating_add(bytes_read as u64);
        }
        Ok(bytes_read)
    })
}
pub fn sys_write(fd: FileHandle, buf: UserSliceRo, token: &mut CleanLockToken) -> Result<usize> {
    file_op_generic_ext(fd, token, |scheme, desc_lock, desc, token| {
        let offset = if desc.internal_flags.contains(InternalFlags::POSITIONED) {
            desc.offset
        } else {
            u64::MAX
        };
        let bytes_written =
            scheme.kwriteoff(desc.number, buf, offset, desc.flags, desc.flags, token)?;
        if desc.internal_flags.contains(InternalFlags::POSITIONED) {
            let offset = &mut desc_lock.write(token.token()).offset;
            *offset = offset.saturating_add(bytes_written as u64);
        }
        Ok(bytes_written)
    })
}
