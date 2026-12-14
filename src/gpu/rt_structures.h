#pragma once

#include "gpu/gpu.h"

// Desktop acceleration structures for the title's (hle/d3d12/bvh_builder.cpp). The console builder writes
// structures into title memory, in the console GPU's format; desktop GPUs build their own, which must live in
// buffers of their own (made for acceleration structures). So each title structure address has a desktop
// structure here, kept while the title builds or copies into that address again, and dropped when a build
// or copy writes over its title memory (title structures can't overlap while both are in use).
//
// Title shaders find the desktop structures through the address directory (gpu/address_directory.h): lifted
// ray queries look top-level ones up by title address, and the instance pass below bottom-level ones.
//
// A bottom-level structure is also dropped when the memory mapping its title memory changes under it (see
// rt_structures_init): the instance pass names bottom-level structures from the directory's bottom table,
// which is uploaded before the submission that runs it, so a top-level build submitted afterwards leaves
// its instances out instead of reading the old location. Top-level
// structures are not dropped that way: their table entries change only in queue order on the lists that
// build them (gpu_directory_record_structure), and a top-level build bakes the desktop locations and node
// addresses of the bottom-level structures it instances. Already-submitted work naming a dropped bottom
// through a live top still reads its old memory safely — that memory is reused only once the GPU is done
// with the work submitted until the drop was retired (rt_structures_submitted) — and, as on console (where
// tracing resolves a bottom-level structure by its title address at trace time), the title traces a
// top-level structure only while the title memory of the bottom-level ones it instances is still mapped.
//
// Desktop structures are suballocated from large buffers of video memory; memory a dropped structure held
// is reused once the GPU is done with the work submitted until it was dropped.

// Registers the memory-mapping listener that drops bottom-level structures whose title memory is unmapped
// or remapped. Called at device creation, before any structure can be targeted (structures are only made
// through lists of that device): registering there, rather than lazily on first use, keeps publication of
// the listener ahead of every insert it must not miss. Safe to call more than once.
void rt_structures_init();

// The end of [address, address + bytes), saturated: an overflowing range ends at the top of the address
// space instead of wrapping below its start.
inline u64 rt_structure_end(u64 address, u64 bytes) {
    u64 end = address + bytes;
    return end < address ? ~0ull : end;
}

// Whether [address, address + bytes) overlaps [lo, hi). Adjacent ranges (one's end the other's start) and
// empty ranges on either side overlap nothing, even strictly inside the other range.
inline bool rt_structure_overlaps_range(u64 address, u64 bytes, u64 lo, u64 hi) {
    return bytes && lo < hi && address < hi && lo < rt_structure_end(address, bytes);
}

// Number of empty 64 MiB RT blocks kept warm per heap before releasing additional empty blocks.
#define RT_EMPTY_BLOCK_SPARES 1u

// Whether a block's free list covers the entire block (no live, dropped, or retiring suballocations).
inline bool rt_block_is_empty(u32 free_count, u64 free0_offset, u64 free0_bytes, u64 block_bytes) {
    return free_count == 1 && free0_offset == 0 && free0_bytes == block_bytes;
}

// Decides whether a block at scan index (ascending) should be reclaimed, keeping `max_spares` lowest-index
// live empty blocks warm. Updates `*spares_kept`.
inline bool rt_block_should_reclaim(bool live, bool empty, u32* spares_kept, u32 max_spares) {
    if (!live || !empty)
        return false;
    if (*spares_kept < max_spares) {
        (*spares_kept)++;
        return false;
    }
    return true;
}

// One pinned range of desktop structure memory (see RtLease): in block `block` of heap `heap` (0:
// structures, 1: nodes — the HeapKind values in rt_structures.cpp) at `offset`, or the whole own buffer
// `own` (`block`/`offset` unused then). Opaque to callers, who only store leases and hand them back.
struct RtLeaseRange {
    u32 heap;
    u32 block;
    u64 offset;
    u64 bytes;
    ID3D12Resource* own;
};

