/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraClient.h"
#include "XiguaRearCameraTransport.h"

#include <CoreMedia/CMSync.h>
#include <IOKit/IOMapTypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>

struct XiguaCameraConnection {
    io_connect_t port;
    mach_vm_address_t address;
    uint32_t camera_id;
};

static IOReturn empty_method(XiguaCameraConnection *connection, uint32_t selector)
{
    if (!connection)
        return kIOReturnBadArgument;
    return IOConnectCallScalarMethod(connection->port, selector, NULL, 0, NULL, NULL);
}

static IOReturn read_values(XiguaCameraConnection *connection, uint32_t selector, uint64_t values[3])
{
    uint32_t count = 3;
    IOReturn result = IOConnectCallScalarMethod(connection->port, selector, NULL, 0, values, &count);
    return result == kIOReturnSuccess && count != 3 ? kIOReturnInternalError : result;
}

static io_service_t match_camera(void)
{
    CFMutableDictionaryRef matching = IOServiceMatching(XIGUA_REAR_CAMERA_SERVICE);
    return matching ? IOServiceGetMatchingService(MACH_PORT_NULL, matching) : IO_OBJECT_NULL;
}

bool xigua_camera_connection_available(void)
{
    io_service_t service = match_camera();
    if (!service)
        return false;
    IOObjectRelease(service);
    return true;
}

IOReturn xigua_camera_connection_open(XiguaCameraConnection **connection)
{
    if (!connection)
        return kIOReturnBadArgument;
    *connection = NULL;
    io_service_t service = match_camera();
    if (!service)
        return kIOReturnNoDevice;
    XiguaCameraConnection *candidate = calloc(1, sizeof(*candidate));
    if (!candidate) {
        IOObjectRelease(service);
        return kIOReturnNoMemory;
    }
    IOReturn status = IOServiceOpen(service, mach_task_self(), XiguaCameraTransportVersion, &candidate->port);
    IOObjectRelease(service);
    if (status != kIOReturnSuccess)
        goto fail;
    uint64_t values[3];
    status = read_values(candidate, XiguaCameraTransportInfo, values);
    if (status != kIOReturnSuccess)
        goto fail;
    if (values[0] != XiguaCameraTransportVersion || values[1] != XiguaCameraTransportSlots ||
        values[2] != XiguaCameraTransportFrameBytes) {
        status = kIOReturnUnsupported;
        goto fail;
    }
    mach_vm_size_t length = 0;
    status = IOConnectMapMemory64(candidate->port, XiguaCameraTransportMemoryFrames, mach_task_self(),
        &candidate->address, &length, kIOMapAnywhere | kIOMapReadOnly);
    if (status != kIOReturnSuccess)
        goto fail;
    if (length != XiguaCameraTransportMappingBytes || !candidate->address) {
        status = kIOReturnInternalError;
        goto fail;
    }
    *connection = candidate;
    return kIOReturnSuccess;

fail:
    xigua_camera_connection_close(candidate);
    return status;
}

void xigua_camera_connection_close(XiguaCameraConnection *connection)
{
    if (!connection)
        return;
    if (connection->port) {
        xigua_camera_connection_stop(connection);
        if (connection->address)
            IOConnectUnmapMemory64(connection->port, XiguaCameraTransportMemoryFrames,
                mach_task_self(), connection->address);
        IOServiceClose(connection->port);
    }
    free(connection);
}

IOReturn xigua_camera_connection_start(XiguaCameraConnection *connection, uint32_t camera_id)
{
    if (!connection || camera_id >= XiguaCameraCount)
        return kIOReturnBadArgument;
    connection->camera_id = camera_id;
    const uint64_t input[1] = {camera_id};
    return IOConnectCallScalarMethod(connection->port, XiguaCameraTransportStart,
        input, 1, NULL, NULL);
}

IOReturn xigua_camera_connection_stop(XiguaCameraConnection *connection)
{
    return empty_method(connection, XiguaCameraTransportStop);
}

IOReturn xigua_camera_connection_status(XiguaCameraConnection *connection, XiguaCameraConnectionStatus *status)
{
    if (!connection || !status)
        return kIOReturnBadArgument;
    uint64_t values[3];
    IOReturn result = read_values(connection, XiguaCameraTransportStatus, values);
    if (result != kIOReturnSuccess)
        return result;
    if (values[0] > 1 || values[1] > INT_MAX)
        return kIOReturnInternalError;
    *status = (XiguaCameraConnectionStatus){values[0] != 0, (int)values[1], values[2]};
    return kIOReturnSuccess;
}

static IOReturn release_slot(XiguaCameraConnection *connection, uint64_t slot, uint64_t sequence)
{
    const uint64_t input[] = {slot, sequence};
    return IOConnectCallScalarMethod(connection->port, XiguaCameraTransportRelease, input, 2, NULL, NULL);
}

