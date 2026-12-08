use core::mem::ManuallyDrop;

use alloc::{
    sync::{Arc, Weak},
    vec::Vec,
};

use crate::{
    context::{self, unblock_context, ContextLock},
    sync::{CleanLockToken, LockToken, Mutex, L1, L2, L3},
};

#[derive(Debug)]
struct WaitState {
    contexts: Vec<Weak<ContextLock>>,
    dropping: bool,
}

#[derive(Debug)]
pub struct WaitCondition {
    state: Mutex<L3, WaitState>,
}

fn has_pending_signal(context: &context::Context) -> bool {
    context.being_sigkilled
        || context
            .sigcontrol()
            .is_some_and(|(control, pctl, _)| control.currently_pending_unblocked(pctl) != 0)
}

impl WaitCondition {
    pub const fn new() -> WaitCondition {
        WaitCondition {
            state: Mutex::new(WaitState {
                contexts: Vec::new(),
                dropping: false,
            }),
        }
    }

    // Notify all waiters
    pub fn notify(&self, token: &mut CleanLockToken) -> usize {
        self.notify_locked(token.token().downgrade())
    }

    pub fn notify_locked(&self, token: LockToken<'_, L1>) -> usize {
        let mut state = self.state.lock(token);
        let (state, mut token) = state.token_split();
        let len = state.contexts.len();
        while let Some(context_weak) = state.contexts.pop() {
            if let Some(context_ref) = context_weak.upgrade() {
                unblock_context(&context_ref, &mut token.token());
            }
        }
        len
    }

    /// SAFETY: Caller MUST ensure the given token is coming from the guard. There is no compiler check to do it.
    pub fn wait<'a, T>(
        &self,
        guard: T,
        reason: &'static str,
        token: &'a mut LockToken<'a, L1>,
    ) -> bool {
        let mut token = token.downgrade();
        self.wait_inner(guard, reason, &mut token)
    }

    pub fn wait_inner<'a, T>(
        &self,
        guard: T,
        reason: &'static str,
        token: &'a mut LockToken<'a, L2>,
    ) -> bool {
        let (current_context_ptr, had_wake) = {
            let current_context_ref = context::current();
            let mut token = token.token();
            let had_wake = {
                let context = current_context_ref.upgradeable_read(token.token());
                if has_pending_signal(&context) {
                    return false;
                }
                let had_wake = context.wake.is_some();
                context.upgrade().block(reason);
                had_wake
            };

            let mut state = self.state.lock(token.token());
            if state.dropping {
                let (_, mut sub_token) = state.token_split();
                unblock_context(&current_context_ref, &mut sub_token.token());
                return false;
            }
            state.contexts.push(Arc::downgrade(&current_context_ref));
            drop(state);
            drop(guard);
            (Arc::as_ptr(&*current_context_ref), had_wake)
        };

        loop {
            let now = {
                let clean_token = unsafe { &mut CleanLockToken::new() };
                context::switch(clean_token);
                if had_wake {
                    Some(crate::time::monotonic(clean_token))
                } else {
                    None
                }
            };

            let current_context_ref = context::current();
            let notified = {
                let mut state_guard = self.state.lock(token.token());
                let (state, mut sub_token) = state_guard.token_split();

                if let Some(index) = state
                    .contexts
                    .iter()
                    .position(|c| Weak::as_ptr(c) == current_context_ptr)
                {
                    let mut context = current_context_ref.write(sub_token.token());
                    let should_exit = if state.dropping || has_pending_signal(&context) {
                        true
                    } else if had_wake {
                        match context.wake {
                            None => true,
                            Some(deadline) if now.is_some_and(|t| t >= deadline) => {
                                context.wake = None;
                                true
                            }
                            Some(_) => false,
                        }
                    } else {
                        false
                    };

                    if should_exit {
                        drop(context);
                        state.contexts.swap_remove(index);
                        return false;
                    }

                    context.block(reason);
                    false
                } else {
                    true
                }
            };

            if notified {
                let context = current_context_ref.read(token.token());
                return !has_pending_signal(&context);
            }
        }
    }

    pub fn into_drop(self, token: &mut CleanLockToken) {
        self.into_drop_locked(token.token().downgrade());
    }

    pub fn into_drop_locked(self, token: LockToken<'_, L1>) {
        let mut this = ManuallyDrop::new(self);
        this.inner_drop(token);
        unsafe {
            core::ptr::drop_in_place(&mut this.state);
        }
    }

    fn inner_drop(&mut self, token: LockToken<'_, L1>) {
        let mut state = self.state.lock(token);
        let (state, mut token) = state.token_split();
        state.dropping = true;
        while let Some(context_weak) = state.contexts.pop() {
            if let Some(context_ref) = context_weak.upgrade() {
                unblock_context(&context_ref, &mut token.token());
            }
        }
    }
}

impl Drop for WaitCondition {
    fn drop(&mut self) {
        // this drop should never be called
        let mut token = unsafe { CleanLockToken::new() };
        self.inner_drop(token.downgrade());
        #[cfg(feature = "drop_panic")]
        {
            panic!("WaitCondition dropped");
        }
    }
}
