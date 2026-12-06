// SPDX-License-Identifier: BSD-2-Clause-Patent
// The WiFi module's network side: the Ethernet interface the system routes through, the registry entries by which the wireless daemon and
// the network configuration find a wireless interface, and the Apple80211 requests (ioctls on that interface) the daemon uses to scan,
// join and read state. Nothing here talks to the radio: it calls the module's station interface (nw_abi.h) and turns what it answers into
// the structures the system's wireless framework reads.
//
// Layouts below are those the framework reads and writes; where a field's meaning is not known it is left zero. Every request is written
// to the log (type, direction, length) and a request that is not handled is refused, so which ones the framework needs shows in the log.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <sys/kern_event.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <net/if_ether.h>
#include <net/kpi_interface.h>
extern "C" {
#include <net/bpf.h>
}
#include <net/if_types.h>
#include <netinet/in.h>
#include <sys/kpi_mbuf.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <sys/systm.h>
#include <stdarg.h>
#include "nw_abi.h"
#include <sys/proc.h>
#include "XiguaWifi.h"
#include "XiguaWifiAssociation27.h"


#define SIOCSA80211 0x802869c8UL   // _IOW('i', 200, struct apple80211req)
#define SIOCGA80211 0xc02869c9UL   // _IOWR('i', 201, struct apple80211req)

// (the header declares it without C linkage; the symbol is the C one)
extern "C" int sheng_kev_post(struct kev_msg *) __asm__("_kev_post_msg");

namespace {

struct apple80211req {
  char req_if_name[16];
  int32_t req_type;
  int32_t req_val;
  uint32_t req_len;
  user_addr_t req_data __attribute__((aligned(8)));
};

// request types
enum {
  kSsid = 1, kAuthType = 2, kCipherKey = 3, kChannel = 4, kPowerSave = 5, kTxPower = 7, kRate = 8, kBssid = 9, kScanReq = 10, kScanResult = 11,
  kCardCaps = 12, kState = 13, kPhyMode = 14, kOpMode = 15, kRssi = 16, kNoise = 17, kPower = 19, kAssociate = 20, kAssociateResult = 21,
  kDisassociate = 22, kSupportedChannels = 27, kLocale = 28, kDeauth = 29, kDriverVersion = 43, kHardwareVersion = 44, kCountryCode = 51,
  kRadioInfo = 54, kScanReqMultiple = 86, kScanCacheClear = 90, kCurrentNetwork = 103, kRssiBounds = 106, kChannelsInfo = 207, kHwSupportedChannels = 254,
  kEventFilter = 564,
};
// events
enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10 };
// results of an association, as the framework numbers them
enum { kAssocOk = 1, kAssocFailed = 2, kAssocTimeout = 9, kAssocBadKey = 21, kAssocPending = 0xffff };

struct channel { uint32_t version, channel, flags; };
struct channels_list { uint32_t version, count; channel list[401]; uint32_t unused; };           // 4824 bytes
// CHANNELS_INFO layout from the existing iOS16 Fuxi/HackiOS binding.
// The 20H392 caller requests all 10016 bytes; keep the offsets explicit.
struct channels_info {
  uint8_t unknown0[12]; uint16_t count; uint8_t unknown1[800];
  uint8_t number[400], indoor[400], dfs[400], passive[400], wide40[400], wide80[400];
  uint8_t unknown2[1602]; uint32_t flags[400]; uint8_t unknown3[3600];
} __attribute__((packed));
static_assert(sizeof(channels_info) == 10016 && __builtin_offsetof(channels_info, number) == 0x32e &&
              __builtin_offsetof(channels_info, flags) == 0x12d0, "iOS16 channel-info layout");
struct StationChannel {
  uint16_t freq;
  bool active;
  bool dfs;
  bool passive;
  bool wide40;
  bool wide80;
};
static const StationChannel kStationChannels[] = {
  // 2.4 GHz: ch 1-11 active, ch 12-13 passive/world
  {2412, true,  false, false, true,  false}, {2417, true,  false, false, true,  false},
  {2422, true,  false, false, true,  false}, {2427, true,  false, false, true,  false},
  {2432, true,  false, false, true,  false}, {2437, true,  false, false, true,  false},
  {2442, true,  false, false, true,  false}, {2447, true,  false, false, true,  false},
  {2452, true,  false, false, true,  false}, {2457, true,  false, false, true,  false},
  {2462, true,  false, false, true,  false},
  {2467, false, false, true,  true,  false}, {2472, false, false, true,  true,  false},
  // 5 GHz UNII-1: ch 36-48 active
  {5180, true,  false, false, true,  true},  {5200, true,  false, false, true,  true},
  {5220, true,  false, false, true,  true},  {5240, true,  false, false, true,  true},
  // 5 GHz UNII-2: ch 52-64 DFS/passive
  {5260, false, true,  true,  true,  true},  {5280, false, true,  true,  true,  true},
  {5300, false, true,  true,  true,  true},  {5320, false, true,  true,  true,  true},
  // 5 GHz UNII-2e: ch 100-144 DFS/passive
  {5500, false, true,  true,  true,  true},  {5520, false, true,  true,  true,  true},
  {5540, false, true,  true,  true,  true},  {5560, false, true,  true,  true,  true},
  {5580, false, true,  true,  true,  true},  {5600, false, true,  true,  true,  true},
  {5620, false, true,  true,  true,  true},  {5640, false, true,  true,  true,  true},
  {5660, false, true,  true,  true,  true},  {5680, false, true,  true,  true,  true},
  {5700, false, true,  true,  true,  true},  {5720, false, true,  true,  true,  true},
  // 5 GHz UNII-3: ch 149-165 active
  {5745, true,  false, false, true,  true},  {5765, true,  false, false, true,  true},
  {5785, true,  false, false, true,  true},  {5805, true,  false, false, true,  true},
  {5825, true,  false, false, false, false},
};
struct scan_result {                                                                              // 2280 bytes (iOS 27); prefix 1164 bytes matches iOS 16
  uint32_t version; channel ch; uint16_t noise_known; int16_t noise, snr, rssi; uint16_t beacon_interval, capability; uint8_t bssid[6];
  uint8_t rate_count, unused0; uint32_t rates[15]; uint8_t ssid_length, ssid[32], unused1[3]; uint32_t age_ms; uint8_t flags, unused2;
  uint16_t elements_length; uint8_t elements[1024];
  uint8_t reserved_ie[0x8d0 - 0x48c];
  uint64_t timestamp_ns;                                                                          // 0x8d0: CLOCK_MONOTONIC_RAW ns -> IO80211 "TIMESTAMP"
  uint8_t extra[0x8e8 - 0x8d8];
};
struct link_event { uint8_t down, unused0[3]; int32_t rssi; uint16_t snr, noise; uint8_t unused1[4]; uint8_t involuntary, unused2[3]; uint32_t reason, subreason; uint8_t unused3[4]; };
static_assert(sizeof(scan_result) == 0x8e8 && __builtin_offsetof(scan_result, ssid_length) == 0x60 && __builtin_offsetof(scan_result, age_ms) == 0x84 &&
              __builtin_offsetof(scan_result, elements) == 0x8c && __builtin_offsetof(scan_result, timestamp_ns) == 0x8d0, "scan result layout");
