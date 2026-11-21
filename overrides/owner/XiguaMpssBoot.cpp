#include "MainlineStartup.h"
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8550 MPSS cold-start experiment. Follows the pinned stock PAS sequence and
 * the qualified ADSP transport. DMA32/firmware qualification runs before entry.
 * DSM and elevated proxy votes remain reserved until platform reset. */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/task.h>
#include <vm/pmap.h>
#include <vm/memory_types.h>
#include <arm/memory_types.h>
extern "C" ppnum_t pmap_find_phys(pmap_t,addr64_t);
extern "C" unsigned pmap_cache_attributes(ppnum_t);
extern "C" unsigned long gPhysBase,gPhysSize;
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <stdarg.h>
#include "QcomMdt.h"
#include "XiguaModemFirmwareSnapshot.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "QcomGlink.h"
#include "QcomQmp.h"
#include "QcomRpmhTransaction.h"
#include "QcomModemScm.h"
#include "QcomModemQrtr.h"
#include "QcomModem.h"
#include "QcomBaseband.h"
extern "C" int xigua_baseband_data_format_ready(void);
extern "C" void xigua_commcenter_set_sim_source(unsigned);
#include "QcomModemReadiness.h"
#include "QcomModemPdcObserver.h"
#include "QcomModemSmem.h"
#include <pexpert/device_tree.h>
#include "XiguaModemDma.h"
#include "XiguaModemSnapshot.h"
#include "XiguaModemLoad.h"
#include "XiguaModemServices.h"
#include "QcomModemSysmon.h"
#include "XiguaUnattended.h"
#include <pexpert/device_tree.h>
#include <libkern/crypto/sha2.h>
#include "QcomModemTftp.h"
#include "XiguaImsDcmActivation.h"
#include "XiguaModemTftpInputs.h"
extern "C" int xigua_modem_tftp_file_open(unsigned,void **,uint32_t *);
extern "C" int xigua_modem_tftp_file_read(void *,uint64_t,void *,unsigned);
extern "C" void xigua_modem_tftp_file_close(void *);
#if XIGUA_MODEM_RADIO
#include "QcomModemRadio.h"
#include "QcomModemNas.h"
#endif
#if XIGUA_MODEM_RMTFS_SERVICE
#include "QcomModemRmtfs.h"
#include "XiguaModemRmtfsStorage.h"
extern "C" int xigua_rmtfs_nv_verify(void);
extern "C" int xigua_rmtfs_nv_read(unsigned,uint64_t,uint32_t,void *);
#endif
extern "C" int sheng_fw_open(const char *,void **,uint64_t *);
extern "C" int sheng_fw_read(void *,uint64_t,void *,size_t);
extern "C" void sheng_fw_close(void *);
extern "C" unsigned fuxi_gpu_access(uintptr_t,uint64_t *,unsigned,unsigned);
extern "C" uint32_t system_inshutdown;
extern "C" bool xigua_mpss_runtime(void);
namespace {
struct Window { IOMemoryMap *map; uintptr_t va; uint64_t pa; uint32_t bytes; };
Window smem,mutex,ipcc,aoss,rsc,gic;
int32_t stage, failure;
uint64_t fault, written[2];
uint32_t dsm_assigned, votes_retained, slave, ready_ms, glink_up, query_done, query_success;
uint32_t init_ok[2], auth_ok[2], shutdown_ok[2];
uint32_t last_function;
int64_t last_x0;
uint64_t last_x1;
uint32_t failure_function;
int64_t failure_x0;
uint64_t failure_x1;
uint32_t load_step, load_segment, load_chunk;
uint64_t load_offset;
uint32_t locator_requests, locator_answers;
char locator_name[65];
uint32_t sysmon_node,sysmon_port,sysmon_requested,sysmon_response,sysmon_ready,sysmon_ack,stop_ack;
int32_t sysmon_result;
uint16_t sysmon_error;
uint32_t shutdown_attempts[2];
int64_t shutdown_x0[2];
uint64_t shutdown_x1[2];
bool access_failed, scm_pending;
uint64_t deadline, pool_pa;
uintptr_t pool_va;
QcomSmem memory;
QcomSmemPartition partition;
QcomSmp2p p2p;
QcomQmp qmp;
QcomGlink glink;
QcomGlinkChannel *channel;
QcomRpmhResource rails[2];
QcomRpmhResult vote_result;
QmQrtr router;
// The stock IPCRTR channel admits packets up to17408 bytes. Uniform large
// buffers also accept its smaller2048/8192-byte classes without truncation.
uint8_t rx_storage[10*17408];
struct Packet { uint32_t length; uint8_t *bytes; } tx[32];
uint8_t *tftp_tx_storage;
unsigned tx_head, tx_count;
struct Query { uint32_t node,port; int result; uint32_t attempted,complete; QmStatus status; } queries[QmQueryCount];
unsigned current_query = QmQueryCount;
QmReadiness readiness;
QmPdcObserver pdc_observer;
uint32_t pdc_requested;
int32_t pdc_configuration_error;
XiguaModemSnapshot<22272> published;
char formatted[22272];
uint64_t last_publish;
uint64_t glink_tx_stalled_since, glink_tx_reported;
uint32_t watchdog_token;
bool watchdog_failed;
unsigned selected_stage=3;
uint32_t rmtfs_assigned,rmtfs_tested,rmtfs_words;
int64_t rmtfs_x0;
uint64_t rmtfs_x1;
uint32_t rmtfs_advertised,nv_verified,nv_loaded;
#if XIGUA_MODEM_RMTFS_SERVICE
QmRmtfs rmtfs;
QmRmtfsFile rmtfs_files[XIGUA_RMTFS_NV_COUNT];
uint32_t nv_ready,rmtfs_reply_drops;
int32_t rmtfs_init_error;
#endif
#if XIGUA_MODEM_RADIO
// One outstanding command, with a distinct transaction and discovered source.
// Entries0/7 are SETs;1/8 independent mode readbacks;2..6 status queries.
struct RadioCommand {
    uint32_t node,port,sent,complete,mode;
    uint16_t transaction,error;
    QmQuery query;
    int result;
    QmStatus status;
} radio_commands[9];
unsigned current_radio=9;
uint32_t radio_eligible,radio_prior,radio_online,radio_restore_needed,radio_restored;
uint32_t radio_prior_restore_deviation;
struct RadioAttempt { uint32_t elapsed_ms,complete; int result; uint16_t error; } radio_attempts[3];
uint32_t radio_attempt_count;
int radio_error;
#endif
char crash[96];
void publish();
uint64_t ms() { uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(),&ns); return ns/1000000; }
bool stopping() { return watchdog_failed || __atomic_load_n(&system_inshutdown,__ATOMIC_ACQUIRE)!=0 || ms()>=deadline; }
void phase(int s) { stage=s;printf("XIGUA MODEM: cold phase=%d failure=%d load=%u/%u/%llx/%u scm=%x x0=%lld fault=%llx pending=%u\n",s,failure,load_step,load_segment,(unsigned long long)load_offset,load_chunk,last_function,(long long)last_x0,(unsigned long long)fault,scm_pending);publish(); }
int bad(int e) {
    failure=e;failure_function=last_function;failure_x0=last_x0;failure_x1=last_x1;
    phase(-stage);return e;
}
bool map(Window &w,uint64_t pa,uint32_t size,IOOptionBits mode=kIOMapInhibitCache) {
    IODeviceMemory *m=IODeviceMemory::withRange(pa,size);
    w.map=m?m->map(kIOMapAnywhere|mode):nullptr;
    if(m)m->release();w.va=w.map?w.map->getVirtualAddress():0;w.pa=pa;w.bytes=size;
    return w.va!=0;
}
void close(Window &w) { if(w.map)w.map->release();w={}; }
uint32_t rd(const Window &w,uint32_t at) {
    uint64_t value=0;
    if(access_failed || !w.va || (at&3) || at>w.bytes-4 || fuxi_gpu_access(w.va+at,&value,0,0)) {
        if(!access_failed)fault=w.pa+at;access_failed=true;return 0;
    }
    return (uint32_t)value;
}
void wr(const Window &w,uint32_t at,uint32_t value) {
    uint64_t word=value;
    if(access_failed || !w.va || (at&3) || at>w.bytes-4 || fuxi_gpu_access(w.va+at,&word,1,0)) {
        if(!access_failed)fault=w.pa+at;access_failed=true;return;
    }
    __asm__ volatile("dsb sy":::"memory");
}
uint64_t ipa_scm_epoch;
static void ipa_gsi_command_revoke();
struct Scm { int64_t transport; uint64_t result; };
Scm call(uint64_t function,uint64_t info,uint64_t a=0,uint64_t b=0,uint64_t c=0,uint64_t d=0) {
    const uint64_t end=ms()+5000;uint64_t next=function,session=0;Scm result={-1,0};
    if(scm_pending)return result;
    ipa_gsi_command_revoke();++ipa_scm_epoch;last_function=(uint32_t)function;
    for(unsigned attempt=0;attempt<10000;++attempt) {
        register uint64_t x0 __asm__("x0")=next,x1 __asm__("x1")=info,x2 __asm__("x2")=a,x3 __asm__("x3")=b;
        register uint64_t x4 __asm__("x4")=c,x5 __asm__("x5")=d,x6 __asm__("x6")=session,x7 __asm__("x7")=0;
        __asm__ volatile("smc #0":"+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3),"+r"(x4),"+r"(x5),"+r"(x6),"+r"(x7)
                         ::"x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","cc","memory");
        result={(int32_t)x0,x1};last_x0=result.transport;last_x1=x1;
        const QmScmReply reply=qm_scm_reply(x0);
        if(reply==QmScmInterrupted) {
            if(ms()>=end || attempt==9999){scm_pending=true;break;}
            next=1;session=x6;continue;
        }
        if(reply==QmScmWaitQueue) {scm_pending=true;break;}
        if(reply==QmScmBusy && ms()<end){IOSleep(30);next=function;session=0;continue;}
        break;
    }
    return result;
}
bool ok(Scm r) { return r.transport==0 && r.result==0; }
bool available(uint32_t fn) { Scm r=call(0x42000601,1,fn);return r.transport==0 && r.result!=0; }
void ring(unsigned client,unsigned signal) { wr(ipcc,0x0c,(client<<16)|signal); }
void kick(void *) { ring(2,0); }
void aop_kick(void *) { ring(0,0); }
bool lock_smem() {
    for(unsigned i=0;i<1000&&!access_failed;++i){wr(mutex,0,1);if(rd(mutex,0)==1)return true;IODelay(10);}
    return false;
}
int alloc(uint16_t id,uint32_t bytes) {
    if(!lock_smem())return EBUSY;
    int rc=qcom_smem_alloc(&memory,&partition,id,bytes);wr(mutex,0,0);
    return rc==QcomSmemExists?0:rc;
}
volatile uint8_t *item(uint16_t id,uint32_t *length=nullptr) {
    uint32_t at=0,bytes=0;
    if(qcom_smem_find(&memory,&partition,id,&at,&bytes)||(at&3)||at>smem.bytes||bytes>smem.bytes-at)return nullptr;
    if(length)*length=bytes;return reinterpret_cast<volatile uint8_t *>(smem.va+at);
}
void state_poll() {
    if(!p2p.out)return;
    if(!p2p.in){uint32_t bytes;volatile uint8_t *in=item(435,&bytes);if(in&&bytes>=QCOM_SMP2P_ITEM_BYTES)p2p.in=(volatile uint32_t *)in;}
    uint32_t value=0,changed=0;
    if(qcom_smp2p_service(&p2p,"slave-kernel",&value,&changed))ring(2,2);
    slave=value;
}
static bool baseband_nas_trace_enabled();

