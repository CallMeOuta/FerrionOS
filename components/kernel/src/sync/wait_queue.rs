use alloc::collections::VecDeque;
use core::sync::atomic::{AtomicUsize, Ordering};
use syscall::{EAGAIN, EINTR};

use crate::{
    sync::{CleanLockToken, LockToken, Mutex, WaitCondition, L1, L2},
    syscall::{
        error::{Error, Result, EINVAL, ENOMEM},
        usercopy::UserSliceWo,
    },
};

#[derive(Debug)]
pub struct WaitQueue<T> {
    inner: Mutex<L2, VecDeque<T>>,
    pub condition: WaitCondition,
}

impl<T> WaitQueue<T> {
    pub const fn new() -> WaitQueue<T> {
        WaitQueue {
            inner: Mutex::new(VecDeque::new()),
            condition: WaitCondition::new(),
        }
    }
    pub fn is_currently_empty(&self, token: &mut CleanLockToken) -> bool {
        self.inner.lock(token.token()).is_empty()
    }
    pub fn clear(&self, token: &mut CleanLockToken) -> usize {
        let mut inner = self.inner.lock(token.token());
        let count = inner.len();
        inner.clear();
        count
    }
    pub fn retain(&self, f: impl FnMut(&T) -> bool, token: &mut CleanLockToken) {
        self.inner.lock(token.token()).retain(f);
    }
    pub fn receive_into_user(
        &self,
        buf: UserSliceWo,
        block: bool,
        reason: &'static str,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        loop {
            let inner = self.inner.lock(token.token());
            let (mut inner, mut token) = inner.into_split();

            if inner.is_empty() {
                if block {
                    // SAFETY: Uses wait_inner because this inner is L2. It's guaranteed there's no other
                    // lock held at this point because clean token is provided from caller.
                    if !self.condition.wait_inner(inner, reason, &mut token) {
                        return Err(Error::new(EINTR));
                    }
                    continue;
                } else if buf.is_empty() {
                    return Ok(0);
                } else if buf.len() < size_of::<T>() {
                    return Err(Error::new(EINVAL));
                } else {
                    // TODO: EWOULDBLOCK?
                    return Err(Error::new(EAGAIN));
                }
            }

            let (s1, s2) = inner.as_slices();
            let s1_bytes =
                unsafe { core::slice::from_raw_parts(s1.as_ptr().cast::<u8>(), size_of_val(s1)) };
            let s2_bytes =
                unsafe { core::slice::from_raw_parts(s2.as_ptr().cast::<u8>(), size_of_val(s2)) };

            let mut bytes_copied = buf.copy_common_bytes_from_slice(s1_bytes)?;

            if let Some(buf_for_s2) = buf.advance(s1_bytes.len()) {
                bytes_copied += buf_for_s2.copy_common_bytes_from_slice(s2_bytes)?;
            }

            let _ = inner.drain(..bytes_copied / size_of::<T>());

            return Ok(bytes_copied);
        }
    }

    pub fn send(&self, value: T, token: &mut CleanLockToken) -> usize {
        self.send_locked(value, token.token().downgrade())
    }

    pub fn send_locked(&self, value: T, mut token: LockToken<'_, L1>) -> usize {
        let len = {
            let mut inner = self.inner.lock(token.token());
            inner.push_back(value);
            inner.len()
        };
        self.condition.notify_locked(token);
        len
    }

    pub fn try_reserve_slots(
        &self,
        reserved_slots: &AtomicUsize,
        delta: usize,
        mut token: LockToken<'_, L1>,
    ) -> Result<()> {
        let mut inner = self.inner.lock(token.token());
        let queued = inner.len();
        let reserved = reserved_slots.load(Ordering::Acquire);
        let total_needed = queued
            .checked_add(reserved)
            .and_then(|v| v.checked_add(delta))
            .ok_or(Error::new(ENOMEM))?;
        let additional = total_needed.saturating_sub(queued);
        crate::percpu::user_charged(|| inner.try_reserve(additional))
            .map_err(|_| Error::new(ENOMEM))?;
        assert!(inner.capacity() >= total_needed);
        reserved_slots.fetch_add(delta, Ordering::AcqRel);
        Ok(())
    }

    pub fn send_into_reserved_locked(
        &self,
        value: T,
        reserved_slots: &AtomicUsize,
        mut token: LockToken<'_, L1>,
    ) -> usize {
        let len = {
            let mut inner = self.inner.lock(token.token());
            assert!(
                inner.len() < inner.capacity(),
                "WaitQueue reserved slot invariant violated"
            );
            inner.push_back(value);
            let prev = reserved_slots.fetch_sub(1, Ordering::AcqRel);
            assert!(prev > 0);
            inner.len()
        };
        self.condition.notify_locked(token);
        len
    }
}