static_assert(sizeof(channels_list) == 4824, "channel list layout");
static_assert(sizeof(link_event) == 32, "link event layout");

ifnet_t gIf;
uint8_t gMac[6];
bool gPower = true;
bool gKeyed;   // the last join used a passphrase
unsigned gRxErrors;
unsigned gAssocResult = kAssocOk;
unsigned gScanning;
bool gLastScanWasCached;
uint32_t gLogged[640 / 32];

struct ScanCursorSlot {
  int pid;
  unsigned cursor;
  unsigned seq;
};
constexpr unsigned kScanCursorSlots = 16;
ScanCursorSlot gScanCursors[kScanCursorSlots];
unsigned gScanCursorSeq;
volatile int gScanCursorLock;

void scanCursorLock() { while (__atomic_exchange_n(&gScanCursorLock, 1, __ATOMIC_ACQUIRE)) {} }
void scanCursorUnlock() { __atomic_store_n(&gScanCursorLock, 0, __ATOMIC_RELEASE); }

void scanCursorsResetAll() {
  scanCursorLock();
  for (auto &slot : gScanCursors) { slot.pid = 0; slot.cursor = 0; slot.seq = 0; }
  scanCursorUnlock();
}

void scanCursorResetPid(int pid) {
  scanCursorLock();
  for (auto &slot : gScanCursors) {
    if (slot.pid == pid) { slot.cursor = 0; slot.seq = ++gScanCursorSeq; break; }
  }
  scanCursorUnlock();
}

unsigned scanCursorNext(int pid, unsigned count, bool &eof) {
  scanCursorLock();
  int at = -1;
  int oldest = 0;
  for (unsigned i = 0; i < kScanCursorSlots; ++i) {
    if (gScanCursors[i].pid == pid) { at = static_cast<int>(i); break; }
    if (gScanCursors[i].pid == 0 && at < 0) at = static_cast<int>(i);
    if (gScanCursors[i].seq < gScanCursors[oldest].seq) oldest = static_cast<int>(i);
  }
  if (at < 0) at = oldest;
  if (gScanCursors[at].pid != pid) {
    gScanCursors[at].pid = pid;
    gScanCursors[at].cursor = 0;
  }
  gScanCursors[at].seq = ++gScanCursorSeq;
  unsigned idx = gScanCursors[at].cursor;
  if (idx >= count) {
    gScanCursors[at].cursor = 0;
    eof = true;
    scanCursorUnlock();
    return 0;
  }
  gScanCursors[at].cursor = idx + 1;
  eof = false;
  scanCursorUnlock();
  return idx;
}

void log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void log(int level, const char *fmt, ...) {
  char line[160]; va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
  xigua_wifi_log(level, line);
}

// ---- events to the framework: class IEEE 802.11 (6), subclass 1, data starting with the interface name ----
void post_event(uint32_t code, const void *payload, size_t length) {
  static char name[16] = "en0";
  struct kev_msg msg = {};
  msg.vendor_code = KEV_VENDOR_APPLE;
  msg.kev_class = KEV_IEEE80211_CLASS;
  msg.kev_subclass = 1;
  msg.event_code = code;
  msg.dv[0].data_length = sizeof(name);
  msg.dv[0].data_ptr = name;
  msg.dv[1].data_length = static_cast<uint32_t>(length);
  msg.dv[1].data_ptr = const_cast<void *>(payload);
  const int kr = sheng_kev_post(&msg);
  if (kr != 0) log(4, "wifi-net: kev_post_msg failed code=%u len=%zu err=%d", code, length, kr);
}
// link state for the network configuration: the interface's flags and the stack's own link events
void post_link(bool up) {
  if (!gIf) return;
  ifnet_set_flags(gIf, up ? IFF_RUNNING : 0, IFF_RUNNING);
  struct { struct net_event_data data; } payload; memset(&payload, 0, sizeof payload);
  payload.data.if_family = IFNET_FAMILY_ETHERNET; payload.data.if_unit = 0; snprintf(payload.data.if_name, sizeof payload.data.if_name, "en");
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = KEV_NETWORK_CLASS; msg.kev_subclass = KEV_DL_SUBCLASS; msg.event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
  msg.dv[0].data_length = sizeof payload; msg.dv[0].data_ptr = &payload;
  const int kr = sheng_kev_post(&msg);
  if (kr != 0) log(4, "wifi-net: post_link kev_post_msg failed up=%u err=%d", up ? 1u : 0u, kr);
}

