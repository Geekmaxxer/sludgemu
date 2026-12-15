#include "gpu/eager_units.h"

#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "gpu/address_directory.h"
#include "shader/translate.h"
#include "shaders/eager_compact_cs.h"
#include "shaders/eager_flush_cs.h"
#include "shaders/eager_mark_cs.h"
#include "shaders/eager_sync_cs.h"

// The shaders' copies of the layout (src/CMakeLists.txt, EAGER_DEFINES).
static_assert(SHADER_EAGER_SUMMARY_OFFSET == 1056768 && SHADER_EAGER_BITS_OFFSET == 1064960 &&
                  SHADER_EAGER_SLOT_BITS_BYTES == 2048 && SHADER_EAGER_GRANULES_OFFSET == 4096 &&
                  SHADER_EAGER_BLOCKS_OFFSET == 8192 && SHADER_DIRECTORY_BLOCK_BYTES == 131072,
              "the eager layout changed: update EAGER_DEFINES in src/CMakeLists.txt");

#define ROOT_PARAMS    0 // three constants
#define ROOT_SRC       1
#define ROOT_DST       2
#define ROOT_EAGER     3
#define ROOT_SNAPSHOTS 4

// Slots that can be live at once: each has a snapshot of its page in video memory (64 KiB), what the tile
// and title memory last agreed on (see cs_sync). The translator's tables could name more.
#define LIVE_SLOTS     1024u
#define SNAPSHOT_BYTES 65536u
static_assert(LIVE_SLOTS <= SHADER_EAGER_SLOTS, "live slots are slots the tables can name");
static_assert(LIVE_SLOTS % 1024 == 0, "cs_compact's group takes slots 1024 at a time");

#define RECORD_BYTES 36u // as in gpu/shaders/eager.hlsl
#define RECORDS_AT   16u
#define FLUSH_BYTES  (RECORDS_AT + LIVE_SLOTS * RECORD_BYTES)
#define INFO_BYTES   (LIVE_SLOTS * 16u)

#define GRANULE_ENTRIES (SHADER_DIRECTORY_GRANULES + 1)
#define BLOCK_ENTRIES   (SHADER_DIRECTORY_BLOCK_BYTES / 4)
#define CHUNKS          32u
#define CHUNK_ENTRIES   (BLOCK_ENTRIES / CHUNKS)

// A slot's life: taken (gpu_eager_add) -> its bits cleared, snapshot seeded, info and entry put up by the
// next gpu_eager_record -> synced once the work handed before it was taken is done (`settle`), which may
// have written the tile without noting it -> removed (gpu_eager_remove): info and entry taken down, bits cleared by the next
// record, which takes `freed` -> free once `freed` is reached (no work handed before the entry went
// down still runs). The flush passes find slots by their info (zero: none), so info only names a tile and
// window the slot's bits belong to: up after its bits are cleared, down before it is reused.
struct Slot {
    u64 page;             // title address of the page, 0 where free
    u32 info[4];          // tile, window (desktop GPU addresses); zeros once removed
    ID3D12Resource* hold; // a reference on the window's buffer, or null
    u32* seed;            // what the snapshot starts as (SNAPSHOT_BYTES), until it goes up
    bool settling;        // synced once `settle` is reached
    GpuRetirePoint settle;
    bool retiring;        // removed, not free yet
    bool point_taken;     // `freed` was taken
    GpuRetirePoint freed;
};

