#pragma once

// In-place binary patching for console CPU instructions missing on the host:
//   - Canonical Pattern-1 CLZERO loops (12 bytes):
//       clzero; add rax, 64; cmp rax, rEnd; jb -12
//   - Immediate SSE4a bit-field instructions (6-7 bytes):
//       EXTRQ   66 [REX] 0F 78 /0 ib ib
//       INSERTQ F2 [REX] 0F 78 /r ib ib
//
// Each patched site is replaced on first #UD with a 5-byte `call rel32` to a small native x86-64
// trampoline stub allocated within +/-2 GiB, padded with a single multi-byte NOP. The rewrite uses
// a two-IPI single-byte publish protocol (0x06 #UD -> FlushProcessWriteBuffers -> displacement/NOPs
// -> FlushProcessWriteBuffers -> 0xE8 CALL) under an exclusive lock so racing threads executing the
// same site either trap on 0x06/old bytes and wait for the lock, or cleanly observe the full CALL.

#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include <string.h>

#include "common/types.h"
#include "core/clzero_emu.h"

#define CPU_PATCH_MAX_SLABS   8u
#define CPU_PATCH_SLAB_SIZE   0x10000u // 64 KiB
#define CPU_PATCH_SITES_CAP   4096u    // power of two
#define CPU_PATCH_SITES_LIMIT 2048u

// True when both CPUID AVX+OSXSAVE and OS XCR0 XMM+YMM state saving are enabled.
static inline bool cpu_patch_host_has_avx() {
    int r[4];
    __cpuid(r, 1);
    if ((r[2] & ((1 << 27) | (1 << 28))) != ((1 << 27) | (1 << 28)))
        return false;
    return (_xgetbv(0) & 6ull) == 6ull;
}

// --- decoders -----------------------------------------------------------------------------------------

struct CpuPatchSse4aImm {
    bool is_insert;
    u8 dst;
    u8 src;
    u8 len;
    u8 idx;
    u8 insn_len;
};

// Decodes an immediate-form SSE4a EXTRQ or INSERTQ at `ip` that lies entirely on one host page.
static inline bool cpu_patch_decode_sse4a_imm(const u8* ip, const u8* end, CpuPatchSse4aImm* out) {
    if (ip + 6 > end)
        return false;
    u8 prefix = ip[0];
    if (prefix != 0x66 && prefix != 0xf2)
        return false;
    u32 at = 1;
    u8 rex = 0;
    if ((ip[at] & 0xf0) == 0x40)
        rex = ip[at++];
    if (ip + at + 5 > end || ip[at] != 0x0f || ip[at + 1] != 0x78)
        return false;
    u8 modrm = ip[at + 2];
    if ((modrm >> 6) != 3)
        return false;
    u8 reg = (u8)(((modrm >> 3) & 7) | ((rex & 4) ? 8 : 0));
    u8 rm = (u8)((modrm & 7) | ((rex & 1) ? 8 : 0));
    if (prefix == 0x66 && ((modrm >> 3) & 7) != 0)
        return false;
    u8 insn_len = (u8)(at + 5);
    if (!clzero_same_page(ip, ip + insn_len - 1))
        return false;
    out->is_insert = prefix == 0xf2;
    out->dst = prefix == 0x66 ? rm : reg;
    out->src = rm;
    out->len = ip[at + 3] & 63;
    out->idx = ip[at + 4] & 63;
    out->insn_len = insn_len;
    return true;
}

struct CpuPatchClzeroPat1 {
    u8 end_reg;
    u8 insn_len;
};