// ---- what the module tells us ----
void on_scan_done() {
  unsigned low = 0, high = 0, other = 0, fresh5 = 0; int best5 = -127;
  nw_bss_info b;
  for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
    if (nw_wifi_bss_get(i, &b)) continue;
    if (b.freq_mhz >= 2400 && b.freq_mhz <= 2500) ++low;
    else if (b.freq_mhz >= 4900 && b.freq_mhz < 5925) {
      ++high;
      if (b.age_ms <= 10000) { ++fresh5; if (b.signal_dbm > best5) best5 = b.signal_dbm; }
    } else ++other;
  }
  log(6, "wifi-net: scan bands cached 2g=%u 5g=%u other=%u fresh5=%u best5=%d", low, high, other, fresh5, best5);
  __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); scanCursorsResetAll(); post_event(kEvScanDone, nullptr, 0);
}
// A scan answered from the cache finishes after the time a short scan takes: answered at once, the daemon asks again straight away.
thread_call_t gCachedScan;
void cached_scan_done(thread_call_param_t, thread_call_param_t) { on_scan_done(); }
// IO80211 24A446 reads ten 0x34-byte join histories before the
// aggregate status at 0x208. A zero final word requests ioctl 21.
struct join_history {
  uint8_t bssid[6];
  uint8_t reserved[2];
  uint32_t flags;
  uint32_t auth_status, auth_reason, assoc_status, assoc_reason;
  uint32_t set_ssid_status, set_ssid_reason, supplicant_status, supplicant_reason;
  int32_t rssi;
  uint32_t age_ms;
};
struct join_event {
  join_history history[10];
  uint32_t firmware_status, firmware_reason, extended_status;
  uint32_t result, result_valid;
};
static_assert(sizeof(join_history) == 0x34);
static_assert(__builtin_offsetof(join_event, firmware_status) == 0x208);
static_assert(__builtin_offsetof(join_event, result) == 0x214 && sizeof(join_event) == 0x21c);

void on_connect_done(int result) {
  const unsigned status = result == NW_RES_OK ? kAssocOk :
      result == NW_RES_BAD_KEY ? kAssocBadKey :
      result == NW_RES_TIMEOUT ? kAssocTimeout : kAssocFailed;
  __atomic_store_n(&gAssocResult, status, __ATOMIC_RELEASE);
  nw_wifi_status st = {};
  nw_wifi_status_get(&st);
  log(4, "wifi-net: assoc done res=%d status=%u state=%u freq=%u rssi=%d ssid=%.*s",
      result, status, st.state, st.freq_mhz, st.signal_dbm,
      static_cast<int>(st.ssid_len <= 32 ? st.ssid_len : 32), reinterpret_cast<const char *>(st.ssid));
  join_event completed = {};
  memcpy(completed.history[0].bssid, st.bssid, sizeof(st.bssid));
  completed.history[0].rssi = st.signal_dbm;
  completed.result = status;
  if (result == NW_RES_OK) {
    if (gIf) ifnet_set_baudrate(gIf, st.freq_mhz >= 4900 ? 433000000ULL : 144000000ULL);
    post_link(true);
  }
  post_event(kEvAssocDone, &completed, sizeof(completed));
  if (result == NW_RES_OK) {
    link_event ev = {};
    ev.rssi = st.signal_dbm;
    ev.noise = static_cast<uint16_t>(-95);
    ev.snr = static_cast<uint16_t>(st.signal_dbm + 95);
    post_event(kEvLinkChanged, &ev, sizeof(ev));
  }
}
void on_link_lost(int reason) {
  log(4, "wifi-net: link lost: reason %d", reason);
  post_link(false);
  link_event ev; memset(&ev, 0, sizeof ev); ev.down = 1; ev.involuntary = 1; ev.reason = static_cast<uint32_t>(reason);
  post_event(kEvLinkChanged, &ev, sizeof ev);
}
void on_rx(const uint8_t *eth, size_t length) {
  if (!gIf || length < 14) return;
  // Two bytes ahead of the Ethernet header put the IP header on a 4-byte boundary. The packet may come back as a chain (a frame larger
  // than one cluster, or no large cluster free): each buffer gets only what fits in it. Setting the whole length on the first one (as
  // before) let the stack read past that buffer's end (i469: a data abort in m_copydata reading across a page).
  enum : size_t { Align = 2 };
  mbuf_t m = nullptr;
  if (mbuf_allocpacket(MBUF_DONTWAIT, length + Align, nullptr, &m) || !m) return;
  size_t done = 0; bool first = true;
  for (mbuf_t n = m; n; n = mbuf_next(n)) {
    size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
    if (first) { if (room < Align + 14) break; mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + Align, 0); room -= Align; }
    const size_t take = length - done < room ? length - done : room;
    memcpy(mbuf_data(n), eth + done, take); mbuf_setlen(n, take); done += take; first = false;
  }
  if (done != length) { mbuf_freem(m); return; }
  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gIf);
  bpf_tap_in(gIf, DLT_EN10MB, m, nullptr, 0);
  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, ETHER_HDR_LEN);
  struct ifnet_stat_increment_param inc; memset(&inc, 0, sizeof inc); inc.packets_in = 1; inc.bytes_in = static_cast<uint32_t>(length);
  const errno_t e = ifnet_input(gIf, m, &inc);
  if (e && gRxErrors++ < 8) log(3, "ifnet input error=%d", e);
}
const struct nw_wifi_events gEvents = { on_scan_done, on_connect_done, on_link_lost, on_rx };

