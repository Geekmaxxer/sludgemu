// Frame pacing (hle/d3d12/frame_pacing.h): the display timeline across changes of the frame interval, and
// late frames on displays with fixed and variable refresh.

#include "gpu/presenter.h"
#include "hle/d3d12/frame_pacing.h"
#include "test.h"

u64 presenter_completed() { // frames here have no GPU work to wait for
    return 0;
}

static bool g_vrr;

bool presenter_display_vrr() {
    return g_vrr;
}

void presenter_signal_completed(u64, HANDLE event) {
    SetEvent(event);
}

// Runs `frames` frames and returns the milliseconds they took.
static u64 run_frames(u32 frames) {
    u64 start = GetTickCount64();
    for (u32 i = 0; i < frames; i++) {
        FrameToken token = 0;
        CHECK(frame_wait_event(FRAME_EVENT_ORIGIN, 2000, nullptr, 0, &token) == S_OK);
        frame_on_present(token, 0);
    }
    return GetTickCount64() - start;
}

// Presents a frame 130 ms after its start, with 100 ms between vblanks, and returns the milliseconds until
// it flips.
static u64 late_flip() {
    run_frames(2); // in step with the timeline
    FrameToken token = 0;
    CHECK(frame_wait_event(FRAME_EVENT_ORIGIN, 2000, nullptr, 0, &token) == S_OK);
    Sleep(130);
    u64 start = GetTickCount64();
    frame_on_present(token, 0);
    CHECK(frame_wait_event(FRAME_EVENT_FLIP, 2000, nullptr, 0, &token) == S_OK);
    return GetTickCount64() - start;
}

void test_frame_pacing() {
    CHECK(frame_set_interval(2000, 1, 0) == S_OK);
    CHECK(frame_schedule_event(FRAME_EVENT_ORIGIN, 0, nullptr, 0) == S_OK);
    run_frames(100);
    // The frames before a change keep their times: a longer interval doesn't put the next frame off by what
    // they would have taken (1.4 s here), and a shorter one doesn't hurry frames to make up for it.
    CHECK(frame_set_interval(16000, 1, 0) == S_OK);
    CHECK(run_frames(20) < 1000);
    CHECK(frame_set_interval(8000, 1, 0) == S_OK);
    CHECK(run_frames(20) >= 100);

    CHECK(frame_set_interval(100000, 1, 0) == S_OK);
    CHECK(late_flip() > 35); // at the next vblank
    g_vrr = true;
    CHECK(late_flip() < 35); // at once
    g_vrr = false;
}
