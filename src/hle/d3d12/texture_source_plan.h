#pragma once

#include "common/types.h"

// Per-subresource source selection for detiled texture uploads (texture_sync.cpp).
//
// A planned copy reads one subresource's extent of title memory. The page tables may hold a newer
// copy of any of it (GPU work wrote it there, possibly through an alias), a window over title memory
// may serve it directly, or the bytes are staged from title memory first. The choice is per
// subresource and never splits one across sources. The translation decision itself is the page
// tables' existing one, applied per extent instead of per texture. Pure helpers only; the caller
// supplies the translation facts.

// What a subresource's extent is read from.
enum TxSourceKind : u8 {
    TX_SRC_PT_DIRECT,     // the page tables' copy (already resolved, or resolved for this extent)
    TX_SRC_WINDOW_DIRECT, // a window over title memory (or read-only tiles already there)
    TX_SRC_STAGED,        // copied from title memory into the staging ring first
};

struct SubresourceExtent {
    u64 start;
    u64 end;
};

struct TxSourceExtent {
    u64 src_off; // aligned start of the extent read, from the texture's start
    u64 len;     // bytes read there, clamped to the texture
    bool valid;
};

// The [src_off, src_off + len) a detile of extent [extent_start, extent_end) reads: the start
// 256-byte aligned down like the whole texture's (detiling reads elements at aligned places), the
// end clamped to the texture. Invalid when nothing inside the texture is read.
inline TxSourceExtent tx_source_extent(u64 extent_start, u64 extent_end, u64 texture_size) {
    TxSourceExtent out = {0, 0, false};
    if (extent_end <= extent_start || texture_size <= extent_start)
        return out;
    u64 lo = ALIGN_DOWN(extent_start, (u64)256);
    u64 hi = extent_end < texture_size ? extent_end : texture_size;
    out.src_off = lo;
    out.len = hi - lo;
    out.valid = true;
    return out;
}

// The source of one subresource from its translation result: `translate_ok`/`translate_is_pt`
// (the extent translated to a direct GPU address, through the page tables or a window), and
// `keep_ok` (a reference to the translated buffer could be held for the recorded work). This is the
// existing whole-texture decision applied per extent: a direct address is used as translated (the
// page-table segment buffer is permanent, so it is used even when no extra reference could be
// added), a window whose reference could not be held falls back to staging the same title-memory
// bytes, and anything untranslated is staged.
inline TxSourceKind tx_source_kind(bool translate_ok, bool translate_is_pt, bool permanent, bool keep_ok) {
    if (!translate_ok)
        return TX_SRC_STAGED;
    if (translate_is_pt)
        return TX_SRC_PT_DIRECT;
    if (permanent || keep_ok)
        return TX_SRC_WINDOW_DIRECT;
    return TX_SRC_STAGED;
}

// Reserves `len` staged bytes at the next placement-aligned offset at or after `cursor`, writes it
// to `offset`, and returns the cursor past the reservation. Staged extents pack back to back: the
// gaps between subresources in title memory are not copied.
inline u64 tx_staged_reserve(u64 cursor, u64 len, u64 alignment, u64* offset) {
    u64 off = ALIGN_UP(cursor, alignment);
    *offset = off;
    return off + len;
}

// One planned copy's extent, for grouping: [start, end) from the texture's start.
struct TxExtentRef {
    u64 start;
    u64 end;
    u32 copy;
};

// Sorts extents by start (insertion sort; groups are then contiguous runs).
inline void tx_sort_extents(TxExtentRef* exts, u32 count) {
    for (u32 i = 1; i < count; i++) {
        TxExtentRef v = exts[i];
        u32 j = i;
        while (j != 0 && exts[j - 1].start > v.start) {
            exts[j] = exts[j - 1];
            j--;
        }
        exts[j] = v;
    }
}

// One overlap group within sorted extents: [off, off + len) read from one source, its lead copy
// (the first in offset order, which carries the group length), and its members exts[begin, end).
struct TxGroup {
    u64 off;
    u64 len;
    u32 lead_copy;
    u32 begin;
    u32 end;
};

// Advances over sorted extents one strictly-overlapping group at a time, whatever order the
// offsets arrived in before sorting (mip order can descend). Touching intervals are not
// overlapping and stay separate groups, so grouping never loses a direct source one extent could
// have had on its own. False when no extent remains.
inline bool tx_next_group(const TxExtentRef* exts, u32 count, u32* pos, TxGroup* out) {
    if (*pos >= count)
        return false;
    u32 begin = *pos;
    u64 hi = exts[begin].end;
    u32 i = begin + 1;
    while (i < count && hi > exts[i].start) {
        if (exts[i].end > hi)
            hi = exts[i].end;
        i++;
    }
    out->off = exts[begin].start;
    out->len = hi - out->off;
    out->lead_copy = exts[begin].copy;
    out->begin = begin;
    out->end = i;
    *pos = i;
    return true;
}

// Bitmask of subresources [0, subresources) whose detile extent overlaps [mark_start, mark_end)
// within [tex_start, tex_end). Returns ~0ull when subresources == 0 or > 64, or when any
// subresource extent is degenerate (conservative full-texture fallback). Returns 0 when the mark
// range overlaps no subresource extent.
inline u64 tx_dirty_subresource_mask(const SubresourceExtent* extents, u32 subresources, u64 tex_start,
                                     u64 tex_end, u64 mark_start, u64 mark_end) {
    if (!extents || !subresources || subresources > 64 || tex_end <= tex_start)
        return ~0ull;
    if (mark_end <= mark_start || mark_end <= tex_start || mark_start >= tex_end)
        return 0;
    u64 span = tex_end - tex_start;
    u64 lo = mark_start > tex_start ? mark_start - tex_start : 0;
    u64 hi = mark_end < tex_end ? mark_end - tex_start : span;
    if (lo >= hi)
        return 0;
    u64 mask = 0;
    for (u32 sub = 0; sub < subresources; sub++) {
        TxSourceExtent ext = tx_source_extent(extents[sub].start, extents[sub].end, span);
        if (!ext.valid)
            return ~0ull;
        if (ext.src_off < hi && ext.src_off + ext.len > lo)
            mask |= 1ull << sub;
    }
    return mask;
}