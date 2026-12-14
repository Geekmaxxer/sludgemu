#pragma once

// Pure CLZERO loop emulator shared by cpu_compat.cpp and unit tests.
//
// Recognizes canonical 64-byte forward CLZERO loops and bulk-zeroes them in page-bounded memset
// slices inside a single SEH frame (falling back to line-by-line on any fault so the exact
// faulting line, RIP, registers, and flags are preserved), and chains consecutive CLZERO loops
// separated by simple register setup / alignment NOPs within one #UD exception.

#include <windows.h>
#include <intrin.h>
#include <string.h>

#include "common/types.h"

#define CLZERO_CACHE_LINE       64u
#define CLZERO_PAGE_SIZE        4096u
#define CLZERO_MAX_INSTRUCTIONS (1u << 24)

// x86 flag bits.
#define CLZERO_FLAG_CF (1u << 0)
#define CLZERO_FLAG_PF (1u << 2)
#define CLZERO_FLAG_AF (1u << 4)
#define CLZERO_FLAG_ZF (1u << 6)
#define CLZERO_FLAG_SF (1u << 7)
#define CLZERO_FLAG_OF (1u << 11)
#define CLZERO_ARITH_FLAGS                                                                                   \
    (CLZERO_FLAG_CF | CLZERO_FLAG_PF | CLZERO_FLAG_AF | CLZERO_FLAG_ZF | CLZERO_FLAG_SF | CLZERO_FLAG_OF)

static inline bool clzero_is_op(const u8* ip) {
    return ip[0] == 0x0f && ip[1] == 0x01 && ip[2] == 0xfc;
}

// Flags of a 64-bit add (r = a + b) or subtract/compare (r = a - b).
static inline u32 clzero_arith_flags(u64 a, u64 b, u64 r, bool sub) {
    u32 f = 0;
    if (sub ? a < b : r < a)
        f |= CLZERO_FLAG_CF;
    if (!(__popcnt((u32)(r & 0xff)) & 1))
        f |= CLZERO_FLAG_PF;
    if ((a ^ b ^ r) & 0x10)
        f |= CLZERO_FLAG_AF;
    if (r == 0)
        f |= CLZERO_FLAG_ZF;
    if (r >> 63)
        f |= CLZERO_FLAG_SF;
    u64 overflow = sub ? (a ^ b) & (a ^ r) : ~(a ^ b) & (a ^ r);
    if (overflow >> 63)
        f |= CLZERO_FLAG_OF;
    return f;
}

// The stores live in functions of their own because the compiler only catches faults raised inside
// calls made from a __try body, not by instructions of the function holding the __try (a memset of
// constant size becomes plain stores when inlined).
static __declspec(noinline) void clzero_zero_line_unguarded(u64 line) {
    memset((void*)line, 0, CLZERO_CACHE_LINE);
}