// Decodes the canonical 12-byte Pattern-1 CLZERO loop on a single host page:
//   clzero; add rax, 64; cmp rax, rEnd; jb -12
// Refuses rEnd == RAX (0) or rEnd == RSP (4, since CALL modifies RSP).
static inline bool cpu_patch_decode_clzero_pat1(const u8* ip, const u8* end, CpuPatchClzeroPat1* out) {
    if (ip + 12 > end || !clzero_same_page(ip, ip + 11))
        return false;
    if (!clzero_is_op(ip))
        return false;
    if (ip[3] != 0x48 || ip[4] != 0x83 || ip[5] != 0xc0 || ip[6] != 0x40)
        return false;
    if (ip[10] != 0x72 || (s8)ip[11] != -12)
        return false;
    u32 lhs = 0, rhs = 0;
    if (!clzero_decode_cmp_r64_r64(ip + 7, ip + 10, &lhs, &rhs) || lhs != 0 || rhs == 0 || rhs == 4)
        return false;
    out->end_reg = (u8)rhs;
    out->insn_len = 12;
    return true;
}

// --- stub emitters ------------------------------------------------------------------------------------

struct CpuStubBuf {
    u8* p;
    u32 n;
    u32 cap;
    bool overflow;
};

static inline void cpu_stub_emit1(CpuStubBuf* b, u8 v) {
    if (b->n < b->cap)
        b->p[b->n++] = v;
    else
        b->overflow = true;
}

static inline void cpu_stub_emit8(CpuStubBuf* b, u64 v) {
    if (b->n + 8 <= b->cap) {
        memcpy(b->p + b->n, &v, 8);
        b->n += 8;
    } else {
        b->overflow = true;
    }
}

// Emits vmovdqu [rsp]/ymm(reg) when `use_avx` (preserving full 256-bit YMM and avoiding AVX-SSE
// transition penalties), or legacy SSE2 movdqu [rsp]/xmm(reg) otherwise.
static inline void cpu_patch_emit_ymm_rsp(CpuStubBuf* b, u8 reg, bool is_load, bool use_avx) {
    u8 r_hi = (reg >> 3) & 1;
    u8 r_lo = reg & 7;
    u8 op = is_load ? 0x6f : 0x7f;
    u8 modrm = (u8)(0x04 | (r_lo << 3));
    if (use_avx) {
        cpu_stub_emit1(b, 0xc4);
        cpu_stub_emit1(b, (u8)((r_hi ? 0x00 : 0x80) | 0x61));
        cpu_stub_emit1(b, 0x7e);
        cpu_stub_emit1(b, op);
        cpu_stub_emit1(b, modrm);
        cpu_stub_emit1(b, 0x24);
    } else {
        cpu_stub_emit1(b, 0xf3);
        if (r_hi)
            cpu_stub_emit1(b, 0x44);
        cpu_stub_emit1(b, 0x0f);
        cpu_stub_emit1(b, op);
        cpu_stub_emit1(b, modrm);
        cpu_stub_emit1(b, 0x24);
    }
}

// Emits vmovq rcx, xmm(src) (AVX) or movq rcx, xmm(src) (SSE2).
static inline void cpu_patch_emit_movq_rcx_xmm(CpuStubBuf* b, u8 src, bool use_avx) {
    u8 s_hi = (src >> 3) & 1;
    u8 s_lo = src & 7;
    u8 modrm = (u8)(0xc1 | (s_lo << 3));
    if (use_avx) {
        cpu_stub_emit1(b, 0xc4);
        cpu_stub_emit1(b, (u8)((s_hi ? 0x00 : 0x80) | 0x61));
        cpu_stub_emit1(b, 0xf9);
        cpu_stub_emit1(b, 0x7e);
        cpu_stub_emit1(b, modrm);
    } else {
        cpu_stub_emit1(b, 0x66);
        cpu_stub_emit1(b, (u8)(0x48 | (s_hi ? 4 : 0)));
        cpu_stub_emit1(b, 0x0f);
        cpu_stub_emit1(b, 0x7e);
        cpu_stub_emit1(b, modrm);
    }
}

