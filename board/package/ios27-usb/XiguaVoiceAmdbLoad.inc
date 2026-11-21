/* SPDX-License-Identifier: BSD-2-Clause-Patent */
static const uint32_t voiceAmdbLoadModules[]={0x07001015,0x1700b911,0x11000000};
static uint64_t voiceAmdbReferences[3];
static bool voiceAmdbReferencesUncertain;

static bool voiceAmdbReferencesHeld()
{
    return voiceAmdbReferencesUncertain||voiceAmdbReferences[0]||voiceAmdbReferences[1]||voiceAmdbReferences[2];
}

static bool voiceReleaseSpeakerModules()
{
    if(voiceAmdbReferencesUncertain)return false;
    for(unsigned at=3;at;--at){
        const unsigned index=at-1;
        if(!voiceAmdbReferences[index])continue;
        uint8_t packet[GPR_MAX_PACKET];
        const bool ok=command(packet,xigua_amdb_load_packet(packet,sizeof(packet),kPort,
            ++token,voiceAmdbLoadModules[index],voiceAmdbReferences[index]));
        printf("XIGUA voice AMDB: operation=unload mid=%x status=%d success=%u\n",
               voiceAmdbLoadModules[index],xigua_audio_pcm_stats[1],ok);
        if(!ok){voiceAmdbReferencesUncertain=true;return false;}
        voiceAmdbReferences[index]=0;
    }
    return true;
}

static bool voiceAcquireSpeakerModules(bool &speaker_ready)
{
    speaker_ready=false;
    if(voiceAmdbReferencesUncertain||voiceAmdbReferences[0]||voiceAmdbReferences[1]||voiceAmdbReferences[2])return false;
    bool loaded[3]={};
    for(unsigned index=0;index<3;++index){
        uint8_t packet[GPR_MAX_PACKET];
        voiceAmdbLoadResult={};voiceAmdbLoadMalformed=false;
        voiceAmdbLoadMid=voiceAmdbLoadModules[index];voiceAmdbLoadToken=++token;
        voiceAmdbLoadPending=true;
        // A sent/partially sent command can own a DSP reference until its reply.
        voiceAmdbReferencesUncertain=true;
        if(!send(packet,xigua_amdb_load_packet(packet,sizeof(packet),kPort,
                voiceAmdbLoadToken,voiceAmdbLoadMid))){voiceAmdbLoadPending=false;return false;}
        const uint64_t end=ms()+2000;
        while(voiceAmdbLoadPending&&ms()<end&&!shuttingDown()){
            ArAnswer unused;answer(unused,50);
            if(!progress()){voiceAmdbLoadPending=false;return false;}
        }
        const bool replied=!voiceAmdbLoadPending&&!voiceAmdbLoadMalformed&&voiceAmdbLoadResult.valid;
        voiceAmdbLoadPending=false;
        printf("XIGUA voice AMDB: operation=load mid=%x replied=%u error=%u reference=%u\n",
               voiceAmdbLoadMid,replied,voiceAmdbLoadResult.error,voiceAmdbLoadResult.reference!=0);
        if(!replied)return false;
        voiceAmdbReferencesUncertain=false;
        voiceAmdbReferences[index]=voiceAmdbLoadResult.reference;
        loaded[index]=!voiceAmdbLoadResult.error&&voiceAmdbLoadResult.reference;
    }
    speaker_ready=loaded[0]&&loaded[1]&&loaded[2];
    printf("XIGUA voice AMDB: operation=load_complete control_ready=%u speaker_ready=%u original_graph_only=1\n",
           loaded[0],speaker_ready);
    return true;
}
