#include "gpu/rt_structures.h"

#include <string.h>

#include "common/array.h"
#include "common/log.h"
#include "core/memory.h"
#include "gpu/address_directory.h"
#include "shader/translate.h"
#include "shaders/rt_indices_cs.h"
#include "shaders/rt_instances_cs.h"
#include "shaders/rt_leaves_cs.h"
#include "shaders/rt_node_copy_cs.h"
#include "shaders/rt_vertices_cs.h"

// Structures are suballocated from buffers of BLOCK_BYTES; larger ones get a buffer of their own.
#define BLOCK_BYTES     (64ull << 20)
#define OWN_BUFFER_FROM (16ull << 20)
#define ALIGNMENT       D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT

// Bottom-level structures' stand-in nodes (SHADER_RT_NODE_BYTES in shader/translate.h) are suballocated
// from buffers of BLOCK_BYTES too, which title code reads at title GPU addresses no title memory has: block
// k at NODE_ARENA_BASE + k * BLOCK_BYTES, mapped in the address directory. The range is reserved in the
// process, so nothing lands there; node memory of more than a block isn't made.
#define NODE_ARENA_BASE  0xFF00000000ull // below the directory's 1 TiB
#define NODE_ARENA_BYTES (4ull << 30)
#define NODE_BLOCKS      (NODE_ARENA_BYTES / BLOCK_BYTES)

enum HeapKind : u8 { HEAP_STRUCTURES, HEAP_NODES };

struct Range {
    u64 offset;
    u64 bytes;
};

struct Block {
    ID3D12Resource* buffer;
    u64 address;       // desktop GPU address
    u64 title;         // node blocks: their title GPU address
    Array<Range> free; // by offset, none adjacent
};

// Memory a dropped structure held, free once the GPU passes `point`. Dropped structures wait in `dropped`
// until the recording that dropped them is submitted (rt_structures_submitted): until then, work the queues
// haven't been given (that recording's own) may still use them, which a retire point taken earlier misses.
struct Retiring {
    HeapKind heap;
    u32 block;
    u64 offset;
    u64 bytes;
    GpuRetirePoint point;
};
struct Dropped {
    HeapKind heap;
    u32 block;
    u64 offset;
    u64 bytes;
    ID3D12Resource* own;
    u32 lease_index; // pool slot of the dropped structure (its ranges defer to its refcount)
    u32 lease_gen;
};

struct Structure {
    u64 address;         // the title's
    u64 title_bytes;     // title memory it covers
    u64 location;        // the desktop structure's address
    u64 capacity;        // its bytes
    ID3D12Resource* own; // its own buffer, or null: in block `block` at `offset`
    u32 block;
    u64 offset;
    RtNodes nodes; // bottom-level: its stand-in nodes (none: 0 bytes), in node block `node_block`
    u32 node_block;
    bool top;
    u32 lease_index; // its slot in the lease pool (see LeaseEntry)
};

// One structure's leased ranges and the refcount every recording that named them holds (RtLease in
// rt_structures.h): stable pool slots, so a list's token stays valid across the structure's drop and
// the pool's growth, and every check is O(1) under the structures lock — no second lock, no scans.
// A slot is recycled (generation bumped) only once its structure has drained and the count reaches
// zero, so a stale token can never release a newer occupant's ranges.
enum LeaseState : u8 { LEASE_FREE, LEASE_LIVE, LEASE_DROPPED, LEASE_RETIRED };
struct LeaseRange {
    HeapKind heap;
    u32 block;
    u64 offset;
    u64 bytes;
    ID3D12Resource* own;
};
struct LeaseEntry {
    LeaseRange ranges[2]; // desktop memory, then stand-in nodes
    u32 range_count;
    volatile long refs; // recorded lists' references (destinations and copy/update sources)
    u32 gen;
    LeaseState state;
};
static const u32 k_no_lease = ~0u;

static struct {
    SRWLOCK lock;
    Array<Block> blocks[2]; // by HeapKind
    bool arena_reserved;    // NODE_ARENA_BASE's range, once
    Array<Retiring> retiring;
    Array<Dropped> dropped;
    Array<Structure> structures; // by title address, none overlapping
    Array<LeaseEntry> lease_pool;
    Array<u32> lease_free; // free pool slots, structures lock held
    u64 bytes;
} g_rt = {SRWLOCK_INIT};

// Entries in `g_rt.dropped` plus `g_rt.retiring` not yet freed (incremented in finish_drop under the
// exclusive lock, re-derived in rt_structures_submitted under it after draining and collecting): lets
// every submission ask cheaply whether anything is waiting, and keeps polling while only retiring
// entries remain — clearing the count at drain time, before their retire points are reached, would
// strand them (and the empty blocks they hold up) until the next drop.
static volatile long g_rt_pending_count = 0;
static volatile long g_rt_listener_registered = 0;

