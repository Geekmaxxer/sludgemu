#include "gpu/overlay.h"

#include <math.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backends/imgui_impl_dx12.h"
#include "common/log.h"
#include "common/str.h"
#include "gpu/gpu.h"
#include "gpu/overlay_telemetry.h"
#include "generated/overlay_icon.h" // build-time RGBA pixels of sludgemu32.png (src/CMakeLists.txt)
#include "gpu/presenter.h"
#include "implot.h"
#include "imgui.h"
#include "platform/window.h"

// Threading model (deliberate): the present thread owns the ImGui context end to end. The window
// thread never touches ImGui: the official Win32 backend's WndProcHandler mutates IO on the
// message thread and can answer a mouse-down with SetCapture, which synchronously sends
// WM_CAPTURECHANGED back into the window procedure - reentrancy that would deadlock any lock
// held across frame building and invert locks against cross-thread SendMessage paths. Instead
// the window thread translates mouse messages into POD events on a bounded ring
// (overlay_window_message: no Win32 calls, no ImGui calls, the ring lock is held only to copy
// one small struct), and the present thread drains and feeds them to IO. The official Win32
// backend is therefore not compiled in, and its per-frame polling (cursor/key state) never runs.
//
// Queues: the D3D12 backend executes its one-time font-atlas upload on the queue given at Init
// and CPU-waits for its own fence. That queue is the runtime's tile queue (gpu_tile_queue, whose
// header contract is the proof): a direct queue that waits for nothing, made at device creation
// (texture_sync_init) long before the first present, owned by the gpu module and never released
// by us. Reusing it instead of a private queue avoids a second queue's driver allocation at
// activation (measured ~20 MiB private on the reference driver). Safety for the backend's direct
// ExecuteCommandLists/Signal on it, bypassing gpu_queue_execute's slot accounting:
// - The upload list references only backend-private resources (its upload buffer, the atlas
//   texture, its command list/allocator), all retained for the process life and reused only
//   after the backend's own fence wait, so no retire point needs to cover it and no tile/title
//   resource is ever referenced by it.
// - Ordering against tile work is queue order either way: tile mapping changes and counted
//   submissions queued before the copy do not touch the atlas, and the only waits that can sit
//   ahead of the copy in the tile stream target tile/pt fence values signaled by work submitted
//   before those waits were queued - never by the present thread after this present. So the
//   backend's fence wait cannot deadlock on work submitted later, exactly as on a private queue.
//   (On the title/presenter queue it could: queued title work may wait for submissions the title
//   has not made yet, and the presenter never waits for the GPU.)
// - The copy must complete before the presenter list reads the atlas, and it does: the backend
//   waits its fence on this thread inside RenderDrawData, before returning, and the presenter
//   list is submitted afterwards.
// After that one upload the backend submits nothing anywhere: steady-state draws are recorded
// into the presenter's list on the presenter's queue. Only if the tile queue is unavailable
// (its creation already failed and was logged by the gpu module) does init fall back to a
// dedicated queue retained for the process life, as before.
//
// Frame-ring safety (the backend does not fence its ring): ImGui_ImplDX12_RenderDrawData cycles
// pFrameResources[frameIndex++ % NumFramesInFlight] and overwrites the slot's upload buffers
// with no completion wait. Safety here is by construction:
// - NumFramesInFlight is presenter_frame_count(), the swap chain's frame count (no local copy).
// - RenderDrawData is called exactly once per successfully submitted present, in presenter
//   order, always on the same queue. Draws on other queues are skipped, and any present ever
//   arriving on a second queue disables the overlay permanently at presenter entry
//   (overlay_second_queue_seen): the shared presenter fence can be satisfied by a second
//   queue's Signal while this queue's work still runs, which would void the gate below.
// - The presenter draws into back buffer f only after its fence reached frame_fence[f], the
//   signal of the last submitted present that used f - which, with both rings advancing once
//   per submitted present, is exactly the present that last used this backend slot.
// So when a slot is overwritten, the GPU has completed the list that last read it - the same
// condition the presenter already relies on to reuse its per-frame command allocator and back
// buffer descriptors. (With the overlay hidden for a few presents the rings drift out of
// lockstep, but the gate still waits for a present at or after the slot's last use: reuse is
// always at least one full frame cycle after it.) Dropped presents advance neither ring and
// are not stamped.
// The font glyph set is fixed: fonts carry ImFontFlags_LockBakedSizes (one baked size for
// life - FontScaleMain/DPI/user-scale changes reuse it scaled, never rebake), and the first
// frame pre-touches every glyph the HUD can emit (see overlay_draw). The atlas texture is
// therefore created once by that upload and never updated or destroyed while the process
// lives: no cross-queue lifetime question arises for it. Overlay resources are process-lifetime on
// purpose: there is no shutdown free racing the GPU (the destroy path simply exits).
// The HUD icon (sludgemu32.png, decoded to RGBA at build time) lives in that same atlas as a
// custom rectangle: no second texture, upload or decoder. Its pixels are (re)written after
// NewFrame whenever the rectangle's packed position or texture changes (see
// overlay_icon_write_pixels), always before the frame that uploads the texture, and drawn
// with ImGui::Image at an explicit size, so DPI/UI-scale changes never rebake anything.

