/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "XiguaAudioBoard.h"
#include "XiguaAudioSnapshot.h"
#include "XiguaAudioSurvey.h"
#include "XiguaUfs27.h"
#include "XiguaUfs27RomRead.h"
#ifdef XIGUA27_AUDIO_FIRMWARE
#include "XiguaAdspFirmware27.h"
#endif

extern "C" unsigned fuxi_gpu_access(uintptr_t, uint64_t *, unsigned, unsigned);
extern "C" void vermeer_debug_append(const char *, int);
extern "C" unsigned xigua_usb_debug_ready(void);
extern "C" uint32_t system_inshutdown;
#ifdef XIGUA27_AUDIO_WIFI
extern "C" int xigua27_wifi_dma_bootstrap(void);
extern "C" volatile uint32_t xigua_power_modem_startup_released;
extern "C" int xigua_apps_smmu_audio_cellular_ready(void);
#endif
#ifdef XIGUA27_AUDIO_TRANSPORT
extern "C" void xigua27_audio_transport_probe(void);
extern "C" volatile uint32_t xigua27_gpu_startup_stage;
extern "C" volatile int xigua27_gpu_startup_result;
#endif
#ifdef XIGUA27_AUDIO_PCM
extern "C" void xigua27_audio_playback_probe(uint32_t);
#endif

namespace {
struct ReadWindow {
    uintptr_t address;
    uint32_t bytes;
    uint32_t faultOffset;
};

int readWord(void *context, uint32_t offset, uint32_t *value)
{
    auto *window = static_cast<ReadWindow *>(context);
    if (!value || offset % sizeof(*value) || offset > window->bytes - sizeof(*value)) {
        return EINVAL;
    }
    uint64_t word = 0;
    if (fuxi_gpu_access(window->address + offset, &word, 0, 0)) {
        window->faultOffset = offset;
        return EIO;
    }
    *value = static_cast<uint32_t>(word);
    return 0;
}

int snapshot(uint64_t base, uint32_t bytes, void *out, uint64_t &fault, uint32_t &smemReads)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(base, bytes);
    IOMemoryMap *mapping = memory ?
        memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
    if (memory) {
        memory->release();
    }
    if (!mapping) {
        return ENXIO;
    }

    ReadWindow window = {mapping->getVirtualAddress(), bytes, UINT32_MAX};
    int result = 0;
    if (base == XIGUA_AUDIO_SMEM_BASE) {
        if (xigua_audio_snapshot_smem(out, bytes, readWord, &window, &smemReads)) {
            result = EIO;
        }
    } else {
        auto *words = static_cast<uint32_t *>(out);
        for (uint32_t offset = 0; offset < bytes && !result; offset += sizeof(*words)) {
            result = readWord(&window, offset, &words[offset / sizeof(*words)]);
        }
    }
    __asm__ volatile("dmb oshld" ::: "memory");
    if (window.faultOffset != UINT32_MAX) {
        fault = base + window.faultOffset;
    }
    mapping->release();
    return result;
}

void surveyWorker(void *context, wait_result_t)
{
    thread_set_thread_name(current_thread(), "xigua27-audio");
    static const char start[] = "XIGUA27 audio: survey begin\n";
    vermeer_debug_append(start, sizeof(start) - 1);

    void *smem = IOMallocData(XIGUA_AUDIO_SMEM_BYTES);
    auto *cmdDb = static_cast<uint8_t *>(IOMallocData(XIGUA_AUDIO_CMD_DB_BYTES));
    uint32_t smemReads = 0;
    uint64_t fault = 0;
    int status = ENOMEM;
    XiguaAudioSurvey survey = {};
    if (smem && cmdDb) {
        status = snapshot(XIGUA_AUDIO_SMEM_BASE, XIGUA_AUDIO_SMEM_BYTES, smem, fault, smemReads);
        if (!status) {
            status = snapshot(XIGUA_AUDIO_CMD_DB_BASE, XIGUA_AUDIO_CMD_DB_BYTES, cmdDb, fault, smemReads);
        }
        if (!status && xigua_audio_survey(smem, XIGUA_AUDIO_SMEM_BYTES, cmdDb,
                                         XIGUA_AUDIO_CMD_DB_BYTES, &survey)) {
            status = EIO;
        }
    }
    if (smem) {
        IOFreeData(smem, XIGUA_AUDIO_SMEM_BYTES);
    }
    if (cmdDb) {
        IOFreeData(cmdDb, XIGUA_AUDIO_CMD_DB_BYTES);
    }

    char line[420];
    int length = snprintf(line, sizeof(line),
        "XIGUA27 audio: survey status=%d fault=%llx reads=%u partition=%d "
        "smp2p=%d slave=%d bits=%x glink=%u items=%d,%d,%d,%d,%d "
        "rails=%d,%d addresses=%x,%x\n",
        status, static_cast<unsigned long long>(fault), smemReads, survey.partition_status,
        survey.smp2p_status, survey.slave_index, survey.slave_bits, survey.glink_valid,
        survey.item_status[0], survey.item_status[1], survey.item_status[2],
        survey.item_status[3], survey.item_status[4], survey.rail_status[0],
        survey.rail_status[1], survey.rails[0].address, survey.rails[1].address);
    if (length > 0 && static_cast<size_t>(length) < sizeof(line)) {
        vermeer_debug_append(line, length);
    }
#ifdef XIGUA27_AUDIO_FIRMWARE
    const auto stage = context ? *static_cast<const uint32_t *>(context) : 1;
    if (!status && !survey.partition_status) {
        if (stage == 2) xigua27_adsp_firmware_probe();
#ifdef XIGUA27_AUDIO_TRANSPORT
        if (stage == 3 && !survey.rail_status[0] && !survey.rail_status[1] && !survey.slave_bits)
            xigua27_audio_transport_probe();
#endif
#ifdef XIGUA27_AUDIO_PCM
        if ((stage == 4 || stage == 5) && !survey.rail_status[0] && !survey.rail_status[1] && !survey.slave_bits)
            xigua27_audio_playback_probe(stage);
#ifdef XIGUA27_AUDIO_CAPTURE
        if (stage == 6 && !survey.rail_status[0] && !survey.rail_status[1] && !survey.slave_bits)
            xigua27_audio_playback_probe(stage);
#endif
#ifdef XIGUA27_AUDIO_DUPLEX
        if ((stage == 7 || stage == 8) && !survey.rail_status[0] && !survey.rail_status[1] && !survey.slave_bits)
            xigua27_audio_playback_probe(stage);
#endif
#endif
    }
#else
    (void)context;
#endif
    thread_terminate(current_thread());
    thread_block(THREAD_CONTINUE_NULL);
}
} // namespace

