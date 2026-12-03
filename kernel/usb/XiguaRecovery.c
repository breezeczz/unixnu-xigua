#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <sys/reboot.h>
#include <sys/systm.h>
#include <pexpert/device_tree.h>

#include "XiguaGunyahDeadline.h"
#include "XiguaRecoveryPolicy.h"
#include "XiguaRuntimePhases27.h"
#if __has_include("XiguaArmCpuSpiIpi.h")
#include "XiguaArmCpuSpiIpi.h"
#endif
#ifdef XIGUA27_UFS_ROM_ROOT
#include "XiguaUfs27RomRead.h"
#endif
#ifdef XIGUA27_UFS_ROM_WRITE
#include "XiguaUfs27.h"
extern volatile int native_staged_apps_stage, native_staged_apps_dirs, native_staged_apps_files;
extern volatile int native_staged_apps_mib, native_staged_apps_failed, native_staged_apps_error;
#endif

#include "XiguaBattery27.h"

void xigua27_recovery_start(void);
#ifdef XIGUA27_WIFI_RUNTIME
extern void xigua27_wifi_probe_start(void);
extern void xigua27_wifi_capture_config(void);
#endif

extern void xigua27_iokit_busy_report(unsigned);
extern bool xigua27_ufs_rom_data_selected(void);
extern bool xigua27_ufs_rom_data_ready(void);
extern void armcpu_spi_ipi_recovery_tick(unsigned);
static unsigned xigua27_iokit_report_running;

static void
xigua27_iokit_report_worker(void *context, wait_result_t result)
{
    (void)result;
    xigua27_iokit_busy_report((unsigned)(uintptr_t)context);
    __atomic_store_n(&xigua27_iokit_report_running, 0, __ATOMIC_RELEASE);
}

