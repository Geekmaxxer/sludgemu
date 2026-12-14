#pragma once

// Bounded, GPU-idle-gated recycle pool for retired, unmapped placed-view reserved textures.
//
// Desktop CreateReservedResource2 allocates only GPU virtual address space (no physical memory) but
// costs ~200 us per call in WDDM/D3D12. Placed-view streaming creates and destroys tens of thousands
// of reserved textures across ~100-200 unique desktop shapes. Recycling retired unmapped reserved
// resources once all GPU work (including tile unmapping) has completed and no external reference
// remains avoids repeated CreateReservedResource2 calls with zero VRAM cost.
//
// Pure data structure without device calls or locking: callers serialize access and release/retire
// evicted handles outside the pool lock.

#include <d3d12.h>
#include <string.h>

#include "common/types.h"
#include "gpu/gpu.h"

#define RESERVED_POOL_READY_CAP    1024u
#define RESERVED_POOL_BUCKETS      2048u
#define RESERVED_POOL_PENDING_CAP  4096u
#define RESERVED_POOL_MAX_DEFER_MS 5000ull
#define RESERVED_POOL_NONE         0xFFFFu

struct ReservedTextureKey {
    u64 width;
    u32 height;
    u32 dimension;
    u32 format;
    u32 flags;
    u16 depth_or_array;
    u16 mip_levels;
};

inline u16 reserved_texture_full_mips(u32 dimension, u64 width, u32 height, u16 depth_or_array) {
    u64 largest = width > height ? width : height;
    if (dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && depth_or_array > largest)
        largest = depth_or_array;
    u16 levels = 1;
    while (largest > 1) {
        largest >>= 1;
        levels++;
    }
    return levels;
}

inline bool reserved_texture_key_equal(const ReservedTextureKey& a, const ReservedTextureKey& b) {
    return a.width == b.width && a.height == b.height && a.dimension == b.dimension && a.format == b.format &&
           a.flags == b.flags && a.depth_or_array == b.depth_or_array && a.mip_levels == b.mip_levels;
}

inline u32 reserved_texture_key_hash(const ReservedTextureKey& k) {
    u64 h = 0x9E3779B97F4A7C15ull;
    auto mix = [&](u64 v) {
        h ^= v;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= h >> 31;
    };
    mix(k.width);
    mix(((u64)k.dimension << 32) | k.height);
    mix(((u64)k.format << 32) | k.flags);
    mix(((u64)k.depth_or_array << 16) | k.mip_levels);
    return (u32)(h ^ (h >> 32));
}

inline bool reserved_texture_key_from_desc1(const D3D12_RESOURCE_DESC1& d, ReservedTextureKey* out) {
    if (d.SampleDesc.Count != 1 || d.SampleDesc.Quality != 0)
        return false;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        return false;
    if (d.SamplerFeedbackMipRegion.Width || d.SamplerFeedbackMipRegion.Height ||
        d.SamplerFeedbackMipRegion.Depth)
        return false;
    if (!d.Width || !d.Height || !d.DepthOrArraySize)
        return false;
    out->width = d.Width;
    out->height = d.Height;
    out->dimension = (u32)d.Dimension;
    out->format = (u32)d.Format;
    out->flags = (u32)d.Flags;
    out->depth_or_array = d.DepthOrArraySize;
    out->mip_levels =
        d.MipLevels ? d.MipLevels : reserved_texture_full_mips((u32)d.Dimension, d.Width, d.Height, d.DepthOrArraySize);
    return true;
}

inline bool reserved_texture_key_from_desc(const D3D12_RESOURCE_DESC& d, ReservedTextureKey* out) {
    if (d.SampleDesc.Count != 1 || d.SampleDesc.Quality != 0)
        return false;
    if (d.Layout != D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)
        return false;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        return false;
    if (!d.Width || !d.Height || !d.DepthOrArraySize)
        return false;
    out->width = d.Width;
    out->height = d.Height;
    out->dimension = (u32)d.Dimension;
    out->format = (u32)d.Format;
    out->flags = (u32)d.Flags;
    out->depth_or_array = d.DepthOrArraySize;
    out->mip_levels =
        d.MipLevels ? d.MipLevels : reserved_texture_full_mips((u32)d.Dimension, d.Width, d.Height, d.DepthOrArraySize);
    return true;
}

