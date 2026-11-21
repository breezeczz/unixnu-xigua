/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XIGUA_PMIC_POWER_KEY_27_H
#define XIGUA_PMIC_POWER_KEY_27_H

#include <stdint.h>

class IOMemoryMap;

class XiguaPmicPowerKey27 {
    IOMemoryMap *observer = nullptr;
    int apid = -1;
    int volDownApid = -1;

    int readByte(int targetApid, uint8_t reg, uint8_t &value) const;

public:
    // Matches NativeHidInput Report 2 Consumer bit layout:
    // bit 0 = Home/Menu (0x40), bit 1 = Power (0x30),
    // bit 2 = Volume Increment (0xE9), bit 3 = Volume Decrement (0xEA).
    static constexpr uint8_t kKeyPower = 1u << 1;
    static constexpr uint8_t kKeyVolumeUp = 1u << 2;
    static constexpr uint8_t kKeyVolumeDown = 1u << 3;
    static constexpr uint8_t kAllKeysMask = kKeyPower | kKeyVolumeUp | kKeyVolumeDown;

    int open();
    int readKeys(uint8_t &mask) const;
    int read(bool &pressed) const;
    bool hasVolumeDown() const { return volDownApid >= 0; }
    void close();
};

#endif
