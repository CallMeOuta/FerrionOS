use std::cell::Cell;

#[derive(Clone, Copy, Debug, Default)]
pub struct Counters {
    pub entries_copied: u64,
    pub hash_calls: u64,
    pub blocks_hashed: u64,
    pub cache_blocks: u64,
    pub disk_blocks: u64,
    pub bytes_decompressed: u64,
    pub entries_scanned: u64,
    pub buddy_lookups: u64,
}

thread_local! {
    static WORK: Cell<Counters> = Cell::default();
}

pub fn take() -> Counters {
    WORK.with(Cell::take)
}

pub(crate) fn update(change: impl FnOnce(&mut Counters)) {
    WORK.with(|work| {
        let mut counts = work.get();
        change(&mut counts);
        work.set(counts);
    });
}

pub(crate) fn hash(bytes: usize) {
    update(|c| {
        c.hash_calls += 1;
        c.blocks_hashed += (bytes as u64).div_ceil(crate::BLOCK_SIZE);
    });
}

pub fn disk_read(blocks: usize) {
    update(|c| c.disk_blocks += blocks as u64);
}
