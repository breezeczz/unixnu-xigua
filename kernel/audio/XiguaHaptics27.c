// SPDX-License-Identifier: BSD-2-Clause-Patent
// PM8550B HAP525_HV, xigua SID 7. Register descriptions and playback
// sequencing reference OnePlusOSS 30483bd5380464b2fcdec9d5002ba4e4086620a0,
// drivers/input/misc/qcom-hv-haptics.c, and the captured xigua live FDT.
#include <IOKit/IOLib.h>
#include <vm/memory_types.h>
#include <arm/machine_routines.h>
#include <arm/memory_types.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "BootResetCore.h"
#include "XiguaHapticsAudio.h"

enum {
    kConfig = 0x7f0,
    kPattern = 0x7f1,
    kBoost = 0x7f2,
    kRevision = 0x01,
    kPower = 0x0b,
    kFault = 0x0c,
    kAutoResFault = 0x02,
    kEnable = 0x46,
    kVmax = 0x48,
    kWaveform = 0x49,
    kPlay = 0x4c,
    kSoundWire = 0x4e,
    kDriveDuty = 0x60,
    kAutores = 0x63,
    kAutoresEnable = 0x80,
    kAutoresDelayMask = 0x3c,
    kAutoresWindowMask = 0x03,
    kAutoresDelaySevenCycles = 14 << 2,
    kAutoresWindow50Percent = 2,
    kCalibrationDriveDuty = (4 << 3) | 6,
    kCalibrationDone = 0x20,
    kCalibrationPeriod = 0,
    kLastGoodPeriod = 3,
    kClearFault = 0x66,
    kVmaxHeadroom = 0x67,
    kVset = 0x68,
    kVsetReadyAndAck = 0x03,
    kCalibrationHeadroom = 10,
    kStatusSelect = 0x70,
    kStatusExtension = 0x71,
    kStatusDataMsb = 0x09,
    kInterruptStatus = 0x10,
    kClockCalibration = 0x72,
    kLraPeriod = 0x5c,
    kDirectAmplitude = 0x26,
    kFifoInput = 0x20,
    kFifoInputByte = 0x2c,
    kFifoMemoryAccess = 0x2d,
    kFifoRate = 0x24,
    kFifoMap = 0xa0,
    kFifoExists = 0x80,
    kFifoStatusExtension = 0x80,
    kSpmiDropped = 1 << 3,
    kStart = 0x80,
    kDirectPlay = 1,
    kMotionWatchdogMs = 180,
    kSoundWireEnable = 0xe0,
    kPeriodUs = XIGUA_HAPTICS_PERIOD_US,
    kVmaxMv = 1720,
    kSampleCount = 8,
    kMaxFifoSamples = XIGUA_HAPTICS_PACKET_SAMPLES,
    kStreamFill = XIGUA_HAPTICS_STREAM_FILL,
    kMapPage = 16384,
};

extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
int xigua27_haptics_pulse(unsigned strength);
int xigua27_haptics_play_envelope(const uint8_t *samples, unsigned count);
int xigua27_haptics_probe_motion(void);
int xigua27_spmi_read(volatile uint32_t *channel, uint8_t reg, uint8_t bytes, uint32_t *value);

static LCK_GRP_DECLARE(spmiLocks, "xigua SPMI");
static LCK_SPIN_DECLARE(spmiLock, &spmiLocks);

static int
spmi_transfer(volatile uint32_t *channel, uint8_t op, uint8_t reg, uint8_t bytes, uint32_t *value)
{
    const boolean_t interrupts = ml_set_interrupts_enabled(FALSE);
    lck_spin_lock(&spmiLock);
    uint32_t status = 0;
    int result = ETIMEDOUT;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        if (op == BR_OP_EXT_WRITEL) {
            channel[BR_WDATA0 / 4] = *value;
        }
        channel[BR_CMD / 4] = br_cmd(op, reg, bytes - 1);
        result = ETIMEDOUT;
        for (unsigned elapsed = 0; elapsed < 1000; ++elapsed) {
            status = channel[BR_STATUS / 4];
            if (status & BR_STATUS_DONE) {
                result = status & BR_STATUS_ERRORS ? EIO : 0;
                break;
            }
            IODelay(1);
        }
        // A dropped command was never issued on the bus.
        if (result != EIO || (status & BR_STATUS_ERRORS) != kSpmiDropped) {
            break;
        }
        IODelay(2);
    }
    if (!result && op == BR_OP_EXT_READL) {
        *value = channel[BR_RDATA0 / 4];
    }
    lck_spin_unlock(&spmiLock);
    ml_set_interrupts_enabled(interrupts);
    if (result) {
        printf("XIGUA27 SPMI: op=%u reg=%#x bytes=%u status=%#x error=%d\n",
            op, reg, bytes, status, result);
    }
    return result;
}

