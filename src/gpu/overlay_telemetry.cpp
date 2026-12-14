#include "gpu/overlay_telemetry.h"

#include <stdint.h>
#include <string.h>

void overlay_frames_init(OverlayFrames* frames) {
    memset(frames, 0, sizeof(*frames));
}

void overlay_frames_record(OverlayFrames* frames, u64 now_us) {
    if (frames->count && now_us <= frames->last_us)
        return;
    frames->stamps_us[frames->head] = now_us;
    frames->head = (frames->head + 1) % OVERLAY_FRAME_RING;
    if (frames->count < OVERLAY_FRAME_RING)
        frames->count++;
    frames->last_us = now_us;
    frames->total++;
}

// Stamp i (0 = oldest) of the valid window.
static u64 stamp_at(const OverlayFrames* frames, u32 i) {
    if (frames->count < OVERLAY_FRAME_RING)
        return frames->stamps_us[i];
    return frames->stamps_us[(frames->head + i) % OVERLAY_FRAME_RING];
}

u32 overlay_frames_intervals_ms(const OverlayFrames* frames, f32* out_ms, u32 max) {
    if (frames->count < 2 || max == 0)
        return 0;
    u32 available = frames->count - 1;
    u32 n = available < max ? available : max;
    u32 skip = available - n; // keep the newest intervals when the caller wants fewer
    for (u32 i = 0; i < n; i++) {
        u64 a = stamp_at(frames, skip + i);
        u64 b = stamp_at(frames, skip + i + 1);
        out_ms[i] = (f32)(b - a) / 1000.0f;
    }
    return n;
}

f32 overlay_frames_fps(const OverlayFrames* frames, u64 now_us, u64 window_us) {
    if (frames->count < 2)
        return 0.0f;
    u64 now = now_us < frames->last_us ? frames->last_us : now_us;
    s64 oldest_allowed =
        window_us > (u64)INT64_MAX ? -1 : (s64)now - (s64)window_us;
    // Walk newest to oldest collecting the in-window span.
    u32 in_window = 0;
    u64 oldest_in_window = 0;
    for (u32 i = frames->count; i-- > 0;) {
        u64 stamp = stamp_at(frames, i);
        if (oldest_allowed >= 0 && stamp <= (u64)oldest_allowed)
            break;
        in_window++;
        oldest_in_window = stamp;
    }
    if (in_window < 2)
        return 0.0f;
    u64 span = frames->last_us - oldest_in_window;
    if (span == 0)
        return 0.0f;
    return (f32)(in_window - 1) * 1000000.0f / (f32)span;
}

f32 overlay_frames_percentile_ms(const OverlayFrames* frames, f32 pct) {
    f32 intervals[OVERLAY_FRAME_RING - 1];
    u32 n = overlay_frames_intervals_ms(frames, intervals, OVERLAY_FRAME_RING - 1);
    if (n == 0)
        return 0.0f;
    // Insertion sort: n is at most 239 and this runs on the overlay poll cadence at worst.
    for (u32 i = 1; i < n; i++) {
        f32 v = intervals[i];
        u32 j = i;
        while (j > 0 && intervals[j - 1] > v) {
            intervals[j] = intervals[j - 1];
            j--;
        }
        intervals[j] = v;
    }
    if (pct <= 0.0f)
        return intervals[0];
    if (pct >= 100.0f)
        return intervals[n - 1];
    u32 index = (u32)(pct / 100.0f * (f32)n);
    if (index >= n)
        index = n - 1;
    return intervals[index];
}

f32 overlay_rate_per_second(u64 current, u64 previous, u64 dt_us) {
    if (dt_us == 0 || current < previous)
        return 0.0f;
    return (f32)(current - previous) * 1000000.0f / (f32)dt_us;
}
