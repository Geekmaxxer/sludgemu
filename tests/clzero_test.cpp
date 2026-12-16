// Unit tests for bulk CLZERO loop emulation and consecutive-loop chaining (core/clzero_emu.h).

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "core/clzero_emu.h"
#include "core/cpu_patch.h"
#include "test.h"

static bool all_bytes_eq(const u8* p, usize n, u8 val) {
    for (usize i = 0; i < n; i++) {
        if (p[i] != val)
            return false;
    }
    return true;
}

// --- cpu_patch live-execution, guard-page, and multithreaded race tests ------------------------------

static void test_emit4(CpuStubBuf* b, u32 v) {
    if (b->n + 4 <= b->cap) {
        memcpy(b->p + b->n, &v, 4);
        b->n += 4;
    } else {
        b->overflow = true;
    }
}

static void test_emit_ymm_rbx(CpuStubBuf* b, u8 reg, u32 disp, bool is_load, bool use_avx) {
    u8 r_hi = (reg >> 3) & 1;
    u8 r_lo = reg & 7;
    u8 op = is_load ? 0x6f : 0x7f;
    u8 modrm = (u8)(0x83 | (r_lo << 3)); // [rbx + disp32]
    if (use_avx) {
        cpu_stub_emit1(b, 0xc4);
        cpu_stub_emit1(b, (u8)((r_hi ? 0x00 : 0x80) | 0x61));
        cpu_stub_emit1(b, 0x7e);
        cpu_stub_emit1(b, op);
        cpu_stub_emit1(b, modrm);
    } else {
        cpu_stub_emit1(b, 0xf3);
        if (r_hi)
            cpu_stub_emit1(b, 0x44);
        cpu_stub_emit1(b, 0x0f);
        cpu_stub_emit1(b, op);
        cpu_stub_emit1(b, modrm);
    }
    test_emit4(b, disp);
}

static void test_emit_ymm_rsp_disp(CpuStubBuf* b, u8 reg, u8 disp, bool is_load, bool use_avx) {
    u8 r_hi = (reg >> 3) & 1;
    u8 r_lo = reg & 7;
    u8 op = is_load ? 0x6f : 0x7f;
    u8 modrm = (u8)(0x44 | (r_lo << 3)); // [rsp + disp8]
    if (use_avx) {
        cpu_stub_emit1(b, 0xc4);
        cpu_stub_emit1(b, (u8)((r_hi ? 0x00 : 0x80) | 0x61));
        cpu_stub_emit1(b, 0x7e);
        cpu_stub_emit1(b, op);
        cpu_stub_emit1(b, modrm);
    } else {
        cpu_stub_emit1(b, 0xf3);
        if (r_hi)
            cpu_stub_emit1(b, 0x44);
        cpu_stub_emit1(b, 0x0f);
        cpu_stub_emit1(b, op);
        cpu_stub_emit1(b, modrm);
    }
    cpu_stub_emit1(b, 0x24);
    cpu_stub_emit1(b, disp);
}

static void test_emit_mov_reg_rbx(CpuStubBuf* b, u8 reg, u32 disp, bool load) {
    cpu_stub_emit1(b, (u8)(0x48 | ((reg & 8) ? 4 : 0)));
    cpu_stub_emit1(b, load ? 0x8b : 0x89);
    cpu_stub_emit1(b, (u8)(0x83 | ((reg & 7) << 3)));
    test_emit4(b, disp);
}

struct Sse4aLiveFrame {
    alignas(32) u64 dst_in[4];
    alignas(32) u64 src_in[4];
    alignas(32) u64 dst_out[4];
    alignas(32) u64 src_out[4];
    u64 flags_in;
    u64 flags_out;
    u64 gpr_out[3]; // rax, rcx, rdx
};

static u64 test_sse4a_ref(const CpuPatchSse4aImm& op, u64 dst_lo, u64 src_lo) {
    u64 mask = (op.len == 0 || op.len >= 64) ? ~0ull : ((1ull << op.len) - 1ull);
    if (!op.is_insert)
        return (dst_lo >> op.idx) & mask;
    u64 shifted = mask << op.idx;
    return (dst_lo & ~shifted) | ((src_lo << op.idx) & shifted);
}