// The passes preparing build inputs (shaders/rt_instances.hlsl, shaders/rt_indices.hlsl), made at first use.
struct Pass {
    const void* code;
    usize bytes;
    const char* what;    // for the log: what goes without it
    volatile long state; // 0: not made yet, 1: ready, 2: failed
    ID3D12RootSignature* signature;
    ID3D12PipelineState* pipeline;
};
static Pass g_instance_pass = {k_rt_instances_cs, sizeof(k_rt_instances_cs),
                               "top-level structures are built empty"};
static Pass g_vertex_pass = {k_rt_vertices_cs, sizeof(k_rt_vertices_cs),
                             "bottom-level structures of such vertices are not built"};
static Pass g_index_pass = {k_rt_indices_cs, sizeof(k_rt_indices_cs),
                            "bottom-level structures with index buffers are not built"};
static Pass g_leaf_pass = {k_rt_leaves_cs, sizeof(k_rt_leaves_cs),
                           "title code finds no triangle data for hits"};
static Pass g_node_copy_pass = {k_rt_node_copy_cs, sizeof(k_rt_node_copy_cs),
                                "title code finds no hit data in structure copies"};

static ID3D12Resource* create_structure_buffer(u64 bytes) {
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC1 desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags =
        D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* buffer = nullptr;
    HRESULT hr = gpu_device()->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0,
                                                        nullptr, IID_PPV_ARGS(&buffer));
    if (FAILED(hr)) {
        if (!gpu_device_lost(hr))
            LOG_E("gpu", "cannot make %llu MiB for acceleration structures (0x%08lx)",
                  (unsigned long long)(bytes >> 20), (unsigned long)hr);
        return nullptr;
    }
    gpu_set_name(buffer, "acceleration structures");
    return buffer;
}

// A node block (the `index`th): a buffer of BLOCK_BYTES that passes write and title code reads, mapped in the
// address directory at its title address. Null (logged) without memory or the arena's range. Lock held.
static ID3D12Resource* create_node_block(u32 index, u64* title) {
    if (index >= NODE_BLOCKS) {
        LOG_W_ONCE("gpu",
                   "acceleration structure hit data takes all of its %llu MiB; title code finds none for "
                   "further structures",
                   (unsigned long long)(NODE_ARENA_BYTES >> 20));
        return nullptr;
    }
    if (!g_rt.arena_reserved) {
        if (!VirtualAlloc((void*)NODE_ARENA_BASE, NODE_ARENA_BYTES, MEM_RESERVE, PAGE_NOACCESS)) {
            LOG_W_ONCE("gpu",
                       "the address range for acceleration structure hit data is taken (%lu); title code "
                       "finds none",
                       GetLastError());
            return nullptr;
        }
        g_rt.arena_reserved = true;
    }
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC1 desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = BLOCK_BYTES;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* buffer = nullptr;
    HRESULT hr = gpu_device()->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0,
                                                        nullptr, IID_PPV_ARGS(&buffer));
    if (FAILED(hr)) {
        if (!gpu_device_lost(hr))
            LOG_E("gpu", "cannot make %llu MiB for acceleration structure hit data (0x%08lx)",
                  (unsigned long long)(BLOCK_BYTES >> 20), (unsigned long)hr);
        return nullptr;
    }
    gpu_set_name(buffer, "acceleration structure hit data");
    *title = NODE_ARENA_BASE + index * BLOCK_BYTES;
    for (u64 page = 0; page < BLOCK_BYTES; page += 1ull << SHADER_DIRECTORY_PAGE_SHIFT)
        gpu_directory_set(*title + page, buffer, page);
    return buffer;
}

// --- block memory ------------------------------------------------------------------------------------

// Gives a range back to its block's free list, joined with its neighbours. Lock held.
static void free_range(Block& b, u64 offset, u64 bytes) {
    u32 i = 0;
    while (i < b.free.count && b.free[i].offset < offset)
        i++;
    bool joins_before = i > 0 && b.free[i - 1].offset + b.free[i - 1].bytes == offset;
    bool joins_after = i < b.free.count && offset + bytes == b.free[i].offset;
    if (joins_before && joins_after) {
        b.free[i - 1].bytes += bytes + b.free[i].bytes;
        memmove(&b.free[i], &b.free[i + 1], (b.free.count - i - 1) * sizeof(Range));
        b.free.count--;
    } else if (joins_before) {
        b.free[i - 1].bytes += bytes;
    } else if (joins_after) {
        b.free[i].offset = offset;
        b.free[i].bytes += bytes;
    } else {
        b.free.grow(1);
        memmove(&b.free[i + 1], &b.free[i], (b.free.count - 1 - i) * sizeof(Range));
        b.free[i] = {offset, bytes};
    }
}