static void
xigua27_queue_iokit_report(unsigned tick)
{
    if (__atomic_exchange_n(&xigua27_iokit_report_running, 1, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t worker = THREAD_NULL;
    if (kernel_thread_start(xigua27_iokit_report_worker, (void *)(uintptr_t)tick, &worker) == KERN_SUCCESS) {
        thread_deallocate(worker);
    } else {
        __atomic_store_n(&xigua27_iokit_report_running, 0, __ATOMIC_RELEASE);
    }
}

extern int xigua27_haptics_pulse(unsigned strength);
extern int xigua27_haptics_play_envelope(const uint8_t *samples, unsigned count);
extern int xigua27_haptics_probe_motion(void);
extern void x27_usb_block_diagnose(void);
extern volatile uint64_t armcpu_timer_interrupts;
extern volatile uint32_t armcpu_irq_phase;
extern void vermeer_debug_append(const char *, int);
extern void vermeer_usb_panic_flush(void);
extern int xigua_gunyah_present;
extern uint32_t system_inshutdown;
extern boolean_t PE_parse_boot_argn(const char *, void *, int);
extern int xigua27_gpu_mmio_probe(void);
extern int xigua27_runtime_phase_probe(void);
extern int xigua27_low32_metadata_probe(void);
extern void xigua27_bluetooth_start(void);
#ifdef XIGUA27_GPU_RUNTIME
extern void xigua27_gpu_start_async(void);
#endif
#ifdef XIGUA27_TOUCH_RUNTIME
extern void xigua27_touch_start_async(void);
extern volatile uint64_t xigua27_hid_accepted_reports;
extern int xigua27_desktop_home_test(void) __attribute__((weak_import));
extern int xigua27_desktop_gestures_start(void) __attribute__((weak_import));
extern int xigua27_desktop_scene_swipe(unsigned) __attribute__((weak_import));
extern int xigua27_desktop_prepare_home_pages(unsigned) __attribute__((weak_import));
extern int xigua27_desktop_settings_scene(unsigned) __attribute__((weak_import));
extern void xigua27_settings_wait_report(unsigned);
extern void xigua27_settings_io_set_active(unsigned);
extern void xigua27_settings_io_report(unsigned);
extern void xigua27_settings_rom_io_export(void);
extern void xigua27_settings_profile_begin(void) __attribute__((weak_import));
extern void xigua27_settings_profile_end(void) __attribute__((weak_import));
extern void xigua27_settings_ipc_begin(void) __attribute__((weak_import));
extern void xigua27_settings_ipc_end(void) __attribute__((weak_import));
extern int xigua_ufs_parallel_snapshot(uint64_t *, uint32_t) __attribute__((weak_import));
#endif
#ifdef XIGUA27_UFS_RUNTIME
extern int xigua27_ufs_probe_readonly(void);
#endif
#ifdef XIGUA27_UFS_BLOCK_RUNTIME
extern int xigua27_ufs_publish_readonly(uint32_t);
extern void xigua27_ufs_publication_report(void);
#endif
#ifdef XIGUA27_MODEM_RUNTIME
#include "XiguaThreadWaitSnapshot.h"
extern int xigua27_mpss_start_selected(void);
extern unsigned xigua_mpss_foundation_snapshot(char *, unsigned);
#endif

static uint32_t xigua27_run_seconds = 600;
static volatile uint32_t xigua27_cdc_reboot_requested = 0;

void
xigua27_request_clean_reboot(void)
{
    __atomic_store_n(&xigua27_cdc_reboot_requested, 1u, __ATOMIC_RELEASE);
}
static char xigua27_recovery_nonce[65];
static uint64_t xigua27_boot_affinity;
static uint32_t xigua27_trace_shutdown;
static uint32_t xigua27_frame_report_enabled;
#ifdef XIGUA27_TOUCH_RUNTIME
static bool xigua27_settings_defer_frames;
static bool xigua27_settings_pixel_samples;
static bool xigua27_settings_kernel_pc;
static bool xigua27_desktop_usb_ui;
extern uint32_t xigua27_settings_frame_series(uint64_t);
extern int xigua27_home_frame_report(unsigned);
extern void xigua27_settings_profile_enable_kernel(void) __attribute__((weak_import));
#endif
static bool xigua27_display_off_observed;
static bool xigua27_display_wake_observed;
extern void xigua27_graphics_report(unsigned);
extern int xigua27_frame_report(unsigned);

/* The framebuffer client only records the transition. Sampling runs in the
 * existing recovery worker after the display request has completed. */
void xigua27_note_display_power(unsigned on);
void
xigua27_note_display_power(unsigned on)
{
    if (xigua27_frame_report_enabled != 1) return;
    if (!on) {
        __atomic_store_n(&xigua27_display_off_observed, true, __ATOMIC_RELEASE);
    } else if (__atomic_exchange_n(&xigua27_display_off_observed, false, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&xigua27_display_wake_observed, true, __ATOMIC_RELEASE);
    }
}

#include "XiguaProcessReport.inc"
extern void xigua27_process_wait_report(unsigned);

void xigua27_shutdown_trace(const char *, int);

/* Direct append retains phase evidence after the ordinary console is muted.
 * This uses the normal transport worker and never enters panic polling mode. */
static void
xigua27_recovery_marker(const char *phase, unsigned ticks, int result)
{
    char text[256];
    int count = snprintf(text, sizeof(text),
        "XIGUA27 recovery-phase: phase=%s nonce=%s ticks=%u result=%d",
        phase, xigua27_recovery_nonce, ticks, result);
    if (count <= 0 || (unsigned)count >= sizeof(text)) return;
    uint32_t crc = xigua27_recovery_crc32(text, (size_t)count);
    int tail = snprintf(text + count, sizeof(text) - (size_t)count, " crc=%08x\n", crc);
    if (tail > 0 && (unsigned)tail < sizeof(text) - (unsigned)count) {
        vermeer_debug_append(text, count + tail);
    }
}

#ifdef XIGUA27_TOUCH_RUNTIME
int xigua27_ui_frame(unsigned);

int
xigua27_ui_frame(unsigned label)
{
    int status = xigua27_frame_report(label);
    xigua27_recovery_marker("frame-report", label, status);
    return status;
}

static uint64_t
xigua27_settings_time_ns(void)
{
    uint64_t time;
    absolutetime_to_nanoseconds(mach_absolute_time(), &time);
    return time;
}

enum { XIGUA27_PARALLEL_STATS_COUNT = 10 };

static void
xigua27_settings_parallel_report(unsigned phase, int result, const uint64_t *slots)
{
    printf("X27ROMPAR %u %d %llu %llu %llu %llu %llu %llu\n", phase, result,
           (unsigned long long)slots[0], (unsigned long long)slots[1],
           (unsigned long long)slots[2], (unsigned long long)slots[3],
           (unsigned long long)slots[4], (unsigned long long)slots[8]);
}

static void
xigua27_settings_probe(unsigned label)
{
    printf("X27APP probe %u %llu\n", label, (unsigned long long)xigua27_settings_time_ns());
    xigua27_settings_io_report(label);
    xigua27_settings_wait_report(label);
}

static void
xigua27_settings_frame_sample(unsigned ticks, bool capture)
{
    xigua27_settings_probe(ticks);
    if (!capture) return;
    uint64_t start = xigua27_settings_time_ns();
    int captured = xigua27_frame_report(ticks);
    printf("X27APP frame %u %llu %d\n", ticks, (unsigned long long)start, captured);
    xigua27_recovery_marker("frame-report", ticks, captured);
}

static int
xigua27_home_frame_sample(unsigned tick)
{
    int result = xigua27_home_frame_report(tick);
    for (unsigned retry = 0; (result == EAGAIN || result == ENODATA) && retry < 2; ++retry) {
        IOSleep(100);
        result = xigua27_home_frame_report(tick);
    }
    xigua27_recovery_marker("frame-report", tick, result);
    return result;
}
#endif

static uint64_t
xigua27_current_affinity(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(value));
    return value & UINT64_C(0xff00ffffff);
}

/* Called at the platform tail of the ordinary shutdown sequence, never by
 * the timer directly. The selected xigua Gunyah SMC conduit is device-verified.
 * An individual CPU halt must not power off the whole machine. */
static int
xigua27_platform_halt_restart(unsigned type)
{
    if (type == kPERestartCPU || type == kPEPanicRestartCPU) {
        xigua27_recovery_marker("platform-reset", 0, (int)type);
        /* At this terminal point no more root I/O is required. */
        vermeer_usb_panic_flush();
        return (int)xigua_gunyah_call(0x84000009u, 0, 0, NULL);
    }
    if (type == kPEHaltCPU) {
        if (xigua27_current_affinity() == xigua27_boot_affinity &&
            __atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE)) {
            xigua27_recovery_marker("platform-off", 0, (int)type);
            vermeer_usb_panic_flush();
            return (int)xigua_gunyah_call(0x84000008u, 0, 0, NULL);
        }
        return (int)xigua_gunyah_call(0x84000002u, 0, 0, NULL);
    }
    return -1;
}

