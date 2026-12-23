use std::cmp;
use std::collections::btree_map::Entry;
use std::collections::BTreeMap;
use std::rc::Rc;

use redox_scheme::scheme::SchemeSync;
use redox_scheme::{CallerCtx, OpenResult};
use scheme_utils::{checked_mapping_addr, effective_uid_of, FpathWriter, HandleMap};
use syscall::data::Stat;
use syscall::error::*;
use syscall::schemev2::NewFdFlags;
use syscall::{
    Error, Map, MapFlags, MremapFlags, Result, MAP_PRIVATE, O_ACCMODE, O_RDONLY, O_STAT, O_WRONLY,
    PAGE_SIZE, PROT_READ, PROT_WRITE,
};

enum Handle {
    Shm { path: Rc<str>, access: usize },
    Directory(Rc<str>),
    SchemeRoot,
}
impl Handle {
    fn as_shm(&self) -> Result<&Rc<str>, Error> {
        match self {
            Self::Shm { path, .. } => Ok(path),
            Self::SchemeRoot | Self::Directory(_) => Err(Error::new(EBADF)),
        }
    }

    fn as_shm_opened_for(&self, needed: usize) -> Result<&Rc<str>, Error> {
        match self {
            Self::Shm { path, access } if access & needed == needed => Ok(path),
            _ => Err(Error::new(EBADF)),
        }
    }
}

// TODO: Move to relibc
const AT_REMOVEDIR: usize = 0x200;

pub struct ShmHandle {
    buffer: MmapGuard,
    refs: usize,
    unlinked: bool,
    uid: u32,
    gid: u32,
    mode: u16,
}
impl ShmHandle {
    fn permits(&self, uid: u32, gid: u32, access: usize) -> bool {
        let allowed = if uid == 0 {
            0o6
        } else if uid == self.uid {
            self.mode >> 6
        } else if gid == self.gid {
            self.mode >> 3
        } else {
            self.mode
        };
        let read = access & O_RDONLY == 0 || allowed & 0o4 != 0;
        let write = access & O_WRONLY == 0 || allowed & 0o2 != 0;
        read && write
    }
}
pub struct ShmScheme {
    maps: BTreeMap<Rc<str>, ShmHandle>,
    handles: HandleMap<Handle>,
    proc_creds_cap: libredox::Fd,
}
impl ShmScheme {
    pub fn new(proc_creds_cap: libredox::Fd) -> Self {
        Self {
            maps: BTreeMap::new(),
            handles: HandleMap::new(),
            proc_creds_cap,
        }
    }
}

impl SchemeSync for ShmScheme {
    fn scheme_root(&mut self) -> Result<usize> {
        Ok(self.handles.insert(Handle::SchemeRoot))
    }