static struct {
    SRWLOCK lock;
    bool ready;
    ID3D12RootSignature* signature;
    ID3D12PipelineState* compact;
    ID3D12PipelineState* flush;
    ID3D12PipelineState* sync;
    ID3D12PipelineState* mark;
    ID3D12CommandSignature* records; // constants, SRV, UAV, dispatch
    ID3D12Resource* eager;           // the miss record's buffer
    u64 eager_address;
    ID3D12Resource* info; // the slots' info as the flush passes read it (put up by gpu_eager_record)
    ID3D12Resource* zeros; // upload heap: SHADER_EAGER_SLOT_BITS_BYTES of zeros
    ID3D12Resource* snapshots; // LIVE_SLOTS x SNAPSHOT_BYTES
    u64 snapshots_address;
    ID3D12Resource* scratch[GPU_MAX_QUEUES]; // cs_compact's records, per queue slot
    Slot slots[LIVE_SLOTS];
    u32 high; // slots below it have been used
    volatile long live;
    bool stopped; // gpu_eager_stop
    bool info_dirty;
    // The CPU's copy of the tables, with what changed since the last upload.
    u32 granules[GRANULE_ENTRIES];
    bool granules_dirty;
    u32* blocks[SHADER_EAGER_BLOCKS]; // block 0 stays all zeros (never allocated)
    u32 block_count;
    u32 dirty[SHADER_EAGER_BLOCKS]; // per block, a bit per chunk of CHUNK_ENTRIES entries
    // Until the next record: slots whose bits go to zero (taken or removed), slots to sync.
    u32 clears[LIVE_SLOTS];
    u32 clear_count;
    u32 syncs[LIVE_SLOTS];
    u32 sync_count;
    bool synced[LIVE_SLOTS]; // in `syncs`
    EagerStats stats;
} g_eager = {SRWLOCK_INIT};

static ID3D12Resource* make_buffer(D3D12_HEAP_TYPE type, u64 size, const char* name) {
    D3D12_HEAP_PROPERTIES heap = {type};
    D3D12_RESOURCE_DESC1 desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = type == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                                                 : D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* buffer = nullptr;
    // Committed resources start zeroed.
    if (FAILED(gpu_device()->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                      D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0,
                                                      nullptr, IID_PPV_ARGS(&buffer))))
        return nullptr;
    gpu_set_name(buffer, "%s", name);
    return buffer;
}

static ID3D12PipelineState* make_pipeline(const void* code, size_t size) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = g_eager.signature;
    d.CS = {code, size};
    ID3D12PipelineState* pso = nullptr;
    return SUCCEEDED(gpu_device()->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso))) ? pso : nullptr;
}

