#include "hle/dstorage/swizzle.h"

#include <string.h>

// What each stream contributes to a group, in KiB, by mode - 1.
static const u8 k_chunks[][5] = {
    {4, 4, 8},        // BC1: endpoint 0, endpoint 1, indices
    {4, 4, 24},       // BC4: endpoint 0, endpoint 1, indices
    {4, 12, 4, 4, 8}, // BC3: alpha endpoints, alpha indices, then as BC1
    {4, 12, 4, 12},   // BC5: red endpoints, red indices, green endpoints, green indices
};

bool dstorage_swizzle(u32 mode, const void* src, void* dst, u64 size) {
    if (mode < 1 || mode > ARRAY_COUNT(k_chunks))
        return false;
    const u8(&chunks)[5] = k_chunks[mode - 1];
    u64 group = 0;
    for (u64 kib : chunks)
        group += kib << 10;
    if (size % group)
        return false;
    const u8* from = (const u8*)src;
    u64 in_group = 0;
    for (u64 kib : chunks) {
        u64 chunk = kib << 10;
        for (u64 at = in_group; chunk && at < size; at += group, from += chunk)
            memcpy((u8*)dst + at, from, chunk);
        in_group += chunk;
    }
    return true;
}
