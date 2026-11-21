/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "XiguaVoiceSpeakerAmdbData.inc"
static bool voiceRegisterSpeakerModules()
{
    uint8_t packet[GPR_MAX_PACKET],payload[16+sizeof(voiceSpeakerAmdb)]={};
    static_assert(sizeof(payload)+24<=GPR_MAX_PACKET,"Bounded in-band AMDB registration");
    const uint32_t bytes=sizeof(voiceSpeakerAmdb);
    memcpy(payload+12,&bytes,4);
    memcpy(payload+16,voiceSpeakerAmdb,bytes);
    GprPacket request={};
    request.src_domain=GPR_DOMAIN_APPS;request.dst_domain=GPR_DOMAIN_ADSP;
    request.src_port=kPort;request.dst_port=3;request.token=++token;
    request.opcode=0x0100101e;
    const bool success=command(packet,gpr_encode(packet,sizeof(packet),&request,payload,sizeof(payload)));
    printf("XIGUA voice AMDB: operation=register domain=2 modules=2 bytes=%u status=%d success=%u retained_until_reset=1\n",
           bytes,xigua_audio_pcm_stats[1],success);
    return success;
}
