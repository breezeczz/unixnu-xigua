/* SPDX-License-Identifier: BSD-2-Clause-Patent */
static bool voiceQuerySpeakerModules(bool &speaker_ready)
{
    speaker_ready=false;
    const uint32_t modules[]={0x07001015,0x1700b911,0x11000000};
    bool ready=true;
    for (unsigned index=0;index<3;++index) {
        uint8_t packet[GPR_MAX_PACKET];
        voiceAmdbVersion={};voiceAmdbMalformed=false;
        voiceAmdbMid=modules[index];voiceAmdbToken=++token;
        voiceAmdbPending=true;
        if (!send(packet,xigua_amdb_query(packet,sizeof(packet),kPort,voiceAmdbToken,voiceAmdbMid))) {
            voiceAmdbPending=false;return false;
        }
        const uint64_t end=ms()+2000;
        while (voiceAmdbPending && ms()<end && !shuttingDown()) {
            ArAnswer unused;
            answer(unused,50);
            if (!progress()) {voiceAmdbPending=false;return false;}
        }
        const bool replied=!voiceAmdbPending && !voiceAmdbMalformed && voiceAmdbVersion.valid;
        voiceAmdbPending=false;
        printf("XIGUA voice AMDB: operation=version mid=%x replied=%u status=%u valid=%u error=%u present=%u major=%u minor=%u\n",
               voiceAmdbMid,replied,voiceAmdbVersion.status,voiceAmdbVersion.version,
               voiceAmdbVersion.error,voiceAmdbVersion.present,voiceAmdbVersion.major,voiceAmdbVersion.minor);
        if (!replied) return false;
        const bool loaded=voiceAmdbVersion.version && !voiceAmdbVersion.error && voiceAmdbVersion.present==1;
        if (index) ready=ready && loaded;
    }
    speaker_ready=ready;
    printf("XIGUA voice AMDB: operation=version_complete speaker_ready=%u original_graph_only=1\n",ready);
    return true;
}
