// Lossless live reserved-texture tile compaction on the GPU, under the D3D12 debug layer: creates a
// reserved texture backed by heap A (both RGBA8 and BC7 with standard + packed mips), fills every mip,
// copies every tile box and packed mip into a temporary reserved clone backed by heap B, unmaps the clone,
// atomically remaps the original texture onto heap B, destroys the clone and heap A, and reads back every
// mip of the original texture to verify bit-for-bit equality with 0 debug layer errors.

#include <windows.h>

#include <d3d12.h>
#include <stdlib.h>
#include <string.h>

#include "gpu/formats.h"
#include "test.h"

struct CompactGpu {
    ID3D12Device10* device;
    ID3D12InfoQueue* info;
    ID3D12CommandQueue* queue;
    ID3D12CommandAllocator* allocator;
    ID3D12GraphicsCommandList7* list;
    ID3D12Fence* fence;
    u64 fence_val;
};

static void compact_release(IUnknown* obj) {
    if (obj)
        obj->Release();
}

static void compact_gpu_release(CompactGpu& g) {
    compact_release(g.fence);
    compact_release(g.list);
    compact_release(g.allocator);
    compact_release(g.queue);
    compact_release(g.info);
    compact_release(g.device);
}

static bool compact_gpu_init(CompactGpu& g, const char** why) {
    memset(&g, 0, sizeof(g));
    ID3D12DeviceFactory* factory = nullptr;
    if (FAILED(D3D12GetInterface(CLSID_D3D12DeviceFactory, IID_PPV_ARGS(&factory)))) {
        *why = "no D3D12 device factory";
        return false;
    }
    ID3D12Debug1* debug = nullptr;
    bool ok = SUCCEEDED(factory->GetConfigurationInterface(CLSID_D3D12Debug, IID_PPV_ARGS(&debug)));
    if (ok) {
        debug->EnableDebugLayer();
        debug->Release();
        ok = SUCCEEDED(factory->CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.device)));
    }
    factory->Release();
    if (!ok) {
        *why = "no D3D12 device with the debug layer";
        return false;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12 = {};
    if (FAILED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) ||
        o.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER_2 ||
        FAILED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof(o12))) ||
        !o12.EnhancedBarriersSupported) {
        *why = "no tiled tier 2 or enhanced barriers";
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12GraphicsCommandList* list = nullptr;
    if (FAILED(g.device->QueryInterface(IID_PPV_ARGS(&g.info))) ||
        FAILED(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue))) ||
        FAILED(
            g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator))) ||
        FAILED(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocator, nullptr,
                                           IID_PPV_ARGS(&list))) ||
        FAILED(list->QueryInterface(IID_PPV_ARGS(&g.list))) ||
        FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) {
        compact_release(list);
        *why = "cannot create D3D12 objects";
        return false;
    }
    list->Release();
    g.list->Close();
    return true;
}

static bool compact_wait(CompactGpu& g) {
    u64 v = ++g.fence_val;
    if (FAILED(g.queue->Signal(g.fence, v)))
        return false;
    if (g.fence->GetCompletedValue() >= v)
        return true;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev)
        return false;
    g.fence->SetEventOnCompletion(v, ev);
    WaitForSingleObject(ev, 10000);
    CloseHandle(ev);
    return g.fence->GetCompletedValue() >= v;
}

static u32 compact_debug_errors(CompactGpu& g, const char* label) {
    u32 errors = 0;
    u64 count = g.info->GetNumStoredMessages();
    for (u64 i = 0; i < count; i++) {
        SIZE_T size = 0;
        g.info->GetMessage(i, nullptr, &size);
        D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(size);
        if (!m || FAILED(g.info->GetMessage(i, m, &size))) {
            free(m);
            continue;
        }
        bool noise = m->ID == D3D12_MESSAGE_ID_DEPRECATED_API;
        if (m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && !noise) {
            printf("tile compaction (%s): debug layer %s [%d]: %s\n", label,
                   m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "error" : "warning", (int)m->ID,
                   m->pDescription);
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
                errors++;
        }
        free(m);
    }
    g.info->ClearStoredMessages();
    return errors;
}

