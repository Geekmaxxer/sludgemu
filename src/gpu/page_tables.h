#pragma once

#include "gpu/gpu.h"

// GPU page tables over title memory (see docs/GPU_MEMORY.md).
//
// Title GPU addresses translate to segments: reserved buffers of 4 GiB starting every 2 GiB of title
// address space, whose pages are mapped to tiles of video memory. A tile belongs to the frame of
// physical memory behind the page (every address showing the frame shares it), or to the page itself in
// other graphics memory. Pages get tiles when a translation first reaches them, with the contents of
// title memory; CPU writes to them are uploaded before the next submission; pages GPU work may write are
// taken from the CPU after each submission and copied back when the CPU next touches them (once the work
// handed to the GPU since is done), and from then on uploads of them send only the dwords the CPU changed.
// Pages the title made GPU read-only are never taken: GPU work can't write them. A tile lasts
// while a segment page maps it: once the title maps its frame nowhere the page tables reach, it goes back
// to the pool, its contents first copied back to title memory if GPU work may have written them.

struct GpuAddress {
    // The segment (or window, for coherent access). Both allow unordered access: every view of title
    // buffer memory is an unordered access view (see BufferViewPlan in hle/d3d12/descriptor_shadow.h).
    ID3D12Resource* buffer;
    u64 offset;          // of the translated address within `buffer`
    u64 desktop_address; // desktop GPU address of the same memory
    u64 available;       // bytes from there the same translation reaches (at least the size asked for)
    bool permanent; // true if `buffer` lives for the process (page-table segment or physical chunk window)
};

enum GpuAccess {
    GPU_READ,  // the GPU only reads the memory
    GPU_WRITE, // GPU work may write it
};

void gpu_page_tables_init();

// GPU writes the translated programs note in eager units' bits (gpu/eager_units.h) are stores and atomics
// through descriptors: translations for descriptors' write views run in a PtTrackedWrites scope on their
// thread. Every other write translation (root views, copies, clears, writes made on our behalf) marks the
// pages it may reach as never eager, and makes eager units there lazy again.
void gpu_page_tables_tracked_writes(bool on);
// Marks [address, address + size) as reached by GPU writes that note nothing (see above), for writers
// translating in a tracked scope that then can't note what they wrote.
void gpu_page_tables_note_untracked(u64 address, u64 size);
struct PtTrackedWrites {
    PtTrackedWrites() { gpu_page_tables_tracked_writes(true); }
    ~PtTrackedWrites() { gpu_page_tables_tracked_writes(false); }
};

// Translates title GPU addresses [address, address + size). Fails (logged) if the range isn't graphics
// memory or reaches past a segment (accesses of up to 2 GiB always fit). Pages of the range not mapped
// in the title read as zero, as for the console's GPU.
// Ownership: a windowed route's private window carries the caller's own reference (see
// gpu_window.h); Release it if !permanent once consumed. Page-table segment results are permanent.
// `escape_window`: unaudited/raw VA publications (persistent state that cannot hold a window
// reference): the windowed route additionally marks the window escaped atomically (retained until
// mapping change). Tracked root/bundle paths leave it false and consume the lease into the segment.
// `reads_window`: on a GPU_READ translation, CPU-accessible memory that prefers windows is routed to a
// coherent GPU window (as for GPU_WRITE) without marking non-windowable page-table tiles writable.
// `pin_view`: for persistent descriptor-heap buffer views, atomically increments per-page view refcounts
// when served by a page-table segment (setting `*out_pt_pinned = true`). Unpinned pages return to unrouted
// state once unmapped so recycled streaming VAs are not re-tiled on subsequent texture mappings.
// `route_pin`: for unbounded non-owned consumers (raw shader pointers via gpu_page_tables_route, or
// allocator-less fallbacks), sets the sticky PT_ENTRY_ROUTE_PIN on every page served so such pages keep
// the armed (EMPTY/STALE) behaviour across unmap/remap cycles. Command-list recordings and buffer resources
// use lifetime-scoped `pin_view` pins instead.
bool gpu_translate(u64 address, u64 size, GpuAccess access, GpuAddress* out, bool* out_page_table = nullptr,
                   bool escape_window = false, bool reads_window = false, bool pin_view = false,
                   bool* out_pt_pinned = nullptr, bool route_pin = false);