// ---- the interface ----
errno_t if_output(ifnet_t ifp, mbuf_t m)
{
    const size_t length = mbuf_pkthdr_len(m);
    uint8_t frame[2000];
    int error = EMSGSIZE;
    if (length >= ETHER_HDR_LEN && length <= sizeof frame) {
        error = mbuf_copydata(m, 0, length, frame);
        if (!error) {
            if (nw_wifi_tx(frame, length)) error = ENOBUFS;
            else {
                bpf_tap_out(ifp, DLT_EN10MB, m, nullptr, 0);
                ifnet_stat_increment_out(ifp, 1, static_cast<uint32_t>(length), 0);
            }
        }
    }
    mbuf_freem(m);
    return error;
}
void if_event_stub(ifnet_t, const struct kev_msg *) {}

// ---- Apple80211 ----
void fill_channel(channel &c, uint32_t mhz) {
  c.version = 1;
  if (mhz >= 4900) { c.channel = (mhz - 5000) / 5; c.flags = 0x2 | 0x10; } else { c.channel = mhz == 2484 ? 14 : (mhz - 2407) / 5; c.flags = 0x2 | 0x8; }
}
void fill_result(scan_result &r, const nw_bss_info &b, bool clampCachedAge = false) {
  memset(&r, 0, sizeof r); r.version = 1; fill_channel(r.ch, b.freq_mhz); r.noise_known = 1; r.noise = -95; r.rssi = b.signal_dbm; r.snr = b.signal_dbm + 95;
  // Match the active-channel flag advertised by SUPPORTED_CHANNELS. Existing
  // iOS Redwood and Darwin22 itlwm bindings carry it in scan replies too.
  // Leave DFS/passive channels without active flag; this does not alter RF policy.
  for (const auto &sc : kStationChannels) if (sc.freq == b.freq_mhz) { if (sc.active) r.ch.flags |= 0x80; break; }
  r.beacon_interval = b.beacon_int; r.capability = b.caps; memcpy(r.bssid, b.bssid, 6); r.ssid_length = b.ssid_len; memcpy(r.ssid, b.ssid, 32);
  r.age_ms = (clampCachedAge && b.age_ms > 5000) ? 5000u : b.age_ms;
  uint64_t now_ns = 0;
  absolutetime_to_nanoseconds(mach_continuous_time(), &now_ns);
  const uint64_t age_ns = static_cast<uint64_t>(r.age_ms) * 1000000ULL;
  r.timestamp_ns = now_ns > age_ns ? (now_ns - age_ns) : 1ULL;
  r.elements_length = b.ie_len > sizeof r.elements ? sizeof r.elements : b.ie_len; memcpy(r.elements, b.ie, r.elements_length);
  r.rate_count = 0;
}
int copy_out(const apple80211req &rq, const void *src, size_t size) {
  if (rq.req_len == 0 || !rq.req_data) return EINVAL;
  return copyout(src, rq.req_data, rq.req_len < size ? rq.req_len : size);
}
// A get that gives no buffer takes a single value in req_val; one with a buffer gets {version, value}.
int answer_value(apple80211req &rq, uint32_t value) {
  if (rq.req_len == 0 || !rq.req_data) { rq.req_val = static_cast<int32_t>(value); return 0; }
  const uint32_t w[2] = { 1, value }; return copyout(w, rq.req_data, rq.req_len < sizeof w ? rq.req_len : sizeof w);
}
// The raw bytes, their length in req_len.
int answer_bytes(apple80211req &rq, const void *src, uint32_t size) {
  if (!rq.req_data) return EINVAL;
  const uint32_t n = rq.req_len < size ? rq.req_len : size; rq.req_len = size; return copyout(src, rq.req_data, n);
}
int copy_in(const apple80211req &rq, void *dst, size_t size) {
  if (!rq.req_data) return EINVAL;
  memset(dst, 0, size);
  return copyin(rq.req_data, dst, rq.req_len < size ? rq.req_len : size);
}
unsigned gResultsShown;
// The regulatory country as the access points announce it (802.11d: the Country element, id 7, of the strongest network that has one), else "XX".
void country(char cc[3]) {
  cc[0] = 'X'; cc[1] = 'X'; cc[2] = 0; int best = -200; nw_bss_info b;
  for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
    if (nw_wifi_bss_get(i, &b) || b.signal_dbm <= best) continue;
    for (unsigned o = 0; o + 2 <= b.ie_len && o + 2 + b.ie[o + 1] <= b.ie_len; o += 2 + b.ie[o + 1])
      if (b.ie[o] == 7 && b.ie[o + 1] >= 2 && b.ie[o + 2] >= 'A' && b.ie[o + 2] <= 'Z' && b.ie[o + 3] >= 'A' && b.ie[o + 3] <= 'Z') {
        cc[0] = static_cast<char>(b.ie[o + 2]); cc[1] = static_cast<char>(b.ie[o + 3]); best = b.signal_dbm; break; }
  }
}
int map_state(unsigned s) { switch (s) { case NW_STA_SCANNING: return 1; case NW_STA_AUTH: return 2; case NW_STA_ASSOC: case NW_STA_KEYS: return 3; case NW_STA_UP: return 4; default: return 0; } }

