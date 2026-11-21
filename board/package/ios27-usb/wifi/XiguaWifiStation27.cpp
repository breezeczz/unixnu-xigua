// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/thread.h>
#include <net/if.h>
#include <net/kpi_interface.h>
#include <netinet/in.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include <sys/kpi_socket.h>
#include <sys/sockio.h>
#include <sys/uio.h>
#include "nw_abi.h"

extern "C" ifnet_t xigua27_wifi_net_start(const uint8_t mac[6]);

namespace {
struct TestRequest {
    uint32_t version;
    uint32_t ssidLength;
    uint8_t ssid[32];
    uint8_t pmk[32];
    uint8_t local[4];
    uint8_t peer[4];
    uint16_t port;
    uint8_t band;
    uint8_t prefix;
};
static_assert(sizeof(TestRequest) == 84);

TestRequest request;
uint8_t token[16];
bool configured;
bool interfaceRequested;
ifnet_t interface;

void wipe(void *data, size_t size)
{
    auto bytes = static_cast<volatile uint8_t *>(data);
    while (size--) *bytes++ = 0;
}

bool matchingBand(uint32_t mhz)
{
    return request.band == 2 ? mhz >= 2412 && mhz <= 2484
                             : mhz >= 5000 && mhz <= 5895;
}

uint32_t ipv4(const uint8_t bytes[4])
{
    uint32_t address;
    memcpy(&address, bytes, sizeof address);
    return address;
}

sockaddr_in address(uint32_t ip, uint16_t port = 0)
{
    sockaddr_in result = {};
    result.sin_len = sizeof result;
    result.sin_family = AF_INET;
    result.sin_addr.s_addr = ip;
    result.sin_port = htons(port);
    return result;
}

int assignAddress(socket_t socket)
{
    ifaliasreq alias = {};
    strlcpy(alias.ifra_name, "en0", sizeof alias.ifra_name);
    const uint32_t ip = ipv4(request.local);
    const uint32_t mask = htonl(0xffffffffu << (32 - request.prefix));
    const sockaddr_in local = address(ip);
    const sockaddr_in subnet = address(mask);
    const sockaddr_in broadcast = address(ip | ~mask);
    static_assert(sizeof local == sizeof alias.ifra_addr);
    memcpy(&alias.ifra_addr, &local, sizeof local);
    memcpy(&alias.ifra_mask, &subnet, sizeof subnet);
    memcpy(&alias.ifra_broadaddr, &broadcast, sizeof broadcast);
    return sock_ioctl(socket, SIOCAIFADDR, &alias);
}

bool selectBss(nw_bss_info &chosen)
{
    bool found = false;
    for (int i = 0, count = nw_wifi_bss_count(); i < count; ++i) {
        nw_bss_info candidate = {};
        if (nw_wifi_bss_get(i, &candidate) || !matchingBand(candidate.freq_mhz) ||
            candidate.ssid_len != request.ssidLength || candidate.age_ms > 45000 ||
            memcmp(candidate.ssid, request.ssid, request.ssidLength)) {
            continue;
        }
        if (!found || candidate.signal_dbm > chosen.signal_dbm) {
            chosen = candidate;
            found = true;
        }
    }
    return found;
}

bool waitForAssociation(nw_wifi_status &status)
{
    nw_bss_info target = {};
    bool found = false;
    for (unsigned second = 0; second < 65; ++second) {
        if (selectBss(target)) {
            found = true;
            break;
        }
        if (second && second % 12 == 0) nw_wifi_scan(request.ssid, request.ssidLength);
        IOSleep(1000);
    }
    if (!found) {
        printf("XIGUA27 WIFI: station target unavailable band=%u\n", request.band);
        wipe(request.pmk, sizeof request.pmk);
        return false;
    }
    char key[64];
    constexpr char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof request.pmk; ++i) {
        key[2 * i] = hex[request.pmk[i] >> 4];
        key[2 * i + 1] = hex[request.pmk[i] & 15];
    }
    const int queued = nw_wifi_connect(request.ssid, request.ssidLength, target.bssid, key, sizeof key);
    wipe(key, sizeof key);
    wipe(request.pmk, sizeof request.pmk);
    printf("XIGUA27 WIFI: join queued=%d band=%u target_mhz=%u\n",
           queued, request.band, target.freq_mhz);
    if (queued) return false;

    for (unsigned i = 0; i < 100; ++i) {
        nw_wifi_status_get(&status);
        if (status.state == NW_STA_UP && status.freq_mhz == target.freq_mhz &&
            !memcmp(status.bssid, target.bssid, sizeof target.bssid)) {
            return true;
        }
        IOSleep(300);
    }
    printf("XIGUA27 WIFI: join timeout band=%u state=%u result=%d mhz=%u\n",
           request.band, status.state, status.result, status.freq_mhz);
    return false;
}