// Releases empty 64 MiB blocks of `heap` beyond RT_EMPTY_BLOCK_SPARES lowest-index spares. Slot indices
// stay stable (vacated slots have `buffer == nullptr`) so existing block indices remain valid. Lock held.
static void reclaim_empty_blocks(HeapKind heap) {
    Array<Block>& blocks = g_rt.blocks[heap];
    u32 spares_kept = 0;
    for (u32 bi = 0; bi < blocks.count; bi++) {
        Block& b = blocks[bi];
        bool live = b.buffer != nullptr;
        bool empty = live && rt_block_is_empty(b.free.count, b.free.count ? b.free[0].offset : 0,
                                               b.free.count ? b.free[0].bytes : 0, BLOCK_BYTES);
        if (!rt_block_should_reclaim(live, empty, &spares_kept, RT_EMPTY_BLOCK_SPARES))
            continue;
        if (heap == HEAP_NODES) {
            for (u64 page = 0; page < BLOCK_BYTES; page += 1ull << SHADER_DIRECTORY_PAGE_SHIFT)
                gpu_directory_set(b.title + page, nullptr, 0);
        }
        gpu_retire(b.buffer);
        b.buffer = nullptr;
        b.address = 0;
        b.title = 0;
        b.free.clear();
        g_rt.bytes -= BLOCK_BYTES;
    }
}

// Ranges the GPU is done with go back to their blocks. Lock held.
static void collect_retired() {
    u32 kept = 0;
    bool freed[2] = {false, false};
    for (u32 i = 0; i < g_rt.retiring.count; i++) {
        Retiring& r = g_rt.retiring[i];
        if (gpu_retire_point_reached(r.point)) {
            free_range(g_rt.blocks[r.heap][r.block], r.offset, r.bytes);
            freed[r.heap] = true;
        } else {
            g_rt.retiring[kept++] = r;
        }
    }
    g_rt.retiring.count = kept;
    if (freed[HEAP_STRUCTURES])
        reclaim_empty_blocks(HEAP_STRUCTURES);
    if (freed[HEAP_NODES])
        reclaim_empty_blocks(HEAP_NODES);
}

// `bytes` (aligned) from a block of `heap`, the first range that holds them; a new block if none does. Lock
// held.
static bool block_alloc(HeapKind heap, u64 bytes, u32* block, u64* offset) {
    collect_retired();
    Array<Block>& blocks = g_rt.blocks[heap];
    for (u32 pass = 0; pass < 2; pass++) {
        for (u32 bi = 0; bi < blocks.count; bi++) {
            Block& b = blocks[bi];
            if (!b.buffer)
                continue;
            for (u32 i = 0; i < b.free.count; i++) {
                Range& r = b.free[i];
                if (r.bytes < bytes)
                    continue;
                *block = bi;
                *offset = r.offset;
                r.offset += bytes;
                r.bytes -= bytes;
                if (!r.bytes) {
                    memmove(&b.free[i], &b.free[i + 1], (b.free.count - i - 1) * sizeof(Range));
                    b.free.count--;
                }
                return true;
            }
        }
        if (pass)
            break;
        u32 slot = blocks.count;
        for (u32 bi = 0; bi < blocks.count; bi++) {
            if (!blocks[bi].buffer) {
                slot = bi;
                break;
            }
        }
        u64 title = 0;
        ID3D12Resource* buffer =
            heap == HEAP_NODES ? create_node_block(slot, &title) : create_structure_buffer(BLOCK_BYTES);
        if (!buffer)
            return false;
        Block* b = nullptr;
        if (slot < blocks.count) {
            b = &blocks[slot];
            b->free.clear(); // preserve b->free's heap buffer when reusing a vacated slot
        } else {
            b = blocks.grow(1);
            memset(b, 0, sizeof(*b));
        }
        b->buffer = buffer;
        b->address = buffer->GetGPUVirtualAddress();
        b->title = title;
        b->free.push({0, BLOCK_BYTES});
        g_rt.bytes += BLOCK_BYTES;
    }
    return false;
}

// --- structures --------------------------------------------------------------------------------------