// Acquires an additional per-page view pin over an already-pinned single-segment range [address, address +
// size). Returns false if the range is invalid or its segment does not exist.
bool gpu_page_tables_view_pin(u64 address, u64 size);

// Releases a per-page view pin acquired via gpu_translate(..., pin_view = true) over [address, address + size).
void gpu_page_tables_view_unpin(u64 address, u64 size);
// Releases `count` per-page view pins over [address, address + size) in one hierarchical walk.
void gpu_page_tables_view_unpin_n(u64 address, u64 size, u32 count);

enum GpuPtFastKind : u32 {
    GPU_PT_FAST_UNKNOWN = 0, // cold, stale, unmapped, partial-write, untracked write, or Dekker retry
    GPU_PT_FAST_READY = 1, // all pages page_ready_fast for `access`; `out` filled (and pinned by `pin_delta`)
    GPU_PT_FAST_WINDOW = 2, // all pages routed to PT_ENTRY_WINDOW
};

// Single-pass lock-free classification of [address, address + size) for descriptor mirroring.
// When every page is already ready for `access`, fills `*out`, acquires `pin_delta` (>= 0) view_refs
// pins with a Dekker re-check when `pin_delta > 0`, and returns GPU_PT_FAST_READY (guaranteed graphics
// memory; no locks taken). When every page is PT_ENTRY_WINDOW, returns GPU_PT_FAST_WINDOW. Otherwise
// returns GPU_PT_FAST_UNKNOWN (with no pins held) so the caller falls back to full gpu_translate().
GpuPtFastKind gpu_page_tables_classify_fast(u64 address, u64 size, GpuAccess access, LONG pin_delta,
                                            GpuAddress* out);

// Lock-free Dekker attempt to pin [address, address + size) if every page is already ready for `access`.
// Returns true if the pin was acquired and verified (filling `*out` when non-null); returns false (with no
// pin held) otherwise.
bool gpu_page_tables_try_pin(u64 address, u64 size, GpuAccess access, GpuAddress* out = nullptr);

// Increments (`add`) or decrements (`!add`) per-page view pins on `segment_buffer` over [offset, offset + size).
void gpu_page_tables_segment_pin(ID3D12Resource* segment_buffer, u64 offset, u64 size, bool add);

// Translates an address whose access has no stated size (root descriptors): windows reach the rest of
// their block anyway; through the page tables, the pages up to `reach` bytes on are mapped too, as far as
// the title's range goes. With `pin_view`, acquires one exact view_refs pin over the page-table span
// translated and returns its page-aligned [base, bytes) in `*out_pin_base` / `*out_pin_bytes`.
bool gpu_translate_reach(u64 address, u64 reach, GpuAccess access, GpuAddress* out,
                         bool escape_window = false, bool route_pin = false, bool* out_page_table = nullptr,
                         bool pin_view = false, u64* out_pin_base = nullptr, u64* out_pin_bytes = nullptr);

// Before a title submission on `queue`: maps pages translated since the last one and uploads what the
// CPU wrote, on the page tables' own queue, which `queue` then waits for, and takes from the CPU the
// pages GPU work may write. Call right before submitting the title's work.
void gpu_page_tables_submit(ID3D12CommandQueue* queue);
// Same as gpu_page_tables_submit, for callers that already called mem_poll_device_writes() before taking a lock.
void gpu_page_tables_submit_polled(ID3D12CommandQueue* queue);
// Same as gpu_page_tables_submit_polled, but skips draining concurrent watch-end reports when no
// direct page-table work is pending (used for later segments inside one submission or backlog drain
// after an initial gpu_page_tables_submit already published prior CPU writes: pages given back by
// on_taken(), translations, remaps, and directory updates still flush immediately).
void gpu_page_tables_submit_pending(ID3D12CommandQueue* queue);
// Waits `queue` on the most recent already-submitted page-table work without flushing pending work.
void gpu_page_tables_wait_submitted(ID3D12CommandQueue* queue);

