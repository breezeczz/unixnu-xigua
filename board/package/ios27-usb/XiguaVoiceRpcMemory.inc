/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "XiguaFastrpcMemory.h"
#include "XiguaFastrpcWire.h"
static Window voiceRpcBuffer;
static UfsSmmuPlan voiceRpcPlans[3];
static bool voiceRpcEnabled,voiceRpcMemoryReady,voiceRpcUncertain,voiceRpcProcessHeld;
static uint32_t voiceRpcSession,voiceRpcStreams,voiceRpcQueued;
static uint64_t voiceRpcDspAddress;
static unsigned voiceGraphProbeMode();
static bool voiceRpcWaitTransport();
static void voiceRpcReceive(const uint8_t *,uint32_t);
static bool voiceRootRpcProbe();
static bool voiceRpcWord(uint32_t offset,uint64_t &value,bool write)
{
    if(mmioFault||(offset&7)||voiceRpcBuffer.bytes<8||offset>voiceRpcBuffer.bytes-8||
       fuxi_gpu_access(voiceRpcBuffer.va+offset,&value,write?1:0,1)){
        if(!mmioFault)xigua_audio_pcm_fault=voiceRpcBuffer.pa+offset;
        mmioFault=true;return false;
    }
    return true;
}
static bool voiceRpcPrepareMemory(DTEntry chosen,const uint64_t (&audio)[2],
                                  const uint64_t (&modem)[2],const uint64_t (&gpu)[2])
{
    uint64_t rpc[2]={};
    if(!lowRange(chosen,"darwinboot-fastrpc-dma32-buffer",rpc)||
       !xigua_fastrpc_memory({rpc[0],rpc[1]},{audio[0],audio[1]},
                             {modem[0],modem[1]},{gpu[0],gpu[1]})||
       !map(voiceRpcBuffer,rpc[0],uint32_t(rpc[1])))return false;
    for(uint32_t at=0;at<voiceRpcBuffer.bytes;at+=8){uint64_t value=0;if(!voiceRpcWord(at,value,true))return false;}
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t first=1,last=1;
    if(!voiceRpcWord(0,first,false)||!voiceRpcWord(voiceRpcBuffer.bytes-8,last,false)||first||last)return false;
    printf("XIGUA voice RPC memory: operation=reserved bytes=%u alignment=16384 disjoint=1 zero_words=%u edge_readback=1\n",
           voiceRpcBuffer.bytes,voiceRpcBuffer.bytes/8);
    return true;
}
// Cold control path; ordinary PCM submission/consumption retain O2.
#if defined(__clang__)
__attribute__((minsize,noinline))
#endif
static bool voiceRpcConfigureSmmu(bool &changed)
{
    // These captured ADSP RPC sessions are distinct from APM SID1. Inspect all
    // streams before changing a namespace; never take an active translated SID.
    for(unsigned session=3;session<=7&&!voiceRpcSession;++session){
        const uint16_t streams[]={uint16_t(0x1000+session),uint16_t(0x1080+session),uint16_t(0x1060+session)};
        bool available=true;
        for(auto stream:streams){
            const auto plan=planUfsSmmu(stream,voiceRpcBuffer.pa,voiceRpcBuffer.bytes,readSmmu);
            if(mmioFault)return false;
            if(plan.error||plan.reuse||!plan.bank||!plan.slot)available=false;
        }
        if(available)voiceRpcSession=session;
    }
    if(!voiceRpcSession)return false;
    uint32_t saved[3][5];
    for(unsigned i=0;i<3;++i){
        const auto &p=plans[i];const unsigned cb=(p.pages+p.bank)*4096;
        saved[i][0]=readSmmu(0x800+4*p.slot);saved[i][1]=readSmmu(0xc00+4*p.slot);
        saved[i][2]=readSmmu(cb);saved[i][3]=readSmmu(0x1000+4*p.bank);saved[i][4]=readSmmu(0x1800+4*p.bank);
    }
    const uint16_t streams[]={uint16_t(0x1000+voiceRpcSession),uint16_t(0x1080+voiceRpcSession),uint16_t(0x1060+voiceRpcSession)};
    for(unsigned i=0;i<3;++i){
        auto &p=voiceRpcPlans[i];
        if(!i){
            p=planUfsSmmu(streams[i],voiceRpcBuffer.pa,voiceRpcBuffer.bytes,readSmmu);
            if(mmioFault||p.error||p.reuse||!p.bank||!p.slot)return false;
            changed=true;
            if(configureUfsSmmu(p,streams[i],readSmmu,writeSmmu)||mmioFault)return false;
        }else{
            // The captured RPC iommus are one domain. Add only the exact
            // remaining aliases to this freshly owned bank; never relax the
            // generic planner's prohibition on unrelated bank sharing.
            p=voiceRpcPlans[0];p.slot=0xffffffffu;p.reuse=false;
            unsigned groups=readSmmu(0x20)&255;if(groups>128)groups=128;
            for(unsigned slot=0;slot<groups;++slot){
                const uint32_t smr=readSmmu(0x800+4*slot);
                if(!(smr&0x80000000u)){if(slot)p.slot=slot;continue;}
                const uint32_t s2cr=readSmmu(0xc00+4*slot),mask=(smr>>16)&0x7fff;
                if(((smr^streams[i])&0xffff&~mask)==0)return false;
                if(((s2cr>>16)&3)==0&&(s2cr&255)==p.bank){
                    bool ours=false;
                    for(unsigned prior=0;prior<i;++prior)
                        if(smr==(0x80000000u|streams[prior])&&slot==voiceRpcPlans[prior].slot)ours=true;
                    if(!ours)return false;
                }
            }
            const unsigned cb=(p.pages+p.bank)*4096;
            if(mmioFault||p.slot==0xffffffffu||readSmmu(cb)!=0||
               readSmmu(0x1000+4*p.bank)!=0x10000||readSmmu(0x1800+4*p.bank)!=1)return false;
            changed=true;writeSmmu(0xc00+4*p.slot,p.bank);
            if(mmioFault||readSmmu(0xc00+4*p.slot)!=p.bank)return false;
            writeSmmu(0x800+4*p.slot,0x80000000u|streams[i]);
            if(mmioFault||readSmmu(0x800+4*p.slot)!=(0x80000000u|streams[i]))return false;
        }
        voiceRpcStreams|=1u<<i;
    }
    for(unsigned i=0;i<3;++i){
        const auto &p=plans[i];const unsigned cb=(p.pages+p.bank)*4096;
        if(readSmmu(0x800+4*p.slot)!=saved[i][0]||readSmmu(0xc00+4*p.slot)!=saved[i][1]||
           readSmmu(cb)!=saved[i][2]||readSmmu(0x1000+4*p.bank)!=saved[i][3]||
           readSmmu(0x1800+4*p.bank)!=saved[i][4])return false;
    }
    voiceRpcDspAddress=voiceRpcBuffer.pa|(uint64_t(voiceRpcSession)<<32);
    printf("XIGUA voice RPC memory: operation=streams session=%u mask=%u single_owned_bank=1 apm_unchanged=1\n",voiceRpcSession,voiceRpcStreams);
    return voiceRpcStreams==7&&!mmioFault;
}
