/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOCatalogue.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSUnserialize.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <mach/kmod.h>
#include <sys/errno.h>
#include "XiguaRuntimePhases27.h"
extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern uint32_t system_inshutdown;
extern volatile uint32_t xigua27_display_startup_stage;
extern volatile int xigua27_display_startup_result;
int OSKextLoadKextWithIdentifier(const char *);
int xigua27_touch_bridge_registered(IOService *);
int xigua27_touch_start_producer(IOService *);
IOService *native_hid_touch_allocate(void);
IOService *native_hid_power_key_allocate(void);
IOReturn native_hid_home_test_report(IOService *, bool);
IOReturn native_hid_power_test_report(IOService *, bool);
int xigua27_desktop_home_test(void);
extern volatile int native_owner_data_stage;
extern uint8_t native_owner_data_seed_sha256[32];
void native_hid_input_static_init(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
void xigua27_touch_start_async(void);
volatile uint32_t xigua27_hid_startup_stage;
volatile int xigua27_hid_startup_result;
}
namespace {
IOService *retainedHid;
IOService *retainedPowerKey;
// The iPhone collection has no generic digitizer personality. Match the real
// retained event driver only beneath this board's owned touchscreen service.
// Device identity and the driver's report/parser behavior remain unchanged.
const char touchEventPersonality[] = R"xml(
<array><dict>
 <key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>
 <key>IOClass</key><string>IOHIDEventDriver</string>
 <key>IOProviderClass</key><string>IOHIDInterface</string>
 <key>IOPersonalityName</key><string>xigua S3910 Standard Digitizer</string>
 <key>HIDDefaultBehavior</key><string></string>
 <key>DeviceUsagePairs</key><array><dict>
  <key>DeviceUsagePage</key><integer>13</integer>
  <key>DeviceUsage</key><integer>4</integer>
 </dict></array>
 <key>IOParentMatch</key><dict>
  <key>IOProviderClass</key><string>NativeHidInput</string>
  <key>IOPropertyMatch</key><dict>
   <key>Product</key><string>xigua S3910 Touch Screen</string>
   <key>Built-In</key><true/>
   <key>DisplayIntegrated</key><true/>
  </dict>
 </dict>
</dict></array>
)xml";
const char powerKeyEventPersonality[] = R"xml(
<array><dict>
 <key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>
 <key>IOClass</key><string>IOHIDEventDriver</string>
 <key>IOProviderClass</key><string>IOHIDInterface</string>
 <key>IOPersonalityName</key><string>xigua PMIC Power/Volume Keys</string>
 <key>IOProbeScore</key><integer>50000</integer>
 <key>HIDDefaultBehavior</key><string></string>
 <key>DeviceUsagePairs</key><array><dict>
  <key>DeviceUsagePage</key><integer>12</integer>
  <key>DeviceUsage</key><integer>1</integer>
 </dict></array>
 <key>IOParentMatch</key><dict>
  <key>IOProviderClass</key><string>NativeHidInput</string>
  <key>IOPropertyMatch</key><dict>
   <key>Product</key><string>xigua PMIC Power/Volume Keys</string>
   <key>Built-In</key><true/>
  </dict>
 </dict>
</dict></array>
)xml";

int installEventPersonality(const char *xml)
{
    if (!gIOCatalogue) return ENXIO;
    OSString *error = nullptr;
    OSObject *parsed = OSUnserializeXML(xml, &error);
    OSArray *profiles = OSDynamicCast(OSArray, parsed);
    int result = EINVAL;
    if (!error && profiles && profiles->getCount() == 1) {
        // Defer matching until the new owned provider registers below.
        result = gIOCatalogue->addDrivers(profiles, false) ? 0 : EIO;
    }
    OSSafeReleaseNULL(error);
    OSSafeReleaseNULL(parsed);
    return result;
}

int startPowerKey(IOService *parent)
{
    if (__atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE)) return EBUSY;
    int result = installEventPersonality(powerKeyEventPersonality);
    if (result) return result;

    IOService *device = native_hid_power_key_allocate();
    if (!device) return ENOMEM;
    if (!device->init() || !device->attach(parent)) {
        device->release();
        return EIO;
    }
    if (!device->start(parent)) {
        device->detach(parent);
        device->release();
        return EIO;
    }
    retainedPowerKey = device;
    retainedPowerKey->registerService();
    return 0;
}

