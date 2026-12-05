/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_CMCAPTURE_VM_VIEW_H
#define XIGUA_CMCAPTURE_VM_VIEW_H

#include "XiguaRearCameraClient.h"
#include "XiguaRearCameraRuntimeTrace.h"

#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* Scoped CMCapture-only dispatch-once VM feature cache override for 24A446.
 * Pins CMCapture's exact UUID and 56-byte _FigCaptureIsRunningInVirtualization
 * getter code before clearing its cached sAnswer flag directly in-process so
 * physical capture graphs initialize while VideoToolbox keeps real
 * kern.hv_vmm_present detection. */
static intptr_t xigua_cmc_slide_cached = 0;

static int xigua_cmcapture_physical_view(void)
{
    uint32_t virtual_machine = 0;
    size_t length = sizeof(virtual_machine);
    if (sysctlbyname("kern.hv_vmm_present", &virtual_machine, &length, NULL, 0) ||
        length != sizeof(virtual_machine) || virtual_machine != 1)
        return 1;
    uint32_t (*image_count)(void) = dlsym(RTLD_DEFAULT, "_dyld_image_count");
    const char *(*image_name)(uint32_t) = dlsym(RTLD_DEFAULT, "_dyld_get_image_name");
    const struct mach_header *(*image_header)(uint32_t) = dlsym(RTLD_DEFAULT, "_dyld_get_image_header");
    if (!image_count || !image_name || !image_header)
        return 2;
    static const uint8_t uuid[16] = {
        0x99, 0x5f, 0xc2, 0x2b, 0x41, 0xbd, 0x37, 0xb4,
        0x81, 0x2f, 0x26, 0x86, 0xb8, 0x1c, 0x26, 0x94,
    };
    static const uint8_t getter[56] = {
        0x28, 0x49, 0x1a, 0xd0, 0x08, 0x19, 0x45, 0xf9, 0x1f, 0x05, 0x00, 0xb1, 0x81, 0x00, 0x00, 0x54,
        0x28, 0x49, 0x1a, 0xb0, 0x00, 0xe1, 0x78, 0x39, 0xc0, 0x03, 0x5f, 0xd6, 0x7f, 0x23, 0x03, 0xd5,
        0xfd, 0x7b, 0xbf, 0xa9, 0xfd, 0x03, 0x00, 0x91, 0x9b, 0x8f, 0x06, 0x94, 0xfd, 0x7b, 0xc1, 0xa8,
        0xff, 0x23, 0x03, 0xd5, 0xf7, 0xff, 0xff, 0x17,
    };
    const uint64_t getter_address = UINT64_C(0x1b08deb74);
    const uint64_t answer_address = UINT64_C(0x1e5203e38);
    const uint64_t token_address = UINT64_C(0x1e5204a30);
    uint32_t count = image_count();
    if (count > 4096)
        return 3;
    for (uint32_t i = 0; i < count; ++i) {
        const char *name = image_name(i);
        if (!name || strcmp(name, "/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture"))
            continue;
        const struct mach_header_64 *header = (const struct mach_header_64 *)image_header(i);
        if (!header || header->magic != MH_MAGIC_64 || header->ncmds > 256 || header->sizeofcmds > 1024 * 1024)
            return 4;
        const uint8_t *cursor = (const uint8_t *)(header + 1);
        size_t remaining = header->sizeofcmds;
        bool identity = false, has_text = false, answer_writable = false, token_writable = false;
        uint64_t text_vmaddr = 0, text_vmsize = 0;
        for (uint32_t command = 0; command < header->ncmds; ++command) {
            if (remaining < sizeof(struct load_command))
                return 5;
            const struct load_command *load = (const struct load_command *)cursor;
            if (load->cmdsize < sizeof(*load) || load->cmdsize > remaining)
                return 5;
            if (load->cmd == LC_UUID && load->cmdsize == sizeof(struct uuid_command))
                identity = !memcmp(((const struct uuid_command *)load)->uuid, uuid, sizeof(uuid));
            if (load->cmd == LC_SEGMENT_64 && load->cmdsize >= sizeof(struct segment_command_64)) {
                const struct segment_command_64 *segment = (const struct segment_command_64 *)load;
                if (!strncmp(segment->segname, "__TEXT", 16)) {
                    text_vmaddr = segment->vmaddr;
                    text_vmsize = segment->vmsize;
                    has_text = true;
                }
                if (!strncmp(segment->segname, "__DATA", 16) && (segment->initprot & VM_PROT_WRITE)) {
                    answer_writable |= answer_address >= segment->vmaddr && segment->vmsize >= 1 &&
                        answer_address - segment->vmaddr <= segment->vmsize - 1;
                    token_writable |= token_address >= segment->vmaddr && segment->vmsize >= sizeof(dispatch_once_t) &&
                        token_address - segment->vmaddr <= segment->vmsize - sizeof(dispatch_once_t);
                }
            }
            cursor += load->cmdsize;
            remaining -= load->cmdsize;
        }
        if (!identity || !has_text || !answer_writable || !token_writable)
            return 6;
        if (getter_address < text_vmaddr || getter_address - text_vmaddr + sizeof(getter) > text_vmsize)
            return 6;
        intptr_t slide = (intptr_t)((uintptr_t)header - (uintptr_t)text_vmaddr);
        __atomic_store_n(&xigua_cmc_slide_cached, slide, __ATOMIC_RELEASE);
        const uint8_t *code_ptr = (const uint8_t *)(uintptr_t)(getter_address + (uint64_t)slide);
        if (memcmp(code_ptr, getter, sizeof(getter)) != 0)
            return 7;
        volatile uint8_t *answer_ptr = (volatile uint8_t *)(uintptr_t)(answer_address + (uint64_t)slide);
        volatile uint8_t *ext_ptr = (volatile uint8_t *)(uintptr_t)(UINT64_C(0x1e5203e68) + (uint64_t)slide);
        dispatch_once_t *token_ptr = (dispatch_once_t *)(uintptr_t)(token_address + (uint64_t)slide);
        /* Clear both cached virtualization booleans and mark the dispatch_once
         * token done (-1) directly so _FigCaptureIsRunningInVirtualization always
         * takes its fast path returning 0 without invoking dispatch_once_f. */
        __atomic_store_n(answer_ptr, 0, __ATOMIC_RELEASE);
        __atomic_store_n(ext_ptr, 0, __ATOMIC_RELEASE);
        __atomic_store_n(token_ptr, (dispatch_once_t)-1, __ATOMIC_RELEASE);
        if (__atomic_load_n(answer_ptr, __ATOMIC_ACQUIRE) != 0)
            return 14;
        if (__atomic_load_n(token_ptr, __ATOMIC_ACQUIRE) != (dispatch_once_t)-1)
            return 15;
        xigua_camera_trace_value("CameraPhysicalVmView", 0);
        return 0;
    }
    return 8;
}

#endif