static void map_all_tiles(ID3D12CommandQueue* queue, ID3D12Resource* tex, ID3D12Heap* heap, u32 total_tiles,
                          u32 standard_mips, u32 mips, const D3D12_SUBRESOURCE_TILING* tilings,
                          const D3D12_PACKED_MIP_INFO& packed) {
    u32 tile_off = 0;
    for (u32 m = 0; m < standard_mips; m++) {
        const D3D12_SUBRESOURCE_TILING& st = tilings[m];
        for (u32 y = 0; y < st.HeightInTiles; y++) {
            for (u32 x = 0; x < st.WidthInTiles; x++) {
                D3D12_TILED_RESOURCE_COORDINATE at = {x, y, 0, m};
                D3D12_TILE_REGION_SIZE reg = {1, FALSE, 0, 0, 0};
                UINT cnt = 1;
                if (heap) {
                    UINT off = tile_off++;
                    queue->UpdateTileMappings(tex, 1, &at, &reg, heap, 1, nullptr, &off, &cnt,
                                              D3D12_TILE_MAPPING_FLAG_NONE);
                } else {
                    D3D12_TILE_RANGE_FLAGS rf = D3D12_TILE_RANGE_FLAG_NULL;
                    queue->UpdateTileMappings(tex, 1, &at, &reg, nullptr, 1, &rf, nullptr, &cnt,
                                              D3D12_TILE_MAPPING_FLAG_NONE);
                }
            }
        }
    }
    if (standard_mips < mips && packed.NumTilesForPackedMips > 0) {
        D3D12_TILED_RESOURCE_COORDINATE at = {0, 0, 0, standard_mips};
        D3D12_TILE_REGION_SIZE reg = {packed.NumTilesForPackedMips, FALSE, 0, 0, 0};
        UINT cnt = packed.NumTilesForPackedMips;
        if (heap) {
            UINT off = tile_off;
            queue->UpdateTileMappings(tex, 1, &at, &reg, heap, 1, nullptr, &off, &cnt,
                                      D3D12_TILE_MAPPING_FLAG_NONE);
        } else {
            D3D12_TILE_RANGE_FLAGS rf = D3D12_TILE_RANGE_FLAG_NULL;
            queue->UpdateTileMappings(tex, 1, &at, &reg, nullptr, 1, &rf, nullptr, &cnt,
                                      D3D12_TILE_MAPPING_FLAG_NONE);
        }
    }
    (void)total_tiles;
}