// Emits a register- and flag-preserving stub implementing `op` (EXTRQ or INSERTQ immediate).
// Preserves dst[127:64] (and ymm_dst[255:128] when `use_avx`), all GPRs, and RFLAGS.
static inline u32 cpu_patch_emit_sse4a_stub(const CpuPatchSse4aImm& op, bool use_avx, u8* out, u32 cap) {
    CpuStubBuf b = {out, 0, cap, false};
    u64 base_mask = (op.len == 0 || op.len >= 64) ? ~0ull : ((1ull << op.len) - 1ull);
    u8 stack_bytes = use_avx ? 32 : 16;

    if (op.is_insert) {
        // pushfq; push rax; push rcx; push rdx; sub rsp, stack_bytes
        cpu_stub_emit1(&b, 0x9c);
        cpu_stub_emit1(&b, 0x50);
        cpu_stub_emit1(&b, 0x51);
        cpu_stub_emit1(&b, 0x52);
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x83);
        cpu_stub_emit1(&b, 0xec);
        cpu_stub_emit1(&b, stack_bytes);

        cpu_patch_emit_ymm_rsp(&b, op.dst, false, use_avx);
        // mov rax, [rsp]
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x8b);
        cpu_stub_emit1(&b, 0x04);
        cpu_stub_emit1(&b, 0x24);

        if (op.src == op.dst) {
            // mov rcx, rax
            cpu_stub_emit1(&b, 0x48);
            cpu_stub_emit1(&b, 0x89);
            cpu_stub_emit1(&b, 0xc1);
        } else {
            cpu_patch_emit_movq_rcx_xmm(&b, op.src, use_avx);
        }

        if (op.idx != 0) {
            // shl rcx, idx
            cpu_stub_emit1(&b, 0x48);
            cpu_stub_emit1(&b, 0xc1);
            cpu_stub_emit1(&b, 0xe1);
            cpu_stub_emit1(&b, op.idx);
        }

        u64 mask = base_mask << op.idx;
        // movabs rdx, mask
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0xba);
        cpu_stub_emit8(&b, mask);
        // and rcx, rdx
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x21);
        cpu_stub_emit1(&b, 0xd1);
        // not rdx
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0xf7);
        cpu_stub_emit1(&b, 0xd2);
        // and rax, rdx
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x21);
        cpu_stub_emit1(&b, 0xd0);
        // or rax, rcx
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x09);
        cpu_stub_emit1(&b, 0xc8);

        // mov [rsp], rax
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x89);
        cpu_stub_emit1(&b, 0x04);
        cpu_stub_emit1(&b, 0x24);

        cpu_patch_emit_ymm_rsp(&b, op.dst, true, use_avx);

        // add rsp, stack_bytes; pop rdx; pop rcx; pop rax; popfq; ret
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x83);
        cpu_stub_emit1(&b, 0xc4);
        cpu_stub_emit1(&b, stack_bytes);
        cpu_stub_emit1(&b, 0x5a);
        cpu_stub_emit1(&b, 0x59);
        cpu_stub_emit1(&b, 0x58);
        cpu_stub_emit1(&b, 0x9d);
        cpu_stub_emit1(&b, 0xc3);
    } else {
        // EXTRQ: pushfq; push rax; push rdx; sub rsp, stack_bytes
        cpu_stub_emit1(&b, 0x9c);
        cpu_stub_emit1(&b, 0x50);
        cpu_stub_emit1(&b, 0x52);
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x83);
        cpu_stub_emit1(&b, 0xec);
        cpu_stub_emit1(&b, stack_bytes);

        cpu_patch_emit_ymm_rsp(&b, op.dst, false, use_avx);
        // mov rax, [rsp]
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x8b);
        cpu_stub_emit1(&b, 0x04);
        cpu_stub_emit1(&b, 0x24);

        if (op.idx != 0) {
            // shr rax, idx
            cpu_stub_emit1(&b, 0x48);
            cpu_stub_emit1(&b, 0xc1);
            cpu_stub_emit1(&b, 0xe8);
            cpu_stub_emit1(&b, op.idx);
        }
        if (base_mask != ~0ull) {
            // movabs rdx, base_mask; and rax, rdx
            cpu_stub_emit1(&b, 0x48);
            cpu_stub_emit1(&b, 0xba);
            cpu_stub_emit8(&b, base_mask);
            cpu_stub_emit1(&b, 0x48);
            cpu_stub_emit1(&b, 0x21);
            cpu_stub_emit1(&b, 0xd0);
        }

        // mov [rsp], rax
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x89);
        cpu_stub_emit1(&b, 0x04);
        cpu_stub_emit1(&b, 0x24);

        cpu_patch_emit_ymm_rsp(&b, op.dst, true, use_avx);

        // add rsp, stack_bytes; pop rdx; pop rax; popfq; ret
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x83);
        cpu_stub_emit1(&b, 0xc4);
        cpu_stub_emit1(&b, stack_bytes);
        cpu_stub_emit1(&b, 0x5a);
        cpu_stub_emit1(&b, 0x58);
        cpu_stub_emit1(&b, 0x9d);
        cpu_stub_emit1(&b, 0xc3);
    }

    return b.overflow ? 0 : b.n;
}

