// Console ID3D12Fence / ID3D12Fence1.
//
// Console fences keep their value in GPU-visible memory, whose address titles hand to command lists
// to signal and wait from the GPU. Each fence gets an 8-byte slot in blocks of title memory; the
// slot's address finds the fence again when a command list names it.

#include <stdlib.h>

#include "common/log.h"
#include "common/profile.h"
#include "gpu/gpu.h"
#include "gpu/page_tables.h"
#include "core/memory.h"
#include "hle/d3d12/counter_sync.h"
#include "hle/d3d12/d3d12_objects.h"
#include "hle/d3d12/d3d12_tables.h"
#include "hle/d3d12/texture_sync.h"
#include "hle/xmem/xmem.h"

#define FENCE_BLOCK_SIZE  MEM_PAGE_SIZE
#define FENCE_BLOCK_SLOTS (FENCE_BLOCK_SIZE / sizeof(u64))
#define FENCE_MAX_BLOCKS  8

struct FenceBlock {
    u64* memory;
    ConsoleFence* owners[FENCE_BLOCK_SLOTS]; // nullptr: free slot
};

static SRWLOCK g_fence_lock = SRWLOCK_INIT;
static FenceBlock* g_blocks[FENCE_MAX_BLOCKS];

// GPU work the CPU releases reads what the CPU wrote before: tiled memory, and descriptors the title
// wrote by memory after the work was submitted.
static void release_cpu_writes() {
    console_descriptor_sync_written();
    gpu_page_tables_release();
    texture_sync_note_release();
}

// Same release for a queue submission whose work has not reached `desktop` yet: GPU-side page-table
// wait avoids blocking the submitting thread on gpu_queue_wait(g_pt.slot).
static void release_cpu_writes_for_queue(ID3D12CommandQueue* desktop) {
    console_descriptor_sync_written();
    if (desktop)
        gpu_page_tables_submit(desktop);
    else
        gpu_page_tables_release();
    texture_sync_note_release();
}

static u64 fence_memory_attributes() {
    return xmem_d3d_attributes(XMEM_D3D_OBJECT_RESOURCE, XMEM_TYPE_GRAPHICS_CACHEABLE, FENCE_BLOCK_SIZE,
                               MEM_PAGE_SIZE, false);
}

