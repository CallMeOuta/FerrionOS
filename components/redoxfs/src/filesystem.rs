use aes::Aes128;
use alloc::{
    collections::{BTreeMap, VecDeque},
    vec,
    vec::Vec,
};
use syscall::error::{EIO, EKEYREJECTED, ENOENT, ENOKEY, Error, Result};
use xts_mode::{Xts128, get_tweak_default};

#[cfg(feature = "std")]
use crate::{AllocEntry, AllocList, BlockData, BlockTrait, Key, KeySlot, Node, Salt, TreeList};
use crate::{
    Allocator, BLOCK_SIZE, BlockAddr, BlockLevel, BlockMeta, Disk, HEADER_RING, Header,
    RECORD_SIZE, Transaction,
};

fn compress_cache() -> Vec<u8> {
    vec![0; lz4_flex::block::get_maximum_output_size(RECORD_SIZE as usize)]
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Barriers {
    EveryCommit,
    OnUnmount,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Access {
    ReadWrite { barriers: Barriers },
    ReadOnly,
}

impl Access {
    pub fn is_read_only(self) -> bool {
        matches!(self, Self::ReadOnly)
    }

    pub fn barriers(self) -> Option<Barriers> {
        match self {
            Self::ReadWrite { barriers } => Some(barriers),
            Self::ReadOnly => None,
        }
    }
}

pub(crate) type PayloadCipher = Xts128<Aes128>;
#[cfg(not(feature = "boot-wipe"))]
type Cipher = PayloadCipher;
#[cfg(feature = "boot-wipe")]
use crate::boot::Cipher;

/// A file system
pub struct FileSystem<D: Disk> {
    //TODO: make private
    pub disk: D,
    //TODO: make private
    pub block: u64,
    //TODO: make private
    pub header: Header,
    pub(crate) allocator: Allocator,
    pub(crate) cipher_opt: Option<Cipher>,
    #[cfg(feature = "boot-wipe")]
    pub unlock_slot: Option<usize>,
    pub(crate) compress_cache: Vec<u8>,
    pub node_usages: BTreeMap<u32, u64>,
    pub access: Access,
    write_failed: bool,
}

impl<D: Disk> FileSystem<D> {
    pub(crate) fn check_io(&self) -> Result<()> {
        if self.write_failed {
            return Err(Error::new(EIO));
        }
        Ok(())
    }

    pub fn check_writable(&self) -> Result<()> {
        self.check_io()?;
        if self.access.is_read_only() {
            return Err(Error::new(syscall::error::EROFS));
        }
        Ok(())
    }

    pub(crate) fn stop_writing(&mut self, _stage: &str) -> Error {
        if !self.write_failed {
            self.write_failed = true;
            self.access = Access::ReadOnly;
            #[cfg(feature = "log")]
            log::error!(
                "Volume {}: {} failed. Writing has stopped. Restart the mount.",
                uuid::Uuid::from_bytes(self.header.uuid()),
                _stage
            );
        }
        Error::new(EIO)
    }

    pub(crate) fn flush_header(&mut self) -> Result<()> {
        self.check_io()?;
        self.disk
            .flush()
            .map_err(|_| self.stop_writing("header flush"))
    }

    pub fn unmount(&mut self) -> Result<()> {
        if self.access.is_read_only() {
            return Ok(());
        }
        self.cleanup()?;
        self.flush_header()
    }

    /// Change one slot and overwrite every header in the ring before returning.
    /// An interrupted roll must be retried before claiming the old slot is gone.
    pub fn set_key_slot(&mut self, index: usize, slot: crate::KeySlot) -> Result<()> {
        self.check_io()?;
        if self.cipher_opt.is_none() || index >= self.header.key_slots.len() {
            return Err(Error::new(syscall::error::EINVAL));
        }
        if slot.is_empty() && !crate::key::has_other_live_slot(&self.header.key_slots, index) {
            return Err(Error::new(syscall::error::EINVAL));
        }
        self.tx(|tx| {
            tx.header.key_slots[index] = slot;
            tx.header_changed = true;
            Ok(())
        })?;
        for _ in 1..HEADER_RING {
            self.tx(|tx| {
                tx.header_changed = true;
                Ok(())
            })?;
        }
        if matches!(
            self.access,
            Access::ReadWrite {
                barriers: Barriers::OnUnmount
            }
        ) {
            self.flush_header()?;
        }
        Ok(())
    }

    /// Open a file system on a disk
    pub fn open(
        disk: D,
        password_opt: Option<&[u8]>,
        block_opt: Option<u64>,
        cleanup: bool,
    ) -> Result<Self> {
        Self::open_matching(disk, password_opt, block_opt, cleanup, |_| true)
    }

    pub fn open_matching(
        mut disk: D,
        password_opt: Option<&[u8]>,
        block_opt: Option<u64>,
        cleanup: bool,
        matches: impl FnOnce(&Header) -> bool,
    ) -> Result<Self> {
        for ring_block in block_opt.map_or(0..65536, |x| x..x + 1) {
            let mut header = Header::default();
            unsafe { disk.read_at(ring_block, &mut header)? };

            // Skip invalid headers
            if !header.valid() {
                continue;
            }

            let block = ring_block - (header.generation() % HEADER_RING);
            for i in 0..HEADER_RING {
                let mut other_header = Header::default();
                unsafe { disk.read_at(block + i, &mut other_header)? };

                // Skip invalid headers
                if !other_header.valid() {
                    continue;
                }

                // If this is a newer header, use it
                if other_header.generation() > header.generation() {
                    header = other_header;
                }
            }

            if !matches(&header) {
                return Err(Error::new(ENOENT));
            }

            #[cfg(feature = "boot-wipe")]
            let mut unlock_slot = None;
            let cipher_opt = match password_opt {
                Some(password) => {
                    if !header.encrypted() {
                        // Header not encrypted but password provided
                        return Err(Error::new(EKEYREJECTED));
                    }
                    #[cfg(feature = "boot-wipe")]
                    let unlocked = crate::boot::unlock(&header, password, &mut unlock_slot)?;
                    #[cfg(not(feature = "boot-wipe"))]
                    let unlocked = header.cipher(password);
                    match unlocked {
                        Some(cipher) => Some(cipher),
                        None => {
                            // Header encrypted with a different password
                            return Err(Error::new(ENOKEY));
                        }
                    }
                }
                None => {
                    if header.encrypted() {
                        // Header encrypted but no password provided
                        return Err(Error::new(ENOKEY));
                    }
                    None
                }
            };

            let mut fs = FileSystem {
                disk,
                block,
                header,
                allocator: Allocator::default(),
                cipher_opt,
                #[cfg(feature = "boot-wipe")]
                unlock_slot,
                compress_cache: compress_cache(),
                node_usages: BTreeMap::new(),
                write_failed: false,
                access: Access::ReadWrite {
                    barriers: Barriers::EveryCommit,
                },
            };

            unsafe { fs.reset_allocator()? };

            if cleanup {
                let slot = fs.block + fs.header.generation() % HEADER_RING;
                let count = unsafe { fs.disk.write_at(slot, &fs.header)? };
                if count != fs.header.len() {
                    return Err(Error::new(EIO));
                }
                fs.disk.flush()?;
                fs.cleanup()?
            }

            return Ok(fs);
        }

        Err(Error::new(ENOENT))
    }

    /// Create a file system on a disk
    #[cfg(feature = "std")]
    pub fn create(
        disk: D,
        password_opt: Option<&[u8]>,
        ctime: u64,
        ctime_nsec: u32,
    ) -> Result<Self> {
        Self::create_reserved(disk, password_opt, &[], ctime, ctime_nsec)
    }

    /// Create a file system on a disk, with reserved data at the beginning
    /// Reserved data will be zero padded up to the nearest block
    /// We need to pass ctime and ctime_nsec in order to initialize the unix timestamps
    #[cfg(feature = "std")]
    pub fn create_reserved(
        mut disk: D,
        password_opt: Option<&[u8]>,
        reserved: &[u8],
        ctime: u64,
        ctime_nsec: u32,
    ) -> Result<Self> {
        let disk_size = disk.size()?;
        let disk_blocks = disk_size / BLOCK_SIZE;
        let block_offset = (reserved.len() as u64).div_ceil(BLOCK_SIZE);
        if disk_blocks < (block_offset + HEADER_RING + 4) {
            return Err(Error::new(syscall::error::ENOSPC));
        }
        let fs_blocks = disk_blocks - block_offset;

        // Fill reserved data, pad with zeroes
        for block in 0..block_offset as usize {
            let mut data = [0; BLOCK_SIZE as usize];

            let mut i = 0;
            while i < data.len() && block * BLOCK_SIZE as usize + i < reserved.len() {
                data[i] = reserved[block * BLOCK_SIZE as usize + i];
                i += 1;
            }

            unsafe {
                disk.write_at(block as u64, &data)?;
            }
        }

        // Zero the whole header ring first, so no header left by an older
        // volume on this disk can carry a higher generation than the new one
        let mut old_headers = Vec::new();
        for slot in 0..HEADER_RING {
            let mut old = Header::default();
            unsafe { disk.read_at(block_offset + slot, &mut old)? };
            if old.valid() {
                old_headers.push((old.generation(), slot));
            }
        }
        old_headers.sort_unstable();
        let zero = [0; BLOCK_SIZE as usize];
        let old_slots = old_headers.iter().map(|&(_, slot)| (slot, true));
        for (slot, valid) in old_slots.chain((0..HEADER_RING).map(|slot| (slot, false))) {
            let count = unsafe { disk.write_at(block_offset + slot, &zero)? };
            if count != zero.len() {
                return Err(Error::new(syscall::error::EIO));
            }
            if valid {
                disk.flush()?;
            }
        }
        disk.flush()?;

        let mut header = Header::new(fs_blocks * BLOCK_SIZE);

        let cipher_opt = match password_opt {
            Some(password) => {
                crate::require_seeded_random().map_err(|_| Error::new(syscall::error::EIO))?;
                //TODO: handle errors
                header.key_slots[0] = KeySlot::new(
                    password,
                    Salt::new().unwrap(),
                    (Key::new().unwrap(), Key::new().unwrap()),
                )
                .unwrap();
                let cipher = header.key_slots[0].cipher(password).unwrap();
                #[cfg(feature = "boot-wipe")]
                let cipher = Cipher::register(alloc::boxed::Box::new(cipher))?;
                Some(cipher)
            }
            None => None,
        };

        let mut fs = FileSystem {
            disk,
            block: block_offset,
            header,
            allocator: Allocator::default(),
            cipher_opt,
            #[cfg(feature = "boot-wipe")]
            unlock_slot: password_opt.map(|_| 0),
            compress_cache: compress_cache(),
            node_usages: BTreeMap::new(),
            write_failed: false,
            access: Access::ReadWrite {
                barriers: Barriers::EveryCommit,
            },
        };

        // Set tree and alloc pointers and write header generation one
        fs.tx(|tx| unsafe {
            let tree = BlockData::new(
                BlockAddr::new(HEADER_RING + 1, BlockMeta::default()),
                TreeList::empty(BlockLevel::default()).unwrap(),
            );

            let mut alloc = BlockData::new(
                BlockAddr::new(HEADER_RING + 2, BlockMeta::default()),
                AllocList::empty(BlockLevel::default()).unwrap(),
            );

            let alloc_free = fs_blocks - (HEADER_RING + 4);
            alloc.data_mut().entries[0] = AllocEntry::new(HEADER_RING + 4, alloc_free as i64);

            tx.header.tree = tx.write_block(tree)?;
            tx.header.alloc = tx.write_block(alloc)?;
            tx.header_changed = true;
            let allocator = tx.allocator_mut();
            for index in HEADER_RING + 4..fs_blocks {
                allocator.deallocate(BlockAddr::new(index, BlockMeta::default()));
            }

            let mut root = BlockData::new(
                BlockAddr::new(HEADER_RING + 3, BlockMeta::default()),
                Node::new(Node::MODE_DIR | 0o755, 0, 0, ctime, ctime_nsec),
            );
            root.data_mut().set_links(1);
            let root_ptr = tx.write_block(root)?;
            assert_eq!(tx.insert_tree(root_ptr)?.id(), 1);
            Ok(())
        })?;

        unsafe {
            fs.reset_allocator()?;
        }

        fs.cleanup()?;

        Ok(fs)
    }

    /// Release unused nodes and squash allocation log, happens on mount (with cleanup) and unmount
    pub fn cleanup(&mut self) -> Result<()> {
        self.check_io()?;
        if self.access.is_read_only() {
            return Ok(());
        }
        let mut tx = Transaction::new(self);
        tx.release_unused_nodes()?;
        tx.commit(true)
    }

    /// start a filesystem transaction, required for making any changes
    pub fn tx<F: FnOnce(&mut Transaction<D>) -> Result<T>, T>(&mut self, f: F) -> Result<T> {
        let mut tx = Transaction::new(self);
        let t = f(&mut tx)?;
        tx.commit(false)?;
        Ok(t)
    }

    pub fn allocator(&self) -> &Allocator {
        &self.allocator
    }

    /// Unsafe as it can corrupt the filesystem
    pub unsafe fn allocator_mut(&mut self) -> &mut Allocator {
        &mut self.allocator
    }

    /// Reset allocator to state stored on disk
    ///
    /// # Safety
    /// Unsafe, it must only be called when opening the filesystem
    unsafe fn reset_allocator(&mut self) -> Result<()> {
        self.allocator = Allocator::default();

        // To avoid having to update all prior alloc blocks, there is only a previous pointer
        // This means we need to roll back all allocations. Currently we do this by reading the
        // alloc log into a buffer to reverse it.
        let mut allocs = VecDeque::new();
        self.tx(|tx| {
            let mut alloc_ptr = tx.header.alloc;
            while !alloc_ptr.is_null() {
                let alloc = tx.read_block(alloc_ptr)?;
                alloc_ptr = alloc.data().prev;
                allocs.push_front(alloc);
            }
            Ok(())
        })?;

        for alloc in allocs {
            for entry in alloc.data().entries.iter() {
                let index = entry.index();
                let count = entry.count();
                if count < 0 {
                    for i in 0..-count {
                        //TODO: replace assert with error?
                        let addr =
                            unsafe { BlockAddr::new(index + i as u64, BlockMeta::default()) };
                        assert_eq!(self.allocator.allocate_exact(addr), Some(addr));
                    }
                } else {
                    for i in 0..count {
                        let addr =
                            unsafe { BlockAddr::new(index + i as u64, BlockMeta::default()) };
                        self.allocator.deallocate(addr);
                    }
                }
            }
        }

        Ok(())
    }

    pub(crate) fn decrypt(&mut self, data: &mut [u8], addr: BlockAddr) -> bool {
        if let Some(ref cipher) = self.cipher_opt {
            cipher.decrypt_area(
                data,
                BLOCK_SIZE as usize,
                addr.index().into(),
                get_tweak_default,
            );
            true
        } else {
            // Do nothing if encryption is disabled
            false
        }
    }

    pub(crate) fn encrypt(&mut self, data: &mut [u8], addr: BlockAddr) -> bool {
        if let Some(ref cipher) = self.cipher_opt {
            cipher.encrypt_area(
                data,
                BLOCK_SIZE as usize,
                addr.index().into(),
                get_tweak_default,
            );
            true
        } else {
            // Do nothing if encryption is disabled
            false
        }
    }
}