#define OVERLAY_SRV_SLOTS 16
#define OVERLAY_EVENT_RING 256
#define OVERLAY_FONT_PIXELS 32.0f
#define OVERLAY_FONT_BASE_PX 13.0f

enum OverlayEventKind : u32 { OV_EV_POS, OV_EV_BUTTON, OV_EV_WHEEL };
struct OverlayEvent {
    u32 kind;
    f32 x, y;    // POS: client coordinates; WHEEL: x/y are wheel deltas
    u32 button;  // BUTTON: ImGui mouse button index
    bool down;
};

struct OverlayState {
    SRWLOCK event_lock;
    OverlayEvent events[OVERLAY_EVENT_RING];
    u32 ev_head, ev_tail, ev_count, ev_dropped;
    u32 ev_overflow; // ring was reset on overflow; drain synthesises button-ups (under event_lock)

    volatile long env_checked;
    volatile long active;
    volatile long panel;
    volatile long initialized; // published (InterlockedExchange) only once the backend is ready
    volatile long failed;      // init failed once; never retried (logged then)
    bool release_buttons;      // present thread only: feed synthetic button-ups next draw
    bool prewarmed;            // present thread only: first-draw glyph prebake done

    ID3D12CommandQueue* presenter_queue; // AddRef'ed; the only queue overlay draws execute on
    ID3D12CommandQueue* upload_queue;    // backend-only queue (the tile queue, or our fallback below)
    bool upload_queue_owned;             // true only for the fallback queue we created ourselves
    ID3D12DescriptorHeap* srv_heap;
    u32 srv_stride;
    u32 srv_used_mask;

    ImFont* font_regular; // also ImGui's default font: most HUD text
    ImFont* font_semibold; // FPS value
    ImFontAtlasRectId icon_rect_id; // custom atlas rect holding the icon; -1 until registered
    ImTextureData* icon_tex;        // present thread only: texture the icon pixels were written to
    int icon_x, icon_y;             // ... and the rect position they were written at

    OverlaySettings settings;
    OverlayFrames frames;
    u64 last_draw_us;
    f32 delta_time;
    u32 dpi;

    u64 last_poll_us;
    u64 ram_private, ram_working, ram_peak, sys_avail;
    GpuVideoMemory video;
    bool video_ok;
    f32 p50_ms, p95_ms; // cached at poll time (sorting per frame would be wasted present work)
    OverlayStreamStats stream_cur, stream_prev;
    f32 stream_req_rate, stream_mib_rate;
};

static OverlayState g_overlay = {SRWLOCK_INIT};

static void flag_set(volatile long* flag, long value) {
    InterlockedExchange(flag, value);
}

static void srv_alloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* out_cpu,
                      D3D12_GPU_DESCRIPTOR_HANDLE* out_gpu) {
    OverlayState* g = &g_overlay;
    for (u32 i = 0; i < OVERLAY_SRV_SLOTS; i++) {
        if (g->srv_used_mask & (1u << i))
            continue;
        g->srv_used_mask |= 1u << i;
        *out_cpu = g->srv_heap->GetCPUDescriptorHandleForHeapStart();
        *out_gpu = g->srv_heap->GetGPUDescriptorHandleForHeapStart();
        out_cpu->ptr += i * g->srv_stride;
        out_gpu->ptr += i * g->srv_stride;
        return;
    }
    LOG_E_ONCE("overlay", "SRV heap exhausted");
    return;
}

static void srv_free(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                     D3D12_GPU_DESCRIPTOR_HANDLE) {
    OverlayState* g = &g_overlay;
    u64 base = g->srv_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (cpu.ptr < base || g->srv_stride == 0)
        return;
    u32 slot = (u32)((cpu.ptr - base) / g->srv_stride);
    if (slot < OVERLAY_SRV_SLOTS)
        g->srv_used_mask &= ~(1u << slot);
}

static ImFont* load_font(const wchar_t* dir, const wchar_t* file, float pixels) {
    wchar_t path[MAX_PATH * 2];
    _snwprintf(path, ARRAY_COUNT(path), L"%s\\assets\\fonts\\%s", dir, file);
    path[ARRAY_COUNT(path) - 1] = 0;
    char narrow[MAX_PATH * 2];
    str_to_narrow(narrow, sizeof(narrow), path);
    ImFontConfig cfg = {};
    cfg.OversampleH = 1;
    cfg.OversampleV = 1;
    // Fixed glyph set only (printable ASCII + Latin-1 supplement, which covers every string
    // the HUD emits including the middle dot): the default ranges would bake thousands of
    // glyphs per font into a multi-megabyte atlas we neither need nor want to upload.
    static const ImWchar k_glyph_ranges[] = {0x20, 0xff, 0};
    cfg.GlyphRanges = k_glyph_ranges;
    ImFont* font = ImGui::GetIO().Fonts->AddFontFromFileTTF(narrow, pixels, &cfg);
    if (font)
        font->Flags |= ImFontFlags_LockBakedSizes; // one baked size for life: FontScaleMain/DPI changes reuse it, never rebake
    if (!font)
        LOG_W("overlay", "font %s not loaded (ImGui default font is used)", narrow);
    return font;
}

