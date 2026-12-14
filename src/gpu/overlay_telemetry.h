#pragma once

#include "common/types.h"

// Pure telemetry math for the in-game overlay (gpu/overlay.cpp): no Win32, no ImGui, no allocation.
// Everything is driven by caller-supplied microsecond timestamps (shader_wait_now_us in the
// emulator), so the unit tests can drive it with a synthetic clock.

#define OVERLAY_FRAME_RING 240

// Costly OS queries (process memory, DXGI video memory, DirectStorage counters) are polled at most
// this often, and only while the overlay is active.
#define OVERLAY_POLL_INTERVAL_US 500000ull

struct OverlayFrames {
    u64 stamps_us[OVERLAY_FRAME_RING]; // present timestamps, oldest to newest once wrapped
    u32 head;                          // next write slot
    u32 count;                         // valid stamps, at most OVERLAY_FRAME_RING
    u64 last_us;                       // last accepted stamp (0: none)
    u64 total;                         // accepted stamps ever
};

void overlay_frames_init(OverlayFrames* frames);
// Records one present. A stamp that does not advance the clock (duplicate or backwards) is dropped:
// it would corrupt intervals and the FPS span.
void overlay_frames_record(OverlayFrames* frames, u64 now_us);
// Present intervals in milliseconds, oldest first; returns how many were written (at most max
// and at most count-1).
u32 overlay_frames_intervals_ms(const OverlayFrames* frames, f32* out_ms, u32 max);
// Presents per second over the stamps in (now_us - window_us, now_us]: (n-1) over the span they
// cover, so a just-started overlay reads the running rate instead of window/now. 0 with fewer
// than two stamps in the window.
f32 overlay_frames_fps(const OverlayFrames* frames, u64 now_us, u64 window_us);
// pct (0..100) of the current intervals; 0 when there are none.
f32 overlay_frames_percentile_ms(const OverlayFrames* frames, f32 pct);
// (current - previous) per second; 0 when dt is 0 or the counter went backwards (reset).
f32 overlay_rate_per_second(u64 current, u64 previous, u64 dt_us);

// Whether a cached poll is due. A backwards clock also polls (never wait out a jumped clock).
inline bool overlay_poll_due(u64 now_us, u64 last_poll_us, u64 interval_us) {
    return last_poll_us == 0 || now_us < last_poll_us || now_us - last_poll_us >= interval_us;
}

struct OverlayStreamStats {
    u64 requests;
    u64 bytes;
    u64 zlib;
    u64 bcpack;
    u64 swizzle;
    u64 pages;
    u64 scattered;
};

// Defined in hle/dstorage/dstorage.cpp (its counters live there); gpu/overlay.cpp polls it on the
// overlay poll cadence, never per frame.
void dstorage_overlay_stats(OverlayStreamStats* out);
