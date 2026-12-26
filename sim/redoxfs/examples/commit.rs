#[path = "../src/disk.rs"]
pub mod disk;
#[path = "../src/rng.rs"]
pub mod rng;

use disk::{BLOCK, Durability, Event, SECTOR, SimDisk, View};
use redoxfs::{
    ALLOC_GC_THRESHOLD, Access, Disk, DiskCache, FileSystem, HEADER_RING, Node, TreePtr,
};
use rng::{Rng, seed_entropy};
use std::{cell::RefCell, rc::Rc};
use syscall::error::{EIO, Error, Result};

const NOW: u64 = 1_700_000_000;
const DISK_BYTES: usize = 512 * BLOCK;
const MAX_BYTES: usize = 2 * BLOCK;
const MAX_SEEDS: u64 = 1_000_000;
const WORKERS: u64 = 4;
const MODE: u16 = Node::MODE_FILE | 0o644;

#[derive(Clone, Copy, Debug, PartialEq)]
enum Fault {
    Write,
    Flush,
    PersistentFlush,
    Short,
    ShortBlock,
    Slots,
    Synced,
    Retried,
}

struct Medium {
    disk: SimDisk,
    fault: Fault,
    armed: bool,
    keep: bool,
    failed: bool,
    flushes: usize,
    headers: usize,
}

#[derive(Clone)]
struct Shared(Rc<RefCell<Medium>>);

impl Shared {
    fn new(media: Vec<u8>, fault: Fault, keep: bool) -> Shared {
        Shared(Rc::new(RefCell::new(Medium {
            disk: SimDisk::new(media, Durability::Ordered),
            fault,
            armed: false,
            keep,
            failed: false,
            flushes: 0,
            headers: 0,
        })))
    }

    fn media(&self) -> Vec<u8> {
        self.0.borrow().disk.media().to_vec()
    }

    fn record(&self) {
        self.0.borrow_mut().disk.start_recording();
    }

    fn events(&self) -> Vec<Event> {
        self.0.borrow_mut().disk.stop_recording().unwrap().events
    }
}

impl Disk for Shared {
    unsafe fn read_at(&mut self, block: u64, buf: &mut [u8]) -> Result<usize> {
        unsafe { self.0.borrow_mut().read_at(block, buf) }
    }

    unsafe fn write_at(&mut self, block: u64, buf: &[u8]) -> Result<usize> {
        unsafe { self.0.borrow_mut().write_at(block, buf) }
    }

    fn size(&mut self) -> Result<u64> {
        self.0.borrow_mut().size()
    }

    fn flush(&mut self) -> Result<()> {
        self.0.borrow_mut().flush()
    }
}

type Volume = FileSystem<DiskCache<Shared>>;

impl Disk for Medium {
    unsafe fn read_at(&mut self, block: u64, buf: &mut [u8]) -> Result<usize> {
        unsafe { self.disk.read_at(block, buf) }
    }

    unsafe fn write_at(&mut self, block: u64, buf: &[u8]) -> Result<usize> {
        let header = self.armed && !self.failed && block < HEADER_RING;
        if !header || self.keep {
            unsafe { self.disk.write_at(block, buf)? };
        }
        let fails = match self.fault {
            Fault::Write | Fault::Short | Fault::Slots => header,
            Fault::ShortBlock | Fault::Retried => {
                self.armed && !self.failed && !header && self.headers == 0
            }
            Fault::Synced => self.armed && !self.failed && !header && self.headers == 1,
            Fault::Flush | Fault::PersistentFlush => false,
        };
        self.headers += usize::from(header);
        if fails {
            self.failed = true;
            return match self.fault {
                Fault::Short | Fault::ShortBlock => Ok(SECTOR),
                _ => Err(Error::new(EIO)),
            };
        }
        Ok(buf.len())
    }

    fn size(&mut self) -> Result<u64> {
        self.disk.size()
    }

    fn flush(&mut self) -> Result<()> {
        if self.armed {
            self.flushes += 1;
            if (self.fault == Fault::Flush && self.flushes == 2)
                || (self.fault == Fault::PersistentFlush && self.flushes >= 2)
            {
                self.failed = true;
                return Err(Error::new(EIO));
            }
        }
        self.disk.flush()
    }
}

fn add(fs: &mut Volume, name: &str, bytes: &[u8]) -> Result<TreePtr<Node>> {
    fs.tx(|tx| {
        let file = tx.create_node(TreePtr::root(), name, MODE, NOW, 0)?.ptr();
        assert_eq!(tx.write_node(file, 0, bytes, NOW, 0)?, bytes.len());
        Ok(file)
    })
}

