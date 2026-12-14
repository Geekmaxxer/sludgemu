#pragma once

#include "common/types.h"

// Spill tiering and tail-trimming policies for desktop D3D12 command allocators and split lists.
//
// Desktop drivers retain command-allocator memory chunks across ID3D12CommandAllocator::Reset() until
// the allocator is released. Titles that rotate hundreds of command allocators FIFO across both small
// (1-8 segment) recordings and occasional heavy (16-92 segment) bursts otherwise poison every primary
// desktop allocator to the burst high-water mark. Routing segments past ALLOCATOR_PRIMARY_MAX_SEGMENTS
// onto shared, tiered LIFO spill allocators keeps all primary allocators small without steady-state
// destroy/recreate churn.

#define ALLOCATOR_SPILL_TIERS          2u
#define ALLOCATOR_PRIMARY_MAX_SEGMENTS 8u
#define ALLOCATOR_SPILL0_MAX_SEGMENTS  24u

// Returns -1 for the primary desktop allocator (seg_index 0..7), 0 for spill tier 0 (8..23),
// and 1 for spill tier 1 (24+).
inline s32 allocator_spill_tier(u32 seg_index) {
    if (seg_index < ALLOCATOR_PRIMARY_MAX_SEGMENTS)
        return -1;
    if (seg_index < ALLOCATOR_SPILL0_MAX_SEGMENTS)
        return 0;
    return 1;
}

// Over each window of LIST_TAIL_TRIM_WINDOW resets, track the peak segment count actually used by a
// command list; at the end of the window, retire tail desktop lists beyond max(window_peak, 1).
#define LIST_TAIL_TRIM_WINDOW 256u

struct ListTailTrimState {
    u32 window_peak;
    u32 resets;
};

// Call on command-list Reset() with the previous recording's segment_count. Returns 0 when the window
// is not complete yet, or the number of leading segments to keep (>= 1) when tail slots may be trimmed.
inline u32 list_tail_trim_on_reset(ListTailTrimState* s, u32 prev_segments) {
    if (prev_segments > s->window_peak)
        s->window_peak = prev_segments;
    if (++s->resets < LIST_TAIL_TRIM_WINDOW)
        return 0;
    u32 keep = s->window_peak > 1u ? s->window_peak : 1u;
    s->window_peak = 0;
    s->resets = 0;
    return keep;
}
