#include "hle/input/hid_pad.h"

#include <windows.h>

#include <cfgmgr32.h>
#include <hidsdi.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "common/log.h"

namespace {

enum Axis {
    AXIS_LEFT_X,
    AXIS_LEFT_Y,
    AXIS_RIGHT_X,
    AXIS_RIGHT_Y,
    AXIS_LEFT_TRIGGER,
    AXIS_RIGHT_TRIGGER,
    AXIS_HAT,
    AXIS_COUNT
};

const USAGE k_axis_usages[AXIS_COUNT] = {
    HID_USAGE_GENERIC_X,  HID_USAGE_GENERIC_Y,  HID_USAGE_GENERIC_Z,         HID_USAGE_GENERIC_RZ,
    HID_USAGE_GENERIC_RX, HID_USAGE_GENERIC_RY, HID_USAGE_GENERIC_HATSWITCH,
};

// HID buttons 1 to 12. The triggers' buttons (7 and 8) only matter on pads without trigger axes.
const u32 k_buttons[12] = {GI_BTN_X, GI_BTN_A, GI_BTN_B,    GI_BTN_Y,    GI_BTN_LB, GI_BTN_RB,
                           0,        0,        GI_BTN_VIEW, GI_BTN_MENU, GI_BTN_LS, GI_BTN_RS};

// Clockwise from up.
const u32 k_hat_buttons[8] = {
    GI_BTN_DPAD_UP,    GI_BTN_DPAD_UP | GI_BTN_DPAD_RIGHT,
    GI_BTN_DPAD_RIGHT, GI_BTN_DPAD_DOWN | GI_BTN_DPAD_RIGHT,
    GI_BTN_DPAD_DOWN,  GI_BTN_DPAD_DOWN | GI_BTN_DPAD_LEFT,
    GI_BTN_DPAD_LEFT,  GI_BTN_DPAD_UP | GI_BTN_DPAD_LEFT,
};

// Sticks rest slightly off centre, which would count as input.
const f32 STICK_DEADZONE = 0.1f;
// DualSense stops its motors about 5 s after the last report that set them.
const u64 RUMBLE_REFRESH_MS = 2000;
// Larger than any gamepad's reports (Bluetooth ones are 547 bytes).
const u32 REPORT_MAX = 1024;

struct AxisRange {
    bool present;
    s32 min;
    s32 max;
    u32 bits;
};

struct HidPad {
    HANDLE file;
    PHIDP_PREPARSED_DATA preparsed;
    u32 input_size;
    u32 output_size;
    AxisRange axes[AXIS_COUNT];
    bool rumbles;
    bool dualsense;
    bool bluetooth;
};

SRWLOCK g_pad_lock = SRWLOCK_INIT;
GiGamepadState g_pad_state;
u8 g_rumble_low;
u8 g_rumble_high;
HANDLE g_devices_changed;

bool read_axis(const HidPad& pad, Axis axis, u8* report, s32* value) {
    ULONG raw = 0;
    if (!pad.axes[axis].present ||
        HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_GENERIC, 0, k_axis_usages[axis], &raw, pad.preparsed,
                           (PCHAR)report, pad.input_size) != HIDP_STATUS_SUCCESS)
        return false;
    u32 unused_bits = 32 - pad.axes[axis].bits;
    *value = pad.axes[axis].min < 0 ? (s32)(raw << unused_bits) >> unused_bits : (s32)raw;
    return true;
}

// 0 to 1 over the axis's range.
f32 axis_fraction(const AxisRange& range, s32 value) {
    return (f32)(value - range.min) / (f32)(range.max - range.min);
}

