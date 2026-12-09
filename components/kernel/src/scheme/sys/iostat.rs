use crate::{
    context::{
        self,
        file::FileDescLease,
        memory::{handle_notify_files, AddrSpace, Grant, PageSpan},
    },
    memory::PAGE_SIZE,
    scheme::SchemeId,
    sync::CleanLockToken,
    syscall::{
        error::{Error, Result, ENOMEM},
        flag::MapFlags,
        usercopy::{UserSlice, UserSliceRw},
    },
};
use alloc::{string::String, vec::Vec};
use arrayvec::ArrayString;
use core::{fmt::Write, num::NonZeroUsize, str};

struct IostatRow {
    pid: usize,
    name: ArrayString<{ context::context::CONTEXT_NAME_CAPAC }>,
    files: Vec<(usize, FileDescLease)>,
}

fn release_rows(rows: Vec<IostatRow>, token: &mut CleanLockToken) {
    for row in rows {
        for (_, lease) in row.files {
            lease.release(token);
        }
    }
}

fn inner(caller_uid: u32, fpath_user: UserSliceRw, token: &mut CleanLockToken) -> Result<Vec<u8>> {
    let mut string = String::new();
    let mut fpath_kernel = [0; PAGE_SIZE];

    let mut rows = Vec::new();
    let mut overflow_files: Option<Vec<(usize, FileDescLease)>> = None;
    let collect_res: Result<()> = {
        let mut contexts = context::contexts(token.downgrade());
        let (contexts, mut token) = contexts.token_split();
        let mut res = Ok(());
        for context_ref in contexts.iter() {
            let mut current = context_ref.read(token.token());
            let (context, mut token) = current.token_split();
            if !super::context_visible_to(context, caller_uid) {
                continue;
            }
            let files_guard = context.files.read(token.token());
            let mut files = Vec::new();
            let mut row_res = Ok(());
            for (fd, f) in files_guard.enumerate_fds() {
                if crate::percpu::user_charged(|| files.try_reserve(1)).is_err() {
                    row_res = Err(Error::new(ENOMEM));
                    break;
                }
                files.push((fd, FileDescLease::new(f.clone())));
            }
            if crate::percpu::user_charged(|| rows.try_reserve(1)).is_err() {
                overflow_files = Some(files);
                res = Err(Error::new(ENOMEM));
                break;
            }
            rows.push(IostatRow {
                pid: context.pid,
                name: context.name,
                files,
            });
            if let Err(err) = row_res {
                res = Err(err);
                break;
            }
        }
        res
    };
    if let Err(err) = collect_res {
        if let Some(files) = overflow_files {
            for (_, lease) in files {
                lease.release(token);
            }
        }
        release_rows(rows, token);
        return Err(err);
    }

    rows.sort_by_key(|row| row.pid);

    let format_res: Result<()> = (|| {
        for row in &rows {
            let _ = writeln!(string, "{}: {}", row.pid, row.name);

            for (fd, lease) in &row.files {
                let (scheme_res, number, flags) = {
                    let desc = lease.description().read(token.token());
                    (desc.scheme_ref.upgrade(), desc.number, desc.flags)
                };

                let scheme_id = scheme_res
                    .as_ref()
                    .map_or(SchemeId::new(!0), |s| s.scheme_id());

                let _ = write!(
                    string,
                    "{} {:>4}: {:>8} {:>8} {:>08X}: ",
                    if *fd & syscall::UPPER_FDTBL_TAG == 0 {
                        " "
                    } else {
                        "U"
                    },
                    *fd & !syscall::UPPER_FDTBL_TAG,
                    scheme_id.get(),
                    number,
                    flags
                );

                let Ok(scheme) = scheme_res else {
                    let _ = writeln!(string, "no scheme",);
                    continue;
                };

                match scheme.kfpath(number, fpath_user.reinterpret_unchecked(), token) {
                    Ok(path_len) => {
                        fpath_user.copy_to_slice(&mut fpath_kernel)?;
                        let fname = str::from_utf8(&fpath_kernel[..path_len]).unwrap_or("?");
                        let _ = writeln!(string, "{}", fname);
                    }
                    Err(err) => {
                        let _ = writeln!(string, "{}", err);
                    }
                }
            }
        }
        Ok(())
    })();

    release_rows(rows, token);
    format_res?;

    Ok(string.into_bytes())
}

pub fn resource(caller_uid: u32, token: &mut CleanLockToken) -> Result<Vec<u8>> {
    let page_count = NonZeroUsize::new(1).unwrap();
    let fpath_page = {
        let addr_space = AddrSpace::current()?;
        addr_space
            .acquire_write(token.token().downgrade())
            .mmap_anywhere(
                &addr_space,
                page_count,
                MapFlags::PROT_READ | MapFlags::PROT_WRITE,
                |page, flags, mapper, flusher| {
                    let shared = false;
                    Ok(Grant::zeroed(
                        PageSpan::new(page, page_count.get()),
                        flags,
                        mapper,
                        flusher,
                        shared,
                    )?)
                },
            )?
    };

    let res = UserSlice::rw(fpath_page.start_address().data(), PAGE_SIZE)
        .and_then(|fpath_user| inner(caller_uid, fpath_user, token));

    {
        let addr_space = AddrSpace::current()?;
        let res = addr_space.munmap(PageSpan::new(fpath_page, page_count.get()), false, token)?;
        handle_notify_files(res, token);
    }

    res
}
