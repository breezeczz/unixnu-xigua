// SPDX-License-Identifier: BSD-2-Clause-Patent
// The audio DSP (ADSP, LPASS) of the sheng board: boot argument sheng-adsp=1 surveys what the boot stages left (SMEM partition and items,
// the DSP's SMP2P state, the AOSS mailbox, the RSC, the command database) and writes nothing; sheng-adsp=2 starts the DSP and brings up
// GLINK so the battery manager (PMIC GLINK) and the audio services (GPR) can talk to it.
//
// Devicetree facts: remoteproc@6800000 (qcom,sm8550-adsp-pas), PAS id 1 for adsp.mbn in adspslpi 0x9ea00000 + 0x4680000 and id 36 for
// adsp_dtb.mbn in q6-adsp-dtb 0x9e980000 + 0x80000; proxy power domains lcx and lmx (RPMh ARC lcx.lvl, lmx.lvl) and the AOSS load_state
// "adsp"; SMEM 0x81d00000 + 0x200000 with TCSR mutex 3 (0x1f40000, stride 0x1000); SMP2P items 443 (in) and 429 (out), remote pid 2,
// entries "master-kernel" (bit 0 stop) and "slave-kernel" (fatal 0, ready 1, handover 2, stop ack 3); IPCC 0x408000 (SPI 229): LPASS
// client 3 with signal 0 GLINK and 2 SMP2P, AOP client 0 signal 0; GLINK items 478 (descriptor), 479 (our FIFO), 480 (the DSP's FIFO);
// AOSS message RAM 0xc300000 + 0x400; apps RSC DRV 2 at 0x17a20000 with TCS block at +0xd00 and its interrupt SPI 5; cmd-db 0x81c60000.
//
// Design: one kernel thread owns every step and all protocol state. Interrupt handlers only acknowledge their hardware, record which
// doorbell rang and wake the thread; the thread waits on that event with a deadline for each step (QMP 1 s per phase, RPMh 100 ms, DSP
// ready 5 s) and then sleeps until the next doorbell or client send. Nothing spins on a register in a loop, and no lock is held across a
// wait. Clients (ShengAdsp.h) register channels and queue sends from any thread; their callbacks run on this thread.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/systm.h>
#include "XiguaAdspFirmware27.h"
#include "XiguaRuntimePhases27.h"
extern "C" int xigua27_coprocessor_begin(unsigned);
extern "C" int xigua27_coprocessor_end(unsigned);
extern "C" unsigned fuxi_gpu_access(uintptr_t, uint64_t *, unsigned, unsigned);
extern "C" kern_return_t thread_terminate(thread_t);
extern "C" uint32_t system_inshutdown;
extern "C" {
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "ShengAdsp.h"
void sheng_qrtr_start(void);
}

// Match the frozen QcomGlink.o in the selected cellular archive.
// Older audio headers omit counters and allow the library to overwrite Image.
static_assert(sizeof(QcomGlink) == 0x1530, "GLINK provider ABI size");
static_assert(__builtin_offsetof(QcomGlink, unknown_names) == 0x14d0, "GLINK provider ABI names");

// [0] stage (see Stage; negative: the step that failed), [1] last error, [2] IPCC interrupts, [3] the DSP's slave-kernel bits (-1 no
// item), [4] items (bit 0 SMP2P in 443, 1 out 429, 2 GLINK 478, 3 479, 4 480, 8 our partition, 9 global partition), [5] QMP state | AOSS
// link bits << 8, [6] RSC DRV id, [7] adsp.mbn KiB, [8] ms from the start call to "ready", [9] GLINK messages in, [10] out, [11] channels
// up (bit per client) | version agreed << 14 | link broken << 15, [12] channel opens nobody serves, [13] last SCM x0, [14] its x1,
// [15] votes: lcx index | lmx index << 8 | RSC done interrupts << 16
extern "C" {volatile int32_t native_adsp_stats[16]; char native_adsp_text[96]; volatile uint32_t xigua_audio_adsp_proxy_ready;}

