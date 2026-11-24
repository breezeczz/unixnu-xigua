// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/locks.h>
#include <kern/task.h>
#include <kern/thread_call.h>
#include <sys/codesign.h>
#include <sys/errno.h>
#include <sys/proc.h>

#include "XiguaHapticsAudio.h"

static LCK_GRP_DECLARE(hapticsAudioLocks, "xigua haptics audio");
static LCK_MTX_DECLARE(queueLock, &hapticsAudioLocks);
static thread_call_t player;
static uint8_t pending[64];
static unsigned head, count;
static bool scheduled, cancelled, claimed;

static constexpr unsigned fifoWordSamples = 4;

static unsigned takeSamples(uint8_t *samples, unsigned capacity)
{
    unsigned taken = count < capacity ? count : capacity;
    for (unsigned i = 0; i < taken; ++i) {
        samples[i] = pending[head];
        head = (head + 1) % sizeof(pending);
    }
    count -= taken;
    return taken;
}

static unsigned takeFifoWords(uint8_t *samples, unsigned capacity, bool allowTail)
{
    capacity -= capacity % fifoWordSamples;
    unsigned ready = count < capacity ? count : capacity;
    if (!allowTail) {
        ready -= ready % fifoWordSamples;
    }
    unsigned taken = takeSamples(samples, ready);
    unsigned padded = (taken + fifoWordSamples - 1) / fifoWordSamples * fifoWordSamples;
    memset(samples + taken, 0, padded - taken);
    return padded;
}

static int refill(void *, uint8_t *samples, unsigned capacity)
{
    lck_mtx_lock(&queueLock);
    // Keep live writes word-aligned as in the OnePlus FIFO refill path.
    // Pad a partial word when the hardware has only one or two periods left.
    int result = cancelled ? -1 : (int)takeFifoWords(samples, capacity,
        capacity >= XIGUA_HAPTICS_STREAM_FILL - 2);
    lck_mtx_unlock(&queueLock);
    return result;
}

static void playQueued(thread_call_param_t, thread_call_param_t)
{
    for (;;) {
        uint8_t samples[8];
        lck_mtx_lock(&queueLock);
        // A trailing zero can arrive after the previous FIFO has stopped.
        // Silence inside an active waveform is still supplied by refill().
        while (count && !pending[head]) {
            head = (head + 1) % sizeof(pending);
            --count;
        }
        unsigned initial = takeFifoWords(samples, sizeof(samples), true);
        if (!initial) {
            cancelled = false;
            scheduled = false;
            lck_mtx_unlock(&queueLock);
            return;
        }
        lck_mtx_unlock(&queueLock);

        int result = xigua27_haptics_play_stream(samples, initial, refill, nullptr);
        if (result) {
            lck_mtx_lock(&queueLock);
            count = 0;
            lck_mtx_unlock(&queueLock);
            if (result != ECANCELED) {
                printf("XIGUA27 haptics: audio playback error=%d\n", result);
            }
        }
    }
}

static bool isAudioServer(task_t task)
{
    // Platform CodeDirectory of /usr/libexec/audiomxd on iOS 27.0.1 24A446.
    static const uint8_t expected[] = {
        0xf7, 0xc0, 0x0e, 0x5d, 0xdc, 0x79, 0xe8, 0x33, 0xb3, 0x45,
        0x3e, 0x12, 0x77, 0x09, 0x52, 0xee, 0xcc, 0xcf, 0xd9, 0x13,
    };
    proc_t process = current_proc();
    if (task != current_task() || !process || !csproc_get_platform_binary(process)) {
        return false;
    }
    const char *identity = csproc_get_identity(process);
    auto *blob = csproc_get_blob(process);
    const uint8_t *hash = blob ? csblob_get_cdhash(blob) : nullptr;
    return identity && !strcmp(identity, "com.apple.audiomxd") &&
        hash && !memcmp(hash, expected, sizeof(expected));
}

// AudioToolbox matches this class before starting the stock haptic server.
class AHSFirmwareReadyNotifier final : public IOService {
    OSDeclareDefaultStructors(AHSFirmwareReadyNotifier)
};
OSDefineMetaClassAndStructors(AHSFirmwareReadyNotifier, IOService)

class XiguaHapticsUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(XiguaHapticsUserClient)
    task_t owner = nullptr;
    bool connected = false;