fn contents<D: Disk>(fs: &mut FileSystem<D>, files: &[(&str, &[u8])]) -> Result<bool> {
    fs.tx(|tx| {
        let mut names = Vec::new();
        tx.child_nodes(TreePtr::root(), &mut names)?;
        if names.len() != files.len() {
            return Ok(false);
        }
        for &(name, expected) in files {
            let node = tx.find_node(TreePtr::root(), name)?;
            let mut bytes = [0; MAX_BYTES + 1];
            let count = tx.read_node(node.ptr(), 0, &mut bytes, NOW, 0)?;
            if &bytes[..count] != expected {
                return Ok(false);
            }
        }
        Ok(true)
    })
}

fn recovered(
    media: &[u8],
    password: Option<&[u8]>,
    generation: u64,
    files: &[(&str, &[u8])],
) -> Result<bool> {
    let disk = View::new(media, None, Default::default());
    let mut fs = FileSystem::open(disk, password, None, false)?;
    fs.access = Access::ReadOnly;
    Ok(fs.header.generation() == generation && contents(&mut fs, files)?)
}

fn complete(media: &[u8], password: Option<&[u8]>, old: usize, files: &[(&str, &[u8])]) -> bool {
    let disk = View::new(media, None, Default::default());
    FileSystem::open(disk, password, None, false).is_ok_and(|mut fs| {
        fs.access = Access::ReadOnly;
        (old..=files.len()).any(|count| contents(&mut fs, &files[..count]).unwrap_or(false))
    })
}

fn replay(mut media: Vec<u8>, events: Vec<Event>, mut check: impl FnMut(&[u8])) {
    check(&media);
    for event in events {
        if let Event::Write(pending) = event {
            let start = pending.block as usize * BLOCK;
            media[start..start + BLOCK].copy_from_slice(&pending.data[..]);
            check(&media);
        }
    }
}

#[derive(Default, Debug)]
struct Stats {
    cases: usize,
    failed: usize,
    cuts: usize,
    wrong: usize,
    writes: usize,
    flushes: usize,
    old: usize,
    new: usize,
}

fn carries_on(seed: u64, password: Option<&[u8]>, fault: Fault, stats: &mut Stats) -> Result<()> {
    seed_entropy(seed);
    let mut rng = Rng::new(seed);
    let disk = Shared::new(vec![0; DISK_BYTES], fault, true);
    let mut fs = FileSystem::create(DiskCache::new(disk.clone()), password, NOW, 0)?;
    let mut bytes = [[0; BLOCK]; 3];
    bytes.iter_mut().for_each(|bytes| rng.fill(bytes));
    let names = ["older", "newer", "newest"];
    let files: Vec<_> = names
        .into_iter()
        .zip(bytes.iter().map(|bytes| bytes.as_slice()))
        .collect();
    add(&mut fs, files[0].0, files[0].1)?;
    let generation = fs.header.generation();
    disk.0.borrow_mut().armed = true;
    let failed = fs.tx(|tx| {
        if fault == Fault::Slots {
            tx.header_changed = true;
            return Ok(());
        }
        let file = tx
            .create_node(TreePtr::root(), files[1].0, MODE, NOW, 0)?
            .ptr();
        tx.write_node(file, 0, files[1].1, NOW, 0)?;
        if fault == Fault::Retried {
            assert_eq!(tx.sync(false).err().unwrap().errno, EIO);
            return tx.sync(false).map(|_| ());
        }
        tx.sync(false)?;
        tx.write_node(file, 0, files[2].1, NOW + 1, 0).map(|_| ())
    });
    let mut ok = disk.0.borrow().failed;
    ok &= match failed {
        Ok(()) => fault == Fault::Retried,
        Err(err) => fault != Fault::Retried && err.errno == EIO,
    };
    let old = if matches!(fault, Fault::Synced | Fault::Retried) {
        2
    } else {
        1
    };
    ok &= fs.header.generation() == generation + old as u64 - 1;
    ok &= !fs.access.is_read_only() && contents(&mut fs, &files[..old])?;
    let media = disk.media();
    disk.record();
    for &(name, bytes) in &files[old..] {
        ok &= add(&mut fs, name, bytes).is_ok();
    }
    ok &= fs.unmount().is_ok();
    replay(media, disk.events(), |media| {
        stats.cuts += 1;
        if !complete(media, password, old, &files) {
            stats.wrong += 1;
            ok = false;
        }
    });
    stats.cases += 1;
    stats.failed += usize::from(!ok);
    Ok(())
}