static boolean_t
xigua27_install_reset_hook(void)
{
    int (*expected)(unsigned) = NULL;
    return __atomic_compare_exchange_n(&PE_halt_restart, &expected,
        xigua27_platform_halt_restart, 0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE);
}

void
xigua27_shutdown_trace(const char *stage, int value)
{
    if (!xigua27_trace_shutdown || !stage) return;
    char phase[64];
    int length = snprintf(phase, sizeof(phase), "shutdown-%s", stage);
    if (length > 0 && (unsigned)length < sizeof(phase)) {
        xigua27_recovery_marker(phase, 0, value);
    }
}

static void
xigua27_recovery_worker(void *context, wait_result_t result)
{
    (void)context;
    (void)result;
    printf("XIGUA27 recovery: worker entered\n");
    /* Keep the ordinary USB worker runnable before the first fallible SMC. */
    IOSleep(250);
    xigua27_recovery_marker("worker-start", 0, 0);
    uint32_t mmio_probe = 0;
    (void)PE_parse_boot_argn("xigua27-gpu-mmio-probe", &mmio_probe, sizeof(mmio_probe));
    if (mmio_probe == 1) {
        int error = xigua27_gpu_mmio_probe();
        xigua27_recovery_marker("mmio-probe", 0, error);
        printf("XIGUA27 MMIO probe: RAM read/write, VA-only fault recovery, invalid arguments result=%d\n", error);
    }
    const bool infinite = (xigua27_run_seconds == 0);
    uint64_t deadline;
    if (infinite) {
        /* Keep runtime_deadline <= UINT32_MAX ms (~49.7 days) so modem
         * xigua_baseband_control_context_ready() (deadline_ms <= UINT32_MAX)
         * admits native power wake without overflowing absolutetime_to_nanoseconds. */
        uint64_t one_day = 0;
        clock_interval_to_absolutetime_interval(86400, NSEC_PER_SEC, &one_day);
        deadline = mach_absolute_time() + one_day * UINT64_C(30);
    } else {
        clock_interval_to_deadline(xigua27_run_seconds, NSEC_PER_SEC, &deadline);
    }
    unsigned ticks = 0;
    unsigned wake_frame_tick = 0;
    bool physical_desktop = false;
#ifdef XIGUA27_TOUCH_RUNTIME
    uint64_t captured_touch_reports = 0;
    unsigned touch_frame_tick = 0;
    unsigned touch_frame_batches = 0;
    unsigned home_test_tick = 0;
    unsigned desktop_gestures = 0;
    (void)PE_parse_boot_argn("x27-gestures", &desktop_gestures, sizeof(desktop_gestures));
    unsigned desktop_scenes = 0, scene_samples = 0, settings_samples = 0;
    (void)PE_parse_boot_argn("x27-ss", &desktop_scenes, sizeof(desktop_scenes));
    unsigned home_pages = 0, home_page_step = 0;
    bool rom_home_baseline = false;
    bool rom_replay_awake = false;
    (void)PE_parse_boot_argn("x27-hp", &home_pages, sizeof(home_pages));
    unsigned rom_app = 0;
    (void)PE_parse_boot_argn("x27-app", &rom_app, sizeof(rom_app));
    physical_desktop = home_pages == 4;
#endif
    extern int xigua27_audio_start_selected(void);
    extern void xigua27_audio_service_prepare_quiesce(void);
    uint64_t audio_close_window;
    clock_interval_to_absolutetime_interval(12, NSEC_PER_SEC, &audio_close_window);
    const uint64_t audio_close_at = infinite ? UINT64_C(0x7fffffffffffffff) : (deadline - audio_close_window);
    bool audio_closing = false;
    bool audio_requested = false;
    bool charger_requested = false;
    bool runtime_started = false;
#ifdef XIGUA27_WIFI_RUNTIME
    bool wifi_requested = false;
#endif
#ifdef XIGUA27_MODEM_RUNTIME
    bool modem_requested = false;
    bool modem_report = false;
    bool modem_initial_report_done = false;
#ifdef XIGUA27_UFS_ROM_WRITE
    uint32_t foundation_only = 0;
    (void)PE_parse_boot_argn("xigua27-foundation-only", &foundation_only, sizeof(foundation_only));
#endif
#endif
#ifdef XIGUA27_UFS_ROM_ROOT
    const bool rom_root = x27_ufs_rom_selected();
    extern void xigua27_ufs_read_benchmark_start(void);
#endif
#ifdef XIGUA27_UFS_ROM_WRITE
    const bool persistent_data = xigua27_ufs_rom_data_selected();
#ifdef XIGUA27_TOUCH_RUNTIME
    if (persistent_data && !xigua27_settings_pixel_samples && xigua27_settings_profile_begin) {
        if (xigua27_settings_kernel_pc && xigua27_settings_profile_enable_kernel)
            xigua27_settings_profile_enable_kernel();
        xigua27_settings_profile_begin();
    }
#endif
#endif
#ifdef XIGUA27_TOUCH_RUNTIME
#ifdef XIGUA27_UFS_ROM_WRITE
    const bool rom_home = persistent_data && desktop_gestures == 1 && home_pages == 3;
    const bool rom_settings_replay = persistent_data && rom_app == 1;
#else
    const bool rom_home = false;
    const bool rom_settings_replay = false;
#endif
#endif
    while (infinite || mach_absolute_time() < deadline) {
        if (__atomic_load_n(&xigua27_cdc_reboot_requested, __ATOMIC_ACQUIRE)) {
            if (!audio_closing) {
                audio_closing = true;
                xigua27_audio_service_prepare_quiesce();
                IOSleep(500);
            }
            printf("XIGUA27 recovery: host CDC reboot requested\n");
            xigua27_recovery_marker("host-cdc-reboot", ticks, 0);
            break;
        }
        if (!infinite && !audio_closing && mach_absolute_time() >= audio_close_at) {
            audio_closing = true;
            xigua27_audio_service_prepare_quiesce();
        }
        if (ticks) {
            uint32_t expired = 0;
            if (xigua27_runtime_monitor(mach_absolute_time(), &expired)) {
                xigua27_recovery_marker("phase-expired", ticks, (int)expired);
                break;
            }
        }
        uint64_t before, after;
        __asm__ volatile("mrs %0, daif" : "=r"(before));
        unsigned pet = xigua_gunyah_call(XIGUA_WDT_PET, 0, 0, NULL);
        __asm__ volatile("mrs %0, daif" : "=r"(after));
        if (ticks < 2 || pet) {
            printf("XIGUA27 recovery: pet=%u tick=%u daif=%llx/%llx timer=%llu phase=%u\n",
                   pet, ticks, before, after, armcpu_timer_interrupts, armcpu_irq_phase);
        }
        if (pet) {
            xigua27_battery_stop();
            xigua27_runtime_stop();
            IOSleep(250);
            panic("XIGUA27 recovery: watchdog pet refused %u", pet);
        }
#ifdef XIGUA27_ARMCPU_SPI_IPI_PROBE
        armcpu_spi_ipi_recovery_tick(ticks);
#endif
        if (!ticks) {
            int armed = xigua27_runtime_arm(deadline);
            if (armed) panic("XIGUA27 recovery: runtime phase arm failed %d", armed);
            xigua27_recovery_marker("runtime-armed", ticks, 0);
            extern int xigua_audio_prepare_service(void);
            int audio_publication = xigua_audio_prepare_service();
            if (audio_publication != ENODEV)
                xigua27_recovery_marker("audio-early-publish", ticks, audio_publication);
            uint32_t phase_probe = 0;
            (void)PE_parse_boot_argn("xigua27-runtime-phase-probe", &phase_probe, sizeof(phase_probe));
            if (phase_probe == 1) {
                int checked = xigua27_runtime_phase_probe();
                xigua27_recovery_marker("runtime-phase-probe", ticks, checked);
                printf("XIGUA27 runtime phase probe: memory-only lifecycle result=%d\n", checked);
            }
            uint32_t metadata_probe = 0;
            (void)PE_parse_boot_argn("xigua27-low32-metadata-probe", &metadata_probe, sizeof(metadata_probe));
            if (metadata_probe == 1) {
                int checked = xigua27_low32_metadata_probe();
                xigua27_recovery_marker("low32-metadata-probe", ticks, checked);
            }
        }
        if (ticks == 30) {
            unsigned haptics_test = 0;
            PE_parse_boot_argn("x27-hap-test", &haptics_test, sizeof(haptics_test));
            if (haptics_test == 1) {
                int result = xigua27_haptics_pulse(100);
                xigua27_recovery_marker("haptics-pulse", ticks, result);
            } else if (haptics_test == 2) {
                int result = xigua27_haptics_probe_motion();
                xigua27_recovery_marker("haptics-motion", ticks, result);
            } else if (haptics_test == 3) {
                static const uint8_t envelope[] = {16, 32, 64, 96, 127, 112, 96, 64, 48, 24, 0};
                int result = xigua27_haptics_play_envelope(envelope, sizeof(envelope));
                xigua27_recovery_marker("haptics-envelope", ticks, result);
            }
        }
#ifdef XIGUA27_UFS_ROM_ROOT
        if (ticks == 60 && rom_root) xigua27_ufs_read_benchmark_start();
#endif
        if (!runtime_started
#ifdef XIGUA27_UFS_ROM_ROOT
            && (!rom_root || x27_ufs_rom_ready())
#endif
#ifdef XIGUA27_UFS_ROM_WRITE
            && (!persistent_data || xigua27_ufs_rom_data_ready())
#endif
        ) {
            runtime_started = true;
            xigua27_bluetooth_start();
            xigua27_battery_start();
#ifdef XIGUA27_GPU_RUNTIME
            xigua27_gpu_start_async();
#endif
#ifdef XIGUA27_TOUCH_RUNTIME
            xigua27_touch_start_async();
#endif
        }
#ifdef XIGUA27_WIFI_RUNTIME
        if (runtime_started && ticks >= 15 && !wifi_requested) {
            wifi_requested = true;
            xigua27_wifi_probe_start();
        }
#endif
#ifdef XIGUA27_MODEM_RUNTIME
        if (!modem_requested) {
            int status = xigua27_mpss_start_selected();
            if (status != EAGAIN) {
                modem_requested = true;
                modem_report = status == 0;
                if (status != ENODEV) xigua27_recovery_marker("modem-foundation-request", ticks, status);
            }
        }
        if (runtime_started && !audio_requested && !audio_closing) {
            int status = xigua27_audio_start_selected();
            audio_requested = status != EAGAIN;
            if (audio_requested && status != ENODEV)
                xigua27_recovery_marker("audio-survey-request", ticks, status);
            if (status == ENODEV) charger_requested = true;
        }
        if (runtime_started && charger_requested) {
            extern int xigua27_charger_start(void);
            int status = xigua27_charger_start();
            if (status != EAGAIN) {
                charger_requested = false;
                printf("XIGUA27 charger: ADSP startup result=%d\n", status);
            }
        }
        const bool modem_progress_due = ticks && ticks <= 20 && ticks % 5 == 0;
        if (modem_report && (!modem_initial_report_done || ticks % 30 == 0 || modem_progress_due)) {
            static const char foundation[] = "XIGUA MODEM stage=2 phase=";
            static const char complete[] = "XIGUA MODEM stage=2 phase=9 error=0 ";
            static const char runtime[] = "XIGUA MODEM stage=5 phase=";
            char snapshot[2048];
            unsigned length = xigua_mpss_foundation_snapshot(snapshot, sizeof(snapshot));
            if (length && length < sizeof(snapshot)) {
                const bool stage2 = length >= sizeof(foundation) &&
                    !memcmp(snapshot, foundation, sizeof(foundation) - 1);
                const bool completed = length >= sizeof(complete) - 1 &&
                    !memcmp(snapshot, complete, sizeof(complete) - 1);
                const bool terminal = stage2 && (completed || snapshot[sizeof(foundation) - 1] == '-');
                const bool first_terminal = terminal && !modem_initial_report_done;
                const bool stage5_progress = modem_progress_due && length >= sizeof(runtime) - 1 &&
                    !memcmp(snapshot, runtime, sizeof(runtime) - 1);
                if (first_terminal || ticks % 30 == 0 || stage5_progress)
                    vermeer_debug_append(snapshot, (int)length);
                if (first_terminal) {
                    uint32_t registered, online;
                    uint64_t memory;
                    xigua27_runtime_resources(&registered, &online, &memory);
                    printf("XIGUA27 RESOURCES: tick=%u registered_cpus=%u online_cpus=%u memory_bytes=%llu\n",
                           ticks, registered, online, (unsigned long long)memory);
#ifdef XIGUA27_UFS_ROM_WRITE
                    if (foundation_only == 1 && completed && registered == 8 && online == 8 &&
                        memory == (8ULL << 30) && persistent_data && xigua27_ufs_rom_data_ready()) {
                        printf("XIGUA27 recovery: Foundation-only qualification complete\n");
                        break;
                    }
#endif
                }
                if (!stage2 || terminal) modem_initial_report_done = true;
            }
        }
#endif
        uint64_t next;
        clock_interval_to_deadline(2, NSEC_PER_SEC, &next);
        for (;;) {
            /* Start GPU/Display/Touch/BT/Battery as soon as UFS ROM + APFS Data
             * become ready instead of waiting up to 2s for the next WDT tick, so
             * IOMobileFramebufferLegacy registers well before backboardd queries
             * iomfb_populate_all_display_infos(). */
            if (!runtime_started
#ifdef XIGUA27_UFS_ROM_ROOT
                && (!rom_root || x27_ufs_rom_ready())
#endif
#ifdef XIGUA27_UFS_ROM_WRITE
                && (!persistent_data || xigua27_ufs_rom_data_ready())
#endif
            ) {
                runtime_started = true;
                xigua27_bluetooth_start();
                xigua27_battery_start();
#ifdef XIGUA27_GPU_RUNTIME
                xigua27_gpu_start_async();
#endif
#ifdef XIGUA27_TOUCH_RUNTIME
                xigua27_touch_start_async();
#endif
            }
            if (mach_absolute_time() >= next) break;
            uint64_t wake = next;
            if (!runtime_started) {
                uint64_t slice;
                clock_interval_to_deadline(20, NSEC_PER_MSEC, &slice);
                if (slice < wake) wake = slice;
            }
            (void)assert_wait_deadline(&ticks, THREAD_UNINT, wake);
            thread_block(THREAD_CONTINUE_NULL);
        }
        ++ticks;
        const bool frame_enabled = xigua27_frame_report_enabled == 1;
#ifdef XIGUA27_UFS_ROM_WRITE
        if (persistent_data && ticks % 30 == 0)
            printf("X27STAGED snapshot %u %d %d %d %d %d %d\n", ticks,
                   native_staged_apps_stage, native_staged_apps_dirs, native_staged_apps_files,
                   native_staged_apps_mib, native_staged_apps_failed, native_staged_apps_error);
#endif
        const bool early_frame = frame_enabled && (ticks == 10 || ticks == 14);
        if (frame_enabled && !wake_frame_tick &&
            __atomic_load_n(&xigua27_display_wake_observed, __ATOMIC_ACQUIRE)) {
            wake_frame_tick = ticks;
            xigua27_recovery_marker("display-wake-sample", ticks, 0);
        }
        const bool wake_frame = wake_frame_tick && (ticks == wake_frame_tick || ticks == wake_frame_tick + 2);
        bool touch_frame = false;
#ifdef XIGUA27_TOUCH_RUNTIME
        // The CDC operator supplies Home when driving the foreground app.
        const bool scripted_desktop = desktop_gestures == 1 || rom_app == 1;
        if (frame_enabled && ticks == 92 && (!xigua27_desktop_usb_ui || scripted_desktop) &&
            xigua27_desktop_home_test) {
            int tested = xigua27_desktop_home_test();
            if (tested != ENOTSUP) xigua27_recovery_marker("desktop-home-test", ticks, tested);
            if (!tested) home_test_tick = ticks;
        }
        if (frame_enabled && desktop_gestures == 1 && (home_pages == 1 || home_pages == 2) &&
            home_test_tick && home_page_step < 3 &&
            ticks == home_test_tick + 3 + home_page_step && xigua27_desktop_prepare_home_pages) {
            static const char *const phases[] = {"desktop-home-edit", "desktop-home-move", "desktop-home-pages"};
            int result = xigua27_desktop_prepare_home_pages(home_page_step);
            xigua27_recovery_marker(phases[home_page_step], ticks, result);
            if (!result) {
                int captured = xigua27_frame_report(ticks);
                xigua27_recovery_marker("frame-report", ticks, captured);
                ++home_page_step;
            }
        }
        const bool seeded_home = home_pages == 3 || physical_desktop;
        if (frame_enabled && desktop_gestures == 1 && seeded_home && !rom_home &&
            home_test_tick && ticks == home_test_tick + 5) {
            int captured = xigua27_frame_report(ticks);
            xigua27_recovery_marker("desktop-home-seeded", ticks, captured);
            xigua27_recovery_marker("frame-report", ticks, captured);
        }
        if (frame_enabled && (rom_home || rom_settings_replay) && home_test_tick && ticks == 120) {
            int result = xigua27_desktop_home_test();
            if (!result) {
                IOSleep(850);
                result = xigua27_desktop_home_test();
            }
            rom_replay_awake = result == 0;
            xigua27_recovery_marker("desktop-home-wake", ticks, result);
        }
        if (frame_enabled && rom_home && rom_replay_awake && ticks == 123)
            rom_home_baseline = xigua27_home_frame_sample(ticks) == 0;
        const bool home_pages_ready = home_page_step == 3 || seeded_home;
        if (desktop_gestures == 1 && home_test_tick && (!home_pages || home_pages_ready) &&
            ticks == (rom_home ? 126 : home_test_tick + (home_pages_ready ? 6 : 5)) &&
            (!rom_home || (rom_home_baseline && scene_samples == 2)) &&
            xigua27_desktop_gestures_start) {
            int result = xigua27_desktop_gestures_start();
            xigua27_recovery_marker("desktop-gestures", ticks, result);
        }
        if (frame_enabled && desktop_gestures != 1 && rom_app != 1 && touch_frame_batches < 3 &&
            (!touch_frame_tick || ticks - touch_frame_tick >= 5)) {
            uint64_t accepted = __atomic_load_n(&xigua27_hid_accepted_reports, __ATOMIC_ACQUIRE);
            if (accepted != captured_touch_reports) {
                captured_touch_reports = accepted;
                touch_frame_tick = ticks;
                ++touch_frame_batches;
                xigua27_recovery_marker("physical-touch-sample", ticks, 0);
            }
        }
        touch_frame = touch_frame_tick && (ticks == touch_frame_tick || ticks == touch_frame_tick + 2);
        touch_frame |= home_test_tick && (ticks == home_test_tick || ticks == home_test_tick + 2);
#endif
        if (ticks % 30 == 0 || (frame_enabled && ticks < 30 && ticks % 5 == 0))
            xigua27_recovery_marker("heartbeat", ticks, 0);
        if (ticks == 5 || ticks == 15 || ticks == 30 || ticks == 60 ||
            ticks == 90 || ticks == 120 || ticks == 145) {
            xigua27_queue_iokit_report(ticks);
        }
        const bool physical_window = physical_desktop && ticks >= 98 && ticks <= 132;
        if (!physical_window && (ticks % 30 == 0 || early_frame)) xigua27_process_report(ticks);
        if (!physical_window && ticks % 30 == 0) xigua27_process_wait_report(ticks);
        if (!physical_window && frame_enabled && (ticks % 30 == 0 || early_frame || touch_frame))
            xigua27_graphics_report(ticks);
        if (!physical_window && frame_enabled && (xigua27_startup_frame_tick(ticks) || wake_frame || touch_frame ||
                              ticks == 60 || ticks == 120 || ticks == 180 || ticks == 240 ||
                              ticks == 300 || ticks == 600 || (physical_desktop && ticks == 133))) {
            int captured = xigua27_frame_report(ticks);
            xigua27_recovery_marker("frame-report", ticks, captured);
        }
#ifdef XIGUA27_TOUCH_RUNTIME
        if (frame_enabled && desktop_gestures == 1 && !physical_desktop &&
            (desktop_scenes == 1 || home_pages_ready) &&
            xigua27_desktop_scene_swipe &&
            (!rom_home || rom_home_baseline) &&
            scene_samples < 2 && ticks == (rom_home ? 124 : 121) + scene_samples) {
            int result = xigua27_desktop_scene_swipe(scene_samples);
            xigua27_recovery_marker(scene_samples ? "desktop-scene-right" : "desktop-scene-left", ticks, result);
            if (!result) {
                IOSleep(650);
                int captured;
                if (rom_home) {
                    captured = xigua27_home_frame_sample(ticks);
                } else {
                    captured = xigua27_frame_report(ticks);
                    xigua27_recovery_marker("frame-report", ticks, captured);
                }
                if (!rom_home || !captured) ++scene_samples;
            }
        }
        const bool rom_settings = rom_settings_replay && rom_replay_awake && home_test_tick;
        if (frame_enabled && (rom_settings || (!rom_home && desktop_gestures == 1 && home_pages == 3 && scene_samples == 2)) &&
            xigua27_desktop_settings_scene) {
            const bool defer_open_frames = rom_settings && xigua27_settings_defer_frames && settings_samples == 0;
            const bool pixel_series = rom_settings && xigua27_settings_pixel_samples && settings_samples == 0;
            if ((settings_samples == 0 && ticks == 123) || (settings_samples == 1 && ticks == 128)) {
                if (settings_samples == 0 && !pixel_series) xigua27_settings_probe(1230);
                xigua27_settings_io_set_active(settings_samples == 0 && !pixel_series);
                if (settings_samples == 0 && !pixel_series && xigua27_settings_profile_begin)
                    xigua27_settings_profile_begin();
                if (rom_settings && settings_samples == 0 && !pixel_series && xigua27_settings_ipc_begin)
                    xigua27_settings_ipc_begin();
                uint64_t parallel_before[XIGUA27_PARALLEL_STATS_COUNT] = {0};
                const bool observe_parallel = pixel_series && xigua_ufs_parallel_snapshot;
                const int parallel_start = observe_parallel ?
                    xigua_ufs_parallel_snapshot(parallel_before, sizeof(parallel_before)) : ENOTSUP;
                uint64_t start = xigua27_settings_time_ns();
                int result = xigua27_desktop_settings_scene(settings_samples);
                uint64_t released = mach_absolute_time(), release_ns;
                absolutetime_to_nanoseconds(released, &release_ns);
                printf("X27APP action %u %llu %llu %d\n", settings_samples, (unsigned long long)start,
                       (unsigned long long)release_ns, result);
                xigua27_recovery_marker(settings_samples ? "desktop-settings-home" : "desktop-settings-open", ticks, result);
                if (!result && pixel_series) {
                    uint32_t exported = xigua27_settings_frame_series(released);
                    if (observe_parallel) {
                        uint64_t parallel_after[XIGUA27_PARALLEL_STATS_COUNT] = {0};
                        const int parallel_end = xigua_ufs_parallel_snapshot(parallel_after, sizeof(parallel_after));
                        xigua27_settings_parallel_report(0, parallel_start, parallel_before);
                        xigua27_settings_parallel_report(1, parallel_end, parallel_after);
                    }
                    for (unsigned i = 0; i < XIGUA27_SETTINGS_FRAME_COUNT; ++i) {
                        if (exported & (UINT32_C(1) << i))
                            xigua27_recovery_marker("frame-report", XIGUA27_SETTINGS_FRAME_FIRST + i, 0);
                    }
                    ++settings_samples;
                } else if (!result) {
                    uint64_t second_frame_deadline = 0;
                    if (settings_samples == 0) {
                        clock_interval_to_deadline(1300, NSEC_PER_MSEC, &second_frame_deadline);
                        IOSleep(100);
                        xigua27_settings_probe(1231);
                        IOSleep(250);
                        xigua27_settings_probe(1232);
                        IOSleep(300);
                    } else {
                        IOSleep(650);
                    }
                    xigua27_settings_frame_sample(ticks, !defer_open_frames);
                    if (rom_settings && settings_samples == 1 && !xigua27_settings_pixel_samples) {
                        if (xigua27_settings_ipc_end) xigua27_settings_ipc_end();
                        xigua27_settings_rom_io_export();
                    }
                    if (second_frame_deadline) {
                        if (mach_absolute_time() < second_frame_deadline &&
                            assert_wait_deadline_with_leeway(&second_frame_deadline, THREAD_UNINT,
                                                             TIMEOUT_URGENCY_SYS_CRITICAL,
                                                             second_frame_deadline, 0) == THREAD_WAITING)
                            thread_block(THREAD_CONTINUE_NULL);
                        xigua27_settings_frame_sample(124, !defer_open_frames);
                        if (defer_open_frames) {
                            // Let launch and scene processing run before reading or transmitting pixels.
                            IOSleep(1550);
                            xigua27_settings_frame_sample(1241, true);
                        }
                        if (xigua27_settings_profile_end) xigua27_settings_profile_end();
                    }
                    ++settings_samples;
                } else {
                    xigua27_settings_io_set_active(0);
                    if (xigua27_settings_profile_end) xigua27_settings_profile_end();
                    if (rom_settings && xigua27_settings_ipc_end) xigua27_settings_ipc_end();
                }
            } else if (settings_samples == 1 && (ticks == 125 || ticks == 127)) {
                xigua27_settings_frame_sample(ticks, true);
            }
        }
#endif
#ifdef XIGUA27_UFS_RUNTIME
        if (ticks == 90
#ifdef XIGUA27_UFS_ROM_ROOT
            && !rom_root
#endif
        ) {
            uint32_t selected = 0;
            (void)PE_parse_boot_argn("xigua27-ufs-probe", &selected, sizeof(selected));
            if (selected == 1) {
                int checked = xigua27_ufs_probe_readonly();
                xigua27_recovery_marker("ufs-readonly-probe", ticks, checked);
#ifdef XIGUA27_UFS_BLOCK_RUNTIME
                if (!checked) {
                    uint32_t publish = 0;
                    (void)PE_parse_boot_argn("xigua27-ufs-publish", &publish, sizeof(publish));
                    if (publish == 1) {
                        int published = xigua27_ufs_publish_readonly(1);
                        xigua27_recovery_marker("ufs-publish", ticks, published);
                    }
                }
#endif
            }
        }
#endif
#ifdef XIGUA27_UFS_BLOCK_RUNTIME
        if (ticks >= 90 && ticks % 30 == 0) xigua27_ufs_publication_report();
#endif
        if (ticks <= 3 || (ticks <= 60 && ticks % 5 == 0)) x27_usb_block_diagnose();
    }
#ifdef XIGUA27_TOUCH_RUNTIME
    if (xigua27_settings_profile_end) xigua27_settings_profile_end();
#endif
    extern int xigua27_audio_service_quiesce(void);
    int audio_stopped = xigua27_audio_service_quiesce();
    if (audio_stopped) xigua27_recovery_marker("audio-service-stop", ticks, audio_stopped);
    xigua27_battery_stop();
    extern void xigua27_charger_quiesce(void);
    xigua27_charger_quiesce();
    xigua27_runtime_stop();
    printf("XIGUA27 recovery: scheduled normal reboot\n");
    xigua27_recovery_marker("pre-reboot", ticks, 0);
    /* Allow the existing CDC worker to transmit before shutdown stops I/O. */
    IOSleep(300);
    int error = reboot_kernel(RB_AUTOBOOT, NULL);
    xigua27_recovery_marker("reboot-return", ticks, error);
    printf("XIGUA27 recovery: normal reboot returned %d\n", error);
    (void)xigua_gunyah_call(0x84000009u, 0, 0, NULL);
    (void)thread_terminate(current_thread());
    thread_block(THREAD_CONTINUE_NULL);
}

