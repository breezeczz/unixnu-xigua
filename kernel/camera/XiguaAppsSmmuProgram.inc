/* Same actual mutex/registry as WiFi. All maps and leases survive until reset. */
struct AppsContextTransaction {
    QcomSmmuLease lease;
    ArmSmmu4KContextImage expected;
    unsigned role,disabling;
    uint32_t gr1,cb;
};
static int apps_tx_owned(AppsContextTransaction *t){
    if(!t||t->role>=apps_dma_role_count()||!apps_locked(nullptr)||apps_controller.running!=2+t->role)return EBUSY;
    const QcomSmmuLease *l=nullptr;
    if(apps_controller.count>QcomSmmuLeaseMax)return EBUSY;
    for(unsigned i=0;i<apps_controller.count;++i)if(apps_controller.leases[i].client==2+t->role&&apps_controller.leases[i].handle==t->lease.handle)l=&apps_controller.leases[i];
    if(!l||l->bank!=t->lease.bank||l->slot!=t->lease.slot||l->asid!=t->lease.asid||
       l->state!=(t->disabling?QcomSmmuLeaseDisabling:QcomSmmuLeaseProgramming))return EBUSY;
    uint32_t stride=1u<<apps_controller.snapshot.page_shift;
    return t->gr1==stride&&t->cb==(apps_controller.snapshot.global_pages+l->bank)*stride?0:EBUSY;
}
static bool apps_tx_readable(AppsContextTransaction *t,size_t at,unsigned wide){
    if(apps_tx_owned(t)||at>0xfffff)return false;
    if(wide)return at==t->cb+0x20||at==t->cb+0x28;
    return at==0x20||at==0x24||at==0x28||at==t->gr1+4*t->lease.bank||at==t->gr1+0x800+4*t->lease.bank||
        at==t->cb||at==t->cb+4||at==t->cb+0x10||at==t->cb+0x30||at==t->cb+0x38||at==t->cb+0x3c||at==t->cb+0x58||at==t->cb+0x7f4;
}
static int apps_tx_read32(void *p,size_t at,uint32_t *out){auto *t=(AppsContextTransaction *)p;return apps_tx_readable(t,at,0)?apps_read32(nullptr,(uint32_t)at,out):EACCES;}
static int apps_tx_read64(void *p,size_t at,uint64_t *out){auto *t=(AppsContextTransaction *)p;return apps_tx_readable(t,at,1)?apps_read64(nullptr,(uint32_t)at,out):EACCES;}
static int apps_tx_write32(void *p,size_t at,uint32_t value){
    auto *t=(AppsContextTransaction *)p;if(apps_tx_owned(t)||at>0xfffff)return EACCES;
    bool permitted=(at==t->cb&&value==0)||(at==t->cb+0x610&&value==t->lease.asid)||(at==t->cb+0x7f0&&value==UINT32_MAX);
    if(!t->disabling)permitted=permitted||(at==t->cb&&value==t->expected.sctlr)||
        (at==t->gr1+4*t->lease.bank&&value==t->expected.cbar)||
        (at==t->gr1+0x800+4*t->lease.bank&&value==t->expected.cba2r)||
        (at==t->cb+0x10&&value==t->expected.tcr2)||(at==t->cb+0x30&&value==t->expected.tcr)||
        (at==t->cb+0x38&&value==t->expected.mair0)||(at==t->cb+0x3c&&value==t->expected.mair1);
    /* FSR/ACTLR, every stream route and every other bank are excluded. */
    if(!permitted)return EACCES;
    int rc=qcom_smmu_lease_mark_write(&apps_io,&apps_controller,2+t->role,t->lease.handle);if(rc)return rc;
    printf("XIGUA SMMU: before context store role=%u bank=%u at=%lx value=%x\n",t->role,t->lease.bank,(unsigned long)at,value);
    apps_sleep(20);return apps_raw_write32((uint32_t)at,value);
}
static int apps_tx_write64(void *p,size_t at,uint64_t value){
    auto *t=(AppsContextTransaction *)p;if(apps_tx_owned(t)||t->disabling||
       !((at==t->cb+0x20&&value==t->expected.ttbr0)||(at==t->cb+0x28&&value==t->expected.ttbr1)))return EACCES;
    int rc=qcom_smmu_lease_mark_write(&apps_io,&apps_controller,2+t->role,t->lease.handle);if(rc)return rc;
    printf("XIGUA SMMU: before context store64 role=%u bank=%u at=%lx value=%llx\n",t->role,t->lease.bank,(unsigned long)at,(unsigned long long)value);
    apps_sleep(20);return apps_raw_write64((uint32_t)at,value);
}
static int apps_tx_barrier(void *p){return apps_tx_owned((AppsContextTransaction *)p)?EACCES:apps_program_barrier();}
static QcomSmmuLeaseContext apps_tx_image(const ArmSmmu4KContextImage &v,uint32_t actlr){
    return {v.ttbr0,v.ttbr1,v.cbar,v.cba2r,v.sctlr,v.tcr,v.tcr2,v.mair0,v.mair1,actlr};
}
static int apps_dma_transaction(unsigned role,uint32_t handle,const ArmSmmu4KContextConfig *cfg,
    XiguaAppsSmmuContextGuard guard,void *cookie,XiguaAppsSmmuContextResult *out,unsigned disabling){
    if(!out)return EINVAL;*out={};
    if(role>=apps_dma_role_count()||!handle||!cfg||!guard||!cookie||!cfg->lower||!cfg->lower_tables||cfg->upper||cfg->upper_tables||apps_dma_option(role)!=1)return EINVAL;
    int rc=apps_enter();if(rc)return out->error=rc;
    rc=apps_open();AppsContextTransaction t={};t.role=role;t.disabling=disabling;
    if(!rc){QcomSmmuLease check;rc=qcom_smmu_lease_check(&apps_io,&apps_controller,2+role,handle,&check);}
    if(!rc)rc=disabling?qcom_smmu_lease_disable_begin(&apps_io,&apps_controller,2+role,handle,&t.lease):
        qcom_smmu_lease_isolated_begin(&apps_io,&apps_controller,2+role,handle,&t.lease);
    bool begun=!rc;
    if(begun){
        out->resource=apps_resource(t.lease);out->actlr_before=t.lease.prior_actlr;
        if(t.lease.sid!=apps_dma_sid(role)||cfg->asid!=t.lease.asid)rc=EAUTH;
        ArmSmmu4KContextConfig actual=*cfg;actual.id0=apps_controller.id0;actual.id2=apps_controller.id2;
        if(!rc){out->program_status=ArmSmmu4KEncodeContext(&actual,&t.expected);if(out->program_status)rc=EAUTH;}
        if(!rc)rc=guard(cookie,role % 2,&out->resource,disabling);
        if(!rc)rc=apps_program_map();
        t.gr1=1u<<apps_controller.snapshot.page_shift;t.cb=(apps_controller.snapshot.global_pages+t.lease.bank)*t.gr1;
        if(!rc){
            ArmSmmu4KIo io={&t,0x100000,apps_tx_read32,apps_tx_read64,apps_tx_write32,apps_tx_write64,apps_tx_barrier};
            out->program_status=disabling?ArmSmmu4KDisableOwnedContext(&io,t.lease.bank,&actual,10000,&out->hardware):
                ArmSmmu4KProgramDisabledContextPreserveFaults(&io,t.lease.bank,&actual,10000,&out->hardware);
            if(out->program_status)rc=EIO;
            if(!rc&&(!out->hardware.tlb_synchronized||
               (disabling?!out->hardware.disabled_verified:(!out->hardware.enabled||!out->hardware.readback_valid))))rc=EAUTH;
        }
        if(!rc)rc=apps_read32(nullptr,t.cb+4,&out->actlr_after);
        QcomSmmuLeaseContext expected=apps_tx_image(out->hardware.readback,t.lease.prior_actlr);
        int finish=disabling?qcom_smmu_lease_disable_finish(&apps_io,&apps_controller,2+role,handle,!rc):
            qcom_smmu_lease_isolated_finish(&apps_io,&apps_controller,2+role,handle,!rc,&expected);
        if(!rc)rc=finish;
        for(unsigned i=0;i<apps_controller.count;++i)if(apps_controller.leases[i].handle==handle){out->state=apps_controller.leases[i].state;out->mutation_attempted=apps_controller.leases[i].mutation_attempted;}
        /* Also retain the exact legacy WiFi image under this same lock. */
        if(!rc)for(unsigned i=0;i<apps_controller.count;++i)if(apps_controller.leases[i].state==QcomSmmuLeaseLegacyActive){
            QcomSmmuLease fresh;int e=qcom_smmu_lease_check(&apps_io,&apps_controller,apps_controller.leases[i].client,apps_controller.leases[i].handle,&fresh);if(e){rc=e;break;}
        }
    }
    out->error=rc;apps_leave();return rc;
}
extern "C" int xigua_apps_smmu_program_ipa(unsigned role,uint32_t handle,const ArmSmmu4KContextConfig *cfg,XiguaAppsSmmuContextGuard guard,void *cookie,XiguaAppsSmmuContextResult *out)
{return apps_dma_transaction(role < 2 ? role : apps_dma_role_count(),handle,cfg,guard,cookie,out,0);}
extern "C" int xigua_apps_smmu_disable_ipa(unsigned role,uint32_t handle,const ArmSmmu4KContextConfig *cfg,XiguaAppsSmmuContextGuard guard,void *cookie,XiguaAppsSmmuContextResult *out)
{return apps_dma_transaction(role < 2 ? role : apps_dma_role_count(),handle,cfg,guard,cookie,out,1);}

extern "C" int xigua_apps_smmu_program_camera(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *cfg, XiguaAppsSmmuContextGuard guard, void *cookie,
    XiguaAppsSmmuContextResult *out)
{
    return apps_dma_transaction(role < 2 ? 4 + role : apps_dma_role_count(),
        handle, cfg, guard, cookie, out, 0);
}

extern "C" int xigua_apps_smmu_disable_camera(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *cfg, XiguaAppsSmmuContextGuard guard, void *cookie,
    XiguaAppsSmmuContextResult *out)
{
    return apps_dma_transaction(role < 2 ? 4 + role : apps_dma_role_count(),
        handle, cfg, guard, cookie, out, 1);
}