static void test_run_sse4a_case(CpuPatchState* st, const u8* insn, u32 insn_len, bool use_avx) {
    CpuPatchSse4aImm op = {};
    CHECK(cpu_patch_decode_sse4a_imm(insn, insn + insn_len, &op));
    CHECK(op.insn_len == insn_len);

    u8 stub[128];
    u32 stub_len = cpu_patch_emit_sse4a_stub(op, use_avx, stub, sizeof(stub));
    CHECK(stub_len > 0 && stub_len <= sizeof(stub));

    u8* code = (u8*)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    CHECK(code != nullptr);
    if (!code || !stub_len) {
        if (code)
            VirtualFree(code, 0, MEM_RELEASE);
        return;
    }

    const u8* target = cpu_patch_alloc_near(st, code, stub, stub_len);
    CHECK(target != nullptr);

    CpuStubBuf b = {code, 0, 4096, false};
    // push rbx; mov rbx, rcx; sub rsp, 64
    cpu_stub_emit1(&b, 0x53);
    cpu_stub_emit1(&b, 0x48);
    cpu_stub_emit1(&b, 0x89);
    cpu_stub_emit1(&b, 0xcb);
    cpu_stub_emit1(&b, 0x48);
    cpu_stub_emit1(&b, 0x83);
    cpu_stub_emit1(&b, 0xec);
    cpu_stub_emit1(&b, 0x40);

    // Save caller's dst/src XMM/YMM (xmm6..15 are callee-saved on Win64).
    test_emit_ymm_rsp_disp(&b, op.dst, 0, false, use_avx);
    if (op.src != op.dst)
        test_emit_ymm_rsp_disp(&b, op.src, 32, false, use_avx);

    // Load test inputs into dst (and src if distinct).
    test_emit_ymm_rbx(&b, op.dst, (u32)offsetof(Sse4aLiveFrame, dst_in), true, use_avx);
    if (op.src != op.dst)
        test_emit_ymm_rbx(&b, op.src, (u32)offsetof(Sse4aLiveFrame, src_in), true, use_avx);

    // Load sentinel GPRs: rax, rcx, rdx.
    cpu_stub_emit1(&b, 0x48);
    cpu_stub_emit1(&b, 0xb8);
    cpu_stub_emit8(&b, 0x1122334455667788ull);
    cpu_stub_emit1(&b, 0x48);
    cpu_stub_emit1(&b, 0xb9);
    cpu_stub_emit8(&b, 0x2233445566778899ull);
    cpu_stub_emit1(&b, 0x48);
    cpu_stub_emit1(&b, 0xba);
    cpu_stub_emit8(&b, 0x33445566778899aaull);

    // Load preset RFLAGS: push qword ptr [rbx + flags_in]; popfq
    cpu_stub_emit1(&b, 0xff);
    cpu_stub_emit1(&b, 0xb3);
    test_emit4(&b, (u32)offsetof(Sse4aLiveFrame, flags_in));
    cpu_stub_emit1(&b, 0x9d);

    // Inline original SSE4a bytes, then patch them in place with cpu_patch_write_call.
    u32 site_off = b.n;
    for (u32 i = 0; i < insn_len; i++)
        cpu_stub_emit1(&b, insn[i]);

    // Capture RFLAGS: pushfq; pop qword ptr [rbx + flags_out]
    cpu_stub_emit1(&b, 0x9c);
    cpu_stub_emit1(&b, 0x8f);
    cpu_stub_emit1(&b, 0x83);
    test_emit4(&b, (u32)offsetof(Sse4aLiveFrame, flags_out));

    // Store sentinel GPRs.
    test_emit_mov_reg_rbx(&b, 0, (u32)offsetof(Sse4aLiveFrame, gpr_out) + 0, false);
    test_emit_mov_reg_rbx(&b, 1, (u32)offsetof(Sse4aLiveFrame, gpr_out) + 8, false);
    test_emit_mov_reg_rbx(&b, 2, (u32)offsetof(Sse4aLiveFrame, gpr_out) + 16, false);

    // Store dst (and src if distinct).
    test_emit_ymm_rbx(&b, op.dst, (u32)offsetof(Sse4aLiveFrame, dst_out), false, use_avx);
    if (op.src != op.dst)
        test_emit_ymm_rbx(&b, op.src, (u32)offsetof(Sse4aLiveFrame, src_out), false, use_avx);

    // Restore caller's XMM/YMM, vzeroupper (if AVX), add rsp, 64; pop rbx; ret.
    if (op.src != op.dst)
        test_emit_ymm_rsp_disp(&b, op.src, 32, true, use_avx);
    test_emit_ymm_rsp_disp(&b, op.dst, 0, true, use_avx);
    if (use_avx) {
        cpu_stub_emit1(&b, 0xc5);
        cpu_stub_emit1(&b, 0xf8);
        cpu_stub_emit1(&b, 0x77);
    }
    cpu_stub_emit1(&b, 0x48);
    cpu_stub_emit1(&b, 0x83);
    cpu_stub_emit1(&b, 0xc4);
    cpu_stub_emit1(&b, 0x40);
    cpu_stub_emit1(&b, 0x5b);
    cpu_stub_emit1(&b, 0xc3);

    CHECK(!b.overflow);
    CHECK(target && cpu_patch_write_call(code + site_off, insn_len, target));

    Sse4aLiveFrame f = {};
    f.dst_in[0] = 0xdeadbeefcafebabeull;
    f.dst_in[1] = 0x0123456789abcdefull;
    f.dst_in[2] = 0xaa55aa5511223344ull;
    f.dst_in[3] = 0x55aa55aa99887766ull;
    f.src_in[0] = 0xf0e1d2c3b4a59687ull;
    f.src_in[1] = 0x13579bdf2468ace0ull;
    f.src_in[2] = 0x7766554433221100ull;
    f.src_in[3] = 0x8899aabbccddeeffull;
    f.flags_in = 0x202ull | CLZERO_FLAG_CF | CLZERO_FLAG_AF | CLZERO_FLAG_SF | CLZERO_FLAG_OF;

    typedef void (*Sse4aFn)(Sse4aLiveFrame*);
    ((Sse4aFn)(void*)code)(&f);

    u64 src_lo = (op.src == op.dst) ? f.dst_in[0] : f.src_in[0];
    CHECK(f.dst_out[0] == test_sse4a_ref(op, f.dst_in[0], src_lo));
    CHECK(f.dst_out[1] == f.dst_in[1]);
    if (use_avx) {
        CHECK(f.dst_out[2] == f.dst_in[2]);
        CHECK(f.dst_out[3] == f.dst_in[3]);
    }
    if (op.src != op.dst) {
        CHECK(f.src_out[0] == f.src_in[0]);
        CHECK(f.src_out[1] == f.src_in[1]);
        if (use_avx) {
            CHECK(f.src_out[2] == f.src_in[2]);
            CHECK(f.src_out[3] == f.src_in[3]);
        }
    }
    CHECK((f.flags_out & CLZERO_ARITH_FLAGS) == (f.flags_in & CLZERO_ARITH_FLAGS));
    CHECK(f.gpr_out[0] == 0x1122334455667788ull);
    CHECK(f.gpr_out[1] == 0x2233445566778899ull);
    CHECK(f.gpr_out[2] == 0x33445566778899aaull);

    VirtualFree(code, 0, MEM_RELEASE);
}

struct ClzeroLiveFrame {
    alignas(32) u64 ymm0_in[4];
    alignas(32) u64 ymm0_out[4];
    u64 start;
    u64 limit;
    u64 rax_out;
    u64 end_out;
    u64 flags_out;
};