void worker(void *,wait_result_t)
{
    xigua27_hid_startup_stage = 1;
    uint64_t deadline;
    clock_interval_to_deadline(120,NSEC_PER_SEC,&deadline);
    while (xigua27_display_startup_stage != 3 && mach_absolute_time() < deadline &&
           !__atomic_load_n(&system_inshutdown,__ATOMIC_ACQUIRE)) IOSleep(20);
    int result = ETIMEDOUT;
    uint32_t phase = 0;
    if (xigua27_display_startup_stage != 3 || xigua27_display_startup_result ||
        __atomic_load_n(&system_inshutdown,__ATOMIC_ACQUIRE)) goto done;
    result = xigua27_runtime_phase_begin("touch",10000,&phase);
    if (result) goto done;
    result = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    if (result) goto done;
    {
        const OSSymbol *name = OSSymbol::withCString("IOHIDDevice");
        const OSMetaClass *base = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        if (!base || base->getClassSize() != 208) { result = EINVAL; goto done; }
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) { result = ENOMEM; goto done; }
        native_hid_input_static_init();
        result = OSMetaClass::postModLoad(handle);
        if (result) goto done;
        result = installEventPersonality(touchEventPersonality);
        if (result) goto done;
        IOLog("XIGUA27 HID: scoped digitizer personality registered; event-driver match pending\n");
        IOService *parent = IOService::getResourceService();
        retainedHid = native_hid_touch_allocate();
        if (!parent || !retainedHid || !retainedHid->init() || !retainedHid->attach(parent) ||
            !retainedHid->start(parent) || !xigua27_touch_bridge_registered(retainedHid)) {
            result = EIO; goto done;
        }
        retainedHid->registerService();
        xigua27_hid_startup_stage = 2;
        // The retained registered HID service now owns its work loop and sink.
        // Registration has not started SPI. Physical init gets a fresh phase in
        // the real S3910 producer, after this software phase ends.
        result = xigua27_runtime_phase_end(phase);
        if (result) goto done;
        result = xigua27_touch_start_producer(retainedHid);
        const int keyResult = startPowerKey(parent);
        IOLog("XIGUA27 PWRKEY: HID registration result=%d\n", keyResult);
    }
