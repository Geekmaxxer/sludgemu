// DirectStorage destination swizzling: every stream's data ends up in its place in every group.

#include <string.h>

#include "hle/dstorage/swizzle.h"
#include "test.h"

void test_dstorage_swizzle() {
    static const struct {
        u32 group; // in KiB, as the chunks
        u32 chunks[5];
    } k_modes[] = {{16, {4, 4, 8}}, {32, {4, 4, 24}}, {32, {4, 12, 4, 4, 8}}, {32, {4, 12, 4, 12}}};
    const u32 groups = 3, kib = 256; // words
    static u32 source[groups * 32 * kib], result[groups * 32 * kib];
    for (u32 i = 0; i < ARRAY_COUNT(source); i++)
        source[i] = i;

    for (u32 mode = 1; mode <= ARRAY_COUNT(k_modes); mode++) {
        u32 group = k_modes[mode - 1].group;
        memset(result, 0xFF, sizeof(result));
        CHECK(dstorage_swizzle(mode, source, result, groups * group * 1024));
        u32 stream = 0; // where the stream's chunk is in a group
        for (u32 chunk : k_modes[mode - 1].chunks) {
            for (u32 g = 0; g < groups && chunk; g++) {
                const u32* got = result + (g * group + stream) * kib;
                u32 want = (stream * groups + g * chunk) * kib;
                CHECK(got[0] == want);
                CHECK(got[chunk * kib - 1] == want + chunk * kib - 1);
            }
            stream += chunk;
        }
        CHECK(!dstorage_swizzle(mode, source, result, (groups * group - 4) * 1024));
    }
    CHECK(!dstorage_swizzle(0, source, result, 32 * 1024));
    CHECK(!dstorage_swizzle(5, source, result, 32 * 1024));
}