    fn openat(
        &mut self,
        dirfd: usize,
        path: &str,
        flags: usize,
        fcntl_flags: u32,
        ctx: &CallerCtx,
    ) -> Result<OpenResult> {
        let handle = self.handles.get(dirfd)?;
        let path = match handle {
            Handle::SchemeRoot => Rc::from(path),
            Handle::Directory(parent) => Rc::from(format!("{}.{}", *parent, path).as_str()),
            _ => return Err(Error::new(EOPNOTSUPP)),
        };

        if flags & syscall::O_DIRECTORY != 0 {
            let id = self.handles.insert(Handle::Directory(path));
            return Ok(OpenResult::ThisScheme {
                number: id,
                flags: NewFdFlags::empty(),
            });
        }

        let open_flags = flags | fcntl_flags as usize;
        let access = if open_flags & O_STAT != 0 {
            0
        } else {
            open_flags & O_ACCMODE
        };

        let entry = match self.maps.entry(Rc::clone(&path)) {
            Entry::Occupied(e) => {
                if flags & syscall::O_EXCL != 0 && flags & syscall::O_CREAT != 0 {
                    return Err(Error::new(EEXIST));
                }
                if !e.get().permits(ctx.uid, ctx.gid, access) {
                    return Err(Error::new(EACCES));
                }
                e.into_mut()
            }
            Entry::Vacant(e) => {
                if flags & syscall::O_CREAT == 0 {
                    return Err(Error::new(ENOENT));
                }
                e.insert(ShmHandle {
                    buffer: MmapGuard::new(),
                    refs: 0,
                    unlinked: false,
                    uid: ctx.uid,
                    gid: ctx.gid,
                    mode: (flags & 0o777) as u16,
                })
            }
        };
        entry.refs += 1;
        let id = self.handles.insert(Handle::Shm { path, access });

        Ok(OpenResult::ThisScheme {
            number: id,
            flags: NewFdFlags::POSITIONED,
        })
    }
    fn fpath(&mut self, id: usize, buf: &mut [u8], _ctx: &CallerCtx) -> Result<usize> {
        FpathWriter::with(buf, "shm", |w| {
            w.push_str(self.handles.get(id).and_then(Handle::as_shm)?);
            Ok(())
        })
    }
    fn on_close(&mut self, id: usize) {
        let Handle::Shm { path, .. } = self.handles.remove(id).unwrap() else {
            return;
        };
        let mut entry = match self.maps.entry(path) {
            Entry::Occupied(entry) => entry,
            Entry::Vacant(_) => panic!("handle pointing to nothing"),
        };
        entry.get_mut().refs -= 1;
        if entry.get().refs == 0 && entry.get().unlinked {
            // There is no other reference to this entry, drop
            entry.remove_entry();
        }
    }
    fn unlinkat(&mut self, dirfd: usize, path: &str, flags: usize, ctx: &CallerCtx) -> Result<()> {
        // A directory handle unlinks the objects it can create: those under its own prefix.
        let path: Rc<str> = match self.handles.get(dirfd)? {
            Handle::SchemeRoot => Rc::from(path),
            Handle::Directory(parent) => Rc::from(format!("{}.{}", *parent, path).as_str()),
            Handle::Shm { .. } => return Err(Error::new(EACCES)),
        };
        if flags & AT_REMOVEDIR == AT_REMOVEDIR {
            return Err(Error::new(ENOTDIR));
        }
        let mut entry = match self.maps.entry(Rc::clone(&path)) {
            Entry::Occupied(e) => e,
            Entry::Vacant(_) => return Err(Error::new(ENOENT)),
        };
        let uid = effective_uid_of(&self.proc_creds_cap, ctx.pid)?;
        if uid != 0 && uid != entry.get().uid {
            return Err(Error::new(EACCES));
        }

        entry.get_mut().unlinked = true;
        if entry.get().refs == 0 {
            // There is no other reference to this entry, drop
            entry.remove_entry();
        }
        Ok(())
    }
    fn fstat(&mut self, id: usize, stat: &mut Stat, _ctx: &CallerCtx) -> Result<()> {
        let path = self.handles.get(id).and_then(Handle::as_shm)?;
        let object = self.maps.get(path).expect("handle pointing to nothing");

        //TODO: fill in more items?
        *stat = Stat {
            st_mode: syscall::MODE_FILE | object.mode,
            st_uid: object.uid,
            st_gid: object.gid,
            st_size: object.buffer.len() as _,
            ..Default::default()
        };

        Ok(())
    }
    fn fsize(&mut self, id: usize, _ctx: &CallerCtx) -> Result<u64> {
        let path = self.handles.get(id).and_then(Handle::as_shm)?;
        let size = self
            .maps
            .get(path)
            .expect("handle pointing to nothing")
            .buffer
            .len();

        Ok(size as u64)
    }
    fn ftruncate(&mut self, id: usize, len: u64, _ctx: &CallerCtx) -> Result<()> {
        let path = self.handles.get(id)?.as_shm_opened_for(O_WRONLY)?;
        self.maps
            .get_mut(path)
            .expect("handle pointing to nothing")
            .buffer
            .grow_to(len as usize)
    }
    fn mmap_prep(
        &mut self,
        id: usize,
        offset: u64,
        size: usize,
        flags: MapFlags,
        _ctx: &CallerCtx,
    ) -> Result<usize> {
        let Handle::Shm { path, access } = self.handles.get(id)? else {
            return Err(Error::new(EBADF));
        };
        if *access == 0 {
            return Err(Error::new(EBADF));
        }
        let private = flags.contains(MapFlags::MAP_PRIVATE);
        let reads = private || flags.intersects(MapFlags::PROT_READ | MapFlags::PROT_EXEC);
        let writes = !private && flags.contains(MapFlags::PROT_WRITE);
        if (reads && access & O_RDONLY == 0) || (writes && access & O_WRONLY == 0) {
            return Err(Error::new(EACCES));
        }
        self.maps
            .get(path)
            .expect("handle pointing to nothing")
            .buffer
            .mmap(offset, size)
    }
    fn read(
        &mut self,
        id: usize,
        buf: &mut [u8],
        offset: u64,
        _fcntl_flags: u32,
        _ctx: &CallerCtx,
    ) -> Result<usize> {
        let path = self.handles.get(id)?.as_shm_opened_for(O_RDONLY)?;
        self.maps
            .get_mut(path)
            .expect("handle pointing to nothing")
            .buffer
            .read(offset as usize, buf)
    }
    fn write(
        &mut self,
        id: usize,
        buf: &[u8],
        offset: u64,
        _fcntl_flags: u32,
        _ctx: &CallerCtx,
    ) -> Result<usize> {
        let path = self.handles.get(id)?.as_shm_opened_for(O_WRONLY)?;
        self.maps
            .get_mut(path)
            .expect("handle pointing to nothing")
            .buffer
            .write(offset as usize, buf)
    }
}