int apple80211(bool set, apple80211req &rq) {
  nw_wifi_status st; nw_wifi_status_get(&st);
  const int type = rq.req_type;
  // (not on the stack: the largest answer is 4824 bytes)
  union Out { uint8_t raw[10016]; channels_list chans; channels_info info; scan_result res; };
  Out *outp = static_cast<Out *>(IOMallocData(sizeof(Out)));
  if (!outp) return ENOMEM;
  memset(outp, 0, sizeof(Out));
  struct Free { Out *p; ~Free() { IOFreeData(p, sizeof(Out)); } } freeOut{outp};
  Out &out = *outp;
  uint32_t *w = reinterpret_cast<uint32_t *>(out.raw);
  if (set) {
    switch (type) {
    case kPower: {
      uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT;
      const bool next = in[2] != 0;
      const bool prev = gPower;
      gPower = next;
      log(6, "wifi-net: power set %u (was %u)", in[2], prev ? 1u : 0u);
      if (!gPower) {
        if (gCachedScan) thread_call_cancel(gCachedScan);
        __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);
        gLastScanWasCached = false;
        scanCursorsResetAll();
        __atomic_store_n(&gAssocResult, kAssocFailed, __ATOMIC_RELEASE);
        nw_wifi_disconnect();
        if (st.state >= NW_STA_AUTH) post_link(false);
      } else if (!prev) {
        scanCursorsResetAll();
      }
      post_event(kEvPowerChanged, nullptr, 0);
      return 0; }
    case kScanReq: case kScanReqMultiple: {
      if (!gPower) return ENETDOWN;
      const size_t copyLen = rq.req_len < sizeof(out.raw) ? rq.req_len : sizeof(out.raw);
      if (copyLen < 52 || copy_in(rq, out.raw, copyLen)) return EFAULT;
      uint32_t ssidLength = 0; memcpy(&ssidLength, out.raw + 16, 4);
      const uint8_t *ssid = out.raw + 20;
      const int callerPid = proc_pid(current_proc());
      scanCursorResetPid(callerPid);
      // joining or joined: a scan takes the radio off channel for seconds and the access point's beacons and handshake frames are missed, so
      // the daemon gets the last results instead
      const bool assocPending = __atomic_load_n(&gAssocResult, __ATOMIC_ACQUIRE) == kAssocPending;
      if ((st.state >= NW_STA_AUTH || assocPending) && nw_wifi_bss_count() > 0) {
        if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
        static unsigned answered; if (++answered <= 8 || answered % 64 == 0) log(6, "wifi-net: scan %u while joining/joined: answered from the cache", answered);
        gLastScanWasCached = true;
        __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE); gResultsShown = 64; uint64_t at; clock_interval_to_deadline(150, kMillisecondScale, &at); thread_call_enter_delayed(gCachedScan, at); return 0; }
      uint16_t freqs[64] = {};
      size_t n_freqs = 0;
      bool onlyUnsupported6G = false;
      if (type == kScanReq && copyLen >= 72) {
        uint32_t scanType = 0, chCount = 0; uint16_t dwellMs = 0;
        memcpy(&scanType, out.raw + 52, 4);
        memcpy(&dwellMs, out.raw + 60, 2);
        memcpy(&chCount, out.raw + 68, 4);
        const size_t maxEntries = (copyLen - 72) / sizeof(channel);
        if (chCount > 0 && chCount <= 400 && chCount <= maxEntries) {
          unsigned validEntries = 0, skipped6G = 0;
          for (uint32_t i = 0; i < chCount; ++i) {
            channel c = {};
            memcpy(&c, out.raw + 72 + i * sizeof(channel), sizeof(channel));
            if (c.version != 1) { validEntries = 0; n_freqs = 0; break; }
            ++validEntries;
            if (c.flags & 0x2000u) { ++skipped6G; continue; }
            uint16_t mhz = 0;
            if ((c.flags & 0x08u) || (!(c.flags & 0x10u) && c.channel >= 1 && c.channel <= 13)) {
              if (c.channel >= 1 && c.channel <= 13) mhz = static_cast<uint16_t>(2407u + 5u * c.channel);
            } else if ((c.flags & 0x10u) || (c.channel >= 36 && c.channel <= 165)) {
              if (c.channel >= 36 && c.channel <= 165) mhz = static_cast<uint16_t>(5000u + 5u * c.channel);
            }
            if (!mhz) continue;
            bool dup = false;
            for (size_t j = 0; j < n_freqs; ++j) if (freqs[j] == mhz) { dup = true; break; }
            if (!dup && n_freqs < 64) freqs[n_freqs++] = mhz;
          }
          if (validEntries == chCount && n_freqs == 0 && skipped6G > 0)
            onlyUnsupported6G = true;
          static unsigned scanReqLogs;
          if (++scanReqLogs <= 16)
            log(6, "wifi-net: scan req #%u type=%u dwell=%u ch=%u valid=%u freqs=%zu (f0=%u f1=%u f2=%u) 6g=%u ssid_len=%u",
                scanReqLogs, scanType, dwellMs, chCount, validEntries, n_freqs,
                n_freqs > 0 ? freqs[0] : 0u, n_freqs > 1 ? freqs[1] : 0u, n_freqs > 2 ? freqs[2] : 0u,
                skipped6G, ssidLength <= 32 ? ssidLength : 0u);
        }
      }
      if (onlyUnsupported6G) {
        if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
        gLastScanWasCached = true;
        __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE); gResultsShown = 24; uint64_t at; clock_interval_to_deadline(20, kMillisecondScale, &at); thread_call_enter_delayed(gCachedScan, at); return 0;
      }
      gLastScanWasCached = false;
      static unsigned scanResultLogScans;
      __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE); gResultsShown = (++scanResultLogScans <= 2) ? 0 : 64;
      nw_wifi_scan_channels(ssidLength && ssidLength <= 32 ? ssid : nullptr, ssidLength <= 32 ? ssidLength : 0,
                            n_freqs ? freqs : nullptr, n_freqs);
      return 0; }
    case kAssociate: {
      if (!gPower) { log(4, "wifi-net: assoc rejected (power off)"); return ENETDOWN; }
      if (rq.req_len != xigua_wifi::kAssociateSize16 && rq.req_len != xigua_wifi::kAssociateSize27) {
        log(4, "wifi-net: assoc rejected bad len=%u", rq.req_len);
        return EINVAL;
      }
      uint8_t wire[xigua_wifi::kAssociateSize27];
      xigua_wifi::Association association = {};
      const int error = copy_in(rq, wire, sizeof wire);
      const bool decoded = !error && xigua_wifi::decodeAssociation(wire, rq.req_len, association);
      (void)memset_s(wire, sizeof wire, 0, sizeof wire);
      if (!decoded) {
        log(4, "wifi-net: assoc decode failed err=%d len=%u", error, rq.req_len);
        return error ? error : EINVAL;
      }
      log(4, "wifi-net: assoc req len=%u ssid=%.*s has_bssid=%u key_len=%u cipher=%u",
          rq.req_len, static_cast<int>(association.ssid_length), reinterpret_cast<const char *>(association.ssid),
          association.has_bssid ? 1u : 0u, association.key_length, association.key_cipher);

      __atomic_store_n(&gAssocResult, kAssocPending, __ATOMIC_RELEASE);
      gKeyed = association.key_length != 0;
      const int status = nw_wifi_connect(association.ssid, association.ssid_length,
          association.has_bssid ? association.bssid : nullptr,
          gKeyed ? association.key : nullptr, association.key_length);
      (void)memset_s(&association, sizeof association, 0, sizeof association);
      if (status != 0) {
        log(4, "wifi-net: nw_wifi_connect rejected status=%d", status);
        __atomic_store_n(&gAssocResult, kAssocFailed, __ATOMIC_RELEASE);
        return EINVAL;
      }
      return 0;
    }
    case kDisassociate: case kDeauth: log(4, "wifi-net: leave"); __atomic_store_n(&gAssocResult, kAssocFailed, __ATOMIC_RELEASE); nw_wifi_disconnect(); post_link(false); return 0;
    case kScanCacheClear: case kLocale: case kCountryCode: case kPowerSave: case kAuthType: case kCipherKey: case kEventFilter: return 0;
    default: return EOPNOTSUPP;
    }
  }
  switch (type) {
  case kPower: w[0] = 1; w[1] = 1; w[2] = gPower ? 1 : 0; return copy_out(rq, w, 24);
  case kState: return answer_value(rq, static_cast<uint32_t>(gPower ? map_state(st.state) : 0));
  case kOpMode: return answer_value(rq, 1);   // station
  case kAuthType: w[0] = 1; w[1] = 1; w[2] = gKeyed ? 0x8 : 0; return copy_out(rq, w, 12);   // {version, lower: open system, upper: WPA2 personal or none}
  case kPowerSave: return answer_value(rq, 0);
  case kCardCaps: {   // a bitmap, bit n in byte n / 8: AES, AES-CCM, power management, short slot and preamble, WPA2, WME, short guard interval at 20 MHz
    static const uint8_t has[] = { 2, 3, 6, 9, 10, 14, 17, 19 };
    for (uint8_t b : has) out.raw[b / 8] |= static_cast<uint8_t>(1u << (b % 8));
    return answer_bytes(rq, out.raw, 13); }
  case kPhyMode: {
    w[0] = 1;
    w[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80;
    w[2] = st.state == NW_STA_UP ? (st.freq_mhz >= 4900 ? 0x80 : 0x10) : 0;
    return copy_out(rq, w, 12); }
  case kSsid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.ssid, st.ssid_len);
  case kBssid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.bssid, 6);
  case kChannel: if (st.state < NW_STA_AUTH) return ENOENT; w[0] = 1; fill_channel(*reinterpret_cast<channel *>(out.raw + 4), st.freq_mhz); return copy_out(rq, w, 16);
  case kRssi: case kNoise: {   // {version, radios, unit (0: dBm), per chain[4], aggregate, extension per chain[4], its aggregate}
    if (type == kRssi && st.state != NW_STA_UP) return ENOENT;
    const uint32_t v = static_cast<uint32_t>(type == kRssi ? static_cast<int32_t>(st.signal_dbm) : -95);
    w[0] = 1; w[1] = 1; w[2] = 0; for (int i = 3; i < 13; i++) w[i] = v; return copy_out(rq, w, 13 * 4); }
  case kRssiBounds: {   // {version, rssi_min, rssi_max, rssi_threshold} (16 bytes; wifid uses rssi_threshold for Auto-Join minimum RSSI)
    const int32_t bounds[4] = { 1, -100, 0, -85 };
    return copy_out(rq, bounds, sizeof bounds); }
  case kRate: return answer_value(rq, st.state == NW_STA_UP ? (st.freq_mhz >= 4900 ? 433 : 144) : 0);
  case kTxPower: return answer_value(rq, 15);
  case kDriverVersion: case kHardwareVersion: { const char *v = type == kDriverVersion ? "nativewifi 1" : "WCN7850"; strlcpy(reinterpret_cast<char *>(out.raw), v, 256); return copy_out(rq, out.raw, 256); }
  case kCountryCode: { char cc[3]; country(cc); return answer_bytes(rq, cc, 3); }   // the two letters and a NUL (the daemon asks with a 3-byte buffer)
  case kAssociateResult: return answer_value(rq, __atomic_load_n(&gAssocResult, __ATOMIC_ACQUIRE));
  case kSupportedChannels: case kHwSupportedChannels: {
    out.chans.version = 1; unsigned n = 0;
    for (const auto &sc : kStationChannels) {
      fill_channel(*reinterpret_cast<channel *>(&out.chans.list[n]), sc.freq);
      if (sc.active) out.chans.list[n].flags |= 0x80;
      n++;
    }
    out.chans.count = n; return copy_out(rq, &out.chans, sizeof out.chans); }
  case kChannelsInfo: {
    unsigned n = 0;
    for (const auto &sc : kStationChannels) {
      channel c = {}; fill_channel(c, sc.freq);
      if (sc.active) c.flags |= 0x80;
      out.info.number[n] = (uint8_t)c.channel;
      out.info.dfs[n] = sc.dfs ? 1 : 0;
      out.info.passive[n] = sc.passive ? 1 : 0;
      out.info.wide40[n] = sc.wide40 ? 1 : 0;
      out.info.wide80[n] = sc.wide80 ? 1 : 0;
      out.info.flags[n] = c.flags;
      ++n;
    }
    out.info.count = (uint16_t)n;
    return copy_out(rq, &out.info, sizeof out.info); }
  case kScanResult: {
    nw_bss_info b; const int count = nw_wifi_bss_count();
    const int callerPid = proc_pid(current_proc());
    bool eof = false;
    const unsigned idx = scanCursorNext(callerPid, count > 0 ? static_cast<unsigned>(count) : 0u, eof);
    if (eof || nw_wifi_bss_get(static_cast<int>(idx), &b)) { return EIO; }   // after the last record
    fill_result(out.res, b, gLastScanWasCached && st.state >= NW_STA_AUTH);
    if (gResultsShown < 24 || (b.freq_mhz >= 4900 && b.freq_mhz < 5925 && gResultsShown < 64)) {
      ++gResultsShown; log(6, "wifi-net: scan result %u: %u MHz, %d dBm, flags=%x age=%u, %.*s", idx + 1, b.freq_mhz, b.signal_dbm, out.res.ch.flags, out.res.age_ms, b.ssid_len, reinterpret_cast<const char *>(b.ssid));
    }
    return copy_out(rq, &out.res, sizeof out.res); }
  case kCurrentNetwork: {
    if (st.state < NW_STA_ASSOC) return ENOENT;
    nw_bss_info b; const int count = nw_wifi_bss_count();
    for (int i = 0; i < count; i++) if (!nw_wifi_bss_get(i, &b) && !memcmp(b.bssid, st.bssid, 6)) { fill_result(out.res, b, true); return copy_out(rq, &out.res, sizeof out.res); }
    // Fallback if the active AP was not present in the scan list.
    memset(&b, 0, sizeof b);
    memcpy(b.bssid, st.bssid, 6);
    b.ssid_len = st.ssid_len <= 32 ? st.ssid_len : 32;
    memcpy(b.ssid, st.ssid, b.ssid_len);
    b.freq_mhz = st.freq_mhz;
    b.signal_dbm = st.signal_dbm;
    b.beacon_int = 100;
    b.caps = gKeyed ? 0x0411 : 0x0401;
    fill_result(out.res, b, true);
    return copy_out(rq, &out.res, sizeof out.res); }
  default: return EOPNOTSUPP;
  }
}

