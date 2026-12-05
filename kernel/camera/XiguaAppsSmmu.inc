/* Shared implementation with native OS primitives or real-mutex host fixtures.
 * apps_option/map/read/lock/thread primitives are supplied by the OS adapter. */
#include "QcomSmmuLease.h"
#include "XiguaAppsSmmu.h"
#include "XiguaCameraAppsSmmu.h"
static unsigned apps_dma_role_count() { return 6; }
static uint16_t apps_dma_sid(unsigned role)
{
    static const uint16_t sids[] = {0x4a0, 0x4a2, 0x1940, 0x1947, 0x800, 0x820};
    return role < 6 ? sids[role] : 0;
}
static int apps_dma_option(unsigned role)
{
    if (role >= 4) return apps_camera_option();
    if (role >= 2) return apps_iris3_option();
    return apps_option();
}
static QcomSmmuLeaseController apps_controller;
static uintptr_t apps_owner;
static int apps_locked(void *){uintptr_t owner=__atomic_load_n(&apps_owner,__ATOMIC_ACQUIRE);return owner&&owner==apps_thread_id();}
static QcomSmmuLeaseIo apps_io={{nullptr,0x100000,apps_read32,apps_read64},apps_locked};
static int apps_enter(){int rc=apps_lock();if(rc)return rc;__atomic_store_n(&apps_owner,apps_thread_id(),__ATOMIC_RELEASE);return 0;}
static void apps_leave(){__atomic_store_n(&apps_owner,(uintptr_t)0,__ATOMIC_RELEASE);apps_unlock();}
static int apps_open(){
    int rc=apps_map();if(rc)return rc;
    uint32_t id0=0,id1=0,id2=0;
    if(apps_read32(nullptr,0x20,&id0)||apps_read32(nullptr,0x24,&id1)||apps_read32(nullptr,0x28,&id2))return EFAULT;
    return id0==0x4c017e69&&id1==0x60000046&&id2==0x5111?0:ENOTSUP;
}
static void apps_trace(const char *step,int rc,uint32_t handle){
    const QcomSmmuReadResult &r=apps_controller.snapshot;unsigned bank=UINT32_MAX,slot=UINT32_MAX,asid=UINT32_MAX;
    for(unsigned i=0;i<apps_controller.count&&i<QcomSmmuLeaseMax;++i)if(apps_controller.leases[i].handle==handle){bank=apps_controller.leases[i].bank;slot=apps_controller.leases[i].slot;asid=apps_controller.leases[i].asid;}
    QcomSmmuReadBank b={};if(bank<r.banks&&bank<QcomSmmuReadMax)b=r.contexts[bank];
    printf("XIGUA SMMU: %s rc=%d running=%u poison=%u complete=%u io=%d failed=%x/%u cfg=%x/%x want=%u/%u/%u seen=%u/%u/%u/%u cb=%x/%x/%x/%x asid=%u\n",
        step,rc,apps_controller.running,apps_controller.poisoned,r.complete,r.io_error,r.failed_offset,r.failed_width,
        apps_controller.scr0,r.scr0,slot,bank,asid,r.targets[0].matches,r.targets[0].slot,r.targets[0].bank,r.targets[0].bank_routes,
        b.cbar,b.cba2r,b.sctlr,b.fsr,(unsigned)((r.targets[0].ttbr0>>48)&65535));
}
extern "C" int xigua_apps_smmu_expect_wifi(void){
    int mode=apps_option();if(mode<=0)return mode<0?EINVAL:0;
#ifdef XIGUA_IOS27_APPS_SMMU_NO_WIFI
    if(apps_no_wifi_option())return EBUSY;
#endif
    int rc=apps_enter();if(rc)return rc;rc=apps_open();if(!rc)rc=qcom_smmu_lease_expect(&apps_io,&apps_controller,1);apps_leave();return rc;
}
extern "C" int xigua_apps_smmu_wifi_begin(XiguaAppsSmmuWifi *s){
    if(!s)return EINVAL;*s={};int mode=apps_option();if(mode<=0)return mode<0?EINVAL:0;
#ifdef XIGUA_IOS27_APPS_SMMU_NO_WIFI
    if(apps_no_wifi_option())return EBUSY;
#endif
    int rc=apps_enter();if(rc)return rc;rc=apps_open();if(!rc)rc=qcom_smmu_lease_legacy_begin(&apps_io,&apps_controller,1);
    if(rc){apps_leave();return rc;}s->active=1;return 0;
}
extern "C" int xigua_apps_smmu_wifi_reserve(XiguaAppsSmmuWifi *s,unsigned slot,unsigned bank,unsigned asid,unsigned sid){
    if(!s)return EINVAL;if(!s->active)return 0;
    if(!apps_locked(nullptr)||s->handle||sid!=0x1401)return EBUSY;
    return qcom_smmu_lease_reserve_exact(&apps_io,&apps_controller,1,(uint16_t)sid,slot,bank,asid,&s->handle);
}
extern "C" int xigua_apps_smmu_wifi_will_write(XiguaAppsSmmuWifi *s){
    if(!s)return EINVAL;if(!s->active)return 0;
    if(!apps_locked(nullptr)||!s->handle)return EBUSY;s->mutated=1;return 0;
}
extern "C" int xigua_apps_smmu_wifi_finish(XiguaAppsSmmuWifi *s,unsigned success){
    if(!s||success>1)return EINVAL;if(!s->active)return 0;
    if(!apps_locked(nullptr))return EBUSY;
    int rc=qcom_smmu_lease_legacy_finish(&apps_io,&apps_controller,1,s->handle,success,s->mutated);
    apps_trace("wifi-finish",rc,s->handle);
    s->active=0;apps_leave();return rc;
}
static void apps_status(XiguaAppsSmmuStatus *s){
    s->wifi_settled=!!(apps_controller.settled&2);s->poisoned=apps_controller.poisoned;s->count=apps_controller.count;
}
static XiguaAppsSmmuResource apps_resource(const QcomSmmuLease &l){return {l.handle,l.slot,l.bank,l.asid};}
extern "C" int xigua_apps_smmu_check_ipa(unsigned role,uint32_t handle,XiguaAppsSmmuResource *out){
    if(!out||role>1||!handle)return EINVAL;*out={};
    if(apps_option()!=1)return EACCES;
    int rc=apps_enter();if(rc)return rc;rc=apps_open();QcomSmmuLease l={};
    if(!rc)rc=qcom_smmu_lease_check(&apps_io,&apps_controller,2+role,handle,&l);
    if(!rc&&((l.state!=QcomSmmuLeaseReserved&&l.state!=QcomSmmuLeaseIsolatedActive&&l.state!=QcomSmmuLeaseDormant&&l.state!=QcomSmmuLeaseStreamActive&&l.state!=QcomSmmuLeaseStreamFaulted)||l.sid!=(role?0x4a2u:0x4a0u)))rc=EBUSY;
    if(!rc)*out=apps_resource(l);apps_leave();return rc;
}
static int apps_check_ipa_pair(const uint32_t handles[2],XiguaAppsSmmuResource out[2],unsigned operational){
    if(!out)return EINVAL;out[0]={};out[1]={};
    if(!handles||!handles[0]||!handles[1]||handles[0]==handles[1])return EINVAL;
    if(apps_option()!=1)return EACCES;
    int rc=apps_enter();if(rc)return rc;rc=apps_open();QcomSmmuLease leases[2]={};
    const unsigned clients[2]={2,3};
    if(!rc)rc=operational?qcom_smmu_lease_check_active_pair(&apps_io,&apps_controller,clients,handles,leases):qcom_smmu_lease_check_pair(&apps_io,&apps_controller,clients,handles,leases);
    for(unsigned i=0;!rc&&i<2;++i){const auto &l=leases[i];
        if((l.state!=QcomSmmuLeaseReserved&&l.state!=QcomSmmuLeaseIsolatedActive&&l.state!=QcomSmmuLeaseDormant&&l.state!=QcomSmmuLeaseStreamActive&&l.state!=QcomSmmuLeaseStreamFaulted)||l.sid!=(i?0x4a2u:0x4a0u))rc=EBUSY;
    }
    if(!rc){out[0]=apps_resource(leases[0]);out[1]=apps_resource(leases[1]);}apps_leave();return rc;
}
extern "C" int xigua_apps_smmu_check_ipa_pair(const uint32_t handles[2],XiguaAppsSmmuResource out[2]){return apps_check_ipa_pair(handles,out,0);}
extern "C" int xigua_apps_smmu_check_ipa_runtime_pair(const uint32_t handles[2],XiguaAppsSmmuResource out[2]){return apps_check_ipa_pair(handles,out,1);}
extern "C" int xigua_apps_smmu_observe_ipa_faults(const XiguaAppsSmmuStatus *leases,XiguaAppsSmmuFaultObservation out[2]){
    if(!out)return EINVAL;out[0]={};out[1]={};
    if(!leases||leases->error||!leases->checked_ap||!leases->checked_uc||
       !leases->ap.handle||!leases->uc.handle)return EINVAL;
    if(apps_option()!=1)return EACCES;
    int rc=apps_enter();if(rc)return rc;rc=apps_open();
    for(unsigned role=0;!rc&&role<2;++role){
        QcomSmmuLeaseFaultObservation v={};const XiguaAppsSmmuResource &expected=role?leases->uc:leases->ap;
        rc=qcom_smmu_lease_observe_default_fault(&apps_io,&apps_controller,2+role,expected.handle,&v);
        if(!rc&&(v.lease.sid!=(role?0x4a2u:0x4a0u)||v.lease.slot!=expected.slot||
           v.lease.bank!=expected.bank||v.lease.asid!=expected.asid))rc=EBUSY;
        out[role].error=rc;
        if(!rc){
            out[role].resource=apps_resource(v.lease);out[role].sid=v.lease.sid;
            out[role].scr0=v.scr0;out[role].id0=v.id0;out[role].id1=v.id1;out[role].id2=v.id2;
            out[role].reads=v.reads;out[role].observed=v.observed;out[role].unmatched_fault=v.unmatched_fault;
            out[role].matching_routes=v.matching_routes;out[role].bank_routes=v.bank_routes;out[role].bank_enabled=v.bank_enabled;
        }
    }
    apps_leave();return rc;
}
#ifdef XIGUA_IOS27_APPS_SMMU_NO_WIFI
/* Under the broker mutex, check the stock PCIe root/endpoint and IPA WLAN
 * SIDs. The image supplies no Wi-Fi owner. This settles the empty legacy
 * slot and leaves all SMMU registers and the Wi-Fi lease untouched. */