public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override
    {
        if (type || !isAudioServer(task) || !IOUserClient::initWithTask(task, security, type, properties)) {
            return false;
        }
        owner = task;
        return true;
    }

    bool start(IOService *provider) override
    {
        if (!OSDynamicCast(AHSFirmwareReadyNotifier, provider) || !IOUserClient::start(provider)) {
            return false;
        }
        lck_mtx_lock(&queueLock);
        if (!claimed) {
            claimed = connected = true;
        }
        lck_mtx_unlock(&queueLock);
        if (connected) {
            printf("XIGUA27 haptics: audiomxd opened actuator\n");
        }
        return connected;
    }

    IOReturn clientClose() override
    {
        lck_mtx_lock(&queueLock);
        if (connected) {
            count = 0;
            cancelled = scheduled;
            claimed = connected = false;
        }
        lck_mtx_unlock(&queueLock);
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
        IOExternalMethodDispatch *, OSObject *, void *) override
    {
        if (current_task() != owner || !args || args->asyncWakePort || args->scalarInputCount ||
            args->scalarOutputCount || args->structureOutputSize || args->structureInputDescriptor) {
            return kIOReturnBadArgument;
        }
        const auto *input = static_cast<const uint8_t *>(args->structureInput);
        size_t length = args->structureInputSize;
        if (selector == XiguaHapticsRouteResult || selector == XiguaHapticsRegistrationResult) {
            size_t expected = selector == XiguaHapticsRouteResult ? sizeof(XiguaHapticsRouteStatus) :
                sizeof(XiguaHapticsRegistrationStatus);
            if (!input || length != expected) {
                return kIOReturnBadArgument;
            }
            lck_mtx_lock(&queueLock);
            bool admitted = connected;
            lck_mtx_unlock(&queueLock);
            if (!admitted) {
                return kIOReturnNotOpen;
            }
            if (selector == XiguaHapticsRouteResult) {
                XiguaHapticsRouteStatus route;
                memcpy(&route, input, sizeof(route));
                printf("XIGUA27 haptics: HAL global route device=%u status=%d\n", route.device, route.status);
            } else {
                XiguaHapticsRegistrationStatus trace;
                memcpy(&trace, input, sizeof(trace));
                printf("XIGUA27 haptics: HAL registration queries=%#x lookups=%#x plugin=%u/%d "
                    "scoped_uid=%u/%d dev_list=%u/%d bytes=%u system_uid=%u/%d\n",
                    trace.property_queries, trace.lookup_attempts, trace.plugin, trace.plugin_status, trace.scoped_uid.device,
                    trace.scoped_uid.status, trace.device_list.device, trace.device_list.status,
                    trace.device_list_bytes, trace.system_uid.device, trace.system_uid.status);
            }
            return kIOReturnSuccess;
        }
        if (selector == XiguaHapticsSubmit) {
            if (!input || !length || length > XIGUA_HAPTICS_PACKET_SAMPLES) {
                return kIOReturnBadArgument;
            }
            for (unsigned i = 0; i < length; ++i) {
                if (input[i] > 127) {
                    return kIOReturnBadArgument;
                }
            }
        } else if (selector != XiguaHapticsCancel || length) {
            return kIOReturnBadArgument;
        }

        lck_mtx_lock(&queueLock);
        IOReturn result = kIOReturnSuccess;
        if (!connected) {
            result = kIOReturnNotOpen;
        } else if (selector == XiguaHapticsCancel) {
            count = 0;
            cancelled = scheduled;
        } else if (cancelled || length > sizeof(pending) - count) {
            result = kIOReturnBusy;
        } else {
            for (unsigned i = 0; i < length; ++i) {
                pending[(head + count + i) % sizeof(pending)] = input[i];
            }
            count += length;
            if (!scheduled) {
                scheduled = true;
                thread_call_enter(player);
            }
        }
        lck_mtx_unlock(&queueLock);
        return result;
    }
};
OSDefineMetaClassAndStructors(XiguaHapticsUserClient, IOUserClient)

extern "C" {
int xigua27_haptics_audio_ready;
}

extern "C" void xigua27_haptics_enqueue_sample(uint8_t amplitude)
{
    if (!__atomic_load_n(&xigua27_haptics_audio_ready, __ATOMIC_ACQUIRE) || !player) {
        return;
    }
    if (amplitude > 127u) {
        amplitude = 127u;
    }
    lck_mtx_lock(&queueLock);
    if (cancelled && !scheduled) {
        cancelled = false;
    }
    if (!cancelled) {
        if (count >= sizeof(pending)) {
            head = (head + 1) % sizeof(pending);
            --count;
        }
        pending[(head + count) % sizeof(pending)] = amplitude;
        ++count;
        if (!scheduled) {
            scheduled = true;
            thread_call_enter(player);
        }
    }
    lck_mtx_unlock(&queueLock);
}

extern "C" void xigua27_haptics_cancel(void)
{
    lck_mtx_lock(&queueLock);
    count = 0;
    cancelled = scheduled;
    lck_mtx_unlock(&queueLock);
}

extern "C" void xigua27_haptics_reset_cancel(void)
{
    lck_mtx_lock(&queueLock);
    if (!scheduled) {
        cancelled = false;
    }
    lck_mtx_unlock(&queueLock);
}

extern "C" int xigua27_haptics_start_service(void)
{
    if (__atomic_load_n(&xigua27_haptics_audio_ready, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    int error = xigua27_haptics_check_hardware();
    if (error) {
        return error;
    }
    auto *provider = IOService::getPlatform();
    auto *service = OSTypeAlloc(AHSFirmwareReadyNotifier);
    if (!service) {
        return ENOMEM;
    }
    if (!provider || !service->init() || !service->attach(provider)) {
        service->release();
        return EIO;
    }
    if (!service->start(provider)) {
        service->detach(provider);
        service->release();
        return EIO;
    }
    player = thread_call_allocate(playQueued, nullptr);
    if (!player || !service->setProperty("IOUserClientClass", "XiguaHapticsUserClient") ||
        !service->setProperty("NativeSandboxGrantProcess", "audiomxd")) {
        if (player) {
            thread_call_free(player);
            player = nullptr;
        }
        service->stop(provider);
        service->detach(provider);
        service->release();
        return EIO;
    }
    service->registerService();
    __atomic_store_n(&xigua27_haptics_audio_ready, 1, __ATOMIC_RELEASE);
    service->release();
    return 0;
}