done:
    xigua27_hid_startup_result = result;
    xigua27_hid_startup_stage = result ? 0xdead : 3;
    IOLog("XIGUA27 HID: startup stage=%u result=0x%x; physical readiness is producer health\n",
          xigua27_hid_startup_stage,unsigned(result));
    // Failed/uncertain software init remains retained; no speculative teardown.
    thread_terminate(current_thread());
    thread_block(THREAD_CONTINUE_NULL);
}
}
extern "C" void xigua27_touch_start_async(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("xigua27-physical-touch",&enabled,sizeof enabled) || enabled != 1) return;
    static uint32_t started;
    uint32_t zero = 0;
    if (!__atomic_compare_exchange_n(&started,&zero,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return;
    thread_t thread = THREAD_NULL;
    kern_return_t result = kernel_thread_start(worker,nullptr,&thread);
    if (result) { xigua27_hid_startup_result=result;xigua27_hid_startup_stage=0xdead;return; }
    thread_deallocate(thread);
}

namespace {
bool chosenEquals(DTEntry chosen, const char *name, uint32_t expected)
{
    const void *bytes = nullptr;
    unsigned size = 0;
    uint32_t value = 0;
    if (SecureDTGetProperty(chosen, name, &bytes, &size) != kSuccess ||
        !bytes || size != sizeof(value)) return false;
    memcpy(&value, bytes, sizeof(value));
    return value == expected;
}
}

extern "C" int xigua27_ufs_rom_data_ready(void);

extern "C" int xigua27_desktop_test_admission(void)
{
    DTEntry chosen;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        !chosenEquals(chosen, "xigua27-desktop-home-test", 1)) return ENOTSUP;
    if (chosenEquals(chosen, "xigua27-ufs-rom-data", 1)) {
        if (!chosenEquals(chosen, "ephemeral-storage", 0) || native_owner_data_stage != 4 ||
            !xigua27_ufs_rom_data_ready() ||
            __atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE)) return EPERM;
        return retainedPowerKey ? 0 : ENXIO;
    }
    // This digest identifies the disposable 24A446 setup seed before any
    // guest writes. The verified UFS Data path has no such RAM seed.
    static const uint8_t expectedSeed[32] = {
        0x02,0xd1,0xcb,0x6c,0x05,0xa3,0x95,0x2d,0x21,0x21,0x85,0xfa,0xe1,0x3a,0xdb,0x99,
        0xe9,0x2b,0x3d,0x2c,0x72,0x70,0xef,0xc5,0xcc,0x40,0xa0,0x4e,0xc1,0x04,0xc6,0x70,
    };
    // Verified clone of the same disposable seed with 512 MiB of additional free space.
    static const uint8_t expandedSeed[32] = {
        0x83,0x30,0x75,0x09,0xcb,0x7b,0x20,0x2e,0x93,0xa0,0xdf,0x1e,0xb6,0xb9,0x05,0x80,
        0xc8,0x01,0x45,0x67,0xd4,0xf8,0x04,0xce,0x85,0xd6,0x8c,0xd8,0xc3,0xcf,0x7d,0x3d,
    };
    // Fixed ordinary Home pages on the two checked scratch Data capacities.
    static const uint8_t seededHome[32] = {
        0x1e,0xf2,0x99,0xf9,0x28,0xbd,0xe2,0x52,0xc8,0x9d,0xdf,0xa4,0x2a,0x79,0xc1,0xb9,
        0xea,0x8e,0x6f,0x99,0x2d,0xcd,0x5d,0xb3,0xd3,0x62,0xc5,0xa0,0x04,0x98,0x54,0x01,
    };
    static const uint8_t seededHomeExpanded[32] = {
        0x76,0xe2,0x4f,0x7f,0x94,0x03,0x9b,0xaa,0x66,0x20,0xbb,0x22,0xdc,0x22,0xa5,0x0d,
        0xd3,0x35,0xd7,0xbd,0xb1,0xad,0xdd,0xd4,0xa7,0x9b,0x7f,0x89,0x57,0x09,0x24,0x79,
    };
    static const uint8_t stockDensitySeed[32] = {
        0xe4,0x24,0x13,0x5b,0x83,0x29,0x1c,0x41,0x60,0xf2,0x19,0xf9,0xbe,0xcc,0x45,0xf1,
        0x8c,0x65,0x96,0x73,0x61,0x32,0xce,0x51,0x83,0x15,0x63,0x51,0xe3,0xc8,0x64,0x51,
    };
    const bool useStockDensity = chosenEquals(chosen, "xigua27-desktop-stock-home", 1);
    const bool seedMatches = useStockDensity ?
        !memcmp(native_owner_data_seed_sha256, stockDensitySeed, sizeof(stockDensitySeed)) :
        (!memcmp(native_owner_data_seed_sha256, expectedSeed, sizeof(expectedSeed)) ||
         !memcmp(native_owner_data_seed_sha256, expandedSeed, sizeof(expandedSeed)) ||
         !memcmp(native_owner_data_seed_sha256, seededHome, sizeof(seededHome)) ||
         !memcmp(native_owner_data_seed_sha256, seededHomeExpanded, sizeof(seededHomeExpanded)));
    if (!chosenEquals(chosen, "xigua27-ufs-rom-data", 0) ||
        !chosenEquals(chosen, "ephemeral-storage", 1) || native_owner_data_stage != 4 ||
        !seedMatches ||
        __atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE)) return EPERM;
    return retainedPowerKey ? 0 : ENXIO;
}

extern "C" int xigua27_desktop_home_test(void)
{
    const int admitted = xigua27_desktop_test_admission();
    if (admitted) return admitted;
    const IOReturn down = native_hid_home_test_report(retainedPowerKey, true);
    IOSleep(100);
    IOReturn up = native_hid_home_test_report(retainedPowerKey, false);
    for (unsigned retry = 0; up && retry < 2; ++retry) {
        IOSleep(10);
        up = native_hid_home_test_report(retainedPowerKey, false);
    }
    IOLog("XIGUA27 DESKTOP-HOME-TEST: Consumer Menu press=0x%x release=0x%x\n",
          unsigned(down), unsigned(up));
    return !down && !up ? 0 : EIO;
}

#include "XiguaUiPowerPulse27.inc"