// Emits a native Pattern-1 CLZERO loop stub: zeroes 64-byte aligned cache lines strictly forward,
// advances RAX by 64 per iteration, leaves RAX and RFLAGS identical to `add rax, 64; cmp rax, rEnd; jb`,
// and preserves all other registers (including full 256-bit ymm0 when `use_avx`).
static inline u32 cpu_patch_emit_clzero_pat1_stub(const CpuPatchClzeroPat1& op, bool use_avx, u8* out,
                                                  u32 cap) {
    if (op.end_reg == 0 || op.end_reg == 4 || op.end_reg > 15)
        return 0;
    CpuStubBuf b = {out, 0, cap, false};
    u8 tmp = op.end_reg != 1 ? 1 : 2; // RCX or RDX

    if (use_avx) {
        // sub rsp, 32; vmovdqu [rsp], ymm0; vpxor xmm0, xmm0, xmm0; push rTmp
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x83);
        cpu_stub_emit1(&b, 0xec);
        cpu_stub_emit1(&b, 0x20);
        cpu_patch_emit_ymm_rsp(&b, 0, false, true);
        cpu_stub_emit1(&b, 0xc5);
        cpu_stub_emit1(&b, 0xf9);
        cpu_stub_emit1(&b, 0xef);
        cpu_stub_emit1(&b, 0xc0);
        cpu_stub_emit1(&b, (u8)(0x50 + tmp));

        u32 loop_off = b.n;
        // mov rTmp, rax; and rTmp, -64
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x89);
        cpu_stub_emit1(&b, (u8)(0xc0 | tmp));
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x83);
        cpu_stub_emit1(&b, (u8)(0xe0 | tmp));
        cpu_stub_emit1(&b, 0xc0);
        // vmovdqa [rTmp], ymm0; vmovdqa [rTmp + 32], ymm0
        cpu_stub_emit1(&b, 0xc5);
        cpu_stub_emit1(&b, 0xfd);
        cpu_stub_emit1(&b, 0x7f);
        cpu_stub_emit1(&b, tmp);
        cpu_stub_emit1(&b, 0xc5);
        cpu_stub_emit1(&b, 0xfd);
        cpu_stub_emit1(&b, 0x7f);
        cpu_stub_emit1(&b, (u8)(0x40 | tmp));
        cpu_stub_emit1(&b, 0x20);
        // add rax, 64; cmp rax, rEnd; jb loop_off
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x83);
        cpu_stub_emit1(&b, 0xc0);
        cpu_stub_emit1(&b, 0x40);
        cpu_stub_emit1(&b, (u8)(0x48 | ((op.end_reg & 8) ? 4 : 0)));
        cpu_stub_emit1(&b, 0x39);
        cpu_stub_emit1(&b, (u8)(0xc0 | ((op.end_reg & 7) << 3)));
        s32 rel = (s32)loop_off - (s32)(b.n + 2);
        if (rel < -128 || rel > 127)
            return 0;
        cpu_stub_emit1(&b, 0x72);
        cpu_stub_emit1(&b, (u8)(s8)rel);

        // pop rTmp; vmovdqu ymm0, [rsp]; lea rsp, [rsp + 32]; ret (all flag-preserving)
        cpu_stub_emit1(&b, (u8)(0x58 + tmp));
        cpu_patch_emit_ymm_rsp(&b, 0, true, true);
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x8d);
        cpu_stub_emit1(&b, 0x64);
        cpu_stub_emit1(&b, 0x24);
        cpu_stub_emit1(&b, 0x20);
        cpu_stub_emit1(&b, 0xc3);
    } else {
        u8 zero = 2;
        if (zero == tmp || zero == op.end_reg)
            zero = 8;
        if (zero == op.end_reg)
            zero = 9;
        // push rTmp; push rZero; xor rZero_32, rZero_32
        cpu_stub_emit1(&b, (u8)(0x50 + tmp));
        if (zero >= 8)
            cpu_stub_emit1(&b, 0x41);
        cpu_stub_emit1(&b, (u8)(0x50 + (zero & 7)));
        if (zero >= 8)
            cpu_stub_emit1(&b, 0x45);
        cpu_stub_emit1(&b, 0x31);
        cpu_stub_emit1(&b, (u8)(0xc0 | ((zero & 7) << 3) | (zero & 7)));

        u32 loop_off = b.n;
        // mov rTmp, rax; and rTmp, -64
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x89);
        cpu_stub_emit1(&b, (u8)(0xc0 | tmp));
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x83);
        cpu_stub_emit1(&b, (u8)(0xe0 | tmp));
        cpu_stub_emit1(&b, 0xc0);
        // 8x mov qword ptr [rTmp + off], rZero
        u8 rex = (u8)(0x48 | (zero >= 8 ? 4 : 0));
        u8 z_lo = zero & 7;
        for (u32 off = 0; off < 64; off += 8) {
            cpu_stub_emit1(&b, rex);
            cpu_stub_emit1(&b, 0x89);
            if (off == 0) {
                cpu_stub_emit1(&b, (u8)((z_lo << 3) | tmp));
            } else {
                cpu_stub_emit1(&b, (u8)(0x40 | (z_lo << 3) | tmp));
                cpu_stub_emit1(&b, (u8)off);
            }
        }
        // add rax, 64; cmp rax, rEnd; jb loop_off
        cpu_stub_emit1(&b, 0x48);
        cpu_stub_emit1(&b, 0x83);
        cpu_stub_emit1(&b, 0xc0);
        cpu_stub_emit1(&b, 0x40);
        cpu_stub_emit1(&b, (u8)(0x48 | ((op.end_reg & 8) ? 4 : 0)));
        cpu_stub_emit1(&b, 0x39);
        cpu_stub_emit1(&b, (u8)(0xc0 | ((op.end_reg & 7) << 3)));
        s32 rel = (s32)loop_off - (s32)(b.n + 2);
        if (rel < -128 || rel > 127)
            return 0;
        cpu_stub_emit1(&b, 0x72);
        cpu_stub_emit1(&b, (u8)(s8)rel);

        // pop rZero; pop rTmp; ret (all flag-preserving)
        if (zero >= 8)
            cpu_stub_emit1(&b, 0x41);
        cpu_stub_emit1(&b, (u8)(0x58 + (zero & 7)));
        cpu_stub_emit1(&b, (u8)(0x58 + tmp));
        cpu_stub_emit1(&b, 0xc3);
    }

    return b.overflow ? 0 : b.n;
}

