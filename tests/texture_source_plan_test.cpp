// Per-subresource source selection for detiled uploads (hle/d3d12/texture_source_plan.h).

#include "hle/d3d12/texture_source_plan.h"
#include "test.h"

static void test_extents() {
    // Aligned extent inside the texture is read as-is.
    TxSourceExtent s = tx_source_extent(0x10000, 0x20000, 0x80000);
    CHECK(s.valid);
    CHECK(s.src_off == 0x10000);
    CHECK(s.len == 0x10000);

    // An unaligned start aligns down to 256 bytes, like the whole texture's start.
    s = tx_source_extent(0x10080, 0x10100, 0x80000);
    CHECK(s.valid);
    CHECK(s.src_off == 0x10000);
    CHECK(s.len == 0x100);

    // An extent running past the texture is clamped to the texture's end.
    s = tx_source_extent(0x70000, 0x90000, 0x80000);
    CHECK(s.valid);
    CHECK(s.src_off == 0x70000);
    CHECK(s.len == 0x10000);

    // Nothing inside the texture: invalid.
    CHECK(!tx_source_extent(0x80000, 0x90000, 0x80000).valid); // starts at the end
    CHECK(!tx_source_extent(0x90000, 0xA0000, 0x80000).valid); // past the end
    CHECK(!tx_source_extent(0x10000, 0x10000, 0x80000).valid); // empty
    CHECK(!tx_source_extent(0x20000, 0x10000, 0x80000).valid); // backwards
    CHECK(!tx_source_extent(0, 0x10000, 0).valid);              // no texture

    // Validity is decided before rounding: an extent starting at the (unaligned) end is outside,
    // even though its 256-byte block starts inside.
    CHECK(!tx_source_extent(1000, 2000, 1000).valid);
    s = tx_source_extent(999, 2000, 1000);
    CHECK(s.valid);
    CHECK(s.src_off == 768);
    CHECK(s.len == 232);
}

static void test_kinds() {
    // The existing whole-texture translation decision, per group: direct as translated (page-table
    // and permanent-window results need no held reference), an unheld window stages, else staged.
    CHECK(tx_source_kind(true, true, false, true) == TX_SRC_PT_DIRECT);
    CHECK(tx_source_kind(true, true, true, false) == TX_SRC_PT_DIRECT);
    CHECK(tx_source_kind(true, false, true, false) == TX_SRC_WINDOW_DIRECT); // permanent window
    CHECK(tx_source_kind(true, false, true, true) == TX_SRC_WINDOW_DIRECT);
    CHECK(tx_source_kind(true, false, false, true) == TX_SRC_WINDOW_DIRECT);
    CHECK(tx_source_kind(true, false, false, false) == TX_SRC_STAGED);
    CHECK(tx_source_kind(false, false, false, false) == TX_SRC_STAGED);
    CHECK(tx_source_kind(false, true, true, true) == TX_SRC_STAGED);
}

static void test_staged_packing() {
    // Staged extents pack back to back at placement alignment: title-memory gaps between
    // subresources (here 0x100 bytes and 0xF00 bytes) are not copied.
    u64 off = ~0ull;
    u64 cursor = tx_staged_reserve(0, 0x10080, 512, &off);
    CHECK(off == 0);
    CHECK(cursor == 0x10080);
    cursor = tx_staged_reserve(cursor, 0x100, 512, &off);
    CHECK(off == 0x10200);
    CHECK(cursor == 0x10300);
    cursor = tx_staged_reserve(cursor, 0x2000, 512, &off);
    CHECK(off == 0x10400);
    CHECK(cursor == 0x12400);
}

static void check_next_group(const TxExtentRef* exts, u32 count, u32* pos, TxGroup* g, u64 off, u64 len,
                             u32 lead_copy, u32 begin, u32 end) {
    CHECK(tx_next_group(exts, count, pos, g));
    CHECK(g->off == off && g->len == len && g->lead_copy == lead_copy && g->begin == begin && g->end == end);
}

static void check_no_group(const TxExtentRef* exts, u32 count, u32* pos, TxGroup* g) {
    CHECK(!tx_next_group(exts, count, pos, g));
}

