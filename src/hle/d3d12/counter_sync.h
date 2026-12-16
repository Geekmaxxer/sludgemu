#pragma once

#include <stdint.h>
#include <d3d12.h>

#include "common/types.h"

// Tracks whether a GPU counter in title memory needs a CPU store trap (mem_trap_stores).
//
// Counters signaled by GPU command lists (Write64BitValueBottomOfPipeX -> LIST_SYNC_SIGNAL) do not
// need CPU store traps once their signal is queued on a desktop queue or in a console queue's
// backlog ahead of no wait on the same fence. Counters that have already been GPU-signaled also
// defer trap arming briefly (COUNTER_DEFER_GRACE_MS) when a wait arrives ahead of the producer
// queue's signal, avoiding VirtualProtect / single-step storms on packed GPU-counter pages while
// remaining deadlock-free if a previously GPU-signaled counter is ever CPU-signaled later. Pure
// state transitions live here so they are unit tested without a D3D12 device.

struct CounterTrapState {
    u64 waited;            // highest value queued GPU work waits for
    u64 gpu_signaled;      // highest value covered by a queued LIST_SYNC_SIGNAL
    u64 deferred_since_ms; // GetTickCount64() when trap arming was first deferred
    bool trapped;          // CPU stores to the counter's host page are currently trapped
    bool trap_deferred;    // GPU-signaled counter waiting briefly for LIST_SYNC_SIGNAL before trapping
};

struct CounterWaitAction {
    bool signal_cpu_writes; // mem_val > completed && mem_val > gpu_signaled: release CPU writes & signal
    bool arm_trap;          // arm mem_trap_stores immediately
    bool defer_trap;        // defer mem_trap_stores for COUNTER_DEFER_GRACE_MS
    bool untrap;            // trapped && effective progress >= waited (or device removed)
};

// Decides what console_counter_wait_submit must do after reading `completed`
// (fence->GetCompletedValue()) and `mem_val` (*(volatile u64*)address). Advances `state->waited`
// when a CPU trap (immediate or deferred) is needed.
inline CounterWaitAction counter_wait_decide(CounterTrapState* state, u64 value, u64 completed, u64 mem_val,
                                             u64 now_ms) {
    CounterWaitAction act = {};
    if (completed == UINT64_MAX) {
        state->trap_deferred = false;
        act.untrap = state->trapped;
        return act;
    }
    if (completed >= value) {
        if (completed >= state->waited)
            state->trap_deferred = false;
        act.untrap = state->trapped && completed >= state->waited;
        return act;
    }
    u64 effective = completed;
    if (mem_val > completed && mem_val > state->gpu_signaled) {
        act.signal_cpu_writes = true;
        effective = mem_val;
    }
    if (value > effective && value > state->gpu_signaled) {
        if (value > state->waited)
            state->waited = value;
        if (mem_val < state->waited && !state->trapped) {
            if (state->gpu_signaled > 0) {
                act.defer_trap = true;
                if (!state->trap_deferred) {
                    state->trap_deferred = true;
                    state->deferred_since_ms = now_ms;
                }
            } else {
                act.arm_trap = true;
                state->trap_deferred = false;
            }
        }
    }
    u64 progress = mem_val > state->gpu_signaled ? mem_val : state->gpu_signaled;
    if (effective > progress)
        progress = effective;
    if (!act.arm_trap && !act.defer_trap && progress >= state->waited) {
        state->trap_deferred = false;
        if (state->trapped)
            act.untrap = true;
    }
    return act;
}

// Records that a GPU queue safely queued LIST_SYNC_SIGNAL(fence, value). Clears any deferred trap
// covered by `value`, and returns true if an active CPU store trap should be released immediately.
inline bool counter_gpu_signal_note(CounterTrapState* state, u64 value) {
    if (value > state->gpu_signaled)
        state->gpu_signaled = value;
    if (state->gpu_signaled >= state->waited)
        state->trap_deferred = false;
    return state->trapped && state->gpu_signaled >= state->waited;
}

// Decides what on_counter_store (and post-arm re-read) must do after reading `completed` and `mem_val`.
inline CounterWaitAction counter_store_decide(const CounterTrapState* state, u64 completed, u64 mem_val) {
    CounterWaitAction act = {};
    if (completed == UINT64_MAX) {
        act.untrap = state->trapped;
        return act;
    }
    if (mem_val > completed && mem_val > state->gpu_signaled)
        act.signal_cpu_writes = true;
    u64 progress = mem_val > state->gpu_signaled ? mem_val : state->gpu_signaled;
    if (state->trapped && progress >= state->waited)
        act.untrap = true;
    return act;
}

// Decides what the deferred-trap timer must do for a counter with `state->trap_deferred == true`.
inline CounterWaitAction counter_deferred_check(CounterTrapState* state, u64 completed, u64 mem_val,
                                                u64 now_ms, u64 grace_ms) {
    CounterWaitAction act = {};
    if (!state->trap_deferred)
        return act;
    if (completed == UINT64_MAX) {
        state->trap_deferred = false;
        act.untrap = state->trapped;
        return act;
    }
    u64 progress = mem_val > state->gpu_signaled ? mem_val : state->gpu_signaled;
    if (completed > progress)
        progress = completed;
    if (mem_val > completed && mem_val > state->gpu_signaled)
        act.signal_cpu_writes = true;
    if (progress >= state->waited) {
        state->trap_deferred = false;
        act.untrap = state->trapped;
        return act;
    }
    if (now_ms - state->deferred_since_ms >= grace_ms) {
        state->trap_deferred = false;
        if (!state->trapped)
            act.arm_trap = true;
    }
    return act;
}

// Notes that a GPU queue queued a signal for `fence` to `value`, clearing any deferred trap and
// releasing any CPU store trap on that counter once `value` covers what was waited on.
void console_counter_note_gpu_signal(ID3D12Fence* fence, u64 value);

// Queue-submission variant of console_counter_wait: when `desktop` is non-null, flushes page tables
// with a non-blocking GPU-side wait on `desktop` (gpu_page_tables_submit) instead of stalling the
// submit thread in gpu_page_tables_release. Returns true if page tables were synced for `desktop`.
bool console_counter_wait_submit(u64 address, u64 value, ID3D12CommandQueue* desktop);
