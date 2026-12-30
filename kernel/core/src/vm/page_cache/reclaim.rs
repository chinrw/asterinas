// SPDX-License-Identifier: MPL-2.0

//! Background reclamation of file-cache pages using second chance.
//!
//! A worker periodically checks free memory. Below a low watermark, it reclaims
//! eligible clean, unmapped pages in bounded scans, aiming to reach a higher watermark.
//!
//! Two queues separate scan rounds: `current` holds candidates for this round,
//! while new pages and retained candidates enter `next`.
//! When `current` is empty, the queues swap.
//!
//! New pages and cache accesses set a reference bit.
//! Scanning an eligible page with this bit set clears it and keeps the page for
//! another round; a page with the bit clear is reclaimed.
//! This gives recently accessed pages a second chance to stay cached.
//!
//! For eligible pages (`*` marks a set reference bit):
//! ```text
//! current [A*, B, C*] -> reclaim B; next [A, C]
//! access A            -> next [A*, C]
//! next round [A*, C]  -> reclaim C; next [A]
//! ```

use core::time::Duration;

use ostd::{
    mm::frame::linked_list::SharedFrameList,
    sync::{LocalIrqDisabled, Waiter},
};

use super::{CachePage, CachePageExt, CachePageMeta, Vmo, vmo::ReclaimResult};
use crate::{
    prelude::*,
    thread::{Thread, kernel_thread::ThreadOptions},
};

static ROOT: ReclaimDomain = ReclaimDomain::new();

const SCAN_PAGE_LIMIT: usize = 1024;

/// Starts the reclaim worker during initialization of the first kernel thread.
pub(in crate::vm) fn init_in_first_kthread() {
    ThreadOptions::new(worker).spawn();
}

/// Publishes a newly indexed page while its XArray lock is held.
pub(super) fn publish(page: &CachePage) {
    ROOT.publish(page);
}

/// Ends reclaim tracking, including if the scanner currently holds the page.
pub(super) fn cancel(page: &CachePage) {
    ROOT.cancel(page);
}

fn worker() {
    // Start below 10% and stop at 12.5% to avoid repeatedly toggling reclaim near
    // one threshold. Both watermarks include CPU-local free memory.
    const LOW_WATERMARK_DIVISOR: usize = 10;
    const HIGH_WATERMARK_DIVISOR: usize = 8;
    let total_size = crate::vm::mem_total();
    let low_watermark = total_size / LOW_WATERMARK_DIVISOR;
    let high_watermark = total_size / HIGH_WATERMARK_DIVISOR;
    let (sleep_waiter, _) = Waiter::new_pair();

    loop {
        const CHECK_INTERVAL: Duration = Duration::from_millis(100);
        let _ = sleep_waiter.wait_until_or_timeout(|| -> Option<()> { None }, &CHECK_INTERVAL);
        // Reading the total sums per-CPU counters, so keep it off the page-publication path.
        if osdk_frame_allocator::load_total_free_size() >= low_watermark {
            continue;
        }

        ROOT.reclaim_while(
            || osdk_frame_allocator::load_total_free_size() < high_watermark,
            ReclaimDomain::scan,
        );
    }
}

/// Candidate queues and second-chance scan coordination.
struct ReclaimDomain {
    queues: SpinLock<Queues, LocalIrqDisabled>,
}

struct Queues {
    current: SharedFrameList<CachePageMeta>,
    next: SharedFrameList<CachePageMeta>,
}

#[derive(Default)]
struct ScanResult {
    inspected: usize,
    made_progress: bool,
    round_started: bool,
    round_finished: bool,
}

impl ReclaimDomain {
    const fn new() -> Self {
        Self {
            queues: SpinLock::new(Queues {
                current: SharedFrameList::new(),
                next: SharedFrameList::new(),
            }),
        }
    }

    fn publish(&self, page: &CachePage) {
        page.metadata().mark_referenced();
        self.put_back(page.clone());
    }

    fn cancel(&self, page: &CachePage) {
        let removed = {
            let mut queues = self.queues.lock();
            page.metadata().cancel_reclaim();
            queues
                .current
                .remove(page)
                .or_else(|| queues.next.remove(page))
        };
        drop(removed);
    }

    fn put_back(&self, page: CachePage) {
        let rejected = {
            let mut queues = self.queues.lock();
            if page.metadata().is_cancelled() {
                Some(page)
            } else {
                queues.next.push_back(page).err()
            }
        };
        drop(rejected);
    }