void set_stick(const HidPad& pad, Axis axis_x, const s32* values, f32* out_x, f32* out_y) {
    f32 x = axis_fraction(pad.axes[axis_x], values[axis_x]) * 2.0f - 1.0f;
    f32 y = 1.0f - axis_fraction(pad.axes[axis_x + 1], values[axis_x + 1]) * 2.0f; // HID's Y points down
    f32 length = sqrtf(x * x + y * y);
    if (length <= STICK_DEADZONE)
        return;
    f32 scale = (fminf(length, 1.0f) - STICK_DEADZONE) / ((1.0f - STICK_DEADZONE) * length);
    *out_x = x * scale;
    *out_y = y * scale;
}

// False for reports that don't hold the pad's controls.
bool parse_report(const HidPad& pad, u8* report, GiGamepadState* out) {
    s32 values[AXIS_COUNT] = {};
    for (u32 i = AXIS_LEFT_X; i <= AXIS_RIGHT_Y; i++)
        if (!read_axis(pad, (Axis)i, report, &values[i]))
            return false;

    USAGE pressed[32];
    ULONG pressed_count = ARRAYSIZE(pressed);
    if (HidP_GetUsages(HidP_Input, HID_USAGE_PAGE_BUTTON, 0, pressed, &pressed_count, pad.preparsed,
                       (PCHAR)report, pad.input_size) != HIDP_STATUS_SUCCESS)
        return false;

    GiGamepadState s = {};
    set_stick(pad, AXIS_LEFT_X, values, &s.left_thumbstick_x, &s.left_thumbstick_y);
    set_stick(pad, AXIS_RIGHT_X, values, &s.right_thumbstick_x, &s.right_thumbstick_y);
    for (ULONG i = 0; i < pressed_count; i++) {
        if (pressed[i] >= 1 && pressed[i] <= ARRAYSIZE(k_buttons))
            s.buttons |= k_buttons[pressed[i] - 1];
        if (pressed[i] == 7)
            s.left_trigger = 1.0f;
        if (pressed[i] == 8)
            s.right_trigger = 1.0f;
    }
    s32 value;
    if (read_axis(pad, AXIS_LEFT_TRIGGER, report, &value))
        s.left_trigger = axis_fraction(pad.axes[AXIS_LEFT_TRIGGER], value);
    if (read_axis(pad, AXIS_RIGHT_TRIGGER, report, &value))
        s.right_trigger = axis_fraction(pad.axes[AXIS_RIGHT_TRIGGER], value);
    if (read_axis(pad, AXIS_HAT, report, &value)) { // out of range when centred
        u32 direction = (u32)(value - pad.axes[AXIS_HAT].min);
        if (direction < ARRAYSIZE(k_hat_buttons))
            s.buttons |= k_hat_buttons[direction];
    }
    *out = s;
    return true;
}

void close_pad(HidPad* pad) {
    if (pad->preparsed)
        HidD_FreePreparsedData(pad->preparsed);
    CloseHandle(pad->file);
}

