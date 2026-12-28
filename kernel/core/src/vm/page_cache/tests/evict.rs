// SPDX-License-Identifier: MPL-2.0

//! Tests for clean-page eviction and dirty-page retention during invalidation.
//!
//! Flushing supplies a clean page or an in-flight writeback as preparation;
//! these cases assert whether eviction removes or retains the cached data.

use alloc::vec;
use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

use aster_block::bio::BioStatus;
use ostd::{
    mm::{HasPaddr, VmIo},
    prelude::ktest,
};

use super::base::{self, IoCompletion, IoKind, MockPageCacheBackend};
use crate::{
    prelude::*,
    thread::Thread,
    vm::page_cache::{CachePageExt, VmoMapMode},
};

/// Leaves successfully written pages clean, unlocked, and eligible for eviction.
#[ktest]
fn reloads_clean_page() {
    let backend = MockPageCacheBackend::new(1);
    let page_cache = base::new_backend_page_cache(&backend, 1);
    let pattern = vec![0x45; PAGE_SIZE];
    page_cache.write_bytes(0, &pattern).unwrap();

    page_cache.flush_range(0..PAGE_SIZE).unwrap();

    assert_eq!(backend.write_count(0), 1);
    assert_eq!(backend.persisted_page_bytes(0), pattern);
    let (page, _) = page_cache
        .as_vmo()
        .try_commit_page(0, VmoMapMode::SharedRead)
        .unwrap();
    {
        let locked_page = page
            .try_lock_guard()
            .expect("completed page is still locked");
        assert!(locked_page.state().is_up_to_date());
        assert!(!locked_page.is_writing_back());
    }

    page_cache.evict_range(0..PAGE_SIZE).unwrap();
    let refreshed_pattern = vec![0x67; PAGE_SIZE];
    backend.set_persisted_page_bytes(0, &refreshed_pattern);
    let mut read_buffer = vec![0; PAGE_SIZE];
    page_cache.read_bytes(0, &mut read_buffer).unwrap();
    assert_eq!(backend.read_count(0), 1);
    assert_eq!(read_buffer, refreshed_pattern);
}

/// Retains a page re-dirtied before invalidation reaches its eviction step.
#[ktest]
fn invalidation_keeps_redirty() {
    let backend = MockPageCacheBackend::new(1);
    backend.set_completion(IoKind::Write, IoCompletion::Deferred);
    let page_cache = base::new_locked_backend_page_cache(&backend, 1);
    let vmo = page_cache.read().as_vmo().clone_handle();
    let first_pattern = vec![0x11; PAGE_SIZE];
    let latest_pattern = vec![0x33; PAGE_SIZE];
    page_cache.write().write_bytes(0, &first_pattern).unwrap();
    let (page, _) = vmo.try_commit_page(0, VmoMapMode::SharedRead).unwrap();

    let invalidate_thread = base::spawn_thread(page_cache.clone(), |page_cache| {
        page_cache.read().invalidate_range(0..PAGE_SIZE)
    });

    backend.wait_for_deferred_bios(IoKind::Write, 1);
    // A mapped store bypasses the outer lock while invalidation waits for I/O.
    base::write_first_page_via_vmo(&vmo, &latest_pattern);
    assert!(page.state().is_dirty());
    assert!(backend.complete_next_deferred_bio(IoKind::Write, BioStatus::Complete));
    assert!(invalidate_thread.join().is_ok());
    {
        let locked_page = page.lock_guard();
        assert!(locked_page.state().is_dirty());
        assert!(!locked_page.is_writing_back());
    }
    let mut read_buffer = vec![0; PAGE_SIZE];
    page_cache.read().read_bytes(0, &mut read_buffer).unwrap();
    assert_eq!(read_buffer, latest_pattern);
    assert_eq!(backend.read_count(0), 0);
    assert_eq!(backend.write_count(0), 1);

    // The page retained by invalidation must remain eligible for writeback.
    backend.set_completion(IoKind::Write, IoCompletion::Immediate);
    page_cache.read().flush_range(0..PAGE_SIZE).unwrap();
    assert_eq!(backend.write_count(0), 2);
    assert_eq!(backend.persisted_page_bytes(0), latest_pattern);
}

/// Blocks a `VmoMapMode::Private` fault on an evicted page instead of spinning.
#[ktest]
fn private_fault_waits_for_eviction() {
    let backend = MockPageCacheBackend::new(1);
    backend.set_completion(IoKind::Write, IoCompletion::Deferred);
    let page_cache = base::new_locked_backend_page_cache(&backend, 1);
    let vmo = page_cache.read().as_vmo().clone_handle();
    let initial = vec![0x11; PAGE_SIZE];
    let updated = vec![0x22; PAGE_SIZE];
    page_cache.write().write_bytes(0, &initial).unwrap();
    let (old_page, _) = vmo.try_commit_page(0, VmoMapMode::SharedRead).unwrap();
    let old_paddr = old_page.paddr();

    let flush_thread = base::spawn_thread(page_cache.clone(), |page_cache| {
        page_cache.read().flush_range(0..PAGE_SIZE)
    });
    backend.wait_for_deferred_bios(IoKind::Write, 1);
    base::wait_until(
        || backend.write_wait_count(0) >= 1,
        "flush did not reach writeback wait",
    );

    let evict_thread = base::spawn_thread(page_cache.clone(), |page_cache| {
        page_cache.read().evict_range(0..PAGE_SIZE)
    });
    base::wait_until(
        || old_page.state().is_evicted(),
        "evict did not mark the clean page as EVICTED",
    );

    let retries = Arc::new(AtomicUsize::new(0));
    let finished = Arc::new(AtomicBool::new(false));
    let retries_clone = retries.clone();
    let finished_clone = finished.clone();
    let fault_thread = base::spawn_thread(vmo.clone_handle(), move |vmo| {
        let mut attempts = 0usize;
        let page = loop {
            match vmo.try_commit_page(0, VmoMapMode::Private) {
                Ok((page, _)) => break Ok(page),
                Err(err) => {
                    let index = err.pending_index().unwrap();
                    attempts += 1;
                    retries_clone.store(attempts, Ordering::Release);
                    if attempts >= 16 {
                        break Err(errno!(EDEADLK, "private fault spun on evicted page"));
                    }
                    vmo.commit_on(index, VmoMapMode::Private).unwrap();
                }
            }
        };
        finished_clone.store(true, Ordering::Release);
        page
    });

    base::wait_until(
        || retries.load(Ordering::Acquire) >= 1,
        "private fault did not enter commit_on",
    );
    for _ in 0..64 {
        Thread::yield_now();
    }
    let retries_while_blocked = retries.load(Ordering::Acquire);
    let finished_early = finished.load(Ordering::Acquire);

    // Complete writeback and update persisted data so the retry reloads fresh bytes.
    assert!(backend.complete_next_deferred_bio(IoKind::Write, BioStatus::Complete));
    backend.set_persisted_page_bytes(0, &updated);
    assert!(flush_thread.join().is_ok());
    assert!(evict_thread.join().is_ok());
    let new_page = fault_thread.join().unwrap();

    assert!(!finished_early, "private fault did not wait for eviction");
    assert_eq!(retries_while_blocked, 1);
    assert_ne!(new_page.paddr(), old_paddr);
    assert_eq!(backend.read_count(0), 1);
    let mut read_back = vec![0; PAGE_SIZE];
    new_page.read_bytes(0, &mut read_back).unwrap();
    assert_eq!(read_back, updated);
}
