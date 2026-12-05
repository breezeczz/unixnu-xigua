/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_MACH_VM_64_H
#define XIGUA_MACH_VM_64_H

#include <mach/mach.h>

extern kern_return_t mach_vm_read_overwrite(vm_map_read_t target_task,
    mach_vm_address_t address, mach_vm_size_t size, mach_vm_address_t data,
    mach_vm_size_t *outsize);
extern kern_return_t mach_vm_write(vm_map_t target_task,
    mach_vm_address_t address, vm_offset_t data, mach_msg_type_number_t dataCnt);

static inline kern_return_t xigua_vm_read(vm_map_read_t task, vm_address_t address,
    vm_size_t size, vm_address_t data, vm_size_t *outsize)
{
    mach_vm_size_t copied = 0;
    kern_return_t result = mach_vm_read_overwrite(task, (mach_vm_address_t)address,
        (mach_vm_size_t)size, (mach_vm_address_t)data, &copied);
    if (outsize)
        *outsize = (vm_size_t)copied;
    return result;
}

static inline kern_return_t xigua_vm_write(vm_map_t task, vm_address_t address,
    vm_offset_t data, mach_msg_type_number_t size)
{
    return mach_vm_write(task, (mach_vm_address_t)address, data, size);
}

#endif