static void test_run_clzero_pat1_reg(CpuPatchState* st, u8 end_reg, bool use_avx, u8* buf, usize buf_len,
                                     usize start_off, usize limit_off, u64 exp_rax_off, u32 exp_flags_mask,
                                     u32 exp_flags_val, bool skip_fill = false) {
    u8 loop_bytes[12] = {
        0x0f,
        0x01,
        0xfc, // clzero
        0x48,
        0x83,
        0xc0,
        0x40, // add rax, 64
        (u8)(0x48 | ((end_reg & 8) ? 4 : 0)),
        0x39, // cmp rax, rEnd
        (u8)(0xc0 | ((end_reg & 7) << 3)),
        0x72,
        0xf4, // jb -12
    };
    CpuPatchClzeroPat1 op = {};
    CHECK(cpu_patch_decode_clzero_pat1(loop_bytes, loop_bytes + sizeof(loop_bytes), &op));
    CHECK(op.end_reg == end_reg && op.insn_len == 12);

    u8 stub[128];
    u32 stub_len = cpu_patch_emit_clzero_pat1_stub(op, use_avx, stub, sizeof(stub));
    CHECK(stub_len > 0 && stub_len <= sizeof(stub));

    u8* code = (u8*)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    CHECK(code != nullptr);
    if (!code || !stub_len) {
        if (code)
            VirtualFree(code, 0, MEM_RELEASE);
        return;
    }
    const u8* target = cpu_patch_alloc_near(st, code, stub, stub_len);
    CHECK(target != nullptr);

    // Use r12 as frame base (always distinct from end_reg if end_reg != 12; none of our test regs is 12).
    CpuStubBuf b = {code, 0, 4096, false};
    // push r12; push rbx; push r15; mov r12, rcx; sub rsp, 32
    cpu_stub_emit1(&b, 0x41);
    cpu_stub_emit1(&b, 0x54); // push r12
    cpu_stub_emit1(&b, 0x53); // push rbx
    cpu_stub_emit1(&b, 0x41);
    cpu_stub_emit1(&b, 0x57); // push r15
    cpu_stub_emit1(&b, 0x49);
    cpu_stub_emit1(&b, 0x89);
    cpu_stub_emit1(&b, 0xcc); // mov r12, rcx
    cpu_stub_emit1(&b, 0x48);
    cpu_stub_emit1(&b, 0x83);
    cpu_stub_emit1(&b, 0xec);
    cpu_stub_emit1(&b, 0x20); // sub rsp, 32

    if (use_avx) {
        // Load ymm0 from [r12 + ymm0_in]: C4 C1 7E 6F 84 24 <disp32> (B=0 -> r12!)
        cpu_stub_emit1(&b, 0xc4);
        cpu_stub_emit1(&b, 0xc1);
        cpu_stub_emit1(&b, 0x7e);
        cpu_stub_emit1(&b, 0x6f);
        cpu_stub_emit1(&b, 0x84);
        cpu_stub_emit1(&b, 0x24);
        test_emit4(&b, (u32)offsetof(ClzeroLiveFrame, ymm0_in));
    }

    // Load rax = [r12 + start], rEnd = [r12 + limit] (SIB 24 for r12!).
    cpu_stub_emit1(&b, 0x49);
    cpu_stub_emit1(&b, 0x8b);
    cpu_stub_emit1(&b, 0x84);
    cpu_stub_emit1(&b, 0x24);
    test_emit4(&b, (u32)offsetof(ClzeroLiveFrame, start));

    cpu_stub_emit1(&b, (u8)(0x49 | ((end_reg & 8) ? 4 : 0)));
    cpu_stub_emit1(&b, 0x8b);
    cpu_stub_emit1(&b, (u8)(0x84 | ((end_reg & 7) << 3)));
    cpu_stub_emit1(&b, 0x24);
    test_emit4(&b, (u32)offsetof(ClzeroLiveFrame, limit));

    u32 site_off = b.n;
    for (u32 i = 0; i < 12; i++)
        cpu_stub_emit1(&b, loop_bytes[i]);

    // Capture flags: pushfq; pop qword ptr [r12 + flags_out]
    cpu_stub_emit1(&b, 0x9c);
    cpu_stub_emit1(&b, 0x41);
    cpu_stub_emit1(&b, 0x8f);
    cpu_stub_emit1(&b, 0x84);
    cpu_stub_emit1(&b, 0x24);
    test_emit4(&b, (u32)offsetof(ClzeroLiveFrame, flags_out));

    // Store rax and rEnd.
    cpu_stub_emit1(&b, 0x49);
    cpu_stub_emit1(&b, 0x89);
    cpu_stub_emit1(&b, 0x84);
    cpu_stub_emit1(&b, 0x24);
    test_emit4(&b, (u32)offsetof(ClzeroLiveFrame, rax_out));

    cpu_stub_emit1(&b, (u8)(0x49 | ((end_reg & 8) ? 4 : 0)));
    cpu_stub_emit1(&b, 0x89);
    cpu_stub_emit1(&b, (u8)(0x84 | ((end_reg & 7) << 3)));
    cpu_stub_emit1(&b, 0x24);
    test_emit4(&b, (u32)offsetof(ClzeroLiveFrame, end_out));

    if (use_avx) {
        cpu_stub_emit1(&b, 0xc4);
        cpu_stub_emit1(&b, 0xc1);
        cpu_stub_emit1(&b, 0x7e);
        cpu_stub_emit1(&b, 0x7f);
        cpu_stub_emit1(&b, 0x84);
        cpu_stub_emit1(&b, 0x24);
        test_emit4(&b, (u32)offsetof(ClzeroLiveFrame, ymm0_out));
        cpu_stub_emit1(&b, 0xc5);
        cpu_stub_emit1(&b, 0xf8);
        cpu_stub_emit1(&b, 0x77); // vzeroupper
    }

    // add rsp, 32; pop r15; pop rbx; pop r12; ret
    cpu_stub_emit1(&b, 0x48);
    cpu_stub_emit1(&b, 0x83);
    cpu_stub_emit1(&b, 0xc4);
    cpu_stub_emit1(&b, 0x20);
    cpu_stub_emit1(&b, 0x41);
    cpu_stub_emit1(&b, 0x5f);
    cpu_stub_emit1(&b, 0x5b);
    cpu_stub_emit1(&b, 0x41);
    cpu_stub_emit1(&b, 0x5c);
    cpu_stub_emit1(&b, 0xc3);

    CHECK(!b.overflow);
    CHECK(target && cpu_patch_write_call(code + site_off, 12, target));

    if (!skip_fill)
        memset(buf, 0xA5, buf_len);
    ClzeroLiveFrame f = {};
    f.ymm0_in[0] = 0x1111222233334444ull;
    f.ymm0_in[1] = 0x5555666677778888ull;
    f.ymm0_in[2] = 0x9999aaaabbbbccccull;
    f.ymm0_in[3] = 0xddddeeeeffff0001ull;
    f.start = (u64)(uintptr_t)(buf + start_off);
    f.limit = (u64)(uintptr_t)(buf + limit_off);

    typedef void (*ClzeroFn)(ClzeroLiveFrame*);
    ((ClzeroFn)(void*)code)(&f);

    CHECK(f.rax_out == (u64)(uintptr_t)(buf + exp_rax_off));
    CHECK(f.end_out == f.limit);
    CHECK((f.flags_out & exp_flags_mask) == exp_flags_val);
    if (use_avx) {
        CHECK(f.ymm0_out[0] == f.ymm0_in[0]);
        CHECK(f.ymm0_out[1] == f.ymm0_in[1]);
        CHECK(f.ymm0_out[2] == f.ymm0_in[2]);
        CHECK(f.ymm0_out[3] == f.ymm0_in[3]);
    }
    VirtualFree(code, 0, MEM_RELEASE);
}

// Scoped VEH state for guard-page write-watch continuation test.
static u8* g_test_ro_page = nullptr;
static volatile long g_test_ro_hits = 0;

