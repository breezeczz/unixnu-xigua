/* SPDX-License-Identifier: BSD-2-Clause-Patent */
static bool closeOrdinaryGraphs()
{
    xigua_audio_amp_stop();
    if (graphTouched || outputRunning || inputRunning || inputGraphTouched ||
        inFlight || captureAsked != captureRead) return false;
    if (streamOpen) {
        if (!graph(AR_OP_GRAPH_CLOSE, AR_SG_PLAY)) return false;
        streamOpen = false;
    }
    if (speakerOpen) {
        if (!graph(AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER)) return false;
        speakerOpen = false;
    }
    if (handle) {
        uint8_t packet[GPR_MAX_PACKET];
        if (!command(packet, ar_unmap(packet, sizeof(packet), kPort, ++token, handle))) return false;
        handle = 0;
    }
    // All ordinary DMA has drained and both graphs acknowledged close.
    captureAsked = captureRead = capturePosition = 0;
    memset(captureSlots, 0, sizeof(captureSlots));
    memset(slots, 0, sizeof(slots));
    return true;
}

static bool serveVoiceDemand()
{
    unsigned cycles = 0;
    while (!shuttingDown() && !__atomic_load_n(&serviceStop, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&disconnected, __ATOMIC_ACQUIRE)) {
        voiceHandoffRequested = false;
        const unsigned route = __atomic_load_n(&g_xigua_ioa2_state.wanted_route, __ATOMIC_ACQUIRE);
        if ((route != XIGUA_IOA2_ROUTE_SPEAKER && route != XIGUA_IOA2_ROUTE_RECEIVER) ||
            configureOutputRoute(route)) return false;
        __atomic_store_n(&g_xigua_ioa2_state.active_route, route, __ATOMIC_RELEASE);
        if (!openGraphs() || !captureMic(true)) {
            ordinaryGraphUncertain = true;
            return false;
        }
        if (!closeOrdinaryGraphs()) {
            ordinaryGraphUncertain = true;
            return false;
        }
        if (shuttingDown() || __atomic_load_n(&serviceStop, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&disconnected, __ATOMIC_ACQUIRE)) break;
        if (!voiceHandoffRequested) break;
        const auto selected = pendingVoiceCall;
        XiguaVoiceCall current = {};
        if (!xigua_voice_call_current(voiceCalls, selected, &current) ||
            !xigua_voice_media_needed(current)) continue;
        printf("XIGUA voice owner: operation=begin cycle=%u call=%u sub=%u epoch=%u direction=%u state=%u time_ms=%llu\n",
               cycles + 1, selected.id, selected.sub, selected.epoch, current.direction, current.state,
               static_cast<unsigned long long>(ms()));
        if (!voiceGraphProbe(3, &selected)) return false;
        ++cycles;
        printf("XIGUA voice owner: operation=complete cycle=%u call=%u sub=%u epoch=%u time_ms=%llu\n",
               cycles, selected.id, selected.sub, selected.epoch, static_cast<unsigned long long>(ms()));
    }
    withdrawService();
    printf("XIGUA voice owner: operation=quiesced cycles=%u\n", cycles);
    return true;
}