static int apps_settle_unselected_wifi(){
    if(apps_controller.required||apps_controller.settled||apps_controller.running||
       apps_controller.count||apps_controller.poisoned)return EBUSY;
    const uint16_t routes[][2]={{0x1400,0x1401},{0x4a1,0x1401}};
    uint32_t scr0=0;
    auto &snapshot=apps_controller.snapshot;
    for(const auto &pair:routes){
        int rc=qcom_smmu_read_routes(&apps_io.registers,pair,&snapshot);
        if(rc||snapshot.complete!=QcomSmmuReadFullComplete)return rc==QcomSmmuReadChanged?EBUSY:EIO;
        if(snapshot.id0!=0x4c017e69||snapshot.id1!=0x60000046||snapshot.id2!=0x5111||
           (scr0&&snapshot.scr0!=scr0)||snapshot.global_fault||
           (snapshot.scr0&1)||!(snapshot.scr0&(1u<<10))||
           snapshot.targets[0].matches||snapshot.targets[1].matches)return EBUSY;
        scr0=snapshot.scr0;
    }
    int rc=qcom_smmu_lease_expect(&apps_io,&apps_controller,1);
    if(!rc)rc=qcom_smmu_lease_legacy_begin(&apps_io,&apps_controller,1);
    if(!rc)rc=qcom_smmu_lease_legacy_finish(&apps_io,&apps_controller,1,0,0,0);
    return rc;
}
#endif
extern "C" int xigua_apps_smmu_reserve_ipa(XiguaAppsSmmuStatus *s){
    if(!s)return EINVAL;*s={};int mode=apps_option();if(mode<=0){s->error=mode<0?EINVAL:0;return s->error;}s->requested=1;
#ifdef XIGUA_IOS27_APPS_SMMU_NO_WIFI
    const int no_wifi=apps_no_wifi_option();
    if(no_wifi<0){s->error=EINVAL;return s->error;}
#endif
    uint64_t until=apps_now_ms()+5000;
    for(;;){
        int rc=apps_enter();if(rc){s->error=rc;return rc;}rc=apps_open();
#ifdef XIGUA_IOS27_APPS_SMMU_NO_WIFI
        if(!rc&&no_wifi){
            rc=apps_settle_unselected_wifi();
            s->wifi_unselected_attested=!rc;
            printf("XIGUA SMMU: unselected Wi-Fi check rc=%d attested=%u\n",rc,s->wifi_unselected_attested);
        }
#endif
        if(rc){s->error=rc;apps_status(s);apps_leave();return rc;}
        if(apps_controller.required&&apps_controller.settled==apps_controller.required&&!apps_controller.running)break;
        apps_status(s);apps_leave();
        if(apps_now_ms()>=until){s->error=ETIMEDOUT;return s->error;}apps_sleep(10);
    }
    uint32_t ap=0,uc=0;QcomSmmuLease l={};
    int rc=qcom_smmu_lease_reserve(&apps_io,&apps_controller,2,0x4a0,&ap);
    if(!rc)rc=qcom_smmu_lease_check(&apps_io,&apps_controller,2,ap,&l);
    if(!rc){s->ap=apps_resource(l);s->checked_ap=1;rc=qcom_smmu_lease_reserve(&apps_io,&apps_controller,3,0x4a2,&uc);}
    if(!rc)rc=qcom_smmu_lease_check(&apps_io,&apps_controller,3,uc,&l);
    if(!rc){s->uc=apps_resource(l);s->checked_uc=1;}
    for(unsigned i=0;!rc&&i<apps_controller.count;++i){
        const QcomSmmuLease &legacy=apps_controller.leases[i];
        if(legacy.client==1&&legacy.state==QcomSmmuLeaseLegacyActive){
            rc=qcom_smmu_lease_check(&apps_io,&apps_controller,1,legacy.handle,&l);
            if(!rc)s->wifi_active=1;
        }
    }
    s->error=rc;apps_status(s);apps_leave();return rc;
}

