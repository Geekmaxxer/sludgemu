#include <math.h>
#include <string.h>

#include "gpu/overlay_telemetry.h"
#include "test.h"

// The overlay telemetry is pure timestamp math (gpu/overlay_telemetry.cpp): these tests pin the
// ring, FPS window, percentile and rate/caching rules the HUD displays, with a synthetic clock.

static bool near(f32 a, f32 b, f32 eps) {
    return fabsf(a - b) <= eps;
}

void test_overlay() {
    // Ring basics: intervals and counts at a steady 100 fps (10 ms).
    {
        OverlayFrames f;
        overlay_frames_init(&f);
        CHECK(f.count == 0 && f.total == 0);
        f32 ys[8];
        CHECK(overlay_frames_intervals_ms(&f, ys, 8) == 0);
        CHECK(near(overlay_frames_fps(&f, 100000, 1000000), 0.0f, 0.001f));
        u64 t = 1000000;
        for (int i = 0; i < 5; i++) {
            overlay_frames_record(&f, t);
            t += 10000;
        }
        CHECK(f.count == 5 && f.total == 5);
        CHECK(overlay_frames_intervals_ms(&f, ys, 8) == 4);
        for (int i = 0; i < 4; i++)
            CHECK(near(ys[i], 10.0f, 0.001f));
        // Span-based FPS: 4 intervals over 40 ms is 100 fps, not 5 frames per 1 s window.
        CHECK(near(overlay_frames_fps(&f, t - 10000, 1000000), 100.0f, 0.5f));
        // Duplicate and backwards stamps are dropped, not recorded as zero/negative intervals.
        overlay_frames_record(&f, t - 10000);
        overlay_frames_record(&f, t - 20000);
        CHECK(f.total == 5 && f.count == 5);
    }

    // A stamp at t=0 is a real first stamp (the count, not last_us, gates the drop rule).
    {
        OverlayFrames f;
        overlay_frames_init(&f);
        overlay_frames_record(&f, 0);
        overlay_frames_record(&f, 10000);
        CHECK(f.count == 2);
        CHECK(near(overlay_frames_fps(&f, 10000, 1000000), 100.0f, 0.5f));
    }

    // The window slides: stamps older than the window do not count.
    {
        OverlayFrames f;
        overlay_frames_init(&f);
        u64 t = 1000000;
        for (int i = 0; i < 3; i++) { // 3 stamps at 10 ms, then a 2 s gap
            overlay_frames_record(&f, t);
            t += 10000;
        }
        t += 2000000;
        for (int i = 0; i < 11; i++) { // 11 stamps at 100 ms spacing inside the last 1 s? (1 s span)
            overlay_frames_record(&f, t);
            t += 100000;
        }
        // Last stamp t-100000; in-window (1 s) stamps are the 100 ms cadence ones: 10 intervals.
        f32 fps = overlay_frames_fps(&f, t - 100000, 1000000);
        CHECK(near(fps, 10.0f, 0.2f));
    }

    // Wrap: more stamps than the ring keeps the newest intervals only.
    {
        OverlayFrames f;
        overlay_frames_init(&f);
        u64 t = 1000000;
        for (int i = 0; i < OVERLAY_FRAME_RING + 60; i++) {
            overlay_frames_record(&f, t);
            t += 10000;
        }
        CHECK(f.count == OVERLAY_FRAME_RING);
        CHECK(f.total == OVERLAY_FRAME_RING + 60);
        f32 ys[OVERLAY_FRAME_RING];
        u32 n = overlay_frames_intervals_ms(&f, ys, OVERLAY_FRAME_RING);
        CHECK(n == OVERLAY_FRAME_RING - 1);
        for (u32 i = 0; i < n; i++)
            CHECK(near(ys[i], 10.0f, 0.001f));
        // A capped read keeps the newest intervals.
        f32 tail[2];
        CHECK(overlay_frames_intervals_ms(&f, tail, 2) == 2);
        CHECK(near(tail[0], 10.0f, 0.001f) && near(tail[1], 10.0f, 0.001f));
    }

    // Capped reads keep the NEWEST intervals when they differ.
    {
        OverlayFrames f;
        overlay_frames_init(&f);
        u64 t = 1000000;
        const u64 steps[] = {1000, 2000, 40000, 50000};
        overlay_frames_record(&f, t);
        for (u32 i = 0; i < 4; i++) {
            t += steps[i];
            overlay_frames_record(&f, t);
        }
        f32 tail[2];
        CHECK(overlay_frames_intervals_ms(&f, tail, 2) == 2);
        CHECK(near(tail[0], 40.0f, 0.001f) && near(tail[1], 50.0f, 0.001f));
        CHECK(near(overlay_frames_percentile_ms(&f, 0.0f), 1.0f, 0.001f));
        CHECK(near(overlay_frames_percentile_ms(&f, 100.0f), 50.0f, 0.001f));
        CHECK(near(overlay_frames_percentile_ms(&f, 95.0f), 50.0f, 0.001f));
        OverlayFrames empty;
        overlay_frames_init(&empty);
        CHECK(near(overlay_frames_percentile_ms(&empty, 95.0f), 0.0f, 0.001f));
    }

    // Rates and the poll cache rule.
    {
        CHECK(near(overlay_rate_per_second(200, 100, 500000), 200.0f, 0.001f));
        CHECK(near(overlay_rate_per_second(200, 100, 0), 0.0f, 0.001f));
        CHECK(near(overlay_rate_per_second(50, 100, 500000), 0.0f, 0.001f)); // counter reset
        CHECK(overlay_poll_due(1000, 0, 500000));
        CHECK(!overlay_poll_due(499999 + 1000, 1000, 500000));
        CHECK(overlay_poll_due(501000, 1000, 500000));
        CHECK(overlay_poll_due(500, 1000, 500000)); // backwards clock polls, never waits it out
    }

    printf("overlay: frame ring, fps window, percentiles, rates and poll cadence ok\n");
}
