use crate::{
    alloc::string::ToString,
    context::{contexts, file::FileDescLease, memory::AddrSpaceWrapper},
    scheme::{self, handles, KernelSchemes, SchemeId},
    sync::CleanLockToken,
    syscall::error::Result,
};
use alloc::{borrow::Cow, string::String, sync::Arc, vec::Vec};
use core::{fmt::Write, hash::Hash};
use hashbrown::{hash_map::Entry, HashMap};

#[derive(Debug)]
struct Ref<T>(Arc<T>);
impl<T> Hash for Ref<T> {
    fn hash<H: core::hash::Hasher>(&self, state: &mut H) {
        state.write_usize(Arc::as_ptr(&self.0) as usize);
    }
}
impl<T> PartialEq for Ref<T> {
    fn eq(&self, other: &Self) -> bool {
        Arc::as_ptr(&self.0) == Arc::as_ptr(&other.0)
    }
}
impl<T> Eq for Ref<T> {}

#[derive(Default)]
struct Descr {
    owners: HashMap<Ref<AddrSpaceWrapper>, String>,
    scheme: Cow<'static, str>,
    number: usize,
}

#[cfg_attr(not(feature = "sys_fdstat"), expect(dead_code))]
pub fn resource(caller_uid: u32, token: &mut CleanLockToken) -> Result<Vec<u8>> {
    let mut map = HashMap::<usize, (FileDescLease, Descr)>::new();
    let mut report = String::new();
    {
        let mut schemes_guard = handles().read(token.token());
        let (schemes, mut token) = schemes_guard.token_split();

        let mut contexts = contexts(token.token());
        let (contexts, mut token) = contexts.token_split();
        'contexts: for context in contexts.iter() {
            let mut context_guard = context.read(token.token());
            let (context, token) = context_guard.token_split();
            if !super::context_visible_to(context, caller_uid) {
                continue 'contexts;
            }
            let mut files_guard = context.files.read(token);
            let (files, mut token) = files_guard.token_split();
            writeln!(report, "'{}' {{", context.name).unwrap();

            let Some(a) = context.addr_space.clone() else {
                continue 'contexts;
            };

            files.for_each(|file_opt| {
                let Some(file) = file_opt else {
                    return;
                };
                writeln!(
                    report,
                    "\tS{}W{}",
                    Arc::strong_count(&file.description),
                    Arc::weak_count(&file.description)
                )
                .unwrap();

                let key = Arc::as_ptr(&file.description) as usize;
                let descr = match map.entry(key) {
                    Entry::Occupied(entry) => &mut entry.into_mut().1,
                    Entry::Vacant(entry) => {
                        &mut entry
                            .insert((
                                FileDescLease::from_description(file.description.clone()),
                                Descr::default(),
                            ))
                            .1
                    }
                };

                // TODO: could be done cleaner
                let scheme_id = file
                    .description
                    .read(token.token())
                    .scheme_ref
                    .upgrade()
                    .map_or(SchemeId::new(!0), |s| s.scheme_id());
                let scheme = schemes.get(&scheme_id);
                descr
                    .owners
                    .entry(Ref(a.clone()))
                    .or_insert(context.name.clone().to_string());
                descr.scheme = match scheme {
                    Some(scheme::Handle::SchemeCreationCapability) => {
                        "SchemeCreationCapability".into()
                    }
                    Some(scheme::Handle::Scheme(KernelSchemes::Global(g))) => g.as_str().into(),
                    Some(scheme::Handle::Scheme(KernelSchemes::User(scheme))) => {
                        format!("[user {:p}]", Arc::as_ptr(&scheme.inner)).into()
                    }
                    Some(scheme::Handle::Scheme(KernelSchemes::SchemeMgr)) => "SchemeMgr".into(),
                    _ => format!("[unknown {}]", scheme_id.0).into(),
                };
                descr.number = file.description.read(token.token()).number;
            });
            writeln!(report, "}}").unwrap();
        }
    }
    writeln!(report, "==========").unwrap();
    let mut singletons = 0;
    for (_, (lease, ma)) in map.iter() {
        if ma.owners.len() == 1 {
            singletons += 1;
        }
        writeln!(
            report,
            "{:p}: {:?}; {}:{}",
            lease.description(),
            ma.owners.values().cloned().collect::<Vec<_>>(),
            ma.scheme,
            ma.number,
        )
        .unwrap();
    }
    writeln!(report, "==========").unwrap();
    writeln!(
        report,
        "{} singletons out of {} total",
        singletons,
        map.len()
    )
    .unwrap();

    for (_, (lease, _)) in map.drain() {
        lease.release(token);
    }

    Ok(report.into())
}