// --- trampoline pool & race-free site patching --------------------------------------------------------

struct CpuPatchSlab {
    u8* base;
    u32 used;
    u32 cap;
};

struct CpuPatchState {
    CpuPatchSlab slabs[CPU_PATCH_MAX_SLABS];
    u32 slab_count;
    const u8* sites[CPU_PATCH_SITES_CAP];
    u32 site_count;
    RUNTIME_FUNCTION* tables[CPU_PATCH_SITES_LIMIT]; // registered unwind entries (one per stub)
    u32 table_count;
    bool use_avx;
};

// Unwind data for a stub, so a fault inside it (a store of a CLZERO loop) can be walked out of: the
// title's exception handling and crash reports unwind from there. A stub's prologue is pushes and stack
// allocations only (pushfq, push reg, sub rsp, imm8) before its first other instruction; the AVX stub
// shapes interleave other instructions and are described by nothing here (production uses the SSE2/GPR
// shapes, see cpu_compat.cpp).
struct CpuStubUnwind {
    u8 codes[16][2]; // in prologue order: offset after the instruction, UnwindOp | OpInfo << 4
    u32 count;
    u32 prolog;
};

static inline void cpu_patch_stub_unwind(const u8* code, u32 len, CpuStubUnwind* uw) {
    const u8 k_push_nonvol = 0, k_alloc_small = 2;
    uw->count = 0;
    u32 i = 0;
    while (i < len && uw->count < 16 && i < 255) {
        u8 op = 0, info = 0;
        if (code[i] == 0x9c) { // pushfq: 8 bytes of stack
            i += 1;
            op = k_alloc_small;
            info = 0;
        } else if (code[i] >= 0x50 && code[i] <= 0x57) {
            info = (u8)(code[i] - 0x50);
            i += 1;
            op = k_push_nonvol;
        } else if (code[i] == 0x41 && i + 1 < len && code[i + 1] >= 0x50 && code[i + 1] <= 0x57) {
            info = (u8)(8 + code[i + 1] - 0x50);
            i += 2;
            op = k_push_nonvol;
        } else if (code[i] == 0x48 && i + 3 < len && code[i + 1] == 0x83 && code[i + 2] == 0xec &&
                   code[i + 3] && (code[i + 3] & 7) == 0 && code[i + 3] <= 128) {
            info = (u8)(code[i + 3] / 8 - 1);
            i += 4;
            op = k_alloc_small;
        } else {
            break;
        }
        uw->codes[uw->count][0] = (u8)i;
        uw->codes[uw->count][1] = (u8)(op | (info << 4));
        uw->count++;
    }
    uw->prolog = i;
}