IOReturn xigua_camera_connection_acquire(XiguaCameraConnection *connection, unsigned red_x,
    unsigned red_y, XiguaCameraFrame *frame)
{
    if (!connection || !frame || red_x > 1 || red_y > 1)
        return kIOReturnBadArgument;
    if (frame->sequence)
        return kIOReturnBusy;
    uint64_t values[3];
    IOReturn status = read_values(connection, XiguaCameraTransportDequeue, values);
    if (status != kIOReturnSuccess)
        return status;
    if (values[0] >= XiguaCameraTransportSlots || !values[1])
        return kIOReturnInternalError;
    CMTime pts = CMClockMakeHostTimeFromSystemUnits(values[2]);
    if (!CMTIME_IS_NUMERIC(pts) || pts.timescale <= 0) {
        release_slot(connection, values[0], values[1]);
        return kIOReturnInternalError;
    }
    const bool is_front = (connection->camera_id == XiguaCameraIdFront);
    const bool is_uw = (connection->camera_id == XiguaCameraIdUltraWide);
    const uint8_t *base = (const uint8_t *)(uintptr_t)connection->address;
    *frame = (XiguaCameraFrame){
        .raw = {
            .data = base + values[0] * XiguaCameraTransportFrameBytes,
            .length = is_front ? XiguaCameraFrontFrameBytes :
                (is_uw ? XiguaCameraUltraWideFrameBytes : XiguaCameraTransportFrameBytes),
            .stride = is_front ? XiguaCameraFrontStride :
                (is_uw ? XiguaCameraUltraWideStride : XiguaCameraTransportStride),
            .width = is_front ? XiguaCameraFrontWidth :
                (is_uw ? XiguaCameraUltraWideWidth : XiguaCameraTransportWidth),
            .height = is_front ? XiguaCameraFrontHeight :
                (is_uw ? XiguaCameraUltraWideHeight : XiguaCameraTransportHeight),
            .red_x = red_x, .red_y = red_y,
        },
        .presentation_time = pts, .sequence = values[1], .slot = values[0],
    };
    return kIOReturnSuccess;
}

IOReturn xigua_camera_connection_release(XiguaCameraConnection *connection, XiguaCameraFrame *frame)
{
    if (!connection || !frame || !frame->sequence || frame->slot >= XiguaCameraTransportSlots)
        return kIOReturnBadArgument;
    IOReturn result = release_slot(connection, frame->slot, frame->sequence);
    if (result == kIOReturnSuccess)
        *frame = (XiguaCameraFrame){0};
    return result;
}

IOReturn xigua_camera_connection_set_ae(XiguaCameraConnection *connection,
    uint32_t exposure_lines, uint32_t analog_gain_x256)
{
    if (!connection || !exposure_lines || !analog_gain_x256)
        return kIOReturnBadArgument;
    const uint64_t input[2] = {exposure_lines, analog_gain_x256};
    return IOConnectCallScalarMethod(connection->port, XiguaCameraTransportSetAe,
        input, 2, NULL, NULL);
}

IOReturn xigua_camera_connection_set_focus(XiguaCameraConnection *connection, uint32_t lens_dac)
{
    if (!connection || lens_dac > 1023u)
        return kIOReturnBadArgument;
    const uint64_t input[1] = {lens_dac};
    return IOConnectCallScalarMethod(connection->port, XiguaCameraTransportSetFocus,
        input, 1, NULL, NULL);
}

static pthread_mutex_t g_ctrl_port_lock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t g_ctrl_port = IO_OBJECT_NULL;
static bool g_ctrl_port_tried = false;

static io_connect_t ensure_ctrl_port(bool retry_on_null)
{
    pthread_mutex_lock(&g_ctrl_port_lock);
    if (!g_ctrl_port && (!g_ctrl_port_tried || retry_on_null)) {
        g_ctrl_port_tried = true;
        io_service_t service = match_camera();
        if (service) {
            if (IOServiceOpen(service, mach_task_self(), XiguaCameraTransportTraceType, &g_ctrl_port) != kIOReturnSuccess)
                g_ctrl_port = IO_OBJECT_NULL;
            IOObjectRelease(service);
        }
    }
    io_connect_t port = g_ctrl_port;
    pthread_mutex_unlock(&g_ctrl_port_lock);
    return port;
}

IOReturn xigua_camera_set_flash(uint32_t mode, uint32_t current_ma, uint32_t duration_ms)
{
    io_connect_t port = ensure_ctrl_port(true);
    if (!port)
        return kIOReturnNoDevice;
    const uint64_t input[3] = {mode, current_ma, duration_ms};
    return IOConnectCallScalarMethod(port, XiguaCameraTransportSetFlash, input, 3, NULL, NULL);
}

void xigua_camera_klog(uint32_t tag, uint32_t value)
{
    io_connect_t port = ensure_ctrl_port(false);
    if (port) {
        const uint64_t input[2] = {tag, value};
        (void)IOConnectCallScalarMethod(port, XiguaCameraTransportTrace, input, 2, NULL, NULL);
    }
}