namespace {
enum Stage {
    StMapped = 1, StSurveyed = 2, StFirmware = 3, StSmp2p = 4, StDoorbells = 5, StLoadState = 6, StRails = 7, StDtb = 8, StLoaded = 9,
    StStarted = 10, StReady = 11, StGlink = 12, StChannel = 13, StStopped = 14,
};
constexpr uint64_t kSmem = 0x81d00000, kSmemSize = 0x200000, kMutex = 0x1f40000 + 3 * 0x1000, kIpcc = 0x408000, kAoss = 0xc300000;
constexpr uint64_t kRscDrv = 0x17a20000, kRscTcs = 0xd00, kCmdDb = 0x81c60000, kCmdDbSize = 0x20000;
constexpr uint64_t kAdspBase = 0x9ea00000, kAdspSize = 0x4880000, kDtbBase = 0x9e980000, kDtbSize = 0x80000;
constexpr uint32_t kPasAdsp = 1, kPasDtb = 36, kRemotePid = 2, kItemIn = 443, kItemOut = 429, kItemCrash = 423;
constexpr uint32_t kItemGlinkDesc = 478, kItemGlinkTx = 479, kItemGlinkRx = 480, kGlinkFifo = 0x4000;
constexpr uint32_t kSpiRsc = 5;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2;
constexpr uint32_t kEvSmp2p = 1, kEvGlink = 2, kEvAop = 4, kEvRsc = 8, kEvSend = 16;
constexpr unsigned kClients = 4, kQueue = 8;

struct Window {IOMemoryMap *map; volatile uint8_t *va; uint64_t bytes;};
bool mmioFault;
bool resetRequested;
bool uncertainShutdown;
uint32_t workerFinished;
__attribute__((minsize,noinline)) bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    constexpr uint64_t granule = 0x4000;
    const uint64_t offset = base & (granule - 1);
    const uint64_t span = (size + offset + granule - 1) & ~(granule - 1);
    IODeviceMemory *memory = IODeviceMemory::withRange(base - offset, span);
    w.map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress() + offset) : nullptr;
    w.bytes = size;
    return w.va != nullptr;
}
__attribute__((minsize,noinline)) void unmap(Window &w) {if (w.map) w.map->release(); w = {};}
uint32_t rd(const Window &w, uint64_t at) {
    uint64_t word = 0;
    if (mmioFault || !w.va || w.bytes < 4 || (at & 3) || at > w.bytes - 4 ||
        fuxi_gpu_access(reinterpret_cast<uintptr_t>(w.va) + at, &word, 0, 0)) {
        mmioFault = true;
        return 0;
    }
    return static_cast<uint32_t>(word);
}
void wr(const Window &w, uint64_t at, uint32_t value) {
    uint64_t word = value;
    if (mmioFault || !w.va || w.bytes < 4 || (at & 3) || at > w.bytes - 4 ||
        fuxi_gpu_access(reinterpret_cast<uintptr_t>(w.va) + at, &word, 1, 0)) {
        mmioFault = true;
        return;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
void fail(int step, int error) {native_adsp_stats[1] = error; native_adsp_stats[0] = -step;}
void stage(int value) {native_adsp_stats[0] = value;}
void note(const char *prefix, const char *text) {
    size_t at = 0;
    for (; prefix[at] && at < sizeof native_adsp_text - 1; ++at) native_adsp_text[at] = prefix[at];
    for (size_t i = 0; text[i] && at < sizeof native_adsp_text - 1; ++i) native_adsp_text[at++] = text[i];
    native_adsp_text[at] = 0;
}

Window gSmemW, gMutex, gIpcc, gAoss, gRsc;
QcomSmem gSmem;
QcomSmemPartition gPart;
QcomSmp2p gP2p;
QcomQmp gQmp;
QcomGlink gGlink;
bool gGlinkStarted;
QcomRscLayout gLayout;
uint32_t gRscIrqBits;
volatile uint32_t gPending, gRscDone;
constexpr uint32_t kStopWithFirmwareRetained = 2;
uint32_t stopRequested, watchdogToken;
static bool stopHandshakeSelected, stopHandshakeAttempted, pasStopSelected;

// ---- clients ----
struct Message {uint32_t length; uint8_t data[SHENG_ADSP_MAX_MESSAGE];};
}  // namespace
extern "C" {volatile int32_t native_adsp_audio[8]; volatile uint32_t native_adsp_rsc[16];}
struct ShengAdspChannel {
    char name[QCOM_GLINK_NAME];
    uint32_t intent_size, intent_count;
    int initiator;
    ShengAdspClient client;
    void *context;
    uint8_t *storage;
    QcomGlinkChannel *glink;
    Message *queue;  // kQueue slots
    uint32_t head, count;
};
namespace {
ShengAdspChannel gClients[kClients];
uint32_t gClientCount;
IOLock *gClientLock;

void wake(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gPending);
}

// ---- interrupts: acknowledge, record, wake ----
void rscIrq(void *) {
    const uint32_t status = rd(gRsc, kRscTcs + gLayout.irq_status) & gRscIrqBits;
    if (!status) return;
    wr(gRsc, kRscTcs + gLayout.irq_clear, status);
    native_adsp_rsc[14] |= status;
    __atomic_fetch_or(&gRscDone, status, __ATOMIC_RELEASE);
    native_adsp_stats[15] = native_adsp_stats[15] + (1 << 16);
    wake(kEvRsc);
}

// Waits for an event up to ms milliseconds; returns the event bits (0: the deadline passed).
uint32_t waitEvents(uint32_t ms) {
    // XNU8796 has no ArmCpu SPI attach hook in this lane. Poll only our
    // shared-memory state and TCS completion; leave IPCC receive ownership.
    IOSleep(ms > 2 ? 2 : ms ? ms : 1);
    if (gRscIrqBits && (rd(gRsc, kRscTcs + gLayout.irq_status) & gRscIrqBits)) rscIrq(nullptr);
    return __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL) | kEvSmp2p | kEvGlink | kEvAop;
}

void ring(uint32_t client, uint32_t signal) {wr(gIpcc, QCOM_IPCC_SEND, qcom_ipcc_id(client, signal));}
void kickAop(void *) {ring(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP);}
void kickGlink(void *) {ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP);}
void kickSmp2p() {ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P);}

// ---- SMEM helpers (allocation under the TCSR hardware mutex) ----
bool lockSmem() {
    // The mutex is held only for the few writes of one allocation by whichever processor has it; it is tried a bounded number of times.
    for (unsigned i = 0; i < 1000; ++i) {
        wr(gMutex, 0, 1);
        if (rd(gMutex, 0) == 1) return true;
        IODelay(10);
    }
    return false;
}
void unlockSmem() {wr(gMutex, 0, 0);}
int allocItem(uint16_t item, uint32_t size) {
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&gSmem, &gPart, item, size);
    unlockSmem();
    return rc == QcomSmemExists ? 0 : rc;
}
volatile uint8_t *item(uint16_t id, uint32_t *size) {
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(&gSmem, &gPart, id, &at, &bytes) || (at & 3) || at > kSmemSize || bytes > kSmemSize - at) return nullptr;
    if (size) *size = bytes;
    return gSmemW.va + at;
}

__attribute__((minsize,noinline)) void readCrashReason() {
    QcomSmemPartition global;
    uint32_t at = 0, size = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
        qcom_smem_find(&gSmem, &global, kItemCrash, &at, &size) || !size)
        return;
    char text[80];
    size_t n = 0;
    for (; n < sizeof text - 1 && n < size; ++n) {
        const uint64_t offset = at + n;
        uint64_t word = 0;
        if (fuxi_gpu_access(reinterpret_cast<uintptr_t>(gSmemW.va) + (offset & ~3ull), &word, 0, 0)) break;
        const char c = static_cast<char>(word >> (8 * (offset & 3)));
        if (!c) break;
        text[n] = c >= 32 && c < 127 ? c : '.';
    }
    text[n] = 0;
    if (n) note("crash: ", text);
}

