#pragma once

// Pure CLZERO loop emulator shared by cpu_compat.cpp and unit tests.
//
// Recognizes canonical 64-byte forward CLZERO loops and bulk-zeroes them in page-bounded memset
// slices inside a single SEH frame. If the bulk zeroing faults part-way, the progress made per
// completed page is captured and the loop state (registers, flags, executed count) is advanced
// to exactly that iteration boundary: execution then continues line-by-line from the first
// incomplete page, so the faulting line, RIP, registers, and flags are the ones the hardware
// loop would have produced, and completed pages are never replayed. Consecutive CLZERO loops
// separated by simple register setup / alignment NOPs are chained within one #UD exception.
//
// Speculative code reads (pattern tails, the pattern-2 lookbehind, the chaining lookahead)
// never leave the page of the instruction they speculate from: that page was just fetched by
// the CPU, so it is readable, and stopping at its boundary (falling back to native execution
// of the next instruction) is always safe. Instruction fetches in the interpretive loop are
// gated by a per-page VirtualQuery cache, which inspects protections without touching the
// page, so PAGE_GUARD pages are never consumed by looking at them.

#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include <string.h>

#include "common/types.h"

#define CLZERO_CACHE_LINE       64u
#define CLZERO_PAGE_SIZE        4096u // host page (HOST_PAGE in core/memory_internal.h): the grain of protection
#define CLZERO_MAX_INSTRUCTIONS (1u << 24)

// Lookahead bound for chaining to a following CLZERO. The observed chain has three setup
// instructions between loops (mov, add imm32, nop); six steps leaves room for that sequence
// split across several alignment NOPs while keeping the speculative scan bounded.
#define CLZERO_MAX_SETUP_STEPS 6u

// x86 flag bits.
#define CLZERO_FLAG_CF (1u << 0)
#define CLZERO_FLAG_PF (1u << 2)
#define CLZERO_FLAG_AF (1u << 4)
#define CLZERO_FLAG_ZF (1u << 6)
#define CLZERO_FLAG_SF (1u << 7)
#define CLZERO_FLAG_OF (1u << 11)
#define CLZERO_ARITH_FLAGS                                                                                   \
    (CLZERO_FLAG_CF | CLZERO_FLAG_PF | CLZERO_FLAG_AF | CLZERO_FLAG_ZF | CLZERO_FLAG_SF | CLZERO_FLAG_OF)

// `ip` must point at three readable bytes (callers read guarded, bounded snapshots).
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
// page k+1 before page k succeeds. *done receives the bytes of the chunks completed before any
// fault (whole pages, plus the first partial chunk up to its page boundary), so the caller can
// resume from the first incomplete line instead of replaying the range.
static __declspec(noinline) void clzero_zero_range_unguarded(u64 base, usize size, volatile usize* done) {
    while (size) {
        usize chunk = (usize)(CLZERO_PAGE_SIZE - (base & (CLZERO_PAGE_SIZE - 1)));
        if (chunk > size)
            chunk = size;
        memset((void*)base, 0, chunk);
        base += chunk;
        size -= chunk;
        *done += chunk;
    }
}

static bool clzero_zero_range(u64 base, usize size, usize* done_out) {
    volatile usize done = 0;
    __try {
        clzero_zero_range_unguarded(base, size, &done);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                 : EXCEPTION_CONTINUE_SEARCH) {
        *done_out = done;
        return false;
    }
    *done_out = done;
    return true;
}

// Readability of code pages for instruction fetches in the interpretive loop, cached per page
// (a loop usually stays on one or two pages). Callers pass ranges of at most 15 bytes, spanning
// at most two pages.
struct ClzeroPageCache {
    u64 page;
    bool readable;
};