static LONG CALLBACK test_ro_veh(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        ep->ExceptionRecord->NumberParameters >= 2 && g_test_ro_page) {
        u64 addr = (u64)ep->ExceptionRecord->ExceptionInformation[1];
        u64 base = (u64)(uintptr_t)g_test_ro_page;
        if (addr >= base && addr < base + 4096) {
            DWORD old = 0;
            if (VirtualProtect(g_test_ro_page, 4096, PAGE_READWRITE, &old)) {
                InterlockedIncrement(&g_test_ro_hits);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// Scoped VEH state for multithreaded #UD patching race test.
static SRWLOCK g_race_lock = SRWLOCK_INIT;
static CpuPatchState g_race_state = {};
static u8* g_race_code_base = nullptr;
static usize g_race_code_size = 0;
static volatile long g_race_traps = 0;

static LONG CALLBACK test_race_veh(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    u8* ip = (u8*)ep->ContextRecord->Rip;
    if (!g_race_code_base || ip < g_race_code_base || ip + 3 > g_race_code_base + g_race_code_size)
        return EXCEPTION_CONTINUE_SEARCH;
    InterlockedIncrement(&g_race_traps);

    AcquireSRWLockExclusive(&g_race_lock);
    if (cpu_patch_site_known(&g_race_state, ip) && ip[0] == 0xe8) {
        ReleaseSRWLockExclusive(&g_race_lock);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    CpuPatchSse4aImm sop = {};
    if (cpu_patch_decode_sse4a_imm(ip, g_race_code_base + g_race_code_size, &sop)) {
        u8 stub[128];
        u32 slen = cpu_patch_emit_sse4a_stub(sop, g_race_state.use_avx, stub, sizeof(stub));
        const u8* tgt = slen ? cpu_patch_alloc_near(&g_race_state, ip, stub, slen) : nullptr;
        if (tgt && cpu_patch_write_call(ip, sop.insn_len, tgt)) {
            cpu_patch_site_record(&g_race_state, ip);
            ReleaseSRWLockExclusive(&g_race_lock);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    CpuPatchClzeroPat1 cop = {};
    if (cpu_patch_decode_clzero_pat1(ip, g_race_code_base + g_race_code_size, &cop)) {
        u8 stub[128];
        u32 slen = cpu_patch_emit_clzero_pat1_stub(cop, g_race_state.use_avx, stub, sizeof(stub));
        const u8* tgt = slen ? cpu_patch_alloc_near(&g_race_state, ip, stub, slen) : nullptr;
        if (tgt && cpu_patch_write_call(ip, cop.insn_len, tgt)) {
            cpu_patch_site_record(&g_race_state, ip);
            ReleaseSRWLockExclusive(&g_race_lock);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    ReleaseSRWLockExclusive(&g_race_lock);
    return EXCEPTION_CONTINUE_SEARCH;
}

struct RaceWorkerCtx {
    HANDLE start_event;
    u64 (*fn)(u64 x, u8* buf, u8* end);
    u32 id;
    volatile long* errors;
};

static DWORD WINAPI test_race_worker(void* param) {
    RaceWorkerCtx* ctx = (RaceWorkerCtx*)param;
    alignas(64) u8 buf[256];
    WaitForSingleObject(ctx->start_event, INFINITE);
    for (u32 i = 0; i < 50000; i++) {
        memset(buf, 0x5A, sizeof(buf));
        u64 x = 0x123456780000abcdull ^ ((u64)ctx->id << 40) ^ i;
        u64 got = ctx->fn(x, buf, buf + sizeof(buf));
        u64 exp = (x & ~0xffff0000ull) | 0xbeef0000ull;
        if (got != exp || !all_bytes_eq(buf, sizeof(buf), 0x00)) {
            InterlockedIncrement(ctx->errors);
            break;
        }
    }
    return 0;
}

static bool test_host_has_sse4a_or_clzero() {
    int r[4];
    __cpuid(r, 0x80000000);
    if ((u32)r[0] >= 0x80000001u) {
        __cpuid(r, 0x80000001);
        if (r[2] & (1 << 6))
            return true;
    }
    if ((u32)r[0] >= 0x80000008u) {
        __cpuid(r, 0x80000008);
        if (r[1] & 1)
            return true;
    }
    return false;
}

static void test_cpu_patch() {
    const bool has_avx = cpu_patch_host_has_avx();
    CpuPatchState st = {};

    // 1. Live SSE4a tests (both non-AVX SSE2 path and AVX path when supported):
    // Includes every encoding seen in titles so far + edge cases (dst==src, high regs, len==0, idx+len>64, EXTRQ).
    struct Sse4aCase {
        u8 bytes[8];
        u32 len;
    };
    static const Sse4aCase k_sse4a_cases[] = {
        {{0xf2, 0x0f, 0x78, 0xc1, 0x10, 0x10}, 6},       // INSERTQ xmm0, xmm1, 16, 16
        {{0xf2, 0x44, 0x0f, 0x78, 0xcf, 0x08, 0x00}, 7}, // INSERTQ xmm9, xmm7, 8, 0
        {{0xf2, 0x45, 0x0f, 0x78, 0xdc, 0x10, 0x10}, 7}, // INSERTQ xmm11, xmm12, 16, 16
        {{0xf2, 0x0f, 0x78, 0xc0, 0x08, 0x18}, 6},       // INSERTQ xmm0, xmm0, 8, 24 (dst==src)
        {{0xf2, 0x0f, 0x78, 0xe5, 0x10, 0x30}, 6},       // INSERTQ xmm4, xmm5, 16, 48
        {{0xf2, 0x41, 0x0f, 0x78, 0xd7, 0x00, 0x00}, 7}, // INSERTQ xmm2, xmm15, 0, 0 (len==0)
        {{0xf2, 0x41, 0x0f, 0x78, 0xde, 0x00, 0x10}, 7}, // INSERTQ xmm3, xmm14, 0, 16
        {{0xf2, 0x0f, 0x78, 0xca, 0x20, 0x30}, 6},       // INSERTQ xmm1, xmm2, 32, 48 (idx+len>64)
        {{0x66, 0x0f, 0x78, 0xc0, 0x10, 0x10}, 6},       // EXTRQ xmm0, 16, 16
        {{0x66, 0x41, 0x0f, 0x78, 0xc5, 0x08, 0x18}, 7}, // EXTRQ xmm13, 8, 24
        {{0x66, 0x0f, 0x78, 0xc7, 0x00, 0x00}, 6},       // EXTRQ xmm7, 0, 0
        {{0x66, 0x41, 0x0f, 0x78, 0xc0, 0x00, 0x0c}, 7}, // EXTRQ xmm8, 0, 12
    };
    for (u32 mode = 0; mode < (has_avx ? 2u : 1u); mode++) {
        bool use_avx = mode == 1;
        for (u32 i = 0; i < ARRAY_COUNT(k_sse4a_cases); i++)
            test_run_sse4a_case(&st, k_sse4a_cases[i].bytes, k_sse4a_cases[i].len, use_avx);
    }

    // 2. Pattern-1 CLZERO decoder rejects rEnd == RSP (4) and rEnd == RAX (0).
    {
        alignas(64) static const u8 k_rsp_end[12] = {
            0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x48, 0x39, 0xe0, 0x72, 0xf4, // cmp rax, rsp
        };
        CpuPatchClzeroPat1 bad = {};
        CHECK(!cpu_patch_decode_clzero_pat1(k_rsp_end, k_rsp_end + sizeof(k_rsp_end), &bad));
    }

    // 3. Live Pattern-1 CLZERO tests across rEnd registers, unaligned start, and single-line (AVX & GPR).
    alignas(64) u8 clz_buf[512];
    static const u8 k_end_regs[] = {10, 9, 8, 2, 1, 3, 15}; // R10, R9, R8, RDX, RCX, RBX, R15
    for (u32 mode = 0; mode < (has_avx ? 2u : 1u); mode++) {
        bool use_avx = mode == 1;
        for (u32 i = 0; i < ARRAY_COUNT(k_end_regs); i++) {
            test_run_clzero_pat1_reg(&st, k_end_regs[i], use_avx, clz_buf, sizeof(clz_buf), 64, 320, 320,
                                     CLZERO_ARITH_FLAGS, CLZERO_FLAG_ZF | CLZERO_FLAG_PF);
            CHECK(all_bytes_eq(clz_buf, 64, 0xA5));
            CHECK(all_bytes_eq(clz_buf + 64, 256, 0x00));
            CHECK(all_bytes_eq(clz_buf + 320, 192, 0xA5));
        }
        // Unaligned start (+17, limit +200 -> 3 lines [0..192) zeroed, RAX = +209).
        test_run_clzero_pat1_reg(&st, 10, use_avx, clz_buf, sizeof(clz_buf), 17, 200, 209,
                                 CLZERO_FLAG_CF | CLZERO_FLAG_ZF, 0);
        CHECK(all_bytes_eq(clz_buf, 192, 0x00));
        CHECK(all_bytes_eq(clz_buf + 192, 64, 0xA5));

        // Single-line (cur == limit -> 1 line zeroed, RAX = +64).
        test_run_clzero_pat1_reg(&st, 10, use_avx, clz_buf, sizeof(clz_buf), 64, 64, 128,
                                 CLZERO_FLAG_CF | CLZERO_FLAG_ZF, 0);
        CHECK(all_bytes_eq(clz_buf, 64, 0xA5));
        CHECK(all_bytes_eq(clz_buf + 64, 64, 0x00));
        CHECK(all_bytes_eq(clz_buf + 128, 64, 0xA5));
    }

    // 4. Live 5-loop chained sequence (29,696 B matching title state reset), all 5 loops patched in place.
    {
        static const u8 k_chain5_raw[] = {
            0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xd0, 0x72, 0xf4, 0x4c, 0x89, 0xd0, 0x49,
            0x81, 0xc2, 0x80, 0x1b, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xd0, 0x72, 0xf4, 0x4c, 0x89, 0xc8, 0x49,
            0x81, 0xc1, 0xc0, 0x0c, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xc8, 0x72, 0xf4, 0x4c, 0x89, 0xc0, 0x49,
            0x81, 0xc0, 0xc0, 0x0e, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xc0, 0x72, 0xf4, 0x48, 0x89, 0xd0, 0x48,
            0x81, 0xc2, 0x80, 0x03, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x48, 0x39, 0xd0, 0x72, 0xf4, 0xc3,
        };
        const usize total_len = 0x3980u + 0x1b80u + 0x0cc0u + 0x0ec0u + 0x0380u; // 29,696 B
        u8* code = (u8*)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        u8* raw = (u8*)VirtualAlloc(nullptr, total_len + 128, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(code != nullptr && raw != nullptr);
        if (code && raw) {
            // Wrapper: mov rax, rcx (base); mov r10, rdx; call chain; ret
            // Expects args: rcx=base, rdx=base+0x3980, r8=r9_start, r9=r8_start? Simpler: pass u64 regs[5] in
            // rcx!
            CpuStubBuf b = {code, 0, 4096, false};
            // rcx = u64* args = {rax, r10, r9, r8, rdx}
            // mov rax, [rcx+0]; mov r10, [rcx+8]; mov r9, [rcx+16]; mov r8, [rcx+24]; mov rdx, [rcx+32]
            cpu_stub_emit1(&b, 0x48);
            cpu_stub_emit1(&b, 0x8b);
            cpu_stub_emit1(&b, 0x01); // mov rax, [rcx]
            cpu_stub_emit1(&b, 0x4c);
            cpu_stub_emit1(&b, 0x8b);
            cpu_stub_emit1(&b, 0x51);
            cpu_stub_emit1(&b, 0x08);
            cpu_stub_emit1(&b, 0x4c);
            cpu_stub_emit1(&b, 0x8b);
            cpu_stub_emit1(&b, 0x49);
            cpu_stub_emit1(&b, 0x10);
            cpu_stub_emit1(&b, 0x4c);
            cpu_stub_emit1(&b, 0x8b);
            cpu_stub_emit1(&b, 0x41);
            cpu_stub_emit1(&b, 0x18);
            cpu_stub_emit1(&b, 0x48);
            cpu_stub_emit1(&b, 0x8b);
            cpu_stub_emit1(&b, 0x51);
            cpu_stub_emit1(&b, 0x20);
            u32 chain_off = b.n;
            for (usize i = 0; i < sizeof(k_chain5_raw); i++)
                cpu_stub_emit1(&b, k_chain5_raw[i]);
            CHECK(!b.overflow);

            for (u32 k = 0; k < 5; k++) {
                u8* site = code + chain_off + k * 32;
                CpuPatchClzeroPat1 op = {};
                CHECK(cpu_patch_decode_clzero_pat1(site, code + 4096, &op));
                u8 stub[128];
                u32 slen = cpu_patch_emit_clzero_pat1_stub(op, has_avx, stub, sizeof(stub));
                const u8* tgt = slen ? cpu_patch_alloc_near(&st, site, stub, slen) : nullptr;
                CHECK(tgt && cpu_patch_write_call(site, 12, tgt));
            }

            memset(raw, 0xA5, total_len + 128);
            u8* base = raw + 64;
            u64 args[5] = {
                (u64)(uintptr_t)base,
                (u64)(uintptr_t)(base + 0x3980),
                (u64)(uintptr_t)(base + 0x3980 + 0x1b80),
                (u64)(uintptr_t)(base + 0x3980 + 0x1b80 + 0x0cc0),
                (u64)(uintptr_t)(base + 0x3980 + 0x1b80 + 0x0cc0 + 0x0ec0),
            };
            typedef u64 (*ChainFn)(const u64*);
            u64 final_rax = ((ChainFn)(void*)code)(args);
            CHECK(final_rax == (u64)(uintptr_t)(base + total_len));
            CHECK(all_bytes_eq(raw, 64, 0xA5));
            CHECK(all_bytes_eq(base, total_len, 0x00));
            CHECK(all_bytes_eq(base + total_len, 64, 0xA5));
        }
        if (code)
            VirtualFree(code, 0, MEM_RELEASE);
        if (raw)
            VirtualFree(raw, 0, MEM_RELEASE);
    }

    // 5. Mid-loop PAGE_READONLY write-watch fault continuation test.
    {
        u8* pages = (u8*)VirtualAlloc(nullptr, 3 * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(pages != nullptr);
        if (pages) {
            memset(pages, 0x5A, 3 * 4096);
            DWORD old = 0;
            CHECK(VirtualProtect(pages + 4096, 4096, PAGE_READONLY, &old) != 0);
            g_test_ro_page = pages + 4096;
            InterlockedExchange(&g_test_ro_hits, 0);
            PVOID veh = AddVectoredExceptionHandler(1, test_ro_veh);
            CHECK(veh != nullptr);
            if (veh) {
                test_run_clzero_pat1_reg(&st, 10, has_avx, pages, 3 * 4096, 0, 3 * 4096, 3 * 4096,
                                         CLZERO_ARITH_FLAGS, CLZERO_FLAG_ZF | CLZERO_FLAG_PF, true);
                RemoveVectoredExceptionHandler(veh);
                CHECK(g_test_ro_hits == 1);
                CHECK(all_bytes_eq(pages, 3 * 4096, 0x00));
            }
            g_test_ro_page = nullptr;
            VirtualFree(pages, 0, MEM_RELEASE);
        }
    }

    // 6. Multithreaded live #UD race test (4 threads x 50,000 iterations hitting unpatched INSERTQ + CLZERO).
    {
        u8* code = (u8*)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        CHECK(code != nullptr);
        if (code) {
            // u64 fn(u64 x [rcx], u8* buf [rdx], u8* end [r8]):
            //   movq xmm0, rcx; mov r9d, 0xbeef; movq xmm1, r9; mov rax, rdx; mov r10, r8;
            //   insertq xmm0, xmm1, 16, 16;
            //   clzero; add rax, 64; cmp rax, r10; jb -12;
            //   movq rax, xmm0; ret
            static const u8 k_race_fn[] = {
                0x66, 0x48, 0x0f, 0x6e, 0xc1,             // movq xmm0, rcx
                0x41, 0xb9, 0xef, 0xbe, 0x00, 0x00,       // mov r9d, 0xbeef
                0x66, 0x49, 0x0f, 0x6e, 0xc9,             // movq xmm1, r9
                0x48, 0x89, 0xd0,                         // mov rax, rdx
                0x4d, 0x89, 0xc2,                         // mov r10, r8
                0xf2, 0x0f, 0x78, 0xc1, 0x10, 0x10,       // INSERTQ xmm0, xmm1, 16, 16
                0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, // clzero; add rax, 64
                0x4c, 0x39, 0xd0, 0x72, 0xf4,             // cmp rax, r10; jb -12
                0x66, 0x48, 0x0f, 0x7e, 0xc0,             // movq rax, xmm0
                0xc3,                                     // ret
            };
            memcpy(code, k_race_fn, sizeof(k_race_fn));
            DWORD old = 0;
            CHECK(VirtualProtect(code, 4096, PAGE_EXECUTE_READ, &old) != 0);
            FlushInstructionCache(GetCurrentProcess(), code, sizeof(k_race_fn));

            memset(&g_race_state, 0, sizeof(g_race_state));
            g_race_state.use_avx = has_avx;
            g_race_code_base = code;
            g_race_code_size = sizeof(k_race_fn);
            InterlockedExchange(&g_race_traps, 0);

            PVOID veh = AddVectoredExceptionHandler(1, test_race_veh);
            HANDLE start_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            CHECK(veh != nullptr && start_ev != nullptr);
            if (veh && start_ev) {
                volatile long errors = 0;
                HANDLE threads[4] = {};
                RaceWorkerCtx ctxs[4] = {};
                typedef u64 (*RaceFn)(u64, u8*, u8*);
                for (u32 t = 0; t < 4; t++) {
                    ctxs[t] = {start_ev, (RaceFn)(void*)code, t, &errors};
                    threads[t] = CreateThread(nullptr, 0, test_race_worker, &ctxs[t], 0, nullptr);
                    CHECK(threads[t] != nullptr);
                }
                SetEvent(start_ev);
                WaitForMultipleObjects(4, threads, TRUE, INFINITE);
                for (u32 t = 0; t < 4; t++)
                    if (threads[t])
                        CloseHandle(threads[t]);
                CHECK(errors == 0);
                if (!test_host_has_sse4a_or_clzero()) {
                    CHECK(g_race_traps >= 2 && g_race_traps <= 16);
                    CHECK(g_race_state.site_count == 2);
                } else {
                    CHECK(g_race_traps <= 16);
                }
            }
            if (veh)
                RemoveVectoredExceptionHandler(veh);
            if (start_ev)
                CloseHandle(start_ev);
            g_race_code_base = nullptr;
            g_race_code_size = 0;
            cpu_patch_destroy(&g_race_state);
            VirtualFree(code, 0, MEM_RELEASE);
        }
    }

    cpu_patch_destroy(&st);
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
    // Align static code blobs so .rdata layout shifts cannot make whole-loop tests straddle a 4 KiB
    // page boundary (cpu_emulate_clzero clamps lookahead to one page; Tests 12/13/15 test straddling).
    alignas(256) static const u8 k_chained5[] = {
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
    alignas(64) static const u8 k_pat2[] = {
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
    alignas(64) static const u8 k_pat1[] = {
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
            // Flags are the last completed compare's (rax=pages+4096 vs limit=pages+12288): below.
            CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == (CLZERO_FLAG_CF | CLZERO_FLAG_PF | CLZERO_FLAG_SF));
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
            // Flags are from the add r10, 64 immediately preceding the faulting clzero
            // (pages+4096 + 64 = pages+4160): no carry, positive, low byte 0x40 has odd parity,
            // so every arithmetic flag is clear -- unlike the previous compare (CF set).
            CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == 0);
            CHECK(all_bytes_eq(pages, 4096, 0x00));
            CHECK(all_bytes_eq(pages + 8192, 4096, 0x5A));
        }

        // 5c: Chained 2 loops where Loop 1 zeroes half of page 0 and Loop 2 hits guard page 1.
        alignas(64) static const u8 k_chained2[] = {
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

    // Test 7: Fault on the very first line: no iteration completes, so registers and the
    // arithmetic flags are exactly the entry ones, for both patterns.
    {
        u8* gp = (u8*)VirtualAlloc(nullptr, 2 * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(gp != nullptr);
        if (gp) {
            DWORD old = 0;
            memset(gp, 0x5A, 2 * 4096);
            CHECK(VirtualProtect(gp, 4096, PAGE_NOACCESS, &old) != 0);
            const u32 preset = CLZERO_FLAG_CF | CLZERO_FLAG_PF | CLZERO_FLAG_AF | CLZERO_FLAG_SF;
            {
                CONTEXT ctx = {};
                ctx.Rip = (DWORD64)k_pat1;
                ctx.Rax = (DWORD64)(gp + 100);
                ctx.R10 = (DWORD64)(gp + 8192);
                ctx.EFlags = preset | 0x200; // IF must survive the arith-flag writeback too
                u64 fault_addr = 0;
                CHECK(!cpu_emulate_clzero(&ctx, k_pat1, sizeof(k_pat1), &fault_addr));
                CHECK(fault_addr == (u64)(gp + 64));
                CHECK(ctx.Rip == (DWORD64)k_pat1);
                CHECK(ctx.Rax == (DWORD64)(gp + 100));
                CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == preset);
                CHECK((ctx.EFlags & 0x200) != 0);
                CHECK(all_bytes_eq(gp + 4096, 4096, 0x5A));
            }
            {
                CONTEXT ctx = {};
                ctx.Rip = (DWORD64)(k_pat2 + 7);
                ctx.Rax = (DWORD64)(gp + 100);
                ctx.R10 = (DWORD64)(gp + 100 + 64);
                ctx.R11 = (DWORD64)(gp + 8192);
                ctx.EFlags = preset;
                u64 fault_addr = 0;
                CHECK(!cpu_emulate_clzero(&ctx, k_pat2, sizeof(k_pat2), &fault_addr));
                CHECK(fault_addr == (u64)(gp + 64));
                CHECK(ctx.Rip == (DWORD64)(k_pat2 + 7));
                CHECK(ctx.Rax == (DWORD64)(gp + 100));
                CHECK(ctx.R10 == (DWORD64)(gp + 100 + 64));
                CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == preset);
            }
            VirtualFree(gp, 0, MEM_RELEASE);
        }
    }

    // Test 8: Loop crossing a page end into a guard page, aligned and unaligned: the completed
    // line(s) before the boundary stay zeroed, the fault is the first guard line with the exact
    // register/flag state of that iteration, and nothing past it is touched.
    {
        u8* pages = (u8*)VirtualAlloc(nullptr, 3 * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(pages != nullptr);
        if (pages) {
            DWORD old = 0;
            CHECK(VirtualProtect(pages + 4096, 4096, PAGE_NOACCESS, &old) != 0);
            memset(pages, 0x5A, 4096);
            memset(pages + 8192, 0x5A, 4096);
            {
                CONTEXT ctx = {};
                ctx.Rip = (DWORD64)k_pat1;
                ctx.Rax = (DWORD64)(pages + 4096 - 64);
                ctx.R10 = (DWORD64)(pages + 8192);
                u64 fault_addr = 0;
                CHECK(!cpu_emulate_clzero(&ctx, k_pat1, sizeof(k_pat1), &fault_addr));
                CHECK(fault_addr == (u64)(pages + 4096));
                CHECK(ctx.Rax == (DWORD64)(pages + 4096));
                CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) ==
                      (CLZERO_FLAG_CF | CLZERO_FLAG_PF | CLZERO_FLAG_SF));
                CHECK(all_bytes_eq(pages, 4032, 0x5A));
                CHECK(all_bytes_eq(pages + 4032, 64, 0x00));
                CHECK(all_bytes_eq(pages + 8192, 4096, 0x5A));
            }
            memset(pages, 0x5A, 4096);
            {
                CONTEXT ctx = {};
                ctx.Rip = (DWORD64)k_pat1;
                ctx.Rax = (DWORD64)(pages + 4096 - 17);
                ctx.R10 = (DWORD64)(pages + 8192);
                u64 fault_addr = 0;
                CHECK(!cpu_emulate_clzero(&ctx, k_pat1, sizeof(k_pat1), &fault_addr));
                CHECK(fault_addr == (u64)(pages + 4096));
                CHECK(ctx.Rax == (DWORD64)(pages + 4096 - 17 + 64));
                CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == (CLZERO_FLAG_CF | CLZERO_FLAG_SF));
                CHECK(all_bytes_eq(pages, 4032, 0x5A));
                CHECK(all_bytes_eq(pages + 4032, 64, 0x00));
                CHECK(all_bytes_eq(pages + 8192, 4096, 0x5A));
            }
            VirtualFree(pages, 0, MEM_RELEASE);
        }
    }

    // Test 9: Chained loops separated by a negative imm32 add (add rax, -64): sign extension in
    // both the lookahead and the interpretive execution.
    {
        alignas(64) static const u8 k_neg[] = {
            0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xd0, 0x72, 0xf4, // loop A (cmp rax, r10)
            0x48, 0x81, 0xc0, 0xc0, 0xff, 0xff, 0xff,                               // add rax, -64
            0x90,                                                                   // nop
            0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, 0x4c, 0x39, 0xd8, 0x72, 0xf4, // loop B (cmp rax, r11)
            0xc3,                                                                   // ret
        };
        u8* buf = (u8*)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(buf != nullptr);
        if (buf) {
            memset(buf, 0x5A, 4096);
            CONTEXT ctx = {};
            ctx.Rip = (DWORD64)k_neg;
            ctx.Rax = (DWORD64)buf;
            ctx.R10 = (DWORD64)(buf + 128);
            ctx.R11 = (DWORD64)(buf + 192);
            u64 fault_addr = 0;
            CHECK(cpu_emulate_clzero(&ctx, k_neg, sizeof(k_neg), &fault_addr));
            CHECK(ctx.Rip == (DWORD64)(k_neg + sizeof(k_neg) - 1));
            CHECK(ctx.Rax == (DWORD64)(buf + 192));
            CHECK(all_bytes_eq(buf, 192, 0x00));
            CHECK(all_bytes_eq(buf + 192, 64, 0x5A));
            CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == (CLZERO_FLAG_ZF | CLZERO_FLAG_PF));
            VirtualFree(buf, 0, MEM_RELEASE);
        }
    }

    // Test 10: Two chained Pattern-2 loops: loop B's mov/add doubles as the setup the
    // lookahead scans, and its lookbehind must match at its clzero.
    {
        alignas(64) static const u8 k_pat2x2[] = {
            0x4c, 0x89, 0xd0, 0x49, 0x83, 0xc2, 0x40, 0x0f, 0x01, 0xfc, 0x4d, 0x39, 0xda, 0x72,
            0xf1, // loop A: mov rax, r10; add r10, 64; clzero; cmp r10, r11; jb -15
            0x4c, 0x89, 0xc8, 0x49, 0x83, 0xc1, 0x40,       // mov rax, r9; add r9, 64
            0x0f, 0x01, 0xfc, 0x4d, 0x39, 0xc1, 0x72, 0xf1, // loop B: clzero; cmp r9, r8; jb -15
            0xc3,                                           // ret
        };
        u8* buf = (u8*)VirtualAlloc(nullptr, 8192 + 128, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(buf != nullptr);
        if (buf) {
            memset(buf, 0x5A, 8192 + 128);
            u8* base = buf + 64;
            CONTEXT ctx = {};
            ctx.Rip = (DWORD64)(k_pat2x2 + 7);
            ctx.Rax = (DWORD64)base;
            ctx.R10 = (DWORD64)(base + 64);
            ctx.R11 = (DWORD64)(base + 4096);
            ctx.R9 = (DWORD64)(base + 4096);
            ctx.R8 = (DWORD64)(base + 8192);
            u64 fault_addr = 0;
            CHECK(cpu_emulate_clzero(&ctx, k_pat2x2, sizeof(k_pat2x2), &fault_addr));
            CHECK(ctx.Rip == (DWORD64)(k_pat2x2 + sizeof(k_pat2x2) - 1));
            CHECK(all_bytes_eq(base, 8192, 0x00));
            CHECK(ctx.Rax == (DWORD64)(base + 8192 - 64));
            CHECK(ctx.R9 == (DWORD64)(base + 8192));
            CHECK(ctx.R10 == (DWORD64)(base + 4096));
            CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == (CLZERO_FLAG_ZF | CLZERO_FLAG_PF));
            VirtualFree(buf, 0, MEM_RELEASE);
        }
    }

    // Test 11: Pattern-2 overflow trap: first_addr + 64 wraps past UINT64_MAX (rP holds the
    // wrapped value). The bulk path must refuse and the interpretive path fault on line one.
    {
        CONTEXT ctx = {};
        ctx.Rip = (DWORD64)(k_pat2 + 7);
        ctx.Rax = UINT64_MAX - 32;
        ctx.R10 = 31; // (UINT64_MAX - 32) + 64, wrapped
        ctx.R11 = UINT64_MAX - 100;
        u64 fault_addr = 0;
        CHECK(!cpu_emulate_clzero(&ctx, k_pat2, sizeof(k_pat2), &fault_addr));
        CHECK(fault_addr == UINT64_MAX - 63);
        CHECK(ctx.Rip == (DWORD64)(k_pat2 + 7));
        CHECK(ctx.Rax == UINT64_MAX - 32);
        CHECK(ctx.R10 == 31);
    }

    // Test 12: Code straddling a protection boundary inside the image. The pattern-2 lookbehind
    // (and, in the second case, the pattern-1 tail) lies in an inaccessible page: speculation
    // must miss cleanly, emulation must stop at the fetch that crosses into the guard page, and
    // only the data line actually reached is zeroed. (Returning true here means "resume at
    // ctx.Rip", where native fetch faults as it should.)
    {
        u8* code = (u8*)VirtualAlloc(nullptr, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        u8* data = (u8*)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(code != nullptr && data != nullptr);
        if (code && data) {
            static const u8 pat2_tail[] = {0x4c, 0x89, 0xd0, 0x49, 0x83, 0xc2, 0x40, 0x0f,
                                           0x01, 0xfc, 0x4d, 0x39, 0xda, 0x72, 0xf1};
            memset(code, 0xCC, 8192);
            memcpy(code + 4096 - 4, pat2_tail, sizeof(pat2_tail)); // clzero at +4096+3, lookbehind crosses into page 0
            DWORD old = 0;
            CHECK(VirtualProtect(code, 4096, PAGE_NOACCESS, &old) != 0);
            memset(data, 0x5A, 4096);
            {
                CONTEXT ctx = {};
                ctx.Rip = (DWORD64)(code + 4096 + 3);
                ctx.Rax = (DWORD64)data;
                ctx.R10 = (DWORD64)(data + 64);
                ctx.R11 = (DWORD64)(data + 4096);
                u64 fault_addr = 0;
                CHECK(cpu_emulate_clzero(&ctx, code, 8192, &fault_addr));
                CHECK(ctx.Rip == (DWORD64)(code + 4096 - 4)); // jb target: the mov in the guard page
                CHECK(ctx.Rax == (DWORD64)data);
                CHECK(ctx.R10 == (DWORD64)(data + 64));
                CHECK((ctx.EFlags & CLZERO_FLAG_CF) != 0 && !(ctx.EFlags & CLZERO_FLAG_ZF));
                CHECK(all_bytes_eq(data, 64, 0x00));
                CHECK(all_bytes_eq(data + 64, 64, 0x5A));
            }
            CHECK(VirtualProtect(code, 4096, PAGE_READWRITE, &old) != 0);
            // Pattern-1 tail straddles into the next guard page: clzero + first add byte are
            // the last bytes of the readable page, the rest of the pattern is inaccessible.
            static const u8 pat1_head[] = {0x0f, 0x01, 0xfc, 0x48};
            static const u8 pat1_tail[] = {0x83, 0xc0, 0x40, 0x4c, 0x39, 0xd0, 0x72, 0xf4};
            memset(code, 0xCC, 8192);
            memcpy(code + 4096 - 4, pat1_head, sizeof(pat1_head));
            memcpy(code + 4096, pat1_tail, sizeof(pat1_tail));
            CHECK(VirtualProtect(code + 4096, 4096, PAGE_NOACCESS, &old) != 0);
            memset(data, 0x5A, 4096);
            {
                CONTEXT ctx = {};
                ctx.Rip = (DWORD64)(code + 4096 - 4);
                ctx.Rax = (DWORD64)data;
                ctx.R10 = (DWORD64)(data + 4096);
                u64 fault_addr = 0;
                CHECK(cpu_emulate_clzero(&ctx, code, 8192, &fault_addr));
                CHECK(ctx.Rip == (DWORD64)(code + 4096 - 1)); // fetch of the add crosses into the guard
                CHECK(all_bytes_eq(data, 64, 0x00));
                CHECK(all_bytes_eq(data + 64, 64, 0x5A));
            }
            VirtualFree(code, 0, MEM_RELEASE);
            VirtualFree(data, 0, MEM_RELEASE);
        }
    }

    // Test 13: CLZERO itself straddling a page boundary (both pages readable): pattern
    // matching is clamped to one page and misses, but the interpretive path still advances
    // line by line and completes the loop.
    {
        static const u8 tail[] = {0x01, 0xfc,                // clzero bytes 1..2 (byte 0 at page end)
                                  0x48, 0x83, 0xc0, 0x40,    // add rax, 64
                                  0x4c, 0x39, 0xd0,          // cmp rax, r10
                                  0x72, 0xf4,                // jb -12 (to the clzero above)
                                  0xc3};                     // ret
        u8* code = (u8*)VirtualAlloc(nullptr, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        u8* data = (u8*)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(code != nullptr && data != nullptr);
        if (code && data) {
            memset(code, 0xCC, 8192);
            code[4095] = 0x0f;
            memcpy(code + 4096, tail, sizeof(tail));
            memset(data, 0x5A, 4096);
            CONTEXT ctx = {};
            ctx.Rip = (DWORD64)(code + 4095);
            ctx.Rax = (DWORD64)data;
            ctx.R10 = (DWORD64)(data + 128);
            u64 fault_addr = 0;
            CHECK(cpu_emulate_clzero(&ctx, code, 8192, &fault_addr));
            CHECK(ctx.Rip == (DWORD64)(code + 4107));
            CHECK(ctx.Rax == (DWORD64)(data + 128));
            CHECK(all_bytes_eq(data, 128, 0x00));
            CHECK(all_bytes_eq(data + 128, 64, 0x5A));
            VirtualFree(code, 0, MEM_RELEASE);
            VirtualFree(data, 0, MEM_RELEASE);
        }
    }

    // Test 14: Pattern-2 partial fault flags come from the preceding add rP, 64, computed by
    // hand here: first = data+1, one page completes (done = 4096), so at the faulting clzero
    // rP goes data+4097 -> data+4161 (low byte 0x41: even parity -> PF; no carry/zero/sign).
    // The previous compare (data+4097 vs data+12288) would give CF|SF instead.
    {
        u8* pages = (u8*)VirtualAlloc(nullptr, 3 * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(pages != nullptr);
        if (pages) {
            DWORD old = 0;
            memset(pages, 0x5A, 3 * 4096);
            CHECK(VirtualProtect(pages + 4096, 4096, PAGE_NOACCESS, &old) != 0);
            CONTEXT ctx = {};
            ctx.Rip = (DWORD64)(k_pat2 + 7);
            ctx.Rax = (DWORD64)(pages + 1);
            ctx.R10 = (DWORD64)(pages + 1 + 64);
            ctx.R11 = (DWORD64)(pages + 12288);
            u64 fault_addr = 0;
            CHECK(!cpu_emulate_clzero(&ctx, k_pat2, sizeof(k_pat2), &fault_addr));
            CHECK(fault_addr == (u64)(pages + 4096));
            CHECK(ctx.Rip == (DWORD64)(k_pat2 + 7));
            CHECK(ctx.Rax == (DWORD64)(pages + 4097));
            CHECK(ctx.R10 == (DWORD64)(pages + 4161));
            CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == CLZERO_FLAG_PF);
            CHECK(all_bytes_eq(pages, 4096, 0x00));
            CHECK(all_bytes_eq(pages + 8192, 4096, 0x5A));
            VirtualFree(pages, 0, MEM_RELEASE);
        }
    }

    // Test 15: Bulk loop ending exactly on a page boundary before an inaccessible page: the
    // chaining lookahead starts at the page-aligned ip and must not touch the next page.
    {
        u8* code = (u8*)VirtualAlloc(nullptr, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        u8* data = (u8*)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(code != nullptr && data != nullptr);
        if (code && data) {
            memset(code, 0xCC, 8192);
            memcpy(code + 4096 - 12, k_pat1, 12); // the 12-byte pattern flush with the page end
            DWORD old = 0;
            CHECK(VirtualProtect(code + 4096, 4096, PAGE_NOACCESS, &old) != 0);
            memset(data, 0x5A, 4096);
            CONTEXT ctx = {};
            ctx.Rip = (DWORD64)(code + 4096 - 12);
            ctx.Rax = (DWORD64)data;
            ctx.R10 = (DWORD64)(data + 128);
            u64 fault_addr = 0;
            CHECK(cpu_emulate_clzero(&ctx, code, 8192, &fault_addr));
            CHECK(ctx.Rip == (DWORD64)(code + 4096));
            CHECK(ctx.Rax == (DWORD64)(data + 128));
            CHECK((ctx.EFlags & CLZERO_ARITH_FLAGS) == (CLZERO_FLAG_ZF | CLZERO_FLAG_PF));
            CHECK(all_bytes_eq(data, 128, 0x00));
            CHECK(all_bytes_eq(data + 128, 64, 0x5A));
            VirtualFree(code, 0, MEM_RELEASE);
            VirtualFree(data, 0, MEM_RELEASE);
        }
    }

    // --- Test 16+: In-place native patching for SSE4a and Pattern-1 CLZERO (core/cpu_patch.h) --------
    test_cpu_patch();
}