extern "C" int xigua27_audio_start_selected(void)
{
    DTEntry chosen;
    const void *value = nullptr;
    unsigned length = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-audio-stage", &value, &length) != kSuccess) {
        return ENODEV;
    }
    uint32_t stage = 0;
    if (!value || length != sizeof(stage)) {
        return EINVAL;
    }
    memcpy(&stage, value, sizeof(stage));
    bool verifyFirmware = false;
    bool runTransport = false;
#ifdef XIGUA27_AUDIO_TRANSPORT
    runTransport = stage == 3;
#endif
#ifdef XIGUA27_AUDIO_PCM
    runTransport = runTransport || stage == 4 || stage == 5;
#endif
#ifdef XIGUA27_AUDIO_CAPTURE
    runTransport = runTransport || stage == 6;
#endif
#ifdef XIGUA27_AUDIO_DUPLEX
    runTransport = runTransport || stage == 7 || stage == 8;
#endif
#ifdef XIGUA27_AUDIO_FIRMWARE
    verifyFirmware = stage == 2;
    if (verifyFirmware || runTransport) {
        const bool modem_selected =
            SecureDTGetProperty(chosen, "xigua27-modem-stage", &value, &length) == kSuccess;
        if (modem_selected) {
            uint32_t modem_stage = 0;
            if (!value || length != sizeof(modem_stage)) return EINVAL;
            memcpy(&modem_stage, value, sizeof(modem_stage));
            // Do not take TCS1 or start QMP until MPSS has restored the
            // startup votes, completed its exchange and allocated SMEM.
            if (modem_stage == 2) return EAGAIN;
            if (modem_stage != 5 || stage < 7) return EBUSY;
            if (!__atomic_load_n(&xigua_power_modem_startup_released, __ATOMIC_ACQUIRE))
                return EAGAIN;
        }
        if (SecureDTGetProperty(chosen, "xigua27-wifi-probe", &value, &length) == kSuccess) {
#ifdef XIGUA27_AUDIO_WIFI
            uint32_t combined = 0;
            if (stage < 7 || SecureDTGetProperty(chosen, "xigua27-audio-wifi", &value, &length) != kSuccess ||
                !value || length != sizeof(combined)) return EBUSY;
            memcpy(&combined, value, sizeof(combined));
            if (combined != 1) return EBUSY;
            const int bootstrap = xigua27_wifi_dma_bootstrap();
            if (bootstrap <= 0) return bootstrap ? EIO : EAGAIN;
            if (modem_selected) {
                const int ready = xigua_apps_smmu_audio_cellular_ready();
                if (ready) return ready;
            }
#else
            return EBUSY;
#endif
        }
        else if (modem_selected) {
            return EBUSY;
        }
        uint32_t media = 0;
        if (SecureDTGetProperty(chosen, "xigua27-modem-media", &value, &length) != kSuccess ||
            !value || length != sizeof(media)) {
            return EINVAL;
        }
        memcpy(&media, value, sizeof(media));
        if (media != 1) return EINVAL;
    }
#endif
    if (stage != 1 && !verifyFirmware && !runTransport) return EINVAL;
    if (!x27_ufs_rom_selected() || !xigua27_ufs_rom_data_selected()) {
        return ENODEV;
    }
    if (__atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE)) {
        return EBUSY;
    }
    bool needsUsb = true;
#ifdef XIGUA27_AUDIO_APP_IO
    if (stage == 7 || stage == 8) {
        uint32_t acoustic = 0;
        if (SecureDTGetProperty(chosen, "xigua27-audio-acoustic-test", &value, &length) == kSuccess) {
            if (!value || length != sizeof(acoustic)) return EINVAL;
            memcpy(&acoustic, value, sizeof(acoustic));
            if (acoustic != 1) return EINVAL;
        }
        needsUsb = acoustic == 1;
    }
#endif
    if (!x27_ufs_rom_ready() || !xigua27_ufs_rom_data_ready() || (needsUsb && !xigua_usb_debug_ready())) {
        return EAGAIN;
    }
#ifdef XIGUA27_AUDIO_TRANSPORT
    if (runTransport) {
        const auto gpuStage = __atomic_load_n(&xigua27_gpu_startup_stage, __ATOMIC_ACQUIRE);
        if (gpuStage == 0xdead) return EIO;
        if (gpuStage != 3) return EAGAIN;
        if (__atomic_load_n(&xigua27_gpu_startup_result, __ATOMIC_ACQUIRE)) return EIO;
    }
#endif
    thread_t thread = THREAD_NULL;
    static uint32_t stages[] = {1, 2, 3, 4, 5, 6, 7, 8};
    void *context = &stages[stage - 1];
    if (kernel_thread_start(surveyWorker, context, &thread) != KERN_SUCCESS) {
        return EIO;
    }
    thread_deallocate(thread);
    return 0;
}
