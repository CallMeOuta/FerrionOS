use smallvec::SmallVec;
use syscall::error::{Error, EBUSY, ENOMEM};

use super::memory::PageSpan;

pub const MAX_PINNED_CALLS: usize = 256;

#[derive(Debug, Default)]
pub struct CallPinList {
    spans: SmallVec<[PageSpan; 4]>,
}

impl CallPinList {
    pub fn new() -> Self {
        Self {
            spans: SmallVec::new(),
        }
    }

    pub fn is_empty(&self) -> bool {
        self.spans.is_empty()
    }

    pub fn is_pinned(&self, span: PageSpan) -> bool {
        self.spans.iter().any(|p| p.intersects(span))
    }

    pub fn try_reserve(&mut self) -> Result<(), Error> {
        if self.spans.len() >= MAX_PINNED_CALLS {
            return Err(Error::new(ENOMEM));
        }
        self.spans.try_reserve(1).map_err(|_| Error::new(ENOMEM))
    }

    pub fn push_reserved(&mut self, span: PageSpan) {
        assert!(self.spans.len() < MAX_PINNED_CALLS);
        assert!(!span.is_empty());
        self.spans.push(span);
    }

    pub fn unpin(&mut self, span: PageSpan) {
        let pos = self
            .spans
            .iter()
            .position(|p| p.base == span.base && p.count == span.count)
            .expect("call-pin record missing on unpin");
        self.spans.swap_remove(pos);
    }
}

pub fn allows_unpin_span(
    grant_span: PageSpan,
    requested_span: PageSpan,
    pins_source: bool,
) -> bool {
    if !pins_source {
        return true;
    }
    let inter = grant_span.intersection(requested_span);
    inter.base == grant_span.base && inter.count == grant_span.count
}

pub fn check_unpinned_mutation(list: &CallPinList, span: PageSpan) -> Result<(), Error> {
    if list.is_pinned(span) {
        Err(Error::new(EBUSY))
    } else {
        Ok(())
    }
}

pub fn check_mprotect_pinned(
    list: &CallPinList,
    span: PageSpan,
    flags_changed: bool,
) -> Result<bool, Error> {
    if !list.is_pinned(span) {
        return Ok(false);
    }
    if flags_changed {
        return Err(Error::new(EBUSY));
    }
    Ok(true)
}