void
xigua27_recovery_start(void)
{
    uint32_t requested = 600;
    if (PE_parse_boot_argn("xigua27-recovery-seconds", &requested, sizeof(requested)) && requested == 0) {
        xigua27_run_seconds = 0;
    } else {
        xigua27_run_seconds = xigua27_recovery_seconds(requested);
    }
    (void)PE_parse_boot_argn("xigua27-shutdown-trace", &xigua27_trace_shutdown, sizeof(xigua27_trace_shutdown));
    (void)PE_parse_boot_argn("xigua27-process-report", &xigua27_process_report_enabled,
                           sizeof(xigua27_process_report_enabled));
    (void)PE_parse_boot_argn("xigua27-frame-report", &xigua27_frame_report_enabled,
                           sizeof(xigua27_frame_report_enabled));
    DTEntry chosen;
    const void *value = NULL;
    unsigned length = 0;
    if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua-inline-fua-nonce", &value, &length) != kSuccess ||
        value == NULL || length != 32) {
        panic("XIGUA27 recovery: missing current boot nonce");
    }
    const unsigned char *nonce = value;
    const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; ++i) {
        xigua27_recovery_nonce[2 * i] = hex[nonce[i] >> 4];
        xigua27_recovery_nonce[2 * i + 1] = hex[nonce[i] & 15];
    }
    xigua27_recovery_nonce[64] = '\0';