void read_crash() {
    constexpr uint16_t reason_item = 421;
    QcomSmemPartition global;
    uint32_t at = 0, bytes = 0;
    crash[0] = '\0';
    int result = qcom_smem_partition(&memory, 0xfffe, 0xfffe, &global);
    if (!result) result = qcom_smem_find(&memory, &global, reason_item, &at, &bytes);
    const bool bounded = !result && bytes && !(at & 3) &&
        at <= smem.bytes && bytes <= smem.bytes - at &&
        (((uint64_t)bytes + 3u) & ~3ull) <= smem.bytes - at;
    if (!bounded) {
        if (baseband_nas_trace_enabled())
            printf("XIGUA27 MPSS fatal: SMEM item=%u status=%d bounded=0 bytes=%u\n",
                   reason_item, result, bytes);
        return;
    }
    unsigned used=0;
    while(used+1<sizeof crash && used<bytes) {
        uint32_t word=rd(smem,at+(used&~3u));
        if(access_failed)break;
        char ch=(char)(word>>(8*(used&3u)));
        if(!ch)break;
        crash[used++]=(ch>=32&&ch<127)?ch:'?';
    }
    crash[used]=0;
    if (baseband_nas_trace_enabled())
        printf("XIGUA27 MPSS fatal: SMEM item=%u status=%d bounded=1 bytes=%u reason=%.95s\n",
               reason_item, access_failed ? EIO : 0, bytes, crash);
}
int queue_packet(void *,const uint8_t *data,uint32_t length) {
    if(length>QM_TFTP_PACKET||tx_count==32||!tftp_tx_storage)return -1;
    Packet &p=tx[(tx_head+tx_count)%32];p.length=length;memcpy(p.bytes,data,length);++tx_count;return 0;
}
#if XIGUA_MODEM_RMTFS_SERVICE
int preload_nv() {
    int rc=xigua_rmtfs_nv_verify();if(rc)return rc;nv_verified=1;publish();
    const uint64_t end=ms()+15000;
    for(unsigned i=0;i<XIGUA_RMTFS_NV_COUNT;++i) {
        QmRmtfsFile &f=rmtfs_files[i];f.path=xigua_rmtfs_partitions[i].path;
        f.bytes=xigua_rmtfs_partitions[i].blocks*4096u;
        f.data=(uint8_t *)IOMalloc(f.bytes);if(!f.data)return ENOMEM;
        for(uint32_t at=0;at<f.bytes;) {
            if(stopping()||ms()>=end)return ECANCELED;
            uint32_t n=f.bytes-at<131072?f.bytes-at:131072;
            rc=xigua_rmtfs_nv_read(i,at,n,f.data+at);if(rc)return rc;
            at+=n;nv_loaded+=n;publish();IOSleep(1);
        }
    }
    // RAM shadows live for this finite boot. CLOSE only retires handles, so a
    // later OPEN sees the same volatile writes. No backing-store writer exists.
    nv_ready=1;return 0;
}
int rmtfs_copy(uint32_t offset,void *buffer,size_t bytes,bool to_shared) {
    if(!rmtfs_tested||!buffer||offset>XIGUA_MODEM_RMTFS_BYTES||bytes>XIGUA_MODEM_RMTFS_BYTES-offset)return EINVAL;
    uint8_t *data=(uint8_t *)buffer;size_t at=0,reported=0;
    while(at<bytes) {
        if(stopping())return ECANCELED;
        uintptr_t address=pool_va+XIGUA_MODEM_RMTFS_OFFSET+offset+at;uint64_t word=0;
        if(!(address&7) && bytes-at>=8) {
            if(to_shared)memcpy(&word,data+at,8);
            if(fuxi_gpu_access(address,&word,to_shared?1:0,1))goto failed;
            if(!to_shared)memcpy(data+at,&word,8);
            at+=8;
        } else {
            uintptr_t aligned=address&~(uintptr_t)3;unsigned first=address&3;
            size_t n=4-first;if(n>bytes-at)n=bytes-at;
            if(fuxi_gpu_access(aligned,&word,0,0))goto failed;
            for(unsigned j=0;j<n;++j) {
                unsigned shift=8*(first+j);
                if(to_shared)word=(word&~(UINT64_C(255)<<shift))|((uint64_t)data[at+j]<<shift);
                else data[at+j]=(uint8_t)(word>>shift);
            }
            if(to_shared&&fuxi_gpu_access(aligned,&word,1,0))goto failed;
            at+=n;
        }
        if(at-reported>=65536 || at==bytes) {
            reported=at;
            if(xigua_unattended_phase_heartbeat(watchdog_token)){watchdog_failed=true;return ECANCELED;}
            if(ms()-last_publish>=250){publish();IOSleep(1);}
        }
        continue;
failed:
        fault=pool_pa+XIGUA_MODEM_RMTFS_OFFSET+offset+at;access_failed=true;return EFAULT;
    }
    __asm__ volatile("dsb sy":::"memory");return 0;
}
int rmtfs_read(void *,uint32_t offset,void *to,size_t bytes){return rmtfs_copy(offset,to,bytes,false);}
int rmtfs_write(void *,uint32_t offset,const void *from,size_t bytes){return rmtfs_copy(offset,const_cast<void *>(from),bytes,true);}
void rmtfs_receive(void *,QmQrtr *q,uint32_t port,uint32_t node,uint32_t from,const uint8_t *data,uint32_t bytes) {
    uint8_t response[QM_RMTFS_RESPONSE_MAX];
    const unsigned rejected = rmtfs.rejected;
    size_t n=qm_rmtfs_request(&rmtfs,node,from,data,bytes,response,sizeof response);
    if(n&&qm_router_qrtr_send_data(q,port,node,from,response,(uint32_t)n))++rmtfs_reply_drops;
    static unsigned reports = 0;
    if (reports < 20 && bytes >= 7 && data[3] == 1 && data[4] == 0) {
        static const char miscinfo[] = "/oem/nvbk/miscinfo";
        unsigned name_bytes = bytes >= 10 ? unsigned(data[8]) | (unsigned(data[9]) << 8) : 0;
        const bool known_misc = bytes >= 10 + name_bytes && data[7] == 1 &&
            (name_bytes == sizeof miscinfo || name_bytes == sizeof miscinfo - 1) &&
            memcmp(data + 10, miscinfo, name_bytes) == 0;
        const bool failed = rmtfs.rejected != rejected;
        printf("XIGUA RMTFS open: failed=%u file=%u reason=%u miscinfo=%u nv_loaded=%u\n",
            failed, failed ? UINT32_MAX : rmtfs.last_file, failed ? rmtfs.last_reason : 0,
            known_misc, nv_loaded);
        ++reports;
    }
}
void rmtfs_register() {
    if(selected_stage<5 || !nv_ready || rmtfs_advertised || rmtfs_init_error || !router.hello_received)return;
    QmRmtfsMemory io={rmtfs_read,rmtfs_write,nullptr};
    rmtfs_init_error=qm_rmtfs_init(&rmtfs,rmtfs_files,XIGUA_RMTFS_NV_COUNT,io,router.remote_node,
                                  pool_pa+XIGUA_MODEM_RMTFS_OFFSET,XIGUA_MODEM_RMTFS_BYTES);
    if(!rmtfs_init_error)rmtfs_init_error=qm_router_qrtr_add_service(&router,14,1,0x4002,rmtfs_receive,nullptr);
    rmtfs_advertised=!rmtfs_init_error;publish();
}
#endif
#include "XiguaModemTftp.inc"
#include "XiguaModemIpaFirmware.inc"
#include "XiguaModemIpaBcm.inc"
#include "XiguaModemIpaObserve.inc"
#include "XiguaModemPdc.inc"
#if XIGUA_MODEM_RADIO
#include "XiguaModemNas.inc"
#endif
static bool wds_nas_receive(uint32_t,uint32_t,uint32_t,const uint8_t *,uint32_t);
void port_receive(void *,QmQrtr *,uint32_t local_port,uint32_t node,uint32_t port,const uint8_t *data,uint32_t length) {
    if(sysmon_requested && node==sysmon_node && port==sysmon_port) {
        int rc=qm_sysmon_shutdown_reply(0x7001,data,length,&sysmon_error);
        if(rc==QmSysmonReady)sysmon_ready=1;
        else if(rc!=QmSysmonUnrelated){sysmon_response=1;sysmon_result=rc;}
        return;
    }
#if XIGUA_MODEM_RADIO
    if(wds_nas_receive(local_port,node,port,data,length))return;
    if(nas_receive(local_port,node,port,data,length))return;
    if(current_radio<9) {
        RadioCommand &r=radio_commands[current_radio];
        if(!r.sent||r.complete||r.node!=node||r.port!=port)return;
        int rc=r.query==QmQueryCount?qm_radio_mode_reply(r.transaction,data,length,&r.error):
            qm_response(r.query,r.transaction,data,length,&r.status);
        if(rc==QmUnrelated)return;
        if(r.query!=QmQueryCount)r.error=r.status.error;
        r.result=rc;r.complete=1;return;
    }
#endif
    if(qm_pdc_observer_receive(&pdc_observer,local_port,node,port,data,length,ms()))return;
    if(qm_readiness_receive(&readiness,local_port,node,port,data,length,ms()))return;
    if(current_query>=QmQueryCount)return;
    Query &q=queries[current_query];
    if(!q.attempted||q.complete||q.node!=node||q.port!=port)return;
    int rc=qm_response((QmQuery)current_query,(uint16_t)(100+current_query),data,length,&q.status);
    if(rc==QmUnrelated)return;
    q.result=rc;q.complete=1;query_done=query_done+1;if(!rc)query_success=query_success+1;
}
void locator(void *,QmQrtr *q,uint32_t port,uint32_t node,uint32_t from,const uint8_t *data,uint32_t length) {
    ++locator_requests;
    QmQrtrQmiMessage message;uint32_t size=0;
    if(!qm_router_qmi_parse(data,length,&message)) {
        const uint8_t *name=qm_router_qmi_tlv(&message,1,&size);
        if(name){unsigned n=size<sizeof locator_name-1?size:sizeof locator_name-1;
            for(unsigned i=0;i<n;++i)locator_name[i]=(name[i]>=32&&name[i]<127)?(char)name[i]:'?';locator_name[n]=0;}
    }
    uint8_t answer[480];
    uint32_t n=qm_router_servloc_answer(xigua_modem_domains,sizeof xigua_modem_domains/sizeof xigua_modem_domains[0],
                                      data,length,answer,sizeof answer);
    if(n && !qm_router_qrtr_send_data(q,port,node,from,answer,n))++locator_answers;
}
void link_state(void *,QcomGlinkChannel *,int up) {
    glink_up=up;
    if(up)qm_router_qrtr_start(&router);
}
static int cellular_selected();
static void cellular_poll();
static void cellular_down();
static int cellular_receive(unsigned,uint32_t,uint32_t,uint32_t,const uint8_t *,uint32_t);
static int cellular_input(const uint8_t *,unsigned);
static int wds_route(const uint8_t *,uint32_t);
static void wds_poll();
static void wds_abandon();
static int wds_pump_hook();
static int ipa_filters_route(const uint8_t *,uint32_t);
static int ipa_filters_poll();
static int ipa_handshake_selected();
static bool ipa_handshake_retained();
static int ipa_handshake_entry();
static int ipa_handshake_route(const uint8_t *,uint32_t);
static int ipa_handshake_rx(uint32_t,uint64_t,uint16_t,uint8_t);
static int ipa_handshake_run();
static int baseband_selected();
static int baseband_route(const uint8_t *,unsigned);
static void baseband_poll();
static int baseband_input(const uint8_t *,unsigned);
#if XIGUA_MODEM_RMTFS_SERVICE
static int baseband_word(const char *key);
#include "XiguaImsDcmBearer.inc"