static void test_groups() {
    TxGroup g;
    u32 pos;

    // Gaps: every extent its own group.
    {
        TxExtentRef exts[4] = {{0, 0x100, 0}, {0x1000, 0x1100, 1}, {0x3000, 0x3100, 2}, {0, 0, 3}};
        tx_sort_extents(exts, 3);
        pos = 0;
        check_next_group(exts, 3, &pos, &g, 0, 0x100, 0, 0, 1);
        check_next_group(exts, 3, &pos, &g, 0x1000, 0x100, 1, 1, 2);
        check_next_group(exts, 3, &pos, &g, 0x3000, 0x100, 2, 2, 3);
        check_no_group(exts, 3, &pos, &g);
    }

    // Descending plan order, touching extents: separate groups in offset order.
    {
        TxExtentRef exts[4] = {{0x200, 0x300, 0}, {0x100, 0x200, 1}, {0, 0x100, 2}, {0, 0, 3}};
        tx_sort_extents(exts, 3);
        pos = 0;
        check_next_group(exts, 3, &pos, &g, 0, 0x100, 2, 0, 1);
        check_next_group(exts, 3, &pos, &g, 0x100, 0x100, 1, 1, 2);
        check_next_group(exts, 3, &pos, &g, 0x200, 0x100, 0, 2, 3);
        check_no_group(exts, 3, &pos, &g);
    }

    // Overlapping nonidentical bases arriving out of order: one group over the union, both
    // members referencing the group base.
    {
        TxExtentRef exts[4] = {{0x1080, 0x1480, 0}, {0x1000, 0x1400, 1}, {0, 0, 2}, {0, 0, 3}};
        tx_sort_extents(exts, 2);
        pos = 0;
        check_next_group(exts, 2, &pos, &g, 0x1000, 0x480, 1, 0, 2);
        CHECK(exts[g.begin].copy == 1 && exts[g.begin + 1].copy == 0);
        check_no_group(exts, 2, &pos, &g);
    }

    // Overlap chain: one group spanning the union.
    {
        TxExtentRef exts[4] = {{0x100, 0x200, 0}, {0, 0x100, 1}, {0x80, 0x180, 2}, {0, 0, 3}};
        tx_sort_extents(exts, 3);
        pos = 0;
        check_next_group(exts, 3, &pos, &g, 0, 0x200, 1, 0, 3);
        check_no_group(exts, 3, &pos, &g);
    }

    // Touching is not overlapping, beside a real overlap (descending).
    {
        TxExtentRef exts[4] = {{0x180, 0x280, 0}, {0x80, 0x180, 1}, {0, 0x100, 2}, {0, 0, 3}};
        tx_sort_extents(exts, 3);
        pos = 0;
        check_next_group(exts, 3, &pos, &g, 0, 0x180, 2, 0, 2);
        check_next_group(exts, 3, &pos, &g, 0x180, 0x100, 0, 2, 3);
        check_no_group(exts, 3, &pos, &g);
    }

    // Packed tails: overlapping extents union into one group beside a lone one.
    {
        TxExtentRef exts[4] = {{0x1000, 0x1400, 0}, {0x1200, 0x1600, 1}, {0x1400, 0x1800, 2}, {0x800, 0x900, 3}};
        tx_sort_extents(exts, 4);
        pos = 0;
        check_next_group(exts, 4, &pos, &g, 0x800, 0x100, 3, 0, 1);
        check_next_group(exts, 4, &pos, &g, 0x1000, 0x800, 0, 1, 4);
        check_no_group(exts, 4, &pos, &g);
    }

    // Mixed offsets: an overlapping pair between two lone extents, arriving interleaved.
    {
        TxExtentRef exts[4] = {{0x5000, 0x5200, 0}, {0x1000, 0x1400, 1}, {0x1080, 0x1480, 2}, {0x9000, 0x9200, 3}};
        tx_sort_extents(exts, 4);
        pos = 0;
        check_next_group(exts, 4, &pos, &g, 0x1000, 0x480, 1, 0, 2);
        check_next_group(exts, 4, &pos, &g, 0x5000, 0x200, 0, 2, 3);
        check_next_group(exts, 4, &pos, &g, 0x9000, 0x200, 3, 3, 4);
        check_no_group(exts, 4, &pos, &g);
    }

    // No copies: sorting is a no-op and no group remains (count 0 must not loop).
    {
        TxExtentRef exts[1] = {{0, 0, 0}};
        tx_sort_extents(exts, 0);
        pos = 0;
        check_no_group(exts, 0, &pos, &g);
    }
}