static void apply_style() {
    ImGuiStyle& s = ImGui::GetStyle();
    ImGui::StyleColorsDark(&s);
    const ImVec4 graphite = {0.114f, 0.129f, 0.149f, 1.0f}; // #1d2126 at full alpha (window alpha multiplies)
    const ImVec4 panel = {0.149f, 0.169f, 0.192f, 1.0f};    // #262b31
    const ImVec4 edge = {0.227f, 0.255f, 0.286f, 1.0f};     // #3a4149
    const ImVec4 mint = {0.384f, 0.898f, 0.737f, 1.0f};     // #62e5bc
    s.Colors[ImGuiCol_WindowBg] = graphite;
    s.Colors[ImGuiCol_Border] = edge;
    s.Colors[ImGuiCol_FrameBg] = panel;
    s.Colors[ImGuiCol_FrameBgHovered] = {0.188f, 0.212f, 0.239f, 1.0f};
    s.Colors[ImGuiCol_FrameBgActive] = {0.188f, 0.212f, 0.239f, 1.0f};
    s.Colors[ImGuiCol_Text] = {0.914f, 0.929f, 0.945f, 1.0f};
    s.Colors[ImGuiCol_TextDisabled] = {0.545f, 0.584f, 0.631f, 1.0f};
    s.Colors[ImGuiCol_CheckMark] = mint;
    s.Colors[ImGuiCol_SliderGrab] = mint;
    s.Colors[ImGuiCol_SliderGrabActive] = mint;
    s.Colors[ImGuiCol_Button] = panel;
    s.Colors[ImGuiCol_ButtonHovered] = {0.188f, 0.212f, 0.239f, 1.0f};
    s.Colors[ImGuiCol_ButtonActive] = {0.188f, 0.212f, 0.239f, 1.0f};
    s.Colors[ImGuiCol_Header] = {0.122f, 0.227f, 0.196f, 1.0f};
    s.Colors[ImGuiCol_HeaderHovered] = {0.161f, 0.290f, 0.251f, 1.0f};
    s.Colors[ImGuiCol_Separator] = edge;
    s.Colors[ImGuiCol_PlotLines] = mint;
    s.WindowRounding = 6.0f;
    s.ChildRounding = 6.0f;
    s.FrameRounding = 4.0f;
    s.GrabRounding = 4.0f;
    s.PopupRounding = 6.0f;
    s.ScrollbarRounding = 4.0f;
    s.WindowBorderSize = 1.0f;
    s.WindowPadding = {10.0f, 8.0f};
    s.ItemSpacing = {8.0f, 4.0f};
    s.FramePadding = {6.0f, 3.0f};
}

static bool overlay_init(ID3D12CommandQueue* queue, DXGI_FORMAT rtv_format) {
    OverlayState* g = &g_overlay;
    ID3D12Device* device = gpu_device();
    HWND hwnd = window_main();
    if (!device || !hwnd || !queue) {
        LOG_E("overlay", "cannot initialise (device %p, window %p)", (void*)device, (void*)hwnd);
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = OVERLAY_SRV_SLOTS;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&g->srv_heap)))) {
        LOG_E("overlay", "cannot create the SRV heap");
        return false;
    }
    g->srv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    // The backend's queue for its one-time atlas upload (see the file header): the tile queue,
    // owned by the gpu module (never released by us). Its creation at device init has normally
    // happened long before the first present; the InitOnce inside makes a first call here safe
    // in any case (registration takes the submission lock briefly, which no path holding it
    // ever waits on the presenter lock for). Only when the tile queue is unavailable do we fall
    // back to a dedicated queue of our own, retained for the process life like every other
    // overlay resource.
    g->upload_queue = gpu_tile_queue();
    g->upload_queue_owned = false;
    if (!g->upload_queue) {
        D3D12_COMMAND_QUEUE_DESC queue_desc = {};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&g->upload_queue)))) {
            LOG_E("overlay", "cannot create the backend upload queue (no tile queue either)");
            gpu_retire(g->srv_heap);
            g->srv_heap = nullptr;
            return false;
        }
        g->upload_queue_owned = true;
        LOG_W("overlay", "no tile queue; backend atlas upload uses a dedicated queue");
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // no imgui.ini in the title's current directory
    io.LogFilename = nullptr;
    io.ConfigInputTrickleEventQueue = false; // bounded ring: drain fully each frame so drags register this frame
    io.Fonts->TexPixelsUseColors = true; // the atlas also holds the colored icon (see file header)
    // No keyboard/gamepad navigation: the title keeps the keyboard; the panel is mouse-only.
    g->dpi = GetDpiForWindow(hwnd);
    {
        wchar_t self[MAX_PATH], dir[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        path_dir_w(dir, MAX_PATH, self);
        g->font_regular = load_font(dir, L"Inter-Regular.ttf", OVERLAY_FONT_PIXELS);
        g->font_semibold = load_font(dir, L"Inter-SemiBold.ttf", OVERLAY_FONT_PIXELS);
    }
    // Reserve the icon's rectangle in the atlas now (packing is immediate in 1.92); its pixels
    // are written in overlay_draw after the first frame's glyph bake, when positions are final.
    g->icon_rect_id = io.Fonts->AddCustomRect(OVERLAY_ICON_WIDTH, OVERLAY_ICON_HEIGHT);
    if (g->icon_rect_id == ImFontAtlasRectId_Invalid)
        LOG_W("overlay", "icon rect unavailable; no icon is drawn");
    apply_style();
    {
        ImPlotStyle& ps = ImPlot::GetStyle();
        // AddColormap requires at least two colors (upstream assert); the line samples index 0.
        const ImVec4 mint_line[2] = {{0.384f, 0.898f, 0.737f, 1.0f}, {0.247f, 0.576f, 0.475f, 1.0f}};
        ps.Colormap = ImPlot::AddColormap("overlay", mint_line, 2);
        ps.Colors[ImPlotCol_FrameBg] = {0.114f, 0.129f, 0.149f, 1.0f};
        ps.Colors[ImPlotCol_PlotBg] = {0.090f, 0.102f, 0.118f, 1.0f};
        ps.Colors[ImPlotCol_AxisBg] = {0.090f, 0.102f, 0.118f, 1.0f};
        ps.PlotPadding = {0.0f, 0.0f};
        ps.PlotBorderSize = 0.0f;
    }
    g->settings = {0.92f, 1.0f, true, true, true};
    g->delta_time = 1.0f / 60.0f;

    ImGui_ImplDX12_InitInfo init_info = {};
    init_info.Device = device;
    init_info.CommandQueue = g->upload_queue; // tile queue (never the title/presenter queue; see header)
    init_info.NumFramesInFlight = presenter_frame_count();
    init_info.RTVFormat = rtv_format;
    init_info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    init_info.SrvDescriptorHeap = g->srv_heap;
    init_info.SrvDescriptorAllocFn = srv_alloc;
    init_info.SrvDescriptorFreeFn = srv_free;
    if (!ImGui_ImplDX12_Init(&init_info)) {
        LOG_E("overlay", "the D3D12 backend refused to initialise");
        ImPlot::DestroyContext();
        ImGui::DestroyContext();
        gpu_retire(g->srv_heap);
        g->srv_heap = nullptr;
        if (g->upload_queue_owned)
            g->upload_queue->Release();
        g->upload_queue = nullptr;
        return false;
    }
    queue->AddRef();
    g->presenter_queue = queue;
    flag_set(&g->initialized, 1);
    LOG_I("overlay", "shown (Insert toggles, Home opens the panel; dpi %lu)", (unsigned long)g->dpi);
    return true;
}

