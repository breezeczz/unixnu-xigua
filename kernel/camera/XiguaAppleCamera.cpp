/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraStream.h"
#include "XiguaRearCameraDmaNative.h"
#include "XiguaRearCameraTransport.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach/vm_param.h>
#include <sys/codesign.h>
#include <sys/errno.h>
#include <sys/proc.h>

extern "C" void proc_selfname(char *, int);
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t, void *, integer_t, thread_t *);
extern "C" const uint32_t xigua27_camera_runtime_ready = 1;

namespace {
const char kCameraEntitlement[] = "com.apple.camera.iokit-user-access";
const char kCameraDaemon[] = "cameracaptured";

enum class SlotState { Free, Hardware, Ready, Held };

struct Slot {
    SlotState state;
    uint64_t sequence;
    uint64_t ticks;
};

int oldest_ready(const Slot *slots)
{
    int oldest = -1;
    for (unsigned i = 0; i < XiguaCameraTransportSlots; ++i)
        if (slots[i].state == SlotState::Ready &&
            (oldest < 0 || slots[i].sequence < slots[oldest].sequence))
            oldest = (int)i;
    return oldest;
}

int free_slot(const Slot *slots)
{
    for (unsigned i = 0; i < XiguaCameraTransportSlots; ++i)
        if (slots[i].state == SlotState::Free)
            return (int)i;
    return -1;
}
}

/*
 * Published as IOKit class "AppleCamera" with userclient "AppleCameraUserClient".
 * Matches 24A446 CMCapture driver table Entry #0:
 *   IOKit service: "AppleCamera"
 *   Plugin path:   "/System/Library/MediaCapture/ISP.mediacapture"
 *   Factory:       "ISPCaptureDeviceCreate"
 * Stock cameracaptured already carries AppleCameraUserClient in its entitlements.
 */
class AppleCamera : public IOService {
    OSDeclareDefaultStructors(AppleCamera)

public:
    bool start(IOService *provider) override;
    void free() override;
    bool begin_capture();
    void finish_capture(bool retained);
    IOReturn set_flash(uint32_t mode, uint32_t current_ma, uint32_t duration_ms);

private:
    IOLock *lock = nullptr;
    IOLock *flash_lock = nullptr;
    bool capturing = false;
    bool faulted = false;
};

OSDefineMetaClassAndStructors(AppleCamera, IOService)

bool AppleCamera::start(IOService *provider)
{
    lock = IOLockAlloc();
    flash_lock = IOLockAlloc();
    if (!lock || !flash_lock || !IOService::start(provider) ||
        !setProperty(kIOUserClientClassKey, "AppleCameraUserClient") ||
        !setProperty("NativeSandboxGrantProcess", kCameraDaemon))
        return false;
    setName("AppleCamera");
    registerService();
    IOLog("X27CAM: published AppleCamera IOService\n");
    return true;
}

void AppleCamera::free()
{
    if (flash_lock) {
        IOLockLock(flash_lock);
        (void)xigua27_camera_set_flash(XiguaCameraFlashOff, 0, 0);
        IOLockUnlock(flash_lock);
        IOLockFree(flash_lock);
    }
    if (lock)
        IOLockFree(lock);
    IOService::free();
}

IOReturn AppleCamera::set_flash(uint32_t mode, uint32_t current_ma, uint32_t duration_ms)
{
    if (!flash_lock)
        return kIOReturnNotReady;
    IOLockLock(flash_lock);
    int rc = xigua27_camera_set_flash(mode, current_ma, duration_ms);
    IOLockUnlock(flash_lock);
    static const char __attribute__((section("__DATA,__camtbl"))) kFlashFmt[] =
        "X27CAM FLASH m=%u ma=%u ms=%u rc=%d\n";
    IOLog(kFlashFmt, mode, current_ma, duration_ms, rc);
    if (rc == 0)
        return kIOReturnSuccess;
    if (rc == EINVAL)
        return kIOReturnBadArgument;
    if (rc == ENODEV)
        return kIOReturnNoDevice;
    return kIOReturnIOError;
}

bool AppleCamera::begin_capture()
{
    IOLockLock(lock);
    const bool available = !capturing && !faulted;
    if (available)
        capturing = true;
    IOLockUnlock(lock);
    return available;
}