static inline bool cpu_patch_rel32_ok(const u8* ip, const u8* target) {
    s64 disp = (s64)(uintptr_t)target - (s64)(uintptr_t)(ip + 5);
    return disp >= INT32_MIN && disp <= INT32_MAX;
}

static inline u32 cpu_patch_site_slot(const u8* ip) {
    return (u32)(((u64)(uintptr_t)ip * 0x9e3779b97f4a7c15ull) >> 52) & (CPU_PATCH_SITES_CAP - 1);
}

static inline bool cpu_patch_site_known(const CpuPatchState* st, const u8* ip) {
    if (!ip || !st->site_count)
        return false;
    u32 i = cpu_patch_site_slot(ip);
    for (u32 probe = 0; probe < CPU_PATCH_SITES_CAP; probe++) {
        const u8* cur = st->sites[i];
        if (!cur)
            return false;
        if (cur == ip)
            return true;
        i = (i + 1) & (CPU_PATCH_SITES_CAP - 1);
    }
    return false;
}

static inline bool cpu_patch_site_record(CpuPatchState* st, const u8* ip) {
    if (!ip || st->site_count >= CPU_PATCH_SITES_LIMIT)
        return false;
    u32 i = cpu_patch_site_slot(ip);
    for (u32 probe = 0; probe < CPU_PATCH_SITES_CAP; probe++) {
        if (!st->sites[i]) {
            st->sites[i] = ip;
            st->site_count++;
            return true;
        }
        if (st->sites[i] == ip)
            return true;
        i = (i + 1) & (CPU_PATCH_SITES_CAP - 1);
    }
    return false;
}