static inline bool clzero_page_readable(ClzeroPageCache* cache, const u8* p) {
    u64 page = (u64)(uintptr_t)p & ~(u64)(CLZERO_PAGE_SIZE - 1);
    if (cache->page == page)
        return cache->readable;
    MEMORY_BASIC_INFORMATION mbi = {};
    bool readable = VirtualQuery(p, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT &&
                    !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
    cache->page = page;
    cache->readable = readable;
    return readable;
}

static inline bool clzero_range_readable(ClzeroPageCache* cache, const u8* p, usize n) {
    if (!n || !clzero_page_readable(cache, p))
        return !n;
    const u8* last = p + n - 1;
    u64 first_page = (u64)(uintptr_t)p & ~(u64)(CLZERO_PAGE_SIZE - 1);
    u64 last_page = (u64)(uintptr_t)last & ~(u64)(CLZERO_PAGE_SIZE - 1);
    return first_page == last_page || clzero_page_readable(cache, last);
}

// True if `a` and `b` are on the same host page.
static inline bool clzero_same_page(const u8* a, const u8* b) {
    return ((uintptr_t)a & ~(uintptr_t)(CLZERO_PAGE_SIZE - 1)) ==
           ((uintptr_t)b & ~(uintptr_t)(CLZERO_PAGE_SIZE - 1));
}

struct ClzeroRegReg {
    u8 op;
    u32 rm;
    u32 reg;
};

// Decodes a REX.W register-register form (REX + opcode + ModRM with mod=11) into register
// indices 0..15 (encoding order).
static inline bool clzero_decode_reg_reg(const u8* ip, const u8* end, ClzeroRegReg* out) {
    if (ip + 3 > end)
        return false;
    u8 rex = ip[0], modrm = ip[2];
    if ((rex & 0xfa) != 0x48 || (modrm & 0xc0) != 0xc0)
        return false;
    out->op = ip[1];
    out->rm = (modrm & 7) | ((rex & 1) << 3);
    out->reg = ((modrm >> 3) & 7) | ((rex & 4) << 1);
    return true;
}

// Decodes `cmp rA, rB` (REX.W + 39/3B + mod=11) into register indices 0..15.
static inline bool clzero_decode_cmp_r64_r64(const u8* ip, const u8* end, u32* lhs, u32* rhs) {
    ClzeroRegReg r;
    if (!clzero_decode_reg_reg(ip, end, &r) || (r.op != 0x39 && r.op != 0x3b))
        return false;
    *lhs = r.op == 0x39 ? r.rm : r.reg;
    *rhs = r.op == 0x39 ? r.reg : r.rm;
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

// Returns true if `ip` reaches another CLZERO within CLZERO_MAX_SETUP_STEPS pure-register/NOP
// instructions. Pure lookahead, clamped to the page it starts on: the caller just decoded from
// that page, so it is readable, and reaching its end stops the scan (returns false) with the
// caller resuming natively, where a following loop on the next page gets its own trap.
static inline bool clzero_follows(const u8* ip, const u8* end) {
    // Clamp by the page of the last decoded byte (ip - 1), not of ip: when a loop ends exactly
    // on a page boundary ip is page-aligned and its own page is the next, possibly inaccessible
    // one, which the scan must not touch; it returns false at the boundary instead.
    const u8* page_end =
        (const u8*)(((uintptr_t)(ip - 1) & ~(uintptr_t)(CLZERO_PAGE_SIZE - 1)) + CLZERO_PAGE_SIZE);
    const u8* scan_end = end < page_end ? end : page_end;
    for (u32 step = 0; step < CLZERO_MAX_SETUP_STEPS; step++) {
        if (ip >= scan_end)
            return false;
        usize avail = (usize)(scan_end - ip);
        if (avail > 15)
            avail = 15;
        u8 buf[15];
        memcpy(buf, ip, avail);
        const u8* b_end = buf + avail;
        if (avail >= 3 && clzero_is_op(buf))
            return true;
        if (u32 nlen = clzero_nop_length(buf, b_end)) {
            ip += nlen;
            continue;
        }
        ClzeroRegReg r;
        if (!clzero_decode_reg_reg(buf, b_end, &r))
            return false;
        if ((r.op == 0x89 || r.op == 0x8b) && r.rm != 4 && r.reg != 4) {
            ip += 3;
        } else if (r.op == 0x83 && r.reg == 0 && r.rm != 4 && avail >= 4) {
            ip += 4;
        } else if (r.op == 0x81 && r.reg == 0 && r.rm != 4 && avail >= 7) {
            ip += 7;
        } else {
            return false;
        }
    }
    if (ip >= scan_end || scan_end - ip < 3)
        return false;
    u8 buf[3];
    memcpy(buf, ip, 3);
    return clzero_is_op(buf);
}

enum ClzeroBulkResult {
    CLZERO_BULK_NOMATCH, // not a canonical loop (or its bytes are inaccessible): interpret it
    CLZERO_BULK_DONE,    // whole loop ran: *io_ip is past the exit jb, regs/flags are the exit state
    CLZERO_BULK_FAULT,   // range zeroing faulted: regs/flags/*io_executed are advanced to the first
                         // incomplete line (unchanged when nothing completed), *io_ip still at clzero
};

// Fast-paths the two canonical 64-byte forward CLZERO loops via one page-ordered clzero_zero_range.
// On a fault the state captured is exactly the loop state at the first incomplete line, from which
// the caller's line-by-line path reproduces the exact faulting instruction and address.
static inline ClzeroBulkResult clzero_try_bulk_loop(const u8** io_ip, const u8* image_base,
                                                    const u8* image_end, DWORD64* regs, u32* io_flags,
                                                    u32* io_executed) {
    const u8* ip = *io_ip;

    // Pattern 1 (12 bytes, `ip` at clzero):
    //   L: clzero; add rax, 64; cmp rax, rEnd; jb L
    // The tail is only read when it lies on the clzero's own page (just fetched, hence
    // readable): a pattern straddling a page boundary is left to the interpretive loop.
    if (ip + 12 <= image_end && clzero_same_page(ip, ip + 11)) {
        u8 buf[9]; // bytes [3, 12): add, cmp, jb
        memcpy(buf, ip + 3, sizeof(buf));
        if (buf[0] == 0x48 && buf[1] == 0x83 && buf[2] == 0xc0 && buf[3] == 0x40 && buf[7] == 0x72 &&
            (s8)buf[8] == -12) {
            u32 lhs = 0, rhs = 0;
            if (clzero_decode_cmp_r64_r64(buf + 4, buf + sizeof(buf), &lhs, &rhs) && lhs == 0 && rhs != 0) {
                u64 cur = regs[0];
                u64 limit = regs[rhs];
                if (cur < limit && limit <= UINT64_MAX - (CLZERO_CACHE_LINE - 1)) {
                    u64 iters = ((limit - cur - 1) >> 6) + 1;
                    if (iters <= (u64)(CLZERO_MAX_INSTRUCTIONS - *io_executed) / 4) {
                        u64 base = cur & ~(u64)(CLZERO_CACHE_LINE - 1);
                        usize done = 0;
                        if (clzero_zero_range(base, (usize)(iters * CLZERO_CACHE_LINE), &done)) {
                            u64 final_rax = cur + iters * CLZERO_CACHE_LINE;
                            regs[0] = final_rax;
                            *io_flags = clzero_arith_flags(final_rax, limit, final_rax - limit, true);
                            *io_executed += (u32)(iters * 4);
                            *io_ip = ip + 12;
                            return CLZERO_BULK_DONE;
                        }
                        // `done` is a whole number of lines (page-bounded chunks of a 64-byte
                        // aligned base): advance to the iteration boundary after those lines.
                        // Stays overflow-free: done <= iters * 64, so cur + done <= limit + 63.
                        if (done) {
                            u64 rax_now = cur + done;
                            regs[0] = rax_now;
                            *io_flags = clzero_arith_flags(rax_now, limit, rax_now - limit, true);
                            *io_executed += (u32)((done / CLZERO_CACHE_LINE) * 4);
                        }
                        return CLZERO_BULK_FAULT;
                    }
                }
            }
        }
    }

    // Pattern 2 (15 bytes, entered at `clzero` after iteration 0's `mov` and `add` already ran):
    //   L: mov rax, rP; add rP, 64; clzero; cmp rP, rEnd; jb L
    if (ip >= image_base + 7 && ip + 8 <= image_end && clzero_same_page(ip - 7, ip + 7)) {
        u8 buf[15]; // [ip-7, ip+8): mov, add, clzero, cmp, jb
        memcpy(buf, ip - 7, sizeof(buf));
        if (buf[13] == 0x72 && (s8)buf[14] == -15) {
            ClzeroRegReg r;
            if (clzero_decode_reg_reg(buf, buf + sizeof(buf), &r)) {
                u32 rp = 0;
                if (r.op == 0x89 && r.rm == 0 && r.reg != 0 && r.reg != 4)
                    rp = r.reg;
                else if (r.op == 0x8b && r.reg == 0 && r.rm != 0 && r.rm != 4)
                    rp = r.rm;
                if (rp != 0 && buf[3] == (u8)(0x48 | ((rp >> 3) & 1)) && buf[4] == 0x83 &&
                    buf[5] == (u8)(0xc0 | (rp & 7)) && buf[6] == 0x40) {
                    u32 lhs = 0, rhs = 0;
                    if (clzero_decode_cmp_r64_r64(buf + 10, buf + sizeof(buf), &lhs, &rhs) && lhs == rp &&
                        rhs != 0 && rhs != rp) {
                        u64 first_addr = regs[0];
                        u64 limit = regs[rhs];
                        // Overflow guards come first: first_addr + 64 must not wrap, and the
                        // final pointer must stay <= limit + 63 <= UINT64_MAX.
                        if (first_addr < limit && first_addr <= UINT64_MAX - CLZERO_CACHE_LINE &&
                            regs[rp] == first_addr + CLZERO_CACHE_LINE && regs[rp] < limit &&
                            limit <= UINT64_MAX - (CLZERO_CACHE_LINE - 1)) {
                            u64 iters = ((limit - first_addr - 1) >> 6) + 1;
                            if (iters <= (u64)(CLZERO_MAX_INSTRUCTIONS - *io_executed) / 5) {
                                u64 base = first_addr & ~(u64)(CLZERO_CACHE_LINE - 1);
                                usize done = 0;
                                if (clzero_zero_range(base, (usize)(iters * CLZERO_CACHE_LINE), &done)) {
                                    u64 final_rp = first_addr + iters * CLZERO_CACHE_LINE;
                                    regs[0] = final_rp - CLZERO_CACHE_LINE;
                                    regs[rp] = final_rp;
                                    *io_flags =
                                        clzero_arith_flags(final_rp, limit, final_rp - limit, true);
                                    *io_executed += (u32)(iters * 5);
                                    *io_ip = ip + 8;
                                    return CLZERO_BULK_DONE;
                                }
                                // Advance to the clzero of iteration `done / 64`: rax is that
                                // iteration's pointer, rP one line ahead of it (its mov/add
                                // already ran). Flags are from that add rP, 64, the instruction
                                // immediately preceding this clzero -- not from the previous
                                // iteration's compare, whose jb/mov/add sequence ends with the add.
                                if (done) {
                                    regs[0] = first_addr + done;
                                    regs[rp] = first_addr + done + CLZERO_CACHE_LINE;
                                    *io_flags = clzero_arith_flags(first_addr + done, CLZERO_CACHE_LINE,
                                                                    first_addr + done + CLZERO_CACHE_LINE,
                                                                    false);
                                    *io_executed += (u32)((done / CLZERO_CACHE_LINE) * 5);
                                }
                                return CLZERO_BULK_FAULT;
                            }
                        }
                    }
                }
            }
        }
    }

    return CLZERO_BULK_NOMATCH;
}

// Emulates from a faulting CLZERO through canonical loops and chained CLZERO loops.
// Returns true if execution should resume at updated ctx->Rip / ctx->EFlags / GPRs.
// Returns false on a write access violation, leaving ctx->Rip at the faulting CLZERO,
// ctx->EFlags updated, and *fault_addr set to the 64-byte-aligned faulting line.
static inline bool cpu_emulate_clzero(CONTEXT* ctx, const u8* image_base, usize image_size, u64* fault_addr) {
    // CONTEXT layout invariant (x64): the general-purpose fields Rax..R15 are contiguous in
    // encoding order (RAX=0, RCX=1, RDX=2, RBX=3, RSP=4, RBP=5, RSI=6, RDI=7, R8..R15=8..15),
    // so a register number indexes them directly.
    DWORD64* regs = &ctx->Rax;
    const u8* image_end = image_base + image_size;
    const u8* ip = (const u8*)ctx->Rip;
    u32 flags = ctx->EFlags;
    // Seed the cache with the trap page: the CPU just fetched the clzero there to raise #UD, so
    // it is readable without a query. A straddling instruction's next page is still checked by
    // clzero_range_readable before any byte of it is read.
    ClzeroPageCache page_cache = {(u64)(uintptr_t)ip & ~(u64)(CLZERO_PAGE_SIZE - 1), true};
    // First line base at which bulk zeroing may be attempted again. After a bulk fault the rest
    // of that page is finished line-by-line: retrying the bulk range per line would re-zero the
    // completed prefix of the page on every iteration.
    u64 bulk_suppressed_until = 0;

    for (u32 executed = 0; executed < CLZERO_MAX_INSTRUCTIONS;) {
        if (ip < image_base || ip >= image_end)
            break;
        usize rem = (usize)(image_end - ip);
        // Staged fetch: only the bytes the current decode needs are read, each guarded, so a
        // protection boundary inside the image stops emulation (resuming natively there faults
        // on fetch, as it should) instead of faulting in the handler.
        u8 buf[3];
        usize n3 = rem < 3 ? rem : 3;
        if (!clzero_range_readable(&page_cache, ip, n3))
            break;
        memcpy(buf, ip, n3);
        if (n3 == 3 && clzero_is_op(buf)) {
            ClzeroBulkResult bulk = CLZERO_BULK_NOMATCH;
            if ((regs[0] & ~(u64)(CLZERO_CACHE_LINE - 1)) >= bulk_suppressed_until)
                bulk = clzero_try_bulk_loop(&ip, image_base, image_end, regs, &flags, &executed);
            if (bulk == CLZERO_BULK_DONE) {
                if (!clzero_follows(ip, image_end))
                    break;
                continue;
            }
            if (bulk == CLZERO_BULK_FAULT) {
                u64 line = regs[0] & ~(u64)(CLZERO_CACHE_LINE - 1);
                u64 sup = line + CLZERO_PAGE_SIZE;
                bulk_suppressed_until = sup >= line ? sup : UINT64_MAX;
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
        if (n3 >= 2 && buf[0] == 0x72) { // jb rel8
            executed++;
            if (!(flags & CLZERO_FLAG_CF)) {
                ip += 2;
                if (!clzero_follows(ip, image_end))
                    break;
                continue;
            }
            ip = (const u8*)((uintptr_t)ip + 2 + (s8)buf[1]);
            continue;
        }
        if (buf[0] == 0x66 || buf[0] == 0x2e || buf[0] == 0x90 || buf[0] == 0x0f) {
            u8 nbuf[15];
            usize navail = rem > 15 ? 15 : rem;
            if (clzero_range_readable(&page_cache, ip, navail)) {
                memcpy(nbuf, ip, navail);
                if (u32 nlen = clzero_nop_length(nbuf, nbuf + navail)) {
                    ip += nlen;
                    executed++;
                    continue;
                }
            }
        }
        ClzeroRegReg r;
        if (!clzero_decode_reg_reg(buf, buf + n3, &r))
            break;
        if (r.op == 0x83 && r.reg == 0 && r.rm != 4) { // add r64, imm8
            if (rem < 4 || !clzero_range_readable(&page_cache, ip + 3, 1))
                break;
            u8 imm8 = ip[3];
            u64 a = regs[r.rm], b = (u64)(s64)(s8)imm8;
            regs[r.rm] = a + b;
            flags = clzero_arith_flags(a, b, a + b, false);
            ip += 4;
        } else if (r.op == 0x81 && r.reg == 0 && r.rm != 4) { // add r64, imm32
            if (rem < 7 || !clzero_range_readable(&page_cache, ip + 3, 4))
                break;
            u8 immb[4];
            memcpy(immb, ip + 3, 4);
            s32 imm = 0;
            memcpy(&imm, immb, 4);
            u64 a = regs[r.rm], b = (u64)(s64)imm;
            regs[r.rm] = a + b;
            flags = clzero_arith_flags(a, b, a + b, false);
            ip += 7;
        } else if ((r.op == 0x89 || r.op == 0x8b) && r.rm != 4 && r.reg != 4) { // mov r64, r64
            if (r.op == 0x89)
                regs[r.rm] = regs[r.reg];
            else
                regs[r.reg] = regs[r.rm];
            ip += 3;
        } else if (r.op == 0x39 || r.op == 0x3b) { // cmp r64, r64
            u64 a = r.op == 0x39 ? regs[r.rm] : regs[r.reg];
            u64 b = r.op == 0x39 ? regs[r.reg] : regs[r.rm];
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