struct ReservedTexturePool {
    struct ReadySlot {
        void* resource;
        ReservedTextureKey key;
        u32 hash;
        u16 hash_next;
        u16 lru_prev;
        u16 lru_next;
    };
    struct PendingSlot {
        void* resource;
        ReservedTextureKey key;
        GpuRetirePoint point;
        u64 retired_ms;
    };

    ReadySlot ready[RESERVED_POOL_READY_CAP];
    u16 buckets[RESERVED_POOL_BUCKETS];
    PendingSlot pending[RESERVED_POOL_PENDING_CAP];
    u16 free_head;
    u16 lru_head;
    u16 lru_tail;
    u16 ready_count;
    u32 pending_count;
    bool initialized;

    u64 hits;
    u64 misses;
    u64 retired;
    u64 promoted;
    u64 evicted_ready;
    u64 evicted_pending;
};

inline void reserved_pool_ensure_init(ReservedTexturePool* p) {
    if (p->initialized)
        return;
    for (u32 i = 0; i < RESERVED_POOL_BUCKETS; i++)
        p->buckets[i] = RESERVED_POOL_NONE;
    for (u16 i = 0; i < RESERVED_POOL_READY_CAP; i++) {
        p->ready[i].resource = nullptr;
        p->ready[i].hash_next = (i + 1u < RESERVED_POOL_READY_CAP) ? (u16)(i + 1u) : RESERVED_POOL_NONE;
        p->ready[i].lru_prev = RESERVED_POOL_NONE;
        p->ready[i].lru_next = RESERVED_POOL_NONE;
    }
    p->free_head = 0;
    p->lru_head = RESERVED_POOL_NONE;
    p->lru_tail = RESERVED_POOL_NONE;
    p->ready_count = 0;
    p->pending_count = 0;
    p->initialized = true;
}

inline void reserved_pool_unlink_lru(ReservedTexturePool* p, u16 idx) {
    ReservedTexturePool::ReadySlot& s = p->ready[idx];
    if (s.lru_prev != RESERVED_POOL_NONE)
        p->ready[s.lru_prev].lru_next = s.lru_next;
    else
        p->lru_head = s.lru_next;
    if (s.lru_next != RESERVED_POOL_NONE)
        p->ready[s.lru_next].lru_prev = s.lru_prev;
    else
        p->lru_tail = s.lru_prev;
    s.lru_prev = RESERVED_POOL_NONE;
    s.lru_next = RESERVED_POOL_NONE;
}

inline void reserved_pool_link_lru_head(ReservedTexturePool* p, u16 idx) {
    ReservedTexturePool::ReadySlot& s = p->ready[idx];
    s.lru_prev = RESERVED_POOL_NONE;
    s.lru_next = p->lru_head;
    if (p->lru_head != RESERVED_POOL_NONE)
        p->ready[p->lru_head].lru_prev = idx;
    else
        p->lru_tail = idx;
    p->lru_head = idx;
}

inline void reserved_pool_unlink_bucket(ReservedTexturePool* p, u16 idx) {
    u32 b = p->ready[idx].hash & (RESERVED_POOL_BUCKETS - 1u);
    u16* link = &p->buckets[b];
    while (*link != RESERVED_POOL_NONE && *link != idx)
        link = &p->ready[*link].hash_next;
    if (*link == idx)
        *link = p->ready[idx].hash_next;
    p->ready[idx].hash_next = RESERVED_POOL_NONE;
}

inline void* reserved_pool_pop_ready(ReservedTexturePool* p, const ReservedTextureKey& key,
                                     bool count_miss = true) {
    reserved_pool_ensure_init(p);
    if (!p->ready_count) {
        if (count_miss)
            p->misses++;
        return nullptr;
    }
    u32 hash = reserved_texture_key_hash(key);
    u32 b = hash & (RESERVED_POOL_BUCKETS - 1u);
    u16* link = &p->buckets[b];
    while (*link != RESERVED_POOL_NONE) {
        u16 idx = *link;
        ReservedTexturePool::ReadySlot& s = p->ready[idx];
        if (s.hash == hash && reserved_texture_key_equal(s.key, key)) {
            void* resource = s.resource;
            *link = s.hash_next;
            s.resource = nullptr;
            reserved_pool_unlink_lru(p, idx);
            s.hash_next = p->free_head;
            p->free_head = idx;
            p->ready_count--;
            p->hits++;
            return resource;
        }
        link = &s.hash_next;
    }
    if (count_miss)
        p->misses++;
    return nullptr;
}