pub struct MmapGuard {
    base: *mut (),
    len: usize,
}

impl MmapGuard {
    pub fn new() -> Self {
        Self {
            base: core::ptr::null_mut(),
            len: 0,
        }
    }

    fn grow_to(&mut self, new_len: usize) -> Result<()> {
        if new_len <= self.total_capacity() {
            // FIXME clear bytes after new_len
            self.len = new_len;
            return Ok(());
        }

        let needed = new_len - self.total_capacity();
        let page_count = needed.div_ceil(PAGE_SIZE);
        let alloc_size = page_count * PAGE_SIZE;

        let new_base = unsafe {
            if self.base.is_null() {
                syscall::fmap(
                    !0,
                    &Map {
                        offset: 0,
                        size: alloc_size,
                        flags: MAP_PRIVATE | PROT_READ | PROT_WRITE,
                        address: 0,
                    },
                )
            } else {
                syscall::syscall5(
                    syscall::SYS_MREMAP,
                    self.base as usize,
                    self.len.next_multiple_of(PAGE_SIZE),
                    0,
                    new_len.next_multiple_of(PAGE_SIZE),
                    MremapFlags::empty().bits() | (PROT_READ | PROT_WRITE).bits(),
                )
            }
        }?;

        self.base = new_base as *mut ();
        self.len = new_len;
        Ok(())
    }

    fn total_capacity(&self) -> usize {
        self.len.next_multiple_of(PAGE_SIZE)
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn mmap(&self, offset: u64, size: usize) -> Result<usize> {
        let range_error = Error::new(ERANGE);
        let capacity = self
            .len
            .checked_next_multiple_of(PAGE_SIZE)
            .ok_or(range_error)?;
        let addr = checked_mapping_addr(self.base.addr(), capacity, offset, size, range_error)?;
        Ok(if size == 0 { 0 } else { addr })
    }

    pub fn read(&self, offset: usize, buf: &mut [u8]) -> Result<usize> {
        if offset >= self.len {
            // FIXME read as zeros
            return Ok(0);
        }

        let to_read = cmp::min(self.len - offset, buf.len());
        unsafe {
            let src = (self.base as *const u8).add(offset);
            let dst = buf.as_mut_ptr();
            core::ptr::copy_nonoverlapping(src, dst, to_read);
        }

        Ok(to_read)
    }

    pub fn write(&mut self, offset: usize, buf: &[u8]) -> Result<usize> {
        let end = offset.checked_add(buf.len()).ok_or(Error::new(ERANGE))?;
        self.grow_to(end)?;

        let to_write = cmp::min(self.len - offset, buf.len());
        unsafe {
            let src = buf.as_ptr();
            let dst = (self.base as *mut u8).add(offset);
            core::ptr::copy_nonoverlapping(src, dst, to_write);
        }

        Ok(to_write)
    }
}

impl Drop for MmapGuard {
    fn drop(&mut self) {
        if !self.base.is_null() {
            let _ =
                unsafe { syscall::funmap(self.base.addr(), self.len.next_multiple_of(PAGE_SIZE)) };
        }
    }
}
