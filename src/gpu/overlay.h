#pragma once

#include <dxgi.h>
#include <windows.h>

#include "common/types.h"

// Native in-game overlay (Dear ImGui via the official D3D12 backend, ImPlot for the frametime
// graph), drawn by the presenter on top of the title's planes, inside the presenter's own
// command list, queue slot and fence.
//
// Laziness: before the first activation (Insert key, or SLUDGE_OVERLAY=1) no ImGui context,
// font, heap, queue or device object exists and nothing is polled. While only the compact HUD
// is shown, no input is polled and no window messages are taken from the title. Costly
// telemetry is polled on the present thread at most every OVERLAY_POLL_INTERVAL_US (see
// gpu/overlay_telemetry.h), only while active.

struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList;

// Runtime settings edited in the panel (Home); nothing is persisted.
struct OverlaySettings {
    f32 opacity;    // whole-HUD alpha multiplier (0.35..1)
    f32 scale;      // UI scale on top of the window DPI (0.8..1.6)
    bool graph;     // frametime graph
    bool memory;    // RAM/VRAM lines
    bool streaming; // DirectStorage request/byte rates
};

// Cheap hot-path check for the presenter (one volatile read).
bool overlay_active();

// Permanently disables the overlay. The presenter calls this at entry when a present arrives
// on any queue other than the swap chain's: the shared presenter fence can then be satisfied
// by that queue's Signal while this queue's work still runs, voiding the backend ring gate
// (see overlay.cpp). Latching before that present draws or signals keeps every recorded draw
// safe; the overlay simply never draws again.
void overlay_second_queue_seen();

// Consumes pending Insert/Home toggles (platform/window.cpp). Called once per presenter_present
// under the presenter lock. While inactive this is the toggle-counter reads only: no timestamp
// or delta processing happens until the overlay is shown, and showing it clears any frametime
// history gathered before (see overlay.cpp).
void overlay_poll_toggles();

// Whether the expanded settings panel is open and taking the mouse. The window procedure
// consults this (volatile reads, no lock) to route mouse messages into
// overlay_window_message instead of the title; when false every message goes to the title.
bool overlay_panel_open();

// Bounded mouse-event handoff, called from the window procedure on the window's own thread.
// This thread never touches ImGui (the present thread owns the context and drains the ring):
// translation needs no Win32 calls and takes no lock that frame building shares. Returns true
// when the message was an input message the panel consumed.
bool overlay_window_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// Draws the overlay into `list` for this present (the presenter has already bound the frame's
// render target, viewport and scissor, and calls this after the title's planes, only for
// presents it will actually submit). `now_us` is the presenter's entry timestamp for this
// present; the frametime ring records successful draws only, never dropped presents. `queue`
// must be the queue the list executes on: draws arriving on any other queue are skipped (the
// backend's frame ring is single-queue by construction, see overlay.cpp). `hdr`: the target holds
// HDR10. Returns false (recording nothing) when skipped or unavailable.
bool overlay_draw(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue, DXGI_FORMAT rtv_format,
                  bool hdr, u32 width, u32 height, u64 now_us);
