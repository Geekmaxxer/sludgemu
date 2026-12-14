#include "gpu/list_pool.h"

#include <stdlib.h>
#include <string.h>

#include "common/log.h"

// More lists in flight than this means the GPU is far behind the queue (or blocked on later work).
#define POOL_LARGE         16
#define POOL_TRIM_MIN_KEEP 6u
#define POOL_TRIM_HEADROOM 4u
#define POOL_TRIM_GRACE_MS 30000u
#define POOL_TRIM_STEP_MS  5000u

// Retires idle completed list/allocator pairs after a transient backlog burst has stayed quiet for
// POOL_TRIM_GRACE_MS, keeping at least max(in_flight + POOL_TRIM_HEADROOM, POOL_TRIM_MIN_KEEP).
static void trim_idle(GpuListPool* pool, u64 completed) {
    if (pool->order.count <= POOL_TRIM_MIN_KEEP)
        return;
    u64 now = GetTickCount64();
    if (now < pool->last_grow_ms || now - pool->last_grow_ms < POOL_TRIM_GRACE_MS)
        return;
    if (pool->last_trim_ms && now >= pool->last_trim_ms && now - pool->last_trim_ms < POOL_TRIM_STEP_MS)
        return;
    pool->last_trim_ms = now;
    u32 in_flight = 0;
    for (u32 i = 0; i < pool->order.count; i++)
        if (pool->order.submissions[i] > completed)
            in_flight++;
    u32 keep = in_flight + POOL_TRIM_HEADROOM;
    if (keep < POOL_TRIM_MIN_KEEP)
        keep = POOL_TRIM_MIN_KEEP;
    if (pool->order.count <= keep)
        return;
    u32 dropped = 0, moved_from = 0;
    while (pool->order.count > keep && reuse_drop_oldest(&pool->order, completed, &dropped, &moved_from)) {
        gpu_retire(pool->entries[dropped].list);
        gpu_retire(pool->entries[dropped].allocator);
        if (moved_from != dropped) {
            pool->entries[dropped] = pool->entries[moved_from];
            memset(&pool->entries[moved_from], 0, sizeof(GpuPooledList));
        } else {
            memset(&pool->entries[dropped], 0, sizeof(GpuPooledList));
        }
    }
}

ID3D12GraphicsCommandList8* gpu_list_pool_begin(GpuListPool* pool, u64 completed, u32* entry) {
    trim_idle(pool, completed);
    bool created = false;
    u32 e = reuse_take(&pool->order, completed, &created);
    if (e != ~0u && reuse_capacity(&pool->order) > pool->entries_capacity) {
        u32 capacity = reuse_capacity(&pool->order);
        GpuPooledList* grown = (GpuPooledList*)realloc(pool->entries, capacity * sizeof(GpuPooledList));
        if (grown) {
            memset(grown + pool->entries_capacity, 0,
                   (capacity - pool->entries_capacity) * sizeof(GpuPooledList));
            pool->entries = grown;
            pool->entries_capacity = capacity;
        } else {
            e = ~0u;
        }
    }
    if (e == ~0u) {
        LOG_E("gpu", "%s: out of memory for another command list", pool->name);
        return nullptr;
    }
    if (created) {
        pool->last_grow_ms = GetTickCount64();
        if (pool->order.count >= POOL_LARGE && !(pool->order.count & (pool->order.count - 1)))
            LOG_W("gpu", "%s: %u lists in flight; the queue is far behind", pool->name, pool->order.count);
    }

    GpuPooledList& l = pool->entries[e];
    HRESULT hr;
    if (!l.list) { // new, or its creation failed before
        ID3D12Device13* device = gpu_device();
        hr = l.allocator ? S_OK : device->CreateCommandAllocator(pool->type, IID_PPV_ARGS(&l.allocator));
        if (SUCCEEDED(hr))
            hr = device->CreateCommandList(0, pool->type, l.allocator, nullptr, IID_PPV_ARGS(&l.list));
        if (SUCCEEDED(hr))
            gpu_set_name(l.list, "%s %u", pool->name, e);
    } else {
        hr = l.allocator->Reset(); // the GPU finished its last submission (reuse_take)
        if (SUCCEEDED(hr))
            hr = l.list->Reset(l.allocator, nullptr);
        if (SUCCEEDED(hr))
            gpu_dred_reset_list(l.list);
    }
    if (FAILED(hr)) {
        if (!gpu_device_lost(hr))
            LOG_E("gpu", "%s: cannot record (0x%08lx)", pool->name, (unsigned long)hr);
        return nullptr;
    }
    *entry = e;
    return l.list;
}

void gpu_list_pool_submitted(GpuListPool* pool, u32 entry, u64 number) {
    reuse_submitted(&pool->order, entry, number);
}

void gpu_list_pool_discard(GpuListPool* pool, u32 entry) {
    if (entry >= pool->order.count)
        return;
    // No order surgery and no allocation: the entry is taken and unsubmitted, so reuse_take hands
    // it out again (its last submission finished, or it never had one) and begin, seeing a null
    // list, creates a fresh allocator and list for it. Zeroing it is what keeps the retired
    // pointers from being reused or retired a second time by gpu_list_pool_release.
    gpu_retire(pool->entries[entry].list);
    gpu_retire(pool->entries[entry].allocator);
    memset(&pool->entries[entry], 0, sizeof(GpuPooledList));
}

void gpu_list_pool_release(GpuListPool* pool) {
    for (u32 i = 0; i < pool->order.count; i++) {
        gpu_retire(pool->entries[i].list);
        gpu_retire(pool->entries[i].allocator);
    }
    free(pool->entries);
    pool->entries = nullptr;
    pool->entries_capacity = 0;
    pool->last_grow_ms = 0;
    pool->last_trim_ms = 0;
    reuse_free(&pool->order);
}
