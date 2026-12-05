/* Actual scoped stream writer, under the same mutex/registry as WiFi. */
struct AppsStreamTransaction {QcomSmmuLease lease;unsigned role,faulting;uint32_t gr1,cb;};
static int apps_stream_owned(AppsStreamTransaction *t){
    if(!t||t->role>=apps_dma_role_count()||!apps_locked(nullptr)||apps_controller.running!=2+t->role||apps_controller.count>QcomSmmuLeaseMax)return EBUSY;
    for(unsigned i=0;i<apps_controller.count;++i){const auto &l=apps_controller.leases[i];
        if(l.client==2+t->role&&l.handle==t->lease.handle){
            uint32_t stride=1u<<apps_controller.snapshot.page_shift;
            return l.state==(t->faulting?QcomSmmuLeaseStreamFaulting:QcomSmmuLeaseStreamAttaching)&&
                l.slot==t->lease.slot&&l.bank==t->lease.bank&&l.asid==t->lease.asid&&l.sid==t->lease.sid&&
                t->gr1==stride&&t->cb==(apps_controller.snapshot.global_pages+l.bank)*stride?0:EBUSY;
        }
    }return EBUSY;
}
static int apps_stream_read32(void *cookie,size_t at,uint32_t *out){
    auto *t=(AppsStreamTransaction *)cookie;if(apps_stream_owned(t)||!out||(at&3)||at>0xffffc)return EACCES;
    unsigned n=apps_controller.snapshot.slots;
    bool permitted=at==0||at==0x20||at==0x24||at==0x28||at==0x48||
        (at>=0x800&&at<0x800+4*n)||(at>=0xc00&&at<0xc00+4*n)||
        at==t->gr1+4*t->lease.bank||at==t->gr1+0x800+4*t->lease.bank||
        at==t->cb||at==t->cb+4||at==t->cb+0x10||at==t->cb+0x30||at==t->cb+0x38||at==t->cb+0x3c||at==t->cb+0x58||at==t->cb+0x7f4;
    return permitted?apps_read32(nullptr,(uint32_t)at,out):EACCES;
}
static int apps_stream_read64(void *cookie,size_t at,uint64_t *out){
    auto *t=(AppsStreamTransaction *)cookie;
    return !apps_stream_owned(t)&&out&&(at==t->cb+0x20||at==t->cb+0x28)?apps_read64(nullptr,(uint32_t)at,out):EACCES;
}
static int apps_stream_write32(void *cookie,size_t at,uint32_t value){
    auto *t=(AppsStreamTransaction *)cookie;if(apps_stream_owned(t))return EACCES;
    /* This qualified controller uses legacy SMS, not EXIDS. No global, CB,
     * fault-status, privilege or masked-SID write is admitted here. */
    bool permitted=(at==0x800+4*t->lease.slot&&value==(UINT32_C(0x80000000)|t->lease.sid))||
        (at==0xc00+4*t->lease.slot&&(value==(2u<<16)||(!t->faulting&&value==t->lease.bank)));
    if(!permitted)return EACCES;
    int rc=qcom_smmu_lease_mark_write(&apps_io,&apps_controller,2+t->role,t->lease.handle);if(rc)return rc;
    printf("XIGUA SMMU: before stream store role=%u slot=%u at=%lx value=%x\n",t->role,t->lease.slot,(unsigned long)at,value);
    apps_sleep(20);return apps_raw_write32((uint32_t)at,value);
}
static int apps_stream_write64(void *,size_t,uint64_t){return EACCES;}
static int apps_stream_barrier(void *cookie){return apps_stream_owned((AppsStreamTransaction *)cookie)?EACCES:apps_program_barrier();}
static int apps_stream_dma(unsigned role,uint32_t handle,const ArmSmmu4KContextConfig *cfg,
    XiguaAppsSmmuContextGuard guard,void *cookie,ArmSmmu4KStreamState *stream,XiguaAppsSmmuStreamResult *out,unsigned faulting){
    if(!out)return EINVAL;*out={};
    if(role>=apps_dma_role_count()||!handle||!cfg||!cfg->lower||!cfg->lower_tables||cfg->upper||cfg->upper_tables||
       !guard||!cookie||!stream||faulting>1||apps_dma_option(role)!=1)return out->error=EINVAL;
    if(faulting?(!stream->attached||stream->poisoned||stream->count!=1):(stream->attempted||stream->attached||stream->poisoned))return out->error=EBUSY;
    int rc=apps_enter();if(rc)return out->error=rc;
    rc=apps_open();AppsStreamTransaction t={};t.role=role;t.faulting=faulting;
    if(!rc)rc=qcom_smmu_lease_stream_begin(&apps_io,&apps_controller,2+role,handle,faulting,&t.lease);
    bool begun=!rc;
    if(begun){
        out->resource=apps_resource(t.lease);t.gr1=1u<<apps_controller.snapshot.page_shift;t.cb=(apps_controller.snapshot.global_pages+t.lease.bank)*t.gr1;
        ArmSmmu4KContextConfig actual=*cfg;actual.id0=apps_controller.id0;actual.id2=apps_controller.id2;
        if((apps_controller.id0&(1u<<8))||t.lease.sid!=apps_dma_sid(role)||cfg->asid!=t.lease.asid)rc=EAUTH;
        if(!rc&&faulting&&(stream->bank!=t.lease.bank||stream->streams[0].slot!=t.lease.slot||stream->streams[0].sid!=t.lease.sid||stream->id0!=apps_controller.id0||stream->scr0!=apps_controller.scr0))rc=EAUTH;
        if(!rc)rc=guard(cookie,role % 2,&out->resource,faulting);
        if(!rc)rc=apps_program_map();
        ArmSmmu4KIo io={&t,0x100000,apps_stream_read32,apps_stream_read64,apps_stream_write32,apps_stream_write64,apps_stream_barrier};
        if(!rc&&!faulting){
            /* The slot is still invalid and unchanged at begin. Establish a
             * faulting S2CR before the real library publishes its exact SID. */
            out->preparation_writes=1;rc=apps_stream_write32(&t,0xc00+4*t.lease.slot,2u<<16);
            if(!rc)rc=apps_stream_barrier(&t);uint32_t v=0;
            if(!rc)rc=apps_stream_read32(&t,0xc00+4*t.lease.slot,&v);
            if(!rc&&v!=(2u<<16))rc=EAUTH;
        }
        if(!rc){ArmSmmu4KStream entry={t.lease.slot,(uint16_t)t.lease.sid};
            out->stream_status=faulting?ArmSmmu4KFaultStreams(&io,stream,&out->hardware):
                ArmSmmu4KAttachStreams(&io,stream,&entry,1,t.lease.bank,&actual,&out->hardware);
            if(out->stream_status)rc=EIO;
            if(!rc&&(faulting?(stream->attached||out->hardware.streams_faulted!=1):(!stream->attached||out->hardware.streams_verified!=1)))rc=EAUTH;
        }
        int finish=qcom_smmu_lease_stream_finish(&apps_io,&apps_controller,2+role,handle,!rc,faulting);if(!rc)rc=finish;
        for(unsigned i=0;i<apps_controller.count;++i)if(apps_controller.leases[i].handle==handle){out->state=apps_controller.leases[i].state;out->mutation_attempted=apps_controller.leases[i].mutation_attempted;}
        if(!rc)for(unsigned i=0;i<apps_controller.count;++i)if(apps_controller.leases[i].state==QcomSmmuLeaseLegacyActive){
            QcomSmmuLease fresh;int e=qcom_smmu_lease_check(&apps_io,&apps_controller,apps_controller.leases[i].client,apps_controller.leases[i].handle,&fresh);if(e){rc=e;break;}
        }
    }
    out->error=rc;apps_leave();return rc;
}

extern "C" int xigua_apps_smmu_stream_ipa(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *cfg, XiguaAppsSmmuContextGuard guard, void *cookie,
    ArmSmmu4KStreamState *stream, XiguaAppsSmmuStreamResult *out, unsigned faulting)
{
    return apps_stream_dma(role < 2 ? role : apps_dma_role_count(),
        handle, cfg, guard, cookie, stream, out, faulting);
}

extern "C" int xigua_apps_smmu_stream_camera(unsigned role, uint32_t handle,
    const ArmSmmu4KContextConfig *cfg, XiguaAppsSmmuContextGuard guard, void *cookie,
    ArmSmmu4KStreamState *stream, XiguaAppsSmmuStreamResult *out, unsigned faulting)
{
    return apps_stream_dma(role < 2 ? 4 + role : apps_dma_role_count(),
        handle, cfg, guard, cookie, stream, out, faulting);
}
