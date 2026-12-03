/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/device_tree.h>
#include "XiguaBattery27.h"
#include "XiguaGauge27.h"

extern "C" kern_return_t thread_terminate(thread_t);
extern "C" uint32_t system_inshutdown;
extern "C" volatile int32_t xigua27_battery_temp_centi_c;
volatile int32_t xigua27_battery_temp_centi_c = 0;
#ifdef XIGUA27_CHARGER_RUNTIME
#include "XiguaCharger27.h"
#include "XiguaPowerCapture27.h"
#endif

class XiguaBattery27 final : public IOPMPowerSource {
    OSDeclareDefaultStructors(XiguaBattery27)

    void setNumber(const char *key, int value)
    {
        OSSharedPtr<const OSSymbol> name(OSSymbol::withCString(key), OSNoRetain);
        OSSharedPtr<OSNumber> number(OSNumber::withNumber(static_cast<uint32_t>(value), 32), OSNoRetain);
        setPSProperty(name.get(), number.get());
    }

    void setFlag(const char *key, bool value)
    {
        OSSharedPtr<const OSSymbol> name(OSSymbol::withCString(key), OSNoRetain);
        setPSProperty(name.get(), value ? kOSBooleanTrue : kOSBooleanFalse);
    }

public:
    void update(const Bq28z610Snapshot *sample, int external)
    {
        const bool gaugeCharging = sample && sample->current_ma > 0 && !sample->discharging;
        const bool connected = (external == 1) || (external < 0 && gaugeCharging);
        const bool charging = connected && (!sample || !sample->fully_charged);
        setFlag("XiguaSampleValid", sample != nullptr);
        setFlag("XiguaExternalPowerValid", external >= 0);
        setExternalConnected(connected);
        setExternalChargeCapable(connected);
        setIsCharging(charging);
        setTimeRemaining(sample ? (charging ? sample->full_min : sample->empty_min) : -1);

        if (sample) {
            // Use the gauge SOC for the displayed ratio and preserve raw pack mAh.
            const unsigned capacity = (sample->full_mah * sample->percent + 50) / 100;
            setBatteryInstalled(true);
            setCurrentCapacity(capacity);
            setMaxCapacity(sample->full_mah);
            setAmperage(sample->current_ma);
            setVoltage(sample->pack_mv);
            setCycleCount(sample->cycles);
            setAtCriticalLevel(sample->depleted && sample->percent == 0);
            setAtWarnLevel(sample->percent <= 10);
            setNumber("StateOfCharge", sample->percent);
            setNumber("Temperature", sample->temperature_centi_c);
            setNumber("InstantAmperage", sample->current_ma);
            setNumber("AppleRawCurrentCapacity", sample->remaining_mah);
            setNumber("AppleRawMaxCapacity", sample->full_mah);
            setNumber("NominalChargeCapacity", sample->full_mah);
            setFlag("FullyCharged", sample->fully_charged);
        }

        OSSharedPtr<OSDictionary> legacy(OSDictionary::withCapacity(6), OSNoRetain);
        if (legacy) {
            const char *keys[] = {kIOBatteryCurrentChargeKey, kIOBatteryCapacityKey, kIOBatteryVoltageKey,
                kIOBatteryAmperageKey, kIOBatteryCycleCountKey, kIOBatteryFlagsKey};
            const uint32_t values[] = {currentCapacity(), maxCapacity(), voltage(),
                static_cast<uint32_t>(amperage()), cycleCount(),
                static_cast<uint32_t>(kIOBatteryInstalled |
                    (connected ? kIOBatteryChargerConnect : 0) | (charging ? kIOBatteryCharge : 0))};
            for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
                OSSharedPtr<OSNumber> number(OSNumber::withNumber(values[i], 32), OSNoRetain);
                if (number)
                    legacy->setObject(keys[i], number.get());
            }
            setLegacyIOBatteryInfo(legacy.get());
        }
        updateStatus();
    }
};

OSDefineMetaClassAndStructors(XiguaBattery27, IOPMPowerSource)