extern "C" int xigua_apps_smmu_camera_ready(void)
{
    if (apps_camera_option() != 1) return EACCES;
    int rc = apps_enter();
    if (rc) return rc;
    if (apps_controller.poisoned)
        rc = EBUSY;
    else if (!apps_controller.required || apps_controller.settled != apps_controller.required ||
             apps_controller.running)
        rc = EAGAIN;
    apps_leave();
    return rc;
}

extern "C" int xigua_apps_smmu_reserve_camera(XiguaAppsSmmuResource routes[2])
{
    if (!routes) return EINVAL;
    routes[0] = {};
    routes[1] = {};
    if (apps_camera_option() != 1) return EACCES;
    int rc = apps_enter();
    if (rc) return rc;
    rc = apps_open();
    const unsigned clients[] = {6, 7};
    uint32_t handles[2] = {};
    for (unsigned role = 0; !rc && role < 2; ++role) {
        for (unsigned i = 0; i < apps_controller.count; ++i) {
            const auto &lease = apps_controller.leases[i];
            if (lease.client == clients[role]) {
                const bool reusable = lease.state == QcomSmmuLeaseReserved ||
                    (lease.state == QcomSmmuLeaseDormant && lease.route_mode == 2);
                if (!reusable || lease.sid != apps_dma_sid(4 + role))
                    rc = EBUSY;
                else
                    handles[role] = lease.handle;
                break;
            }
        }
        if (!rc && !handles[role])
            rc = qcom_smmu_lease_reserve(&apps_io, &apps_controller, clients[role],
                apps_dma_sid(4 + role), &handles[role]);
    }
    QcomSmmuLease leases[2] = {};
    if (!rc)
        rc = qcom_smmu_lease_check_pair(&apps_io, &apps_controller, clients, handles, leases);
    if (!rc) {
        routes[0] = apps_resource(leases[0]);
        routes[1] = apps_resource(leases[1]);
    }
    apps_leave();
    return rc;
}

extern "C" int xigua_apps_smmu_check_camera(const uint32_t handles[2],
    XiguaAppsSmmuResource routes[2], unsigned active)
{
    if (!handles || !routes || active > 1) return EINVAL;
    routes[0] = {};
    routes[1] = {};
    if (apps_camera_option() != 1) return EACCES;
    int rc = apps_enter();
    if (rc) return rc;
    rc = apps_open();
    const unsigned clients[] = {6, 7};
    QcomSmmuLease leases[2] = {};
    if (!rc)
        rc = active ? qcom_smmu_lease_check_active_pair(&apps_io, &apps_controller, clients, handles, leases) :
            qcom_smmu_lease_check_pair(&apps_io, &apps_controller, clients, handles, leases);
    if (!rc) {
        if (leases[0].sid != apps_dma_sid(4) || leases[1].sid != apps_dma_sid(5))
            rc = EBUSY;
        else {
            routes[0] = apps_resource(leases[0]);
            routes[1] = apps_resource(leases[1]);
        }
    }
    apps_leave();
    return rc;
}
