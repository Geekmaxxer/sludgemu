// Writes the marked dwords of a 64 KiB page (gpu/page_write.h), 4 per thread.

ByteAddressBuffer staged : register(t0); // the page's contents, then a bit per dword: written
RWByteAddressBuffer page : register(u0);

[RootSignature("SRV(t0), UAV(u0)")]
[numthreads(256, 1, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    uint bits = (staged.Load(65536 + (id.x >> 3) * 4) >> ((id.x & 7) * 4)) & 15;
    if (bits == 0)
        return;
    uint at = id.x * 16;
    uint4 v = staged.Load4(at);
    if (bits == 15) {
        page.Store4(at, v);
        return;
    }
    [unroll] for (uint k = 0; k < 4; k++)
        if ((bits >> k) & 1)
            page.Store(at + k * 4, v[k]);
}