// A free value slot, claimed for `fence`; nullptr if there's no memory.
static volatile u64* claim_slot(ConsoleFence* fence) {
    volatile u64* slot = nullptr;
    AcquireSRWLockExclusive(&g_fence_lock);
    for (u32 b = 0; b < FENCE_MAX_BLOCKS && !slot; b++) {
        if (!g_blocks[b]) {
            FenceBlock* block = (FenceBlock*)calloc(1, sizeof(FenceBlock));
            u64* memory = block ? (u64*)xmem_alloc(FENCE_BLOCK_SIZE, fence_memory_attributes()) : nullptr;
            if (!memory) {
                free(block);
                break;
            }
            block->memory = memory;
            InterlockedExchangePointer((void* volatile*)&g_blocks[b], block);
        }
        FenceBlock* block = g_blocks[b];
        for (u32 i = 0; i < FENCE_BLOCK_SLOTS; i++) {
            if (!block->owners[i]) {
                block->owners[i] = fence;
                slot = &block->memory[i];
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_fence_lock);
    return slot;
}

static void release_slot(volatile u64* slot) {
    AcquireSRWLockExclusive(&g_fence_lock);
    for (u32 b = 0; b < FENCE_MAX_BLOCKS && g_blocks[b]; b++) {
        u64 base = (u64)g_blocks[b]->memory;
        if ((u64)slot >= base && (u64)slot < base + FENCE_BLOCK_SIZE)
            g_blocks[b]->owners[((u64)slot - base) / sizeof(u64)] = nullptr;
    }
    ReleaseSRWLockExclusive(&g_fence_lock);
}

ConsoleFence* console_fence_at(u64 address) {
    if (!address || address % sizeof(u64) != 0)
        return nullptr;
    // Fence blocks are append-only and never freed: check ranges lock-free first so counter addresses
    // outside our fence blocks skip g_fence_lock completely.
    u32 hit_block = FENCE_MAX_BLOCKS;
    for (u32 b = 0; b < FENCE_MAX_BLOCKS; b++) {
        FenceBlock* blk = *(FenceBlock* volatile*)&g_blocks[b];
        if (!blk)
            break;
        u64 base = (u64)blk->memory;
        if (address >= base && address < base + FENCE_BLOCK_SIZE) {
            hit_block = b;
            break;
        }
    }
    if (hit_block == FENCE_MAX_BLOCKS)
        return nullptr;
    AcquireSRWLockShared(&g_fence_lock);
    FenceBlock* blk = g_blocks[hit_block];
    ConsoleFence* fence = blk->owners[(address - (u64)blk->memory) / sizeof(u64)];
    ReleaseSRWLockShared(&g_fence_lock);
    return fence;
}

// --- counters in title memory ------------------------------------------------------------------------
//
// Titles also keep their own 64-bit counters in GPU memory, which command lists write once work is
// done and wait on. Each gets a desktop fence on first use, kept for the process lifetime (titles
// use a fixed set of them).

#define COUNTER_CAPACITY 1024 // power of two

struct CounterFence {
    u64 address; // 0: free
    ID3D12Fence* fence;
    CounterTrapState trap;
};

static CounterFence g_counters[COUNTER_CAPACITY];
static u32 g_fence_to_counter[COUNTER_CAPACITY]; // idx + 1 into g_counters (0: free), append-only
static u32 g_active_counters[COUNTER_CAPACITY];  // indices into g_counters, length g_counter_count
static u32 g_counter_count = 0;

#define COUNTER_DEFER_GRACE_MS 15u
static PTP_TIMER g_defer_timer = nullptr; // protected by g_fence_lock exclusive
static bool g_defer_timer_armed = false;  // protected by g_fence_lock exclusive

static u32 counter_hash(u64 address) {
    return (u32)((address >> 3) * 0x9E3779B97F4A7C15ull >> 54) & (COUNTER_CAPACITY - 1);
}

static u32 fence_ptr_hash(ID3D12Fence* fence) {
    return (u32)(((u64)(uintptr_t)fence >> 4) * 0x9E3779B97F4A7C15ull >> 54) & (COUNTER_CAPACITY - 1);
}

// Lock-free lookup of a permanent CounterFence by its desktop ID3D12Fence*. Entries are published
// via release store after `fence` and `trap` are initialized.
static CounterFence* find_counter_by_fence_lockfree(ID3D12Fence* fence) {
    if (!fence)
        return nullptr;
    for (u32 i = fence_ptr_hash(fence), n = 0; n < COUNTER_CAPACITY;
         i = (i + 1) & (COUNTER_CAPACITY - 1), n++) {
        u32 entry = *(const volatile u32*)&g_fence_to_counter[i];
        if (!entry)
            return nullptr;
        CounterFence* c = &g_counters[entry - 1];
        if (*(ID3D12Fence* const volatile*)&c->fence == fence)
            return c;
    }
    return nullptr;
}

// Caller holds g_fence_lock (shared or exclusive).
static CounterFence* find_counter(u64 address) {
    for (u32 i = counter_hash(address), n = 0; n < COUNTER_CAPACITY;
         i = (i + 1) & (COUNTER_CAPACITY - 1), n++) {
        if (g_counters[i].address == address || g_counters[i].address == 0)
            return &g_counters[i];
    }
    return nullptr;
}

ID3D12Fence* console_sync_fence(u64 address) {
    if (ConsoleFence* fence = console_fence_at(address))
        return fence->desktop;
    if (!address || address % sizeof(u64))
        return nullptr;
    // Counter fences are permanent for the process lifetime and published via release store on
    // `address` after `fence` is initialized, so steady-state lookups are lock-free.
    for (u32 i = counter_hash(address), n = 0; n < COUNTER_CAPACITY;
         i = (i + 1) & (COUNTER_CAPACITY - 1), n++) {
        u64 a = (u64) * (const volatile LONG64*)&g_counters[i].address;
        if (a == address)
            return *(ID3D12Fence* const volatile*)&g_counters[i].fence; // read after the address
        if (a == 0)
            break;
    }

    // The counter's current value starts the fence; GPU-visible memory is mapped and readable. CPU
    // stores to it signal the fence while GPU work waits for it (console_counter_wait).
    u64 desktop;
    if (!console_translate_coherent(address, sizeof(u64), &desktop))
        return nullptr;
    ID3D12Fence* fence = nullptr;
    AcquireSRWLockExclusive(&g_fence_lock);
    CounterFence* c = find_counter(address);
    if (c && c->address == address) {
        fence = c->fence;
    } else if (c && g_counter_count < COUNTER_CAPACITY / 2) {
        if (SUCCEEDED(gpu_device()->CreateFence(*(volatile u64*)address, D3D12_FENCE_FLAG_NONE,
                                                IID_PPV_ARGS(&fence)))) {
            c->fence = fence;
            c->trap = {};
            u32 idx = (u32)(c - g_counters);
            g_active_counters[g_counter_count++] = idx;
            for (u32 i = fence_ptr_hash(fence), n = 0; n < COUNTER_CAPACITY;
                 i = (i + 1) & (COUNTER_CAPACITY - 1), n++) {
                if (!g_fence_to_counter[i]) {
                    InterlockedExchange((volatile long*)&g_fence_to_counter[i], (LONG)(idx + 1));
                    break;
                }
            }
            InterlockedExchange64((volatile LONG64*)&c->address, (LONG64)address);
        }
    } else {
        LOG_W_ONCE("d3d12", "more than %u GPU counters; waits on 0x%llx are skipped", COUNTER_CAPACITY / 2,
                   address);
    }
    ReleaseSRWLockExclusive(&g_fence_lock);
    return fence;
}

// --- object ------------------------------------------------------------------------------------------

static const GUID* const k_fence_iids[] = {&__uuidof(ID3D12Object), &__uuidof(ID3D12DeviceChild),
                                           &__uuidof(ID3D12Pageable), &__uuidof(ID3D12Fence),
                                           &__uuidof(ID3D12Fence1)};

static void fence_destroy(void* object);

static const ConsoleClass k_fence_class = {"ID3D12Fence", k_fence_iids, ARRAY_COUNT(k_fence_iids),
                                           fence_destroy};

static void* const* g_fence_table = nullptr;

static void fence_destroy(void* object) {
    ConsoleFence* fence = (ConsoleFence*)object;
    if (fence->value)
        release_slot(fence->value);
}

static UINT64 WINAPI fence_get_completed_value(ConsoleFence* self) {
    return self->desktop->GetCompletedValue();
}

static HRESULT WINAPI fence_set_event_on_completion(ConsoleFence* self, UINT64 value, HANDLE event) {
    if (!event && prof_enabled()) {
        ProfActivityGuard act("fence_wait", value);
        u64 t0 = prof_now_qpc();
        HRESULT hr = self->desktop->SetEventOnCompletion(value, event);
        prof_record(PROF_FENCE_WAIT, prof_qpc_to_us(prof_now_qpc() - t0), value, "sync", "FenceWait");
        return hr;
    }
    if (event && prof_enabled())
        prof_note_fence_event(event, value);
    return self->desktop->SetEventOnCompletion(value, event);
}

static HRESULT WINAPI fence_signal(ConsoleFence* self, UINT64 value) {
    u64 prev = self->desktop->GetCompletedValue();
    if (prev != UINT64_MAX && value < prev)
        LOG_W("d3d12", "CPU signaled ConsoleFence desktop=0x%llx addr=0x%llx backwards: %llu -> %llu",
              (unsigned long long)(uintptr_t)self->desktop, (unsigned long long)(uintptr_t)self->value,
              (unsigned long long)prev, (unsigned long long)value);
    *self->value = value;
    release_cpu_writes();
    return self->desktop->Signal(value);
}

HRESULT console_fence_signal_cpu(ConsoleFence* fence, u64 value) {
    return fence_signal(fence, value);
}

static D3D12_FENCE_FLAGS WINAPI fence_get_creation_flags(ConsoleFence* self) {
    return self->desktop->GetCreationFlags();
}

static UINT64 WINAPI fence_get_gpu_address_x(ConsoleFence* self) {
    return (u64)self->value;
}

static const ConsoleEntry k_fence_impl[] = {
    CONSOLE_ENTRY(8, fence_get_completed_value),
    CONSOLE_ENTRY(9, fence_set_event_on_completion),
    CONSOLE_ENTRY(10, fence_signal),
    CONSOLE_ENTRY(11, fence_get_creation_flags),
    CONSOLE_ENTRY(12, fence_get_gpu_address_x),
};

// The counter's trap is no longer needed: release it. Every store to a trapped page costs two
// exceptions, and the title's memory around a counter may be anything later, so traps last only
// while GPU work waits without a covering GPU signal. g_fence_lock held exclusively.
static void release_trap_locked(CounterFence* c) {
    if (c->trap.trapped) {
        mem_untrap_stores((const void*)c->address, sizeof(u64));
        c->trap.trapped = false;
    }
}

static void set_defer_timer_ms(u32 ms) {
    LONGLONG due = -(LONGLONG)ms * 10000ll;
    FILETIME ft;
    ft.dwLowDateTime = (DWORD)due;
    ft.dwHighDateTime = (DWORD)((ULONGLONG)due >> 32);
    SetThreadpoolTimer(g_defer_timer, &ft, 0, 2);
}

static void CALLBACK on_defer_timer(PTP_CALLBACK_INSTANCE, void*, PTP_TIMER) {
    AcquireSRWLockExclusive(&g_fence_lock);
    u64 now_ms = GetTickCount64();
    bool any_pending = false;
    for (u32 i = 0; i < g_counter_count; i++) {
        CounterFence* c = &g_counters[g_active_counters[i]];
        if (!c->trap.trap_deferred)
            continue;
        if (!mem_is_mapped((const void*)c->address, sizeof(u64))) {
            c->trap.trap_deferred = false;
            release_trap_locked(c);
            continue;
        }
        u64 comp = c->fence->GetCompletedValue();
        u64 now = (comp != UINT64_MAX && comp >= c->trap.waited) ? comp : *(volatile u64*)c->address;
        CounterWaitAction act = counter_deferred_check(&c->trap, comp, now, now_ms, COUNTER_DEFER_GRACE_MS);
        if (act.signal_cpu_writes) {
            release_cpu_writes();
            c->fence->Signal(now);
            comp = now;
        }
        if (act.arm_trap) {
            mem_trap_stores((const void*)c->address, sizeof(u64));
            c->trap.trapped = true;
            // Re-read after arming the trap so a store racing with mem_trap_stores isn't missed.
            now = *(volatile u64*)c->address;
            CounterWaitAction post = counter_store_decide(&c->trap, comp, now);
            if (post.signal_cpu_writes) {
                release_cpu_writes();
                c->fence->Signal(now);
            }
            if (post.untrap)
                release_trap_locked(c);
        } else if (act.untrap) {
            release_trap_locked(c);
        }
        if (c->trap.trap_deferred)
            any_pending = true;
    }
    if (any_pending) {
        set_defer_timer_ms(COUNTER_DEFER_GRACE_MS);
    } else {
        g_defer_timer_armed = false;
    }
    ReleaseSRWLockExclusive(&g_fence_lock);
}

static bool ensure_defer_timer_armed_locked() {
    if (!g_defer_timer)
        g_defer_timer = CreateThreadpoolTimer(on_defer_timer, nullptr, nullptr);
    if (!g_defer_timer)
        return false;
    if (!g_defer_timer_armed) {
        g_defer_timer_armed = true;
        set_defer_timer_ms(COUNTER_DEFER_GRACE_MS);
    }
    return true;
}

void console_counter_note_gpu_signal(ID3D12Fence* fence, u64 value) {
    CounterFence* c = find_counter_by_fence_lockfree(fence);
    if (!c)
        return;
    if (value <= *(const volatile u64*)&c->trap.gpu_signaled && !*(const volatile bool*)&c->trap.trapped &&
        !*(const volatile bool*)&c->trap.trap_deferred)
        return;
    AcquireSRWLockExclusive(&g_fence_lock);
    if (counter_gpu_signal_note(&c->trap, value))
        release_trap_locked(c);
    ReleaseSRWLockExclusive(&g_fence_lock);
}

// GPU work on a queue waits for the counter at `address` to reach `value`. Titles release such work
// by storing the value from the CPU, which the trap reports (on_counter_store); trapped before the
// counter is read, so no store is missed.
bool console_counter_wait_submit(u64 address, u64 value, ID3D12CommandQueue* desktop) {
    bool released_pt = false;
    AcquireSRWLockExclusive(&g_fence_lock);
    CounterFence* c = find_counter(address);
    ID3D12Fence* fence = c && c->address == address ? c->fence : nullptr;
    if (fence) {
        bool other_waiter = c->trap.trapped || c->trap.trap_deferred;
        u64 comp = fence->GetCompletedValue();
        u64 now = (comp != UINT64_MAX && comp >= value) ? comp : *(volatile u64*)address;
        CounterWaitAction act = counter_wait_decide(&c->trap, value, comp, now, GetTickCount64());
        if (act.signal_cpu_writes) {
            release_cpu_writes_for_queue(other_waiter ? nullptr : desktop);
            released_pt = true;
            fence->Signal(now);
            comp = now;
        }
        if (act.defer_trap && !ensure_defer_timer_armed_locked()) {
            c->trap.trap_deferred = false;
            act.arm_trap = true;
        }
        if (act.arm_trap) {
            mem_trap_stores((const void*)address, sizeof(u64));
            c->trap.trapped = true;
            // Re-read after arming the trap so a store racing with mem_trap_stores isn't missed.
            now = *(volatile u64*)address;
            CounterWaitAction post = counter_store_decide(&c->trap, comp, now);
            if (post.signal_cpu_writes) {
                release_cpu_writes_for_queue(other_waiter ? nullptr : desktop);
                released_pt = true;
                fence->Signal(now);
            }
            if (post.untrap)
                release_trap_locked(c);
        } else if (act.untrap) {
            release_trap_locked(c);
        }
    }
    ReleaseSRWLockExclusive(&g_fence_lock);
    return released_pt;
}

void console_counter_wait(u64 address, u64 value) {
    (void)console_counter_wait_submit(address, value, nullptr);
}

// A CPU store into a counter GPU work waits on: the counter's fence follows it.
static void on_counter_store(u64 base, u64) {
    AcquireSRWLockExclusive(&g_fence_lock);
    CounterFence* c = find_counter(base);
    if (c && c->address == base) {
        u64 value = *(volatile u64*)base;
        u64 comp = c->fence->GetCompletedValue();
        CounterWaitAction act = counter_store_decide(&c->trap, comp, value);
        if (act.signal_cpu_writes) {
            release_cpu_writes();
            c->fence->Signal(value);
        }
        if (act.untrap)
            release_trap_locked(c);
    }
    ReleaseSRWLockExclusive(&g_fence_lock);
}

void console_fences_dump() {
    bool locked = TryAcquireSRWLockShared(&g_fence_lock) != 0;
    LOG_I("d3d12", "---- console fences/counters%s (counters=%u) ----",
          locked ? "" : " (g_fence_lock held)", g_counter_count);
    if (locked) {
        u32 live_fences = 0;
        u32 mismatched = 0;
        for (u32 b = 0; b < FENCE_MAX_BLOCKS && g_blocks[b]; b++) {
            FenceBlock* block = g_blocks[b];
            for (u32 i = 0; i < FENCE_BLOCK_SLOTS; i++) {
                ConsoleFence* f = block->owners[i];
                if (!f || !f->desktop)
                    continue;
                live_fences++;
                u64 comp = f->desktop->GetCompletedValue();
                u64 mem_val = f->value ? *f->value : 0;
                if (comp != mem_val)
                    mismatched++;
                LOG_I("d3d12", "  fence desktop=0x%llx addr=0x%llx completed=%llu mem=%llu",
                      (unsigned long long)(uintptr_t)f->desktop, (unsigned long long)(uintptr_t)f->value,
                      (unsigned long long)comp, (unsigned long long)mem_val);
            }
        }
        u32 stuck_counters = 0;
        for (u32 i = 0; i < COUNTER_CAPACITY; i++) {
            const CounterFence& c = g_counters[i];
            if (!c.address || !c.fence)
                continue;
            u64 comp = c.fence->GetCompletedValue();
            if (comp < c.trap.waited || c.trap.trapped)
                stuck_counters++;
            if (mem_is_mapped((const void*)c.address, sizeof(u64))) {
                u64 mem_val = *(volatile u64*)c.address;
                LOG_I("d3d12",
                      "  counter addr=0x%llx desktop=0x%llx completed=%llu waited=%llu gpu_sig=%llu mem=%llu "
                      "trapped=%d",
                      (unsigned long long)c.address, (unsigned long long)(uintptr_t)c.fence,
                      (unsigned long long)comp, (unsigned long long)c.trap.waited,
                      (unsigned long long)c.trap.gpu_signaled, (unsigned long long)mem_val,
                      (int)c.trap.trapped);
            } else {
                LOG_I("d3d12",
                      "  counter addr=0x%llx desktop=0x%llx completed=%llu waited=%llu gpu_sig=%llu "
                      "mem=<unmapped> trapped=%d",
                      (unsigned long long)c.address, (unsigned long long)(uintptr_t)c.fence,
                      (unsigned long long)comp, (unsigned long long)c.trap.waited,
                      (unsigned long long)c.trap.gpu_signaled, (int)c.trap.trapped);
            }
        }
        LOG_I("d3d12", "  live_fences=%u mismatched=%u stuck_or_trapped_counters=%u counters=%u", live_fences,
              mismatched, stuck_counters, g_counter_count);
        ReleaseSRWLockShared(&g_fence_lock);
    }
}

void console_fence_init() {
    mem_set_store_listener(on_counter_store);
    g_fence_table = console_build_table("ID3D12Fence", k_fence_entries, ARRAY_COUNT(k_fence_entries),
                                        k_fence_impl, ARRAY_COUNT(k_fence_impl));
}

HRESULT console_create_fence(ConsoleDevice* device, UINT64 initial_value, D3D12_FENCE_FLAGS flags, REFIID iid,
                             void** out) {
    const D3D12_FENCE_FLAGS desktop_flags =
        D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER | D3D12_FENCE_FLAG_NON_MONITORED;
    if (flags & ~desktop_flags)
        LOG_W("d3d12", "CreateFence: ignoring console fence flags 0x%x", flags & ~desktop_flags);

    ID3D12Fence1* desktop = nullptr;
    HRESULT hr = device->desktop->CreateFence(initial_value, flags & desktop_flags, IID_PPV_ARGS(&desktop));
    if (FAILED(hr)) {
        LOG_E("d3d12", "CreateFence(%llu, 0x%x) failed (0x%08lx)", initial_value, flags, (unsigned long)hr);
        return hr;
    }
    ConsoleFence* fence =
        (ConsoleFence*)console_alloc(sizeof(ConsoleFence), &k_fence_class, g_fence_table, desktop);
    fence->desktop = desktop;
    fence->value = claim_slot(fence);
    if (!fence->value) {
        LOG_E("d3d12", "CreateFence: no memory for the fence value");
        console_release(fence);
        return E_OUTOFMEMORY;
    }
    *fence->value = initial_value;
    return console_return(fence, iid, out);
}