// The first structure at or after title address `address`. Lock held.
static u32 lower_bound(u64 address) {
    u32 lo = 0, hi = g_rt.structures.count;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (g_rt.structures[mid].address < address)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

// The pool entry `lease` names, or null: stale (recycled) and empty tokens name nothing. Structures
// lock held (shared suffices: generations change only under the exclusive lock, at slot recycling).
static LeaseEntry* lease_entry(const RtLease& lease) {
    if (lease.index == k_no_lease || lease.index >= g_rt.lease_pool.count)
        return nullptr;
    LeaseEntry& e = g_rt.lease_pool[lease.index];
    return e.state != LEASE_FREE && e.gen == lease.gen ? &e : nullptr;
}

// Recycles slot `index` for its next occupant. Structures lock (exclusive) held.
static void lease_free_slot_locked(u32 index) {
    LeaseEntry& e = g_rt.lease_pool[index];
    e.state = LEASE_FREE;
    e.range_count = 0;
    e.gen++;
    g_rt.lease_free.push(index);
}

// Frees `index`'s slot once its structure has drained and its last list reference is gone. Structures
// lock (exclusive) held.
static void lease_maybe_free_locked(u32 index) {
    LeaseEntry& e = g_rt.lease_pool[index];
    if (e.state == LEASE_RETIRED && !e.refs)
        lease_free_slot_locked(index);
}

// Issues `lease` for pool slot `index`, adding the caller's reference. Structures lock held (shared
// suffices for the increment, which is atomic against concurrent shared holders).
static void lease_issue_locked(u32 index, RtLease* lease) {
    LeaseEntry& e = g_rt.lease_pool[index];
    *lease = {index, e.gen};
    InterlockedIncrement(&e.refs);
}

// Allocates the pool slot for new structure `s` with its ranges, its lease issued to `lease` when
// wanted (null: no reference taken — the caller recorded no desktop address). Structures lock held.
static u32 lease_alloc_locked(const Structure& s, RtLease* lease) {
    u32 index;
    LeaseEntry* entry;
    if (g_rt.lease_free.count) {
        index = g_rt.lease_free.pop();
        entry = &g_rt.lease_pool[index];
    } else {
        index = g_rt.lease_pool.count;
        entry = g_rt.lease_pool.grow(1);
        memset(entry, 0, sizeof(*entry));
    }
    entry->refs = 0;
    entry->state = LEASE_LIVE;
    entry->range_count = 0;
    if (s.own) {
        entry->ranges[entry->range_count++] = {HEAP_STRUCTURES, 0, 0, s.capacity, s.own};
    } else {
        entry->ranges[entry->range_count++] = {HEAP_STRUCTURES, s.block, s.offset, s.capacity, nullptr};
    }
    if (s.nodes.bytes) {
        entry->ranges[entry->range_count++] = {HEAP_NODES, s.node_block,
                                               s.nodes.desktop -
                                                   g_rt.blocks[HEAP_NODES][s.node_block].address,
                                               s.nodes.bytes, nullptr};
    }
    if (lease)
        lease_issue_locked(index, lease);
    return index;
}

void rt_lease_acquire(RtLease* lease) {
    if (!lease || lease->index == k_no_lease)
        return;
    AcquireSRWLockShared(&g_rt.lock);
    if (LeaseEntry* e = lease_entry(*lease))
        InterlockedIncrement(&e->refs);
    ReleaseSRWLockShared(&g_rt.lock);
}

// Drops one recorded reference. Called at list reset/destroy and on abandoned recordings, with no
// structures lock held: the count and the slot check are taken under it here (exclusive, so the
// check-then-free is atomic against target/find). That lock order — reset/destroy/abandon, then the
// structures lock — cannot cycle: nothing holding the structures lock resets or destroys lists, and
// the drain that retires the ranges takes its point only after this release, covering any backlog
// reservation the recording's submissions already made.
void rt_lease_release(RtLease* lease) {
    if (!lease || lease->index == k_no_lease)
        return;
    AcquireSRWLockExclusive(&g_rt.lock);
    if (LeaseEntry* e = lease_entry(*lease)) {
        if (e->refs > 0)
            InterlockedDecrement(&e->refs);
        lease_maybe_free_locked(lease->index);
    }
    ReleaseSRWLockExclusive(&g_rt.lock);
    *lease = {k_no_lease, 0};
}

// Whether dropped range `d`'s structure still has recorded references. Structures lock held.
static bool range_pinned(const Dropped& d) {
    RtLease token = {d.lease_index, d.lease_gen};
    LeaseEntry* e = lease_entry(token);
    return e && e->refs > 0;
}

// Retires structure `i`'s desktop and stand-in node memory and removes it from `g_rt.structures`. Lock held.
static void finish_drop(u32 i) {
    const Structure& s = g_rt.structures[i];
    LeaseEntry& leased = g_rt.lease_pool[s.lease_index];
    leased.state = LEASE_DROPPED;
    g_rt.dropped.push({HEAP_STRUCTURES, s.block, s.offset, s.capacity, s.own, s.lease_index, leased.gen});
    InterlockedIncrement(&g_rt_pending_count);
    if (s.nodes.bytes) {
        g_rt.dropped.push({HEAP_NODES, s.node_block,
                           s.nodes.desktop - g_rt.blocks[HEAP_NODES][s.node_block].address, s.nodes.bytes,
                           nullptr, s.lease_index, leased.gen});
        InterlockedIncrement(&g_rt_pending_count);
    }
    memmove(&g_rt.structures[i], &g_rt.structures[i + 1],
            (g_rt.structures.count - i - 1) * sizeof(Structure));
    g_rt.structures.count--;
}

// Drops structure `i` for a build or copy on `list` into `address`, of a top-level structure if `top`: out of
// the directory's tables (see rt_structure_target), its memory retired. Lock held.
static void drop(u32 i, u64 address, bool top, ID3D12GraphicsCommandList2* list, RtDroppedTops* dropped) {
    Structure& s = g_rt.structures[i];
    if (!s.top) {
        gpu_directory_set_bottom(s.address, 0, 0);
    } else if (s.address != address || !top) {
        u32 view = gpu_directory_record_structure(list, s.address, 0);
        if (dropped->count < RT_MAX_DROPPED_TOPS) {
            dropped->address[dropped->count] = s.address;
            dropped->view[dropped->count++] = view;
        } else if (view) {
            LOG_W_ONCE("gpu",
                       "a build dropped more than %u top-level acceleration structures; the views of "
                       "further ones are never reused",
                       RT_MAX_DROPPED_TOPS);
        }
    }
    finish_drop(i);
}

// Drops bottom-level structures whose title memory was unmapped or remapped. Top-level structures are kept
// for queue-ordered directory updates (their table entries are changed on command lists).
//
// The memory layer reports only spans whose frames actually changed — a no-op remap (the same frames
// mapped again) notifies nothing, and an alias (a frame also mapped at another address) notifies only that
// address — so every notification here is a real change under the structures overlapping it. Decommit is
// not one: it notifies no listener (placeholder and section ranges ignore it outright in
// hk_VirtualFree; plain ranges decommit without a mapping change), and a structure rebuilt over recommitted
// memory goes through rt_structure_target as usual.
static void on_mapping_changed(const u8* base, u64 size) {
    if (!size)
        return;
    u64 lo = (u64)(uintptr_t)base;
    u64 hi = rt_structure_end(lo, size);
    // Shared-lock probe so non-RT remaps do not contend for exclusive access. (No lockless shortcut: an
    // insert in flight has not published anything a lockless read could trust, and the probe below would
    // take the shared lock either way.)
    AcquireSRWLockShared(&g_rt.lock);
    u32 i = lower_bound(lo);
    if (i > 0 && rt_structure_overlaps_range(g_rt.structures[i - 1].address,
                                             g_rt.structures[i - 1].title_bytes, lo, hi))
        i--;
    bool hit = false;
    while (i < g_rt.structures.count && g_rt.structures[i].address < hi) {
        if (!g_rt.structures[i].top) {
            hit = true;
            break;
        }
        i++;
    }
    ReleaseSRWLockShared(&g_rt.lock);
    if (!hit)
        return;

    AcquireSRWLockExclusive(&g_rt.lock);
    i = lower_bound(lo);
    if (i > 0 && rt_structure_overlaps_range(g_rt.structures[i - 1].address,
                                             g_rt.structures[i - 1].title_bytes, lo, hi))
        i--;
    while (i < g_rt.structures.count && g_rt.structures[i].address < hi) {
        if (g_rt.structures[i].top) {
            i++;
            continue;
        }
        gpu_directory_set_bottom(g_rt.structures[i].address, 0, 0);
        finish_drop(i);
    }
    ReleaseSRWLockExclusive(&g_rt.lock);
}

// Registration is claimed before it is published, which is safe only because this runs at device creation
// (rt_structures.h): no structure can be targeted until the device exists, so no insert can fall in the
// window before the listener is in the memory layer's list — the window a lazy first-use registration
// would open. Called from that one thread, as mem_add_mapping_listener requires.
void rt_structures_init() {
    if (InterlockedCompareExchange(&g_rt_listener_registered, 1, 0) == 0)
        mem_add_mapping_listener(on_mapping_changed);
}

bool rt_structure_target(ID3D12GraphicsCommandList2* list, u64 address, u64 title_bytes, u64 capacity,
                         bool top, u64 node_bytes, u64* location, RtNodes* nodes, RtDroppedTops* dropped,
                         RtLease* lease) {
    // No lazy listener registration here: rt_structures_init runs at device creation, before any list of
    // the device can target a structure (see rt_structures.h).
    capacity = (capacity + ALIGNMENT - 1) & ~(u64)(ALIGNMENT - 1);
    if (!capacity)
        capacity = ALIGNMENT;
    if (title_bytes < ALIGNMENT)
        title_bytes = ALIGNMENT;
    node_bytes = (node_bytes + ALIGNMENT - 1) & ~(u64)(ALIGNMENT - 1);
    *nodes = {};
    dropped->count = 0;
    if (lease)
        *lease = {k_no_lease, 0};
    AcquireSRWLockExclusive(&g_rt.lock);
    u32 i = lower_bound(address);
    bool replaced_top = false; // a top-level structure at `address` dropped, whose entry still names it
    if (i < g_rt.structures.count) {
        Structure& s = g_rt.structures[i];
        // Reuse resizes the kept structure in place, which is sound only while the resized range reaches
        // no neighbour: title_bytes grown over the next structure would break the sorted, non-overlapping
        // order both this scan and the mapping listener rely on. Growing into a neighbour instead falls
        // through: the drops below take this structure and every one it covers, as for a new structure.
        bool grows_over_next = i + 1 < g_rt.structures.count &&
                               rt_structure_overlaps_range(g_rt.structures[i + 1].address,
                                                         g_rt.structures[i + 1].title_bytes, address,
                                                         rt_structure_end(address, title_bytes));
        if (s.address == address && s.capacity >= capacity && s.top == top &&
            s.nodes.bytes >= node_bytes && !grows_over_next) {
            s.title_bytes = title_bytes;
            *location = s.location;
            *nodes = s.nodes;
            if (lease)
                lease_issue_locked(s.lease_index, lease);
            ReleaseSRWLockExclusive(&g_rt.lock);
            return true;
        }
        replaced_top = s.address == address && s.top && top;
    }
    // Structures over the title memory the new one takes.
    if (i > 0 &&
        rt_structure_overlaps_range(g_rt.structures[i - 1].address, g_rt.structures[i - 1].title_bytes,
                                    address, rt_structure_end(address, title_bytes)))
        drop(--i, address, top, list, dropped);
    while (i < g_rt.structures.count &&
           g_rt.structures[i].address < rt_structure_end(address, title_bytes))
        drop(i, address, top, list, dropped);
    Structure s = {};
    s.address = address;
    s.title_bytes = title_bytes;
    s.capacity = capacity;
    s.top = top;
    bool ok;
    if (capacity >= OWN_BUFFER_FROM) {
        s.own = create_structure_buffer(capacity);
        ok = s.own != nullptr;
        if (ok) {
            s.location = s.own->GetGPUVirtualAddress();
            g_rt.bytes += capacity;
        }
    } else {
        ok = block_alloc(HEAP_STRUCTURES, capacity, &s.block, &s.offset);
        if (ok)
            s.location = g_rt.blocks[HEAP_STRUCTURES][s.block].address + s.offset;
    }
    // Its nodes: none (logged) where there is no room, which leaves its instances out of top-level builds.
    u64 node_offset;
    if (ok && node_bytes && node_bytes <= BLOCK_BYTES &&
        block_alloc(HEAP_NODES, node_bytes, &s.node_block, &node_offset)) {
        const Block& b = g_rt.blocks[HEAP_NODES][s.node_block];
        s.nodes = {b.title + node_offset, b.address + node_offset, node_bytes};
    } else if (ok && node_bytes) {
        LOG_W_ONCE("gpu",
                   "no hit data for acceleration structure 0x%llx (%llu bytes); its instances are left out",
                   (unsigned long long)address, (unsigned long long)node_bytes);
    }
    if (ok) {
        g_rt.structures.grow(1);
        memmove(&g_rt.structures[i + 1], &g_rt.structures[i],
                (g_rt.structures.count - 1 - i) * sizeof(Structure));
        s.lease_index = lease_alloc_locked(s, lease);
        g_rt.structures[i] = s;
        *location = s.location;
        *nodes = s.nodes;
    } else if (replaced_top && dropped->count < RT_MAX_DROPPED_TOPS) {
        // No new one to name in the entry of the one it replaces: out of the table now.
        dropped->address[dropped->count] = address;
        dropped->view[dropped->count++] = gpu_directory_record_structure(list, address, 0);
    }
    ReleaseSRWLockExclusive(&g_rt.lock);
    return ok;
}

bool rt_structure_find(u64 address, u64* location, u64* capacity, u64* title_bytes, bool* top,
                       RtNodes* nodes, RtLease* lease) {
    if (lease)
        *lease = {k_no_lease, 0};
    AcquireSRWLockShared(&g_rt.lock);
    u32 i = lower_bound(address);
    bool found = i < g_rt.structures.count && g_rt.structures[i].address == address;
    if (found) {
        *location = g_rt.structures[i].location;
        *capacity = g_rt.structures[i].capacity;
        *title_bytes = g_rt.structures[i].title_bytes;
        *top = g_rt.structures[i].top;
        if (nodes)
            *nodes = g_rt.structures[i].nodes;
        if (lease)
            lease_issue_locked(g_rt.structures[i].lease_index, lease);
    }
    ReleaseSRWLockShared(&g_rt.lock);
    return found;
}

bool rt_structure_publish_bottom(u64 address, u64 location, u64 nodes) {
    // The shared lock keeps the mapping listener (exclusive) from dropping the structure between the
    // check and the publication; anything dropped before it is not published, and anything dropped after
    // it clears the entry again under the exclusive lock. The directory lock is taken under the structures
    // lock, as in rt_structure_target and the listener.
    AcquireSRWLockShared(&g_rt.lock);
    u32 i = lower_bound(address);
    bool live = i < g_rt.structures.count && !g_rt.structures[i].top &&
                g_rt.structures[i].address == address && g_rt.structures[i].location == location &&
                g_rt.structures[i].nodes.title == nodes;
    if (live)
        gpu_directory_set_bottom(address, location, nodes);
    ReleaseSRWLockShared(&g_rt.lock);
    return live;
}

void rt_structures_submitted() {
    // A drop in flight (finish_drop under the exclusive lock, count not yet published) is missed here and
    // drained by the next submission: only its retirement waits, never its safety — nothing is reused
    // before the retire point taken here covers the work that submitted until now. The pending count
    // covers retiring entries too and is only re-derived here, after draining and collecting, so
    // submissions keep polling (and empty blocks keep being reclaimed) while retire points are still
    // outstanding, with no new drop needed to restart them.
    if (InterlockedCompareExchange(&g_rt_pending_count, 0, 0) == 0)
        return;
    AcquireSRWLockExclusive(&g_rt.lock);
    u32 kept = 0;
    Array<u32> drained; // lease slots whose ranges moved this pass, for slot recycling below
    for (u32 i = 0; i < g_rt.dropped.count; i++) {
        const Dropped& d = g_rt.dropped[i];
        // A recording that named this range still holds its lease (released at its list's reset or
        // destroy, never at submission — a replay must find the range unrecycled): retiring it now
        // would take a point the recording's later submission misses, and its desktop address could
        // be handed to a newer structure before the recording runs. It waits here; the drain that
        // finally moves it takes its point after the release, covering every submission (backlog
        // reservations included) the recording ever made.
        if (range_pinned(d)) {
            g_rt.dropped[kept++] = d;
            continue;
        }
        if (d.lease_index != k_no_lease && d.lease_index < g_rt.lease_pool.count) {
            LeaseEntry& e = g_rt.lease_pool[d.lease_index];
            if (e.gen == d.lease_gen && e.state == LEASE_DROPPED) {
                e.state = LEASE_RETIRED;
                drained.push(d.lease_index);
            }
        }
        if (d.own) {
            gpu_retire(d.own);
            g_rt.bytes -= d.bytes;
            continue;
        }
        Retiring* r = g_rt.retiring.grow(1);
        r->heap = d.heap;
        r->block = d.block;
        r->offset = d.offset;
        r->bytes = d.bytes;
        gpu_retire_point(&r->point); // work submitted until now may still use it
    }
    g_rt.dropped.count = kept;
    collect_retired();
    for (u32 i = 0; i < drained.count; i++)
        lease_maybe_free_locked(drained[i]);
    drained.release();
    InterlockedExchange(&g_rt_pending_count, (long)(g_rt.dropped.count + g_rt.retiring.count));
    ReleaseSRWLockExclusive(&g_rt.lock);
}

u64 rt_structures_bytes() {
    return g_rt.bytes;
}

// --- the instance pass -------------------------------------------------------------------------------

static bool pass_ready(Pass& pass) {
    if (pass.state)
        return pass.state == 1;
    AcquireSRWLockExclusive(&g_rt.lock);
    if (!pass.state) {
        ID3D12Device13* device = gpu_device();
        HRESULT hr = device->CreateRootSignature(0, pass.code, pass.bytes, IID_PPV_ARGS(&pass.signature));
        if (SUCCEEDED(hr)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = pass.signature;
            d.CS = {pass.code, pass.bytes};
            hr = device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pass.pipeline));
        }
        if (FAILED(hr) && !gpu_device_lost(hr))
            LOG_E("gpu", "cannot make an acceleration structure input pipeline (0x%08lx); %s",
                  (unsigned long)hr, pass.what);
        InterlockedExchange(&pass.state, SUCCEEDED(hr) ? 1 : 2);
    }
    ReleaseSRWLockExclusive(&g_rt.lock);
    return pass.state == 1;
}

