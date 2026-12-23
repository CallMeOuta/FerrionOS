#![feature(never_type)]

use std::collections::{BTreeMap, btree_map};
use std::fmt;
use std::num::Wrapping;

use libredox::protocol::ProcMeta;
use syscall::{EBADF, EINVAL, EIO, Error, PAGE_SIZE, Result};

mod blocking;
mod readiness_based;
mod resource;

pub use blocking::Blocking;
pub use readiness_based::ReadinessBased;
pub use resource::{ResourceOpenResult, ResourceSync, resource_scheme};

pub fn checked_mapping_addr(
    base: usize,
    mapped_len: usize,
    offset: u64,
    size: usize,
    range_error: Error,
) -> Result<usize> {
    let offset = usize::try_from(offset).map_err(|_| range_error)?;
    if !offset.is_multiple_of(PAGE_SIZE) {
        return Err(Error::new(EINVAL));
    }
    if offset.checked_add(size).ok_or(range_error)? > mapped_len {
        return Err(range_error);
    }

    let addr = base.checked_add(offset).ok_or(range_error)?;
    let end = addr.checked_add(size).ok_or(range_error)?;
    let mapped_end = base.checked_add(mapped_len).ok_or(range_error)?;
    assert!(addr.is_multiple_of(PAGE_SIZE) && addr >= base && end <= mapped_end);
    Ok(addr)
}

pub fn effective_uid_of(proc_creds_cap: &libredox::Fd, pid: usize) -> Result<u32> {
    let mut buffer = [0u8; size_of::<ProcMeta>()];
    let len = libredox::call::get_proc_credentials(proc_creds_cap.raw(), pid, &mut buffer)?;
    if len != buffer.len() {
        return Err(Error::new(EIO));
    }
    let meta = unsafe { core::ptr::read_unaligned(buffer.as_ptr().cast::<ProcMeta>()) };
    Ok(meta.euid)
}

pub struct HandleMap<T> {
    handles: BTreeMap<usize, T>,
    next_id: Wrapping<usize>,
}

impl<T> HandleMap<T> {
    #[expect(clippy::new_without_default, reason = "Default not expected")]
    pub const fn new() -> Self {
        HandleMap {
            handles: BTreeMap::new(),
            next_id: Wrapping(1),
        }
    }

    pub fn insert(&mut self, handle: T) -> usize {
        let id = self.next_id;

        // If we've looped round there's a small chance that the file descriptor still exists, so loop till we get one that doesn't
        self.next_id += Wrapping(1);
        loop {
            if !self.handles.contains_key(&self.next_id.0) {
                break;
            } else {
                self.next_id += Wrapping(1);
            }
        }

        self.handles.insert(id.0, handle);
        id.0
    }

    pub fn insert_at(&mut self, id: usize, handle: T) -> Option<T> {
        self.handles.insert(id, handle)
    }

    pub fn remove(&mut self, id: usize) -> Option<T> {
        self.handles.remove(&id)
    }

    pub fn get(&self, id: usize) -> Result<&T> {
        self.handles.get(&id).ok_or(Error::new(EBADF))
    }

    pub fn get_mut(&mut self, id: usize) -> Result<&mut T> {
        self.handles.get_mut(&id).ok_or(Error::new(EBADF))
    }

    pub fn iter(&self) -> btree_map::Iter<'_, usize, T> {
        self.handles.iter()
    }

    pub fn iter_mut(&mut self) -> btree_map::IterMut<'_, usize, T> {
        self.handles.iter_mut()
    }

    pub fn keys(&self) -> btree_map::Keys<'_, usize, T> {
        self.handles.keys()
    }

    pub fn values_mut(&mut self) -> btree_map::ValuesMut<'_, usize, T> {
        self.handles.values_mut()
    }
}

pub struct FpathWriter<'a> {
    buf: &'a mut [u8],
    written: usize,
}

impl<'a> FpathWriter<'a> {
    pub fn with(
        buf: &'a mut [u8],
        scheme_name: &str,
        f: impl FnOnce(&mut Self) -> Result<()>,
    ) -> Result<usize> {
        let mut w = FpathWriter { buf, written: 0 };
        write!(w, "/scheme/{scheme_name}/").unwrap();
        f(&mut w)?;
        Ok(w.written)
    }

    pub fn push_str(&mut self, s: &str) {
        let count = core::cmp::min(s.len(), self.buf.len() - self.written);
        self.buf[self.written..self.written + count].copy_from_slice(&s.as_bytes()[..count]);
        self.written += count;
    }

    pub fn write_fmt(&mut self, args: fmt::Arguments<'_>) -> fmt::Result {
        std::fmt::write(self, args)
    }
}

impl fmt::Write for FpathWriter<'_> {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        self.push_str(s);
        Ok(())
    }
}