static void overlay_poll(u64 now_us) {
    OverlayState* g = &g_overlay;
    if (!overlay_poll_due(now_us, g->last_poll_us, OVERLAY_POLL_INTERVAL_US))
        return;
    u64 dt = g->last_poll_us && now_us > g->last_poll_us ? now_us - g->last_poll_us : 0;
    g->stream_prev = g->stream_cur;
    dstorage_overlay_stats(&g->stream_cur);
    g->stream_req_rate = overlay_rate_per_second(g->stream_cur.requests, g->stream_prev.requests, dt);
    g->stream_mib_rate = overlay_rate_per_second(g->stream_cur.bytes, g->stream_prev.bytes, dt) / (f32)MiB(1);
    g->p50_ms = overlay_frames_percentile_ms(&g->frames, 50.0f);
    g->p95_ms = overlay_frames_percentile_ms(&g->frames, 95.0f);
    PROCESS_MEMORY_COUNTERS m = {};
    m.cb = sizeof(m);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof(m))) {
        g->ram_private = m.PagefileUsage;
        g->ram_working = m.WorkingSetSize;
        g->ram_peak = m.PeakWorkingSetSize;
    }
    MEMORYSTATUSEX ms = {};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms))
        g->sys_avail = ms.ullAvailPhys;
    g->video_ok = gpu_video_memory(&g->video);
    HWND hwnd = window_main();
    if (hwnd) {
        u32 dpi = GetDpiForWindow(hwnd);
        if (dpi)
            g->dpi = dpi;
    }
    g->last_poll_us = now_us;
}

static void drain_events() {
    OverlayState* g = &g_overlay;
    OverlayEvent local[OVERLAY_EVENT_RING];
    u32 n = 0;
    AcquireSRWLockExclusive(&g->event_lock);
    while (g->ev_count && n < OVERLAY_EVENT_RING) {
        local[n++] = g->events[g->ev_tail];
        g->ev_tail = (g->ev_tail + 1) % OVERLAY_EVENT_RING;
        g->ev_count--;
    }
    bool overflowed = g->ev_overflow != 0;
    g->ev_overflow = 0;
    ReleaseSRWLockExclusive(&g->event_lock);
    ImGuiIO& io = ImGui::GetIO();
    for (u32 i = 0; i < n; i++) {
        const OverlayEvent& e = local[i];
        switch (e.kind) {
        case OV_EV_POS:
            io.AddMousePosEvent(e.x, e.y);
            break;
        case OV_EV_BUTTON:
            io.AddMouseButtonEvent((int)e.button, e.down);
            break;
        case OV_EV_WHEEL:
            io.AddMouseWheelEvent(e.x, e.y);
            break;
        }
    }
    // Panel closed (or capture lost, below) while a button was down: the matching up may never
    // be queued again (the window procedure stops forwarding), so synthesise all ups here, after
    // any queued downs, rather than leaving ImGui with a stuck button.
    if (g->release_buttons || overflowed) {
        for (int i = 0; i < 5; i++)
            io.AddMouseButtonEvent(i, false);
        g->release_buttons = false;
    }
}