static void test_dirty_subresource_mask() {
    const u64 base = 0x100000000ull;
    const u64 span = 0x100000ull;
    // Mip 0: [0, 0x80000), Mip 1: [0x80000, 0xA0000), Mip 2: [0xA0000, 0xB0000),
    // Mips 3..5 packed in shared mip-tail page [0xC0000, 0xD0000) (gap [0xB0000, 0xC0000)).
    SubresourceExtent exts[6] = {
        {0x00000, 0x80000}, {0x80000, 0xA0000}, {0xA0000, 0xB0000},
        {0xC0000, 0xC8000}, {0xC4000, 0xCC000}, {0xC8000, 0xD0000},
    };

    // Single-mip hits.
    CHECK(tx_dirty_subresource_mask(exts, 6, base, base + span, base + 0x10000, base + 0x20000) ==
          (1ull << 0));
    CHECK(tx_dirty_subresource_mask(exts, 6, base, base + span, base + 0x80000, base + 0x90000) ==
          (1ull << 1));

    // Shared mip-tail page hits all overlapping tail mips.
    CHECK(tx_dirty_subresource_mask(exts, 6, base, base + span, base + 0xC0000, base + 0xD0000) ==
          ((1ull << 3) | (1ull << 4) | (1ull << 5)));
    CHECK(tx_dirty_subresource_mask(exts, 6, base, base + span, base + 0xC0000, base + 0xC2000) ==
          (1ull << 3));

    // Cross-mip boundary hit.
    CHECK(tx_dirty_subresource_mask(exts, 6, base, base + span, base + 0x70000, base + 0x90000) ==
          ((1ull << 0) | (1ull << 1)));

    // Gap between mip 2 and mip tail: 0 dirty subresources.
    CHECK(tx_dirty_subresource_mask(exts, 6, base, base + span, base + 0xB0000, base + 0xC0000) == 0);
    // Non-overlapping outside texture: 0.
    CHECK(tx_dirty_subresource_mask(exts, 6, base, base + span, base + span, base + span + 0x10000) == 0);

    CHECK(tx_dirty_subresource_mask(exts, 6, base, base + span, base - 32, base - 1) == 0);
    CHECK(tx_dirty_subresource_mask(exts, 6, base, base + span, base - 32, base + 1) == 1);
    CHECK(tx_dirty_subresource_mask(exts, 6, base, base + span, base + 1, base + 1) == 0);
    SubresourceExtent many[64];
    for (u32 i = 0; i < 64; ++i)
        many[i] = {i * 256ull, (i + 1) * 256ull};
    CHECK(tx_dirty_subresource_mask(many, 64, base, base + span, base + 63 * 256, base + span) ==
          (1ull << 63));

    // Unaligned extent start aligns down to 256 bytes, matching tx_source_extent.
    SubresourceExtent unaligned[1] = {{0x10080, 0x10100}};
    CHECK(tx_dirty_subresource_mask(unaligned, 1, base, base + span, base + 0x10000, base + 0x10040) == 1ull);

    // Extent running past tex_end clamps to span without falling back.
    SubresourceExtent clamped[2] = {{0x0, 0x10000}, {0xF0000, 0x120000}};
    CHECK(tx_dirty_subresource_mask(clamped, 2, base, base + span, base + 0xF8000, base + 0x110000) ==
          (1ull << 1));

    // Degenerate extent falls back to full texture (~0ull).
    SubresourceExtent degen_empty[2] = {{0x0, 0x10000}, {0x20000, 0x20000}};
    CHECK(tx_dirty_subresource_mask(degen_empty, 2, base, base + span, base, base + 0x10000) == ~0ull);
    SubresourceExtent degen_past[2] = {{0x0, 0x10000}, {span, span + 0x1000}};
    CHECK(tx_dirty_subresource_mask(degen_past, 2, base, base + span, base, base + 0x10000) == ~0ull);

    // Invalid / >64 subresources / null extents fall back conservatively to ~0ull.
    CHECK(tx_dirty_subresource_mask(nullptr, 6, base, base + span, base, base + 0x10000) == ~0ull);
    CHECK(tx_dirty_subresource_mask(exts, 0, base, base + span, base, base + 0x10000) == ~0ull);
    CHECK(tx_dirty_subresource_mask(exts, 65, base, base + span, base, base + 0x10000) == ~0ull);
}

void test_texture_source_plan() {
    test_extents();
    test_kinds();
    test_staged_packing();
    test_groups();
    test_dirty_subresource_mask();
}
