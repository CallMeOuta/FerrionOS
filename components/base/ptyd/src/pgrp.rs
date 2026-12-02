//! "pgrp" resource for the `pty` scheme.
//! Allows the process group (pgrp) to be changed.
use std::cell::RefCell;
use std::rc::{Rc, Weak};

use syscall::error::{Error, Result, EBADF, EINVAL, EPERM, EPIPE};
use syscall::flag::{EventFlags, F_GETFL, F_SETFL, O_ACCMODE};

use crate::pty::Pty;
use crate::resource::Resource;

/// Read side of a pipe
pub struct PtyPgrp {
    pty: Weak<RefCell<Pty>>,
    flags: usize,
}

impl PtyPgrp {
    pub fn new(pty: Weak<RefCell<Pty>>, flags: usize) -> Self {
        PtyPgrp { pty, flags }
    }

    pub fn attach_ctty_for_caller(
        pty_lock: &Rc<RefCell<Pty>>,
        caller_pid: usize,
        steal: bool,
    ) -> Result<()> {
        let pty_id = pty_lock.borrow().id;
        let auth_fd = crate::pty_authority_fd();
        let steal_arg = usize::from(steal);
        let path = format!("attach-ctty/{caller_pid}/{pty_id}/{steal_arg}");
        let handle_fd = libredox::call::openat(auth_fd, &path, libredox::flag::O_CLOEXEC, 0)
            .map_err(|e| Error::new(e.errno()))?;
        let handle = libredox::Fd::new(handle_fd);
        let mut pty = pty_lock.borrow_mut();
        if pty.ctty_sid == Some(caller_pid) && pty.pgrp_handle.is_some() {
            drop(handle);
        } else {
            pty.pgrp_handle = Some(handle);
            pty.pgrp = caller_pid;
            pty.ctty_sid = Some(caller_pid);
        }
        Ok(())
    }

    pub fn set_pgrp_for_caller(
        pty_lock: &Rc<RefCell<Pty>>,
        caller_pid: usize,
        new_pgrp: usize,
    ) -> Result<()> {
        if new_pgrp == 0 {
            return Err(Error::new(EINVAL));
        }
        let pty_id = pty_lock.borrow().id;
        let auth_fd = crate::pty_authority_fd();
        let path = format!("pgrp-for/{caller_pid}/{new_pgrp}/{pty_id}");
        let handle_fd = libredox::call::openat(auth_fd, &path, libredox::flag::O_CLOEXEC, 0)
            .map_err(|e| Error::new(e.errno()))?;
        let mut pty = pty_lock.borrow_mut();
        pty.pgrp_handle = Some(libredox::Fd::new(handle_fd));
        pty.pgrp = new_pgrp;
        Ok(())
    }

    pub fn write_for_caller(&mut self, buf: &[u8], caller_pid: usize) -> Result<usize> {
        let Some(pty_lock) = self.pty.upgrade() else {
            return Err(Error::new(EPIPE));
        };
        let new_pgrp = u32::from_ne_bytes(
            buf.get(..4)
                .and_then(|b| <[u8; 4]>::try_from(b).ok())
                .ok_or(Error::new(EBADF))?,
        ) as usize;
        Self::set_pgrp_for_caller(&pty_lock, caller_pid, new_pgrp)?;
        Ok(4)
    }
}

impl Resource for PtyPgrp {
    fn pty(&self) -> Weak<RefCell<Pty>> {
        self.pty.clone()
    }

    fn flags(&self) -> usize {
        self.flags
    }

    fn path(&mut self, buf: &mut [u8]) -> Result<usize> {
        if let Some(pty_lock) = self.pty.upgrade() {
            pty_lock.borrow_mut().path(buf)
        } else {
            Err(Error::new(EPIPE))
        }
    }

    // TODO either needs to do a syscall on pty.pgrp_handle or
    // implement read on procmgr side
    fn read(&mut self, buf: &mut [u8]) -> Result<usize> {
        if let Some(pty_lock) = self.pty.upgrade() {
            let pty = pty_lock.borrow();

            let dst_buf = buf
                .get_mut(..4)
                .and_then(|b| <&mut [u8; 4]>::try_from(b).ok())
                .ok_or(Error::new(EBADF))?;
            *dst_buf = (pty.pgrp as u32).to_ne_bytes();

            Ok(4)
        } else {
            Ok(0)
        }
    }

    fn write(&mut self, _buf: &[u8]) -> Result<usize> {
        Err(Error::new(EPERM))
    }

    fn write_with_caller(&mut self, buf: &[u8], caller_pid: usize) -> Result<usize> {
        self.write_for_caller(buf, caller_pid)
    }

    fn sync(&mut self) -> Result<()> {
        Ok(())
    }

    fn fcntl(&mut self, cmd: usize, arg: usize) -> Result<usize> {
        match cmd {
            F_GETFL => Ok(self.flags),
            F_SETFL => {
                self.flags = (self.flags & O_ACCMODE) | (arg & !O_ACCMODE);
                Ok(0)
            }
            _ => Err(Error::new(EINVAL)),
        }
    }

    fn fevent(&mut self) -> Result<EventFlags> {
        Err(Error::new(EBADF))
    }

    fn events(&mut self) -> EventFlags {
        EventFlags::empty()
    }
}
