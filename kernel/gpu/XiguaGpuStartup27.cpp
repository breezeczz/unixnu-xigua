/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <sys/errno.h>
#include "XiguaRuntimePhases27.h"
extern "C" {
extern volatile int native_owner_root_accepted,native_owner_cache_stage,native_owner_cache_status;
extern volatile int native_owner_cache_authorized,native_owner_cache_root_recheck;
extern volatile int native_owner_data_stage,native_owner_data_status;
extern uint32_t system_inshutdown;
extern int xigua27_coprocessor_begin(unsigned),xigua27_coprocessor_end(unsigned);
extern int xigua_upstream_gpu_start(void);
extern int xigua_gpu_zap_metadata_handoff(void);
extern int xigua27_keystore_start(void);
extern void xigua27_cpufreq_start(void);
extern int xigua27_rear_camera_publish(void);
extern IOService *native_adreno_published_service(void);
void xigua27_gpu_start_async(void);
void xigua27_gpu_init_complete(void);
volatile uint32_t xigua27_gpu_startup_stage;
volatile int xigua27_gpu_startup_result;
}
static uint32_t gpu_init_complete;
extern "C" void xigua27_gpu_init_complete(void)
{
    __atomic_store_n(&gpu_init_complete,1u,__ATOMIC_RELEASE);
}
static bool root_ready(void)
{
    return native_owner_root_accepted==1 && native_owner_cache_stage==6 &&
        native_owner_cache_status==0 && native_owner_cache_authorized==1 &&
        native_owner_cache_root_recheck==1 && native_owner_data_stage==4 &&
        native_owner_data_status==0 && !__atomic_load_n(&system_inshutdown,__ATOMIC_ACQUIRE);
}
extern "C" int OSKextLoadKextWithIdentifier(const char *);
extern "C" void native_legacy_display_probe(void),native_legacy_display_late_probe(void);
extern "C" volatile uint32_t native_legacy_stage;
extern "C" {volatile uint32_t xigua27_display_startup_stage;volatile int xigua27_display_startup_result;}
static void display_start(void)
{
    unsigned enabled=0;
    if(!PE_parse_boot_argn("xigua27-display-start",&enabled,sizeof enabled) || enabled!=1)return;
    uint32_t token=0;int result=ECANCELED;
    if(!root_ready())goto done;
    result=xigua27_runtime_phase_begin("gpu",15000,&token);
    if(result)goto done;
    xigua27_display_startup_stage=1;
    result=OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily");
    if(result)goto done;
    {
        const OSSymbol *name=OSSymbol::withCString("IOMobileFramebufferLegacy");
        const OSMetaClass *parent=name?OSMetaClass::getMetaClassWithName(name):nullptr;
        OSSafeReleaseNULL(name);
        if(!parent || parent->getClassSize()!=0x1dd8){result=EINVAL;goto done;}
    }
    result=xigua27_runtime_phase_heartbeat(token);
    if(result || !root_ready()){if(!result)result=ECANCELED;goto done;}
    xigua27_display_startup_stage=2;
    native_legacy_display_probe();
    result=xigua27_runtime_phase_heartbeat(token);
    if(result || !root_ready()){if(!result)result=ECANCELED;goto done;}
    native_legacy_display_late_probe();
    if(native_legacy_stage!=10){result=EIO;goto done;}
    /* The real registered display retains its GOP/IOSurface resources. */
    result=xigua27_runtime_phase_end(token);
done:
    xigua27_display_startup_result=result;xigua27_display_startup_stage=result?0xdead:3;
    IOLog("XIGUA27 DISPLAY: startup stage=%u result=0x%x legacy=%u\n",xigua27_display_startup_stage,unsigned(result),native_legacy_stage);
    /* An uncertain initialization keeps its phase and resources until reset. */
}
static void worker(void *,wait_result_t)
{
    xigua27_gpu_startup_stage=1;
    unsigned ephemeral=0;
    uint64_t deadline;clock_interval_to_deadline(120,NSEC_PER_SEC,&deadline);
    while(!root_ready() && mach_absolute_time()<deadline &&
        !__atomic_load_n(&system_inshutdown,__ATOMIC_ACQUIRE))IOSleep(20);
    int result=ETIMEDOUT;uint32_t token=0;
    if(root_ready())result=xigua27_runtime_phase_begin("gpu",60000,&token);
    if(result)goto done;
    if(PE_parse_boot_argn("xigua27-ephemeral-keystore",&ephemeral,sizeof ephemeral) && ephemeral==1) {
        result=xigua27_keystore_start();
        if(result)goto done;
        result=xigua27_runtime_phase_heartbeat(token);
        if(result)goto done;
    }
    result=xigua27_coprocessor_begin(1);
    if(result){(void)xigua27_runtime_phase_end(token);goto done;}
    xigua27_gpu_startup_stage=2;
    IOLog("XIGUA27 GPU: authenticated APFS ready; exclusive SCM startup owner entered\n");
    result=xigua_upstream_gpu_start();
    if(!result){
        /* Publication may precede the end of init; upstream then monitors forever. */
        clock_interval_to_deadline(5,NSEC_PER_SEC,&deadline);
        while(!__atomic_load_n(&gpu_init_complete,__ATOMIC_ACQUIRE) && mach_absolute_time()<deadline)IOSleep(5);
        if(!__atomic_load_n(&gpu_init_complete,__ATOMIC_ACQUIRE) || !native_adreno_published_service())result=EIO;
    }
    if(!result){
        /* Init operations ended; steady GPU VM/BO ownership stays in the real
         * registered service. Hand off the metadata slot before releasing the
         * serial firmware/SCM window. */
        result=xigua27_runtime_phase_heartbeat(token);
        if(!result)result=xigua_gpu_zap_metadata_handoff();
        if(!result)result=xigua27_coprocessor_end(1);
        if(!result)result=xigua27_runtime_phase_end(token);
    }
    /* Failure keeps the SCM owner and phase; no retry or uncertain DMA free. */
    if(result)IOLog("XIGUA27 GPU: startup error=0x%x; owner/resources retained to reset\n",unsigned(result));
done:
    if(!result)display_start();
    if(!result)xigua27_cpufreq_start();
    if(!result)(void)xigua27_rear_camera_publish();
    xigua27_gpu_startup_result=result;xigua27_gpu_startup_stage=result?0xdead:3;
    IOLog("XIGUA27 GPU: startup finished stage=%u result=0x%x init=%u\n",xigua27_gpu_startup_stage,unsigned(result),gpu_init_complete);
    thread_terminate(current_thread());thread_block(THREAD_CONTINUE_NULL);
}
extern "C" void xigua27_gpu_start_async(void)
{
    static uint32_t started;unsigned enabled=0;
    if(!PE_parse_boot_argn("xigua27-gpu-start",&enabled,sizeof enabled) || enabled!=1)return;
    uint32_t zero=0;if(!__atomic_compare_exchange_n(&started,&zero,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return;
    thread_t thread=THREAD_NULL;kern_return_t result=kernel_thread_start(worker,nullptr,&thread);
    if(result){xigua27_gpu_startup_result=result;xigua27_gpu_startup_stage=0xdead;return;}
    thread_deallocate(thread);
}
