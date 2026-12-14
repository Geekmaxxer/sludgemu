// Unit tests for bulk CLZERO loop emulation and consecutive-loop chaining (core/clzero_emu.h).

#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "core/clzero_emu.h"
#include "test.h"

static bool all_bytes_eq(const u8* p, usize n, u8 val) {
    for (usize i = 0; i < n; i++) {
        if (p[i] != val)
            return false;
    }
    return true;
}

void test_clzero() {
    // Test 1: 5 consecutive chained Pattern-1 loops (matching title state-reset sequence):
    //   Loop 1: clzero; add rax, 64; cmp rax, r10; jb -12  (14,720 B)
    //           mov rax, r10; add r10, 0x1b80; 10-byte nop
    //   Loop 2: clzero; add rax, 64; cmp rax, r10; jb -12  ( 7,040 B)
    //           mov rax, r9;  add r9,  0x0cc0; 10-byte nop
    //   Loop 3: clzero; add rax, 64; cmp rax, r9;  jb -12  ( 3,264 B)
    //           mov rax, r8;  add r8,  0x0ec0; 10-byte nop
    //   Loop 4: clzero; add rax, 64; cmp rax, r8;  jb -12  ( 3,776 B)
    //           mov rax, rdx; add rdx, 0x0380; 10-byte nop
    //   Loop 5: clzero; add rax, 64; cmp rax, rdx; jb -12  (   896 B)
    //   Stop:   vxorps xmm0, xmm0, xmm0
    static const u8 k_chained5[] = {
        0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xd0, 0x72, 0xf4, 0x4c, 0x89, 0xd0, 0x49,
        0x81, 0xc2, 0x80, 0x1b, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xd0, 0x72, 0xf4, 0x4c, 0x89, 0xc8, 0x49,
        0x81, 0xc1, 0xc0, 0x0c, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xc8, 0x72, 0xf4, 0x4c, 0x89, 0xc0, 0x49,
        0x81, 0xc0, 0xc0, 0x0e, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xc0, 0x72, 0xf4, 0x48, 0x89, 0xd0, 0x48,
        0x81, 0xc2, 0x80, 0x03, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x48, 0x39, 0xd0, 0x72, 0xf4, 0xc5, 0xf8, 0x57, 0xc0,
    };
    const usize total_len = 0x3980u + 0x1b80u + 0x0cc0u + 0x0ec0u + 0x0380u; // 29,696 bytes
    u8* raw = (u8*)VirtualAlloc(nullptr, total_len + 128, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(raw != nullptr);
    if (raw) {
        memset(raw, 0xA5, total_len + 128);
        u8* base = raw + 64;
        CONTEXT ctx = {};
        ctx.Rip = (DWORD64)k_chained5;
        ctx.Rax = (DWORD64)base;
        ctx.R10 = (DWORD64)(base + 0x3980);
        ctx.R9 = (DWORD64)(base + 0x3980 + 0x1b80);
        ctx.R8 = (DWORD64)(base + 0x3980 + 0x1b80 + 0x0cc0);
        ctx.Rdx = (DWORD64)(base + 0x3980 + 0x1b80 + 0x0cc0 + 0x0ec0);
        ctx.EFlags = CLZERO_FLAG_CF | CLZERO_FLAG_SF;
        u64 fault_addr = 0;
        CHECK(cpu_emulate_clzero(&ctx, k_chained5, sizeof(k_chained5), &fault_addr));
        CHECK(ctx.Rip == (DWORD64)(k_chained5 + sizeof(k_chained5) - 4));
        CHECK(all_bytes_eq(raw, 64, 0xA5));
        CHECK(all_bytes_eq(base, total_len, 0x00));
        CHECK(all_bytes_eq(base + total_len, 64, 0xA5));
        CHECK(ctx.Rax == (DWORD64)(base + total_len));
        CHECK(ctx.R10 == (DWORD64)(base + 0x3980 + 0x1b80));
        CHECK(ctx.R9 == (DWORD64)(base + 0x3980 + 0x1b80 + 0x0cc0));
        CHECK(ctx.R8 == (DWORD64)(base + 0x3980 + 0x1b80 + 0x0cc0 + 0x0ec0));
        CHECK(ctx.Rdx == (DWORD64)(base + total_len));
        CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == (CLZERO_FLAG_ZF | CLZERO_FLAG_PF));
        VirtualFree(raw, 0, MEM_RELEASE);
    }

    // Test 2: Pattern 2 (mov rax, r10; add r10, 64; clzero; cmp r10, r11; jb -15), entered at clzero.
    static const u8 k_pat2[] = {
        0x4c, 0x89, 0xd0,       // mov rax, r10
        0x49, 0x83, 0xc2, 0x40, // add r10, 64
        0x0f, 0x01, 0xfc,       // clzero
        0x4d, 0x39, 0xda,       // cmp r10, r11
        0x72, 0xf1,             // jb -15
        0xc3,                   // ret
    };
    u8* p2 = (u8*)VirtualAlloc(nullptr, 4096 + 128, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(p2 != nullptr);
    if (p2) {
        memset(p2, 0xA5, 4096 + 128);
        u8* base = p2 + 64;
        CONTEXT ctx = {};
        ctx.Rip = (DWORD64)(k_pat2 + 7);
        ctx.Rax = (DWORD64)base;
        ctx.R10 = (DWORD64)(base + 64);
        ctx.R11 = (DWORD64)(base + 4096);
        u64 fault_addr = 0;
        CHECK(cpu_emulate_clzero(&ctx, k_pat2, sizeof(k_pat2), &fault_addr));
        CHECK(ctx.Rip == (DWORD64)(k_pat2 + 15));
        CHECK(all_bytes_eq(p2, 64, 0xA5));
        CHECK(all_bytes_eq(base, 4096, 0x00));
        CHECK(all_bytes_eq(base + 4096, 64, 0xA5));
        CHECK(ctx.Rax == (DWORD64)(base + 4096 - 64));
        CHECK(ctx.R10 == (DWORD64)(base + 4096));
        CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == (CLZERO_FLAG_ZF | CLZERO_FLAG_PF));
        VirtualFree(p2, 0, MEM_RELEASE);
    }

    // Test 3: Unaligned start pointer (cur = buf + 17, limit = buf + 200 -> 3 lines [0..192)).
    static const u8 k_pat1[] = {
        0x0f, 0x01, 0xfc,       // clzero
        0x48, 0x83, 0xc0, 0x40, // add rax, 64
        0x4c, 0x39, 0xd0,       // cmp rax, r10
        0x72, 0xf4,             // jb -12
        0x48, 0x89, 0xd8,       // mov rax, rbx (must NOT execute: no following clzero)
        0x48, 0x83, 0xc3, 0x08, // add rbx, 8
        0xc3,                   // ret
    };
    alignas(64) u8 unaligned_buf[256];
    memset(unaligned_buf, 0x55, sizeof(unaligned_buf));
    {
        CONTEXT ctx = {};
        ctx.Rip = (DWORD64)k_pat1;
        ctx.Rax = (DWORD64)(unaligned_buf + 17);
        ctx.R10 = (DWORD64)(unaligned_buf + 200);
        ctx.Rbx = 0x12345678ull;
        u64 fault_addr = 0;
        CHECK(cpu_emulate_clzero(&ctx, k_pat1, sizeof(k_pat1), &fault_addr));
        CHECK(ctx.Rip == (DWORD64)(k_pat1 + 12));
        CHECK(ctx.Rbx == 0x12345678ull);
        CHECK(ctx.Rax == (DWORD64)(unaligned_buf + 17 + 192));
        CHECK(all_bytes_eq(unaligned_buf, 192, 0x00));
        CHECK(all_bytes_eq(unaligned_buf + 192, 64, 0x55));
        CHECK((ctx.EFlags & (CLZERO_FLAG_CF | CLZERO_FLAG_ZF)) == 0);
    }

    // Test 4: Single-line (cur == limit) zeroes 1 line and stops cleanly right after jb.
    memset(unaligned_buf, 0x77, sizeof(unaligned_buf));
    {
        CONTEXT ctx = {};
        ctx.Rip = (DWORD64)k_pat1;
        ctx.Rax = (DWORD64)unaligned_buf;
        ctx.R10 = (DWORD64)unaligned_buf;
        ctx.Rbx = 0xABCDull;
        u64 fault_addr = 0;
        CHECK(cpu_emulate_clzero(&ctx, k_pat1, sizeof(k_pat1), &fault_addr));
        CHECK(ctx.Rip == (DWORD64)(k_pat1 + 12));
        CHECK(ctx.Rbx == 0xABCDull);
        CHECK(ctx.Rax == (DWORD64)(unaligned_buf + 64));
        CHECK(all_bytes_eq(unaligned_buf, 64, 0x00));
        CHECK(all_bytes_eq(unaligned_buf + 64, 192, 0x77));
    }

    // Test 5: Guard-page access violation mid-loop ([RW page 0][NOACCESS page 1][RW page 2]).
    // Verifies strict page-order fault semantics for Pattern 1, Pattern 2, and chained Loop 2.
    u8* pages = (u8*)VirtualAlloc(nullptr, 3 * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(pages != nullptr);
    if (pages) {
        DWORD old = 0;
        CHECK(VirtualProtect(pages + 4096, 4096, PAGE_NOACCESS, &old) != 0);

        // 5a: Pattern 1 spanning all 3 pages.
        memset(pages, 0x5A, 4096);
        memset(pages + 8192, 0x5A, 4096);
        {
            CONTEXT ctx = {};
            ctx.Rip = (DWORD64)k_pat1;
            ctx.Rax = (DWORD64)pages;
            ctx.R10 = (DWORD64)(pages + 3 * 4096);
            u64 fault_addr = 0;
            CHECK(!cpu_emulate_clzero(&ctx, k_pat1, sizeof(k_pat1), &fault_addr));
            CHECK(fault_addr == (u64)(pages + 4096));
            CHECK(ctx.Rip == (DWORD64)k_pat1);
            CHECK(ctx.Rax == (DWORD64)(pages + 4096));
            CHECK(all_bytes_eq(pages, 4096, 0x00));
            CHECK(all_bytes_eq(pages + 8192, 4096, 0x5A));
        }

        // 5b: Pattern 2 spanning all 3 pages.
        memset(pages, 0x5A, 4096);
        memset(pages + 8192, 0x5A, 4096);
        {
            CONTEXT ctx = {};
            ctx.Rip = (DWORD64)(k_pat2 + 7);
            ctx.Rax = (DWORD64)pages;
            ctx.R10 = (DWORD64)(pages + 64);
            ctx.R11 = (DWORD64)(pages + 3 * 4096);
            u64 fault_addr = 0;
            CHECK(!cpu_emulate_clzero(&ctx, k_pat2, sizeof(k_pat2), &fault_addr));
            CHECK(fault_addr == (u64)(pages + 4096));
            CHECK(ctx.Rip == (DWORD64)(k_pat2 + 7));
            CHECK(ctx.Rax == (DWORD64)(pages + 4096));
            CHECK(ctx.R10 == (DWORD64)(pages + 4096 + 64));
            CHECK(all_bytes_eq(pages, 4096, 0x00));
            CHECK(all_bytes_eq(pages + 8192, 4096, 0x5A));
        }

        // 5c: Chained 2 loops where Loop 1 zeroes half of page 0 and Loop 2 hits guard page 1.
        static const u8 k_chained2[] = {
            0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xd0, 0x72, 0xf4, 0x4c,
            0x89, 0xd0, 0x49, 0x81, 0xc2, 0x00, 0x20, 0x00, 0x00, // add r10, 8192
            0x90,                                                 // 1-byte nop
            0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xd0, 0x72, 0xf4, 0xc3,
        };
        memset(pages, 0x5A, 4096);
        memset(pages + 8192, 0x5A, 4096);
        {
            CONTEXT ctx = {};
            ctx.Rip = (DWORD64)k_chained2;
            ctx.Rax = (DWORD64)pages;
            ctx.R10 = (DWORD64)(pages + 2048);
            u64 fault_addr = 0;
            CHECK(!cpu_emulate_clzero(&ctx, k_chained2, sizeof(k_chained2), &fault_addr));
            CHECK(fault_addr == (u64)(pages + 4096));
            CHECK(ctx.Rip == (DWORD64)(k_chained2 + 23));
            CHECK(ctx.Rax == (DWORD64)(pages + 4096));
            CHECK(ctx.R10 == (DWORD64)(pages + 2048 + 8192));
            CHECK(all_bytes_eq(pages, 4096, 0x00));
            CHECK(all_bytes_eq(pages + 8192, 4096, 0x5A));
        }

        VirtualFree(pages, 0, MEM_RELEASE);
    }

    // Test 6: Wraparound boundary near UINT64_MAX skips bulk path and reports fault cleanly.
    {
        CONTEXT ctx = {};
        ctx.Rip = (DWORD64)k_pat1;
        ctx.Rax = UINT64_MAX - 32;
        ctx.R10 = UINT64_MAX;
        u64 fault_addr = 0;
        CHECK(!cpu_emulate_clzero(&ctx, k_pat1, sizeof(k_pat1), &fault_addr));
        CHECK(fault_addr == UINT64_MAX - 63);
        CHECK(ctx.Rip == (DWORD64)k_pat1);
    }
}