bool exchange(socket_t socket, unsigned sequence, size_t length)
{
    uint8_t outgoing[1200] = {};
    uint8_t incoming[1200] = {};
    for (size_t i = 24; i < length; ++i) outgoing[i] = static_cast<uint8_t>(i ^ sequence);
    memcpy(outgoing, "W27Q", 4);
    memcpy(outgoing + 4, token, sizeof token);
    outgoing[20] = request.band;
    outgoing[21] = static_cast<uint8_t>(sequence);
    iovec outgoingIo = {outgoing, length};
    msghdr send = {};
    send.msg_iov = &outgoingIo;
    send.msg_iovlen = 1;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        size_t sent = 0;
        outgoing[3] = 'Q';
        int error = sock_send(socket, &send, MSG_DONTWAIT, &sent);
        if (error || sent != length) {
            printf("XIGUA27 WIFI: UDP send band=%u seq=%u error=%d bytes=%zu\n",
                   request.band, sequence, error, sent);
            IOSleep(500);
            continue;
        }
        outgoing[3] = 'R';
        for (unsigned wait = 0; wait < 50; ++wait) {
            iovec incomingIo = {incoming, sizeof incoming};
            msghdr receive = {};
            receive.msg_iov = &incomingIo;
            receive.msg_iovlen = 1;
            size_t received = 0;
            error = sock_receive(socket, &receive, MSG_DONTWAIT, &received);
            if (!error && received == length && !memcmp(incoming, outgoing, length)) {
                printf("XIGUA27 WIFI: UDP echo band=%u seq=%u tx=%zu rx=%zu\n",
                       request.band, sequence, sent, received);
                return true;
            }
            if (error && error != EWOULDBLOCK) break;
            IOSleep(100);
        }
    }
    return false;
}

void stationTest(void *, wait_result_t)
{
    nw_wifi_status status = {};
    if (!waitForAssociation(status)) return;
    printf("XIGUA27 WIFI: station up band=%u mhz=%u\n", request.band, status.freq_mhz);

    socket_t socket = nullptr;
    int error = sock_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, nullptr, &socket);
    if (!error) error = assignAddress(socket);
    const int index = static_cast<int>(ifnet_index(interface));
    if (!error) error = sock_setsockopt(socket, IPPROTO_IP, IP_BOUND_IF, &index, sizeof index);
    const sockaddr_in local = address(ipv4(request.local));
    const sockaddr_in peer = address(ipv4(request.peer), request.port);
    if (!error) error = sock_bind(socket, reinterpret_cast<const sockaddr *>(&local));
    if (!error) error = sock_connect(socket, reinterpret_cast<const sockaddr *>(&peer), 0);
    if (error) {
        printf("XIGUA27 WIFI: UDP setup band=%u error=%d\n", request.band, error);
        if (socket) sock_close(socket);
        return;
    }

    constexpr size_t sizes[] = {64, 512, 1200};
    unsigned complete = 0;
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
        if (exchange(socket, i + 1, sizes[i])) ++complete;
    }
    sock_close(socket);
    nw_wifi_status_get(&status);
    printf("XIGUA27 WIFI: station data band=%u mhz=%u link=%u round_trips=%u\n",
           request.band, status.freq_mhz, status.state, complete);
}
}

// Called at pre-root recovery startup before launchd can read IORegistry.
extern "C" void xigua27_wifi_capture_config()
{
    DTEntry chosen;
    const void *value = nullptr;
    unsigned size = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-wifi-station-test", &value, &size) != kSuccess ||
        !value) return;

    if (size == sizeof request) memcpy(&request, value, sizeof request);
    IORegistryEntry *entry = IORegistryEntry::fromPath("IODeviceTree:/chosen");
    if (!entry) {
        wipe(&request, sizeof request);
        printf("XIGUA27 WIFI: station test chosen registry unavailable\n");
        return;
    }
    entry->removeProperty("xigua27-wifi-station-test");
    const bool removed = entry->getProperty("xigua27-wifi-station-test") == nullptr;
    entry->release();
    if (!removed || size != sizeof request) {
        wipe(&request, sizeof request);
        return;
    }
    if (request.version != 1 || !request.ssidLength || request.ssidLength > sizeof request.ssid ||
        (request.band != 2 && request.band != 5) || request.prefix == 0 || request.prefix > 30 ||
        !request.port || !ipv4(request.local) || !ipv4(request.peer) ||
        SecureDTGetProperty(chosen, "xigua-inline-fua-nonce", &value, &size) != kSuccess ||
        !value || size != 32) {
        wipe(&request, sizeof request);
        return;
    }
    memcpy(token, value, sizeof token);
    configured = true;
    printf("XIGUA27 WIFI: station test admitted band=%u\n", request.band);
}

// The sole Ath12k worker calls this after nw_wifi_step.
extern "C" void xigua27_wifi_station_tick()
{
    if (interfaceRequested || nw_wifi_stats.stage < 4) return;
    nw_wifi_status status = {};
    nw_wifi_status_get(&status);
    unsigned nonzero = 0;
    for (auto byte : status.mac) nonzero |= byte;
    if (!nonzero || (status.mac[0] & 1)) return;
    interfaceRequested = true;
    interface = xigua27_wifi_net_start(status.mac);
    if (!interface || !configured) {
        wipe(request.pmk, sizeof request.pmk);
        return;
    }
    thread_t thread = nullptr;
    const kern_return_t result = kernel_thread_start(stationTest, nullptr, &thread);
    if (result == KERN_SUCCESS) thread_deallocate(thread);
    else {
        wipe(request.pmk, sizeof request.pmk);
        printf("XIGUA27 WIFI: station test worker error=%d\n", result);
    }
}
