// SPDX-License-Identifier: MPL-2.0

//! Tests for buffered I/O and page-cache commit, resize, flush, eviction, and readahead.
//!
//! See `README.md` for coverage boundaries and the guide to adding tests.

use alloc::sync::Arc;

use super::{PageCache, PageCacheBackend};

mod base;
mod buffered_io;
mod commit;
mod evict;
mod flush;
mod readahead;
mod reclaim;
mod resize;

/// Creates a backed page cache and retains a strong reference to its mock backend.
pub(super) fn new_test_cache(num_pages: usize) -> (PageCache, Arc<dyn PageCacheBackend>) {
    let backend = base::MockPageCacheBackend::new(num_pages);
    (base::new_backend_page_cache(&backend, num_pages), backend)
}