errno_t if_ioctl(ifnet_t ifp, unsigned long cmd, void *data) {
  switch (cmd) {
  case SIOCGA80211: case SIOCSA80211: {
    apple80211req *rq = static_cast<apple80211req *>(data);
    const uint32_t len = rq->req_len; const int32_t val = rq->req_val;
    const bool isSet = cmd == SIOCSA80211;
    int e = apple80211(isSet, *rq);
    // Log each ioctl type once plus all state-changing set requests, avoiding repetitive poll spam.
    static unsigned shown; const int type = rq->req_type;
    const bool first = type >= 0 && type < 640 && !(gLogged[type / 32] & (1u << (type % 32)));
    if (type >= 0 && type < 640) gLogged[type / 32] |= 1u << (type % 32);
    const bool notableSet = isSet && (type == kPower || type == kScanReq || type == kScanReqMultiple ||
                                      type == kAssociate || type == kDisassociate || type == kDeauth);
    if (first || notableSet) {
      ++shown; const char *who = proc_best_name(current_proc());
      log(6, "wifi-net: %s request %u: type %d %s len %u val %d -> %d (len %u val %d)",
          who ? who : "?", shown, type, isSet ? "set" : "get", len, val, e, rq->req_len, rq->req_val);
    }
    return e;
  }
  case SIOCGIFMEDIA: {
    struct ifmediareq *m = static_cast<struct ifmediareq *>(data);
    nw_wifi_status st; nw_wifi_status_get(&st);
    // the framework lists wireless interfaces by this media type
    m->ifm_current = IFM_IEEE80211 | IFM_AUTO; m->ifm_mask = 0; m->ifm_status = IFM_AVALID | (st.state == NW_STA_UP ? IFM_ACTIVE : 0);
    m->ifm_active = IFM_IEEE80211 | IFM_AUTO; m->ifm_count = 1;
    return 0;
  }
  // Same BSD MTU contract as the existing Fuxi/HackiOS iOS16 interface.
  case SIOCGIFDEVMTU: {
    ifreq *request = static_cast<ifreq *>(data);
    request->ifr_devmtu.ifdm_current = ifnet_mtu(ifp);
    request->ifr_devmtu.ifdm_min = IF_MINMTU;
    request->ifr_devmtu.ifdm_max = ETHERMTU;
    return 0; }
  case SIOCSIFMTU: {
    const int mtu = static_cast<ifreq *>(data)->ifr_mtu;
    return mtu < IF_MINMTU || mtu > ETHERMTU ? EINVAL : ifnet_set_mtu(ifp, mtu); }
  case SIOCSIFFLAGS: case SIOCADDMULTI: case SIOCDELMULTI: case SIOCSIFADDR: case SIOCSIFMEDIA: return 0;
  default: { static unsigned said; if (said++ < 16) log(6, "wifi-net: interface request %lx not handled", cmd); return EOPNOTSUPP; }
  }
}

}  // namespace