void gpu_eager_init() {
    ID3D12Device13* device = gpu_device();
    g_eager.eager = gpu_directory_misses_buffer();
    if (!device || !g_eager.eager || g_eager.ready)
        return;
    HRESULT hr = device->CreateRootSignature(0, k_eager_compact_cs, sizeof(k_eager_compact_cs),
                                             IID_PPV_ARGS(&g_eager.signature));
    if (SUCCEEDED(hr)) {
        g_eager.compact = make_pipeline(k_eager_compact_cs, sizeof(k_eager_compact_cs));
        g_eager.flush = make_pipeline(k_eager_flush_cs, sizeof(k_eager_flush_cs));
        g_eager.sync = make_pipeline(k_eager_sync_cs, sizeof(k_eager_sync_cs));
        g_eager.mark = make_pipeline(k_eager_mark_cs, sizeof(k_eager_mark_cs));
        D3D12_INDIRECT_ARGUMENT_DESC arguments[4] = {};
        arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        arguments[0].Constant.RootParameterIndex = ROOT_PARAMS;
        arguments[0].Constant.Num32BitValuesToSet = 2;
        arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW;
        arguments[1].UnorderedAccessView.RootParameterIndex = ROOT_SRC;
        arguments[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW;
        arguments[2].UnorderedAccessView.RootParameterIndex = ROOT_DST;
        arguments[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sd = {};
        sd.ByteStride = RECORD_BYTES;
        sd.NumArgumentDescs = ARRAY_COUNT(arguments);
        sd.pArgumentDescs = arguments;
        hr = device->CreateCommandSignature(&sd, g_eager.signature, IID_PPV_ARGS(&g_eager.records));
    }
    g_eager.info = make_buffer(D3D12_HEAP_TYPE_DEFAULT, INFO_BYTES, "eager units: slots");
    g_eager.zeros = make_buffer(D3D12_HEAP_TYPE_UPLOAD, SHADER_EAGER_SLOT_BITS_BYTES, "eager units: zeros");
    g_eager.snapshots =
        make_buffer(D3D12_HEAP_TYPE_DEFAULT, (u64)LIVE_SLOTS * SNAPSHOT_BYTES, "eager units: snapshots");
    void* zeros = nullptr;
    if (FAILED(hr) || !g_eager.compact || !g_eager.flush || !g_eager.sync || !g_eager.mark || !g_eager.records ||
        !g_eager.info ||
        !g_eager.zeros || !g_eager.snapshots || FAILED(g_eager.zeros->Map(0, nullptr, &zeros))) {
        LOG_W("gpu",
              "eager units: cannot make the passes (0x%08lx); pages the CPU keeps reaching stay copied "
              "back when it does",
              (unsigned long)hr);
        return;
    }
    memset(zeros, 0, SHADER_EAGER_SLOT_BITS_BYTES);
    g_eager.eager_address = g_eager.eager->GetGPUVirtualAddress();
    g_eager.snapshots_address = g_eager.snapshots->GetGPUVirtualAddress();
    g_eager.block_count = 1;
    g_eager.ready = true;
}

bool gpu_eager_available() {
    return g_eager.ready;
}

// The block of eager entries of `granule`, made if `make` and there is none; 0 if none. Lock held.
static u32 block_of(u32 granule, bool make) {
    if (g_eager.granules[granule] || !make)
        return g_eager.granules[granule];
    if (g_eager.block_count == SHADER_EAGER_BLOCKS)
        return 0;
    u32* entries = (u32*)calloc(BLOCK_ENTRIES, sizeof(u32));
    if (!entries)
        return 0;
    u32 b = g_eager.block_count++;
    g_eager.blocks[b] = entries;
    g_eager.dirty[b] = ~0u;
    g_eager.granules[granule] = b;
    g_eager.granules_dirty = true;
    return b;
}

static void set_entry(u64 page, u32 value) {
    u32 b = block_of((u32)(page >> SHADER_DIRECTORY_GRANULE_SHIFT), value != 0);
    if (!b)
        return;
    u32 index = (u32)((page >> SHADER_DIRECTORY_PAGE_SHIFT) & (BLOCK_ENTRIES - 1));
    g_eager.blocks[b][index] = value;
    g_eager.dirty[b] |= 1u << (index / CHUNK_ENTRIES);
}

// Slots removed whose work is done become free. Lock held.
static void retire_slots() {
    for (u32 s = 0; s < g_eager.high; s++) {
        Slot& slot = g_eager.slots[s];
        if (!slot.retiring || !slot.point_taken || !gpu_retire_point_reached(slot.freed))
            continue;
        if (slot.hold)
            slot.hold->Release();
        free(slot.seed);
        slot = {};
    }
}

u32 gpu_eager_add(u64 page, u64 tile, u64 window, ID3D12Resource* hold, const void* contents) {
    u32* seed = (u32*)malloc(SNAPSHOT_BYTES);
    if (!g_eager.ready || (page >> SHADER_DIRECTORY_GRANULE_SHIFT) >= SHADER_DIRECTORY_GRANULES || !tile ||
        !window || !seed) {
        free(seed);
        if (hold)
            hold->Release();
        return 0;
    }
    memcpy(seed, contents, SNAPSHOT_BYTES);
    AcquireSRWLockExclusive(&g_eager.lock);
    retire_slots();
    if (g_eager.stopped) {
        ReleaseSRWLockExclusive(&g_eager.lock);
        free(seed);
        if (hold)
            hold->Release();
        return 0;
    }
    u32 s = 0;
    while (s < g_eager.high && (g_eager.slots[s].page || g_eager.slots[s].retiring))
        s++;
    if (s == LIVE_SLOTS || !block_of((u32)(page >> SHADER_DIRECTORY_GRANULE_SHIFT), true)) {
        ReleaseSRWLockExclusive(&g_eager.lock);
        free(seed);
        if (hold)
            hold->Release();
        return 0;
    }
    if (s == g_eager.high)
        g_eager.high++;
    Slot& slot = g_eager.slots[s];
    slot = {};
    slot.page = page;
    slot.hold = hold;
    slot.seed = seed;
    // Work handed until now may write the tile without noting it (the entry isn't up yet): once it is
    // done, a sync carries what it wrote.
    slot.settling = true;
    gpu_handed_point(&slot.settle);
    slot.info[0] = (u32)tile;
    slot.info[1] = (u32)(tile >> 32);
    slot.info[2] = (u32)window;
    slot.info[3] = (u32)(window >> 32);
    g_eager.clears[g_eager.clear_count++] = s;
    g_eager.info_dirty = true;
    set_entry(page, s + 1);
    InterlockedIncrement(&g_eager.live);
    g_eager.stats.added++;
    ReleaseSRWLockExclusive(&g_eager.lock);
    return s + 1;
}

u32 gpu_eager_stop(u64* pages, u32 max) {
    AcquireSRWLockExclusive(&g_eager.lock);
    g_eager.stopped = true;
    u32 n = 0;
    for (u32 s = 0; s < g_eager.high && n < max; s++)
        if (g_eager.slots[s].page)
            pages[n++] = g_eager.slots[s].page;
    ReleaseSRWLockExclusive(&g_eager.lock);
    return n;
}

void gpu_eager_remove(u32 slot) {
    if (slot >= LIVE_SLOTS)
        return;
    AcquireSRWLockExclusive(&g_eager.lock);
    Slot& s = g_eager.slots[slot];
    if (s.page && !s.retiring) {
        set_entry(s.page, 0);
        memset(s.info, 0, sizeof(s.info));
        s.page = 0;
        s.retiring = true;
        s.point_taken = false;
        // A sync still waiting finds the slot gone (see gpu_eager_record); its bits go to zero.
        g_eager.clears[g_eager.clear_count++] = slot;
        free(s.seed);
        s.seed = nullptr;
        s.settling = false;
        g_eager.info_dirty = true;
        InterlockedDecrement(&g_eager.live);
        g_eager.stats.removed++;
    }
    ReleaseSRWLockExclusive(&g_eager.lock);
}

// Lock held.
static void queue_sync(u32 slot) {
    if (g_eager.slots[slot].page && !g_eager.synced[slot]) {
        g_eager.synced[slot] = true;
        g_eager.syncs[g_eager.sync_count++] = slot;
    }
}

void gpu_eager_merge(u32 slot) {
    if (slot >= LIVE_SLOTS)
        return;
    AcquireSRWLockExclusive(&g_eager.lock);
    queue_sync(slot);
    ReleaseSRWLockExclusive(&g_eager.lock);
}

// Slots whose work handed before they were taken is done get their sync. Lock held.
static void settle_slots() {
    for (u32 s = 0; s < g_eager.high; s++) {
        Slot& slot = g_eager.slots[s];
        if (slot.settling && !slot.seed && gpu_retire_point_reached(slot.settle)) {
            slot.settling = false;
            queue_sync(s);
        }
    }
}

bool gpu_eager_pending() {
    if (!g_eager.ready)
        return false;
    AcquireSRWLockExclusive(&g_eager.lock);
    settle_slots();
    bool pending = g_eager.granules_dirty || g_eager.info_dirty || g_eager.clear_count || g_eager.sync_count;
    for (u32 b = 1; b < g_eager.block_count && !pending; b++)
        pending = g_eager.dirty[b] != 0;
    for (u32 s = 0; s < g_eager.high && !pending; s++)
        pending = g_eager.slots[s].seed != nullptr;
    ReleaseSRWLockExclusive(&g_eager.lock);
    return pending;
}

static void global_barrier(ID3D12GraphicsCommandList7* list, D3D12_BARRIER_SYNC sync_before,
                           D3D12_BARRIER_ACCESS access_before, D3D12_BARRIER_SYNC sync_after,
                           D3D12_BARRIER_ACCESS access_after) {
    D3D12_GLOBAL_BARRIER b = {sync_before, sync_after, access_before, access_after};
    D3D12_BARRIER_GROUP group = {D3D12_BARRIER_TYPE_GLOBAL, 1};
    group.pGlobalBarriers = &b;
    list->Barrier(1, &group);
}

// A dispatch record of cs_sync for `slot`, every 4 KiB of its page.
static void write_sync_record(u32* r, u32 slot, const u32* info) {
    r[0] = slot;
    r[1] = 0xFFFFu;
    r[2] = info[0]; // the tile
    r[3] = info[1];
    r[4] = info[2]; // title memory
    r[5] = info[3];
    r[6] = 16;
    r[7] = 1;
    r[8] = 1;
}

bool gpu_eager_record(ID3D12GraphicsCommandList* list, GpuRing* staging) {
    if (!g_eager.ready)
        return false;
    ID3D12GraphicsCommandList7* l7 = nullptr;
    if (FAILED(list->QueryInterface(IID_PPV_ARGS(&l7))))
        return false;
    AcquireSRWLockExclusive(&g_eager.lock);
    settle_slots();
    // Syncs of slots removed since they were asked for are dropped.
    u32 syncs = 0, seeds = 0;
    for (u32 i = 0; i < g_eager.sync_count; i++) {
        u32 slot = g_eager.syncs[i];
        g_eager.synced[slot] = false;
        if (g_eager.slots[slot].page)
            g_eager.syncs[syncs++] = slot;
    }
    for (u32 s = 0; s < g_eager.high; s++)
        seeds += g_eager.slots[s].seed != nullptr;
    u64 bytes = (g_eager.info_dirty ? INFO_BYTES : 0) + (g_eager.granules_dirty ? GRANULE_ENTRIES * 4 : 0) +
                (u64)seeds * SNAPSHOT_BYTES;
    for (u32 b = 1; b < g_eager.block_count; b++)
        for (u32 c = 0; c < CHUNKS; c++)
            bytes += (g_eager.dirty[b] >> c & 1) ? CHUNK_ENTRIES * 4 : 0;
    bytes = ALIGN_UP(bytes, 256) + (u64)syncs * RECORD_BYTES;
    bool any = bytes > 0 || g_eager.clear_count;
    u64 at = 0;
    if (!any || !gpu_ring_alloc(staging, bytes ? bytes : 256, 256, &at)) {
        g_eager.sync_count = 0;
        for (u32 i = 0; i < syncs; i++) // asked for again
            queue_sync(g_eager.syncs[i]);
        ReleaseSRWLockExclusive(&g_eager.lock);
        l7->Release();
        return false;
    }
    // Bits of slots taken or removed go to zero; then the info naming the slots' tiles and windows. In that
    // order, with a barrier between: a flush on another queue never pairs a slot's info with bits that
    // aren't its own.
    for (u32 i = 0; i < g_eager.clear_count; i++) {
        u32 s = g_eager.clears[i];
        l7->CopyBufferRegion(g_eager.eager, SHADER_EAGER_BITS_OFFSET + (u64)s * SHADER_EAGER_SLOT_BITS_BYTES,
                             g_eager.zeros, 0, SHADER_EAGER_SLOT_BITS_BYTES);
        l7->CopyBufferRegion(g_eager.eager, SHADER_EAGER_SUMMARY_OFFSET + (u64)s * 4, g_eager.zeros, 0, 4);
    }
    if (g_eager.clear_count)
        global_barrier(l7, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_SYNC_COPY,
                       D3D12_BARRIER_ACCESS_COPY_DEST);
    g_eager.clear_count = 0;
    u64 pos = at;
    // New slots' snapshots: what title memory held when they were taken (the tile copied back).
    for (u32 s = 0; s < g_eager.high; s++) {
        Slot& slot = g_eager.slots[s];
        if (!slot.seed)
            continue;
        memcpy(staging->mapped + pos, slot.seed, SNAPSHOT_BYTES);
        l7->CopyBufferRegion(g_eager.snapshots, (u64)s * SNAPSHOT_BYTES, staging->buffer, pos, SNAPSHOT_BYTES);
        pos += SNAPSHOT_BYTES;
        free(slot.seed);
        slot.seed = nullptr;
    }
    if (g_eager.info_dirty) {
        u32* info = (u32*)(staging->mapped + pos);
        memset(info, 0, INFO_BYTES);
        for (u32 s = 0; s < g_eager.high; s++)
            memcpy(info + s * 4, g_eager.slots[s].info, 16);
        l7->CopyBufferRegion(g_eager.info, 0, staging->buffer, pos, INFO_BYTES);
        pos += INFO_BYTES;
        g_eager.info_dirty = false;
    }
    if (g_eager.granules_dirty) {
        memcpy(staging->mapped + pos, g_eager.granules, GRANULE_ENTRIES * 4);
        l7->CopyBufferRegion(g_eager.eager, SHADER_EAGER_GRANULES_OFFSET, staging->buffer, pos,
                             GRANULE_ENTRIES * 4);
        pos += GRANULE_ENTRIES * 4;
        g_eager.granules_dirty = false;
    }
    for (u32 b = 1; b < g_eager.block_count; b++) {
        for (u32 c = 0; c < CHUNKS; c++) {
            if (!(g_eager.dirty[b] >> c & 1))
                continue;
            memcpy(staging->mapped + pos, &g_eager.blocks[b][c * CHUNK_ENTRIES], CHUNK_ENTRIES * 4);
            l7->CopyBufferRegion(g_eager.eager,
                                 SHADER_EAGER_BLOCKS_OFFSET + (u64)b * SHADER_DIRECTORY_BLOCK_BYTES +
                                     (u64)c * CHUNK_ENTRIES * 4,
                                 staging->buffer, pos, CHUNK_ENTRIES * 4);
            pos += CHUNK_ENTRIES * 4;
        }
        g_eager.dirty[b] = 0;
    }
    // Removed slots: no submission handed after this list sees their entries or info.
    for (u32 s = 0; s < g_eager.high; s++) {
        Slot& slot = g_eager.slots[s];
        if (slot.retiring && !slot.point_taken) {
            gpu_retire_point(&slot.freed);
            slot.point_taken = true;
        }
    }
    if (syncs) {
        u64 records = ALIGN_UP(pos, 256);
        u32* r = (u32*)(staging->mapped + records);
        for (u32 i = 0; i < syncs; i++, r += RECORD_BYTES / 4)
            write_sync_record(r, g_eager.syncs[i], g_eager.slots[g_eager.syncs[i]].info);
        // After this list's copies (snapshots, uploads into tiles); before the title's work, which waits
        // for the list.
        global_barrier(l7, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_DEST,
                       D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
        l7->SetComputeRootSignature(g_eager.signature);
        l7->SetPipelineState(g_eager.sync);
        l7->SetComputeRootUnorderedAccessView(ROOT_EAGER, g_eager.eager_address);
        l7->SetComputeRootUnorderedAccessView(ROOT_SNAPSHOTS, g_eager.snapshots_address);
        l7->ExecuteIndirect(g_eager.records, syncs, staging->buffer, records, nullptr, 0);
        g_eager.stats.merges += syncs;
    }
    g_eager.sync_count = 0;
    ReleaseSRWLockExclusive(&g_eager.lock);
    l7->Release();
    return true;
}

u64 gpu_eager_flush_bytes() {
    return FLUSH_BYTES;
}

bool gpu_eager_record_flush(ID3D12GraphicsCommandList7* list, u32 queue) {
    if (!g_eager.ready || queue >= GPU_MAX_QUEUES)
        return false;
    AcquireSRWLockExclusive(&g_eager.lock);
    if (!g_eager.scratch[queue])
        g_eager.scratch[queue] = make_buffer(D3D12_HEAP_TYPE_DEFAULT, FLUSH_BYTES, "eager units: flush records");
    ID3D12Resource* scratch = g_eager.scratch[queue];
    ReleaseSRWLockExclusive(&g_eager.lock);
    return scratch && gpu_eager_record_flush_at(list, scratch, 0);
}

bool gpu_eager_record_flush_at(ID3D12GraphicsCommandList7* list, ID3D12Resource* scratch, u64 offset) {
    if (!g_eager.ready || !scratch)
        return false;
    InterlockedIncrement((volatile long*)&g_eager.stats.flushes);
    u64 records = scratch->GetGPUVirtualAddress() + offset;
    // The queue's earlier work, whatever it wrote: done before the bits and tiles are read. Then the
    // records, read as indirect arguments.
    global_barrier(list, D3D12_BARRIER_SYNC_ALL,
                   D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_COPY_DEST,
                   D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                   D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
    list->SetComputeRootSignature(g_eager.signature);
    list->SetPipelineState(g_eager.compact);
    list->SetComputeRoot32BitConstant(ROOT_PARAMS, LIVE_SLOTS, 0);
    list->SetComputeRootUnorderedAccessView(ROOT_SRC, g_eager.info->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(ROOT_DST, records);
    list->SetComputeRootUnorderedAccessView(ROOT_EAGER, g_eager.eager_address);
    list->SetComputeRootUnorderedAccessView(ROOT_SNAPSHOTS, g_eager.snapshots_address);
    list->Dispatch(1, 1, 1);
    global_barrier(list, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
                   D3D12_BARRIER_SYNC_EXECUTE_INDIRECT | D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                   D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
    list->SetPipelineState(g_eager.flush);
    list->ExecuteIndirect(g_eager.records, LIVE_SLOTS, scratch, offset + RECORDS_AT, scratch, offset);
    // Title memory written before what follows (the fence value write, then the signal).
    global_barrier(list, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
                   D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COMMON);
    return true;
}

// Dwords a thread group of cs_mark notes, and the most one pass notes (larger writes go untracked).
#define MARK_GROUP_DWORDS 256u
#define MARK_MAX_BYTES    ((u64)65535 * MARK_GROUP_DWORDS * 4)

bool gpu_eager_record_mark(ID3D12GraphicsCommandList7* list, u64 address, u64 bytes) {
    if (!g_eager.ready || !bytes || bytes > MARK_MAX_BYTES)
        return false;
    // After the write: a flush on another queue that takes the bits finds what they name written.
    global_barrier(list, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COPY_DEST | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
                   D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
    list->SetComputeRootSignature(g_eager.signature);
    list->SetPipelineState(g_eager.mark);
    u32 constants[3] = {(u32)address, (u32)(address >> 32), (u32)bytes};
    list->SetComputeRoot32BitConstants(ROOT_PARAMS, 3, constants, 0);
    list->SetComputeRootUnorderedAccessView(ROOT_EAGER, g_eager.eager_address);
    u64 dwords = ((address & 3) + bytes + 3) / 4;
    list->Dispatch((u32)((dwords + MARK_GROUP_DWORDS - 1) / MARK_GROUP_DWORDS), 1, 1);
    return true;
}

void gpu_eager_stats(EagerStats* out) {
    AcquireSRWLockExclusive(&g_eager.lock);
    *out = g_eager.stats;
    out->live = (u32)g_eager.live;
    g_eager.stats = {};
    ReleaseSRWLockExclusive(&g_eager.lock);
}