static void imsdcm_reference_receive(void *, QmQrtr *q, uint32_t port, uint32_t node,
                                    uint32_t from, const uint8_t *data, uint32_t length)
{
    QmQrtrQmiMessage message;
    if (node != q->remote_node || !from || from == QM_ROUTER_QRTR_PORT_CTRL ||
        qm_router_qmi_parse(data, length, &message) || message.type != QM_ROUTER_QMI_REQUEST ||
        message.length != length - QM_ROUTER_QMI_HEADER)
        return;

    if (imsdcm_pdp_request(q, port, node, from, message))
        return;

    // The diagnostic listener rejects requests it cannot yet serve.
    // Return a failure until PDP activation and its indications can be implemented.
    constexpr uint8_t not_supported = 94;
    uint8_t response[14] = {
        QM_ROUTER_QMI_RESPONSE, data[1], data[2], data[3], data[4], 7, 0,
        2, 4, 0, 1, 0, not_supported, 0,
    };
    const int sent = qm_router_qrtr_send_data(q, port, node, from, response, sizeof response);
    static unsigned reports;
    if (reports < 16) {
        ++reports;
        uint32_t apn_info_bytes = 0;
        if (message.message == 0x20)
            qm_router_qmi_tlv(&message, 1, &apn_info_bytes);
        printf("XIGUA IMSDCM reference: node=%u port=%u message=0x%x bytes=%u "
               "apn_info_bytes=%u send=%d\n", node, from, message.message, message.length,
               apn_info_bytes, sent);
        if (message.message == 0x20) {
            XiguaImsDcmActivation request{};
            if (xigua_imsdcm_activate(message, request)) {
                const bool named_ims = request.apn_bytes == 3 && memcmp(request.apn, "ims", 3) == 0;
                printf("XIGUA IMSDCM activate: apn_bytes=%u ims=%u type=%u rat=%u family=%u "
                       "profile=%x flags=%x subscription=%u slot=%u instance=%u\n",
                       request.apn_bytes, named_ims, request.apn_type, request.rat, request.ip_family,
                       request.profile, request.optional_fields, request.subscription,
                       request.sim_slot, request.instance);
            } else {
                printf("XIGUA IMSDCM activate: malformed connection parameters\n");
            }
        }
    }
}

static void imsdcm_reference_register()
{
    static int selected = -1;
    static bool announced, failure_reported;
    static uint32_t port;
    if (!router.hello_received) {
        announced = false;
        return;
    }
    if (announced || !rmtfs_advertised || !tftp_registered)
        return;
    if (selected < 0)
        selected = baseband_word("xigua-imsdcm-reference") == 1;
    if (!selected)
        return;

    // TFTP and IMS DCM share the port allocator and retain separate dispatch.
    // TFTP supports four concurrent transfers and exposes eight private ports.
    if (!port)
        port = qm_qrtr_ports_open(&tftp.ports, imsdcm_reference_receive, nullptr);
    uint8_t announcement[52];
    const int rc = port ? qm_qrtr_ports_announce(&router, 0x302, 1, port,
                                                announcement, sizeof announcement) : -1;
    announced = rc == 0;
    if (announced || !failure_reported) {
        printf("XIGUA IMSDCM reference: registration=%d local=%u\n", rc, port);
        failure_reported = !announced;
    }
}
#endif

void link_receive(void *,QcomGlinkChannel *,const uint8_t *data,uint32_t length) {
    if(baseband_route(data,length)){}
    else if(ipa_handshake_route(data,length)){}
    else if(tftp_registered){tftp.now_ms=ms();qm_tftp_route(&tftp,data,length);}
    else qm_router_qrtr_receive(&router,data,length);
#if XIGUA_MODEM_RMTFS_SERVICE
    rmtfs_register();
#endif
    tftp_register();
#if XIGUA_MODEM_RMTFS_SERVICE
    imsdcm_reference_register();
#endif
}
[[maybe_unused]] static void cellular_pump_observe(unsigned,uint64_t);
static void baseband_nas_wire(bool, const uint8_t *, unsigned, int);

static void report_glink_intents(uint64_t now)
{
    unsigned busy = 0, idle = 0, largest = 0;
    if (channel) {
        for (const auto &intent : channel->remote) {
            if (!intent.valid) continue;
            if (intent.busy) {
                ++busy;
            } else {
                ++idle;
                if (intent.size > largest) largest = intent.size;
            }
        }
    }
    const unsigned head_bytes = tx_count ? tx[tx_head].length : 0;
    printf("XIGUA27 modem GLINK intents: time_ms=%llu queue=%u head_bytes=%u rx_bad=%u rx_overflow=%u "
           "duplicate=%u full=%u last_full=%u:%u:%u req=%u ack=%u nack=%u unmatched_done=%u "
           "remote_busy=%u remote_idle=%u max_idle=%u tx_room=%u\n",
           (unsigned long long)now, tx_count, head_bytes, glink.rx_bad_intent, glink.rx_overflow,
           glink.remote_duplicate, glink.remote_full, glink.full_rcid, glink.full_id, glink.full_size,
           glink.intent_requests, glink.intent_grants, glink.intent_denials, glink.unmatched_completions,
           busy, idle, largest, qcom_glink_tx_avail(&glink.tx));
}