// The D94AP donor closure supplies IONetworkingFamily but has no active
// IO80211 service classes. The BSD interface owns I/O and association.
class IO80211Controller : public IOService {
    OSDeclareDefaultStructors(IO80211Controller);
};
OSDefineMetaClassAndStructors(IO80211Controller, IOService);

class IO80211Interface : public IOService {
    OSDeclareDefaultStructors(IO80211Interface);
};
OSDefineMetaClassAndStructors(IO80211Interface, IOService);

static bool publishWifiInterface(const uint8_t mac[6])
{
    IORegistryEntry *wlan = IORegistryEntry::fromPath("IODeviceTree:/arm-io/wlan");
    if (!wlan) return false;
    wlan->release();

    IOService *platform = IOService::getPlatform();
    IO80211Controller *controller = OSTypeAlloc(IO80211Controller);
    IO80211Interface *interface = OSTypeAlloc(IO80211Interface);
    OSData *address = OSData::withBytes(mac, ETHER_ADDR_LEN);
    bool published = false;
    if (address && platform && controller && interface && controller->init() && interface->init() &&
        controller->setProperty("IOMACAddress", address) &&
        controller->setProperty("IOBuiltin", true) &&
        interface->setProperty("IOInterfaceName", "en0") &&
        interface->setProperty("BSD Name", "en0") &&
        interface->setProperty("IOInterfaceNamePrefix", "en") &&
        interface->setProperty("IOInterfaceUnit", 0ULL, 32) &&
        interface->setProperty("IOInterfaceType", static_cast<unsigned long long>(IFT_ETHER), 32) &&
        interface->setProperty("IOBuiltin", true) &&
        interface->setProperty("IOPrimaryInterface", true) &&
        interface->setProperty("IO80211InterfaceRole", "Infrastructure") &&
        interface->setProperty("XiguaNativeWiFiInterface", true) &&
        controller->attach(platform)) {
        controller->setName("XiguaWLANController");
        interface->setName("XiguaWLAN");
        if (controller->start(platform)) {
            if (interface->attach(controller)) {
                if (interface->start(controller)) {
                    controller->registerService();
                    interface->registerService();
                    published = true;
                } else {
                    interface->detach(controller);
                }
            }
            if (!published) controller->stop(platform);
        }
        if (!published) controller->detach(platform);
    }
    OSSafeReleaseNULL(address);
    OSSafeReleaseNULL(interface);
    OSSafeReleaseNULL(controller);
    return published;
}