namespace {
unsigned stopping;
#ifdef XIGUA27_CHARGER_RUNTIME
bool capturePower;
#endif

XiguaBattery27 *attachBattery()
{
    OSSharedPtr<XiguaBattery27> battery(OSTypeAlloc(XiguaBattery27), OSNoRetain);
    IOService *provider = IOService::getPlatform();
    if (!battery || !provider || !battery->init() || !battery->attach(provider))
        return nullptr;
    if (!battery->start(provider)) {
        battery->detach(provider);
        return nullptr;
    }
    return battery.detach();
}

void batteryWorker(void *, wait_result_t)
{
    XiguaBattery27 *battery = nullptr;
    unsigned updates = 0;
    int lastError = -1;
#ifdef XIGUA27_CHARGER_RUNTIME
    int lastExternal = -1;
    uint64_t nextSample = 0;
#endif
    while (!__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&system_inshutdown, __ATOMIC_RELAXED)) {
#ifdef XIGUA27_CHARGER_RUNTIME
        const int external = xigua27_charger_poll();
        const uint64_t now = mach_absolute_time();
        if (external == lastExternal && now < nextSample) {
            IOSleep(200);
            continue;
        }
        lastExternal = external;
        clock_interval_to_deadline(5, kSecondScale, &nextSample);
#else
        const int external = -1;
#endif
        Bq28z610Snapshot sample;
        const int error = xigua27_gauge_read(sample);
        if (!error) {
            __atomic_store_n(&xigua27_battery_temp_centi_c, sample.temperature_centi_c, __ATOMIC_RELAXED);
        }
        bool first = false;
        if (!error && !battery) {
            battery = attachBattery();
            first = battery != nullptr;
        }
        if (battery)
            battery->update(error ? nullptr : &sample, external);
        if (first) {
            battery->registerService();
            IOLog("XIGUA27 battery: registered IOPMPowerSource\n");
        }
        if (!error && battery) {
            ++updates;
#ifdef XIGUA27_CHARGER_RUNTIME
            if (capturePower) {
                XiguaPowerInput27 input;
                xigua27_charger_input(input, external);
                xigua27_power_capture_sample(updates, sample.percent, sample.pack_mv,
                    sample.current_ma, battery->isCharging(), input);
            }
#endif
            IOLog("XIGUA27 battery: sample=%u soc=%d mv=%d ma=%d temp=%d remain=%d full=%d external=%d charging=%d valid=%x\n",
                updates, sample.percent, sample.pack_mv, sample.current_ma, sample.temperature_centi_c,
                sample.remaining_mah, sample.full_mah, external, battery->isCharging(), sample.valid);
        } else if (error != lastError) {
            IOLog("XIGUA27 battery: sample unavailable error=%d provider=%d\n", error, battery != nullptr);
        }
        lastError = error;
#ifdef XIGUA27_CHARGER_RUNTIME
        IOSleep(200);
#else
        IOSleep(5000);
#endif
    }
    thread_terminate(current_thread());
    thread_block(THREAD_CONTINUE_NULL);
}
}

extern "C" int xigua27_battery_selected(void)
{
    DTEntry chosen;
    const void *value;
    unsigned length;
    uint32_t enable;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-battery", &value, &length) != kSuccess ||
        !value || length != sizeof(enable))
        return false;
    memcpy(&enable, value, sizeof(enable));
    return enable == 1;
}

extern "C" void xigua27_battery_start(void)
{
    if (!xigua27_battery_selected())
        return;
#ifdef XIGUA27_CHARGER_RUNTIME
    capturePower = xigua27_power_capture_start();
#endif
    thread_t worker = THREAD_NULL;
    const kern_return_t result = kernel_thread_start(batteryWorker, nullptr, &worker);
    IOLog("XIGUA27 battery: worker start result=%d\n", result);
    if (result == KERN_SUCCESS)
        thread_deallocate(worker);
}

extern "C" void xigua27_battery_stop(void)
{
    __atomic_store_n(&stopping, 1, __ATOMIC_RELEASE);
}