// ---- the survey (sheng-adsp=1 and the first step of 2): reads only ----
__attribute__((minsize,noinline)) void survey() {
    int32_t bits = 0;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart)) {
        bits |= 1 << 8;
        const uint16_t ids[5] = {kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx};
        for (unsigned i = 0; i < 5; ++i) if (item(ids[i], nullptr)) bits |= 1 << i;
    }
    QcomSmemPartition global;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global)) bits |= 1 << 9;
    native_adsp_stats[4] = bits;
    native_adsp_stats[3] = -1;
    uint32_t inboundBytes = 0;
    if (volatile uint8_t *in = item(kItemIn, &inboundBytes); in && inboundBytes >= QCOM_SMP2P_ITEM_BYTES) {
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(in);
        view.local_pid = 0; view.remote_pid = kRemotePid;
        const int index = qcom_smp2p_check_in(view.in, 0, kRemotePid) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
        if (index >= 0) native_adsp_stats[3] = (int32_t)qcom_smp2p_in_value(&view, index);
    }
    const uint32_t up = 0xffff;
    native_adsp_stats[5] = (rd(gAoss, 0) == 0x4d41494cu ? 1 : 0) << 12 | (rd(gAoss, 0xc) == up) << 8 | (rd(gAoss, 0x24) == up) << 9 |
                           (rd(gAoss, 0x14) == up) << 10 | (rd(gAoss, 0x2c) == up) << 11;
    native_adsp_stats[6] = (int32_t)rd(gRsc, 0);
    readCrashReason();
}

void service(uint32_t bits);

// ---- RPMh proxy votes ----
__attribute__((minsize,noinline)) bool readCmdDb(uint8_t *copy) {
    Window db = {};
    if (!mapWindow(db, kCmdDb, kCmdDbSize)) return false;
    for (uint64_t i = 0; i < kCmdDbSize && !mmioFault; i += 4) {const uint32_t w = rd(db, i); memcpy(copy + i, &w, 4);}
    unmap(db);
    return !mmioFault;
}
QcomRpmhResource gLcx, gLmx;
int gTcs = -1;

// Votes both rails to the given ARC index pair through active TCS 1 and waits up to 100 ms for its done interrupt. The active TCSs are 0
// to 2 (tcs-config lists the active type first); the WiFi bring-up sends through TCS 0, so the two never share one. A request whose done
// interrupt is not seen still counts (bit 15 of [15]): the WiFi rails show such requests take effect.
int vote(uint32_t lcx, uint32_t lmx) {
    if (gTcs < 0) {
#if defined(XIGUA_AUDIO_MAINLINE) && XIGUA_AUDIO_MAINLINE
        gTcs = 2; // Wi-Fi owns0, MPSS owns1; amplifier follows this completed handover.
#else
        gTcs = 1;
#endif
        gRscIrqBits = 1u << gTcs;
        // Completion is polled; do not enable an unhandled RSC interrupt.
    }
    const uint32_t addresses[2] = {gLcx.address, gLmx.address}, values[2] = {lcx, lmx};
    QcomRpmhWrite writes[16];
    const unsigned n = qcom_rpmh_active_request(&gLayout, (unsigned)gTcs, addresses, values, 2, writes, 16);
    if (!n) return -22;
    const uint32_t block = kRscTcs + gLayout.tcs_stride * (unsigned)gTcs;
    if (!(rd(gRsc, block + gLayout.status) & 1) ||
        (rd(gRsc, kRscTcs + gLayout.irq_status) & gRscIrqBits) || mmioFault)
        return -EBUSY;
    const uint32_t irqPrior = rd(gRsc, kRscTcs);
    native_adsp_rsc[0] = irqPrior;
    native_adsp_rsc[14] = 0;
    wr(gRsc, kRscTcs, irqPrior | gRscIrqBits);
    __atomic_store_n(&gRscDone, 0, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < n; ++i) wr(gRsc, kRscTcs + writes[i].offset, writes[i].value);
    uint64_t deadline;
    clock_interval_to_deadline(100, kMillisecondScale, &deadline);
    while (!(__atomic_load_n(&gRscDone, __ATOMIC_ACQUIRE) & gRscIrqBits) && mach_absolute_time() < deadline) service(waitEvents(20));
    bool done = (__atomic_load_n(&gRscDone, __ATOMIC_ACQUIRE) & gRscIrqBits) != 0;
    if (!done && (rd(gRsc, kRscTcs + gLayout.irq_status) & gRscIrqBits)) done = true;  // one look in case the line is not ours
    native_adsp_rsc[1] = rd(gRsc, kRscTcs);
    native_adsp_rsc[2] = rd(gRsc, kRscTcs + gLayout.irq_status);
    native_adsp_rsc[3] = rd(gRsc, block + gLayout.control);
    native_adsp_rsc[4] = rd(gRsc, block + gLayout.status);
    native_adsp_rsc[5] = rd(gRsc, block + gLayout.cmd_enable);
    native_adsp_rsc[6] = rd(gRsc, block + gLayout.cmd_data + 4);
    native_adsp_rsc[7] = rd(gRsc, block + gLayout.cmd_stride + gLayout.cmd_data + 4);
    native_adsp_rsc[8] = rd(gRsc, block + gLayout.cmd_addr);
    native_adsp_rsc[9] = rd(gRsc, block + gLayout.cmd_data);
    native_adsp_rsc[10] = rd(gRsc, block + gLayout.cmd_stride + gLayout.cmd_addr);
    native_adsp_rsc[11] = rd(gRsc, block + gLayout.cmd_stride + gLayout.cmd_data);
    native_adsp_rsc[13] = done;
    native_adsp_rsc[15] = gTcs;
    const unsigned m = qcom_rpmh_finish(&gLayout, (unsigned)gTcs, writes, 16);
    for (unsigned i = 0; i < m; ++i) wr(gRsc, kRscTcs + writes[i].offset, writes[i].value);
    wr(gRsc, kRscTcs, (rd(gRsc, kRscTcs) & ~gRscIrqBits) | (irqPrior & gRscIrqBits));
    native_adsp_stats[15] = (native_adsp_stats[15] & ~0xffff) | (int32_t)(lcx | lmx << 8 | (done ? 0 : 1u << 15));
    return done && !mmioFault ? 0 : -60;
}

