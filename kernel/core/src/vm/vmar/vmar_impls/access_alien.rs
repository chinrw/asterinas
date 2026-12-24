// SPDX-License-Identifier: MPL-2.0

//! This module enables access to a VMAR
//! from an [_alien thread_] (crate::process::posix_thread::alien_access),
//! which is a non-member of the owner process of the VMAR.

use align_ext::AlignExt;
use ostd::{
    mm::{PageFlags, UFrame, io::util::HasVmReaderWriter, vm_space::VmQueriedItem},
    task::disable_preempt,
};

use super::{Interval, RssDelta, Vmar, is_userspace_vaddr};
use crate::{
    prelude::*,
    vm::vmar::{PageFaultInfo, is_userspace_vaddr_range},
};

/// A reusable single-page staging buffer for fallible alien transfers.
///
/// Copying between caller buffers and the staging buffer runs in sleepable
/// context, while the target frame is accessed infallibly under the page-table
/// cursor lock.
enum StagingBuf {
    Inline([u8; Self::INLINE_CAP]),
    Heap(Box<[u8]>),
}

impl StagingBuf {
    const INLINE_CAP: usize = 64;

    fn new(max_chunk_len: usize) -> Self {
        if max_chunk_len <= Self::INLINE_CAP {
            Self::Inline([0; Self::INLINE_CAP])
        } else {
            Self::Heap(vec![0; max_chunk_len].into_boxed_slice())
        }
    }

    fn as_slice(&self, len: usize) -> &[u8] {
        match self {
            Self::Inline(buf) => &buf[..len],
            Self::Heap(buf) => &buf[..len],
        }
    }

    fn as_mut_slice(&mut self, len: usize) -> &mut [u8] {
        match self {
            Self::Inline(buf) => &mut buf[..len],
            Self::Heap(buf) => &mut buf[..len],
        }
    }
}

impl Vmar {
    /// Reads memory in the context of an alien thread.
    ///
    /// This method reads until one of the conditions is met:
    /// 1. The writer has no available space.
    /// 2. Reading from the process user space or writing to the writer encounters some error.
    ///
    /// On success, the number of bytes read is returned;
    /// On error, both the error and the number of bytes read so far are returned.
    ///
    /// The `VmSpace` of the process is not required to be activated on the current CPU.
    pub(crate) fn read_alien(
        &self,
        vaddr: Vaddr,
        writer: &mut VmWriter,
    ) -> Result<usize, (Error, usize)> {
        let len = writer.avail();
        let mut staging: Option<StagingBuf> = None;

        Self::access_alien_chunks(vaddr, len, |page_va, skip_offset, chunk_len| {
            let buf = staging.get_or_insert_with(|| StagingBuf::new(len.min(PAGE_SIZE)));
            let slice = buf.as_mut_slice(chunk_len);
            self.access_alien_page(page_va, PageFlags::R, |frame| {
                let mut reader = frame.reader();
                reader.skip(skip_offset);
                let mut staged_writer = VmWriter::from(slice);
                reader.read(&mut staged_writer);
            })
            .map_err(|err| (err, 0))?;

            let mut staged_reader = VmReader::from(buf.as_slice(chunk_len));
            let n = staged_reader
                .read_fallible(writer)
                .map_err(|(err, n)| (err.into(), n))?;
            debug_assert_eq!(n, chunk_len);
            Ok(())
        })
    }

    /// Writes memory in the context of an alien thread.
    ///
    /// This method writes until one of the conditions is met:
    /// 1. The reader has no remaining data.
    /// 2. Reading from the reader or writing to the process user space encounters some error.
    ///
    /// On success, the number of bytes written is returned;
    /// On error, both the error and the number of bytes written so far are returned.
    ///
    /// The `VmSpace` of the process is not required to be activated on the current CPU.
    pub(crate) fn write_alien(
        &self,
        vaddr: Vaddr,
        reader: &mut VmReader,
    ) -> Result<usize, (Error, usize)> {
        let len = reader.remain();
        let mut staging: Option<StagingBuf> = None;

        Self::access_alien_chunks(vaddr, len, |page_va, skip_offset, chunk_len| {
            let buf = staging.get_or_insert_with(|| StagingBuf::new(len.min(PAGE_SIZE)));

            // Stage from a cloned reader so `reader` only advances once the
            // target page update succeeds under the page-table cursor lock.
            let mut src = reader.clone();
            src.limit(chunk_len);
            let mut staged_writer = VmWriter::from(buf.as_mut_slice(chunk_len));
            let (staged_len, src_err) = match staged_writer.write_fallible(&mut src) {
                Ok(n) => (n, None),
                Err((err, n)) => (n, Some(err)),
            };
            if staged_len == 0 {
                let err = src_err.expect("non-empty chunk copied zero bytes without error");
                return Err((err.into(), 0));
            }

            let staged_slice = buf.as_slice(staged_len);
            self.access_alien_page(page_va, PageFlags::W, |frame| {
                let mut writer = frame.writer();
                writer.skip(skip_offset);
                let mut staged_reader = VmReader::from(staged_slice);
                writer.write(&mut staged_reader);
            })
            .map_err(|err| (err, 0))?;

            reader.skip(staged_len);
            if let Some(err) = src_err {
                return Err((err.into(), staged_len));
            }
            debug_assert_eq!(staged_len, chunk_len);
            Ok(())
        })
    }