#ifdef XIGUA27_WIFI_RUNTIME
    xigua27_wifi_capture_config();
#endif
#ifdef XIGUA27_TOUCH_RUNTIME
    const void *usb_ui;
    unsigned usb_ui_length;
    xigua27_desktop_usb_ui =
        SecureDTGetProperty(chosen, "xigua27-desktop-usb-ui", &usb_ui, &usb_ui_length) == kSuccess &&
        usb_ui && usb_ui_length == sizeof(uint32_t) && *(const uint32_t *)usb_ui == 1;
    const void *defer_frames;
    unsigned defer_frames_length;
    xigua27_settings_defer_frames =
        SecureDTGetProperty(chosen, "x27-settings-defer-frames", &defer_frames, &defer_frames_length) == kSuccess &&
        defer_frames && defer_frames_length == sizeof(uint32_t) && *(const uint32_t *)defer_frames == 1;
    const void *pixel_samples;
    unsigned pixel_samples_length;
    xigua27_settings_pixel_samples =
        SecureDTGetProperty(chosen, "x27-settings-pixel-samples", &pixel_samples, &pixel_samples_length) == kSuccess &&
        pixel_samples && pixel_samples_length == sizeof(uint32_t) && *(const uint32_t *)pixel_samples == 1;
    const void *kernel_pc;
    unsigned kernel_pc_length;
    xigua27_settings_kernel_pc =
        SecureDTGetProperty(chosen, "x27-settings-kernel-pc", &kernel_pc, &kernel_pc_length) == kSuccess &&
        kernel_pc && kernel_pc_length == sizeof(uint32_t) && *(const uint32_t *)kernel_pc == 1;