// ---- secure world calls ----
struct ScmResult {int64_t x0; uint64_t x1;};
ScmResult scm(uint32_t command, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c) {
    ScmResult result = {-1, 0};
    for (unsigned busy = 0; busy < 20; ++busy) {
        uint64_t function = qcom_scm_fn(QCOM_SCM_SVC_PIL, command), session = 0;
        unsigned resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = function, x1 __asm__("x1") = arginfo, x2 __asm__("x2") = a, x3 __asm__("x3") = b,
                              x4 __asm__("x4") = c, x5 __asm__("x5") = 0, x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            result = {(int64_t)x0, x1};
            if ((int64_t)x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000) break;
            function = QCOM_SCM_INTERRUPTED;  // resume the interrupted call in its session
            session = x6;
        }
        if (result.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    native_adsp_stats[13] = (int32_t)result.x0;
    native_adsp_stats[14] = (int32_t)result.x1;
    return result;
}
bool scmOk(const ScmResult &r) {return r.x0 == 0 && r.x1 == 0;}

void cleanToPoc(const void *start, size_t length) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1); a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// ---- a firmware image: parsed from its file, metadata handed over, segments written into the carveout ----
struct Image {  // plain data, zero at start: the two live in static storage (a few KiB of header table each, kept off the stack)
    XiguaAdspFirmware27 firmware;
    QcomMdtImage mdt;
    IOBufferMemoryDescriptor *meta;
    bool prepared;
    bool pasIssued;
    bool resetConfirmed;
};
Image gDtbImage, gAdspImage;
void release(Image &image) {
    xigua27_adsp_firmware_release(&image.firmware);
    if (image.meta && (!image.pasIssued || image.resetConfirmed)) {
        if (image.prepared) image.meta->complete();
        image.meta->release();
        image.prepared = false;
        image.meta = nullptr;
    }
}
__attribute__((minsize,noinline)) int openImage(Image &image, unsigned which) {
    const int rc = xigua27_adsp_firmware_load(which, &image.firmware);
    if (rc) return rc;
    return qcom_mdt_parse(&image.mdt, image.firmware.size,
                          xigua27_adsp_firmware_read, &image.firmware) ? EFTYPE : 0;
}
// init_image with the metadata in physically contiguous memory, then the memory setup of a relocatable image.
__attribute__((minsize,noinline)) int authenticateHeader(Image &image, uint32_t pas, uint64_t base) {
    const uint64_t bytes = qcom_mdt_metadata_size(&image.mdt);
    image.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, bytes,
                                                                 0xfffffffffffff000ull);
    if (!image.meta || image.meta->prepare() != kIOReturnSuccess) return -12;
    image.prepared = true;
    uint8_t *va = static_cast<uint8_t *>(image.meta->getBytesNoCopy());
    if (qcom_mdt_metadata(&image.mdt, xigua27_adsp_firmware_read, &image.firmware, va, bytes)) return -5;
    cleanToPoc(va, bytes);
    const uint64_t phys = image.meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    image.pasIssued = true;
    resetRequested = true;
    if (!scmOk(scm(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), pas, phys, 0))) return -1;
    if (image.mdt.relocatable &&
        !scmOk(scm(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), pas, base, qcom_mdt_span(&image.mdt))))
        return -2;
    return 0;
}
// Qualcomm's carveout is mapped as device memory in this XNU. Ordinary
// bzero can issue DC ZVA and fault even when the address is aligned.
int writeCarveout(const Window &region, uint64_t offset, const uint8_t *bytes, uint64_t length) {
    if (offset > region.bytes || length > region.bytes - offset) return EINVAL;
    while (length) {
        const uint64_t aligned = offset & ~7ULL;
        const size_t skip = offset & 7;
        const size_t count = length < 8 - skip ? static_cast<size_t>(length) : 8 - skip;
        if (aligned > region.bytes - 8) return EINVAL;
        const uintptr_t target = reinterpret_cast<uintptr_t>(region.va) + aligned;
        uint64_t word = 0;
        if (count != sizeof(word)) {
            if (fuxi_gpu_access(target, &word, 0, 1)) return EFAULT;
            auto *part = reinterpret_cast<uint8_t *>(&word) + skip;
            for (size_t i = 0; i < count; ++i) part[i] = bytes ? bytes[i] : 0;
        } else if (bytes) {
            memcpy(&word, bytes, sizeof(word));
        }
        if (fuxi_gpu_access(target, &word, 1, 1)) return EFAULT;
        if (bytes) bytes += count;
        offset += count;
        length -= count;
    }
    return 0;
}
__attribute__((minsize,noinline)) int loadSegments(Image &image, uint64_t base, uint64_t size) {
    Window region = {};
    if (!mapWindow(region, base, size, kIOMapWriteCombineCache)) return ENOMEM;
    constexpr uint64_t chunk = 256 * 1024;
    int result = 0;
    for (unsigned i = 0; !result && i < image.mdt.count; ++i) {
        const QcomMdtSegment &segment = image.mdt.segment[i];
        if (!segment.load) continue;
        uint64_t destination = 0;
        if (qcom_mdt_place(&image.mdt, i, base, size, &destination) ||
            (segment.file_size && (segment.file_offset > image.firmware.size ||
             segment.file_size > image.firmware.size - segment.file_offset)) ||
            segment.file_size > segment.memory_size) {
            result = EFTYPE;
            break;
        }
        for (uint64_t offset = 0; !result && offset < segment.memory_size;) {
            const bool file = offset < segment.file_size;
            const uint64_t remaining = (file ? segment.file_size : segment.memory_size) - offset;
            const uint64_t count = remaining < chunk ? remaining : chunk;
            const uint8_t *bytes = file ? image.firmware.data + segment.file_offset + offset : nullptr;
            result = writeCarveout(region, destination + offset, bytes, count);
            if (!result) result = xigua27_runtime_phase_heartbeat(watchdogToken);
            if (!result && __atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE)) result = ECANCELED;
            offset += count;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    unmap(region);
    return result;
}

// ---- events ----
uint32_t gSlave;
bool gHandedOver;
void serviceSmp2p() {
    if (!gP2p.in) {
        uint32_t bytes = 0;
        if (volatile uint8_t *in = item(kItemIn, &bytes); in && bytes >= QCOM_SMP2P_ITEM_BYTES) gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
        else return;
    }
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed)) kickSmp2p();
    gSlave = value;
    native_adsp_stats[3] = (int32_t)value;
    if ((changed & value & kFatal)) readCrashReason();
    if ((value & kHandover) && !gHandedOver) {
        gHandedOver = true;
        const int released = vote(0, 0);  // the DSP holds its own votes now
#if defined(XIGUA_AUDIO_MAINLINE) && XIGUA_AUDIO_MAINLINE
        // Do not let this thread consume the amplifier's later TCS2 completion.
        gRscIrqBits = 0;
#endif
        if (!released) __atomic_store_n(&xigua_audio_adsp_proxy_ready, 1u, __ATOMIC_RELEASE);
    }
}