bool open_pad(const wchar_t* path, HidPad* pad) {
    *pad = {};
    pad->file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr);
    if (pad->file == INVALID_HANDLE_VALUE)
        return false;

    HIDP_CAPS caps = {};
    if (!HidD_GetPreparsedData(pad->file, &pad->preparsed) ||
        HidP_GetCaps(pad->preparsed, &caps) != HIDP_STATUS_SUCCESS ||
        caps.UsagePage != HID_USAGE_PAGE_GENERIC || caps.Usage != HID_USAGE_GENERIC_GAMEPAD ||
        caps.InputReportByteLength > REPORT_MAX || caps.OutputReportByteLength > REPORT_MAX) {
        close_pad(pad);
        return false;
    }
    pad->input_size = caps.InputReportByteLength;
    pad->output_size = caps.OutputReportByteLength;

    for (u32 i = 0; i < AXIS_COUNT; i++) {
        HIDP_VALUE_CAPS value = {};
        USHORT count = 1;
        NTSTATUS status = HidP_GetSpecificValueCaps(HidP_Input, HID_USAGE_PAGE_GENERIC, 0, k_axis_usages[i],
                                                    &value, &count, pad->preparsed);
        if ((status != HIDP_STATUS_SUCCESS && status != HIDP_STATUS_BUFFER_TOO_SMALL) || !count)
            continue;
        AxisRange& range = pad->axes[i];
        range = {true, value.LogicalMin, value.LogicalMax, value.BitSize};
        if (range.max <= range.min) // an unsigned maximum that its descriptor item sign-extended
            range.max = (s32)((1u << (value.BitSize & 31)) - 1);
        range.present = range.max > range.min;
    }
    for (u32 i = AXIS_LEFT_X; i <= AXIS_RIGHT_Y; i++) {
        if (!pad->axes[i].present) {
            close_pad(pad);
            return false;
        }
    }

    HIDD_ATTRIBUTES id = {};
    id.Size = sizeof(id);
    if (HidD_GetAttributes(pad->file, &id) && id.VendorID == 0x054C) {
        pad->dualsense = id.ProductID == 0x0CE6 || id.ProductID == 0x0DF2; // the second is the Edge
        // Two DualShock 4 revisions and Sony's wireless adapter, which speaks the USB protocol.
        pad->rumbles =
            pad->dualsense || id.ProductID == 0x05C4 || id.ProductID == 0x09CC || id.ProductID == 0x0BA0;
        pad->bluetooth = pad->input_size != 64;
    }
    LOG_I("input", "HID gamepad connected (%04x:%04x%s)", id.VendorID, id.ProductID,
          pad->bluetooth ? ", Bluetooth" : "");
    return true;
}

bool find_pad(HidPad* pad) {
    GUID hid;
    HidD_GetHidGuid(&hid);
    ULONG size = 0;
    if (CM_Get_Device_Interface_List_SizeW(&size, &hid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) !=
        CR_SUCCESS)
        return false;
    wchar_t* paths = (wchar_t*)calloc(size, sizeof(wchar_t));
    if (!paths)
        return false;
    bool found = false;
    if (CM_Get_Device_Interface_ListW(&hid, nullptr, paths, size, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) ==
        CR_SUCCESS) {
        for (wchar_t* path = paths; *path && !found; path += wcslen(path) + 1) {
            CharUpperW(path);
            // "IG_" marks the HID side of an XInput pad.
            found = !wcsstr(path, L"IG_") && open_pad(path, pad);
        }
    }
    free(paths);
    return found;
}

// Returns when the pad is gone.
void follow_pad(const HidPad& pad) {
    u8 report[REPORT_MAX];
    DWORD size = 0;
    u8 low = 0, high = 0;
    u64 rumble_ms = 0;
    while (ReadFile(pad.file, report, pad.input_size, &size, nullptr)) {
        if (pad.rumbles && pad.bluetooth)
            hid_pad_basic_report(report);
        GiGamepadState state;
        bool parsed = parse_report(pad, report, &state);

        AcquireSRWLockExclusive(&g_pad_lock);
        if (parsed)
            g_pad_state = state;
        u8 want_low = g_rumble_low, want_high = g_rumble_high;
        ReleaseSRWLockExclusive(&g_pad_lock);

        u64 now = GetTickCount64();
        if (!pad.rumbles || (want_low == low && want_high == high &&
                             ((!low && !high) || now - rumble_ms < RUMBLE_REFRESH_MS)))
            continue;
        u8 output[REPORT_MAX] = {};
        hid_pad_rumble_report(pad.dualsense, pad.bluetooth, want_low, want_high, output);
        WriteFile(pad.file, output, pad.output_size, &size, nullptr);
        low = want_low;
        high = want_high;
        rumble_ms = now;
    }
}

DWORD WINAPI pad_thread(void*) {
    for (;;) {
        WaitForSingleObject(g_devices_changed, INFINITE);
        HidPad pad;
        if (!find_pad(&pad))
            continue;
        follow_pad(pad);
        close_pad(&pad);
        AcquireSRWLockExclusive(&g_pad_lock);
        g_pad_state = {};
        ReleaseSRWLockExclusive(&g_pad_lock);
        LOG_I("input", "HID gamepad disconnected");
    }
}

