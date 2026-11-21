/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "XiguaRecoveryPolicy.h"
#include "XiguaGraphicsClientCounters.h"

struct IconClientText { char name[20]; char text[64]; };
extern "C" IconClientText native_adreno_client_text[8];


extern "C" {
extern volatile uint32_t native_gop_ready __attribute__((weak_import));
extern volatile uint64_t native_gop_physical __attribute__((weak_import));
extern volatile uint64_t native_gop_gpu_offers __attribute__((weak_import));
extern volatile uint64_t native_gop_gpu_completions __attribute__((weak_import));
extern volatile uint64_t native_gop_transfers __attribute__((weak_import));
extern volatile uint32_t native_adreno_method_stats[20][4] __attribute__((weak_import));
extern volatile uint32_t native_gpu_dcvs[15] __attribute__((weak_import));
extern uint32_t native_gpu_perf_vote[2] __attribute__((weak_import));
extern volatile uint32_t native_legacy_direct[14] __attribute__((weak_import));
extern uint32_t xigua27_direct_interval_counts[6] __attribute__((weak_import));
unsigned native_legacy_prepare_report(char *, unsigned) __attribute__((weak_import));
int xigua27_dpu_sample(unsigned, unsigned, uint8_t *, uint32_t *) __attribute__((weak_import));
bool vermeer_debug_try_append(const char *, int);
void xigua27_graphics_report(unsigned);
int xigua27_frame_report(unsigned);
int xigua27_home_frame_report(unsigned);
uint32_t xigua27_settings_frame_series(uint64_t);
}

