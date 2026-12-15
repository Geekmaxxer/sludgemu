#pragma once

#include "gpu/gpu.h"
#include "gpu/gpu_ring.h"

// Eager units: pages of title memory the CPU keeps reaching while GPU work writes them (layout of what
// translated programs see in shader/translate.h, SHADER_EAGER_OFFSET).
//
// The page tables serve memory GPU work writes from video memory tiles, and give the CPU a written page
// back by copying its tile back when the CPU reaches it (taking it first: see gpu/page_tables.cpp). Most
// such pages the CPU never touches; a few it reaches all the time, and each of those copies back waits for
// the work that may have written the page. Those become eager: never taken from the CPU, their tiles are
// kept in step both ways on the GPU's timeline instead.
// - GPU writes: translated stores and atomics note the dwords they write in the unit's slot (a bit per
//   dword); before every signal of a queue (which is how the title learns work is done, see
//   hle/d3d12/command_queue.cpp), a flush pass on that queue copies the noted dwords from the tile to title
//   memory, through a window over it, and clears them.
// - CPU writes: watched as for any page with a tile; at the next submission, the page tables' queue syncs
//   the tile and title memory (gpu/shaders/eager.hlsl cs_sync): against a snapshot of what both last
//   agreed on, dwords title memory changed go to the tile and dwords the tile changed to title memory.
// Only memory whose GPU writes all come from translated stores through descriptors can be eager: root views,
// copies, clears and other writes the GPU makes on our behalf note nothing (the page tables keep such pages
// lazy, see gpu_page_tables_tracked_writes).

// Makes the slot table and the passes; once, after gpu_directory_init. Logged and left without on failure
// (no unit is ever made eager then).
void gpu_eager_init();

// Whether units can be made eager.
bool gpu_eager_available();

// No unit is made eager from now on (gpu_eager_add refuses). Returns the title addresses of the pages
// eager now (at most `max`, into `pages`), which the caller makes lazy again; flushes go on for what work
// submitted until then writes.
u32 gpu_eager_stop(u64* pages, u32 max);

// For the page tables, under their lock. Makes the page at title address `page` (64 KiB aligned) eager,
// with its tile at desktop GPU address `tile` and title memory at desktop GPU address `window` (`hold`, if
// not null, a reference on the window's buffer, released once the slot is retired). `contents`: what
// title memory holds now (64 KiB, the tile as copied back). Work already handed to the queues may still
// write the tile without noting it: once it is done, the page is synced. Returns the slot + 1, or 0 when
// there is none free (the reference is released then).
u32 gpu_eager_add(u64 page, u64 tile, u64 window, ID3D12Resource* hold, const void* contents);
// The unit is lazy again: its entry goes at the next gpu_eager_record, and its slot keeps carrying what work
// submitted until then writes, until that work is done.
void gpu_eager_remove(u32 slot);
// The CPU wrote the unit in `slot` since the last flush of the page tables: it is synced with the next
// gpu_eager_record (instead of an upload).
void gpu_eager_merge(u32 slot);

// For the page tables' flush: whether gpu_eager_record has anything to record.
bool gpu_eager_pending();
// Records on the page tables' list (a compute list) what changed in the tables and the merges asked for,
// staged in `staging`. Returns whether it recorded anything.
bool gpu_eager_record(ID3D12GraphicsCommandList* list, GpuRing* staging);

// Records the flush pass on `list` (a direct or compute list, with nothing bound that the caller needs
// afterwards, unpredicated): every noted dword of every eager unit, from its tile to title memory. Slots
// made eager after recording are flushed too (the pass looks at every slot). `queue`: the queue slot the
// list goes to, whose scratch holds the pass's records; or with `scratch`, gpu_eager_flush_bytes() bytes
// at `offset` there (a list that doesn't know its queue yet). Returns whether it recorded anything.
bool gpu_eager_record_flush(ID3D12GraphicsCommandList7* list, u32 queue);
bool gpu_eager_record_flush_at(ID3D12GraphicsCommandList7* list, ID3D12Resource* scratch, u64 offset);
u64 gpu_eager_flush_bytes();

// Records on `list` (direct or compute, unpredicated, nothing bound the caller needs afterwards) a pass
// noting the dwords of [address, address + bytes) of title memory, written by the work recorded just
// before (a copy, a resolve: GPU writes no translated program notes), where they are in eager units.
// False where it recorded nothing: too large a write, which the caller treats as untracked
// (gpu_page_tables_note_untracked).
bool gpu_eager_record_mark(ID3D12GraphicsCommandList7* list, u64 address, u64 bytes);

// Counts for the periodic report.
struct EagerStats {
    u32 live;     // eager units
    u32 added;    // made eager since the last call
    u32 removed;  // made lazy again since the last call
    u32 merges;   // merges recorded since the last call
    u32 flushes;  // flush passes recorded since the last call
};
void gpu_eager_stats(EagerStats* out);