    /// Writes zeros in the context of an alien thread.
    ///
    /// This method writes at most `len` bytes of zeros to the process user space.
    /// On success, the number of bytes written is returned; on error, both the
    /// error and the number of bytes written so far are returned.
    ///
    /// The `VmSpace` of the process is not required to be activated on the current CPU.
    pub(crate) fn fill_zeros_alien(
        &self,
        vaddr: Vaddr,
        len: usize,
    ) -> Result<usize, (Error, usize)> {
        Self::access_alien_chunks(vaddr, len, |page_va, skip_offset, chunk_len| {
            self.access_alien_page(page_va, PageFlags::W, |frame| {
                let mut writer = frame.writer();
                writer.skip(skip_offset);
                writer.fill_zeros(chunk_len);
            })
            .map_err(|err| (err, 0))?;
            Ok(())
        })
    }

    /// Splits `vaddr..vaddr + len` into per-page chunks and invokes `chunk_fn`
    /// on each `(page_va, skip_offset, chunk_len)`.
    ///
    /// Returning `Ok(())` indicates all `chunk_len` bytes were transferred;
    /// returning `Err((err, n))` stops iteration and reports `bytes + n`.
    fn access_alien_chunks<F>(
        vaddr: Vaddr,
        len: usize,
        mut chunk_fn: F,
    ) -> Result<usize, (Error, usize)>
    where
        F: FnMut(Vaddr, usize, usize) -> Result<(), (Error, usize)>,
    {
        if len == 0 {
            return Ok(0);
        }

        if !is_userspace_vaddr_range(vaddr, len) {
            return Err((errno!(EINVAL, "the address range is not in userspace"), 0));
        }

        let range = vaddr.align_down(PAGE_SIZE)..(vaddr + len).align_up(PAGE_SIZE);
        let mut current_va = range.start;
        let mut bytes = 0;

        while current_va < range.end {
            let skip_offset = if current_va == range.start {
                vaddr - range.start
            } else {
                0
            };
            let chunk_len = (PAGE_SIZE - skip_offset).min(len - bytes);

            match chunk_fn(current_va, skip_offset, chunk_len) {
                Ok(()) => bytes += chunk_len,
                Err((err, n)) => return Err((err, bytes + n)),
            }

            current_va += PAGE_SIZE;
        }

        Ok(bytes)
    }

    /// Resolves the page at `vaddr` and runs `access_fn` under the page-table
    /// cursor lock.
    ///
    /// See [`VmMapping::resolve_alien_page`] for the `access_fn` contract.
    fn access_alien_page(
        &self,
        vaddr: Vaddr,
        required_page_flags: PageFlags,
        access_fn: impl FnOnce(&UFrame),
    ) -> Result<()> {
        debug_assert!(is_userspace_vaddr(vaddr) && vaddr.is_multiple_of(PAGE_SIZE));

        let vmspace = self.vm_space();
        {
            let preempt_guard = disable_preempt();
            let mut cursor = vmspace.cursor(&preempt_guard, &(vaddr..vaddr + PAGE_SIZE))?;

            match cursor.query()?.1 {
                Some(VmQueriedItem::MappedRam { frame, prop })
                    if prop.flags.contains(required_page_flags) =>
                {
                    access_fn(&frame);
                    return Ok(());
                }
                Some(VmQueriedItem::MappedIoMem { .. }) => {
                    return Err(errno!(
                        EOPNOTSUPP,
                        "accessing alien MMIO memory is not supported currently"
                    ));
                }
                Some(VmQueriedItem::MappedRam { .. }) | None => (),
            }
        }

        // Fall back to resolving the page under the VMAR read lock so forced
        // accesses on restricted mappings access the frame directly under the
        // cursor lock without widening PTE flags.
        let inner = self.inner.read();
        let Some(vm_mapping) = inner.vm_mappings.find_one(&vaddr) else {
            return Err(errno!(
                EACCES,
                "no VM mappings contain the page fault address"
            ));
        };
        debug_assert!(vm_mapping.range().contains(&vaddr));

        let page_fault_info = PageFaultInfo::new(vaddr, required_page_flags.into()).force();
        let mut rss_delta = RssDelta::new(self);
        vm_mapping.resolve_alien_page(vmspace, &page_fault_info, &mut rss_delta, access_fn)
    }
}