// A recorded list's hold on the desktop memory its builds and copies name (destination from
// rt_structure_target, copy/update source from rt_structure_find): while pinned, that memory is not
// retired or reused, however it was dropped meanwhile — a mapping change on another thread, or an
// unrelated submission draining drops, must not hand the range to a newer structure while the recording
// that named its old desktop address is still unsubmitted (or held back, or to be replayed). The
// recording keeps the lease in its BuiltStructure: pinned at target/find time, released just after the
// submission that runs it (the retire point taken then covers that submission, held-back numbers
// included), re-acquired from the stored ranges when the list is executed again, and released at
// reset/destroy if still pinned. rt_lease_acquire/rt_lease_release are idempotent via `pinned` (a
// zero lease pins nothing); a lease is moved by copying it and not releasing the copy.
struct RtLease {
    RtLeaseRange ranges[2]; // the structure's desktop memory, then its stand-in nodes (0 if none)
    u32 count;
    bool pinned;
};

// Pins (or, when `pinned` is already set, leaves pinned) the lease's ranges; releases them (or, when not
// pinned, does nothing) and clears `pinned` — the ranges stay stored, so a replayed list re-acquires.
void rt_lease_acquire(RtLease* lease);
void rt_lease_release(RtLease* lease);

// A bottom-level structure's stand-in nodes (SHADER_RT_NODE_BYTES in shader/translate.h): memory of their
// own, which passes write at `desktop` and title code reads at title GPU address `title`.
struct RtNodes {
    u64 title;
    u64 desktop;
    u64 bytes; // 0: none
};

// Top-level structures a build or copy on a list dropped from the directory's table (see
// gpu_directory_record_structure): the views their entries named, for the list to release once submitted.
#define RT_MAX_DROPPED_TOPS 4
struct RtDroppedTops {
    u64 address[RT_MAX_DROPPED_TOPS];
    u32 view[RT_MAX_DROPPED_TOPS];
    u32 count;
};

// The desktop structure title structure `address` gets for a build or copy recorded on `list` that writes
// `title_bytes` there (what the title gave it) and needs `capacity` bytes on desktop, with `node_bytes` of
// stand-in nodes (bottom-level structures): the one it has if it holds as much and of the same level
// (`top`), else a new one, every structure over its title memory dropped: out of the directory's tables,
// the top-level one's in `list`'s queue order (into `*dropped`; a top-level structure the new one replaces
// at the same address keeps its entry until the build or copy names the new one there). The new one is in
// no table yet (see gpu_directory_record_structure, gpu_directory_set_bottom). `*nodes` gets none (logged)
// if there is no room for them. `*lease` (may be null) gets the new or kept structure's ranges, pinned:
// the caller keeps it with the recording until that is submitted (see RtLease). False (logged) without
// memory, leaving `*lease` empty.
bool rt_structure_target(ID3D12GraphicsCommandList2* list, u64 address, u64 title_bytes, u64 capacity,
                         bool top, u64 node_bytes, u64* location, RtNodes* nodes, RtDroppedTops* dropped,
                         RtLease* lease);

// Publishes the bottom-level structure `address` at `location` with its stand-in nodes at title address
// `nodes` in the directory's bottom table (gpu_directory_set_bottom), under the structures lock: false
// (publishing nothing) if that structure was dropped since it was targeted — its title memory unmapped or
// remapped under the recording in flight, or replaced by a newer build. Without the check, a list recorded
// before the drop would re-publish a dead location at submission, naming memory already on its way to
// reuse. Lock order is the structures lock before the directory lock, as everywhere else here.
bool rt_structure_publish_bottom(u64 address, u64 location, u64 nodes);

// The queues were given the recordings that dropped structures so far: their memory is reused once the GPU
// is done with it. Called after every queue submission, built structures or not, so structures a mapping
// change dropped while only traces were submitted still retire (and empty blocks are still reclaimed)
// instead of stalling until the next build; cheap (one atomic read) while nothing dropped or retiring is
// pending. Ranges a recording still pins (RtLease) stay in `dropped` until their list is submitted.
void rt_structures_submitted();

