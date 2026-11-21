/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "XiguaVoiceGraphCommand.h"
#include "XiguaVoiceGraphInputs.inc"
#include "XiguaVoiceSpeakerAmdb.inc"

static bool voiceProbeUncertain;
static uint32_t voiceModemState;

constexpr uint32_t kVoiceVsidSub1 = 0x11c05000u; // VOICEMMODE1 (physical slot 1 / sub 0)
constexpr uint32_t kVoiceVsidSub2 = 0x11dc5000u; // VOICEMMODE2 (physical slot 2 / sub 1)

static uint32_t voiceSelectedVsid(const XiguaVoiceCall *selected)
{
    return (selected && selected->sub == 0) ? kVoiceVsidSub1 : kVoiceVsidSub2;
}

static unsigned voiceGraphProbeMode()
{
    DTEntry chosen;
    const void *value = nullptr;
    unsigned length = 0;
    uint32_t enabled = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua-voice-graph-probe", &value, &length) != kSuccess ||
        !value || length != sizeof(enabled)) return false;
    memcpy(&enabled, value, sizeof(enabled));
    return enabled;
}

static bool voiceBlobWrite(const VoiceBlob &blob)
{
    if (!blob.data || !blob.bytes || blob.offset > buffer.bytes ||
        blob.bytes > buffer.bytes - blob.offset || (blob.offset & 7) ||
        ((blob.bytes + 7u) & ~7u) > buffer.bytes - blob.offset) return false;
    for (unsigned index = 0; index < blob.bytes; index += 8) {
        const unsigned remaining = blob.bytes - index;
        const unsigned count = remaining < 8 ? remaining : 8;
        uint64_t value = 0;
        memcpy(&value, blob.data + index, count);
        if (!dmaWord(blob.offset + index, value, true)) return false;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}

static bool voiceGraphCommand(const char *route, const char *operation,
                               uint32_t opcode, const VoiceBlob &blob, bool populate)
{
    if (populate && !voiceBlobWrite(blob)) return false;
    uint8_t packet[GPR_MAX_PACKET];
    const unsigned bytes = xigua_voice_oob(packet, sizeof(packet), kPort, ++token, opcode,
                                           dspAddress + blob.offset, handle, blob.bytes);
    const bool success = command(packet, bytes);
    printf("XIGUA voice graph: route=%s operation=%s opcode=%x status=%d success=%u\n",
           route, operation, opcode, xigua_audio_pcm_stats[1], success);
    return success;
}

static bool voiceEndpointConfiguration(uint8_t *packet, uint32_t bytes,
                                       uint32_t expected, uint32_t original_instance,
                                       uint32_t interface_parameter)
{
    GprPacket parsed = {};
    if (gpr_decode(packet, bytes, &parsed) != GprOk || parsed.opcode != AR_OP_SET_CFG ||
        parsed.dst_port != AR_APM_IID || parsed.payload_bytes < 16) return false;
    uint32_t header[4];
    memcpy(header, parsed.payload, sizeof(header));
    if (header[0] || header[1] || header[2] || header[3] != parsed.payload_bytes - 16)
        return false;
    uint8_t selected[GPR_MAX_PACKET] = {};
    unsigned selected_bytes = 0;
    unsigned at = parsed.header_bytes + 16;
    while (at < bytes) {
        if (bytes - at < 16) return false;
        uint32_t module, parameter, length, error;
        memcpy(&module, packet + at, sizeof(module));
        memcpy(&parameter, packet + at + 4, sizeof(parameter));
        memcpy(&length, packet + at + 8, sizeof(length));
        memcpy(&error, packet + at + 12, sizeof(error));
        if (module != expected || error || length > bytes - at - 16) return false;
        const unsigned padded = (length + 7u) & ~7u;
        if (padded > bytes - at - 16) return false;
        if (parameter == interface_parameter) {
            if (selected_bytes || padded > sizeof(selected) - 32) return false;
            selected_bytes = 16 + padded;
            memcpy(selected + 12, &selected_bytes, sizeof(selected_bytes));
            memcpy(selected + 16, packet + at, selected_bytes);
            memcpy(selected + 16, &original_instance, sizeof(original_instance));
        }
        at += 16 + padded;
    }
    if (at != bytes || !selected_bytes) return false;
    return command(packet, gpr_encode(packet, GPR_MAX_PACKET, &parsed,
                                      selected, 16 + selected_bytes));
}

__attribute__((minsize)) static bool voiceHandsetCall(const VoiceRoute &route, const XiguaVoiceCall *selected = nullptr)
{
    uint8_t packet[GPR_MAX_PACKET];
    if (configureOutputRoute(XIGUA_IOA2_ROUTE_RECEIVER) || !microphoneAcquire()) return false;
    const ArFormat receiver_format = {48000, 24, 2};
    const ArFormat microphone_format = {48000, 16, 1};
    uint32_t receiver_line = 1;
    DTEntry chosen;
    const void *selected_line = nullptr;
    unsigned selected_bytes = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess &&
        SecureDTGetProperty(chosen, "xigua27-audio-i2s-data", &selected_line, &selected_bytes) == kSuccess) {
        if (!selected_line || selected_bytes != sizeof(receiver_line)) return false;
        memcpy(&receiver_line, selected_line, sizeof(receiver_line));
    }
    if (receiver_line > 1) return false;
    unsigned bytes = ar_config_speaker_device_line(packet, sizeof(packet), kPort, ++token,
                                                  &receiver_format, receiver_line);
    if (!voiceEndpointConfiguration(packet, bytes, AR_IID_SPEAKER_I2S, 0x4023, 0x08001019)) return false;
    bytes = ar_config_mic_device(packet, sizeof(packet), kPort, ++token, &microphone_format, 1);
    if (!voiceEndpointConfiguration(packet, bytes, AR_IID_MIC_DMA, 0x43af, 0x08001063)) return false;
    const uint32_t active_vsid = voiceSelectedVsid(selected);
    const uint32_t channels[] = {4, 0x08001310, 8, 0, active_vsid, 1};
    const VoiceBlob channel_info = {reinterpret_cast<const uint8_t *>(channels), sizeof(channels), route.open.offset};
    if (!voiceGraphCommand(route.name, "tx_channels", AR_OP_SET_CFG, channel_info, true)) return false;
    const uint32_t mfc[] = {
        0x41dd, 0x08001024, 12, 0, 48000, (2u << 16) | 24u, (2u << 16) | 1u, 0,
        0x465b, 0x08001024, 12, 0, 48000, (2u << 16) | 24u, (2u << 16) | 1u, 0,
    };
    const VoiceBlob output_format = {reinterpret_cast<const uint8_t *>(mfc), sizeof(mfc), route.open.offset};
    if (!voiceGraphCommand(route.name, "rx_mfc", AR_OP_SET_CFG, output_format, true)) return false;
    const uint32_t keys[] = {4, 0x0800116b, 32, 0, active_vsid, 3,
                             0x08001166, 3, 0x080011b6, 0, 0x08001167, 0};
    const VoiceBlob calibration = {reinterpret_cast<const uint8_t *>(keys), sizeof(keys), route.open.offset};
    if (!voiceGraphCommand(route.name, "cal_keys", AR_OP_SET_CFG, calibration, true)) return false;
    printf("XIGUA voice handset: operation=interfaces receiver=4023 microphone=43af i2s_line=%u\n", receiver_line);
    printf("XIGUA voice handset: operation=ready vsid=%08x sub=%u\n", active_vsid, selected ? selected->sub : 1u);
    xigua_audio_pcm_stats[0] = 81;
    bool active = false;
    bool media_started = false;
    bool tx_started = false;
    bool ended = false;
    while (!shuttingDown() && !__atomic_load_n(&serviceStop, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&disconnected, __ATOMIC_ACQUIRE)) {
        ArAnswer unused;
        answer(unused, 50);
#if XIGUA_AUDIO_SERVICE
        xigua_ioa2_audio_tick();
#endif
        if (!progress()) return false;
        XiguaVoiceCall current = {};
        const int present = selected ? xigua_voice_call_read(voiceCalls, *selected, &current) : 1;
        if (present < 0) continue;
        const bool found = present != 0;
        const unsigned state = selected ? current.state :
            __atomic_load_n(&voiceModemState, __ATOMIC_ACQUIRE);
        if (selected && (!found || xigua_voice_terminal(state))) {
            ended = found && xigua_voice_terminal(state);
            break;
        }
        const bool start = selected ? xigua_voice_media_needed(current) :
            (state == 1 || state == 2 || state == 3 || state == 5);
        if (!active && start) {
            if (!voiceGraphCommand(route.name, "prepare_rx", AR_OP_GRAPH_PREPARE, route.rx_subgraphs, true) ||
                !voiceGraphCommand(route.name, "start_rx", AR_OP_GRAPH_START, route.rx_subgraphs, true) ||
                !voiceGraphCommand(route.name, "prepare_tx", AR_OP_GRAPH_PREPARE, route.tx_subgraphs, true)) return false;
            tx_started = voiceGraphCommand(route.name, "start_tx", AR_OP_GRAPH_START, route.tx_subgraphs, true);
            if (!tx_started && xigua_audio_pcm_stats[1] <= 0) return false;
            active = true;
            if (selected && (!xigua_voice_call_current(voiceCalls, *selected, &current) ||
                             !xigua_voice_media_needed(current))) continue;
        }
        if (active && !media_started && start) {
            if ((tx_started && xigua27_mic_hardware_unmute()) || xigua_audio_amp_start()) return false;
            media_started = true;
            const unsigned media_state = selected ? current.state : state;
            if (tx_started)
                printf("XIGUA voice handset: operation=started modem_state=%u\n", media_state);
            else
                printf("XIGUA voice handset: operation=rx_only modem_state=%u tx_started=0\n", media_state);
        }
        if (active && (state == 8 || state == 9)) {
            ended = true;
            break;
        }
    }
    xigua_audio_amp_stop();
    if (xigua27_mic_hardware_set_muted(1)) return false;
    if (active && (!voiceGraphCommand(route.name, "stop_rx", AR_OP_GRAPH_STOP, route.rx_subgraphs, true) ||
                   !voiceGraphCommand(route.name, "stop_tx", AR_OP_GRAPH_STOP, route.tx_subgraphs, true))) return false;
    if (selectedMode >= 7 && !shuttingDown() &&
        !__atomic_load_n(&serviceStop, __ATOMIC_ACQUIRE)) {
        if (!microphoneRetainForPcm()) return false;
    } else if (!microphoneRelease()) return false;
    printf("XIGUA voice handset: operation=stopped call_ended=%u\n", ended);
    return true;
}