bool rt_instances_record(ID3D12GraphicsCommandList* list, u64 src, u64 dst, u64 nodes, u32 count) {
    u64 directory = gpu_directory_address();
    if (!directory) {
        LOG_W_ONCE("gpu", "no address directory: top-level acceleration structures are built empty");
        return false;
    }
    if (!pass_ready(g_instance_pass))
        return false;
    u32 params[5] = {count, (u32)gpu_directory_bottom_offset(), GPU_DIRECTORY_BOTTOM_BITS,
                     GPU_DIRECTORY_BOTTOM_PROBES, SHADER_DIRECTORY_MISS_HASH};
    list->SetComputeRootSignature(g_instance_pass.signature);
    list->SetPipelineState(g_instance_pass.pipeline);
    list->SetComputeRoot32BitConstants(0, 5, params, 0);
    list->SetComputeRootShaderResourceView(1, directory);
    list->SetComputeRootShaderResourceView(2, src);
    list->SetComputeRootUnorderedAccessView(3, dst);
    list->SetComputeRootUnorderedAccessView(4, nodes);
    list->Dispatch((count + 63) / 64, 1, 1);
    return true;
}

bool rt_leaves_record(ID3D12GraphicsCommandList* list, u64 nodes, u64 vertices, u64 indices, u32 triangles,
                      u32 first, u32 geometry, bool header) {
    if (!triangles)
        return true;
    if (!pass_ready(g_leaf_pass))
        return false;
    u32 params[4] = {triangles, first, geometry, (indices ? 1u : 0u) | (header ? 2u : 0u)};
    list->SetComputeRootSignature(g_leaf_pass.signature);
    list->SetPipelineState(g_leaf_pass.pipeline);
    list->SetComputeRoot32BitConstants(0, 4, params, 0);
    list->SetComputeRootShaderResourceView(1, vertices);
    list->SetComputeRootShaderResourceView(2, indices ? indices : vertices);
    list->SetComputeRootUnorderedAccessView(3, nodes);
    list->Dispatch((triangles + 63) / 64, 1, 1);
    return true;
}