// Writes the icon pixels into the font atlas texture when the custom rect moved or the texture
// was rebuilt. Present thread only, called after NewFrame (atlas built for this frame) and
// before RenderDrawData uploads, so a rewritten rect is always part of that upload; in steady
// state the rect never moves (fixed glyph set, see the file header) and this is one rect query.
static void overlay_icon_write_pixels() {
    OverlayState* g = &g_overlay;
    if (g->icon_rect_id == ImFontAtlasRectId_Invalid)
        return;
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    ImTextureData* tex = atlas->TexData;
    if (!tex || !tex->Pixels || tex->Format != ImTextureFormat_RGBA32)
        return;
    ImFontAtlasRect r;
    if (!atlas->GetCustomRect(g->icon_rect_id, &r))
        return;
    if ((int)r.w != OVERLAY_ICON_WIDTH || (int)r.h != OVERLAY_ICON_HEIGHT)
        return;
    if (g->icon_tex == tex && g->icon_x == (int)r.x && g->icon_y == (int)r.y)
        return;
    for (int y = 0; y < OVERLAY_ICON_HEIGHT; y++)
        memcpy(tex->GetPixelsAt((int)r.x, (int)r.y + y),
               k_overlay_icon_rgba + (size_t)y * OVERLAY_ICON_WIDTH * 4, OVERLAY_ICON_WIDTH * 4);
    g->icon_tex = tex;
    g->icon_x = (int)r.x;
    g->icon_y = (int)r.y;
}