DWORD CALLBACK on_devices_changed(HCMNOTIFICATION, void*, CM_NOTIFY_ACTION, CM_NOTIFY_EVENT_DATA*, DWORD) {
    SetEvent(g_devices_changed);
    return ERROR_SUCCESS;
}

} // namespace

void hid_pad_start() {
    g_devices_changed = CreateEventW(nullptr, FALSE, TRUE, nullptr); // set: look for a pad right away
    CM_NOTIFY_FILTER filter = {};
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
    HidD_GetHidGuid(&filter.u.DeviceInterface.ClassGuid);
    HCMNOTIFICATION notification;
    if (CM_Register_Notification(&filter, nullptr, on_devices_changed, &notification) != CR_SUCCESS)
        LOG_W("input", "no device notifications: HID gamepads must be connected at startup");
    HANDLE thread = CreateThread(nullptr, 0, pad_thread, nullptr, 0, nullptr);
    if (!thread) {
        LOG_W("input", "HID gamepad thread creation failed");
        return;
    }
    SetThreadDescription(thread, L"sludgemu HID gamepad");
    CloseHandle(thread);
}

GiGamepadState hid_pad_state() {
    AcquireSRWLockShared(&g_pad_lock);
    GiGamepadState state = g_pad_state;
    ReleaseSRWLockShared(&g_pad_lock);
    return state;
}

void hid_pad_set_rumble(f32 low, f32 high) {
    AcquireSRWLockExclusive(&g_pad_lock);
    g_rumble_low = (u8)(fminf(fmaxf(low, 0.0f), 1.0f) * 255.0f);
    g_rumble_high = (u8)(fminf(fmaxf(high, 0.0f), 1.0f) * 255.0f);
    ReleaseSRWLockExclusive(&g_pad_lock);
}

// Basic report: id 1, four stick axes, three button bytes, two triggers.
void hid_pad_basic_report(u8* report) {
    if (report[0] == 0x11) { // DualShock 4: the same fields, two bytes later
        memmove(report + 1, report + 3, 9);
        report[0] = 1;
    } else if (report[0] == 0x31) { // DualSense: triggers and a counter come before the buttons
        const u8 basic[10] = {1,         report[2],  report[3],  report[4], report[5],
                              report[9], report[10], report[11], report[6], report[7]};
        memcpy(report, basic, sizeof(basic));
    }
}

void hid_pad_rumble_report(bool dualsense, bool bluetooth, u8 low, u8 high, u8* out) {
    u8* motors;
    if (dualsense) {
        u8* effects = out + (bluetooth ? 2 : 1);
        out[0] = bluetooth ? 0x31 : 0x02;
        if (bluetooth)
            out[1] = 0x02;
        effects[0] = 0x03; // motors emulate rumble instead of playing haptic audio
        motors = effects + 2;
    } else {
        out[0] = bluetooth ? 0x11 : 0x05;
        if (bluetooth)
            out[1] = 0xC0;             // HID data, with a checksum
        out[bluetooth ? 3 : 1] = 0x01; // sets the motors only
        motors = out + (bluetooth ? 6 : 4);
    }
    motors[0] = high;
    motors[1] = low;
    if (bluetooth) {
        // CRC-32 of the report and the Bluetooth header byte (0xA2) before it.
        u32 crc = ~0u;
        for (s32 i = -1; i < HID_PAD_BLUETOOTH_REPORT_SIZE - 4; i++) {
            crc ^= i < 0 ? 0xA2 : out[i];
            for (u32 bit = 0; bit < 8; bit++)
                crc = (crc >> 1) ^ (crc & 1 ? 0xEDB88320u : 0);
        }
        crc = ~crc;
        memcpy(out + HID_PAD_BLUETOOTH_REPORT_SIZE - sizeof(crc), &crc, sizeof(crc));
    }
}
