/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Serial root-control checkpoint. It does not attach AudioPD, register a
// reverse listener or donate heap memory. The RPC reservation stays until reset.
#include "XiguaFastrpcQueue.h"
static XiguaFastrpcQueue voiceRpcInbox;
static bool voiceRpcPending;
static uint64_t voiceRpcGeneration;
alignas(8) static uint8_t voiceRpcStaging[XiguaFastrpcWire::Page];
static bool voiceRpcWaitTransport()
{
    const uint64_t end=ms()+1000;
    while(voiceFastRpcChannel&&!__atomic_load_n(&voiceFastRpc.ready,__ATOMIC_ACQUIRE)&&
          !__atomic_load_n(&voiceFastRpc.disconnected,__ATOMIC_ACQUIRE)&&ms()<end&&!shuttingDown()){
        if(!progress())return false;
        IOSleep(5);
    }
    return voiceFastRpcChannel&&__atomic_load_n(&voiceFastRpc.registered,__ATOMIC_ACQUIRE)&&
           __atomic_load_n(&voiceFastRpc.ready,__ATOMIC_ACQUIRE)&&
           !__atomic_load_n(&voiceFastRpc.disconnected,__ATOMIC_ACQUIRE)&&
           !__atomic_load_n(&voiceFastRpc.bad_bytes,__ATOMIC_ACQUIRE)&&
           !__atomic_load_n(&voiceFastRpc.messages,__ATOMIC_ACQUIRE);
}
static void voiceRpcReceive(const uint8_t *data,uint32_t bytes)
{
    // After a final response, late duplicates cannot acquire a new DMA reference.
    if(!__atomic_load_n(&voiceRpcPending,__ATOMIC_ACQUIRE))return;
    if(xigua_fastrpc_push(voiceRpcInbox,data,bytes)){
        // The retained logger uses a try-lock, never waits, and copies now.
        // No printf/formatting, allocation, DMA read or GPR lock on this thread.
        static const char marker[]="XIGUA voice RPC: operation=rx_enqueued\n";
        vermeer_debug_append(marker,sizeof marker-1);
    }
}
static bool voiceRpcPop(VoiceRpcMessage &message)
{
    return xigua_fastrpc_pop(voiceRpcInbox,message);
}
static bool voiceRpcCopy(bool write,uint32_t bytes)
{
    if(bytes>sizeof voiceRpcStaging||(bytes&7))return false;
    for(uint32_t offset=0;offset<bytes;offset+=8){
        uint64_t word=0;if(write)memcpy(&word,voiceRpcStaging+offset,8);
        if(!voiceRpcWord(offset,word,write))return false;
        if(write){
            uint64_t observed=0;
            if(!voiceRpcWord(offset,observed,false))return false;
            if(observed!=word){
                printf("XIGUA voice RPC: operation=write_mismatch offset=%u expected=%llx observed=%llx\n",offset,(unsigned long long)word,(unsigned long long)observed);
                return false;
            }
        }else memcpy(voiceRpcStaging+offset,&word,8);
    }
    __asm__ volatile("dsb sy" ::: "memory");return true;
}
// Cold control path; ordinary PCM submission/consumption retain O2.
#if defined(__clang__)
__attribute__((minsize,noinline))
#endif
static bool voiceRpcInvokeRoot(const char *action,uint8_t method,int32_t &status)
{
    using namespace XiguaFastrpcWire;
    if(!voiceRpcMemoryReady||voiceRpcUncertain||__atomic_load_n(&voiceRpcPending,__ATOMIC_ACQUIRE)||
       !voiceFastRpcChannel||!__atomic_load_n(&voiceFastRpc.ready,__ATOMIC_ACQUIRE)||
       __atomic_load_n(&voiceFastRpc.disconnected,__ATOMIC_ACQUIRE)||__atomic_load_n(&voiceRpcInbox.overflow,__ATOMIC_ACQUIRE))return false;
    const uint64_t ctx=context(++voiceRpcGeneration,0,0);
    const uint32_t client=1;
    const uint32_t message_pid=method==1?client:0; // OEM release uses KERNEL_MSG_WITH_NONZERO_PID.
    const Argument arguments[]={{reinterpret_cast<const uint8_t*>(&client),sizeof client}};
    Layout layout={};uint8_t message[40];
    if(!pack(voiceRpcStaging,sizeof voiceRpcStaging,voiceRpcBuffer.va,voiceRpcDspAddress,
             message_pid,1,ctx,1,scalars(method,1,0),arguments,1,layout,message))return false;
    voiceRpcUncertain=true;
    if(!voiceRpcCopy(true,layout.mapped_bytes))return false;
    printf("XIGUA voice RPC: operation=write_verified action=%s bytes=%u word_bits=64\n",action,layout.mapped_bytes);
    // Never reset tickets with the ADSP producer live. Retired contexts are
    // filtered below; listener support will use its own independently owned pool.
    __atomic_store_n(&voiceRpcPending,true,__ATOMIC_RELEASE);
    if(sheng_adsp_send(voiceFastRpcChannel,message,sizeof message)){
        __atomic_store_n(&voiceRpcPending,false,__ATOMIC_RELEASE);
        voiceRpcUncertain=false;return false;
    }
    ++voiceRpcQueued;
    printf("XIGUA voice RPC: operation=queue action=%s generation=%llu context=%llx session=%u pid=%u bytes=40 payload=%u\n",
           action,(unsigned long long)voiceRpcGeneration,(unsigned long long)ctx,voiceRpcSession,message_pid,layout.mapped_bytes);
    printf("XIGUA voice RPC: operation=wait action=%s spsc=1 dma=%llx\n",action,(unsigned long long)voiceRpcDspAddress);
    const uint64_t end=ms()+2000;
    bool waited=false;
    while(ms()<end&&!shuttingDown()){
        if(!progress()||__atomic_load_n(&voiceRpcInbox.overflow,__ATOMIC_ACQUIRE)||__atomic_load_n(&voiceFastRpc.disconnected,__ATOMIC_ACQUIRE))break;
        VoiceRpcMessage incoming={};
        if(!voiceRpcPop(incoming)){
            if(!waited){printf("XIGUA voice RPC: operation=empty action=%s\n",action);waited=true;}
            // Root qualification runs before any graph is opened. Preserve
            // unrelated GPR replies for their owner instead of consuming them
            // while waiting for a different channel's response.
            IOSleep(1);continue;
        }
        Result result={};const Reply kind=reply(incoming.data,incoming.bytes,ctx,result);
        printf("XIGUA voice RPC: operation=received action=%s bytes=%u kind=%u status=%d flags=%u\n",action,incoming.bytes,unsigned(kind),result.status,result.flags);
        if(kind==Reply::Foreign||kind==Reply::Signal)continue;
        if(kind==Reply::Early){
            printf("XIGUA voice RPC: operation=early action=%s generation=%llu flags=%u\n",
                   action,(unsigned long long)voiceRpcGeneration,result.flags);
            continue;
        }
        if(kind!=Reply::Final)break;
        printf("XIGUA voice RPC: operation=dma_read action=%s bytes=%u\n",action,layout.mapped_bytes);
        if(!voiceRpcCopy(false,layout.mapped_bytes))break;
        printf("XIGUA voice RPC: operation=dma_read_done action=%s\n",action);
        const bool metadata_same=metadata_intact(voiceRpcStaging,sizeof voiceRpcStaging,layout);
        // Like the OEM driver's cached lrpra, saved Layout owns all CPU output
        // positions. DSP-returned pointer values are never used as CPU pointers.
        status=result.status;
        __atomic_store_n(&voiceRpcPending,false,__ATOMIC_RELEASE);voiceRpcUncertain=false;
        printf("XIGUA voice RPC: operation=complete action=%s generation=%llu status=%d flags=%u saved_layout=1 metadata_unchanged=%u\n",
               action,(unsigned long long)voiceRpcGeneration,status,result.flags,metadata_same);
        return true;
    }
    __atomic_store_n(&voiceRpcPending,false,__ATOMIC_RELEASE);
    printf("XIGUA voice RPC: operation=retain action=%s generation=%llu uncertain=1 process=%u\n",
           action,(unsigned long long)voiceRpcGeneration,voiceRpcProcessHeld);
    return false;
}
static bool voiceRootRpcProbe()
{
    if(!voiceRpcEnabled||!voiceRpcMemoryReady||voiceRpcProcessHeld||voiceRpcUncertain)return false;
    int32_t status=-1;
    if(!voiceRpcInvokeRoot("attach",0,status)||status)return false;
    voiceRpcProcessHeld=true;
    if(!voiceRpcInvokeRoot("release",1,status)||status)return false;
    voiceRpcProcessHeld=false;
    printf("XIGUA voice RPC: operation=root_complete requests=%u process=0 uncertain=0 heap=0\n",voiceRpcQueued);
    return true;
}
