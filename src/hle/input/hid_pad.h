#pragma once

#include "common/types.h"
#include "hle/input/gameinput.h"

// Gamepads the host's GameInput doesn't expose, read through HID: DualSense, DualShock 4 and other pads
// with the same axis and button order. Pads that speak XInput are left to GameInput.

// Starts following pads as they come and go.
void hid_pad_start();
// The connected pad's state; neutral when there is none.
GiGamepadState hid_pad_state();
// Motor strengths (0 to 1), kept until changed. Only DualSense and DualShock 4 rumble.
void hid_pad_set_rumble(f32 low, f32 high);

// Rewrites an extended Bluetooth input report in place as the basic report the pad's descriptor covers.
void hid_pad_basic_report(u8* report);

#define HID_PAD_BLUETOOTH_REPORT_SIZE 78

// Writes the output report that sets the motors; `out` holds HID_PAD_BLUETOOTH_REPORT_SIZE zeroes.
void hid_pad_rumble_report(bool dualsense, bool bluetooth, u8 low, u8 high, u8* out);
