use redoxfs::{BLOCK_SIZE, DiskCache, FileSystem, Node, TreePtr, counters};
use syscall::error::Result;

use crate::disk::{Durability, SimDisk};
use crate::engine::{START_TIME, resolve};
use crate::rng::{Rng, seed_entropy};

const DISK_BYTES: usize = 32 << 20;
const FILE_BYTES: usize = 1 << 20;
const PIECE: usize = 1024;
const FRAGMENT_FILES: usize = 2048;
const PATH: [&str; 5] = ["a", "b", "c", "d", "e"];
const NOW: u64 = START_TIME.0;
type Volume = FileSystem<DiskCache<SimDisk>>;

fn measure<T>(fs: &mut Volume, name: &str, op: impl FnOnce(&mut Volume) -> Result<T>) -> Result<T> {
    let entries: usize = fs
        .allocator()
        .levels()
        .iter()
        .map(|level| level.len())
        .sum();
    let generation = fs.header.generation();
    counters::take();
    let result = op(fs)?;
    let c = counters::take();
    if generation == fs.header.generation() {
        assert_eq!(c.entries_copied, 0, "{name}");
    } else {
        assert_eq!(c.entries_copied, entries as u64, "{name}");
    }
    println!(
        "{name} {entries} {} {} {} {} {} {} {} {}",
        c.entries_copied,
        c.hash_calls,
        c.blocks_hashed,
        c.cache_blocks,
        c.disk_blocks,
        c.bytes_decompressed,
        c.entries_scanned,
        c.buddy_lookups
    );
    Ok(result)
}

fn fragment(fs: &mut FileSystem<SimDisk>) -> Result<()> {
    let dir = fs.tx(|tx| {
        Ok(tx
            .create_node(TreePtr::root(), "fill", Node::MODE_DIR | 0o755, NOW, 0)?
            .ptr())
    })?;
    for index in 0..FRAGMENT_FILES {
        fs.tx(|tx| tx.create_node(dir, &index.to_string(), Node::MODE_FILE | 0o644, NOW, 0))?;
    }
    for index in (0..FRAGMENT_FILES).step_by(2) {
        fs.tx(|tx| tx.remove_node(dir, &index.to_string(), Node::MODE_FILE))?;
    }
    Ok(())
}

fn create(
    fs: &mut FileSystem<SimDisk>,
    parent: TreePtr<Node>,
    name: &str,
    bytes: &[u8],
) -> Result<TreePtr<Node>> {
    fs.tx(|tx| {
        let ptr = tx
            .create_node(parent, name, Node::MODE_FILE | 0o644, NOW, 0)?
            .ptr();
        assert_eq!(tx.write_node(ptr, 0, bytes, NOW, 0)?, bytes.len());
        Ok(ptr)
    })
}

fn open(fs: &mut Volume, path: &[String]) -> Result<TreePtr<Node>> {
    let ptr = fs.tx(|tx| Ok(resolve(tx, path)?.ptr()))?;
    fs.tx(|tx| tx.on_open_node(ptr))?;
    Ok(ptr)
}

fn read_pieces(fs: &mut Volume, ptr: TreePtr<Node>, bytes: &[u8]) -> Result<()> {
    let mut piece = [0; PIECE];
    for (index, expected) in bytes.chunks_exact(PIECE).enumerate() {
        let offset = (index * PIECE) as u64;
        let count = fs.tx(|tx| tx.read_node(ptr, offset, &mut piece, NOW, 0))?;
        assert_eq!(count, PIECE);
        assert_eq!(piece, expected);
    }
    Ok(())
}

fn workload(fragmented: bool) -> Result<()> {
    seed_entropy(1);
    let disk = SimDisk::new(vec![0; DISK_BYTES], Durability::Ordered);
    let mut fs = FileSystem::create(disk, None, NOW, 0)?;
    let path = PATH.map(str::to_owned);
    let (leaf, dirs) = path.split_last().unwrap();
    let mut parent = TreePtr::root();
    for name in dirs {
        parent = fs.tx(|tx| {
            Ok(tx
                .create_node(parent, name, Node::MODE_DIR | 0o755, NOW, 0)?
                .ptr())
        })?;
    }
    let file = create(&mut fs, parent, leaf, &[1; BLOCK_SIZE as usize])?;
    let mut plain = vec![0; FILE_BYTES];
    Rng::new(1).fill(&mut plain);
    let compressed = vec![2; FILE_BYTES];
    let raw_ptr = create(&mut fs, parent, "plain", &plain)?;
    let lz4_ptr = create(&mut fs, parent, "lz4", &compressed)?;
    if fragmented {
        fragment(&mut fs)?;
    }
    let mut fs = FileSystem::open(DiskCache::new(fs.disk), None, None, false)?;
    if fragmented {
        assert!(
            fs.allocator()
                .levels()
                .iter()
                .map(|level| level.len())
                .sum::<usize>()
                >= FRAGMENT_FILES / 4
        );
    }
    for name in ["open-first", "open-second"] {
        let ptr = measure(&mut fs, name, |fs| open(fs, &path))?;
        assert_eq!(ptr.id(), file.id());
        fs.tx(|tx| tx.on_close_node(ptr))?;
    }
    measure(&mut fs, "stat", |fs| {
        let ptr = open(fs, &path)?;
        let size = fs.tx(|tx| Ok(tx.read_tree(ptr)?.data().size()))?;
        assert_eq!(size, BLOCK_SIZE);
        fs.tx(|tx| tx.on_close_node(ptr))
    })?;
    measure(&mut fs, "fstat", |fs| fs.tx(|tx| tx.read_tree(file)))?;
    measure(&mut fs, "read", |fs| read_pieces(fs, file, &[1; PIECE]))?;
    measure(&mut fs, "read-plain", |fs| read_pieces(fs, raw_ptr, &plain))?;
    measure(&mut fs, "read-lz4", |fs| {
        read_pieces(fs, lz4_ptr, &compressed)
    })?;
    let written = measure(&mut fs, "write", |fs| {
        fs.tx(|tx| tx.write_node(file, 0, &[3; PIECE], NOW + 1, 0))
    })?;
    assert_eq!(written, PIECE);
    measure(&mut fs, "delete", |fs| {
        fs.tx(|tx| {
            assert_eq!(resolve(tx, &path)?.id(), file.id());
            tx.remove_node(parent, leaf, Node::MODE_FILE)?;
            tx.touch_dir(parent, NOW + 2, 0)
        })
    })
}

pub fn run() -> Result<()> {
    println!("op entries copied hashes blocks_hashed cache disk decompressed scanned lookups");
    for fragmented in [false, true] {
        println!("fragmented={fragmented}");
        workload(fragmented)?;
    }
    Ok(())
}