static bool voiceGraphProbe(unsigned mode, const XiguaVoiceCall *selected = nullptr)
{
    if(mode<1||mode>9||mode==6)return false;
    if (handle || speakerOpen || streamOpen || inFlight || buffer.bytes != 65536) return false;
    if(mode==9){
        voiceFastRpcSnapshot("before_rpc");
        const bool complete=voiceRootRpcProbe();
        voiceFastRpcSnapshot("after_rpc");
        if(!complete)return false;
    }
    if(mode==7||mode==8||mode==9){
        if(!voiceRegisterSpeakerModules()){
            voiceAmdbReferencesUncertain=true;
            return false;
        }
        if(mode==8||mode==9)voiceWaitFastRpc();
        bool loaded=false;
        const bool acquired=voiceAcquireSpeakerModules(loaded);
        if(mode==8||mode==9)voiceFastRpcSnapshot("after_load");
        if(!acquired)return false;
        if(!loaded)return voiceReleaseSpeakerModules();
    }
    voiceProbeUncertain = true;
    if (mode == 5 && !voiceRegisterSpeakerModules()) return false;
    uint8_t packet[GPR_MAX_PACKET];
    if (!command(packet, ar_map(packet, sizeof(packet), kPort, ++token, dspAddress, buffer.bytes)))
        return false;
    printf("XIGUA voice graph: operation=map bytes=%u success=1\n", buffer.bytes);
    const uint32_t active_vsid = voiceSelectedVsid(selected);
    for (const auto &route : voiceRoutes) {
        if ((mode == 4 || mode == 5 || mode == 7 || mode == 8 || mode == 9) ? strcmp(route.name, "speaker") :
            (mode >= 2 && strcmp(route.name, "handset"))) continue;
        if (!voiceGraphCommand(route.name, "open_rx", AR_OP_GRAPH_OPEN, route.rx_open, true) ||
            !voiceGraphCommand(route.name, "open_tx", AR_OP_GRAPH_OPEN, route.tx_open, true))
            return false;
        // Select VoiceMMode1 (0x11c05000) for SIM 1 (sub 0) or VoiceMMode2 (0x11dc5000) for SIM 2 (sub 1).
        const uint32_t vsid[] = {4, 0x080011bc, 4, 0, active_vsid, 0};
        const VoiceBlob identity = {reinterpret_cast<const uint8_t *>(vsid), sizeof(vsid), route.open.offset};
        if (!voiceGraphCommand(route.name, "vsid", AR_OP_SET_CFG, identity, true))
            return false;
        for (unsigned i = 0; i < route.persistent_count; ++i)
            if (!voiceGraphCommand(route.name, "register", 0x01001008, route.persistent[i], true))
                return false;
        for (unsigned i = 0; i < route.configuration_count; ++i)
            if (!voiceGraphCommand(route.name, "configure", AR_OP_SET_CFG, route.configuration[i], true))
                return false;
        if ((mode == 2 || mode == 3) && !voiceHandsetCall(route, selected)) return false;
        for (unsigned i = 0; i < route.persistent_count; ++i)
            if (!voiceGraphCommand(route.name, "deregister", 0x01001009, route.persistent[i], false))
                return false;
        if (!voiceGraphCommand(route.name, "close_rx", AR_OP_GRAPH_CLOSE, route.rx_subgraphs, true) ||
            !voiceGraphCommand(route.name, "close_tx", AR_OP_GRAPH_CLOSE, route.tx_subgraphs, true))
            return false;
    }
    if (!command(packet, ar_unmap(packet, sizeof(packet), kPort, ++token, handle)))
        return false;
    handle = 0;
    voiceProbeUncertain = false;
    if((mode==7||mode==8||mode==9)&&!voiceReleaseSpeakerModules())return false;
    printf("XIGUA voice graph: operation=complete routes=%u unmap=1 retained=0\n", mode >= 2 ? 1 : 2);
    return true;
}
