// Eager units (gpu/eager_units.h): the passes that keep their tiles and title memory in step.
//
// The eager part of the miss record's buffer (SHADER_EAGER_OFFSET in shader/translate.h) is at u1, from
// EAGER_SUMMARY: a summary dword per slot (a bit per 4 KiB of its page holding a written dword), then a
// bitmap per slot (a bit per dword).
//
// cs_compact (one group): for each slot with a summary, takes the summary and writes a dispatch record for
// cs_flush: the slot, its summary, its tile (u3), its window over title memory (u0), and 16 groups, one
// per 4 KiB. The record count goes first.
// cs_flush (a dispatch per record, through ExecuteIndirect): takes the bits of its 4 KiB and copies the
// dwords they name from the tile (u3) to title memory (u0) and the slot's snapshot (u2).
// cs_sync (a dispatch per record, records written by the CPU): the slot's snapshot holds what the tile (u3)
// and title memory (u0) last agreed on. A dword of title memory that differs from it was written by the
// CPU since: it goes to the tile. A dword of the tile that differs from it was written by GPU work (one
// that noted nothing, or whose flush hasn't run yet): it goes to title memory. Either way the snapshot
// takes the new value. GPU work running meanwhile on other queues (the page tables' queue doesn't wait
// for it) loses nothing: a dword it writes later than the pass reads it still differs from the snapshot.
// A dword both wrote is the CPU's (the title raced its own GPU work there).

// cs_mark (written by copies and other non-shader writes): notes the dwords of [a + b << 32, + c bytes)
// that are in eager units, as translated stores do.

#define ROOT_SIGNATURE "RootConstants(num32BitConstants=3, b0), UAV(u3), UAV(u0), UAV(u1), UAV(u2)"
#define SNAPSHOT_BYTES 65536 // per slot

// As SHADER_EAGER_SUMMARY_OFFSET, SHADER_EAGER_BITS_OFFSET and SHADER_EAGER_SLOT_BITS_BYTES, relative to
// u1's start (the miss record's buffer): passed in by the host build (-D) to stay in step.
#ifndef EAGER_SUMMARY
#error EAGER_GRANULES, EAGER_BLOCKS, EAGER_BLOCK_BYTES, EAGER_SUMMARY, EAGER_BITS and EAGER_SLOT_BITS come from the build
#endif

struct Params {
    uint a; // cs_compact: slots to look at; cs_flush/cs_sync: the slot; cs_mark: address, low half
    uint b; // cs_flush: the summary taken; cs_sync: the 4 KiB to sync, a bit each; cs_mark: high half
    uint c; // cs_mark: bytes
};

ConstantBuffer<Params> p : register(b0);
RWByteAddressBuffer src : register(u3); // cs_compact: slot info (4 dwords per slot); cs_flush, cs_sync: the tile
RWByteAddressBuffer dst : register(u0); // cs_compact: the records; cs_flush, cs_sync: title memory
RWByteAddressBuffer eager : register(u1);
RWByteAddressBuffer snapshots : register(u2); // SNAPSHOT_BYTES per slot

#define RECORD_BYTES 36 // constants (2), SRV (2), UAV (2), dispatch (3)
#define RECORDS_AT   16 // the count, then padding

groupshared uint g_count;
groupshared uint g_words[32];

[RootSignature(ROOT_SIGNATURE)]
[numthreads(1024, 1, 1)]
void cs_compact(uint t : SV_GroupIndex) {
    if (t == 0)
        g_count = 0;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = t; s < p.a; s += 1024) {
        uint4 info = src.Load4(s * 16); // tile low/high, window low/high; 0 where the slot is free
        if ((info.x | info.y) == 0)
            continue;
        uint summary;
        eager.InterlockedExchange(EAGER_SUMMARY + s * 4, 0, summary);
        if (summary == 0)
            continue;
        uint i;
        InterlockedAdd(g_count, 1, i);
        uint at = RECORDS_AT + i * RECORD_BYTES;
        dst.Store2(at, uint2(s, summary));
        dst.Store4(at + 8, info);
        dst.Store3(at + 24, uint3(16, 1, 1));
    }
    GroupMemoryBarrierWithGroupSync();
    if (t == 0)
        dst.Store(0, g_count);
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(256, 1, 1)]
void cs_flush(uint t : SV_GroupIndex, uint3 group : SV_GroupID) {
    uint part = group.x; // 4 KiB of the page
    if (((p.b >> part) & 1) == 0)
        return;
    if (t < 32)
        eager.InterlockedExchange(EAGER_BITS + p.a * EAGER_SLOT_BITS + (part * 32 + t) * 4, 0, g_words[t]);
    GroupMemoryBarrierWithGroupSync();
    uint bits = (g_words[t >> 3] >> ((t & 7) * 4)) & 15;
    uint at = part * 4096 + t * 16;
    uint snap = p.a * SNAPSHOT_BYTES + at;
    [unroll] for (uint k = 0; k < 4; k++) {
        if ((bits >> k) & 1) {
            uint v = src.Load(at + k * 4);
            dst.Store(at + k * 4, v);
            snapshots.Store(snap + k * 4, v);
        }
    }
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(256, 1, 1)]
void cs_sync(uint t : SV_GroupIndex, uint3 group : SV_GroupID) {
    uint part = group.x;
    if (((p.b >> part) & 1) == 0)
        return;
    uint at = part * 4096 + t * 16;
    uint snap = p.a * SNAPSHOT_BYTES + at;
    uint4 s = snapshots.Load4(snap);
    uint4 tile = src.Load4(at);
    uint4 mem = dst.Load4(at);
    [unroll] for (uint k = 0; k < 4; k++) {
        if (mem[k] != s[k]) {
            src.Store(at + k * 4, mem[k]);
            snapshots.Store(snap + k * 4, mem[k]);
        } else if (tile[k] != s[k]) {
            dst.Store(at + k * 4, tile[k]);
            snapshots.Store(snap + k * 4, tile[k]);
        }
    }
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(256, 1, 1)]
void cs_mark(uint3 id : SV_DispatchThreadID) {
    uint first = p.a >> 2;
    uint dwords = (((p.a & 3) + p.c + 3) >> 2);
    if (id.x >= dwords)
        return;
    uint lo = (first + id.x) << 2;
    uint hi = p.b + (lo < (p.a & ~3u) ? 1u : 0u); // carried when the low half wrapped
    uint granule = hi < 256 ? ((hi << 1) | (lo >> 31)) : 512;
    uint block = eager.Load(EAGER_GRANULES + granule * 4);
    uint entry = eager.Load(EAGER_BLOCKS + block * EAGER_BLOCK_BYTES + ((lo >> 14) & 0x1FFFC));
    if (entry == 0)
        return;
    uint slot = entry - 1;
    uint in_page = lo & 0xFFFF;
    eager.InterlockedOr(EAGER_BITS + slot * EAGER_SLOT_BITS + (in_page >> 7) * 4, 1u << ((in_page >> 2) & 31));
    eager.InterlockedOr(EAGER_SUMMARY + slot * 4, 1u << (in_page >> 12));
}