// Allocates a 64 KiB PAGE_EXECUTE_READ slab within +/-2 GiB of `ip`.
static inline u8* cpu_patch_alloc_slab_near(const u8* ip) {
    const uintptr_t gran = CPU_PATCH_SLAB_SIZE;
    const uintptr_t ip_addr = (uintptr_t)ip;
    const uintptr_t max_dist = 0x70000000ull;

    // Scan upward from ip + 64 KiB.
    uintptr_t hi = (UINTPTR_MAX - ip_addr > max_dist) ? (ip_addr + max_dist) : (UINTPTR_MAX - gran);
    uintptr_t cur = ALIGN_UP(ip_addr + gran, gran);
    while (cur >= ip_addr && cur < hi) {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery((const void*)cur, &mbi, sizeof(mbi)))
            break;
        uintptr_t reg_base = (uintptr_t)mbi.BaseAddress;
        uintptr_t reg_end = reg_base + mbi.RegionSize;
        if (mbi.State == MEM_FREE && mbi.RegionSize >= gran) {
            uintptr_t cand = ALIGN_UP(reg_base > cur ? reg_base : cur, gran);
            if (cand >= reg_base && cand + gran <= reg_end && cpu_patch_rel32_ok(ip, (const u8*)cand)) {
                u8* mem = (u8*)VirtualAlloc((void*)cand, gran, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READ);
                if (mem)
                    return mem;
            }
        }
        if (reg_end <= cur)
            break;
        uintptr_t next = ALIGN_UP(reg_end, gran);
        if (next < reg_end)
            break;
        cur = next;
    }

    // Scan downward from ip - 64 KiB.
    uintptr_t lo = ip_addr > max_dist ? (ip_addr - max_dist) : gran;
    if (ip_addr >= gran * 2) {
        cur = ALIGN_DOWN(ip_addr, gran) - gran;
        while (cur >= lo) {
            MEMORY_BASIC_INFORMATION mbi = {};
            if (!VirtualQuery((const void*)cur, &mbi, sizeof(mbi)))
                break;
            uintptr_t reg_base = (uintptr_t)mbi.BaseAddress;
            uintptr_t reg_end = reg_base + mbi.RegionSize;
            if (mbi.State == MEM_FREE && mbi.RegionSize >= gran) {
                uintptr_t top = (cur + gran < reg_end) ? (cur + gran) : reg_end;
                if (top >= gran) {
                    uintptr_t cand = ALIGN_DOWN(top - gran, gran);
                    if (cand >= reg_base && cand + gran <= reg_end &&
                        cpu_patch_rel32_ok(ip, (const u8*)cand)) {
                        u8* mem =
                            (u8*)VirtualAlloc((void*)cand, gran, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READ);
                        if (mem)
                            return mem;
                    }
                }
            }
            if (reg_base <= lo || reg_base < gran)
                break;
            cur = ALIGN_DOWN(reg_base - 1, gran);
        }
    }
    return nullptr;
}

