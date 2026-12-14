// Placed-view reserved texture recycle pool (hle/d3d12/reserved_pool.h).

#include <stdlib.h>

#include "hle/d3d12/reserved_pool.h"
#include "test.h"

static D3D12_RESOURCE_DESC1 make_desc1(D3D12_RESOURCE_DIMENSION dim, u64 w, u32 h, u16 depth, u16 mips,
                                       DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC1 d = {};
    d.Dimension = dim;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = depth;
    d.MipLevels = mips;
    d.Format = fmt;
    d.SampleDesc = {1, 0};
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    return d;
}

static D3D12_RESOURCE_DESC make_desc0(D3D12_RESOURCE_DIMENSION dim, u64 w, u32 h, u16 depth, u16 mips,
                                      DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = dim;
    d.Alignment = 65536;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = depth;
    d.MipLevels = mips;
    d.Format = fmt;
    d.SampleDesc = {1, 0};
    d.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    d.Flags = flags;
    return d;
}

static void test_reserved_keys() {
    ReservedTextureKey k1 = {}, k0 = {};
    D3D12_RESOURCE_DESC1 d1 = make_desc1(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024, 512, 1, 0, DXGI_FORMAT_BC1_UNORM);
    D3D12_RESOURCE_DESC d0 = make_desc0(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024, 512, 1, 11, DXGI_FORMAT_BC1_UNORM);
    CHECK(reserved_texture_key_from_desc1(d1, &k1));
    CHECK(reserved_texture_key_from_desc(d0, &k0));
    CHECK(k1.mip_levels == 11);
    CHECK(reserved_texture_key_equal(k1, k0));
    CHECK(reserved_texture_key_hash(k1) == reserved_texture_key_hash(k0));

    // 3D texture full mip count uses depth as well.
    D3D12_RESOURCE_DESC1 d3 = make_desc1(D3D12_RESOURCE_DIMENSION_TEXTURE3D, 32, 16, 128, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    ReservedTextureKey k3 = {};
    CHECK(reserved_texture_key_from_desc1(d3, &k3));
    CHECK(k3.mip_levels == 8);

    // Reject MSAA, non-2D/3D, non-64KB layout, sampler feedback.
    D3D12_RESOURCE_DESC1 msaa = d1;
    msaa.SampleDesc.Count = 4;
    CHECK(!reserved_texture_key_from_desc1(msaa, &k1));

    D3D12_RESOURCE_DESC1 tex1d = d1;
    tex1d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    CHECK(!reserved_texture_key_from_desc1(tex1d, &k1));

    D3D12_RESOURCE_DESC1 fb = d1;
    fb.SamplerFeedbackMipRegion.Width = 4;
    CHECK(!reserved_texture_key_from_desc1(fb, &k1));

    D3D12_RESOURCE_DESC bad_layout = d0;
    bad_layout.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    CHECK(!reserved_texture_key_from_desc(bad_layout, &k0));
}

struct MockPoolCtx {
    u64 completed;
    void* pinned_resource;
};

static bool mock_point_reached(const GpuRetirePoint& pt, void* raw) {
    const MockPoolCtx* c = (const MockPoolCtx*)raw;
    return pt.after[0] <= c->completed;
}

static bool mock_sole_owner(void* resource, void* raw) {
    const MockPoolCtx* c = (const MockPoolCtx*)raw;
    return resource != c->pinned_resource;
}

static GpuRetirePoint make_point(u64 v) {
    GpuRetirePoint p = {};
    p.after[0] = v;
    return p;
}

static void test_pending_drain_and_defer() {
    ReservedTexturePool* pool = (ReservedTexturePool*)calloc(1, sizeof(ReservedTexturePool));
    CHECK(pool != nullptr);
    if (!pool)
        return;

    ReservedTextureKey kA = {}, kB = {};
    CHECK(reserved_texture_key_from_desc(
        make_desc0(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024, 1024, 1, 9, DXGI_FORMAT_BC1_UNORM), &kA));
    CHECK(reserved_texture_key_from_desc(
        make_desc0(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 512, 512, 1, 8, DXGI_FORMAT_BC7_UNORM), &kB));

    void* r1 = (void*)(uintptr_t)0x1001;
    void* r2 = (void*)(uintptr_t)0x1002;
    void* r3 = (void*)(uintptr_t)0x1003;
    void* overflow = nullptr;

    reserved_pool_push_pending(pool, r1, kA, make_point(10), 100, &overflow);
    CHECK(overflow == nullptr);
    reserved_pool_push_pending(pool, r2, kB, make_point(10), 100, &overflow);
    CHECK(overflow == nullptr);
    reserved_pool_push_pending(pool, r3, kA, make_point(20), 100, &overflow);
    CHECK(overflow == nullptr);
    CHECK(pool->pending_count == 3);

    void* rel[16];
    void* ret[16];
    u32 rel_n = 0, ret_n = 0;

    // Nothing reached yet: FIFO stops immediately.
    MockPoolCtx ctx = {5, r1};
    reserved_pool_drain_pending(pool, 64, 105, mock_point_reached, mock_sole_owner, &ctx, rel, &rel_n, 16, ret,
                                &ret_n, 16);
    CHECK(pool->pending_count == 3);
    CHECK(pool->ready_count == 0);

    // Point 10 reached, r1 is NOT sole owner (pinned), r2 IS sole owner, r3 is at point 20 (unreached).
    // r2 must promote without being blocked by r1; r3 must remain pending.
    ctx.completed = 10;
    reserved_pool_drain_pending(pool, 64, 110, mock_point_reached, mock_sole_owner, &ctx, rel, &rel_n, 16, ret,
                                &ret_n, 16);
    CHECK(pool->ready_count == 1);
    CHECK(pool->pending_count == 2); // r1 (deferred) + r3 (unreached)
    CHECK(reserved_pool_pop_ready(pool, kA) == nullptr);
    CHECK(reserved_pool_pop_ready(pool, kB) == r2);
    CHECK(pool->ready_count == 0);

    // Advance to point 20: r3 promotes; 32 rapid drains within the 5 s grace window must NOT eject pinned r1.
    ctx.completed = 20;
    reserved_pool_drain_pending(pool, 64, 120, mock_point_reached, mock_sole_owner, &ctx, rel, &rel_n, 16, ret,
                                &ret_n, 16);
    CHECK(pool->ready_count == 1);
    CHECK(pool->pending_count == 1); // only pinned r1 remains
    CHECK(reserved_pool_pop_ready(pool, kA) == r3);

    for (u32 i = 0; i < 32; i++) {
        reserved_pool_drain_pending(pool, 64, 120 + i * 2, mock_point_reached, mock_sole_owner, &ctx, rel, &rel_n,
                                    16, ret, &ret_n, 16);
        CHECK(ret_n == 0);
        CHECK(pool->pending_count == 1);
    }

    // Once RESERVED_POOL_MAX_DEFER_MS elapses, pinned r1 cleanly ejects to ret.
    reserved_pool_drain_pending(pool, 64, 100 + RESERVED_POOL_MAX_DEFER_MS, mock_point_reached, mock_sole_owner,
                                &ctx, rel, &rel_n, 16, ret, &ret_n, 16);
    CHECK(ret_n == 1 && ret[0] == r1);
    CHECK(pool->pending_count == 0);
    CHECK(rel_n == 0);

    free(pool);
}

static void test_lifo_lru_and_overflow() {
    ReservedTexturePool* pool = (ReservedTexturePool*)calloc(1, sizeof(ReservedTexturePool));
    CHECK(pool != nullptr);
    if (!pool)
        return;

    // LIFO reuse within same key.
    ReservedTextureKey kSame = {};
    CHECK(reserved_texture_key_from_desc(
        make_desc0(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 256, 256, 1, 7, DXGI_FORMAT_BC7_UNORM), &kSame));
    void* ev = nullptr;
    reserved_pool_insert_ready(pool, (void*)(uintptr_t)0x2001, kSame, &ev);
    CHECK(ev == nullptr);
    reserved_pool_insert_ready(pool, (void*)(uintptr_t)0x2002, kSame, &ev);
    CHECK(ev == nullptr);
    CHECK(reserved_pool_pop_ready(pool, kSame) == (void*)(uintptr_t)0x2002);
    CHECK(reserved_pool_pop_ready(pool, kSame) == (void*)(uintptr_t)0x2001);
    CHECK(reserved_pool_pop_ready(pool, kSame) == nullptr);

    // Fill ready pool to RESERVED_POOL_READY_CAP with distinct shapes and verify LRU eviction order.
    for (u32 i = 0; i < RESERVED_POOL_READY_CAP; i++) {
        ReservedTextureKey k = {};
        CHECK(reserved_texture_key_from_desc(
            make_desc0(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64 + (u64)i * 4, 64, 1, 1, DXGI_FORMAT_BC1_UNORM), &k));
        reserved_pool_insert_ready(pool, (void*)(uintptr_t)(0x10000 + i), k, &ev);
        CHECK(ev == nullptr);
    }
    CHECK(pool->ready_count == RESERVED_POOL_READY_CAP);

    ReservedTextureKey kExtra = {};
    CHECK(reserved_texture_key_from_desc(
        make_desc0(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 4096, 64, 1, 1, DXGI_FORMAT_BC1_UNORM), &kExtra));
    reserved_pool_insert_ready(pool, (void*)(uintptr_t)0x99999, kExtra, &ev);
    CHECK(ev == (void*)(uintptr_t)0x10000); // oldest inserted was evicted
    CHECK(pool->ready_count == RESERVED_POOL_READY_CAP);
    CHECK(pool->evicted_ready == 1);
    CHECK(reserved_pool_pop_ready(pool, kExtra) == (void*)(uintptr_t)0x99999);
    CHECK(pool->ready_count == RESERVED_POOL_READY_CAP - 1);

    // Pending overflow evicts oldest pending entry cleanly.
    for (u32 i = 0; i < RESERVED_POOL_PENDING_CAP; i++) {
        void* ov = nullptr;
        reserved_pool_push_pending(pool, (void*)(uintptr_t)(0x50000 + i), kSame, make_point(i + 1), 100 + i, &ov);
        CHECK(ov == nullptr);
    }
    void* ov = nullptr;
    reserved_pool_push_pending(pool, (void*)(uintptr_t)0x77777, kSame, make_point(99999), 99999, &ov);
    CHECK(ov == (void*)(uintptr_t)0x50000);
    CHECK(pool->pending_count == RESERVED_POOL_PENDING_CAP);

    free(pool);
}

void test_reserved_pool() {
    test_reserved_keys();
    test_pending_drain_and_defer();
    test_lifo_lru_and_overflow();
}