void applyClients();
void pumpSends();
void serviceGlink() {
    if (!gGlinkStarted) return;
    if (!gGlink.rx.data) {
        uint32_t size = 0;
        if (volatile uint8_t *rx = item(kItemGlinkRx, &size)) qcom_glink_set_rx(&gGlink, rx, size);
    }
    qcom_glink_poll(&gGlink);
    pumpSends();
    uint32_t up = 0;
    for (unsigned i = 0; i < gClientCount; ++i) if (gClients[i].glink && gClients[i].glink->up) up |= 1u << i;
    native_adsp_stats[9] = (int32_t)gGlink.rx_messages;
    native_adsp_stats[10] = (int32_t)gGlink.tx_messages;
    native_adsp_stats[11] = (int32_t)(up | (uint32_t)gGlink.version_agreed << 14 | (uint32_t)gGlink.broken << 15);
    native_adsp_stats[12] = (int32_t)gGlink.unknown_opens;
    if (gGlink.unknown_opens && strncmp(native_adsp_text, "crash: ", 7)) note("open: ", gGlink.unknown_names);
    if (gGlink.version_agreed && native_adsp_stats[0] >= StReady && native_adsp_stats[0] < StGlink) stage(StGlink);
    if (up && native_adsp_stats[0] >= StGlink) stage(StChannel);
}
void service(uint32_t bits) {
    if (bits & kEvAop) qcom_qmp_step(&gQmp);
    if (bits & (kEvSmp2p | kEvGlink)) serviceSmp2p();
    if (bits & (kEvGlink | kEvSend)) {applyClients(); serviceGlink();}
}
// Runs events until done() holds or ms pass; returns done().
template <typename F> bool waitUntil(uint32_t ms, F done) {
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!done()) {
        if (mmioFault || __atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE)) return false;
        const uint64_t now = mach_absolute_time();
        if (now >= deadline) return done();
        uint64_t left = 0;
        absolutetime_to_nanoseconds(deadline - now, &left);
        service(waitEvents((uint32_t)(left / 1000000) + 1));
    }
    return true;
}

// ---- client glue (DSP thread side) ----
void clientState(void *context, QcomGlinkChannel *, int up) {
    ShengAdspChannel *c = static_cast<ShengAdspChannel *>(context);
    if (c->client.state) c->client.state(c->context, up);
}
void clientReceive(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    ShengAdspChannel *c = static_cast<ShengAdspChannel *>(context);
    if (c->client.receive) c->client.receive(c->context, data, length);
}
void applyClients() {
    if (!gGlinkStarted) return;
    const QcomGlinkClient glue = {clientState, clientReceive};
    IOLockLock(gClientLock);
    for (unsigned i = 0; i < gClientCount; ++i) {
        ShengAdspChannel &c = gClients[i];
        if (!c.glink) c.glink = qcom_glink_channel(&gGlink, c.name, c.intent_size, c.intent_count, c.storage, &glue, &c, c.initiator);
    }
    IOLockUnlock(gClientLock);
}
// The audio channel's send state, for the log: [0] sent, [1] deferred (no intent or FIFO room), [2] refused otherwise, [3] queued now,
// [4] intent asked (0/1), [5] valid remote intents, [6] the largest remote intent, [7] the last deferred length
void noteChannel(const ShengAdspChannel &c, int rc, uint32_t length) {
    if (strcmp(c.name, "adsp_apps")) return;
    if (rc == QcomGlinkOk) native_adsp_audio[0] = native_adsp_audio[0] + 1;
    else if (rc == QcomGlinkAgain) {native_adsp_audio[1] = native_adsp_audio[1] + 1; native_adsp_audio[7] = (int32_t)length;}
    else native_adsp_audio[2] = native_adsp_audio[2] + 1;
    native_adsp_audio[3] = (int32_t)c.count;
    native_adsp_audio[4] = c.glink->intent_asked;
    int32_t valid = 0, largest = 0;
    for (unsigned k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k)
        if (c.glink->remote[k].valid) {++valid; if ((int32_t)c.glink->remote[k].size > largest) largest = (int32_t)c.glink->remote[k].size;}
    native_adsp_audio[5] = valid;
    native_adsp_audio[6] = largest;
}
void pumpSends() {
    for (unsigned i = 0; i < gClientCount; ++i) {
        ShengAdspChannel &c = gClients[i];
        if (!c.glink || !c.glink->up) continue;
        for (;;) {
            IOLockLock(gClientLock);
            if (!c.count) {IOLockUnlock(gClientLock); break;}
            Message *m = &c.queue[c.head];
            IOLockUnlock(gClientLock);
            // Only this thread takes messages off the queue, so m stays valid while the lock is dropped for the send.
            const int rc = qcom_glink_send(&gGlink, c.glink, m->data, m->length);
            noteChannel(c, rc, m->length);
            if (rc != QcomGlinkOk) break;
            IOLockLock(gClientLock);
            c.head = (c.head + 1) % kQueue;
            c.count--;
            IOLockUnlock(gClientLock);
        }
    }
}