static void build_ui() {
    OverlayState* g = &g_overlay;
    const OverlaySettings& set = g->settings;
    const ImVec4 mint = {0.384f, 0.898f, 0.737f, 1.0f};
    f32 fps = overlay_frames_fps(&g->frames, g->frames.last_us, 1000000);
    f32 avg_ms = fps > 0.0f ? 1000.0f / fps : 0.0f;

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize;
    if (!g->panel)
        flags |= ImGuiWindowFlags_NoInputs; // HUD only: the mouse stays the title's
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, set.opacity);
    ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_Always);
    // Fixed width (scaled like the font, so FPS digits cannot make the HUD breathe) and the
    // panel must fit smaller windows too: height capped at the back buffer minus a margin.
    {
        f32 dpi_scale = g->dpi ? (f32)g->dpi / 96.0f : 1.0f;
        f32 w = 288.0f * dpi_scale * set.scale;
        ImVec2 limit = ImGui::GetIO().DisplaySize;
        f32 max_h = limit.y > 24.0f ? limit.y - 24.0f : limit.y;
        if (w > limit.x - 24.0f && limit.x > 24.0f)
            w = limit.x - 24.0f;
        ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0.0f), ImVec2(w, max_h));
    }
    if (ImGui::Begin("##overlay", nullptr, flags)) {
        // One compact row: the icon (when the atlas has its rect), then FPS and frame time on
        // a common baseline, vertically centered on the icon. SameLine resets the cursor Y to
        // the line top, so each text item re-applies its centering offset from the line top.
        ImFontAtlasRect icon_r;
        bool have_icon = g->icon_rect_id != ImFontAtlasRectId_Invalid &&
                         ImGui::GetIO().Fonts->GetCustomRect(g->icon_rect_id, &icon_r);
        f32 line_y = ImGui::GetCursorPosY();
        f32 icon_h = 0.0f;
        if (have_icon) {
            f32 dpi_scale = g->dpi ? (f32)g->dpi / 96.0f : 1.0f;
            f32 icon_px = 26.0f * dpi_scale * set.scale;
            icon_h = icon_px * (f32)OVERLAY_ICON_HEIGHT / (f32)OVERLAY_ICON_WIDTH;
            ImGui::Image(ImGui::GetIO().Fonts->TexRef, ImVec2(icon_px, icon_h), icon_r.uv0, icon_r.uv1);
            ImGui::SameLine();
        }
        if (g->font_semibold)
            ImGui::PushFont(g->font_semibold);
        if (icon_h > 0.0f) {
            f32 dy = (icon_h - ImGui::GetTextLineHeight()) * 0.5f;
            if (dy > 0.0f)
                ImGui::SetCursorPosY(line_y + dy);
        }
        ImGui::TextColored(mint, "%.1f FPS", (double)fps);
        if (g->font_semibold)
            ImGui::PopFont();
        ImGui::SameLine();
        if (icon_h > 0.0f) {
            f32 dy = (icon_h - ImGui::GetTextLineHeight()) * 0.5f;
            if (dy > 0.0f)
                ImGui::SetCursorPosY(line_y + dy);
        }
        ImGui::TextDisabled("%.2f ms", (double)avg_ms);

        if (set.graph) {
            f32 ys[OVERLAY_FRAME_RING - 1];
            u32 n = overlay_frames_intervals_ms(&g->frames, ys, OVERLAY_FRAME_RING - 1);
            if (n >= 2) {
                f32 ymax = avg_ms * 2.0f > g->p95_ms * 1.25f ? avg_ms * 2.0f : g->p95_ms * 1.25f;
                if (ymax < 8.0f)
                    ymax = 8.0f;
                ImGui::TextDisabled("frame ms");
                if (ImPlot::BeginPlot("##frametime", ImVec2(ImGui::GetContentRegionAvail().x, 40.0f),
                                      ImPlotFlags_CanvasOnly | ImPlotFlags_NoInputs)) {
                    ImPlot::SetupAxis(ImAxis_X1, nullptr, ImPlotAxisFlags_NoDecorations);
                    ImPlot::SetupAxis(ImAxis_Y1, nullptr, ImPlotAxisFlags_NoDecorations);
                    ImPlot::SetupAxesLimits(0, (double)(n - 1), 0, (double)ymax, ImPlotCond_Always);
                    ImPlot::PlotLine("ms", ys, (int)n);
                    ImPlot::EndPlot();
                }
            }
        }
        if (set.memory) {
            ImGui::Text("RAM %.0f MiB", (double)g->ram_private / (double)MiB(1));
            ImGui::SameLine();
            if (g->video_ok)
                ImGui::Text("VRAM %.0f / %.0f MiB", (double)g->video.local_usage / (double)MiB(1),
                            (double)g->video.local_budget / (double)MiB(1));
            else
                ImGui::TextDisabled("VRAM n/a");
            if (g->panel) {
                ImGui::TextDisabled("working %.0f MiB · peak %.0f MiB",
                                    (double)g->ram_working / (double)MiB(1),
                                    (double)g->ram_peak / (double)MiB(1));
                ImGui::TextDisabled("sys avail %.0f MiB", (double)g->sys_avail / (double)MiB(1));
            }
        }
        if (set.streaming) {
            ImGui::Text("stream %.0f req/s · %.1f MiB/s", (double)g->stream_req_rate,
                        (double)g->stream_mib_rate);
            if (g->panel) {
                ImGui::TextDisabled("requests %llu · zlib %llu",
                                    (unsigned long long)g->stream_cur.requests,
                                    (unsigned long long)g->stream_cur.zlib);
                ImGui::TextDisabled("bcpack %llu · pages %llu",
                                    (unsigned long long)g->stream_cur.bcpack,
                                    (unsigned long long)g->stream_cur.pages);
            }
        }
        if (g->panel) {
            ImGui::Separator();
            ImGui::TextDisabled("p50 %.1f ms · p95 %.1f ms · %llu presents", (double)g->p50_ms,
                                (double)g->p95_ms, (unsigned long long)g->frames.total);
            ImGui::TextDisabled("Frame generation: unsupported");
            ImGui::TextDisabled("Opacity");
            ImGui::SliderFloat("##opacity", &g->settings.opacity, 0.35f, 1.0f, "%.2f");
            ImGui::TextDisabled("Scale");
            ImGui::SliderFloat("##scale", &g->settings.scale, 0.8f, 1.6f, "%.2f");
            ImGui::Checkbox("Frametime graph", &g->settings.graph);
            ImGui::Checkbox("Memory", &g->settings.memory);
            ImGui::Checkbox("Streaming", &g->settings.streaming);
            // Fullscreen is the window procedure's job (F11): post the same key message instead
            // of calling window APIs from the present thread (a synchronous cross-thread
            // SendMessage from under the presenter lock is exactly what the threading model avoids).
            if (ImGui::Button("Toggle fullscreen (F11)")) {
                HWND hwnd = window_main();
                if (hwnd)
                    PostMessageW(hwnd, WM_KEYDOWN, VK_F11, 0);
            }
            ImGui::SameLine();
            if (ImGui::Button("Hide overlay")) {
                flag_set(&g->panel, 0);
                flag_set(&g->active, 0);
                g->release_buttons = true;
            }
            ImGui::TextDisabled("Insert hide · Home panel");
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

bool overlay_active() {
    return g_overlay.active != 0 && g_overlay.failed == 0;
}

bool overlay_panel_open() {
    return g_overlay.panel != 0 && g_overlay.initialized != 0 && g_overlay.failed == 0;
}

// Showing the overlay starts telemetry from empty: no interval may span the hidden period, and
// the first poll is immediate. Present thread only (the sole writer of active/panel).
static void overlay_show() {
    OverlayState* g = &g_overlay;
    overlay_frames_init(&g->frames);
    g->last_draw_us = 0;
    g->last_poll_us = 0;
    g->delta_time = 1.0f / 60.0f;
    flag_set(&g->active, 1);
}

void overlay_second_queue_seen() {
    OverlayState* g = &g_overlay;
    if (g->failed)
        return;
    // Fail closed, permanently: the presenter fence is signalled by every queue that submits
    // through it, so its completion can be satisfied by a second queue's Signal while this
    // queue's work (which reads the backend ring slots) is still executing. Latching here -
    // at presenter entry, before that present draws or signals - means no ring slot is ever
    // reused after a foreign signal could have satisfied the gate. See the file header.
    flag_set(&g->failed, 1);
    flag_set(&g->panel, 0);
    flag_set(&g->active, 0);
    LOG_E("overlay", "disabled permanently: a present arrived on a second queue");
}

void overlay_poll_toggles() {
    OverlayState* g = &g_overlay;
    if (!g->env_checked) {
        g->env_checked = 1;
        const char* env = getenv("SLUDGE_OVERLAY");
        if (env && env[0] && env[0] != '0') {
            overlay_show();
            LOG_I("overlay", "SLUDGE_OVERLAY enabled");
        }
    }
    if (window_take_overlay_toggle()) {
        if (g->active) {
            flag_set(&g->panel, 0);
            flag_set(&g->active, 0);
            g->release_buttons = true;
            LOG_I("overlay", "hidden");
        } else {
            overlay_show();
            LOG_I("overlay", "shown");
        }
    }
    if (window_take_overlay_panel_toggle()) {
        if (g->panel) {
            flag_set(&g->panel, 0);
            g->release_buttons = true;
            LOG_I("overlay", "panel closed");
        } else {
            if (!g->active)
                overlay_show();
            flag_set(&g->panel, 1);
            LOG_I("overlay", "panel open");
        }
    }
}

// The backend writes colors as they are, so an HDR10 target gets them converted (as present.hlsl
// converts SDR planes).
static ImU32 color_to_hdr10(ImU32 color) {
    f32 c[3];
    for (u32 i = 0; i < 3; i++) {
        f32 v = (f32)((color >> (8 * i)) & 0xff) / 255.0f;
        c[i] = v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
    }
    static const f32 k_bt709_to_bt2020[3][3] = {{0.6274040f, 0.3292820f, 0.0433136f},
                                                {0.0690970f, 0.9195400f, 0.0113612f},
                                                {0.0163916f, 0.0880132f, 0.8955950f}};
    ImU32 out = color & 0xff000000u;
    for (u32 i = 0; i < 3; i++) {
        const f32* m = k_bt709_to_bt2020[i];
        f32 y = (m[0] * c[0] + m[1] * c[1] + m[2] * c[2]) * PRESENT_SDR_WHITE_NITS / 10000.0f;
        y = powf(y, 0.1593017578f);
        y = powf((0.8359375f + 18.8515625f * y) / (1.0f + 18.6875f * y), 78.84375f);
        out |= (ImU32)(y * 255.0f + 0.5f) << (8 * i);
    }
    return out;
}

static void draw_data_to_hdr10(ImDrawData* data) {
    ImU32 from = 0, to = color_to_hdr10(0); // runs of vertices share a color
    for (ImDrawList* list : data->CmdLists)
        for (ImDrawVert& v : list->VtxBuffer) {
            if (v.col != from) {
                from = v.col;
                to = color_to_hdr10(from);
            }
            v.col = to;
        }
}

bool overlay_draw(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue, DXGI_FORMAT rtv_format,
                  bool hdr, u32 width, u32 height, u64 now_us) {
    OverlayState* g = &g_overlay;
    if (g->failed)
        return false;
    if (!g->initialized) {
        if (g->failed)
            return false;
        if (!overlay_init(queue, rtv_format)) {
            flag_set(&g->failed, 1);
            flag_set(&g->active, 0);
            return false;
        }
    }
    // Single-queue ring (see the file header): a present executing on another queue draws no
    // overlay this frame. Checked before any ImGui frame call, so the ring does not advance.
    if (queue != g->presenter_queue) {
        LOG_W_ONCE("overlay", "present on a second queue; overlay draw skipped for it");
        return false;
    }
    // Stamp successful presents only (the caller submits this list), and keep DeltaTime here:
    // nothing timestamp-shaped runs while the overlay is hidden.
    overlay_frames_record(&g->frames, now_us);
    if (g->last_draw_us && now_us > g->last_draw_us) {
        f32 dt = (f32)(now_us - g->last_draw_us) / 1000000.0f;
        g->delta_time = dt < 0.001f ? 0.001f : dt > 0.25f ? 0.25f : dt;
    }
    g->last_draw_us = now_us;
    overlay_poll(now_us);
    drain_events();
    if (g->panel) {
        // Release-outside: without capture, an up outside the window is never delivered.
        // While the panel (interactive mode) is open, reconcile ImGui's tracked buttons
        // against the physical state each frame; this is present-thread and lock-free.
        static const int k_vk[5] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, 0x05, 0x06}; // X1, X2
        ImGuiIO& mio = ImGui::GetIO();
        for (int i = 0; i < 5; i++)
            if (mio.MouseDown[i] && !(GetAsyncKeyState(k_vk[i]) & 0x8000))
                mio.AddMouseButtonEvent(i, false);
    }

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {(f32)width, (f32)height};
    io.DisplayFramebufferScale = {1.0f, 1.0f};
    io.DeltaTime = g->delta_time;
    f32 dpi_scale = g->dpi ? (f32)g->dpi / 96.0f : 1.0f;
    ImGui::GetStyle().FontScaleMain = OVERLAY_FONT_BASE_PX * dpi_scale * g->settings.scale /
                                      OVERLAY_FONT_PIXELS;
    // The prebuilt atlas uploads during the first RenderDrawData, on the isolated upload queue
    // (see the file header); steady-state draws add no submission of their own.
    ImGui_ImplDX12_NewFrame();
    ImGui::NewFrame();
    if (!g->prewarmed) {
        // Prebake the fixed glyph set (printable ASCII + Latin-1 supplement) into the atlas on
        // this first frame, in every font we push: afterwards no glyph can be missing, so the
        // atlas texture is created by the one-time upload below and never updated again. (The
        // legacy io.Fonts->Build() preload is an assert with texture backends - do not use it.)
        g->prewarmed = true;
        char glyphs[512];
        int n = 0;
        for (int c = 0x20; c <= 0x7e; c++)
            glyphs[n++] = (char)c;
        for (int c = 0xa0; c <= 0xff; c++) { // UTF-8 for the Latin-1 supplement codepoints
            glyphs[n++] = (char)(0xc0 | (c >> 6));
            glyphs[n++] = (char)(0x80 | (c & 0x3f));
        }
        glyphs[n] = 0;
        ImFont* fonts[2] = {g->font_regular, g->font_semibold};
        // On-screen (overlapping the HUD corner) with fully transparent text for this one
        // frame: layout and glyph baking definitely run for a visible window, unlike an
        // offscreen one whose contents may be culled before any glyph is touched.
        ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_Always);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        if (ImGui::Begin("##prewarm", nullptr,
                         ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoDecoration |
                             ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings)) {
            for (int i = 0; i < 2; i++) {
                if (!fonts[i])
                    continue;
                ImGui::PushFont(fonts[i]);
                ImGui::TextUnformatted(glyphs);
                ImGui::PopFont();
            }
        }
        ImGui::End();
        ImGui::PopStyleColor();
    }
    overlay_icon_write_pixels();
    build_ui();
    ImGui::Render();
    if (hdr)
        draw_data_to_hdr10(ImGui::GetDrawData());
    // The presenter bound its own SRV heap for the title planes; the backend draws text from ours.
    // Nothing draws after this on the list except barriers (and an optional capture copy, which
    // needs no heap), so no state restore is owed.
    list->SetDescriptorHeaps(1, &g->srv_heap);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), list);
    return true;
}