bool rt_nodes_copy_record(ID3D12GraphicsCommandList* list, u64 src, u64 dst, u64 bytes) {
    if (!bytes)
        return true;
    if (!pass_ready(g_node_copy_pass))
        return false;
    list->SetComputeRootSignature(g_node_copy_pass.signature);
    list->SetPipelineState(g_node_copy_pass.pipeline);
    list->SetComputeRootShaderResourceView(1, src);
    list->SetComputeRootShaderResourceView(2, src);
    list->SetComputeRootUnorderedAccessView(3, dst);
    // 16 bytes a thread, at most 65535 groups a dispatch.
    const u64 per_dispatch = 65535ull * 64;
    u64 units = bytes / 16;
    for (u64 at = 0; at < units; at += per_dispatch) {
        u64 n = units - at < per_dispatch ? units - at : per_dispatch;
        u32 params[4] = {(u32)n, (u32)at, 0, 0};
        list->SetComputeRoot32BitConstants(0, 4, params, 0);
        list->Dispatch((u32)((n + 63) / 64), 1, 1);
    }
    return true;
}

bool rt_vertices_record(ID3D12GraphicsCommandList* list, u64 src, u32 stride, RtVertexKind kind, u32 count,
                        u64 dst) {
    if (!count)
        return true;
    if (!pass_ready(g_vertex_pass))
        return false;
    u32 params[4] = {count, stride, (u32)kind, (u32)(src & 3)};
    list->SetComputeRootSignature(g_vertex_pass.signature);
    list->SetPipelineState(g_vertex_pass.pipeline);
    list->SetComputeRoot32BitConstants(0, 4, params, 0);
    list->SetComputeRootShaderResourceView(1, src & ~3ull);
    list->SetComputeRootUnorderedAccessView(2, dst);
    list->Dispatch((count + 63) / 64, 1, 1);
    return true;
}

bool rt_indices_record(ID3D12GraphicsCommandList* list, u64 src, RtIndexKind kind, bool flip, u32 triangles,
                       u32 vertices, u64 dst) {
    if (!triangles)
        return true;
    if (!pass_ready(g_index_pass))
        return false;
    u32 params[5] = {triangles, vertices, (u32)kind, (u32)(src & 3), flip ? 1u : 0u};
    list->SetComputeRootSignature(g_index_pass.signature);
    list->SetPipelineState(g_index_pass.pipeline);
    list->SetComputeRoot32BitConstants(0, 5, params, 0);
    list->SetComputeRootShaderResourceView(1, src & ~3ull);
    list->SetComputeRootUnorderedAccessView(2, dst);
    list->Dispatch((triangles + 63) / 64, 1, 1);
    return true;
}