static void run_compaction_case(CompactGpu& g, const char* label, DXGI_FORMAT fmt, u32 width, u32 height,
                                u16 mips) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = mips;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ID3D12Resource* tex = nullptr;
    ID3D12Resource* tmp = nullptr;
    ID3D12Heap* heap_a = nullptr;
    ID3D12Heap* heap_b = nullptr;
    ID3D12Resource* upload = nullptr;
    ID3D12Resource* readback = nullptr;

    CHECK(SUCCEEDED(g.device->CreateReservedResource2(&desc, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, 0,
                                                      nullptr, IID_PPV_ARGS(&tex))));
    if (!tex)
        return;

    UINT total_tiles = 0, tiling_count = mips;
    D3D12_PACKED_MIP_INFO packed = {};
    D3D12_TILE_SHAPE shape = {};
    D3D12_SUBRESOURCE_TILING tilings[16] = {};
    g.device->GetResourceTiling(tex, &total_tiles, &packed, &shape, &tiling_count, 0, tilings);
    u32 standard = packed.NumStandardMips < mips ? packed.NumStandardMips : mips;
    CHECK(total_tiles > 0 && standard > 0 && standard < mips);

    D3D12_HEAP_DESC hd = {};
    hd.SizeInBytes = (u64)total_tiles * 65536ull;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ALL_BUFFERS_AND_TEXTURES;
    CHECK(SUCCEEDED(g.device->CreateHeap(&hd, IID_PPV_ARGS(&heap_a))));
    CHECK(SUCCEEDED(g.device->CreateHeap(&hd, IID_PPV_ARGS(&heap_b))));

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[16] = {};
    UINT num_rows[16] = {};
    UINT64 row_bytes[16] = {};
    UINT64 buf_bytes = 0;
    g.device->GetCopyableFootprints(&desc, 0, mips, 0, fp, num_rows, row_bytes, &buf_bytes);

    D3D12_RESOURCE_DESC1 bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = buf_bytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES up_hp = {D3D12_HEAP_TYPE_UPLOAD};
    D3D12_HEAP_PROPERTIES rb_hp = {D3D12_HEAP_TYPE_READBACK};
    CHECK(SUCCEEDED(g.device->CreateCommittedResource3(&up_hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0,
                                                       nullptr, IID_PPV_ARGS(&upload))));
    CHECK(SUCCEEDED(g.device->CreateCommittedResource3(&rb_hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0,
                                                       nullptr, IID_PPV_ARGS(&readback))));
    if (!heap_a || !heap_b || !upload || !readback) {
        compact_release(readback);
        compact_release(upload);
        compact_release(heap_b);
        compact_release(heap_a);
        compact_release(tex);
        return;
    }

    // Fill every mip with deterministic distinct byte patterns.
    u8* up_ptr = nullptr;
    CHECK(SUCCEEDED(upload->Map(0, nullptr, (void**)&up_ptr)));
    if (up_ptr) {
        for (u32 m = 0; m < mips; m++) {
            for (u32 r = 0; r < num_rows[m]; r++) {
                u8* dst_row = up_ptr + fp[m].Offset + (u64)r * fp[m].Footprint.RowPitch;
                for (u64 c = 0; c < row_bytes[m]; c++)
                    dst_row[c] = (u8)((m * 37u + r * 13u + c * 7u + 0x5Au) & 0xFFu);
            }
        }
    }

    // 1. Map tex onto heap_a and upload all mips.
    map_all_tiles(g.queue, tex, heap_a, total_tiles, standard, mips, tilings, packed);
    CHECK(SUCCEEDED(g.allocator->Reset()));
    CHECK(SUCCEEDED(g.list->Reset(g.allocator, nullptr)));
    for (u32 m = 0; m < mips; m++) {
        D3D12_TEXTURE_COPY_LOCATION dst = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.SubresourceIndex = m;
        D3D12_TEXTURE_COPY_LOCATION src = {upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        src.PlacedFootprint = fp[m];
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    {
        D3D12_TEXTURE_BARRIER b = {};
        b.SyncBefore = D3D12_BARRIER_SYNC_COPY;
        b.SyncAfter = D3D12_BARRIER_SYNC_NONE;
        b.AccessBefore = D3D12_BARRIER_ACCESS_COPY_DEST;
        b.AccessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
        b.LayoutBefore = D3D12_BARRIER_LAYOUT_COMMON;
        b.LayoutAfter = D3D12_BARRIER_LAYOUT_COMMON;
        b.pResource = tex;
        b.Subresources.IndexOrFirstMipLevel = 0xFFFFFFFF;
        D3D12_BARRIER_GROUP bg = {D3D12_BARRIER_TYPE_TEXTURE, 1};
        bg.pTextureBarriers = &b;
        g.list->Barrier(1, &bg);
    }
    CHECK(SUCCEEDED(g.list->Close()));
    ID3D12CommandList* cl = g.list;
    g.queue->ExecuteCommandLists(1, &cl);
    CHECK(compact_wait(g));

    // 2. Execute exact production compaction sequence: tmp clone -> heap_b -> CopyTextureRegion per tile box
    // + packed mips -> flush tmp -> unmap tmp -> atomic remap tex -> heap_b -> destroy tmp and heap_a.
    D3D12_RESOURCE_DESC clone_desc = tex->GetDesc();
    CHECK(SUCCEEDED(g.device->CreateReservedResource2(&clone_desc, D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                                                      nullptr, 0, nullptr, IID_PPV_ARGS(&tmp))));
    if (tmp) {
        map_all_tiles(g.queue, tmp, heap_b, total_tiles, standard, mips, tilings, packed);
        CHECK(SUCCEEDED(g.allocator->Reset()));
        CHECK(SUCCEEDED(g.list->Reset(g.allocator, nullptr)));
        FormatInfo fi = format_info(fmt);
        u32 bw = fi.block_width ? fi.block_width : 1u;
        u32 bh = fi.block_height ? fi.block_height : 1u;
        for (u32 m = 0; m < standard; m++) {
            u32 mip_w = (u32)(clone_desc.Width >> m);
            if (!mip_w)
                mip_w = 1;
            u32 mip_h = clone_desc.Height >> m;
            if (!mip_h)
                mip_h = 1;
            u32 lim_w = ALIGN_UP(mip_w, bw);
            u32 lim_h = ALIGN_UP(mip_h, bh);
            const D3D12_SUBRESOURCE_TILING& st = tilings[m];
            for (u32 y = 0; y < st.HeightInTiles; y++) {
                for (u32 x = 0; x < st.WidthInTiles; x++) {
                    D3D12_BOX box = {};
                    box.left = x * shape.WidthInTexels;
                    box.top = y * shape.HeightInTexels;
                    box.front = 0;
                    box.right = box.left + shape.WidthInTexels;
                    if (box.right > lim_w)
                        box.right = lim_w;
                    box.bottom = box.top + shape.HeightInTexels;
                    if (box.bottom > lim_h)
                        box.bottom = lim_h;
                    box.back = 1;
                    D3D12_TEXTURE_COPY_LOCATION dst = {tmp, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                    dst.SubresourceIndex = m;
                    D3D12_TEXTURE_COPY_LOCATION src = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                    src.SubresourceIndex = m;
                    g.list->CopyTextureRegion(&dst, box.left, box.top, 0, &src, &box);
                }
            }
        }
        for (u32 m = standard; m < mips; m++) {
            D3D12_TEXTURE_COPY_LOCATION dst = {tmp, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            dst.SubresourceIndex = m;
            D3D12_TEXTURE_COPY_LOCATION src = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            src.SubresourceIndex = m;
            g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        {
            D3D12_TEXTURE_BARRIER b = {};
            b.SyncBefore = D3D12_BARRIER_SYNC_COPY;
            b.SyncAfter = D3D12_BARRIER_SYNC_NONE;
            b.AccessBefore = D3D12_BARRIER_ACCESS_COPY_DEST;
            b.AccessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
            b.LayoutBefore = D3D12_BARRIER_LAYOUT_COMMON;
            b.LayoutAfter = D3D12_BARRIER_LAYOUT_COMMON;
            b.pResource = tmp;
            b.Subresources.IndexOrFirstMipLevel = 0xFFFFFFFF;
            D3D12_BARRIER_GROUP bg = {D3D12_BARRIER_TYPE_TEXTURE, 1};
            bg.pTextureBarriers = &b;
            g.list->Barrier(1, &bg);
        }
        CHECK(SUCCEEDED(g.list->Close()));
        g.queue->ExecuteCommandLists(1, &cl);
        map_all_tiles(g.queue, tmp, nullptr, total_tiles, standard, mips, tilings, packed);
        map_all_tiles(g.queue, tex, heap_b, total_tiles, standard, mips, tilings, packed);
        CHECK(compact_wait(g));
        // Destroy temporary clone AND original source heap_a before reading back tex!
        tmp->Release();
        tmp = nullptr;
        heap_a->Release();
        heap_a = nullptr;
    }

    // 3. Read back every mip of tex (now living solely in heap_b) and verify 100% byte equality.
    CHECK(SUCCEEDED(g.allocator->Reset()));
    CHECK(SUCCEEDED(g.list->Reset(g.allocator, nullptr)));
    for (u32 m = 0; m < mips; m++) {
        D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint = fp[m];
        D3D12_TEXTURE_COPY_LOCATION src = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        src.SubresourceIndex = m;
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    CHECK(SUCCEEDED(g.list->Close()));
    g.queue->ExecuteCommandLists(1, &cl);
    CHECK(compact_wait(g));

    u8* rb_ptr = nullptr;
    CHECK(SUCCEEDED(readback->Map(0, nullptr, (void**)&rb_ptr)));
    u64 mismatches = 0;
    if (up_ptr && rb_ptr) {
        for (u32 m = 0; m < mips; m++) {
            for (u32 r = 0; r < num_rows[m]; r++) {
                const u8* a = up_ptr + fp[m].Offset + (u64)r * fp[m].Footprint.RowPitch;
                const u8* b = rb_ptr + fp[m].Offset + (u64)r * fp[m].Footprint.RowPitch;
                if (memcmp(a, b, (usize)row_bytes[m]) != 0)
                    mismatches++;
            }
        }
    }
    CHECK(mismatches == 0);
    if (rb_ptr)
        readback->Unmap(0, nullptr);
    if (up_ptr)
        upload->Unmap(0, nullptr);

    // Unmap tex cleanly before releasing heap_b.
    map_all_tiles(g.queue, tex, nullptr, total_tiles, standard, mips, tilings, packed);
    CHECK(compact_wait(g));

    u32 errors = compact_debug_errors(g, label);
    CHECK(errors == 0);
    printf("tile compaction (%s): %u tiles (%u std + %u packed mips) %s, debug layer errors %u\n", label,
           total_tiles, standard, mips - standard, mismatches == 0 ? "match" : "MISMATCH", errors);

    compact_release(readback);
    compact_release(upload);
    compact_release(tmp);
    compact_release(tex);
    compact_release(heap_b);
    compact_release(heap_a);
}

void test_texture_tile_compaction() {
    CompactGpu g;
    const char* why = nullptr;
    if (!compact_gpu_init(g, &why)) {
        printf("tile compaction: skipped (%s)\n", why ? why : "unknown");
        return;
    }
    run_compaction_case(g, "RGBA8 256x256 9m", DXGI_FORMAT_R8G8B8A8_UNORM, 256, 256, 9);
    run_compaction_case(g, "BC7 512x512 10m", DXGI_FORMAT_BC7_UNORM, 512, 512, 10);
    compact_gpu_release(g);
}