int
xigua27_spmi_read(volatile uint32_t *channel, uint8_t reg, uint8_t bytes, uint32_t *value)
{
    return spmi_transfer(channel, BR_OP_EXT_READL, reg, bytes, value);
}

struct haptic_bus {
    vm_offset_t core_map, owner_map, observer_map, channel_map;
    volatile uint32_t *channel;
    struct br_arbiter arbiter;
    int config, pattern, boost;
    vm_size_t channel_bytes;
};

static unsigned haptics_busy;
static bool haptics_stop_failed;
static struct haptic_bus cached_bus;
static bool cached_bus_ready;
static uint32_t haptics_play_count;

static int
find_apid(const struct br_arbiter *arbiter, unsigned count, unsigned ppid, bool write)
{
    int owned = -1;
    int observer = -1;
    for (unsigned apid = 0; apid < count; ++apid) {
        uint32_t entry = arbiter->core[BR_APID_MAP / 4 + apid];
        if (((entry >> 8) & 0xfff) != ppid) {
            continue;
        }
        if (observer < 0) {
            observer = (int)apid;
        }
        if ((arbiter->cnfg[apid] & 7) == arbiter->ee) {
            if (write && owned >= 0) {
                return -1;
            }
            owned = (int)apid;
        }
    }
    // Like the Linux arbiter, a read can use an observer for another EE's
    // peripheral. Writes still require the unique channel assigned to APPS.
    return write || owned >= 0 ? owned : observer;
}