// The desktop structure of title structure `address`: its location, capacity, title memory, level and
// (`nodes` may be null) stand-in nodes; false if it has none. `*lease` (may be null) gets its ranges,
// pinned as in rt_structure_target — a copy or update recorded from the returned location reads them.
bool rt_structure_find(u64 address, u64* location, u64* capacity, u64* title_bytes, bool* top,
                       RtNodes* nodes, RtLease* lease);

// Records the copy of `count` instance descriptions at desktop address `src` (title memory) to `dst` (16-byte
// aligned unordered access memory), bottom-level structures named by desktop address, and their stand-in
// nodes to `nodes` (the title structure's memory, SHADER_RT_INSTANCE_NODE_BYTES per instance; see
// shaders/rt_instances.hlsl), on `list`: sets its compute pipeline and root signature, which the caller
// restores. The caller orders the copy with its reads. False (logged once) if the pass can't run.
bool rt_instances_record(ID3D12GraphicsCommandList* list, u64 src, u64 dst, u64 nodes, u32 count);

// Records the writing of a bottom-level build's geometry's stand-in triangle nodes and its table dword (with
// `header`, the header node too) to `nodes` (the title structure's memory; see SHADER_RT_NODE_BYTES in
// shader/translate.h): `triangles` from node `first` on, for geometry `geometry` ((index << 8) | flags),
// from the index and vertex passes' copies at `indices` (0 without indices) and `vertices`, on `list`: sets
// its compute pipeline and root signature, which the caller restores. False (logged once) if the pass can't
// run.
bool rt_leaves_record(ID3D12GraphicsCommandList* list, u64 nodes, u64 vertices, u64 indices, u32 triangles,
                      u32 first, u32 geometry, bool header);

// Records the copy of a structure's `bytes` of title memory at desktop address `src` to `dst` (both 16-byte
// aligned; the stand-in nodes of a structure copy), on `list`: sets its compute pipeline and root signature,
// which the caller restores. False (logged once) if the pass can't run.
bool rt_nodes_copy_record(ID3D12GraphicsCommandList* list, u64 src, u64 dst, u64 bytes);

// Index buffer formats the index pass decodes (shaders/rt_indices.hlsl).
enum RtIndexKind : u32 {
    RT_INDEX_16,
    RT_INDEX_32,
    RT_INDEX_CLUSTERS, // the console builder's clustered triangles (see the pass)
};
// Records the copy of a bottom-level build's index buffer of `kind` at desktop address `src` (title memory)
// to `dst` (4-byte aligned unordered access memory, 12 bytes per triangle) as 32-bit indices, triangles with
// an index at or past `vertices` made degenerate and, with `flip`, clustered triangles' first and last
// corners swapped (see shaders/rt_indices.hlsl), on `list`: sets its compute pipeline and root signature,
// which the caller restores. False (logged once) if the pass can't run.
bool rt_indices_record(ID3D12GraphicsCommandList* list, u64 src, RtIndexKind kind, bool flip, u32 triangles,
                       u32 vertices, u64 dst);

// Vertex position formats the vertex pass decodes (shaders/rt_vertices.hlsl).
enum RtVertexKind : u32 {
    RT_VERTEX_FLOAT3,
    RT_VERTEX_QUANTIZED, // the console builder's quantized positions, `src` at their header (see the pass)
    RT_VERTEX_HALF4,
    RT_VERTEX_HALF2,
    RT_VERTEX_SNORM4,
    RT_VERTEX_SNORM2,
};
// Records the copy of `count` vertex positions of `kind`, `stride` bytes apart from desktop address `src`
// (title memory, 2-byte aligned), to `dst` (4-byte aligned unordered access memory) as packed float3, on
// `list`: sets its compute pipeline and root signature, which the caller restores. False (logged once) if the
// pass can't run.
bool rt_vertices_record(ID3D12GraphicsCommandList* list, u64 src, u32 stride, RtVertexKind kind, u32 count,
                        u64 dst);

// Bytes of video memory held for desktop structures (memory reports).
u64 rt_structures_bytes();