static bool clzero_zero_line(u64 address) {
    __try {
        clzero_zero_line_unguarded(address & ~(u64)(CLZERO_CACHE_LINE - 1));
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                 : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
    return true;
}

// Zeroes strictly in-order per 4 KiB host page boundary so a vectorized memset can never touch
// page k+1 before page k succeeds.
static __declspec(noinline) void clzero_zero_range_unguarded(u64 base, usize size) {
    while (size) {
        usize chunk = (usize)(CLZERO_PAGE_SIZE - (base & (CLZERO_PAGE_SIZE - 1)));
        if (chunk > size)
            chunk = size;
        memset((void*)base, 0, chunk);
        base += chunk;
        size -= chunk;
    }
}

static bool clzero_zero_range(u64 base, usize size) {
    __try {
        clzero_zero_range_unguarded(base, size);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                 : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
    return true;
}

// Decodes `cmp rA, rB` (REX.W + 39/3B + mod=11) into register indices 0..15.
static inline bool clzero_decode_cmp_r64_r64(const u8* ip, const u8* end, u32* lhs, u32* rhs) {
    if (ip + 3 > end)
        return false;
    u8 rex = ip[0], op = ip[1], modrm = ip[2];
    if ((rex & 0xfa) != 0x48 || (modrm & 0xc0) != 0xc0)
        return false;
    if (op != 0x39 && op != 0x3b)
        return false;
    u32 rm = (modrm & 7) | ((rex & 1) << 3);
    u32 reg = ((modrm >> 3) & 7) | ((rex & 4) << 1);
    *lhs = op == 0x39 ? rm : reg;
    *rhs = op == 0x39 ? reg : rm;
    return true;
}

// Length of a standard x86-64 NOP at `ip` (1..15 bytes), or 0 if not recognized.
// Handles: 90, 66+ 90, and [66|2E]* 0F 1F /0 (ModRM/SIB/disp).
static inline u32 clzero_nop_length(const u8* ip, const u8* end) {
    if (ip >= end)
        return 0;
    const u8* p = ip;
    while (p < end && (p - ip) < 12 && (*p == 0x66 || *p == 0x2e))
        p++;
    if (p >= end)
        return 0;
    if (*p == 0x90) {
        for (const u8* q = ip; q < p; q++) {
            if (*q != 0x66)
                return 0;
        }
        return (u32)(p - ip + 1);
    }
    if (p + 3 > end || p[0] != 0x0f || p[1] != 0x1f)
        return 0;
    u8 modrm = p[2];
    if (((modrm >> 3) & 7) != 0)
        return 0;
    u8 mod = modrm >> 6;
    u8 rm = modrm & 7;
    u32 extra = 0;
    if (mod != 3) {
        if (rm == 4) {
            if (p + 4 > end)
                return 0;
            u8 sib = p[3];
            extra += 1;
            if (mod == 0 && (sib & 7) == 5)
                extra += 4;
        } else if (mod == 0 && rm == 5) {
            extra += 4;
        }
        if (mod == 1)
            extra += 1;
        else if (mod == 2)
            extra += 4;
    }
    u32 total = (u32)(p - ip) + 3 + extra;
    if (total > 15 || ip + total > end)
        return 0;
    return total;
}

// Returns true if `ip` reaches another CLZERO within <= 6 pure-register/NOP instructions.
static inline bool clzero_follows(const u8* ip, const u8* end) {
    for (u32 step = 0; step < 6; step++) {
        if (ip + 3 <= end && clzero_is_op(ip))
            return true;
        if (u32 nlen = clzero_nop_length(ip, end)) {
            ip += nlen;
            continue;
        }
        if (ip + 3 > end)
            return false;
        u8 rex = ip[0], op = ip[1], modrm = ip[2];
        if ((rex & 0xfa) != 0x48 || (modrm & 0xc0) != 0xc0)
            return false;
        u32 rm = (modrm & 7) | ((rex & 1) << 3);
        u32 reg = ((modrm >> 3) & 7) | ((rex & 4) << 1);
        if ((op == 0x89 || op == 0x8b) && rm != 4 && reg != 4) {
            ip += 3;
        } else if (op == 0x83 && reg == 0 && rm != 4 && ip + 4 <= end) {
            ip += 4;
        } else if (op == 0x81 && reg == 0 && rm != 4 && ip + 7 <= end) {
            ip += 7;
        } else {
            return false;
        }
    }
    return ip + 3 <= end && clzero_is_op(ip);
}

// Fast-paths the two canonical 64-byte forward CLZERO loops via one page-ordered clzero_zero_range.
// Leaves all state untouched and returns false if the pattern doesn't match or if zeroing faults
// (so the caller's line-by-line loop reproduces the exact faulting instruction and address).
static inline bool clzero_try_bulk_loop(const u8** io_ip, const u8* image_base, const u8* image_end,
                                        DWORD64* regs, u32* io_flags, u32* io_executed) {
    const u8* ip = *io_ip;

    // Pattern 1 (12 bytes):
    //   L: clzero; add rax, 64; cmp rax, rEnd; jb L
    if (ip + 12 <= image_end && ip[3] == 0x48 && ip[4] == 0x83 && ip[5] == 0xc0 && ip[6] == 0x40 &&
        ip[10] == 0x72 && (s8)ip[11] == -12) {
        u32 lhs = 0, rhs = 0;
        if (clzero_decode_cmp_r64_r64(ip + 7, image_end, &lhs, &rhs) && lhs == 0 && rhs != 0) {
            u64 cur = regs[0];
            u64 limit = regs[rhs];
            if (cur < limit && limit <= UINT64_MAX - (CLZERO_CACHE_LINE - 1)) {
                u64 iters = ((limit - cur - 1) >> 6) + 1;
                if (iters <= (u64)(CLZERO_MAX_INSTRUCTIONS - *io_executed) / 4) {
                    u64 base = cur & ~(u64)(CLZERO_CACHE_LINE - 1);
                    if (clzero_zero_range(base, (usize)(iters * CLZERO_CACHE_LINE))) {
                        u64 final_rax = cur + iters * CLZERO_CACHE_LINE;
                        regs[0] = final_rax;
                        *io_flags = clzero_arith_flags(final_rax, limit, final_rax - limit, true);
                        *io_executed += (u32)(iters * 4);
                        *io_ip = ip + 12;
                        return true;
                    }
                }
            }
        }
    }

    // Pattern 2 (15 bytes, entered at `clzero` after iteration 0's `mov` and `add` already ran):
    //   L: mov rax, rP; add rP, 64; clzero; cmp rP, rEnd; jb L
    if (ip >= image_base + 7 && ip + 8 <= image_end && ip[6] == 0x72 && (s8)ip[7] == -15) {
        const u8* mov_ip = ip - 7;
        u8 rex = mov_ip[0], op = mov_ip[1], modrm = mov_ip[2];
        if ((rex & 0xfa) == 0x48 && (modrm & 0xc0) == 0xc0) {
            u32 rm = (modrm & 7) | ((rex & 1) << 3);
            u32 reg = ((modrm >> 3) & 7) | ((rex & 4) << 1);
            u32 rp = 0;
            if (op == 0x89 && rm == 0 && reg != 0 && reg != 4)
                rp = reg;
            else if (op == 0x8b && reg == 0 && rm != 0 && rm != 4)
                rp = rm;
            if (rp != 0 && ip[-4] == (u8)(0x48 | ((rp >> 3) & 1)) && ip[-3] == 0x83 &&
                ip[-2] == (u8)(0xc0 | (rp & 7)) && ip[-1] == 0x40) {
                u32 lhs = 0, rhs = 0;
                if (clzero_decode_cmp_r64_r64(ip + 3, image_end, &lhs, &rhs) && lhs == rp && rhs != 0 &&
                    rhs != rp) {
                    u64 first_addr = regs[0];
                    u64 limit = regs[rhs];
                    if (regs[rp] == first_addr + CLZERO_CACHE_LINE && regs[rp] < limit &&
                        limit <= UINT64_MAX - (CLZERO_CACHE_LINE - 1)) {
                        u64 iters = ((limit - first_addr - 1) >> 6) + 1;
                        if (iters <= (u64)(CLZERO_MAX_INSTRUCTIONS - *io_executed) / 5) {
                            u64 base = first_addr & ~(u64)(CLZERO_CACHE_LINE - 1);
                            if (clzero_zero_range(base, (usize)(iters * CLZERO_CACHE_LINE))) {
                                u64 final_rp = first_addr + iters * CLZERO_CACHE_LINE;
                                regs[0] = final_rp - CLZERO_CACHE_LINE;
                                regs[rp] = final_rp;
                                *io_flags = clzero_arith_flags(final_rp, limit, final_rp - limit, true);
                                *io_executed += (u32)(iters * 5);
                                *io_ip = ip + 8;
                                return true;
                            }
                        }
                    }
                }
            }
        }
    }

    return false;
}

// Emulates from a faulting CLZERO through canonical loops and chained CLZERO loops.
// Returns true if execution should resume at updated ctx->Rip / ctx->EFlags / GPRs.
// Returns false on a write access violation, leaving ctx->Rip at the faulting CLZERO,
// ctx->EFlags updated, and *fault_addr set to the 64-byte-aligned faulting line.
static inline bool cpu_emulate_clzero(CONTEXT* ctx, const u8* image_base, usize image_size, u64* fault_addr) {
    DWORD64* regs = &ctx->Rax;
    const u8* image_end = image_base + image_size;
    const u8* ip = (const u8*)ctx->Rip;
    u32 flags = ctx->EFlags;

    for (u32 executed = 0; executed < CLZERO_MAX_INSTRUCTIONS;) {
        if (ip < image_base || ip >= image_end)
            break;
        if (ip + 3 <= image_end && clzero_is_op(ip)) {
            if (clzero_try_bulk_loop(&ip, image_base, image_end, regs, &flags, &executed)) {
                if (!clzero_follows(ip, image_end))
                    break;
                continue;
            }
            if (!clzero_zero_line(regs[0])) {
                ctx->Rip = (DWORD64)ip;
                ctx->EFlags = (ctx->EFlags & ~CLZERO_ARITH_FLAGS) | (flags & CLZERO_ARITH_FLAGS);
                if (fault_addr)
                    *fault_addr = regs[0] & ~(u64)(CLZERO_CACHE_LINE - 1);
                return false;
            }
            ip += 3;
            executed++;
            continue;
        }
        if (ip + 2 <= image_end && ip[0] == 0x72) { // jb rel8
            executed++;
            if (!(flags & CLZERO_FLAG_CF)) {
                ip += 2;
                if (!clzero_follows(ip, image_end))
                    break;
                continue;
            }
            ip += 2 + (s8)ip[1];
            continue;
        }
        if (u32 nlen = clzero_nop_length(ip, image_end)) {
            ip += nlen;
            executed++;
            continue;
        }
        if (ip + 3 > image_end)
            break;
        // The rest are 64-bit register forms: REX.W, opcode, ModRM with mod 11.
        u8 rex = ip[0];
        u8 modrm = ip[2];
        if ((rex & 0xfa) != 0x48 || (modrm & 0xc0) != 0xc0)
            break;
        u32 rm = (modrm & 7) | ((rex & 1) << 3);
        u32 reg = ((modrm >> 3) & 7) | ((rex & 4) << 1);
        u8 op = ip[1];
        if (op == 0x83 && reg == 0 && rm != 4 && ip + 4 <= image_end) { // add r64, imm8
            u64 a = regs[rm], b = (u64)(s64)(s8)ip[3];
            regs[rm] = a + b;
            flags = clzero_arith_flags(a, b, a + b, false);
            ip += 4;
        } else if (op == 0x81 && reg == 0 && rm != 4 && ip + 7 <= image_end) { // add r64, imm32
            s32 imm = 0;
            memcpy(&imm, ip + 3, 4);
            u64 a = regs[rm], b = (u64)(s64)imm;
            regs[rm] = a + b;
            flags = clzero_arith_flags(a, b, a + b, false);
            ip += 7;
        } else if ((op == 0x89 || op == 0x8b) && rm != 4 && reg != 4) { // mov r64, r64
            if (op == 0x89)
                regs[rm] = regs[reg];
            else
                regs[reg] = regs[rm];
            ip += 3;
        } else if (op == 0x39 || op == 0x3b) { // cmp r64, r64
            u64 a = op == 0x39 ? regs[rm] : regs[reg];
            u64 b = op == 0x39 ? regs[reg] : regs[rm];
            flags = clzero_arith_flags(a, b, a - b, true);
            ip += 3;
        } else {
            break;
        }
        executed++;
    }

    ctx->Rip = (DWORD64)ip;
    ctx->EFlags = (ctx->EFlags & ~CLZERO_ARITH_FLAGS) | (flags & CLZERO_ARITH_FLAGS);
    return true;
}