static unsigned xigua27_registry_busy;
static void
xigua27_registry_worker(void *context, wait_result_t)
{
    unsigned tick = static_cast<unsigned>(reinterpret_cast<uintptr_t>(context));
    static const char *const classes[] = {
        "IOAcceleratorES", "IOAccelerator", "IOGPU", "IOMobileFramebuffer",
        "IOFramebuffer", "IOHIDEventService"
    };
    static const char *const keys[] = {
        "IOClass", "IOUserClientClass", "MetalPluginName", "MetalPluginClassName"
    };
    for (const char *name : classes) {
        OSDictionary *matching = IOService::serviceMatching(name);
        OSIterator *iterator = matching ? IOService::getMatchingServices(matching) : nullptr;
        unsigned sampled = 0;
        if (iterator) {
            unsigned visited = 0;
            while (visited++ < 4) {
                OSObject *object = iterator->getNextObject();
                if (!object) break;
                auto *service = OSDynamicCast(IOService, object);
                if (!service) continue;
                ++sampled;
                printf("XIGUA27 REGISTRY: tick=%u match=%s index=%u class=%s busy=%u inactive=%u\n",
                       tick, name, sampled, service->getMetaClass()->getClassName(),
                       service->getBusyState(), unsigned(service->isInactive()));
                for (const char *key : keys) {
                    OSObject *property = service->copyProperty(key);
                    auto *string = OSDynamicCast(OSString, property);
                    printf("XIGUA27 REGISTRY: tick=%u match=%s index=%u key=%s value=%s\n",
                           tick, name, sampled, key, string ? string->getCStringNoCopy() : "absent-or-nonstring");
                    if (property) property->release();
                }
            }
            iterator->release();
        }
        if (matching) matching->release();
        printf("XIGUA27 REGISTRY: tick=%u match=%s sampled=%u; bounded published services\n",
               tick, name, sampled);
    }
    __atomic_store_n(&xigua27_registry_busy, 0, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void xigua27_graphics_report(unsigned tick)
{
    if (&native_gpu_dcvs && &native_gpu_perf_vote) {
        printf("XIGUA27 GPU-DVFS: tick=%u running=%u level=%u bw=%u changes=%u refused=%u touch=%u wake=%u\n",
               tick, native_gpu_dcvs[0], native_gpu_perf_vote[0], native_gpu_perf_vote[1],
               native_gpu_dcvs[2], native_gpu_dcvs[3], native_gpu_dcvs[13], native_gpu_dcvs[14]);
    }
    if (&native_legacy_direct && native_legacy_direct[0]) {
        printf("XIGUA27 DPU-PRESENT: tick=%u flips=%u mappings=%u map_errors=%u latch_errors=%u max_latch_us=%u\n",
               tick, native_legacy_direct[0], native_legacy_direct[1], native_legacy_direct[2],
               native_legacy_direct[3], native_legacy_direct[4]);
        if (&xigua27_direct_interval_counts) {
            unsigned counts[6];
            for (unsigned i = 0; i < 6; ++i)
                counts[i] = __atomic_load_n(&xigua27_direct_interval_counts[i], __ATOMIC_RELAXED);
            printf("XIGUA27 DPU-TIMING: tick=%u gap_le_8_5ms=%u gap_le_16_7ms=%u gap_le_25ms=%u "
                   "gap_le_50ms=%u gap_le_100ms=%u gap_gt_100ms=%u latch_total_us=%u "
                   "fence_waits=%u fence_total_us=%u fence_max_us=%u fence_ge_8ms=%u\n",
                   tick, counts[0], counts[1], counts[2], counts[3], counts[4], counts[5],
                   native_legacy_direct[5], native_legacy_direct[9], native_legacy_direct[10],
                   native_legacy_direct[11], native_legacy_direct[13]);
        }
        if (&native_legacy_prepare_report) {
            char timing[384] = {};
            native_legacy_prepare_report(timing, sizeof(timing));
            printf("XIGUA27 DISPLAY-CADENCE: tick=%u %s\n", tick, timing);
        }
    }
    if (&native_legacy_client_calls && &native_legacy_client_type && &native_legacy_client_status) {
        printf("XIGUA27 GRAPHICS-OPEN: tick=%u framebuffer_calls=%u type=%u status=0x%x gpu_open_records=%u; best-effort counters\n",
               tick, native_legacy_client_calls, native_legacy_client_type,
               unsigned(native_legacy_client_status),
               &native_adreno_open_log_count ? native_adreno_open_log_count : 0);
    }
    if (&native_legacy_swap_validation_calls && &native_legacy_swap_validation_result &&
        &native_legacy_swap_validation_reason && &native_legacy_transfer_calls &&
        &native_legacy_transfer_status && &native_legacy_retirement_calls) {
        printf("XIGUA27 GRAPHICS-SWAP: tick=%u validations=%u result=%u reason=%u "
               "transfers=%u transfer_status=0x%x retirements=%u\n",
               tick, native_legacy_swap_validation_calls, native_legacy_swap_validation_result,
               native_legacy_swap_validation_reason, native_legacy_transfer_calls,
               unsigned(native_legacy_transfer_status), native_legacy_retirement_calls);
    }
    if (&native_adreno_metal_diag) {
        const NativeAdrenoMetalDiag &diag = native_adreno_metal_diag;
        char reader[18] = {0}, starter[18] = {0};
        memcpy(reader, diag.name_reader, 17);
        memcpy(starter, diag.starter[0], 17);

        uint32_t enabled = 0;
        if (PE_parse_boot_argn("x27-icon-trace", &enabled, sizeof(enabled)) && enabled == 1) {
            for (const auto &client : native_adreno_client_text) {
                char name[sizeof(client.name)] = {};
                for (unsigned j = 0; j < sizeof(name); ++j) {
                    name[j] = __atomic_load_n(&client.name[j], __ATOMIC_RELAXED);
                }
                if (strncmp(name, "iconservicesagen", 16)) continue;
                char line[sizeof(client.text)] = {};
                for (unsigned j = 0; j < sizeof(line) - 1; ++j) {
                    line[j] = __atomic_load_n(&client.text[j], __ATOMIC_RELAXED);
                }
                if (line[0]) printf("X27ICON gpu tick=%u %s\n", tick, line);
                break;
            }
        }

        printf("XIGUA27 GRAPHICS-METAL: tick=%u opens=%u busy=%u bad=%u closes=%u property_reads=%u name_reads=%u markers=%u init_marker=%u selector=%u status=0x%x reader=%s starter=%s; best-effort counters\n",
               tick, diag.opens, diag.busy, diag.bad, diag.closes, diag.property_reads, diag.name_reads,
               diag.marks_total, diag.marks[1], diag.last_selector, diag.last_status, reader, starter);
    }
    if ((tick == 150 || tick == 270) &&
        !__atomic_exchange_n(&xigua27_registry_busy, 1, __ATOMIC_ACQ_REL)) {
        thread_t thread;
        kern_return_t error = kernel_thread_start(xigua27_registry_worker,
            reinterpret_cast<void *>(uintptr_t(tick)), &thread);
        if (error == KERN_SUCCESS) thread_deallocate(thread);
        else {
            __atomic_store_n(&xigua27_registry_busy, 0, __ATOMIC_RELEASE);
            printf("XIGUA27 REGISTRY: tick=%u worker-error=%d\n", tick, error);
        }
    }
    uint64_t calls = 0, failures = 0;
    if (&native_adreno_method_stats) {
        for (unsigned i = 0; i < 20; ++i) {
            calls += native_adreno_method_stats[i][0];
            failures += native_adreno_method_stats[i][1];
        }
    }
    printf("XIGUA27 GRAPHICS: tick=%u gop=%u transfers=%llu offers=%llu completions=%llu methods=%llu failures=%llu; best-effort counters\n",
           tick, &native_gop_ready ? native_gop_ready : 0,
           &native_gop_transfers ? native_gop_transfers : 0,
           &native_gop_gpu_offers ? native_gop_gpu_offers : 0,
           &native_gop_gpu_completions ? native_gop_gpu_completions : 0,
           calls, failures);
}

static bool appendFrameRecord(const char *line, int length)
{
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        if (vermeer_debug_try_append(line, length)) return true;
        IOSleep(1);
    }
    return false;
}

static bool
exportFrameSample(unsigned tick, unsigned width, unsigned height,
                  unsigned sourceWidth, unsigned sourceHeight, uint32_t stride,
                  const uint8_t *sample)
{
    const unsigned rowBytes = width * 4, sampleBytes = rowBytes * height;
    const uint32_t crc = xigua27_recovery_crc32(reinterpret_cast<const char *>(sample), sampleBytes);
    char line[384 * 4 * 2 + 128];
    int length = snprintf(line, sizeof(line), "\nX27FRAME %u BEGIN %u %u %llu %llu %llu BGRX8888 %08x\n",
                          tick, width, height, (unsigned long long)sourceWidth,
                          (unsigned long long)sourceHeight, (unsigned long long)stride, crc);
    if (length <= 0 || unsigned(length) >= sizeof(line)) return false;
    if (!appendFrameRecord(line, length)) return false;
    // The selected diagnostic ring is 256 KiB. Yield between bounded row
    // groups so the existing USB worker drains a sample larger than it.
    const bool detailed = width > 128;
    IOSleep(10);
    static const char hex[] = "0123456789abcdef";
    for (unsigned y = 0; y < height; ++y) {
        const uint8_t *row = sample + y * rowBytes;
        const uint32_t rowCrc = xigua27_recovery_crc32(reinterpret_cast<const char *>(row), rowBytes);
        length = snprintf(line, sizeof(line), "X27FRAME %u ROW %u %08x ", tick, y, rowCrc);
        if (length <= 0 || unsigned(length) + rowBytes * 2 + 1 >= sizeof(line)) return false;
        for (unsigned i = 0; i < rowBytes; ++i) {
            line[length++] = hex[row[i] >> 4];
            line[length++] = hex[row[i] & 15];
        }
        line[length++] = '\n';
        if (!appendFrameRecord(line, length)) return false;
        if (detailed ? (y & 1u) == 1u : (y & 3u) == 3u) IOSleep(detailed ? 16 : 10);
    }
    length = snprintf(line, sizeof(line), "X27FRAME %u END %08x\n", tick, crc);
    if (length <= 0 || unsigned(length) >= sizeof(line) || !appendFrameRecord(line, length))
        return false;
    return true;
}

uint32_t xigua27_settings_frame_series(uint64_t release)
{
    if (!xigua27_dpu_sample) return 0;
    constexpr unsigned width = 80, height = 176, bytes = width * height * 4;
    struct Sample {
        uint64_t begin, end;
        uint32_t stride;
        int status;
    } samples[XIGUA27_SETTINGS_FRAME_COUNT] = {};
    auto *pixels = static_cast<uint8_t *>(IOMallocData(XIGUA27_SETTINGS_FRAME_COUNT * bytes));
    if (!pixels) return 0;
    for (unsigned i = 0; i < XIGUA27_SETTINGS_FRAME_COUNT; ++i) {
        uint64_t offset;
        nanoseconds_to_absolutetime((560 + 80 * i) * NSEC_PER_MSEC, &offset);
        uint64_t deadline = release + offset;
        if (mach_absolute_time() < deadline &&
            assert_wait_deadline_with_leeway(&deadline, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,
                                             deadline, 0) == THREAD_WAITING)
            thread_block(THREAD_CONTINUE_NULL);
        Sample &frame = samples[i];
        frame.begin = mach_absolute_time();
        frame.status = xigua27_dpu_sample(width, height, pixels + i * bytes, &frame.stride);
        frame.end = mach_absolute_time();
    }
    uint32_t exported = 0;
    for (unsigned i = 0; i < XIGUA27_SETTINGS_FRAME_COUNT; ++i) {
        const Sample &frame = samples[i];
        const unsigned label = XIGUA27_SETTINGS_FRAME_FIRST + i;
        uint64_t begin, end;
        absolutetime_to_nanoseconds(frame.begin, &begin);
        absolutetime_to_nanoseconds(frame.end, &end);
        printf("X27PIXEL sample %u %llu %llu %d\n", label,
               (unsigned long long)begin, (unsigned long long)end, frame.status);
        if (!frame.status && exportFrameSample(label, width, height, 1240, 2772, frame.stride, pixels + i * bytes))
            exported |= UINT32_C(1) << i;
    }
    IOFreeData(pixels, XIGUA27_SETTINGS_FRAME_COUNT * bytes);
    return exported;
}

static int
captureFrameReport(unsigned tick, bool requireContent)
{
    constexpr unsigned fullWidth = 128, fullHeight = 288;
    const bool small = xigua27_startup_frame_tick(tick);
    const bool interactive = tick >= 40000 && tick < 1000000;
    const unsigned width = interactive ? 384 : small ? fullWidth / 2 : fullWidth;
    const unsigned height = interactive ? 864 : small ? fullHeight / 2 : fullHeight;
    const unsigned rowBytes = width * 4, sampleBytes = rowBytes * height;
    PE_Video video = {};
    if (!&native_gop_ready || !&native_gop_physical || !native_gop_ready ||
        PE_current_console(&video) || !video.v_baseAddr ||
        native_gop_physical != video.v_baseAddr || video.v_depth != 32 || video.v_rotate ||
        !video.v_width || !video.v_height || video.v_width > 8192 || video.v_height > 8192 ||
        video.v_rowBytes < video.v_width * 4 || video.v_rowBytes > UINT64_MAX / video.v_height) return ENODEV;
    const uint64_t bytes = video.v_rowBytes * video.v_height;
    if (bytes > 256u * 1024u * 1024u || video.v_baseAddr > UINT64_MAX - bytes) return EOVERFLOW;
    IOMemoryDescriptor *memory = nullptr;
    IOMemoryMap *map = nullptr;
    int error = EIO;
    auto *sample = static_cast<uint8_t *>(IOMallocData(sampleBytes));
    if (!sample) return ENOMEM;
    uint32_t stride = uint32_t(video.v_rowBytes);
    int direct = ENODEV;
    if (xigua27_dpu_sample) {
        for (unsigned attempt = 0; attempt < 4; ++attempt) {
            direct = xigua27_dpu_sample(width, height, sample, &stride);
            if (direct != EAGAIN) break;
            IOSleep(1);
        }
    }
    if (direct != ENODEV && direct) { error = direct; goto done; }
    if (direct == ENODEV) {
        memory = IOMemoryDescriptor::withPhysicalAddress(video.v_baseAddr, bytes, kIODirectionIn);
        if (!memory) { error = ENOMEM; goto done; }
        map = memory->map(kIOMapReadOnly | kIOMapInhibitCache);
        if (!map || !map->getVirtualAddress() || map->getPhysicalAddress() != video.v_baseAddr ||
            map->getLength() != bytes) goto done;
        const volatile uint8_t *base = reinterpret_cast<const volatile uint8_t *>(map->getVirtualAddress());
        __asm__ volatile("dsb oshld" ::: "memory");
        for (unsigned y = 0; y < height; ++y) {
            const uint64_t sy = (uint64_t(2 * y + 1) * video.v_height) / (2 * height);
            for (unsigned x = 0; x < width; ++x) {
                const uint64_t sx = (uint64_t(2 * x + 1) * video.v_width) / (2 * width);
                const volatile uint8_t *pixel = base + sy * video.v_rowBytes + sx * 4;
                for (unsigned c = 0; c < 4; ++c) sample[y * rowBytes + x * 4 + c] = pixel[c];
            }
        }
        if (!native_gop_ready || native_gop_physical != video.v_baseAddr) goto done;
    }
    if (requireContent) {
        unsigned pixel = 0;
        while (pixel < sampleBytes && !(sample[pixel] || sample[pixel + 1] || sample[pixel + 2]))
            pixel += 4;
        if (pixel == sampleBytes) {
            error = ENODATA;
            goto done;
        }
    }
    if (exportFrameSample(tick, width, height, video.v_width, video.v_height, stride, sample))
        error = 0;
done:
    if (sample) IOFreeData(sample, sampleBytes);
    OSSafeReleaseNULL(map);
    OSSafeReleaseNULL(memory);
    return error;
}

int xigua27_frame_report(unsigned tick)
{
    return captureFrameReport(tick, false);
}

int xigua27_home_frame_report(unsigned tick)
{
    return captureFrameReport(tick, true);
}