extern "C" ifnet_t xigua27_wifi_net_start(const uint8_t mac[6])
{
    if (gIf) return gIf;
    ifnet_t existing = nullptr;
    if (!ifnet_find_by_name("en0", &existing)) {
        ifnet_release(existing);
        printf("XIGUA27 WIFI: en0 already has an owner\n");
        return nullptr;
    }

    ifnet_init_eparams params = {};
    params.ver = IFNET_INIT_CURRENT_VERSION;
    params.len = sizeof params;
    params.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
    params.name = "en";
    params.unit = 0;
    params.family = IFNET_FAMILY_ETHERNET;
    params.subfamily = IFNET_SUBFAMILY_WIFI;
    params.type = IFT_ETHER;
    params.output = if_output;
    params.demux = ether_demux;
    params.add_proto = ether_add_proto;
    params.del_proto = ether_del_proto;
    params.check_multi = ether_check_multi;
    params.framer = ether_frameout;
    params.ioctl = if_ioctl;
    params.event = if_event_stub;
    static const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    params.broadcast_addr = broadcast;
    params.broadcast_len = sizeof broadcast;

    ifnet_t interface = nullptr;
    errno_t error = ifnet_allocate_extended(&params, &interface);
    if (error || !interface) {
        printf("XIGUA27 WIFI: ifnet allocation error=%d\n", error);
        return nullptr;
    }
    ifnet_set_mtu(interface, ETHERMTU);
    ifnet_set_flags(interface, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
    ifnet_set_baudrate(interface, 54000000ULL);
    ifnet_set_hdrlen(interface, ETHER_HDR_LEN);
    ifnet_set_addrlen(interface, ETHER_ADDR_LEN);
    ifnet_set_eflags(interface, IFEF_ENQUEUE_MULTI, IFEF_ENQUEUE_MULTI);
    sockaddr_dl address = {};
    address.sdl_len = sizeof address;
    address.sdl_family = AF_LINK;
    address.sdl_type = IFT_ETHER;
    address.sdl_alen = ETHER_ADDR_LEN;
    memcpy(LLADDR(&address), mac, ETHER_ADDR_LEN);
    error = ifnet_attach(interface, &address);
    if (error) {
        printf("XIGUA27 WIFI: ifnet attach error=%d\n", error);
        ifnet_release(interface);
        return nullptr;
    }
    memcpy(gMac, mac, sizeof gMac);
    error = bpf_attach(interface, DLT_EN10MB, ETHER_HDR_LEN, nullptr, nullptr);
    if (error) log(3, "BPF attach error=%d", error);
    gIf = interface;
    ifnet_set_flags(interface, IFF_UP, IFF_UP);
    nw_wifi_set_events(&gEvents);
    if (publishWifiInterface(mac)) {
        printf("XIGUA27 WIFI: IO80211 station service published en0\n");
    }
    printf("XIGUA27 WIFI: en0 attached index=%u bpf=%d\n", ifnet_index(interface), error);
    return interface;
}
