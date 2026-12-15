#pragma once

#include <windows.h>

#include "common/types.h"

// Makes the title's top-level window behave like a native desktop game window: normal resizable
// frame, sensible initial size, F11 / Alt+Enter borderless fullscreen, closing the window exits.
//
// The title keeps rendering at its own (console) resolution; the presenter scales to the window's
// client area, so resizing never reaches the title's swapchain logic.

void window_init(const wchar_t* display_name);

HWND window_main();
void window_client_size(u32* width, u32* height);
bool window_is_fullscreen();
// Refresh rate in Hz of the monitor the window is on (the primary one before there is a window).
u32 window_refresh_rate();
void window_toggle_fullscreen();
void window_ensure_visible();
// F12 presses not taken yet (graphics debugger captures): true once per press.
bool window_take_capture_request();
// Insert (overlay HUD) and Home (overlay panel) presses not taken yet: true once per press.
// The presenter consumes them (gpu/overlay.h); before the first press nothing is polled.
bool window_take_overlay_toggle();
bool window_take_overlay_panel_toggle();