static bool push_event(const OverlayEvent& e) {
    OverlayState* g = &g_overlay;
    AcquireSRWLockExclusive(&g->event_lock);
    if (g->ev_count >= OVERLAY_EVENT_RING) {
        // Overflow: drop the whole stale queue rather than any single transition (a dropped
        // up would latch a button down in ImGui). The drain synthesises button-ups when it
        // sees ev_overflow, so a reset can never leave a button stuck either.
        g->ev_dropped++;
        g->ev_overflow = 1;
        g->ev_head = g->ev_tail = 0;
        g->ev_count = 0;
    }
    g->events[g->ev_head] = e;
    g->ev_head = (g->ev_head + 1) % OVERLAY_EVENT_RING;
    g->ev_count++;
    ReleaseSRWLockExclusive(&g->event_lock);
    return true;
}

bool overlay_window_message(HWND, UINT msg, WPARAM wp, LPARAM lp) {
    if (!overlay_panel_open())
        return false;
    OverlayEvent e = {};
    switch (msg) {
    case WM_MOUSEMOVE:
        e.kind = OV_EV_POS;
        e.x = (f32)(s16)LOWORD(lp);
        e.y = (f32)(s16)HIWORD(lp);
        return push_event(e);
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        e.kind = OV_EV_BUTTON;
        e.button = 0;
        e.down = true;
        return push_event(e);
    case WM_LBUTTONUP:
        e.kind = OV_EV_BUTTON;
        e.button = 0;
        return push_event(e);
    case WM_RBUTTONDOWN:
        e.kind = OV_EV_BUTTON;
        e.button = 1;
        e.down = true;
        return push_event(e);
    case WM_RBUTTONUP:
        e.kind = OV_EV_BUTTON;
        e.button = 1;
        return push_event(e);
    case WM_MBUTTONDOWN:
        e.kind = OV_EV_BUTTON;
        e.button = 2;
        e.down = true;
        return push_event(e);
    case WM_MBUTTONUP:
        e.kind = OV_EV_BUTTON;
        e.button = 2;
        return push_event(e);
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
        e.kind = OV_EV_BUTTON;
        e.button = HIWORD(wp) == 1 ? 3 : 4;
        e.down = msg == WM_XBUTTONDOWN;
        return push_event(e);
    case WM_MOUSEWHEEL:
        e.kind = OV_EV_WHEEL;
        e.y = (f32)(s16)HIWORD(wp) / (f32)WHEEL_DELTA;
        return push_event(e);
    case WM_MOUSEHWHEEL:
        e.kind = OV_EV_WHEEL;
        e.x = (f32)(s16)HIWORD(wp) / (f32)WHEEL_DELTA;
        return push_event(e);
    case WM_CAPTURECHANGED:
        // Capture went away (title or OS): queue a button-up for every button (the push
        // path evicts stale events rather than dropping these), so none can stick down.
        for (u32 i = 0; i < 5; i++) {
            OverlayEvent up = {};
            up.kind = OV_EV_BUTTON;
            up.button = i;
            push_event(up);
        }
        return true;
    default:
        return false;
    }
}