// Copies `stub_bytes` into an executable trampoline slab within +/-2 GiB of `ip`. Caller holds patch lock.
static inline const u8* cpu_patch_alloc_near(CpuPatchState* st, const u8* ip, const u8* stub_bytes,
                                             u32 stub_len) {
    if (!stub_bytes || !stub_len || stub_len > CPU_PATCH_SLAB_SIZE)
        return nullptr;
    u32 aligned = (u32)ALIGN_UP((u64)stub_len, 16) + 64; // with room for its unwind data
    CpuPatchSlab* chosen = nullptr;
    for (u32 i = 0; i < st->slab_count; i++) {
        CpuPatchSlab& s = st->slabs[i];
        if (s.used + aligned <= s.cap && cpu_patch_rel32_ok(ip, s.base + s.used)) {
            chosen = &s;
            break;
        }
    }
    if (!chosen) {
        if (st->slab_count >= CPU_PATCH_MAX_SLABS)
            return nullptr;
        u8* base = cpu_patch_alloc_slab_near(ip);
        if (!base)
            return nullptr;
        chosen = &st->slabs[st->slab_count++];
        chosen->base = base;
        chosen->used = 0;
        chosen->cap = CPU_PATCH_SLAB_SIZE;
    }
    u8* dst = chosen->base + chosen->used;
    // After the stub: its UNWIND_INFO (codes in reverse prologue order, an even count), then the
    // RUNTIME_FUNCTION naming both (it must stay valid while registered: the slab is never reused).
    CpuStubUnwind uw;
    cpu_patch_stub_unwind(stub_bytes, stub_len, &uw);
    u32 info_at = (u32)ALIGN_UP((u64)stub_len, 4);
    u32 info_len = 4 + 2 * (u32)ALIGN_UP((u64)uw.count, 2);
    u32 rf_at = info_at + info_len;
    u32 total = rf_at + (u32)sizeof(RUNTIME_FUNCTION);
    u32 total_aligned = (u32)ALIGN_UP((u64)total, 16);
    if (chosen->used + total_aligned > chosen->cap || st->table_count >= CPU_PATCH_SITES_LIMIT)
        return nullptr;
    DWORD old = 0;
    if (!VirtualProtect(dst, total, PAGE_EXECUTE_READWRITE, &old))
        return nullptr;
    memcpy(dst, stub_bytes, stub_len);
    u8* info = dst + info_at;
    memset(dst + stub_len, 0xcc, info_at - stub_len);
    info[0] = 1; // version 1, no flags
    info[1] = (u8)uw.prolog;
    info[2] = (u8)uw.count;
    info[3] = 0; // no frame register
    for (u32 k = 0; k < uw.count; k++) {
        info[4 + 2 * k] = uw.codes[uw.count - 1 - k][0];
        info[5 + 2 * k] = uw.codes[uw.count - 1 - k][1];
    }
    if (uw.count & 1)
        info[4 + 2 * uw.count] = info[5 + 2 * uw.count] = 0;
    RUNTIME_FUNCTION* rf = (RUNTIME_FUNCTION*)(dst + rf_at);
    rf->BeginAddress = (DWORD)(dst - chosen->base);
    rf->EndAddress = (DWORD)(dst + stub_len - chosen->base);
    rf->UnwindData = (DWORD)(info - chosen->base);
    VirtualProtect(dst, total, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), dst, stub_len);
    if (RtlAddFunctionTable(rf, 1, (DWORD64)(uintptr_t)chosen->base))
        st->tables[st->table_count++] = rf;
    chosen->used += total_aligned;
    return dst;
}

// Rewrites `[ip, ip + insn_len)` to `call rel32` + multi-byte NOP using the race-free two-IPI 0x06
// publish protocol. Caller holds the patch lock exclusively.
static inline bool cpu_patch_write_call(u8* ip, u32 insn_len, const u8* target) {
    if (insn_len < 5 || !cpu_patch_rel32_ok(ip, target))
        return false;
    s32 rel = (s32)((s64)(uintptr_t)target - (s64)(uintptr_t)(ip + 5));
    DWORD old = 0;
    if (!VirtualProtect(ip, insn_len, PAGE_EXECUTE_READWRITE, &old))
        return false;

    // Step 1: publish a 1-byte #UD (0x06, invalid in 64-bit mode) and serialize all cores.
    *(volatile u8*)ip = 0x06;
    FlushProcessWriteBuffers();

    // Step 2: write displacement and trailing NOP padding, then serialize all cores again.
    memcpy(ip + 1, &rel, 4);
    u32 pad = insn_len - 5;
    if (pad == 1) {
        ip[5] = 0x90;
    } else if (pad == 2) {
        ip[5] = 0x66;
        ip[6] = 0x90;
    } else if (pad == 7) {
        static const u8 k_nop7[7] = {0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00};
        memcpy(ip + 5, k_nop7, 7);
    } else if (pad > 0) {
        memset(ip + 5, 0x90, pad);
    }
    FlushProcessWriteBuffers();

    // Step 3: atomically publish 0xE8 (call rel32).
    *(volatile u8*)ip = 0xe8;
    VirtualProtect(ip, insn_len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), ip, insn_len);
    return true;
}

static inline void cpu_patch_destroy(CpuPatchState* st) {
    for (u32 i = 0; i < st->table_count; i++)
        RtlDeleteFunctionTable(st->tables[i]);
    for (u32 i = 0; i < st->slab_count; i++) {
        if (st->slabs[i].base)
            VirtualFree(st->slabs[i].base, 0, MEM_RELEASE);
    }
    memset(st, 0, sizeof(*st));
}