    /// Runs one bounded reclaim cycle while `needs_reclaim_fn` returns `true`,
    /// stopping early if the inspection budget runs out or a full round makes no progress.
    fn reclaim_while(
        &self,
        mut needs_reclaim_fn: impl FnMut() -> bool,
        mut scan_fn: impl FnMut(&Self) -> ScanResult,
    ) -> usize {
        const MAX_PAGES_INSPECTED_PER_CHECK: usize = 32 * SCAN_PAGE_LIMIT;
        let mut inspected = 0;
        // A wakeup may resume an unfinished round in `current`, so draining an
        // inherited tail alone does not prove a full round made no progress.
        let mut should_scan_next = true;
        while inspected < MAX_PAGES_INSPECTED_PER_CHECK && needs_reclaim_fn() {
            let scan = scan_fn(self);
            if scan.inspected == 0 {
                break;
            }
            inspected += scan.inspected;
            if scan.round_started {
                should_scan_next = false;
            }
            should_scan_next |= scan.made_progress;
            if scan.round_finished && !should_scan_next {
                break;
            }
            Thread::yield_now();
        }
        inspected
    }

    /// Inspects part of one round. Only the worker may scan the root domain.
    fn scan(&self) -> ScanResult {
        const SCAN_TIME_LIMIT: Duration = Duration::from_millis(2);
        let start = aster_time::read_monotonic_time();
        self.scan_until(|| {
            aster_time::read_monotonic_time().saturating_sub(start) >= SCAN_TIME_LIMIT
        })
    }

    fn scan_until(&self, mut should_stop_fn: impl FnMut() -> bool) -> ScanResult {
        let mut result = ScanResult::default();
        while result.inspected < SCAN_PAGE_LIMIT {
            // Inspect at least one candidate before checking the stop condition so
            // an early budget expiry cannot look like empty queues or livelock.
            if result.inspected > 0 && should_stop_fn() {
                break;
            }
            // Swap and pop the first candidate under one lock so concurrent
            // cancellations cannot empty `current` between the two steps.
            let page = {
                let mut queues = self.queues.lock();
                if result.inspected == 0 && queues.current.is_empty() {
                    let Queues { current, next } = &mut *queues;
                    core::mem::swap(current, next);
                    result.round_started = !current.is_empty();
                }
                queues.current.pop_front()
            };
            let Some(page) = page else {
                result.round_finished = true;
                return result;
            };
            let mut candidate = PageRequeueGuard {
                domain: self,
                page: Some(page),
            };
            result.inspected += 1;

            let page = candidate.page.as_ref().unwrap();
            let outcome = page
                .metadata()
                .owner()
                .upgrade()
                .as_ref()
                .and_then(Vmo::as_backed_vmo)
                .map_or(ReclaimResult::Stale, |vmo| vmo.try_reclaim_page(page));
            match outcome {
                ReclaimResult::Removed | ReclaimResult::Stale => {
                    // Also prevents a stale isolated page from ever being republished.
                    self.cancel(page);
                    candidate.page.take();
                    result.made_progress = true;
                }
                ReclaimResult::Referenced => result.made_progress = true,
                ReclaimResult::Mapped | ReclaimResult::Busy => (),
            }
        }
        result.round_finished = self.queues.lock().current.is_empty();
        result
    }
}

/// A guard that requeues its page on drop unless the page is taken.
struct PageRequeueGuard<'a> {
    domain: &'a ReclaimDomain,
    page: Option<CachePage>,
}

impl Drop for PageRequeueGuard<'_> {
    fn drop(&mut self) {
        if let Some(page) = self.page.take() {
            self.domain.put_back(page);
        }
    }
}

#[cfg(ktest)]
mod tests {
    use ostd::prelude::ktest;

    use super::*;
    use crate::vm::{
        page_cache::{VmoMapMode, tests as cache_tests},
        vmar::{MmapMode, RmapEntry},
    };

    /// Indexes a fresh page in `vmo` and publishes it only to `domain`.
    fn add_page(domain: &ReclaimDomain, vmo: &Arc<Vmo>, index: usize) -> CachePage {
        let page = vmo.alloc_uninit(index).unwrap();
        {
            let mut pages = vmo.pages.lock();
            pages.store(index as u64, page.clone());
            domain.publish(&page);
        }
        page
    }

    #[ktest]
    fn expired_scan_still_inspects_one_page() {
        let empty = ReclaimDomain::new();
        assert_eq!(empty.reclaim_while(|| true, |d| d.scan_until(|| false)), 0);

        let (cache, _backend) = cache_tests::new_test_cache(2);
        let domain = ReclaimDomain::new();
        let vmo = cache.as_vmo();
        let pages = [add_page(&domain, vmo, 0), add_page(&domain, vmo, 1)];
        vmo.commit_on(0, VmoMapMode::SharedRead).unwrap();
        vmo.commit_on(1, VmoMapMode::SharedRead).unwrap();

        let mut batches = 0;
        let inspected = domain.reclaim_while(
            || !pages[1].state().is_evicted(),
            |domain| {
                batches += 1;
                domain.scan_until(|| true)
            },
        );

        assert_eq!(batches, 4);
        assert_eq!(inspected, 4);
        assert!(pages[0].state().is_evicted());
        assert!(pages[1].state().is_evicted());
    }

