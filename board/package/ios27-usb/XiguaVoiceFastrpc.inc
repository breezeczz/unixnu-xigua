/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "XiguaFastrpcChannel.h"
extern "C" volatile int32_t native_adsp_stats[16];
extern "C" char native_adsp_text[96];
static ShengAdspChannel *voiceFastRpcChannel;
static XiguaFastrpcChannelState voiceFastRpc;
static void voiceFastRpcState(void *,int ready)
{
    xigua_fastrpc_channel_state(voiceFastRpc,ready!=0);
}
static void voiceFastRpcReceive(void *,const uint8_t *data,uint32_t bytes)
{
    xigua_fastrpc_channel_receive(voiceFastRpc,data,bytes);
    if(__atomic_load_n(&voiceRpcEnabled,__ATOMIC_ACQUIRE))voiceRpcReceive(data,bytes);
}
static bool voicePrepareFastRpc()
{
    if(__atomic_exchange_n(&voiceFastRpc.requested,1u,__ATOMIC_ACQ_REL))return voiceFastRpcChannel!=nullptr;
    static const ShengAdspClient client={voiceFastRpcState,voiceFastRpcReceive};
    // Captured ADSP endpoint;8 intents fit the retained native transport's24 limit.
    // CPU-owned GLINK storage only. No invoke, context, page-list or heap donation.
    voiceFastRpcChannel=sheng_adsp_channel("fastrpcglink-apps-dsp",100,8,1,&client,nullptr);
    __atomic_store_n(&voiceFastRpc.registered,voiceFastRpcChannel?1u:0u,__ATOMIC_RELEASE);
    printf("XIGUA voice FastRPC: operation=register success=%u intents=8 bytes=100 rpc_sent=0\n",voiceFastRpcChannel!=nullptr);
    return voiceFastRpcChannel!=nullptr;
}
// Cold control path; ordinary PCM submission/consumption retain O2.
#if defined(__clang__)
__attribute__((minsize,noinline))
#endif
static void voiceFastRpcSnapshot(const char *phase)
{
    DTEntry chosen;const void *raw=nullptr;unsigned bytes=0;
    if(SecureDTLookupEntry(nullptr,"/chosen",&chosen)!=kSuccess||
       SecureDTGetProperty(chosen,"xigua-inline-fua-nonce",&raw,&bytes)!=kSuccess||!raw||bytes!=32){
        printf("XIGUA voice FastRPC: operation=snapshot phase=%s error=nonce\n",phase);return;
    }
    const char hex[]="0123456789abcdef";char nonce[65],text[193];
    const auto *nonce_bytes=static_cast<const uint8_t *>(raw);
    for(unsigned i=0;i<32;++i){nonce[2*i]=hex[nonce_bytes[i]>>4];nonce[2*i+1]=hex[nonce_bytes[i]&15];}
    nonce[64]=0;
    unsigned length=0;
    for(;length<96;++length){const unsigned byte=static_cast<unsigned char>(native_adsp_text[length]);
        if(!byte)break;text[2*length]=hex[byte>>4];text[2*length+1]=hex[byte&15];}
    text[2*length]=0;
    char line[768];
    const int written=snprintf(line,sizeof line,"XIGUA voice FastRPC: operation=snapshot phase=%s nonce=%s requested=%u registered=%u ready=%u disconnected=%u messages=%u maximum_bytes=%u bad_bytes=%u adsp_state=%d links=%x unknown=%u text_bytes=%u text_hex=%s rpc_queued=%u\n",
        phase,nonce,__atomic_load_n(&voiceFastRpc.requested,__ATOMIC_ACQUIRE),
        __atomic_load_n(&voiceFastRpc.registered,__ATOMIC_ACQUIRE),
        __atomic_load_n(&voiceFastRpc.ready,__ATOMIC_ACQUIRE),
        __atomic_load_n(&voiceFastRpc.disconnected,__ATOMIC_ACQUIRE),
        __atomic_load_n(&voiceFastRpc.messages,__ATOMIC_RELAXED),
        __atomic_load_n(&voiceFastRpc.maximum_bytes,__ATOMIC_RELAXED),
        __atomic_load_n(&voiceFastRpc.bad_bytes,__ATOMIC_RELAXED),
        native_adsp_stats[0],unsigned(native_adsp_stats[11]),unsigned(native_adsp_stats[12]),length,text,voiceRpcQueued);
    if(written>0&&unsigned(written)<sizeof line)vermeer_debug_append(line,written);
}
static void voiceWaitFastRpc()
{
    const uint64_t end=ms()+1000;
    while(voiceFastRpcChannel&&!__atomic_load_n(&voiceFastRpc.ready,__ATOMIC_ACQUIRE)&&
          !__atomic_load_n(&voiceFastRpc.disconnected,__ATOMIC_ACQUIRE)&&ms()<end&&!shuttingDown()){
        if(!progress())break;
        IOSleep(5);
    }
    voiceFastRpcSnapshot("before_load");
}