static int
open_bus(struct haptic_bus *bus)
{
    // The configuration window starts 4 KiB into its 16 KiB CPU page.
    bus->core_map = ml_io_map_unmappable(0xc400000, kMapPage, VM_WIMG_IO);
    bus->owner_map = ml_io_map_unmappable(0xc42c000, 2 * kMapPage, VM_WIMG_IO);
    if (!bus->core_map || !bus->owner_map) {
        return ENOMEM;
    }
    bus->arbiter.core = (volatile uint32_t *)bus->core_map;
    bus->arbiter.cnfg = (volatile uint32_t *)(bus->owner_map + 0x1000);
    uint32_t version = bus->arbiter.core[0];
    unsigned count = bus->arbiter.core[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
    if (version < BR_VERSION_V7_MIN || version >= BR_VERSION_V8_MIN ||
        !count || count > 1024) {
        return ENODEV;
    }
    bus->config = find_apid(&bus->arbiter, count, kConfig, true);
    bus->pattern = find_apid(&bus->arbiter, count, kPattern, true);
    bus->boost = find_apid(&bus->arbiter, count, kBoost, false);
    if (bus->config < 0 || bus->pattern < 0 || bus->boost < 0) {
        printf("XIGUA27 haptics: arb=%x apid=%d/%d/%d\n",
            version, bus->config, bus->pattern, bus->boost);
        return ENXIO;
    }
    bus->observer_map = ml_io_map_unmappable(0xc440000, 2 * kMapPage, VM_WIMG_IO);
    bus->channel_bytes = (count * BR_CHNL_APID_STRIDE + kMapPage - 1) & ~(kMapPage - 1);
    bus->channel_map = ml_io_map_unmappable(0xc500000, bus->channel_bytes, VM_WIMG_IO);
    bus->channel = (volatile uint32_t *)bus->channel_map;
    return bus->observer_map && bus->channel_map ? 0 : ENOMEM;
}

static void
close_bus(const struct haptic_bus *bus)
{
    if (bus->channel_map) {
        ml_io_unmap(bus->channel_map, bus->channel_bytes);
    }
    if (bus->observer_map) {
        ml_io_unmap(bus->observer_map, 2 * kMapPage);
    }
    if (bus->owner_map) {
        ml_io_unmap(bus->owner_map, 2 * kMapPage);
    }
    if (bus->core_map) {
        ml_io_unmap(bus->core_map, kMapPage);
    }
}

static int
ensure_bus(struct haptic_bus **out)
{
    if (!cached_bus_ready) {
        struct haptic_bus bus = {0};
        int error = open_bus(&bus);
        if (error) {
            close_bus(&bus);
            return error;
        }
        cached_bus = bus;
        cached_bus_ready = true;
    }
    *out = &cached_bus;
    return 0;
}

static bool
read_reg(const struct haptic_bus *bus, int apid, uint8_t reg, uint8_t *value)
{
    volatile uint32_t *channel = (volatile uint32_t *)bus->observer_map +
        apid * BR_OBS_APID_STRIDE / sizeof(uint32_t);
    uint32_t data;
    if (xigua27_spmi_read(channel, reg, 1, &data)) {
        return false;
    }
    *value = (uint8_t)data;
    return true;
}

static bool
write_reg(const struct haptic_bus *bus, int apid, uint8_t reg, uint8_t value)
{
    // Recheck the write owner immediately before issuing a command.
    if ((apid != bus->config && apid != bus->pattern) ||
        (bus->arbiter.cnfg[apid] & 7) != bus->arbiter.ee) {
        return false;
    }
    volatile uint32_t *channel = bus->channel + apid * BR_CHNL_APID_STRIDE / sizeof(uint32_t);
    uint32_t data = value;
    return spmi_transfer(channel, BR_OP_EXT_WRITEL, reg, 1, &data) == 0;
}

static bool
read_status(const struct haptic_bus *bus, uint16_t selector, uint16_t *raw)
{
    // The PMIC can latch the last sample until the selector is written.
    if (!write_reg(bus, bus->config, kStatusExtension, (uint8_t)(selector >> 8)) ||
        !write_reg(bus, bus->config, kStatusSelect, (uint8_t)selector)) {
        return false;
    }
    // Fetch both bytes of the selected status in one SPMI command.
    volatile uint32_t *observer = (volatile uint32_t *)bus->observer_map +
        bus->config * BR_OBS_APID_STRIDE / sizeof(uint32_t);
    uint32_t data;
    if (xigua27_spmi_read(observer, kStatusDataMsb, 2, &data)) {
        return false;
    }
    *raw = (uint16_t)data;
    return true;
}

static bool
read_fifo_fill(const struct haptic_bus *bus, unsigned *fill, uint16_t *raw)
{
    if (!read_status(bus, (kFifoStatusExtension << 8) | 5, raw)) {
        return false;
    }
    *fill = (*raw & 0x0f) * 256 + (*raw >> 8);
    return true;
}

struct motion_observation {
    uint16_t before, before_last_good, calibration, last_good;
    bool cleared, updated;
    unsigned period_us;
};

static void
observe_motion(const struct haptic_bus *bus, bool measuring, struct motion_observation *observation)
{
    uint16_t calibration, last_good;
    if (observation->period_us ||
        !read_status(bus, kCalibrationPeriod, &calibration)) {
        return;
    }
    observation->calibration = calibration;
    if (!(calibration & kCalibrationDone)) {
        observation->cleared = true;
        return;
    }
    if (!measuring || !read_status(bus, kLastGoodPeriod, &last_good)) {
        return;
    }
    observation->last_good = last_good;
    // Some PMICs leave DONE asserted across plays. A new closed-loop
    // period still shows an update when the detector has started.
    observation->updated = observation->cleared || last_good != observation->before_last_good;
    if (!observation->updated) {
        return;
    }

    // HAP525 in automatic RC clock mode uses the stock calculation
    // LAST_GOOD^2 * 833333 ps / CAL_TLRA_CL. Both counts have 13 bits.
    const unsigned count = (calibration & 0x1f) * 256 + (calibration >> 8);
    const unsigned good = (last_good & 0x1f) * 256 + (last_good >> 8);
    if (!count || !good) {
        return;
    }
    const unsigned period = (unsigned)((uint64_t)good * good * 833333 / (count * UINT64_C(1000000)));
    if (period >= 5000 && period <= 11000) {
        observation->period_us = period;
    }
}

static bool
write_registers(const struct haptic_bus *bus, int apid, uint8_t reg, uint32_t data, uint8_t count)
{
    if ((bus->arbiter.cnfg[apid] & 7) != bus->arbiter.ee) {
        return false;
    }
    volatile uint32_t *channel = bus->channel + apid * BR_CHNL_APID_STRIDE / sizeof(uint32_t);
    return spmi_transfer(channel, BR_OP_EXT_WRITEL, reg, count, &data) == 0;
}

static bool
update_config(const struct haptic_bus *bus, uint8_t reg, uint8_t mask, uint8_t value)
{
    uint8_t previous;
    return read_reg(bus, bus->config, reg, &previous) &&
           write_reg(bus, bus->config, reg, (previous & ~mask) | value);
}

static int
check_idle(const struct haptic_bus *bus, uint8_t *idle_play, uint8_t *idle_swr, bool verbose)
{
    uint8_t config, pattern, boost_major, boost_minor, power, play, swr, fault;
    if (!read_reg(bus, bus->config, kRevision, &config) ||
        !read_reg(bus, bus->pattern, kRevision, &pattern) ||
        !read_reg(bus, bus->boost, 0, &boost_minor) ||
        !read_reg(bus, bus->boost, kRevision, &boost_major) ||
        !read_reg(bus, bus->config, kPower, &power) ||
        !read_reg(bus, bus->config, kPlay, &play) ||
        !read_reg(bus, bus->config, kSoundWire, &swr) ||
        !read_reg(bus, bus->config, kFault, &fault)) {
        return EIO;
    }
    const bool bad = (config != 4 || pattern != 4 || boost_major != 0 || boost_minor != 2 ||
        (power & 3) || (play & kStart) || (fault & 7));
    if (verbose || bad) {
        printf("XIGUA27 haptics: cfg=%u pattern=%u boost=%u.%u power=%#x play=%#x swr=%#x fault=%#x\n",
            config, pattern, boost_major, boost_minor, power, play, swr, fault);
    }
    if (config != 4 || pattern != 4 || boost_major != 0 || boost_minor != 2) {
        return ENOTSUP;
    }
    if ((power & 3) || (play & kStart)) {
        return EBUSY;
    }
    *idle_play = play;
    *idle_swr = swr;
    return (fault & 7) ? EIO : 0;
}

static int
write_fifo_samples(const struct haptic_bus *bus, const uint8_t *samples, unsigned count)
{
    unsigned i = 0;
    for (; i + 4 <= count; i += 4) {
        uint32_t word = samples[i] | (uint32_t)samples[i + 1] << 8 |
            (uint32_t)samples[i + 2] << 16 | (uint32_t)samples[i + 3] << 24;
        if (!write_registers(bus, bus->pattern, kFifoInput, word, 4)) {
            return EIO;
        }
    }
    for (; i < count; ++i) {
        if (!write_reg(bus, bus->pattern, kFifoInputByte, samples[i])) {
            return EIO;
        }
    }
    return 0;
}

static bool
reset_fifo(const struct haptic_bus *bus)
{
    // HAP525_HV MEM_FLUSH_RELOAD resets the FIFO pointer.
    return write_reg(bus, bus->pattern, kFifoMemoryAccess, 1) &&
        write_reg(bus, bus->pattern, kFifoMemoryAccess, 0);
}

struct fifo_config {
    uint8_t period_msb, period_lsb, rate, waveform, autores, clock, vmax, enable;
};

static bool
read_fifo_config(const struct haptic_bus *bus, struct fifo_config *saved)
{
    const int cfg = bus->config;
    return read_reg(bus, cfg, kLraPeriod, &saved->period_msb) &&
        read_reg(bus, cfg, kLraPeriod + 1, &saved->period_lsb) &&
        read_reg(bus, bus->pattern, kFifoRate, &saved->rate) &&
        read_reg(bus, cfg, kWaveform, &saved->waveform) &&
        read_reg(bus, cfg, kAutores, &saved->autores) &&
        read_reg(bus, cfg, kClockCalibration, &saved->clock) &&
        read_reg(bus, cfg, kVmax, &saved->vmax) &&
        read_reg(bus, cfg, kEnable, &saved->enable);
}

static bool
restore_fifo_config(const struct haptic_bus *bus, const struct fifo_config *saved)
{
    const int cfg = bus->config;
    bool ok = write_registers(bus, cfg, kLraPeriod,
        saved->period_msb | ((uint32_t)saved->period_lsb << 8), 2);
    ok &= write_reg(bus, bus->pattern, kFifoRate, saved->rate);
    ok &= write_reg(bus, cfg, kWaveform, saved->waveform);
    ok &= write_reg(bus, cfg, kAutores, saved->autores);
    ok &= write_reg(bus, cfg, kClockCalibration, saved->clock);
    ok &= write_reg(bus, cfg, kVmax, saved->vmax);
    ok &= write_reg(bus, cfg, kEnable, saved->enable);
    return ok;
}

static int
play_fifo(const struct haptic_bus *bus, const uint8_t *samples, unsigned count, uint8_t idle_play,
    XiguaHapticsRefill refill, void *context)
{
    // One full LRA period per sample. The inherited FIFO allocation is
    // shared with the PMIC's other patterns, so its layout stays in place.
    const int cfg = bus->config;
    const int pattern = bus->pattern;
    const unsigned period = kPeriodUs / 5;
    struct fifo_config saved;
    uint8_t fifo_map, memory_access, power = 0, fault = 0xff, stopped = 0xff;
    uint8_t play_readback = 0xff;
    unsigned fill = 0;
    uint16_t fifo_status = 0xffff;
    if (!read_reg(bus, pattern, kFifoMap, &fifo_map) ||
        !read_reg(bus, pattern, kFifoMemoryAccess, &memory_access) ||
        !read_fifo_config(bus, &saved) ||
        !read_fifo_fill(bus, &fill, &fifo_status)) {
        return EIO;
    }
    if (!(fifo_map & kFifoExists) || fill || memory_access) {
        printf("XIGUA27 haptics: FIFO unavailable map=%#x fill=%u access=%#x status=%04x\n",
            fifo_map, fill, memory_access, fifo_status);
        return EBUSY;
    }
    struct motion_observation motion = {0};
    unsigned measure = 0;
    if (refill) {
        PE_parse_boot_argn("x27-hap-measure", &measure, sizeof(measure));
    }
    bool observing = measure == 1 && read_status(bus, kCalibrationPeriod, &motion.before) &&
        read_status(bus, kLastGoodPeriod, &motion.before_last_good);
    motion.cleared = observing && !(motion.before & kCalibrationDone);
    const uint8_t autores = observing ? kAutoresEnable | kAutoresDelaySevenCycles | kAutoresWindow50Percent : 0;
    const uint8_t autores_mask = observing ? kAutoresEnable | kAutoresDelayMask | kAutoresWindowMask : kAutoresEnable;
    if (!write_registers(bus, cfg, kLraPeriod, (period >> 8) | ((period & 0xff) << 8), 2) ||
        !write_reg(bus, pattern, kFifoRate, saved.rate & 0xf0) ||
        !update_config(bus, kWaveform, 0x13, 1) ||
        !update_config(bus, kAutores, autores_mask, autores) ||
        !update_config(bus, kClockCalibration, 0x0c, 4) ||
        !write_reg(bus, cfg, kVmax, kVmaxMv / 50) ||
        !write_reg(bus, cfg, kClearFault, 7) ||
        !write_reg(bus, cfg, kEnable, saved.enable | 0x80)) {
        haptics_stop_failed = !restore_fifo_config(bus, &saved);
        return EIO;
    }

    const uint16_t idle_status = fifo_status;
    bool queued = reset_fifo(bus) && !write_fifo_samples(bus, samples, count);
    bool loaded = queued && read_fifo_fill(bus, &fill, &fifo_status) && fill == count;
    const unsigned initial_fill = fill;
    const uint16_t loaded_status = fifo_status;
    uint8_t interrupt_status = 0xff;
    (void)read_reg(bus, cfg, kInterruptStatus, &interrupt_status);
    bool powered = false;
    bool drained = false;
    bool cancelled = false;
    unsigned submitted = count;
    const bool started = loaded && write_reg(bus, cfg, kPlay, kStart);
    if (started) {
        const unsigned duration_ms = (count * kPeriodUs + 999) / 1000;
        const unsigned budget_ms = duration_ms < 70 ? 100 : duration_ms + 30;
        uint64_t deadline, detector_ready;
        clock_interval_to_deadline(budget_ms, NSEC_PER_MSEC, &deadline);
        clock_interval_to_deadline(7 * kPeriodUs, NSEC_PER_USEC, &detector_ready);
        do {
            if (!read_reg(bus, cfg, kPower, &power) ||
                !read_fifo_fill(bus, &fill, &fifo_status) ||
                !read_reg(bus, cfg, kPlay, &play_readback) ||
                !read_reg(bus, cfg, kFault, &fault) || (fault & 7)) {
                break;
            }
            powered |= (power & 3) == 3;
            if (observing && fill && (power & 3) == 3) {
                observe_motion(bus, mach_absolute_time() >= detector_ready, &motion);
            }
            if (refill) {
                uint8_t next[kStreamFill];
                // Once empty the hardware has finished. Leave late input queued
                // for the next playback rather than writing it to a stopped FIFO.
                unsigned room = fill && fill < kStreamFill ? kStreamFill - fill : 0;
                int received = refill(context, next, room);
                if (received < 0) {
                    cancelled = true;
                    break;
                }
                if (received) {
                    if ((unsigned)received > room || write_fifo_samples(bus, next, (unsigned)received)) {
                        break;
                    }
                    submitted += (unsigned)received;
                    clock_interval_to_deadline(130, NSEC_PER_MSEC, &deadline);
                }
            }
            if (!fill) {
                drained = true;
                break;
            }
            IOSleep(1);
        } while (mach_absolute_time() < deadline);
    }

    const uint8_t active_fault = fault;
    bool stop_ack = write_reg(bus, cfg, kPlay, idle_play);
    for (unsigned ms = 0; ms < 20; ++ms) {
        if (!read_reg(bus, cfg, kPower, &stopped) || !(stopped & 3)) {
            break;
        }
        IOSleep(1);
    }
    bool final_fault_read = read_reg(bus, cfg, kFault, &fault);
    const bool idle = stop_ack && !(stopped & 3);
    bool empty = drained;
    if (idle && !empty) {
        empty = reset_fifo(bus) && read_fifo_fill(bus, &fill, &fifo_status) && !fill;
    }
    bool restored = idle && restore_fifo_config(bus, &saved);
    // A failed optional resonance measurement must not prevent later effects.
    // Clear only the measurement fault after the actuator is stopped.
    if (observing && restored && empty && final_fault_read && (fault & 7) == kAutoResFault &&
        !(active_fault & (7 ^ kAutoResFault))) {
        uint8_t cleared = 0xff;
        restored = write_reg(bus, cfg, kClearFault, kAutoResFault) &&
            read_reg(bus, cfg, kFault, &cleared) && !(cleared & 7);
    }
    if (!idle) {
        (void)update_config(bus, kEnable, 0x80, 0);
    }
    haptics_stop_failed = !restored || !empty;
    const uint32_t play_num = ++haptics_play_count;
    const bool play_ok = powered && drained && !haptics_stop_failed && final_fault_read && !(fault & 7);
    const bool verbose = !play_ok || observing || play_num <= 3;
    if (verbose) {
        printf("XIGUA27 haptics: fifo map=%#x rate=%#x status=%04x/%04x/%04x irq=%#x\n",
            fifo_map, saved.rate, idle_status, loaded_status, fifo_status, interrupt_status);
        printf("XIGUA27 haptics: samples=%u queued=%u loaded=%u fill=%u/%u powered=%u drained=%u play=%#x idle=%#x stop_ack=%u fault=%#x/%#x\n",
            count, queued, loaded, initial_fill, fill, powered, drained, play_readback,
            stopped, stop_ack, active_fault, fault);
        if (refill) {
            printf("XIGUA27 haptics: stream submitted=%u cancelled=%u restored=%u\n", submitted, cancelled, restored);
            if (observing) {
                printf("XIGUA27 haptics: stream motion before=%04x last_good=%04x/%04x calibration=%04x updated=%u period_us=%u\n",
                    motion.before, motion.before_last_good, motion.last_good, motion.calibration, motion.updated,
                    motion.period_us);
            }
        }
    } else if ((play_num % 25u) == 0u) {
        printf("XIGUA27 haptics: plays=%u last_submitted=%u restored=%u\n", play_num, submitted, restored);
    }
    if (cancelled && !haptics_stop_failed && final_fault_read && !(fault & 7)) {
        return ECANCELED;
    }
    return play_ok ? 0 : EIO;
}

static LCK_GRP_DECLARE(motion_locks, "xigua haptics motion");

struct motion_stop {
    lck_mtx_t mutex;
    const struct haptic_bus *bus;
    uint8_t idle_play, saved_vset;
    bool stopped, ok;
};

static void
stop_motion(thread_call_param_t parameter, thread_call_param_t unused)
{
    (void)unused;
    struct motion_stop *stop = parameter;
    lck_mtx_lock(&stop->mutex);
    if (!stop->stopped) {
        bool vset_restored = write_reg(stop->bus, stop->bus->config, kVset, stop->saved_vset);
        bool play_stopped = write_reg(stop->bus, stop->bus->config, kPlay, stop->idle_play);
        stop->ok = vset_restored && play_stopped;
        if (!stop->ok) {
            (void)write_reg(stop->bus, stop->bus->pattern, kDirectAmplitude, 0);
            (void)write_reg(stop->bus, stop->bus->config, kEnable, 0);
        }
        stop->stopped = true;
    }
    lck_mtx_unlock(&stop->mutex);
}

static int
probe_motion(const struct haptic_bus *bus, uint8_t idle_play)
{
    const int cfg = bus->config;
    const int pattern = bus->pattern;
    const unsigned period = kPeriodUs / 5;
    struct motion_observation motion = {0};
    struct motion_stop stop = {.bus = bus, .idle_play = idle_play};
    struct {
        int apid;
        uint8_t reg;
        uint8_t value;
    } saved[] = {
        {cfg, kAutores, 0}, {cfg, kDriveDuty, 0}, {cfg, kClockCalibration, 0},
        {cfg, kVmax, 0}, {cfg, kVmaxHeadroom, 0}, {cfg, kWaveform, 0},
        {cfg, kLraPeriod, 0}, {cfg, kLraPeriod + 1, 0}, {pattern, kDirectAmplitude, 0},
    };
    uint8_t enable, fault = 0xff, stopped_power = 0xff;
    if (!read_reg(bus, cfg, kVset, &stop.saved_vset) || !read_reg(bus, cfg, kEnable, &enable)) {
        return EIO;
    }
    for (unsigned i = 0; i < sizeof(saved) / sizeof(saved[0]); ++i) {
        if (!read_reg(bus, saved[i].apid, saved[i].reg, &saved[i].value)) {
            return EIO;
        }
    }
    if (!read_status(bus, kCalibrationPeriod, &motion.before) ||
        !read_status(bus, kLastGoodPeriod, &motion.before_last_good)) {
        return EIO;
    }
    motion.cleared = !(motion.before & kCalibrationDone);

    lck_mtx_init(&stop.mutex, &motion_locks, LCK_ATTR_NULL);
    thread_call_t timeout = thread_call_allocate(stop_motion, &stop);
    if (!timeout) {
        lck_mtx_destroy(&stop.mutex, &motion_locks);
        return ENOMEM;
    }

    // Use the stock calibration's DIRECT_PLAY mode and volatile
    // controls. Keep the xigua DT voltage ceiling and leave SDAM alone.
    bool configured = write_registers(bus, cfg, kLraPeriod, (period >> 8) | ((period & 0xff) << 8), 2) &&
        update_config(bus, kWaveform, 0x13, 1) &&
        update_config(bus, kClockCalibration, 0x0c, 4) &&
        write_reg(bus, cfg, kDriveDuty, kCalibrationDriveDuty) &&
        update_config(bus, kVmaxHeadroom, 0x7f, kCalibrationHeadroom) &&
        write_reg(bus, cfg, kVmax, kVmaxMv / 50) &&
        update_config(bus, kAutores, kAutoresEnable | kAutoresDelayMask | kAutoresWindowMask,
            kAutoresEnable | kAutoresDelaySevenCycles | kAutoresWindow50Percent) &&
        write_reg(bus, pattern, kDirectAmplitude, 0xff) &&
        write_reg(bus, cfg, kClearFault, 7) &&
        write_reg(bus, cfg, kEnable, enable | 0x80) &&
        update_config(bus, kVset, kVsetReadyAndAck, kVsetReadyAndAck);

    bool started = false;
    bool powered = false;
    if (configured) {
        uint64_t deadline, hard_stop, detector_ready;
        lck_mtx_lock(&stop.mutex);
        clock_interval_to_deadline(150, NSEC_PER_MSEC, &deadline);
        clock_interval_to_deadline(7 * kPeriodUs, NSEC_PER_USEC, &detector_ready);
        clock_interval_to_deadline(kMotionWatchdogMs, NSEC_PER_MSEC, &hard_stop);
        thread_call_enter_delayed(timeout, hard_stop);
        started = mach_absolute_time() < hard_stop && write_reg(bus, cfg, kPlay, kStart | kDirectPlay);
        lck_mtx_unlock(&stop.mutex);

        while (started && mach_absolute_time() < deadline) {
            lck_mtx_lock(&stop.mutex);
            uint8_t power;
            bool healthy = !stop.stopped && read_reg(bus, cfg, kPower, &power) &&
                read_reg(bus, cfg, kFault, &fault) && !(fault & 7);
            if (healthy) {
                powered |= (power & 3) == 3;
                observe_motion(bus, (power & 3) == 3 && mach_absolute_time() >= detector_ready, &motion);
            }
            lck_mtx_unlock(&stop.mutex);
            if (!healthy || motion.period_us) {
                break;
            }
            IOSleep(1);
        }
    }
    stop_motion(&stop, NULL);
    (void)thread_call_cancel_wait(timeout);
    thread_call_free(timeout);
    lck_mtx_destroy(&stop.mutex, &motion_locks);

    for (unsigned ms = 0; ms < 20; ++ms) {
        if (!read_reg(bus, cfg, kPower, &stopped_power) || !(stopped_power & 3)) {
            break;
        }
        IOSleep(1);
    }
    bool restored = stop.ok && !(stopped_power & 3);
    if (restored) {
        for (unsigned i = 0; i < sizeof(saved) / sizeof(saved[0]); ++i) {
            restored &= write_reg(bus, saved[i].apid, saved[i].reg, saved[i].value);
        }
        restored &= write_reg(bus, cfg, kEnable, enable);
    }
    haptics_stop_failed = !restored;
    printf("XIGUA27 haptics: motion before=%04x before_last_good=%04x clear=%u updated=%u calibration=%04x last_good=%04x period_us=%u restored=%u\n",
        motion.before, motion.before_last_good, motion.cleared, motion.updated,
        motion.calibration, motion.last_good, motion.period_us, restored);
    printf("XIGUA27 haptics: direct started=%u powered=%u idle=%#x stop_ack=%u fault=%#x\n",
        started, powered, stopped_power, stop.ok, fault);
    return started && powered && motion.period_us && restored && !(fault & 7) ? 0 : EIO;
}

static int
pulse_with_bus(const struct haptic_bus *bus, const uint8_t *samples, unsigned count,
    XiguaHapticsRefill refill, void *context)
{
    uint8_t idle_play, idle_swr;
    int error = check_idle(bus, &idle_play, &idle_swr, haptics_play_count < 3);
    if (error) {
        return error;
    }
    if (!(idle_swr & kSoundWireEnable)) {
        return samples ? play_fifo(bus, samples, count, idle_play, refill, context) : probe_motion(bus, idle_play);
    }

    // The boot firmware can leave the idle SoundWire input enabled. The
    // xigua SPMI owner borrows it for one pattern, using the same mask as
    // the vendor slave regulator. Restore it even if playback setup fails.
    uint8_t swr = 0xff, power = 0xff;
    bool disconnected = update_config(bus, kSoundWire, kSoundWireEnable, 0) &&
        read_reg(bus, bus->config, kSoundWire, &swr) && !(swr & kSoundWireEnable) &&
        read_reg(bus, bus->config, kPower, &power) && !(power & 3);
    error = EIO;
    if (disconnected) {
        error = samples ? play_fifo(bus, samples, count, idle_play, refill, context) : probe_motion(bus, idle_play);
    }
    bool restored = read_reg(bus, bus->config, kPower, &power) && !(power & 3) &&
        update_config(bus, kSoundWire, kSoundWireEnable,
            idle_swr & kSoundWireEnable) &&
        read_reg(bus, bus->config, kSoundWire, &swr) &&
        (swr & kSoundWireEnable) == (idle_swr & kSoundWireEnable);
    if (!disconnected || !restored || (error && error != ECANCELED) || haptics_play_count <= 3) {
        printf("XIGUA27 haptics: soundwire idle=%#x isolated=%u restored=%u value=%#x\n",
            idle_swr, disconnected, restored, swr);
    }
    if (!restored) {
        haptics_stop_failed = true;
        return EIO;
    }
    return error;
}

static int
request_pulse(const uint8_t *samples, unsigned count, XiguaHapticsRefill refill, void *context,
    bool check_only)
{
    unsigned enabled = 0;
    PE_parse_boot_argn("x27-hap", &enabled, sizeof(enabled));
    if (enabled != 1) {
        return ENODEV;
    }
    if (__atomic_exchange_n(&haptics_busy, 1, __ATOMIC_ACQUIRE)) {
        return EBUSY;
    }
    struct haptic_bus *bus = NULL;
    int error = haptics_stop_failed ? EIO : ensure_bus(&bus);
    if (!error) {
        if (check_only) {
            uint8_t idle_play, idle_swr;
            error = check_idle(bus, &idle_play, &idle_swr, true);
        } else {
            error = pulse_with_bus(bus, samples, count, refill, context);
        }
    }
    __atomic_store_n(&haptics_busy, 0, __ATOMIC_RELEASE);
    return error;
}

int
xigua27_haptics_play_stream(const uint8_t *samples, unsigned count, XiguaHapticsRefill refill, void *context)
{
    if (!samples || !count || count > kMaxFifoSamples) {
        return EINVAL;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (samples[i] > 127) {
            return EINVAL;
        }
    }
    return request_pulse(samples, count, refill, context, false);
}

int
xigua27_haptics_check_hardware(void)
{
    return request_pulse(NULL, 0, NULL, NULL, true);
}

int
xigua27_haptics_play_envelope(const uint8_t *samples, unsigned count)
{
    return xigua27_haptics_play_stream(samples, count, NULL, NULL);
}

int
xigua27_haptics_pulse(unsigned strength)
{
    static const uint8_t envelope[kSampleCount] = {16, 32, 64, 112, 127, 96, 64, 0};
    if (!strength || strength > 100) {
        return EINVAL;
    }
    uint8_t samples[kSampleCount];
    for (unsigned i = 0; i < kSampleCount; ++i) {
        samples[i] = (uint8_t)(envelope[i] * strength / 100);
    }
    return xigua27_haptics_play_envelope(samples, kSampleCount);
}

int
xigua27_haptics_probe_motion(void)
{
    return request_pulse(NULL, 0, NULL, NULL, false);
}

static int
haptics_sysctl SYSCTL_HANDLER_ARGS
{
    int strength = 0;
    int error = sysctl_handle_int(oidp, &strength, 0, req);
    if (error || !req->newptr) {
        return error;
    }
    return xigua27_haptics_pulse((unsigned)strength);
}

SYSCTL_PROC(_hw, OID_AUTO, xigua27_haptics, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, haptics_sysctl, "I", "Play a finite xigua haptic pulse at 1-100 percent strength");