void AppleCamera::finish_capture(bool retained)
{
    IOLockLock(lock);
    faulted |= retained;
    capturing = false;
    IOLockUnlock(lock);
}

class AppleCameraUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleCameraUserClient)

public:
    bool initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
        IOExternalMethodDispatch *, OSObject *, void *) override;

private:
    IOReturn start_capture(uint32_t camera_id);
    void stop_capture(bool closing);
    IOReturn dequeue(uint64_t *output);
    IOReturn release_frame(uint64_t slot, uint64_t sequence);
    static void worker(void *context, wait_result_t);
    static int pick_next_slot(void *context, uint32_t consumed_slot);
    static bool stop_requested(void *context);
    static bool poll_ae(void *context, uint32_t *exposure_lines, uint32_t *analog_gain_x256);
    static bool poll_focus(void *context, uint32_t *lens_dac);
    static XiguaRearCameraFrameAction on_frame(void *context, const void *frame, size_t bytes, uint64_t);

    AppleCamera *service = nullptr;
    IOLock *lock = nullptr;
    IOBufferMemoryDescriptor *storage = nullptr;
    XiguaRearCameraDmaNative *cached_dma = nullptr;
    uint8_t *bytes = nullptr;
    task_t owner = TASK_NULL;
    Slot slots[XiguaCameraTransportSlots] = {};
    uint32_t active_camera_id = XiguaCameraIdRear;
    size_t active_frame_bytes = XiguaCameraTransportFrameBytes;
    uint64_t sequence = 0;
    uint64_t dropped = 0;
    uint64_t dequeued = 0;
    uint64_t returned = 0;
    uint32_t ae_exposure_lines = 0;
    uint32_t ae_analog_gain_x256 = 0;
    bool ae_pending = false;
    uint32_t focus_dac = 0;
    bool focus_pending = false;
    int capture_error = 0;
    bool running = false;
    bool stopping = false;
    bool closing = false;
    bool trace_only = false;
    bool owned_flash = false;
};

OSDefineMetaClassAndStructors(AppleCameraUserClient, IOUserClient)

bool AppleCameraUserClient::initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties)
{
    if (!task || task != current_task() ||
        (type != XiguaCameraTransportVersion && type != XiguaCameraTransportTraceType) ||
        !IOUserClient::initWithTask(task, token, type, properties))
        return false;
    trace_only = (type == XiguaCameraTransportTraceType);
    char process[32] = {};
    proc_selfname(process, sizeof(process));
    if (strcmp(process, kCameraDaemon) != 0 || !csproc_get_platform_binary(current_proc()))
        return false;
    auto access = copyClientEntitlement(task, kCameraEntitlement);
    if (access != kOSBooleanTrue) {
        if (access)
            access->release();
        return false;
    }
    access->release();
    if (!setProperty(kIOUserClientEntitlementsKey, kCameraEntitlement))
        return false;
    task_reference(task);
    owner = task;
    return true;
}

bool AppleCameraUserClient::start(IOService *provider)
{
    auto *camera = OSDynamicCast(AppleCamera, provider);
    if (!camera || !IOUserClient::start(provider))
        return false;
    if (trace_only) {
        camera->retain();
        service = camera;
        return true;
    }
    if (!camera->open(this))
        return false;
    camera->retain();
    service = camera;
    lock = IOLockAlloc();
    if (!lock)
        return false;
    storage = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        static_cast<IOOptionBits>(kIODirectionOutIn) | kIOMemoryKernelUserShared | kIOMemoryMapperNone,
        XiguaCameraTransportMappingBytes, PAGE_SIZE);
    if (!storage)
        return false;
    bytes = static_cast<uint8_t *>(storage->getBytesNoCopy());
    if (!bytes)
        return false;
    bzero(bytes, XiguaCameraTransportMappingBytes);
    return true;
}

void AppleCameraUserClient::free()
{
    if (owned_flash && service) {
        (void)service->set_flash(XiguaCameraFlashOff, 0, 0);
        owned_flash = false;
    }
    if (cached_dma) {
        if (xigua_rear_camera_dma_retire_drained(cached_dma) == 0)
            (void)xigua_rear_camera_dma_destroy(cached_dma);
        cached_dma = nullptr;
    }
    if (storage)
        storage->release();
    if (lock)
        IOLockFree(lock);
    if (owner)
        task_deallocate(owner);
    if (service) {
        if (!trace_only)
            service->close(this);
        service->release();
    }
    IOUserClient::free();
}