// ---- the bring-up ----
bool attachIrqs() {
    Window gic = {};
    if (!mapWindow(gic, 0x17100000, 0x4000)) {fail(StDoorbells, -12); return false;}
    native_adsp_rsc[12] = rd(gic, 0x100 + ((32 + kSpiRsc) / 32) * 4);
    unmap(gic);
    // The local RSC completion IRQ must be enabled to latch completion. Its
    // GIC SPI stays masked in this polling lane; never steal an enabled SPI.
    if (mmioFault || (native_adsp_rsc[12] & (1u << ((32 + kSpiRsc) % 32)))) {fail(StDoorbells, -16); return false;}
    native_adsp_stats[15] |= 1u << 30;
    return true;
}

bool resetImage(Image &image, uint32_t pas) {
    if (!scmOk(scm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), pas, 0, 0)))
        return false;
    image.resetConfirmed = true;
    return true;
}
__attribute__((minsize,noinline)) void shutdownImage(Image &image, uint32_t pas) {
    if (!image.pasIssued) return;
    if (scmOk(scm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), pas, 0, 0))) {
        image.pasIssued = false;
        release(image);
    } else {
        uncertainShutdown = true;
    }
}
#include "XiguaAdspStopHandshake.inc"

__attribute__((minsize,noinline)) void shutdownDsp(bool dtb, bool adsp) {
    // A selected runtime failure has no qualified live PAS stop path.
    // Once the DSP has run, an error leaves firmware/ownership intact for
    // the scheduled SoC reset instead of entering an unconfirmed shutdown.
    if (stopHandshakeSelected && gAdspImage.resetConfirmed &&
        __atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE) != kStopWithFirmwareRetained) {
        __atomic_store_n(&stopRequested, kStopWithFirmwareRetained, __ATOMIC_RELEASE);
        uncertainShutdown = true;
        IOLog("XIGUA27 ADSP-RETAIN: stage=%d reason=unconfirmed_runtime_stop pas_shutdown=0\n", native_adsp_stats[0]);
        return;
    }
    if (__atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE) == kStopWithFirmwareRetained) {
        if (adsp && stopHandshakeSelected && !stopHandshakeAttempted && gAdspImage.resetConfirmed &&
            !uncertainShutdown && native_adsp_stats[0] >= StChannel) {
            stopHandshakeAttempted = true;
            const int result = stopHandshakeOnly();
            if (result) uncertainShutdown = true;
            if (!result && pasStopSelected) {
                const bool owned = gAdspImage.pasIssued && gDtbImage.pasIssued && gDtbImage.resetConfirmed;
                if (owned) {
                    shutdownImage(gAdspImage, kPasAdsp);
                    if (!gAdspImage.pasIssued) shutdownImage(gDtbImage, kPasDtb);
                } else uncertainShutdown = true;
                const bool complete = owned && !gAdspImage.pasIssued && !gDtbImage.pasIssued && !uncertainShutdown;
                if (!complete) uncertainShutdown = true;
                else __atomic_store_n(&native_adsp_stats[0], int32_t(StStopped), __ATOMIC_RELEASE);
                IOLog("XIGUA27 ADSP-PAS: attempted=%u adsp_stopped=%u dtb_stopped=%u complete=%u owners_retained=1 epoch_stage=%u\n",
                      unsigned(owned), unsigned(!gAdspImage.pasIssued), unsigned(!gDtbImage.pasIssued), unsigned(complete), unsigned(native_adsp_stats[0]));
            }
        }
        return; // Software transport/resources stay retained until reset, including after selected PAS.
    }
    if (adsp) shutdownImage(gAdspImage, kPasAdsp);
    if (dtb) shutdownImage(gDtbImage, kPasDtb);
}