static int report_modem_pump_error(const char *stage, int error, int detail)
{
    if (baseband_nas_trace_enabled()) {
        printf("XIGUA27 modem pump: stage=%s error=%d detail=%d slave=%x glink_broken=%u access_failed=%u queue=%u time_ms=%llu\n",
               stage, error, detail, slave, (unsigned)glink.broken, (unsigned)access_failed, tx_count,
               (unsigned long long)ms());
        unsigned pending_credits = 0;
        if (channel) {
            for (unsigned index = 0; index < channel->intent_count; ++index)
                pending_credits += channel->local[index].busy == 2;
        }
        printf("XIGUA27 modem GLINK: rx_messages=%u rx_data=%u tx_messages=%u dropped=%u pending_credits=%u\n",
               glink.rx_messages, glink.rx_data, glink.tx_messages, glink.dropped, pending_credits);
        report_glink_intents(ms());
    }
    return error;
}
static unsigned baseband_work_pending;

extern "C" void xigua_baseband_tx_kick(void)
{
    if (!__atomic_exchange_n(&baseband_work_pending, 1u, __ATOMIC_RELEASE))
        thread_wakeup_one((event_t)&baseband_work_pending);
}

static void baseband_wait_for_work()
{
    if (__atomic_exchange_n(&baseband_work_pending, 0u, __ATOMIC_ACQUIRE)) return;

    const event_t event = (event_t)&baseband_work_pending;
    if (assert_wait_timeout(event, THREAD_UNINT, 2, NSEC_PER_MSEC) != THREAD_WAITING)
        return;
    // Close the gap between observing an empty flag and registering the wait.
    if (__atomic_exchange_n(&baseband_work_pending, 0u, __ATOMIC_ACQUIRE))
        thread_wakeup_one(event);
    thread_block(THREAD_CONTINUE_NULL);
}