IOReturn AppleCameraUserClient::clientClose()
{
    if (owned_flash && service) {
        (void)service->set_flash(XiguaCameraFlashOff, 0, 0);
        owned_flash = false;
    }
    if (lock)
        stop_capture(true);
    if (cached_dma) {
        if (xigua_rear_camera_dma_retire_drained(cached_dma) == 0)
            (void)xigua_rear_camera_dma_destroy(cached_dma);
        cached_dma = nullptr;
    }
    terminate();
    return kIOReturnSuccess;
}

IOReturn AppleCameraUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
    if (current_task() != owner)
        return kIOReturnNotPrivileged;
    if (type != XiguaCameraTransportMemoryFrames || !options || !memory || !storage)
        return kIOReturnBadArgument;
    *options = kIOMapReadOnly;
    storage->retain();
    *memory = storage;
    return kIOReturnSuccess;
}

IOReturn AppleCameraUserClient::start_capture(uint32_t camera_id)
{
    if (camera_id >= XiguaCameraCount)
        return kIOReturnBadArgument;
    IOLockLock(lock);
    if (closing || running) {
        IOLockUnlock(lock);
        return kIOReturnBusy;
    }
    for (const Slot &slot : slots) {
        if (slot.state == SlotState::Held) {
            IOLockUnlock(lock);
            return kIOReturnBusy;
        }
    }
    if (!service->begin_capture()) {
        IOLockUnlock(lock);
        return kIOReturnBusy;
    }
    static const size_t __attribute__((section("__DATA,__camtbl"))) kFrameBytes[XiguaCameraCount] = {
        XiguaCameraTransportFrameBytes, XiguaCameraFrontFrameBytes, XiguaCameraUltraWideFrameBytes,
    };
    bzero(slots, sizeof(slots));
    slots[0].state = SlotState::Hardware;
    slots[1].state = SlotState::Hardware;
    active_camera_id = camera_id;
    active_frame_bytes = kFrameBytes[camera_id];
    dropped = 0;
    dequeued = 0;
    returned = 0;
    ae_exposure_lines = 0;
    ae_analog_gain_x256 = 0;
    ae_pending = false;
    focus_dac = 0;
    focus_pending = false;
    capture_error = 0;
    stopping = false;
    running = true;
    retain();
    thread_t thread;
    if (kernel_thread_start_priority(worker, this, 92, &thread) != KERN_SUCCESS) {
        running = false;
        service->finish_capture(false);
        IOLockUnlock(lock);
        release();
        return kIOReturnNoResources;
    }
    thread_deallocate(thread);
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

void AppleCameraUserClient::stop_capture(bool disconnecting)
{
    IOLockLock(lock);
    closing |= disconnecting;
    stopping = true;
    while (running)
        IOLockSleep(lock, &running, THREAD_UNINT);
    IOLockUnlock(lock);
}

bool AppleCameraUserClient::stop_requested(void *context)
{
    auto *client = static_cast<AppleCameraUserClient *>(context);
    IOLockLock(client->lock);
    bool stop = client->stopping;
    IOLockUnlock(client->lock);
    return stop;
}

bool AppleCameraUserClient::poll_ae(void *context, uint32_t *exposure_lines, uint32_t *analog_gain_x256)
{
    auto *client = static_cast<AppleCameraUserClient *>(context);
    IOLockLock(client->lock);
    bool pending = client->ae_pending && !client->stopping;
    if (pending) {
        *exposure_lines = client->ae_exposure_lines;
        *analog_gain_x256 = client->ae_analog_gain_x256;
        client->ae_pending = false;
    }
    IOLockUnlock(client->lock);
    return pending;
}

bool AppleCameraUserClient::poll_focus(void *context, uint32_t *lens_dac)
{
    auto *client = static_cast<AppleCameraUserClient *>(context);
    IOLockLock(client->lock);
    bool pending = client->focus_pending && !client->stopping;
    if (pending) {
        *lens_dac = client->focus_dac;
        client->focus_pending = false;
    }
    IOLockUnlock(client->lock);
    return pending;
}

int AppleCameraUserClient::pick_next_slot(void *context, uint32_t consumed_slot)
{
    auto *client = static_cast<AppleCameraUserClient *>(context);
    if (consumed_slot >= XiguaCameraTransportSlots)
        return -1;
    IOLockLock(client->lock);
    int next = free_slot(client->slots);
    if (next < 0) {
        next = oldest_ready(client->slots);
        if (next >= 0)
            ++client->dropped;
    }
    if (next >= 0)
        client->slots[next].state = SlotState::Hardware;
    IOLockUnlock(client->lock);
    return next;
}

XiguaRearCameraFrameAction AppleCameraUserClient::on_frame(void *context,
    const void *frame, size_t length, uint64_t slot_iova)
{
    auto *client = static_cast<AppleCameraUserClient *>(context);
    (void)slot_iova;
    if (!frame || length != client->active_frame_bytes ||
        frame < client->bytes ||
        frame >= client->bytes + XiguaCameraTransportMappingBytes)
        return XiguaCameraFrameReject;
    const size_t slot = (size_t)(static_cast<const uint8_t *>(frame) - client->bytes) /
        XiguaCameraTransportFrameBytes;
    const uint64_t ticks = mach_absolute_time();
    IOLockLock(client->lock);
    XiguaRearCameraFrameAction act = XiguaCameraFrameContinue;
    if (client->stopping) {
        client->slots[slot].state = SlotState::Free;
        act = XiguaCameraFrameStop;
    } else {
        client->slots[slot] = {SlotState::Ready, ++client->sequence, ticks};
    }
    IOLockUnlock(client->lock);
    return act;
}

void AppleCameraUserClient::worker(void *context, wait_result_t)
{
    auto *client = static_cast<AppleCameraUserClient *>(context);
    const XiguaRearCameraStreamRequest request = {
        on_frame, pick_next_slot, stop_requested, poll_ae, poll_focus,
        client->storage, reinterpret_cast<void **>(&client->cached_dma), client, client->active_camera_id,
    };
    bool retained = false;
    int error = xigua27_rear_camera_stream(&request, &retained);
    IOLockLock(client->lock);
    client->capture_error = error;
    IOLog("X27CAM end c=%u f=%llu d=%llu dq=%llu rt=%llu e=%d r=%u\n",
        client->active_camera_id, client->sequence, client->dropped, client->dequeued,
        client->returned, error, unsigned(retained));
    client->service->finish_capture(retained);
    client->running = false;
    IOLockWakeup(client->lock, &client->running, false);
    IOLockUnlock(client->lock);
    client->release();
    (void)thread_terminate(current_thread());
}

IOReturn AppleCameraUserClient::dequeue(uint64_t *output)
{
    IOLockLock(lock);
    int slot = oldest_ready(slots);
    if (slot < 0) {
        IOLockUnlock(lock);
        return kIOReturnNotReady;
    }
    slots[slot].state = SlotState::Held;
    ++dequeued;
    output[0] = (uint64_t)slot;
    output[1] = slots[slot].sequence;
    output[2] = slots[slot].ticks;
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

IOReturn AppleCameraUserClient::release_frame(uint64_t slot, uint64_t frame_sequence)
{
    if (slot >= XiguaCameraTransportSlots)
        return kIOReturnBadArgument;
    IOLockLock(lock);
    bool held = slots[slot].state == SlotState::Held && slots[slot].sequence == frame_sequence;
    if (held) {
        slots[slot].state = SlotState::Free;
        ++returned;
    }
    IOLockUnlock(lock);
    return held ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn AppleCameraUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *, OSObject *, void *)
{
    if (current_task() != owner)
        return kIOReturnNotPrivileged;
    if (!arguments || !service || arguments->structureInputSize ||
        arguments->structureOutputSize || arguments->structureInputDescriptor ||
        arguments->structureOutputDescriptor)
        return kIOReturnBadArgument;
    if (selector == XiguaCameraTransportTrace) {
        if (arguments->scalarInputCount != 2 || arguments->scalarOutputCount != 0 ||
            !arguments->scalarInput)
            return kIOReturnBadArgument;
        static const char __attribute__((section("__DATA,__camtbl"))) kTraceFmt[] = "X27CAM T %u %x\n";
        IOLog(kTraceFmt, (unsigned)arguments->scalarInput[0], (unsigned)arguments->scalarInput[1]);
        return kIOReturnSuccess;
    }
    if (selector == XiguaCameraTransportSetFlash) {
        if (arguments->scalarInputCount != 3 || arguments->scalarOutputCount != 0 ||
            !arguments->scalarInput)
            return kIOReturnBadArgument;
        const uint32_t mode = (uint32_t)arguments->scalarInput[0];
        const uint32_t current_ma = (uint32_t)arguments->scalarInput[1];
        const uint32_t duration_ms = (uint32_t)arguments->scalarInput[2];
        IOReturn ret = service->set_flash(mode, current_ma, duration_ms);
        if (ret == kIOReturnSuccess)
            owned_flash = (mode != XiguaCameraFlashOff && current_ma > 0u);
        return ret;
    }
    if (trace_only || !lock)
        return kIOReturnUnsupported;

    static const uint8_t __attribute__((section("__DATA,__camtbl"))) kSelIO[][2] = {
        [XiguaCameraTransportInfo] = {0, 3},
        [XiguaCameraTransportStart] = {1, 0},
        [XiguaCameraTransportStop] = {0, 0},
        [XiguaCameraTransportDequeue] = {0, 3},
        [XiguaCameraTransportRelease] = {2, 0},
        [XiguaCameraTransportStatus] = {0, 3},
        [XiguaCameraTransportTrace] = {2, 0},
        [XiguaCameraTransportSetAe] = {2, 0},
        [XiguaCameraTransportSetFocus] = {1, 0},
        [XiguaCameraTransportSetFlash] = {3, 0},
    };
    if (selector >= sizeof(kSelIO) / sizeof(kSelIO[0]))
        return kIOReturnUnsupported;
    const uint32_t inputs = kSelIO[selector][0];
    const uint32_t outputs = kSelIO[selector][1];
    if (arguments->scalarInputCount != inputs || arguments->scalarOutputCount != outputs ||
        (inputs && !arguments->scalarInput) || (outputs && !arguments->scalarOutput))
        return kIOReturnBadArgument;

    switch (selector) {
    case XiguaCameraTransportInfo:
        arguments->scalarOutput[0] = XiguaCameraTransportVersion;
        arguments->scalarOutput[1] = XiguaCameraTransportSlots;
        arguments->scalarOutput[2] = XiguaCameraTransportFrameBytes;
        return kIOReturnSuccess;
    case XiguaCameraTransportStart:
        return start_capture((uint32_t)arguments->scalarInput[0]);
    case XiguaCameraTransportStop:
        stop_capture(false);
        return kIOReturnSuccess;
    case XiguaCameraTransportDequeue:
        return dequeue(arguments->scalarOutput);
    case XiguaCameraTransportRelease:
        return release_frame(arguments->scalarInput[0], arguments->scalarInput[1]);
    case XiguaCameraTransportStatus:
        IOLockLock(lock);
        arguments->scalarOutput[0] = running;
        arguments->scalarOutput[1] = (uint64_t)capture_error;
        arguments->scalarOutput[2] = dropped;
        IOLockUnlock(lock);
        return kIOReturnSuccess;
    case XiguaCameraTransportSetAe:
        if (!arguments->scalarInput[0] || !arguments->scalarInput[1])
            return kIOReturnBadArgument;
        IOLockLock(lock);
        ae_exposure_lines = (uint32_t)arguments->scalarInput[0];
        ae_analog_gain_x256 = (uint32_t)arguments->scalarInput[1];
        ae_pending = true;
        IOLockUnlock(lock);
        return kIOReturnSuccess;
    case XiguaCameraTransportSetFocus:
        if (arguments->scalarInput[0] > 1023u)
            return kIOReturnBadArgument;
        IOLockLock(lock);
        focus_dac = (uint32_t)arguments->scalarInput[0];
        focus_pending = true;
        IOLockUnlock(lock);
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}

extern "C" int xigua27_rear_camera_publish(void)
{
    static uint32_t published;
    uint32_t zero = 0;
    if (!__atomic_compare_exchange_n(&published, &zero, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;
    IOService *platform = IOService::getPlatform();
    if (!platform)
        return ENXIO;
    auto *service = new AppleCamera;
    if (!service || !service->init() || !service->attach(platform)) {
        OSSafeReleaseNULL(service);
        return ENOMEM;
    }
    if (!service->start(platform)) {
        service->detach(platform);
        service->release();
        return EIO;
    }
    return 0;
}