bool start() {
    Image &dtb = gDtbImage, &adsp = gAdspImage;
    int rc = openImage(dtb, 0);
    if (!rc) rc = openImage(adsp, 1);
    if (!rc) rc = xigua27_runtime_phase_heartbeat(watchdogToken);
    if (rc) {fail(StFirmware, rc); release(dtb); release(adsp); return false;}
    native_adsp_stats[7] = static_cast<int32_t>(adsp.firmware.size >> 10);
    stage(StFirmware);
    for (unsigned imageIndex = 0; imageIndex < 2; ++imageIndex) {
        Image &im = imageIndex ? adsp : dtb;
        for (unsigned i = 0; i < im.mdt.count; ++i) {
            uint64_t offset;
            if (im.mdt.segment[i].load && qcom_mdt_place(&im.mdt, i,
                imageIndex ? kAdspBase : kDtbBase, imageIndex ? kAdspSize : kDtbSize, &offset)) {
                fail(StFirmware, -7); release(dtb); release(adsp); return false;
            }
        }
    }
    if (native_adsp_stats[3] > 0) {fail(StFirmware, -114); release(dtb); release(adsp); return false;}  // running already: left alone

    // Our SMP2P item, before the DSP starts (it looks for it at boot).
    if ((rc = allocItem(kItemOut, QCOM_SMP2P_ITEM_BYTES))) {fail(StSmp2p, rc); release(dtb); release(adsp); return false;}
    qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(item(kItemOut, nullptr)), 0, kRemotePid);
    if (qcom_smp2p_add_entry(&gP2p, "master-kernel") < 0) {
        fail(StSmp2p, EIO); release(dtb); release(adsp); return false;
    }
    stage(StSmp2p);
    if (!attachIrqs()) {release(dtb); release(adsp); return false;}
    kickSmp2p();
    stage(StDoorbells);

    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAoss.va), 0x400, kickAop, nullptr);
    for (int phase = 0; phase < 4 && qcom_qmp_step(&gQmp) > 0 && gQmp.state != QcomQmpOpen; ++phase)
        waitUntil(1000, [] {return qcom_qmp_step(&gQmp) == QcomQmpOpen || gQmp.state < 0;});
    native_adsp_stats[5] = (native_adsp_stats[5] & ~0xff) | (gQmp.state & 0xff);
    if (gQmp.state != QcomQmpOpen) {fail(StLoadState, gQmp.state); release(dtb); release(adsp); return false;}
    qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: adsp, val: on}");
    if (!waitUntil(1000, [] {return qcom_qmp_step(&gQmp) == QcomQmpOpen;})) {
        qcom_qmp_abandon(&gQmp);
        fail(StLoadState, -60); release(dtb); release(adsp); return false;
    }
    stage(StLoadState);

    static uint8_t db[kCmdDbSize];
    uint32_t lcx = 0, lmx = 0;
    if (!readCmdDb(db) || qcom_cmd_db_find(db, sizeof db, "lcx.lvl", &gLcx) || qcom_cmd_db_find(db, sizeof db, "lmx.lvl", &gLmx) ||
        qcom_rpmh_level_index(&gLcx, 0xffffffffu, &lcx) || qcom_rpmh_level_index(&gLmx, 0xffffffffu, &lmx)) {
        fail(StRails, -2); release(dtb); release(adsp); return false;
    }
    if ((rc = vote(lcx, lmx))) {fail(StRails, rc); release(dtb); release(adsp); return false;}
    stage(StRails);

    // The DSP's devicetree image first, as its own authenticated image, then the DSP image.
    if ((rc = authenticateHeader(dtb, kPasDtb, kDtbBase)) || (rc = loadSegments(dtb, kDtbBase, kDtbSize)) ||
        (rc = resetImage(dtb, kPasDtb) ? 0 : -3)) {
        fail(StDtb, rc); vote(0, 0); release(dtb); release(adsp); return false;
    }
    stage(StDtb);
    if ((rc = authenticateHeader(adsp, kPasAdsp, kAdspBase)) || (rc = loadSegments(adsp, kAdspBase, kAdspSize))) {
        fail(StLoaded, rc); shutdownDsp(true, false); vote(0, 0); release(dtb); release(adsp); return false;
    }
    stage(StLoaded);
    const uint64_t began = mach_absolute_time();
    if (!resetImage(adsp, kPasAdsp)) {
        fail(StStarted, -3); shutdownDsp(true, false); vote(0, 0); release(dtb); release(adsp); return false;
    }
    stage(StStarted);
    const bool ready = waitUntil(5000, [] {return (gSlave & (kReady | kFatal)) != 0;});
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    native_adsp_stats[8] = (int32_t)(ns / 1000000);
    release(dtb);
    release(adsp);  // the metadata may go once the images are authenticated
    if (!ready || (gSlave & kFatal)) {
        readCrashReason();
        fail(StReady, ready ? -5 : -60);
        shutdownDsp(true, true);
        if (!gHandedOver && __atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE) != kStopWithFirmwareRetained) vote(0, 0);
        return false;
    }
    stage(StReady);
    return true;
}

bool startGlink() {
    int rc = allocItem(kItemGlinkDesc, 32);
    if (!rc) rc = allocItem(kItemGlinkTx, kGlinkFifo);
    uint32_t size = 0;
    volatile uint8_t *desc = item(kItemGlinkDesc, nullptr), *txf = item(kItemGlinkTx, &size);
    if (rc || !desc || !txf) {fail(StGlink, rc ? rc : -2); return false;}
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    // Descriptor words: our FIFO's tail and head, then the DSP's FIFO's tail and head.
    const QcomGlinkFifo tx = {&d[1], &d[0], txf, size}, rx = {&d[3], &d[2], nullptr, 0};
    qcom_glink_init(&gGlink, tx, rx, kickGlink, nullptr);
    gGlinkStarted = true;
    applyClients();
    serviceGlink();
    return true;
}