fn run(seed: u64, password: Option<&[u8]>, fault: Fault, stats: &mut Stats) -> Result<()> {
    seed_entropy(seed);
    let mut rng = Rng::new(seed);
    let keep = matches!(fault, Fault::Write | Fault::Short) || seed % 2 == 0;
    let disk = Shared::new(vec![0; DISK_BYTES], fault, keep);
    let mut fs = FileSystem::create(DiskCache::new(disk.clone()), password, NOW, 0)?;
    let mut older = vec![0; rng.range(1, MAX_BYTES as u64) as usize];
    let mut newer = vec![0; rng.range(1, MAX_BYTES as u64) as usize];
    rng.fill(&mut older);
    rng.fill(&mut newer);
    let ptr = add(&mut fs, "older", &older)?;
    while seed % 4 < 2 && fs.header.generation() < ALLOC_GC_THRESHOLD {
        fs.tx(|tx| {
            tx.header_changed = true;
            Ok(())
        })?;
    }
    let generation = fs.header.generation();
    let files = [("older", older.as_slice()), ("newer", newer.as_slice())];
    disk.0.borrow_mut().armed = true;
    let slot = ((generation + 1) % HEADER_RING) as usize * BLOCK;
    let header = disk.media()[slot..slot + BLOCK].to_vec();
    assert_eq!(add(&mut fs, "newer", &newer).err().unwrap().errno, EIO);
    assert!(disk.0.borrow().failed);
    let flushed = if matches!(fault, Fault::Write | Fault::Short) {
        1
    } else {
        2
    };
    assert_eq!(disk.0.borrow().flushes, flushed);
    let expected = if keep {
        stats.new += 1;
        &files[..]
    } else {
        stats.old += 1;
        &files[..1]
    };
    let mut media = disk.media();
    let before = disk.0.borrow().flushes;
    let mut ok = fs.access.is_read_only() && fs.header.generation() == generation;
    disk.record();
    ok &= contents(&mut fs, &files[..1])?;
    let write = fs.tx(|tx| tx.write_node(ptr, 0, &newer, NOW + 1, 0));
    ok &= write.err().is_some_and(|err| err.errno == EIO);
    let sync = fs.tx(|tx| tx.sync(false));
    ok &= sync.err().is_some_and(|err| err.errno == EIO);
    let cleanup = fs.cleanup();
    ok &= cleanup.err().is_some_and(|err| err.errno == EIO);
    ok &= fs.unmount().is_ok();
    let events = disk.events();
    let mut check = |media: &[u8]| {
        stats.cuts += 1;
        if !recovered(media, password, generation + u64::from(keep), expected).unwrap_or(false) {
            stats.wrong += 1;
            ok = false;
        }
    };
    check(&media);
    let mut writes = 0;
    for event in events {
        if let Event::Write(pending) = event {
            let start = pending.block as usize * BLOCK;
            media[start..start + BLOCK].copy_from_slice(&pending.data[..]);
            check(&media);
            writes += 1;
        }
    }
    assert!(media == disk.media());
    let flushes = disk.0.borrow().flushes - before;
    let mounted = Shared::new(media.clone(), fault, keep);
    mounted.record();
    FileSystem::open(DiskCache::new(mounted.clone()), password, None, true)?;
    media[slot..slot + BLOCK].copy_from_slice(&header);
    replay(media, mounted.events(), |media| {
        stats.cuts += 1;
        if !complete(media, password, 1, &files) {
            stats.wrong += 1;
            ok = false;
        }
    });
    stats.writes += writes;
    stats.flushes += flushes;
    stats.cases += 1;
    if !ok || writes != 0 || flushes != 0 {
        stats.failed += 1;
    }
    Ok(())
}

fn main() {
    let mut args = std::env::args().skip(1);
    let first: u64 = args.next().unwrap().parse().unwrap();
    let count: u64 = args.next().unwrap().parse().unwrap();
    assert!((1..=MAX_SEEDS).contains(&count));
    let end = first.checked_add(count).unwrap();
    let mut failures = 0;
    for password in [None, Some(b"simulation".as_slice())] {
        for fault in [
            Fault::Write,
            Fault::Flush,
            Fault::PersistentFlush,
            Fault::Short,
            Fault::ShortBlock,
            Fault::Slots,
            Fault::Synced,
            Fault::Retried,
        ] {
            let mut total = Stats::default();
            std::thread::scope(|scope| {
                let mut workers = Vec::new();
                for offset in 0..WORKERS.min(count) {
                    workers.push(scope.spawn(move || {
                        let mut stats = Stats::default();
                        for seed in (first + offset..end).step_by(WORKERS as usize) {
                            match fault {
                                Fault::ShortBlock
                                | Fault::Slots
                                | Fault::Synced
                                | Fault::Retried => carries_on(seed, password, fault, &mut stats),
                                _ => run(seed, password, fault, &mut stats),
                            }
                            .unwrap();
                        }
                        stats
                    }));
                }
                for worker in workers {
                    let stats = worker.join().unwrap();
                    total.cases += stats.cases;
                    total.failed += stats.failed;
                    total.cuts += stats.cuts;
                    total.wrong += stats.wrong;
                    total.writes += stats.writes;
                    total.flushes += stats.flushes;
                    total.old += stats.old;
                    total.new += stats.new;
                }
            });
            println!(
                "first={first} encrypted={} {fault:?} {total:?}",
                password.is_some()
            );
            assert_eq!(total.cases as u64, count);
            failures += total.failed;
        }
    }
    assert_eq!(failures, 0);
}
