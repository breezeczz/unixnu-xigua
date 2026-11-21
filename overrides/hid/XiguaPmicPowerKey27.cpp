/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include "BootResetCore.h"
#include "XiguaPmicPowerKey27.h"

extern "C" int xigua27_spmi_read(volatile uint32_t *, uint8_t, uint8_t, uint32_t *)
    __attribute__((weak_import));

namespace {
// xigua SPMI bus 0 (0x0c400000), EE 0:
// - PMK8550 SID 0, pon_hlos@1300 (PPID 0x013): INT_RT_STS (0x10)
//   bit 7 = KPDPWR (Power key, active-high)
//   bit 6 = RESIN  (Volume Up on OnePlus Ace 2 Pro / xigua, linux,code=0x73, active-high)
// - PM8550 SID 1, pinctrl@8800 GPIO 6 at 0x8d00 (PPID 0x18D): STATUS1 (0x08)
//   bit 7 = STATUS_OK (enabled), bit 0 = VAL (Volume Down, linux,code=0x72, active-low)
constexpr unsigned ponPpid = 0x013;
constexpr uint8_t ponRealtimeStatus = 0x10;
constexpr uint8_t ponPowerKey = 1u << 7;
constexpr uint8_t ponResinKey = 1u << 6;

constexpr unsigned volDownPpid = 0x18d;
constexpr uint8_t gpioStatus1 = 0x08;
constexpr uint8_t gpioStatusOk = 1u << 7;
constexpr uint8_t gpioStatusVal = 1u << 0;

constexpr unsigned irqOwnerPresent = 1u << 24;

IOMemoryMap *mapRegisters(uint64_t base, unsigned length, IOOptionBits access)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(base, length);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache | access) : nullptr;
    OSSafeReleaseNULL(memory);
    return map;
}

int findPonApid(IOMemoryMap *core, IOMemoryMap *config)
{
    if (!core || !config) return -1;
    auto *registers = reinterpret_cast<volatile uint32_t *>(core->getVirtualAddress());
    auto *owners = reinterpret_cast<volatile uint32_t *>(config->getVirtualAddress());
    uint32_t version = registers[0];
    uint32_t count = registers[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
    if (version < BR_VERSION_V7_MIN || version >= BR_VERSION_V8_MIN || !count || count > 1024)
        return -1;

    int selected = -1;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t entry = registers[BR_APID_MAP / 4 + i];
        if (((entry >> 8) & 0xfff) != ponPpid || !(entry & irqOwnerPresent) || (owners[i] & 7u))
            continue;
        if (selected >= 0) return -1;
        selected = static_cast<int>(i);
    }
    return selected;
}

int findPeripheralApid(IOMemoryMap *core, IOMemoryMap *config, unsigned ppid)
{
    if (!core || !config) return -1;
    auto *registers = reinterpret_cast<volatile uint32_t *>(core->getVirtualAddress());
    auto *owners = reinterpret_cast<volatile uint32_t *>(config->getVirtualAddress());
    uint32_t version = registers[0];
    uint32_t count = registers[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
    if (version < BR_VERSION_V7_MIN || version >= BR_VERSION_V8_MIN || !count || count > 1024)
        return -1;

    int best = -1;
    int bestScore = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t entry = registers[BR_APID_MAP / 4 + i];
        if (!entry || ((entry >> 8) & 0xfff) != ppid) continue;
        const bool ee0 = (owners[i] & 7u) == 0;
        const bool irqOwned = (entry & irqOwnerPresent) != 0;
        const int score = 1 + (ee0 ? 2 : 0) + (irqOwned ? 4 : 0);
        if (score > bestScore) {
            bestScore = score;
            best = static_cast<int>(i);
        }
    }
    return best;
}
}

int XiguaPmicPowerKey27::readByte(int targetApid, uint8_t reg, uint8_t &value) const
{
    if (!observer || targetApid < 0) return ENXIO;
    auto *registers = reinterpret_cast<volatile uint32_t *>(observer->getVirtualAddress());
    if (xigua27_spmi_read) {
        uint32_t raw = 0;
        int error = xigua27_spmi_read(registers + targetApid * BR_OBS_APID_STRIDE / sizeof(uint32_t),
            reg, 1, &raw);
        if (error) return error;
        value = static_cast<uint8_t>(raw & 0xffu);
        return 0;
    }
    const br_arbiter ee0 = {nullptr, nullptr, 0};
    uint8_t raw = 0;
    int status = br_read8(registers, &ee0, targetApid, reg, &raw);
    __asm__ volatile("dsb sy" ::: "memory");
    if (status) return status == 1 ? ETIMEDOUT : EIO;
    value = raw;
    return 0;
}

int XiguaPmicPowerKey27::open()
{
    IOMemoryMap *core = mapRegisters(0x0c400000, 0x3000, kIOMapReadOnly);
    IOMemoryMap *config = mapRegisters(0x0c42d000, 0x4000, kIOMapReadOnly);
    apid = findPonApid(core, config);
    volDownApid = findPeripheralApid(core, config, volDownPpid);
    OSSafeReleaseNULL(config);
    OSSafeReleaseNULL(core);
    if (apid < 0) return ENXIO;

    // Only the EE 0 observer window is writable, to issue extended reads.
    observer = mapRegisters(0x0c440000, BR_OBS_EE_STRIDE, 0);
    if (!observer) return ENOMEM;

    if (volDownApid >= 0) {
        uint8_t status1 = 0;
        const int rc = readByte(volDownApid, gpioStatus1, status1);
        if (rc != 0 || !(status1 & gpioStatusOk)) {
            IOLog("XIGUA27 PWRKEY: PM8550 SID1 GPIO6 APID=%d disabled rc=%d status1=0x%02x\n",
                  volDownApid, rc, unsigned(status1));
            volDownApid = -1;
        } else {
            IOLog("XIGUA27 PWRKEY: PMK8550 SID0 PON APID=%d (Power+VolUp), PM8550 SID1 GPIO6 APID=%d (VolDown status1=0x%02x)\n",
                  apid, volDownApid, unsigned(status1));
            return 0;
        }
    }
    IOLog("XIGUA27 PWRKEY: PMK8550 SID0 PON APID=%d (Power+VolUp, VolDown unavailable)\n", apid);
    return 0;
}

int XiguaPmicPowerKey27::readKeys(uint8_t &mask) const
{
    uint8_t pon = 0;
    int error = readByte(apid, ponRealtimeStatus, pon);
    if (error) return error;

    uint8_t out = 0;
    if (pon & ponPowerKey) out |= kKeyPower;
    if (pon & ponResinKey) out |= kKeyVolumeUp;

    if (volDownApid >= 0) {
        uint8_t status1 = 0;
        if (readByte(volDownApid, gpioStatus1, status1) == 0 && (status1 & gpioStatusOk)) {
            if ((status1 & gpioStatusVal) == 0) out |= kKeyVolumeDown;
        }
    }
    mask = out;
    return 0;
}

int XiguaPmicPowerKey27::read(bool &pressed) const
{
    uint8_t mask = 0;
    const int error = readKeys(mask);
    if (error) return error;
    pressed = (mask & kKeyPower) != 0;
    return 0;
}

void XiguaPmicPowerKey27::close()
{
    OSSafeReleaseNULL(observer);
    apid = -1;
    volDownApid = -1;
}
