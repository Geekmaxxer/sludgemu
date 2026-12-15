// Tests for the DualSense and DualShock 4 report layouts (hle/input/hid_pad).

#include <string.h>

#include "hle/input/hid_pad.h"
#include "test.h"

void test_hid_pad() {
    const u8 basic[10] = {1, 10, 11, 12, 13, 20, 21, 22, 30, 31};

    u8 report[HID_PAD_BLUETOOTH_REPORT_SIZE] = {0x31, 0, 10, 11, 12, 13, 30, 31, 99, 20, 21, 22};
    hid_pad_basic_report(report);
    CHECK(memcmp(report, basic, sizeof(basic)) == 0);

    u8 ds4[HID_PAD_BLUETOOTH_REPORT_SIZE] = {0x11, 0xC0, 0, 10, 11, 12, 13, 20, 21, 22, 30, 31};
    hid_pad_basic_report(ds4);
    CHECK(memcmp(ds4, basic, sizeof(basic)) == 0);

    hid_pad_basic_report(ds4); // already basic: unchanged
    CHECK(memcmp(ds4, basic, sizeof(basic)) == 0);

    u8 usb[HID_PAD_BLUETOOTH_REPORT_SIZE] = {};
    hid_pad_rumble_report(true, false, 200, 100, usb);
    CHECK(usb[0] == 0x02 && usb[1] == 0x03 && usb[3] == 100 && usb[4] == 200);

    u8 ds4_usb[HID_PAD_BLUETOOTH_REPORT_SIZE] = {};
    hid_pad_rumble_report(false, false, 200, 100, ds4_usb);
    CHECK(ds4_usb[0] == 0x05 && ds4_usb[1] == 0x01 && ds4_usb[4] == 100 && ds4_usb[5] == 200);

    // CRC-32 run over data followed by its own checksum leaves a fixed residue.
    for (int dualsense = 0; dualsense < 2; dualsense++) {
        u8 out[1 + HID_PAD_BLUETOOTH_REPORT_SIZE] = {0xA2};
        hid_pad_rumble_report(dualsense != 0, true, 200, 100, out + 1);
        u32 crc = ~0u;
        for (u8 byte : out) {
            crc ^= byte;
            for (int bit = 0; bit < 8; bit++)
                crc = (crc >> 1) ^ (crc & 1 ? 0xEDB88320u : 0);
        }
        CHECK(crc == 0xDEBB20E3u);
    }
}