inline void reserved_pool_insert_ready(ReservedTexturePool* p, void* resource, const ReservedTextureKey& key,
                                       void** out_evicted_release) {
    reserved_pool_ensure_init(p);
    *out_evicted_release = nullptr;
    u16 idx = p->free_head;
    if (idx == RESERVED_POOL_NONE) {
        idx = p->lru_tail;
        reserved_pool_unlink_lru(p, idx);
        reserved_pool_unlink_bucket(p, idx);
        *out_evicted_release = p->ready[idx].resource;
        p->ready[idx].resource = nullptr;
        p->ready_count--;
        p->evicted_ready++;
    } else {
        p->free_head = p->ready[idx].hash_next;
    }
    u32 hash = reserved_texture_key_hash(key);
    u32 b = hash & (RESERVED_POOL_BUCKETS - 1u);
    ReservedTexturePool::ReadySlot& s = p->ready[idx];
    s.resource = resource;
    s.key = key;
    s.hash = hash;
    s.hash_next = p->buckets[b];
    p->buckets[b] = idx;
    reserved_pool_link_lru_head(p, idx);
    p->ready_count++;
}

typedef bool (*ReservedPointReachedFn)(const GpuRetirePoint& point, void* ctx);
typedef bool (*ReservedSoleOwnerFn)(void* resource, void* ctx);

inline void reserved_pool_drain_pending(ReservedTexturePool* p, u32 max_scan, u64 now_ms,
                                        ReservedPointReachedFn point_reached, ReservedSoleOwnerFn sole_owner,
                                        void* ctx, void** out_release, u32* out_release_n, u32 release_cap,
                                        void** out_retire, u32* out_retire_n, u32 retire_cap) {
    reserved_pool_ensure_init(p);
    u32 i = 0;
    u32 kept = 0;
    u32 scanned = 0;
    while (i < p->pending_count && scanned < max_scan) {
        ReservedTexturePool::PendingSlot& e = p->pending[i];
        if (!point_reached(e.point, ctx))
            break; // retire points are monotonic in FIFO insertion order
        scanned++;
        if (sole_owner(e.resource, ctx)) {
            if (p->ready_count == RESERVED_POOL_READY_CAP && *out_release_n >= release_cap)
                break;
            void* evicted = nullptr;
            reserved_pool_insert_ready(p, e.resource, e.key, &evicted);
            if (evicted)
                out_release[(*out_release_n)++] = evicted;
            p->promoted++;
            i++;
        } else {
            if (now_ms >= e.retired_ms && (now_ms - e.retired_ms) >= RESERVED_POOL_MAX_DEFER_MS &&
                *out_retire_n < retire_cap) {
                out_retire[(*out_retire_n)++] = e.resource;
                p->evicted_pending++;
            } else {
                if (kept != i)
                    p->pending[kept] = e;
                kept++;
            }
            i++;
        }
    }
    u32 rem = p->pending_count - i;
    if (rem && kept != i)
        memmove(&p->pending[kept], &p->pending[i], (usize)rem * sizeof(ReservedTexturePool::PendingSlot));
    p->pending_count = kept + rem;
}

inline void reserved_pool_push_pending(ReservedTexturePool* p, void* resource, const ReservedTextureKey& key,
                                       const GpuRetirePoint& point, u64 now_ms, void** out_overflow_retire) {
    reserved_pool_ensure_init(p);
    *out_overflow_retire = nullptr;
    if (p->pending_count == RESERVED_POOL_PENDING_CAP) {
        *out_overflow_retire = p->pending[0].resource;
        memmove(&p->pending[0], &p->pending[1],
                (RESERVED_POOL_PENDING_CAP - 1u) * sizeof(ReservedTexturePool::PendingSlot));
        p->pending_count--;
        p->evicted_pending++;
    }
    p->pending[p->pending_count++] = {resource, key, point, now_ms};
    p->retired++;
}