void adspRun(void) {
    thread_set_thread_name(current_thread(), "sheng-adsp");
    if (!mapWindow(gSmemW, kSmem, kSmemSize) || !mapWindow(gMutex, kMutex, 0x1000) || !mapWindow(gIpcc, kIpcc, 0x1000) ||
        !mapWindow(gAoss, kAoss, 0x1000) || !mapWindow(gRsc, kRscDrv, 0x10000)) {
        fail(StMapped, -12);
        return;
    }
    gSmem = {gSmemW.va, (uint32_t)kSmemSize};
    gLayout = qcom_rsc_layout(rd(gRsc, 0));
    stage(StMapped);
    survey();
    stage(StSurveyed);
    if (mmioFault || !(native_adsp_stats[4] & (1 << 8))) {fail(StSurveyed, -2); return;}
    const bool started = start();
    if (stopHandshakeSelected) IOLog("XIGUA27 ADSP-BOOT: point=after_start success=%u\n", unsigned(started));
    if (!started) return;
    if (!startGlink()) {shutdownDsp(true, true); return;}
    if (xigua27_runtime_phase_end(watchdogToken)) {
        fail(StGlink, ETIMEDOUT);
        shutdownDsp(true, true);
        return;
    }
    watchdogToken = 0;
    // From here on the thread only answers doorbells and client sends; with nothing pending it sleeps without a deadline, except while
    // a send waits for an intent or FIFO room (then it looks again every second).
    while (!__atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE) &&
           !mmioFault && !(gSlave & kFatal) && !gGlink.broken) {
        bool pending = false;
        for (unsigned i = 0; i < gClientCount; ++i) pending |= gClients[i].count != 0;
        service(waitEvents(pending ? 1000 : 3600u * 1000u) | (pending ? kEvSend : 0));
    }
    for (unsigned i = 0; i < gClientCount; ++i) if (gClients[i].client.state) gClients[i].client.state(gClients[i].context, 0);
    shutdownDsp(true, true);
}
void adspThread(void *, wait_result_t) {
    int status = xigua27_coprocessor_begin(3);
    if (!status) {
        status = xigua27_runtime_phase_begin("adsp", 30000, &watchdogToken);
        if (!status) {
            adspRun();
            if (!uncertainShutdown) shutdownDsp(true, true);
        }
        if (watchdogToken) (void)xigua27_runtime_phase_end(watchdogToken);
        // Keep ownership until reset when firmware or RPMh state may remain.
        if (__atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE) != kStopWithFirmwareRetained &&
            !resetRequested && !mmioFault && gQmp.state == 0)
            (void)xigua27_coprocessor_end(3);
    }
    if (status) fail(StMapped, status);
    unmap(gSmemW); unmap(gMutex); unmap(gIpcc); unmap(gAoss); unmap(gRsc);
    const bool retained = __atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE) == kStopWithFirmwareRetained;
    const uint32_t result = 1u | (mmioFault ? 2u : 0u) | (uncertainShutdown ? 4u : 0u) | (retained ? 8u : 0u);
    __atomic_store_n(&workerFinished, result, __ATOMIC_RELEASE);
    thread_terminate(current_thread()); thread_block(THREAD_CONTINUE_NULL);
}
}  // namespace

extern "C" ShengAdspChannel *sheng_adsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count, int initiator,
                                                const ShengAdspClient *client, void *context) {
    if (!gClientLock || !name || strnlen(name, QCOM_GLINK_NAME) >= QCOM_GLINK_NAME || !client || !intent_size || intent_size > 4096 || !intent_count || intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS) return nullptr;
    uint8_t *storage = static_cast<uint8_t *>(IOMallocData((vm_size_t)intent_size * intent_count));
    Message *queue = static_cast<Message *>(IOMallocData(sizeof(Message) * kQueue));
    IOLockLock(gClientLock);
    ShengAdspChannel *c = gClientCount < kClients && storage && queue ? &gClients[gClientCount] : nullptr;
    if (c) {
        bzero(c, sizeof *c);
        strlcpy(c->name, name, sizeof c->name);
        c->intent_size = intent_size; c->intent_count = intent_count; c->initiator = initiator;
        c->client = *client; c->context = context; c->storage = storage; c->queue = queue;
        __atomic_store_n(&gClientCount, gClientCount + 1, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gClientLock);
    if (!c) {
        if (storage) IOFreeData(storage, (vm_size_t)intent_size * intent_count);
        if (queue) IOFreeData(queue, sizeof(Message) * kQueue);
        return nullptr;
    }
    wake(kEvSend);
    return c;
}

extern "C" int sheng_adsp_send(ShengAdspChannel *c, const void *data, uint32_t length) {
    if (!c || !data || !length) return -2;
    if (length > SHENG_ADSP_MAX_MESSAGE) return -1;
    IOLockLock(gClientLock);
    if (c->count == kQueue) {IOLockUnlock(gClientLock); return -1;}
    if (__atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE)) {IOLockUnlock(gClientLock); return -ENOTCONN;}
    Message &m = c->queue[(c->head + c->count) % kQueue];
    memcpy(m.data, data, length);
    m.length = length;
    c->count++;
    IOLockUnlock(gClientLock);
    wake(kEvSend);
    return 0;
}

extern "C" uint32_t xigua27_adsp_finish_status(void) {
    return __atomic_load_n(&workerFinished, __ATOMIC_ACQUIRE);
}

extern "C" void xigua27_adsp_request_stop(void) {
    __atomic_store_n(&stopRequested, 1, __ATOMIC_RELEASE);
    wake(kEvSend);
}

extern "C" void xigua27_adsp_retain_until_reset(void) {
    __atomic_store_n(&stopRequested, kStopWithFirmwareRetained, __ATOMIC_RELEASE);
    wake(kEvSend);
}

extern "C" int xigua27_charger_prepare(void);

__attribute__((minsize,noinline)) extern "C" int xigua27_adsp_start_with_client(int (*prepare)(void)) {
    if (gClientLock) return EALREADY;
    DTEntry chosen;
    const void *property = nullptr;
    unsigned propertyBytes = 0;
    uint32_t selected = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess &&
        SecureDTGetProperty(chosen, "xigua-adsp-stop-handshake", &property, &propertyBytes) == kSuccess &&
        property && propertyBytes == sizeof(selected)) memcpy(&selected, property, sizeof(selected));
    stopHandshakeSelected = selected == 1 || selected == 2;
    pasStopSelected = selected == 2;
    gClientLock = IOLockAlloc();
    if (!gClientLock) return ENOMEM;
    sheng_qrtr_start();
    // Register before the DSP can send its first GLINK OPEN. The receiver
    // discards remote OPENs for channels without a registered consumer.
    if (prepare) {
        const int result = prepare();
        if (result) return result;
    }
    const int charger = xigua27_charger_prepare();
    if (charger) IOLog("XIGUA27 charger: channel registration failed %d\n", charger);
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(adspThread, nullptr, &thread) != KERN_SUCCESS) {
        fail(StMapped, EIO);
        return EIO;
    }
    thread_deallocate(thread);
    return 0;
}

extern "C" int xigua27_adsp_start(void)
{
    return xigua27_adsp_start_with_client(nullptr);
}