// The CPU is about to release GPU work waiting on it (a counter store, a fence signal). Titles fill data
// after submitting the work that reads it, so what the CPU wrote before the release reaches the GPU's
// copies first: returns once it has. Call right before signalling the desktop fence.
void gpu_page_tables_release();

// Where the GPU reads [address, address + size) as it is now: through the page tables if they hold any
// of it (GPU work may have written their copy), else through a window over title memory if it is one
// block of it, nothing in it is pending (mem_any_pending) and, for physical memory, its chunk's window
// is already open. False otherwise (the caller reads title memory itself). When `allow_ro_pt` is false,
// read-only (never GPU-written) page-table tiles are skipped in favour of open windows or caller staging.
// For texture uploads. When `out_needs_flush` is non-null, it is set true only if the returned
// page-table translation requires a page-table flush before GPU reads (as opposed to already-clean,
// already-mapped tiles that only need gpu_page_tables_wait_submitted).
bool gpu_translate_current(u64 address, u64 size, GpuAddress* out, bool* out_page_table = nullptr,
                           bool allow_ro_pt = true, bool* out_needs_flush = nullptr);

// Whether any page of [address, address + size) could have been written by GPU work via page tables
// (PT_ENTRY_WRITABLE / UNIT_WRITABLE) or a GPU window (on this address or an alias of its frames).
bool gpu_page_tables_any_gpu_written(u64 address, u64 size);

// Whether a tile (including a frame alias) may contain data newer than the host copy.
// A writable tile stays suspect until a device overwrite or confirmed copyback.
bool gpu_page_tables_any_gpu_newer_tile(u64 address, u64 size);

// Lock-free check whether every page of [address, address + size) is already routed to PT_ENTRY_WINDOW.
bool gpu_page_tables_is_window(u64 address, u64 size);

// Lock-free check whether any page of [address, address + size) is mapped to a page-table tile in
// either segment covering it. Such a page's tile may hold GPU-written data newer than title memory
// (see gpu_page_tables_any_gpu_newer_tile, which takes the page-tables lock and must not be called
// under it or under the windows lock): callers that would widen a window over the range abandon the
// widening instead. Reads entries without the lock, so a tile being created concurrently may be
// missed or seen stale; the page-table checks on the serving paths still gate every access.
bool gpu_page_tables_any_tiled(u64 address, u64 size);

// Monotonic generation incremented whenever a windowed page range is demoted into page-table tiles.
u32 gpu_page_tables_demote_generation();

// Routes title page `address` (window or tiles, as for any access) so that the address directory has it
// from the next submission on: for pages only translated programs reach (gpu/address_directory.h). False if
// it isn't graphics memory.
bool gpu_page_tables_route(u64 address);

// Memory reports.
struct PageTableUsage {
    u64 tiles;       // bytes of tiles the page tables hold
    u64 frame_tiles; // of those, tiles of frames of physical memory
    u64 other_tiles; // and of pages of other graphics memory
    u64 unmapped;    // bytes of tiles nothing maps (going back to title memory; GPU-only memory between maps)
    u64 downloads;   // tiles copied back so far because the CPU touched a page GPU work may have written
    u64 returned;    // tiles copied back so far because nothing mapped them any more
};
void gpu_page_tables_usage(PageTableUsage* out);

// Non-blocking diagnostic dump of GPU page-table submission and fence state (for fatal crash logs).
void gpu_page_tables_dump();