int pump(bool wait = true) {
    uint64_t mark=ms();
    const int data_error=wds_pump_hook();
    if(data_error)return report_modem_pump_error("wds",data_error,data_error);
    cellular_pump_observe(0,ms()-mark);mark=ms();
    state_poll();
    if(!glink.rx.data){uint32_t bytes;volatile uint8_t *rx=item(480,&bytes);if(rx)qcom_glink_set_rx(&glink,rx,bytes);}
    if(slave&1){read_crash();return report_modem_pump_error("smp2p",EIO,0);}
    cellular_pump_observe(1,ms()-mark);mark=ms();
    const int poll_result=qcom_glink_poll(&glink);
    if(poll_result<0||glink.broken||access_failed)return report_modem_pump_error("glink-rx",EIO,poll_result);
    cellular_pump_observe(2,ms()-mark);mark=ms();
    while(tx_count&&channel&&channel->up) {
        Packet &p=tx[tx_head];int rc=qcom_glink_send(&glink,channel,p.bytes,p.length);
        if (rc == QcomGlinkAgain) {
            if (baseband_nas_trace_enabled()) {
                const uint64_t now = ms();
                if (!glink_tx_stalled_since) glink_tx_stalled_since = now;
                if (now - glink_tx_stalled_since >= 1000 && now - glink_tx_reported >= 5000) {
                    report_glink_intents(now);
                    glink_tx_reported = now;
                }
            }
            break;
        }
        glink_tx_stalled_since = 0;
        baseband_nas_wire(false,p.bytes,p.length,rc);
        if(rc)return report_modem_pump_error("glink-tx",EIO,rc);
        tx_head=(tx_head+1)%32;--tx_count;
    }
    cellular_pump_observe(3,ms()-mark);mark=ms();
    if(tftp_registered&&tx_count<24)qm_tftp_poll(&tftp,ms());
#if XIGUA_MODEM_RMTFS_SERVICE
    if (tx_count < 24) imsdcm_pdp_poll();
#endif
    cellular_pump_observe(4,ms()-mark);mark=ms();
    if(ms()-last_publish>=250)publish();
    cellular_pump_observe(5,ms()-mark);mark=ms();
    if(wait)IOSleep(2);cellular_pump_observe(6,ms()-mark);return 0;
}
#if XIGUA_MODEM_RADIO
int radio_exchange(unsigned index,QmQuery query,uint16_t txn,unsigned mode) {
    if(index>=9||stopping())return ECANCELED;
    RadioCommand &r=radio_commands[index];r={};r.query=query;r.transaction=txn;r.mode=mode;r.result=ETIMEDOUT;
    int endpoint=qm_router_qrtr_find_remote(&router,qm_operation(query==QmQueryCount?QmDmsMode:query)->service);
    if(endpoint<0){r.result=ENOENT;return ENOENT;}
    r.node=router.remote[endpoint].node;r.port=router.remote[endpoint].port;
    // A replacement DMS endpoint is not the same transaction owner.
    if((query==QmQueryCount||query==QmDmsMode)&&
       (r.node!=queries[QmDmsMode].node||r.port!=queries[QmDmsMode].port)){r.result=ENXIO;return ENXIO;}
    uint8_t packet[11];size_t n=query==QmQueryCount?qm_radio_mode_request(txn,mode,packet,sizeof packet):
        qm_request(query,txn,packet,sizeof packet);
    if(!n){r.result=EINVAL;return EINVAL;}
    current_radio=index;
    if(qm_router_qrtr_send_data(&router,0x4000,r.node,r.port,packet,(uint32_t)n)) {
        current_radio=9;r.result=EIO;return EIO;
    }
    r.sent=1;publish();uint64_t end=ms()+(query==QmQueryCount?8000:3000);
    while(!r.complete&&ms()<end&&!stopping()) {
        int rc=pump();if(rc){current_radio=9;r.result=rc;return rc;}
    }
    if(index<9)printf("XIGUA MODEM: radio cmd=%u txn=%x sent=%u result=%d error=%u mode=%u reg=%u signal=%d radio=%u\n",
        index,r.transaction,r.sent,r.result,r.error,r.status.operating_mode,r.status.registration,r.status.signal_dbm,r.status.signal_radio);
    if(index==2)printf("XIGUA MODEM: radio uim prov=%x,%x,%x,%x cards=%u\n",r.status.provisioning_index[0],r.status.provisioning_index[1],r.status.provisioning_index[2],r.status.provisioning_index[3],r.status.cards);
    if(index==3)printf("XIGUA MODEM: radio nas cs=%u ps=%u pkt=%u reg=%u\n",r.status.cs_attach,r.status.ps_attach,r.status.packet_status,r.status.registration);
    if(r.complete&&!r.result&&xigua_unattended_phase_heartbeat(watchdog_token))return ECANCELED;
    current_radio=9;publish();return r.complete?r.result:ETIMEDOUT;
}
#include "XiguaModemNasStart.inc"
bool radio_storage_ok() {
    return nv_ready&&nv_verified&&rmtfs_advertised&&!rmtfs.rejected&&!rmtfs.io_errors&&!rmtfs_reply_drops&&
        !router.tx_refused&&!router.resumes_refused&&router.rx_confirm&&router.rx_confirm==router.resumes_sent;
}
#include "XiguaModemWdsRadio.inc"
int radio_trial() {
    const Query &dms=queries[QmDmsMode];
    if(!dms.complete||dms.result||!(qm_radio_trial_allowed(&dms.status)||qm_radio_trial_allowed_prior5(&dms.status))||!radio_storage_ok())return EACCES;
    if(ms()+100000>=deadline)return ETIMEDOUT;
    radio_eligible=1;radio_prior=dms.status.operating_mode;
    int rc=nas_start();if(rc)return rc;
    radio_prior=radio_commands[1].status.operating_mode;
    uint64_t began=ms();
    if(radio_prior==3||radio_prior==5) {
        for(unsigned attempt=0;attempt<3;++attempt) {
            if(attempt) {
                uint64_t after=ms()+5000;
                while(ms()<after&&!stopping()) {
                    int wait=pump();if(wait){rc=wait;break;}
                }
                if(rc!=QmRemoteError||!radio_storage_ok()||stopping())break;
                int check=radio_exchange(1,QmDmsMode,(uint16_t)(0x7210+attempt),0);
                if(check){rc=check;break;}
                const QmStatus &fresh=radio_commands[1].status;
                if(!(qm_radio_trial_allowed(&fresh)||qm_radio_trial_allowed_prior5(&fresh))){rc=EACCES;break;}
                if(fresh.operating_mode==0){rc=0;radio_online=1;break;}
                if(!(qm_radio_retry_allowed(rc,radio_attempts[attempt-1].error,attempt,&fresh)||
                     qm_radio_retry_allowed_prior5(rc,radio_attempts[attempt-1].error,attempt,&fresh)))break;
            }
            rc=radio_exchange(0,QmQueryCount,(uint16_t)(0x7200+attempt),0);
            RadioAttempt &sample=radio_attempts[radio_attempt_count++];
            sample.elapsed_ms=(uint32_t)(ms()-began);sample.complete=radio_commands[0].complete;
            sample.result=rc;sample.error=radio_commands[0].error;
            // Even a lost SET reply leaves its effect uncertain. Restore the
            // original volatile mode before the existing processor shutdown.
            radio_restore_needed|=radio_commands[0].sent;
            if(rc!=QmRemoteError||radio_commands[0].error!=52)break;
        }
    }
    if(!rc&&!radio_online) {
        rc=radio_exchange(1,QmDmsMode,0x7101,0);
        radio_online=!rc&&radio_commands[1].status.operating_mode==0;
        if(!radio_online&&!rc)rc=EIO;
    }
    if(radio_online) {
        for(unsigned q=0;q<QmQueryCount;++q) {
            if(!radio_storage_ok()){rc=EIO;break;}
            int status=radio_exchange(q+2,(QmQuery)q,(uint16_t)(0x7110+q),0);
            if(status&&status!=QmRemoteError){rc=status;break;}
        }
        // Observe the same NAS context briefly, without changing subscription,
        // PIN state, network preference, registration policy or data sessions.
        uint64_t end=ms()+30000;unsigned sample=0;
        while(!rc&&ms()<end&&!stopping()&&radio_storage_ok()) {
            const RadioCommand &nas=radio_commands[3];
            if(nas.complete&&!nas.result&&nas.status.registration==1)break;
            uint64_t next=ms()+2000;
            while(ms()<next&&!stopping()){int p=pump();if(p){rc=p;break;}}
            if(rc)break;
            int status=radio_exchange(3,QmNasServing,(uint16_t)(0x7140+sample++),0);
            if(status&&status!=QmRemoteError)rc=status;
        }
        if(!rc&&!stopping()&&radio_storage_ok()) {
            // 扩展观察：30秒间隔后重读mode，再做30秒NAS窗口
            uint64_t gap=ms(); /* no extra idle gap after the readiness wait */
            while(ms()<gap&&!stopping()){int p1=pump();if(p1){rc=p1;break;}}
            if(!rc) { int again2=radio_exchange(1,QmDmsMode,0x7160,0); if(!again2)printf("XIGUA MODEM: radio late mode=%u\n",radio_commands[1].status.operating_mode); }
            if(!rc) {
                uint64_t end2=ms()+30000;
                while(!rc&&ms()<end2&&!stopping()&&radio_storage_ok()) {
                    const RadioCommand &nas2=radio_commands[3];
                    if(nas2.complete&&!nas2.result&&nas2.status.registration==1)break;
                    uint64_t next2=ms()+2000;
                    while(ms()<next2&&!stopping()){int p2=pump();if(p2){rc=p2;break;}}
                    if(rc)break;
                    int st2=radio_exchange(3,QmNasServing,(uint16_t)(0x7161+sample++),0);
                    if(st2&&st2!=QmRemoteError)rc=st2;
                }
            }
        }
    }
    if(!rc&&wds_selected()){
        rc=wds_defer_radio();if(!rc){publish();return 0;}
    }
    if(radio_restore_needed) {
        const int restore_target=qm_radio_restore_target(radio_prior);
        radio_prior_restore_deviation=(restore_target!=(int)radio_prior);
        int restore=radio_exchange(7,QmQueryCount,0x7180,(unsigned)restore_target);
        // An independent readback is required even if the SET reply failed.
        int readback=radio_exchange(8,QmDmsMode,0x7181,0);
        radio_restored=!readback&&radio_commands[8].status.operating_mode==(unsigned)restore_target;
        // 模式转换异步生效（Online侧亦见52后转0）：有界settle复读，最多4次/2秒。
        for(unsigned settle=0;!radio_restored&&!rc&&settle<4;++settle) {
            uint64_t next=ms()+2000;
            while(ms()<next&&!stopping()){int wait2=pump();if(wait2){rc=wait2;break;}}
            if(rc)break;
            int again=radio_exchange(8,QmDmsMode,(uint16_t)(0x7190+settle),0);
            radio_restored=!again&&radio_commands[8].status.operating_mode==(unsigned)restore_target;
        }
        if(!radio_restored&&!rc)rc=restore?restore:readback?readback:EIO;
    }
    if(!radio_storage_ok()&&!rc)rc=EIO;
    radio_error=rc;publish();return rc;
}
#endif
uint32_t rpm_read(void *,uint32_t at) { return rd(rsc,0xd00+at); }
void rpm_write(void *,uint32_t at,uint32_t value) { wr(rsc,0xd00+at,value); }
void rpm_delay(void *,uint32_t us) { IODelay(us); }
#include "XiguaModemIpaClock.inc"
#include "XiguaModemIpaRegisters.inc"
#include "XiguaModemIpaFoundation.inc"
#include "XiguaModemIpaMetadata.inc"
#define XIGUA_IPA_CONTEXT_IRQ 1
#define XIGUA_IPA_STATE 1
static int ipa_gsi_command_dispatch(uint32_t);
#include "XiguaModemIpaIrq.inc"
#include "XiguaModemIpaLease.inc"
#include "XiguaModemIpaContextIrq.inc"
#include "XiguaModemIpaState.inc"
#include "XiguaModemIpaIsolation.inc"
#include "XiguaModemIpaTables.inc"
#include "XiguaModemIpaProgram.inc"
#define XIGUA_IPA_STREAMS 1
#include "XiguaModemIpaPrepareStop.inc"
#include "XiguaModemIpaStreams.inc"
#include "XiguaModemIpaBoot.inc"
static uint32_t ipa_live_seen();
static int ipa_live_dispatch(uint32_t);
#include "XiguaModemGsiCommand.inc"
static int ipa_init_maybe(unsigned *);
static int ipa_init_can_stop();
#include "XiguaModemGsiDma.inc"
static int ipa_routing_start();
static int ipa_routing_can_stop();
static unsigned ipa_routing_commands();
#include "XiguaModemIpaInit.inc"
#include "XiguaModemIpaRouting.inc"
#include "XiguaModemIpaLive.inc"
#include "XiguaModemIpaHandshake.inc"
#include "XiguaModemIpaFilters.inc"
#include "XiguaModemWds.inc"
#include "XiguaModemCellular.inc"
#include "XiguaModemBaseband.inc"
#if XIGUA_MODEM_RMTFS_SERVICE
static uint64_t imsdcm_packet_epoch()
{
    return baseband.uim_ready && !baseband_admit(1) ? baseband.epoch : 0;
}
#endif
int power() {
    Window db={};if(!map(db,0x81c60000,0x20000))return ENOMEM;
    uint8_t *copy=(uint8_t *)IOMalloc(0x20000);if(!copy){close(db);return ENOMEM;}
    for(unsigned i=0;i<0x20000;i+=4){uint32_t word=rd(db,i);memcpy(copy+i,&word,4);}
    if(!access_failed)ipa_bcm_observe(copy,0x20000);
    int rc=access_failed?EFAULT:qcom_cmd_db_find(copy,0x20000,"cx.lvl",&rails[0]);
    if(!rc)rc=qcom_cmd_db_find(copy,0x20000,"mss.lvl",&rails[1]);
    IOFree(copy,0x20000);close(db);if(rc)return rc;
    // Never lower a potentially shared AP CX vote. These bounded experiments
    // retain the highest advertised indices until the normal platform reset.
    uint32_t values[2],addresses[2]={rails[0].address,rails[1].address};
    for(unsigned i=0;i<2;++i)if(qcom_rpmh_level_index(&rails[i],UINT32_MAX,&values[i]))return EINVAL;
    if(rd(gic,0x104)&(1u<<5))return EBUSY; /* RSC SPI5 / INTID37 must remain GIC-masked */
    QcomRpmhIo io={rpm_read,rpm_write,rpm_delay,nullptr,0x10000-0xd00};
    rc=qcom_rpmh_transaction(&io,rd(rsc,0),3,1,addresses,values,2,2000,&vote_result);
    votes_retained=vote_result.submitted;if(rc||access_failed)return rc?rc:EFAULT;
    qcom_qmp_init(&qmp,(volatile uint32_t *)aoss.va,0x400,aop_kick,nullptr);
    uint64_t end=ms()+1000;
    while(qcom_qmp_step(&qmp)!=QcomQmpOpen&&qmp.state>=0&&ms()<end){IOSleep(2);}
    if(qmp.state!=QcomQmpOpen)return ETIMEDOUT;
    if(qcom_qmp_send(&qmp,"{class: image, res: load_state, name: modem, val: on}")!=QcomQmpSending)return EBUSY;
    end=ms()+1000;
    while(qcom_qmp_step(&qmp)!=QcomQmpOpen&&ms()<end&&!access_failed)IOSleep(2);
    if(access_failed)return EFAULT;
    if(qmp.state!=QcomQmpOpen)return ETIMEDOUT;
    return ipa_clock_start();
}
int assign_dsm() {
    uint8_t bytes[QM_DSM_DESCRIPTOR_BYTES];QmDsmCall request;
    if(qm_mpss_dsm_plan(bytes,sizeof bytes,pool_pa+0x8000,0xd4d00000,0x3300000,&request))return EINVAL;
    for(unsigned at=0;at<sizeof bytes;at+=4){uint32_t value;memcpy(&value,bytes+at,4);uint64_t word=value;
        if(fuxi_gpu_access(pool_va+0x8000+at,&word,1,0)){fault=pool_pa+0x8000+at;return EFAULT;}}
    __asm__ volatile("dsb sy":::"memory");
    if(!ok(call(request.function,request.arginfo,request.region,request.region_bytes,request.sources,request.extended)))return EIO;
    dsm_assigned=1;return 0;
}
int share_rmtfs() {
    uint8_t descriptor[QM_DSM_DESCRIPTOR_BYTES];QmDsmCall request;
    if(qm_mpss_rmtfs_plan(descriptor,sizeof descriptor,pool_pa+0x8100,
            pool_pa+XIGUA_MODEM_RMTFS_OFFSET,XIGUA_MODEM_RMTFS_BYTES,&request))return EINVAL;
    for(unsigned at=0;at<sizeof descriptor;at+=4) {
        uint32_t value;memcpy(&value,descriptor+at,4);uint64_t word=value;
        if(fuxi_gpu_access(pool_va+0x8100+at,&word,1,0)){fault=pool_pa+0x8100+at;return EFAULT;}
    }
    __asm__ volatile("dsb sy":::"memory");
    Scm result=call(request.function,request.arginfo,request.region,request.region_bytes,request.sources,request.extended);
    rmtfs_x0=result.transport;rmtfs_x1=result.result;
    if(!ok(result))return EIO;
    rmtfs_assigned=1;publish();
    // Test the retained HLOS permission only inside the new allocation. No
    // RMTFS endpoint is advertised in stage4 and no storage payload is read.
    for(unsigned at=0;at<XIGUA_MODEM_RMTFS_BYTES;at+=4096) {
        uint64_t word=0;uintptr_t address=pool_va+XIGUA_MODEM_RMTFS_OFFSET+at;
        if(fuxi_gpu_access(address,&word,0,0) || word){fault=pool_pa+XIGUA_MODEM_RMTFS_OFFSET+at;return EFAULT;}
        word=0x52465300u^at;
        if(fuxi_gpu_access(address,&word,1,0)){fault=pool_pa+XIGUA_MODEM_RMTFS_OFFSET+at;return EFAULT;}
        word=0;
        if(fuxi_gpu_access(address,&word,0,0) || word!=(0x52465300u^at)){fault=pool_pa+XIGUA_MODEM_RMTFS_OFFSET+at;return EFAULT;}
        word=0;if(fuxi_gpu_access(address,&word,1,0)){fault=pool_pa+XIGUA_MODEM_RMTFS_OFFSET+at;return EFAULT;}
        ++rmtfs_words;
        if(!(at&0xffffu))publish();
    }
    __asm__ volatile("dsb sy":::"memory");rmtfs_tested=1;publish();return 0;
}
int load(unsigned which,const QcomMdtImage &image,const XiguaModemFirmwareSnapshot &snapshot) {
    uint64_t base=which?0x8a800000:0x9b000000;uint32_t size=which?0x10800000:0x80000;
    Window region={};
    if(!snapshot.bytes||snapshot.size!=image.file_size)return EFTYPE;
    uint8_t *buffer=nullptr;
    int rc=0;
    load_step=1;load_offset=0;load_chunk=0;publish();
    load_step=2;publish();buffer=(uint8_t *)IOMalloc(65536);if(!buffer){rc=ENOMEM;goto done;}
    for(unsigned i=0;i<image.count&&!rc;++i) {
        const QcomMdtSegment &s=image.segment[i];if(!s.load)continue;
        load_segment=i;
        uint64_t offset=0;if(qcom_mdt_place(&image,i,base,size,&offset)||(offset&3)||(s.memory_size&3)){rc=EINVAL;break;}
        for(uint64_t at=0;at<s.memory_size&&!rc;) {
            if(stopping()){rc=ECANCELED;break;}
            size_t n=s.memory_size-at<65536?(size_t)(s.memory_size-at):65536;
            load_offset=offset+at;load_chunk=(uint32_t)n;load_step=3;
            if(!at || ms()-last_publish>=250)publish();
            bzero(buffer,n);
            if(at<s.file_size){size_t from_file=s.file_size-at<n?(size_t)(s.file_size-at):n;
                rc=xigua_modem_firmware_snapshot_read(snapshot,s.file_offset+at,buffer,from_file);
                if(rc)break;}
            uint64_t physical;uint32_t mapped_bytes,bias;
            if(xigua_modem_load_window(base,size,offset+at,(uint32_t)n,&physical,&mapped_bytes,&bias)){rc=EINVAL;break;}
            load_step=4;
            if(!at || ms()-last_publish>=250)publish();
            if(!map(region,physical,mapped_bytes,kIOMapWriteCombineCache)){rc=ENOMEM;break;}
            load_step=5;
            if(!at)publish();
            // Every store uses the qualified abort-recovery helper. Probing one
            // word per page does not make a later memcpy fault-recoverable.
            for(unsigned pos=0;pos<n;pos+=4){uint32_t value;memcpy(&value,buffer+pos,4);uint64_t word=value;
                if(fuxi_gpu_access(region.va+bias+pos,&word,1,0)){fault=physical+bias+pos;rc=EFAULT;break;}}
            __asm__ volatile("dsb sy":::"memory");
            load_step=6;if(!at)publish();close(region);
            if(rc)break;
            at+=n;written[which]=written[which]+n;
            // Each completed chunk is actual progress. Segment lengths are not
            // necessarily MiB-aligned, so a cumulative modulo check can miss
            // every heartbeat while a large image is still being copied.
            if(xigua_unattended_phase_heartbeat(watchdog_token)){watchdog_failed=true;rc=ECANCELED;break;}
            if(ms()-last_publish>=250){publish();IOSleep(1);}
        }
    }
    __asm__ volatile("dsb sy":::"memory");
done:
    load_step=7;publish();
    if(buffer)IOFree(buffer,65536);close(region);return rc;
}
void stop_remote() {
    current_query=QmQueryCount;
    for(unsigned i=0;i<router.remote_count;++i) {
        const auto &remote=router.remote[i];
        if(remote.service!=43 || remote.instance!=0x1202)continue;
        sysmon_node=remote.node;sysmon_port=remote.port;sysmon_requested=1;
        uint8_t request[7];size_t n=qm_sysmon_shutdown_request(0x7001,request,sizeof request);
        sysmon_result=ETIMEDOUT;
        if(qm_router_qrtr_send_data(&router,0x4000,remote.node,remote.port,request,(uint32_t)n))break;
        uint64_t end=ms()+5000;
        while(ms()<end&&!stopping()&&!sysmon_response){if(pump())break;}
        if(sysmon_response && sysmon_result==QmSysmonOk) {
            end=ms()+10000;
            while(ms()<end&&!stopping()&&!sysmon_ready&&!(slave&0x80)){if(pump())break;}
            sysmon_ack=sysmon_ready || (slave&0x80);
        }
        publish();break;
    }
    if(sysmon_ack || !p2p.out)return;
    qcom_smp2p_update(&p2p,0,1,1);ring(2,2);uint64_t end=ms()+5000;
    while(ms()<end&&!stopping()&&!(slave&8)){state_poll();if(ms()-last_publish>=250)publish();IOSleep(2);}
    stop_ack=(slave&8)!=0;
    qcom_smp2p_update(&p2p,0,1,0);ring(2,2);publish();
}
void shutdown() {
    if(scm_pending)return;
    for(int which=1;which>=0&&!scm_pending;--which) {
        if(!init_ok[which])continue;
        const uint64_t end=ms()+5000;
        // kalama_mpss.free_after_auth_reset enables the stock shutdown retry
        // policy: up to50 retries100ms apart. Never retry a retained SCM call.
        for(unsigned attempt=0;attempt<(which?51u:1u);++attempt) {
            Scm result=call(0x42000206,1,which?4:38);
            ++shutdown_attempts[which];shutdown_x0[which]=result.transport;shutdown_x1[which]=result.result;
            shutdown_ok[which]=ok(result);publish();
            if(shutdown_ok[which] || scm_pending || ms()>=end)break;
            IOSleep(100);
        }
    }
}
int run(const QcomMdtImage *images,const XiguaModemFirmwareSnapshot *snapshots) {
    if(baseband_selected()&&!baseband_selection())return bad(EINVAL);
    phase(1);
    int selector=tftp_select();if(selector)return bad(selector);
    tftp_tx_storage=(uint8_t *)IOMalloc(32u*QM_TFTP_PACKET);
    if(!tftp_tx_storage)return bad(ENOMEM);
    for(unsigned i=0;i<32;++i)tx[i].bytes=tftp_tx_storage+i*QM_TFTP_PACKET;
    if(stopping())return bad(ECANCELED);
    if(!map(smem,0x81d00000,0x200000)||!map(mutex,0x1f43000,0x1000)||!map(ipcc,0x408000,0x1000)||
       !map(aoss,0xc300000,0x1000)||!map(rsc,0x17a20000,0x10000)||!map(gic,0x17100000,0x10000))return bad(ENOMEM);
    memory={(volatile uint8_t *)smem.va,smem.bytes};
    if(qcom_smem_partition(&memory,0,1,&partition))return bad(EINVAL);
    uint32_t inbound_size=0;volatile uint8_t *in=item(435,&inbound_size);
    if(in&&inbound_size>=QCOM_SMP2P_ITEM_BYTES&&!qcom_smp2p_check_in((volatile uint32_t *)in,0,1)) {
        QcomSmp2p old={};old.in=(volatile uint32_t *)in;int index=qcom_smp2p_find_in(&old,"slave-kernel");
        if(index>=0&&(qcom_smp2p_in_value(&old,index)&2))return bad(EBUSY);
    }
    phase(2);
    const uint32_t functions[]={0x02000c16,0x02000201,0x02000202,0x02000205,0x02000206};
    for(unsigned i=0;i<5;++i)if(!available(functions[i]))return bad(ENOTSUP);
    if(stopping())return bad(ECANCELED);
    phase(3);int rc=assign_dsm();if(rc)return bad(rc);
    if(selected_stage>=4 && (rc=share_rmtfs()))return bad(rc);
#if XIGUA_MODEM_RMTFS_SERVICE
    if(selected_stage>=5){phase(16);if((rc=preload_nv()))return bad(rc);}
#endif
    if(tftp_enabled){phase(18);tftp_error=tftp_preload();if(tftp_error)return bad(tftp_error);}
    phase(4);rc=alloc(428,QCOM_SMP2P_ITEM_BYTES);if(rc)return bad(rc);
    uint32_t bytes;volatile uint8_t *out=item(428,&bytes);if(!out||bytes<QCOM_SMP2P_ITEM_BYTES)return bad(EINVAL);
    qcom_smp2p_init_out(&p2p,(volatile uint32_t *)out,0,1);
    if(qcom_smp2p_add_entry(&p2p,"master-kernel")<0)return bad(EINVAL);ring(2,2);
    if((rc=ipa_handshake_entry()))return bad(rc);
    phase(5);if((rc=power()))return bad(rc);
    ipa_register_probe();
    ipa_foundation_start();
    for(unsigned i=0;i<2;++i) {
        if(stopping())return bad(ECANCELED);
        phase(i?9:6);uint32_t pas=i?4:38;uint64_t base=i?0x8a800000:0x9b000000;
        if(!ok(call(0x42000201,0x82,pas,pool_pa+i*XIGUA_MODEM_META_SLOT)))return bad(EAUTH);
        init_ok[i]=1;
        if(images[i].relocatable&&!ok(call(0x42000202,3,pas,base,qcom_mdt_span(&images[i]))))return bad(EIO);
        phase(i?10:7);if((rc=load(i,images[i],snapshots[i])))return bad(rc);
        phase(i?11:8);if(!ok(call(0x42000205,1,pas)))return bad(EAUTH);auth_ok[i]=1;
    }
    phase(12);uint64_t began=ms(),end=began+5000;
    while(ms()<end&&!stopping()){state_poll();if(slave&3)break;IOSleep(2);}
    ready_ms=(uint32_t)(ms()-began);if(slave&1){read_crash();return bad(EIO);}
    if(!(slave&2))return bad(stopping()?ECANCELED:ETIMEDOUT);
    if(tftp_enabled){tftp_error=tftp_verify_after_pas();if(tftp_error)return bad(tftp_error);}
    phase(13);
    if((rc=alloc(478,32)) || (rc=alloc(479,16384)))return bad(rc);
    volatile uint8_t *desc=item(478,&bytes);if(!desc||bytes<32)return bad(EINVAL);
    volatile uint8_t *fifo=item(479,&bytes);if(!fifo||bytes<16384)return bad(EINVAL);
    volatile uint32_t *d=(volatile uint32_t *)desc;
    qcom_glink_init(&glink,{&d[1],&d[0],fifo,bytes},{&d[3],&d[2],nullptr,0},kick,nullptr);
    qm_router_qrtr_init(&router,1,queue_packet,nullptr);
    if(qm_router_qrtr_add_service(&router,0,0,0x4000,port_receive,nullptr))return bad(EINVAL);
    if(qm_router_qrtr_add_service(&router,QM_ROUTER_SERVLOC_SERVICE,QM_ROUTER_SERVLOC_INSTANCE,0x4001,locator,nullptr))return bad(EINVAL);
    const QcomGlinkClient client={link_state,link_receive};
    channel=qcom_glink_channel(&glink,"IPCRTR",17408,10,rx_storage,&client,nullptr,0);
    if(!channel)return bad(ENOMEM);
    /* Initial TCS/QMP exchanges and all modem SMEM allocations are complete. */
    if(xigua_mainline_modem_release_ready(vote_result.completed,vote_result.restored,
            vote_result.pending,qmp.state==QcomQmpOpen,channel!=nullptr))
        __atomic_store_n(&xigua_power_modem_startup_released,1u,__ATOMIC_RELEASE);
    end=ms()+30000;
    while(ms()<end&&!stopping()){if((rc=pump()))return bad(rc);if(router.hello_received&&router.remote_count)break;}
    if(!router.hello_received)return bad(ETIMEDOUT);
    phase(14);
#if XIGUA_MODEM_RMTFS_SERVICE
    if(selected_stage>=5) {
        end=ms()+60000;
        while(ms()<end&&!stopping()) {
            if((rc=pump()))return bad(rc);
            bool all=true;
            for(unsigned q=0;q<QmQueryCount;++q)if(qm_router_qrtr_find_remote(&router,qm_operation((QmQuery)q)->service)<0)all=false;
            if(all)break;
        }
    }
#endif
    for(unsigned q=0;selected_stage!=4&&q<QmQueryCount&&!stopping();++q) {
        current_query=q;const QmOperation *op=qm_operation((QmQuery)q);int index=-1;end=ms()+5000;
        while(ms()<end&&!stopping()){if((rc=pump()))return bad(rc);index=qm_router_qrtr_find_remote(&router,op->service);if(index>=0)break;}
        if(index<0){queries[q].result=ENOENT;continue;}
        Query &request=queries[q];request.node=router.remote[index].node;request.port=router.remote[index].port;
        uint8_t packet[7];size_t size=qm_request((QmQuery)q,(uint16_t)(100+q),packet,sizeof packet);
        request.attempted=1;request.result=ETIMEDOUT;
        if(qm_router_qrtr_send_data(&router,0x4000,request.node,request.port,packet,(uint32_t)size))return bad(EIO);
        end=ms()+3000;while(!request.complete&&ms()<end&&!stopping())if((rc=pump()))return bad(rc);
    }
    current_query=QmQueryCount;
#if XIGUA_MODEM_RADIO
    if(selected_stage>=6) {
        phase(16);radio_error=radio_trial();
        if(radio_error){stop_remote();return bad(radio_error);}
    }
#endif
    if(xigua_mpss_runtime()) {
        phase(17);WdsRadioScope wds_radio_scope;
        printf("XIGUA MODEM: runtime service active; real GLINK/RMTFS polling until shutdown\n");
        ipa_firmware_start();
        ipa_metadata_start();
        ipa_irq_start();
        ipa_lease_start();
        ipa_context_start();
        ipa_state_start();
        printf("XIGUA MODEM: IPA phase17 fw=%d/%u metadata=%d/%u irq=%d lease=%d context=%d state=%d foundation=%d memory=%d/%u pages=%u\n",
            ipa_fw_error,ipa_fw_requested,ipa_metadata_error,ipa_metadata_attempted,ipa_irq_error,ipa_lease_error,ipa_context_error,
            ipa_state_error,ipa_foundation_error,ipa_memory_error,ipa_memory_verified,ipa_memory_pages);
        if((rc=ipa_isolation_start())){printf("XIGUA MODEM: IPA isolation rc=%d\n",rc);return bad(rc);}if((rc=ipa_tables_start()))return bad(rc);
        IpaProgramScope isolated_cleanup;
        if((rc=ipa_program_start()))return bad(rc);
        if((rc=ipa_prepare_stop_start()))return bad(rc);
        IpaStreamsScope stream_cleanup;
        if((rc=ipa_stream_start()))return bad(rc);
        IpaBootScope firmware_cleanup;
        if((rc=ipa_boot_start()))return bad(rc);
        if((rc=ipa_gsi_command_start()))return bad(rc);
        qm_readiness_init(&readiness,ms(),0x4000);
        pdc_start();
        while(!stopping()) {
            qm_readiness_tick(&readiness,&router,ms());
            qm_pdc_observer_tick(&pdc_observer,&router,ms());
            ipa_observe();
            if((rc=ipa_boot_poll()))return bad(rc);
            if((rc=ipa_stream_poll()))return bad(rc);
            if((rc=ipa_program_poll()))return bad(rc);
            if((rc=pump()))return bad(rc);
        }
        return watchdog_failed?bad(ECANCELED):0;
    }
    phase(15);
    stop_remote();
    if(stopping())return bad(ECANCELED);
    return selected_stage==4 || query_success==QmQueryCount ? 0 : bad(ENODATA);
}
void add(char *text,unsigned cap,unsigned *used,const char *format,...) __attribute__((format(printf,4,5)));
void add(char *text,unsigned cap,unsigned *used,const char *format,...) {
    if(*used>=cap)return;va_list args;va_start(args,format);int n=vsnprintf(text+*used,cap-*used,format,args);va_end(args);
    if(n>0)*used+=(unsigned)n<cap-*used?(unsigned)n:cap-*used-1;
}
}
extern "C" int xigua_mpss_cold_run(uint64_t pa,uintptr_t va,const QcomMdtImage *images,uint64_t end,uint32_t token,unsigned selected,
                                  const XiguaModemFirmwareSnapshot *snapshots) {
    const uint32_t bytes=selected>=4?XIGUA_MODEM_RMTFS_POOL_BYTES:XIGUA_MODEM_DMA_BYTES;
    if(!xigua_modem_dma_valid(pa,bytes)||!va||!images||!snapshots||!token)return EINVAL;
    if(!published.initialize())return ENOMEM;
    pool_pa=pa;pool_va=va;deadline=end;watchdog_token=token;selected_stage=selected;
    int rc=run(images,snapshots);
    if(!xigua_mpss_runtime()) {
        if(auth_ok[1]&&!scm_pending&&!sysmon_requested&&!stop_ack)stop_remote();
        shutdown();
    } else {
        /* The polling owner has returned. Keep firmware/DSM/RMTFS backing
         * reserved until platform reset; never claim PAS shutdown or free DMA. */
        printf("XIGUA MODEM: runtime polling ended; ownership retained for reset rc=%d\n",rc);
    }
    // Ownership is never guessed back on failure. No further DSM access occurs.
    if(!xigua_mpss_runtime()){close(gic);close(rsc);close(aoss);close(ipcc);close(mutex);close(smem);}
    publish();
    return rc;
}
extern "C" bool xigua_mpss_cold_quiesced(void) {
    bool mailbox_pending=qmp.state==QcomQmpLinkWait || qmp.state==QcomQmpChannelWait ||
                         qmp.state==QcomQmpAckWait || qmp.state==QcomQmpSending;
    return !scm_pending && !vote_result.pending && !ipa_clock_result.pending && !ipa_clock_retained && !ipa_irq_installed && !mailbox_pending &&
           (!init_ok[0] || shutdown_ok[0]) && (!init_ok[1] || shutdown_ok[1]);
}
namespace {
void publish() {
    char *text=formatted;const unsigned capacity=sizeof formatted;
    unsigned n=0;
    add(text,capacity,&n,"runtime_mode=%u ownership_retained_until_reset=%u\n",xigua_mpss_runtime()?1u:0u,xigua_mpss_runtime()?1u:0u);
    add(text,capacity,&n,"cold phase=%d error=%d fault=%llx scm_fn=%x x0=%lld x1=%llx pending=%u\n",stage,failure,fault,last_function,last_x0,last_x1,scm_pending);
    add(text,capacity,&n,"last_scm_at_failure fn=%x x0=%lld x1=%llx load_step=%u segment=%u offset=%llx chunk=%u\n",failure_function,failure_x0,failure_x1,load_step,load_segment,load_offset,load_chunk);
    add(text,capacity,&n,"dsm_assigned=%u votes_retained=%u rsc=%u/%u restored=%u pending=%u rails=%x/%x\n",dsm_assigned,votes_retained,vote_result.submitted,vote_result.completed,vote_result.restored,vote_result.pending,rails[0].address,rails[1].address);
    if(selected_stage>=4)add(text,capacity,&n,"rmtfs_memory pa=%llx bytes=%u assigned=%u x0=%lld x1=%llx hlos_test=%u pages=%u service_announced=%u storage_reads=%u\n",
        pool_pa+XIGUA_MODEM_RMTFS_OFFSET,XIGUA_MODEM_RMTFS_BYTES,rmtfs_assigned,rmtfs_x0,rmtfs_x1,rmtfs_tested,rmtfs_words,rmtfs_advertised,nv_loaded);
#if XIGUA_MODEM_RMTFS_SERVICE
    if(selected_stage>=5)add(text,capacity,&n,"rmtfs_service init=%d gpt_verified=%u nv_bytes=%u nv_disk_writes=0 open=%u close=%u iovec=%u alloc=%u error_query=%u rejected=%u foreign=%u io_errors=%u reply_drops=%u read_bytes=%llu ram_write_bytes=%llu last_message=%u last_reason=%u last_file=%u\n",
        rmtfs_init_error,nv_verified,nv_loaded,rmtfs.requests[1],rmtfs.requests[2],rmtfs.requests[3],rmtfs.requests[4],rmtfs.requests[5],
        rmtfs.rejected,rmtfs.foreign,rmtfs.io_errors,rmtfs_reply_drops,rmtfs.reads_to_modem,rmtfs.writes_to_ram,rmtfs.last_message,rmtfs.last_reason,rmtfs.last_file);
    if(selected_stage>=5)add(text,capacity,&n,"rmtfs_last_io sector=%u address=%x sectors=%u alloc_size=%u\n",
        rmtfs.last_sector,rmtfs.last_address,rmtfs.last_sectors,rmtfs.last_allocation);
    if(selected_stage>=5)add(text,capacity,&n,"rmtfs_eof_zero_bytes=%llu\n",rmtfs.eof_zero_bytes);
    for(unsigned i=0;selected_stage>=5&&i<rmtfs.reject_count&&i<8;++i) {
        const QmRmtfsReject &r=rmtfs.reject[i];
        add(text,capacity,&n,"rmtfs_reject=%u msg=%u reason=%u mask=%x file=%u caller=%u lengths=%u/%u/%u/%u direction=%u vectors=%u force=%u sector=%u address=%x sectors=%u allocation=%u\n",
            i,r.message,r.reason,r.mandatory_mask,r.file,r.caller,r.lengths[0],r.lengths[1],r.lengths[2],r.lengths[3],
            r.direction,r.vector_count,r.force_sync,r.sector,r.address,r.sectors,r.allocation);
    }
#endif
    add(text,capacity,&n,"images init=%u/%u auth=%u/%u written=%llu/%llu shutdown=%u/%u slave=%x ready_ms=%u\n",init_ok[0],init_ok[1],auth_ok[0],auth_ok[1],written[0],written[1],shutdown_ok[0],shutdown_ok[1],slave,ready_ms);
    add(text,capacity,&n,"glink up=%u version=%u broken=%u rx=%u tx=%u qrtr hello=%u services=%u rx=%u bad=%u queue=%u\n",glink_up,glink.version_agreed,glink.broken,glink.rx_messages,glink.tx_messages,router.hello_received,router.remote_count,router.rx_packets,router.rx_bad,tx_count);
    add(text,capacity,&n,"qrtr_flow confirm=%u resumed=%u resume_refused=%u tx=%u tx_refused=%u unrouted=%u\n",
        router.rx_confirm,router.resumes_sent,router.resumes_refused,router.tx_packets,router.tx_refused,router.rx_unrouted);
    add(text,capacity,&n,"qmi_completed=%u qmi_successful=%u service_overflow=%u\n",query_done,query_success,router.remote_overflow);
#if XIGUA_MODEM_RADIO
    if(selected_stage>=6) {
        #include "XiguaModemRadioLog.inc"
        /* 每命令细节经实时CDC printf输出；有界文件只保留上面inc内一行摘要。 */
    }
#endif
    #include "XiguaModemTftpLog.inc"
    #include "XiguaModemIpaFirmwareLog.inc"
    #include "XiguaModemIpaBcmLog.inc"
    #include "XiguaModemIpaClockLog.inc"
    #include "XiguaModemIpaRegistersLog.inc"
    #include "XiguaModemIpaFoundationLog.inc"
    #include "XiguaModemIpaMetadataLog.inc"
    #include "XiguaModemIpaIrqLog.inc"
    #include "XiguaModemIpaLeaseLog.inc"
    #include "XiguaModemIpaContextIrqLog.inc"
    #include "XiguaModemIpaStateLog.inc"
#include "XiguaModemIpaIsolationLog.inc"
#include "XiguaModemIpaTablesLog.inc"
#include "XiguaModemIpaProgramLog.inc"
#include "XiguaModemIpaPrepareStopLog.inc"
#include "XiguaModemIpaStreamsLog.inc"
#include "XiguaModemIpaBootLog.inc"
#include "XiguaModemGsiCommandLog.inc"
    #include "XiguaModemIpaLog.inc"
    #include "XiguaModemPdcLog.inc"
    #include "XiguaModemReadinessLog.inc"
    if(queries[QmUimCards].complete&&!queries[QmUimCards].result) {
        const QmStatus &u=queries[QmUimCards].status;
        add(text,capacity,&n,"uim_provision gw_primary=%x cdma_primary=%x gw_secondary=%x cdma_secondary=%x\n",
            u.provisioning_index[0],u.provisioning_index[1],u.provisioning_index[2],u.provisioning_index[3]);
        for(unsigned i=0;i<u.cards;++i)add(text,capacity,&n,"uim_apps slot=%u count=%u first_type=%u first_state=%u second_type=%u second_state=%u\n",
            i,u.application_count[i],u.application_type[i][0],u.application_state[i][0],u.application_type[i][1],u.application_state[i][1]);
    }
    add(text,capacity,&n,"qmp=%d watchdog_failed=%u crash=%.95s\n",qmp.state,watchdog_failed,crash);
    add(text,capacity,&n,"locator requests=%u answers=%u name=%.64s sysmon requested=%u response=%u result=%d error=%u ready=%u ack=%u stop_ack=%u\n",
        locator_requests,locator_answers,locator_name,sysmon_requested,sysmon_response,sysmon_result,sysmon_error,sysmon_ready,sysmon_ack,stop_ack);
    add(text,capacity,&n,"shutdown dtb_attempts=%u dtb_x0=%lld dtb_x1=%llx modem_attempts=%u modem_x0=%lld modem_x1=%llx\n",
        shutdown_attempts[0],shutdown_x0[0],shutdown_x1[0],shutdown_attempts[1],shutdown_x0[1],shutdown_x1[1]);
    for(unsigned i=0;i<router.remote_count&&i<QM_ROUTER_QRTR_MAX_REMOTE;++i) {
        if(n+90+2048>=capacity){add(text,capacity,&n,"service_log_omitted=%u\n",router.remote_count-i);break;}
        add(text,capacity,&n,"service=%u instance=%u node=%u port=%u\n",router.remote[i].service,router.remote[i].instance,router.remote[i].node,router.remote[i].port);
    }
    for(unsigned i=0;i<QmQueryCount;++i){const Query &q=queries[i];
        add(text,capacity,&n,"qmi=%s attempted=%u complete=%u result=%d error=%u cards=%u states=%u/%u registration=%u packet=%u mode=%u signal=%d radio=%u offline_present=%u offline_reason=%x restricted_present=%u restricted=%u\n",qm_operation((QmQuery)i)->name,q.attempted,q.complete,q.result,q.status.error,q.status.cards,q.status.card_state[0],q.status.card_state[1],q.status.registration,q.status.packet_status,q.status.operating_mode,q.status.signal_dbm,q.status.signal_radio,q.status.offline_reason_present,q.status.offline_reason,q.status.hardware_restricted_present,q.status.hardware_restricted);}
    if(!published.publish(text,n))printf("XIGUA MODEM: snapshot refused phase=%d bytes=%u capacity=%u\n",stage,n,(unsigned)sizeof(formatted));last_publish=ms();
    if(watchdog_token && xigua_unattended_phase_heartbeat(watchdog_token))watchdog_failed=true;
}
}
extern "C" unsigned xigua_mpss_cold_snapshot(char *text,unsigned capacity) {
    return published.copy(text,capacity);
}

extern "C" const unsigned xigua_baseband_retained_packet_hooks_v1=1;
extern "C" const unsigned xigua_commcenter_qrtr_capacity=XIGUA_BB_PORT_COUNT;
extern "C" int coachz_modem_data_send(uint32_t mux,const uint8_t *ip,uint32_t bytes){
    return baseband_send_packet(mux,ip,bytes);
}
extern "C" void coachz_modem_data_receiver(void (*receiver)(uint32_t,const uint8_t *,uint32_t,uint32_t)){
    baseband_set_receiver(receiver);
}