    #[ktest]
    fn reclaim_continues_past_inherited_unreclaimable_tail() {
        let (cache, _backend) = cache_tests::new_test_cache(3);
        let domain = ReclaimDomain::new();
        let vmo = cache.as_vmo();
        let page0 = add_page(&domain, vmo, 0);
        let page1 = add_page(&domain, vmo, 1);
        let page2 = add_page(&domain, vmo, 2);
        vmo.commit_on(1, VmoMapMode::SharedRead).unwrap();
        vmo.rmap().lock().insert(
            Weak::new(),
            RmapEntry {
                vaddr: 0,
                offset: PAGE_SIZE,
                size: PAGE_SIZE,
                map_mode: MmapMode::Shared,
            },
        );
        vmo.commit_on(2, VmoMapMode::SharedWrite).unwrap();

        // Stop the first cycle after inspecting uninitialized `page0`, leaving a
        // zero-progress `[Mapped, Busy]` tail in `current`.
        let mut ran_once = false;
        let first = domain.reclaim_while(
            || !core::mem::replace(&mut ran_once, true),
            |domain| domain.scan_until(|| true),
        );
        assert_eq!(first, 1);

        // Make `page0` clean in `next` without republishing it.
        vmo.commit_on(0, VmoMapMode::SharedRead).unwrap();

        // Drain the leftover tail across multiple batches and evict `page0`.
        domain.reclaim_while(
            || !page0.state().is_evicted(),
            |domain| domain.scan_until(|| true),
        );
        assert!(page0.state().is_evicted());
        assert!(!page1.state().is_evicted());
        assert!(page2.state().is_dirty());
    }

    #[ktest]
    fn reclaim_stops_after_unproductive_full_round_and_resets_on_swap() {
        let (cache, _backend) = cache_tests::new_test_cache(3);
        let domain = ReclaimDomain::new();
        let vmo = cache.as_vmo();
        let pages = [
            add_page(&domain, vmo, 0),
            add_page(&domain, vmo, 1),
            add_page(&domain, vmo, 2),
        ];

        // A full round of uninitialized (`Busy`) pages stops after one pass.
        assert_eq!(domain.reclaim_while(|| true, |d| d.scan_until(|| false)), 3);

        // An inherited two-page tail drains first, then one full round stops.
        let mut ran_once = false;
        assert_eq!(
            domain.reclaim_while(
                || !core::mem::replace(&mut ran_once, true),
                |domain| domain.scan_until(|| true),
            ),
            1
        );
        assert_eq!(domain.reclaim_while(|| true, |d| d.scan_until(|| false)), 5);
        assert!(pages.iter().all(|page| !page.state().is_evicted()));

        // Cancelling the remaining candidate between batches triggers a swap
        // whose fresh busy-only round must not inherit the prior round's progress.
        let (cache2, _backend2) = cache_tests::new_test_cache(3);
        let domain2 = ReclaimDomain::new();
        let vmo2 = cache2.as_vmo();
        let clean = add_page(&domain2, vmo2, 0);
        let busy = add_page(&domain2, vmo2, 1);
        let cancelled = add_page(&domain2, vmo2, 2);
        vmo2.commit_on(0, VmoMapMode::SharedRead).unwrap();
        assert!(clean.metadata().take_referenced());

        let mut batch1_checks = 0;
        let inspected = domain2.reclaim_while(
            || {
                if clean.state().is_evicted() && !cancelled.metadata().is_cancelled() {
                    domain2.cancel(&cancelled);
                }
                true
            },
            |domain| {
                domain.scan_until(|| {
                    if batch1_checks < 2 {
                        batch1_checks += 1;
                        batch1_checks == 2
                    } else {
                        false
                    }
                })
            },
        );
        assert_eq!(inspected, 3);
        assert!(clean.state().is_evicted());
        assert!(cancelled.metadata().is_cancelled());
        assert!(!busy.state().is_evicted());
    }

    #[ktest]
    fn stale_removals_count_as_round_progress() {
        let (stale_cache, stale_backend) = cache_tests::new_test_cache(2);
        let (live_cache, _live_backend) = cache_tests::new_test_cache(1);
        let domain = ReclaimDomain::new();
        let stale_pages = [
            add_page(&domain, stale_cache.as_vmo(), 0),
            add_page(&domain, stale_cache.as_vmo(), 1),
        ];
        // Expiring the backend makes queued pages stale without cancelling them.
        drop(stale_backend);

        let live_vmo = live_cache.as_vmo();
        let mut live_page = None;
        let mut batches = 0;
        domain.reclaim_while(
            || {
                if stale_pages[0].metadata().is_cancelled() && live_page.is_none() {
                    let page = add_page(&domain, live_vmo, 0);
                    live_vmo.commit_on(0, VmoMapMode::SharedRead).unwrap();
                    live_page = Some(page);
                }
                live_page
                    .as_ref()
                    .is_none_or(|page| !page.state().is_evicted())
            },
            |domain| {
                batches += 1;
                let stop_after_first = batches == 1;
                domain.scan_until(|| stop_after_first)
            },
        );

        assert!(stale_pages[0].metadata().is_cancelled());
        assert!(stale_pages[1].metadata().is_cancelled());
        assert!(live_page.unwrap().state().is_evicted());
    }
}