#endif
    xigua27_boot_affinity = xigua27_current_affinity();
    unsigned status = 0;
    if (xigua_gunyah_call(XIGUA_WDT_STATUS, 0, 0, &status) || !(status & XIGUA_WDT_ACTIVE)) {
        /* The loader may not have armed it: take it over (u16 ms times, CONTROL 3 enables). */
        (void)xigua_gunyah_call(XIGUA_WDT_TIME, 60000, 65000, NULL);
        (void)xigua_gunyah_call(XIGUA_WDT_CONTROL, 3, 0, NULL);
        (void)xigua_gunyah_call(XIGUA_WDT_PET, 0, 0, NULL);
        status = 0;
        if (xigua_gunyah_call(XIGUA_WDT_STATUS, 0, 0, &status) || !(status & XIGUA_WDT_ACTIVE)) {
            panic("XIGUA27 recovery: Gunyah watchdog unavailable (status 0x%x)", status);
        }
    }
    if (xigua_gunyah_present) {
        boolean_t installed = xigua27_install_reset_hook();
        xigua27_recovery_marker(installed ? "reset-hook-ready" : "reset-hook-existing", 0, 0);
    }
    thread_t thread;
    if (kernel_thread_start(xigua27_recovery_worker, NULL, &thread) != KERN_SUCCESS) {
        panic("XIGUA27 recovery: cannot start watchdog worker");
    }
    thread_deallocate(thread);
    printf("XIGUA27 recovery: watchdog live (status 0x%x), normal reboot scheduled at %u s\n", status, xigua27_run_seconds);
}
