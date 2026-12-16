#pragma once

#include <windows.h>

#include "common/types.h"

// 4 MiB-bucketed epoch table and entry-merge helpers for cached read-only root-view page-table
// translations (command_list.cpp).
//
// Root views reach at most ROOT_VIEW_REACH (4 MiB == 1 << ROOT_VIEW_EPOCH_SHIFT). Any reach
// [page_va, address + reach) therefore lies strictly within two adjacent 4 MiB buckets:
// b = page_va >> 22 and b + 1. Summing those two monotonic bucket counters plus a global fallback
// epoch isolates unrelated streaming texture map/unmap events from live CBV/SRV pages while still
// invalidating any view whose reach overlaps a mapping change.

#define ROOT_VIEW_EPOCH_SHIFT   22u // 4 MiB (matches ROOT_VIEW_REACH)
#define ROOT_VIEW_EPOCH_BUCKETS 4096u
#define ROOT_VIEW_EPOCH_MASK    (ROOT_VIEW_EPOCH_BUCKETS - 1u)

#define ROOT_VIEW_FLAG_BITS  3u
#define ROOT_VIEW_PAGES_BITS 7u
#define ROOT_VIEW_EPOCH_BITS 29u
#define ROOT_VIEW_PAGE_BITS  25u

struct RootViewEpochTable {
    volatile long bucket[ROOT_VIEW_EPOCH_BUCKETS];
    volatile long global;
};

inline u32 root_view_epoch_read(const RootViewEpochTable* t, u64 page_va) {
    u64 b = page_va >> ROOT_VIEW_EPOCH_SHIFT;
    long e0 = *(const volatile long*)&t->bucket[b & ROOT_VIEW_EPOCH_MASK];
    long e1 = *(const volatile long*)&t->bucket[(b + 1u) & ROOT_VIEW_EPOCH_MASK];
    long eg = *(const volatile long*)&t->global;
    return (u32)(e0 + e1 + eg);
}

inline void root_view_epoch_bump_range(RootViewEpochTable* t, u64 base, u64 size) {
    if (!base || !size || size >= ((u64)ROOT_VIEW_EPOCH_BUCKETS << ROOT_VIEW_EPOCH_SHIFT)) {
        InterlockedIncrement(&t->global);
        return;
    }
    u64 end = base + size - 1u;
    if (end < base) {
        InterlockedIncrement(&t->global);
        return;
    }
    u64 b0 = base >> ROOT_VIEW_EPOCH_SHIFT;
    u64 b1 = end >> ROOT_VIEW_EPOCH_SHIFT;
    if (b1 - b0 + 1u >= ROOT_VIEW_EPOCH_BUCKETS) {
        InterlockedIncrement(&t->global);
        return;
    }
    for (u64 k = b0; k <= b1; k++)
        InterlockedIncrement(&t->bucket[k & ROOT_VIEW_EPOCH_MASK]);
}

inline void root_view_epoch_bump_all(RootViewEpochTable* t) {
    InterlockedIncrement(&t->global);
}

// Computes an updated g_root_views entry when `seen` missed or had fewer pages/flags than
// (`base_key`, `pin_pages`, `need_flags`). Preserves prior flags when `same_key && pin_pages >= prev_pages`
// so CBV (unaligned) and SRV (wide) views on the same page coalesce instead of thrashing each other.
inline bool root_view_entry_merge(u64 seen, u64 base_key, u64 pin_pages, u64 need_flags, u64* out_entry) {
    const u64 key_mask = ~((1ull << (ROOT_VIEW_PAGES_BITS + ROOT_VIEW_FLAG_BITS)) - 1u);
    const u64 flag_mask = (1ull << ROOT_VIEW_FLAG_BITS) - 1u;
    const u64 pages_mask = (1ull << ROOT_VIEW_PAGES_BITS) - 1u;
    bool same_key = (seen & key_mask) == base_key;
    u64 prev_flags = same_key ? (seen & flag_mask) : 0u;
    u64 prev_pages = same_key ? ((seen >> ROOT_VIEW_FLAG_BITS) & pages_mask) : 0u;
    if (!same_key) {
        *out_entry = base_key | (pin_pages << ROOT_VIEW_FLAG_BITS) | need_flags;
        return true;
    }
    if (pin_pages >= prev_pages) {
        u64 merged_flags = prev_flags | need_flags;
        if (merged_flags != prev_flags || pin_pages > prev_pages) {
            *out_entry = base_key | (pin_pages << ROOT_VIEW_FLAG_BITS) | merged_flags;
            return true;
        }
        return false;
    }
    if ((need_flags & ~prev_flags) != 0) {
        *out_entry = base_key | (pin_pages << ROOT_VIEW_FLAG_BITS) | need_flags;
        return true;
    }
    return false;
}
