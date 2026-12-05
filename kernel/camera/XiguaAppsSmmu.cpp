/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <sys/errno.h>
#include <pexpert/device_tree.h>
#include <mach/mach_time.h>
extern "C" unsigned fuxi_gpu_access(uintptr_t,uint64_t *,unsigned,unsigned);
extern "C" uintptr_t xigua_apps_smmu_thread_id(void);
static IOLock *apps_mutex;
static IOMemoryMap *apps_mapping;
static uintptr_t apps_registers;
static IOMemoryMap *apps_write_mapping;
static uintptr_t apps_write_registers;
static uintptr_t apps_thread_id(){return xigua_apps_smmu_thread_id();}
static int apps_lock(){
    IOLock *lock=__atomic_load_n(&apps_mutex,__ATOMIC_ACQUIRE);
    if(!lock){
        IOLock *candidate=IOLockAlloc();if(!candidate)return ENOMEM;
        IOLock *empty=nullptr;
        if(!__atomic_compare_exchange_n(&apps_mutex,&empty,candidate,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))IOLockFree(candidate);
        lock=__atomic_load_n(&apps_mutex,__ATOMIC_ACQUIRE);
    }
    IOLockLock(lock);return 0;
}
static void apps_unlock(){IOLockUnlock(__atomic_load_n(&apps_mutex,__ATOMIC_ACQUIRE));}
static uint64_t apps_now_ms(){uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000000;}
static void apps_sleep(unsigned ms){IOSleep(ms);}
static int apps_option(){
    DTEntry chosen;const void *value=nullptr;unsigned bytes=0;uint32_t enabled=0;
    if(SecureDTLookupEntry(nullptr,"/chosen",&chosen)!=kSuccess||SecureDTGetProperty(chosen,"xigua-modem-ipa-lease",&value,&bytes)!=kSuccess)return 0;
    if(!value||bytes!=4)return -1;memcpy(&enabled,value,4);return enabled==1?1:-1;
}
static int apps_audio_wifi_option()
{
    DTEntry chosen;
    const void *value = nullptr;
    unsigned bytes = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-audio-wifi", &value, &bytes) != kSuccess) return 0;
    uint32_t enabled;
    if (!value || bytes != sizeof(enabled)) return -1;
    memcpy(&enabled, value, sizeof(enabled));
    return enabled == 1 ? 1 : -1;
}

static int apps_wifi_option()
{
    const int modem = apps_option();
    return modem ? modem : apps_audio_wifi_option();
}
static int apps_camera_option()
{
    DTEntry isp;
    if (SecureDTLookupEntry(nullptr, "/arm-io/isp", &isp) == kSuccess)
        return 1;
    DTEntry chosen;
    const void *value = nullptr;
    unsigned bytes = 0;
    uint32_t enabled = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-camera-smmu", &value, &bytes) != kSuccess)
        return 0;
    if (!value || bytes != sizeof(enabled))
        return -1;
    memcpy(&enabled, value, sizeof(enabled));
    return enabled == 1 ? 1 : -1;
}
static int apps_iris3_option() { return 0; }
#ifdef XIGUA_IOS27_APPS_SMMU_NO_WIFI
static int apps_no_wifi_option(){
    DTEntry chosen;
    const void *value=nullptr;
    unsigned bytes=0;
    uint32_t enabled=0;
    if(SecureDTLookupEntry(nullptr,"/chosen",&chosen)!=kSuccess||
       SecureDTGetProperty(chosen,"xigua27-ipa-no-wifi",&value,&bytes)!=kSuccess)return 0;
    if(!value||bytes!=sizeof(enabled))return -1;
    memcpy(&enabled,value,sizeof(enabled));
    return enabled==1?1:-1;
}
#endif
static int apps_map(){
    if(apps_registers)return 0;
    IODeviceMemory *memory=IODeviceMemory::withRange(0x15000000,0x100000);
    apps_mapping=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache|kIOMapReadOnly):nullptr;
    if(memory)memory->release();apps_registers=apps_mapping?apps_mapping->getVirtualAddress():0;
    return apps_registers?0:ENOMEM;
}
static int apps_read32(void *,uint32_t at,uint32_t *out){
    if(!out||!apps_registers||(at&3)||at>0xffffc)return EINVAL;uint64_t value=0;
    if(fuxi_gpu_access(apps_registers+at,&value,0,0))return EFAULT;*out=(uint32_t)value;return 0;
}
static int apps_read64(void *,uint32_t at,uint64_t *out){
    if(!out||!apps_registers||(at&7)||at>0xffff8)return EINVAL;
    return fuxi_gpu_access(apps_registers+at,out,0,1)?EFAULT:0;
}
static int apps_program_map(){
    if(apps_write_registers)return 0;
    IODeviceMemory *m=IODeviceMemory::withRange(0x15000000,0x100000);
    apps_write_mapping=m?m->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    if(m)m->release();apps_write_registers=apps_write_mapping?apps_write_mapping->getVirtualAddress():0;
    return apps_write_registers?0:ENOMEM;
}
static int apps_raw_write32(uint32_t at,uint32_t value){
    if(!apps_write_registers||(at&3)||at>0xffffc)return EINVAL;uint64_t v=value;
    return fuxi_gpu_access(apps_write_registers+at,&v,1,0)?EFAULT:0;
}
static int apps_raw_write64(uint32_t at,uint64_t value){
    if(!apps_write_registers||(at&7)||at>0xffff8)return EINVAL;
    return fuxi_gpu_access(apps_write_registers+at,&value,1,1)?EFAULT:0;
}
static int apps_program_barrier(){__asm__ volatile("dsb sy":::"memory");return 0;}
#include "XiguaAppsSmmu.inc"
#include "XiguaAppsSmmuProgram.inc"

#include "XiguaAppsSmmuStreams.inc"

#include "XiguaAudioSmmuLease27.inc"

#include "XiguaBluetoothSmmu.inc"
