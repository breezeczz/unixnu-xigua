/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomSmmuLease.h"
#include <string.h>
#define MAGIC UINT32_C(0x534c5333)
static int gate(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client){
    if(!io||!c||!client||client>7||!io->locked||!io->registers.read32||!io->registers.read64)return QcomSmmuLeaseArgument;
    if(!io->locked(io->registers.context))return QcomSmmuLeaseLock;
    if(!c->magic){c->magic=MAGIC;c->binding=(uintptr_t)io->registers.context;c->next_handle=1;}
    if(c->magic!=MAGIC||c->binding!=(uintptr_t)io->registers.context)return QcomSmmuLeaseArgument;
    return c->poisoned?QcomSmmuLeasePoisoned:0;
}
static int snapshot_pair(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,const uint16_t ids[2]){
    int rc=qcom_smmu_read_routes(&io->registers,ids,&c->snapshot);
    if(rc||c->snapshot.complete!=QcomSmmuReadFullComplete||c->snapshot.global_fault)return QcomSmmuLeaseIoError;
    if(!c->id0){c->id0=c->snapshot.id0;c->id1=c->snapshot.id1;c->id2=c->snapshot.id2;c->scr0=c->snapshot.scr0;}
    return c->id0==c->snapshot.id0&&c->id1==c->snapshot.id1&&c->id2==c->snapshot.id2&&c->scr0==c->snapshot.scr0?0:QcomSmmuLeaseChanged;
}
static int snapshot(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,uint16_t sid){
    uint16_t ids[2]={sid,(uint16_t)(sid^1)};return snapshot_pair(io,c,ids);
}
static int held_bank(const QcomSmmuLeaseController *c,unsigned bank){
    for(unsigned i=0;i<c->count;++i)if(c->leases[i].bank==bank)return 1;
    return 0;
}
static int held_slot(const QcomSmmuLeaseController *c,unsigned slot){
    for(unsigned i=0;i<c->count;++i)if(c->leases[i].slot==slot)return 1;
    return 0;
}
static int slot_live(const QcomSmmuReadResult *r,unsigned slot){return r->exids?!!(r->s2crs[slot]&0x400):!!(r->smrs[slot]&UINT32_C(0x80000000));}
static int bank_free(const QcomSmmuLeaseController *c,unsigned bank){
    const QcomSmmuReadResult *r=&c->snapshot;
    return r->complete==QcomSmmuReadFullComplete&&bank>=r->stage2_banks&&bank<r->banks&&!held_bank(c,bank)&&
        !r->contexts[bank].routes&&!(r->contexts[bank].sctlr&1)&&!(r->contexts[bank].fsr&QCOM_SMMU_CONTEXT_FAULT_MASK);
}
static int asids_except(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,uint8_t used[256],uint32_t skip,unsigned skip_bank){
    memset(used,0,256);used[0]=1;
    const QcomSmmuReadResult *r=&c->snapshot;
    for(unsigned i=0;i<c->count;++i)if(c->leases[i].handle!=skip)used[c->leases[i].asid]=1;
    for(unsigned b=0;b<r->banks;++b){
        if(b==skip_bank)continue;
        const QcomSmmuReadBank *v=&r->contexts[b];if(!v->routes&&!(v->sctlr&1))continue;
        size_t base=(size_t)(r->global_pages+b)<<r->page_shift;
        uint64_t lo=0,hi=0,lo2=0,hi2=0;uint32_t cid=0,cid2=0;
        if(v->cba2r&1){
        if(io->registers.read64(io->registers.context,(uint32_t)base+0x20,&lo)||
           io->registers.read64(io->registers.context,(uint32_t)base+0x28,&hi)||
           io->registers.read64(io->registers.context,(uint32_t)base+0x20,&lo2)||
           io->registers.read64(io->registers.context,(uint32_t)base+0x28,&hi2))return QcomSmmuLeaseIoError;
        if(lo!=lo2||hi!=hi2)return QcomSmmuLeaseChanged;
        used[(lo>>48)&255]=used[(hi>>48)&255]=1;
        }else{
            /* AArch32 uses CONTEXTIDR; do not issue64-bit TTBR accesses to
             * an unrelated short-descriptor bank. */
            if(io->registers.read32(io->registers.context,(uint32_t)base+0x34,&cid)||
               io->registers.read32(io->registers.context,(uint32_t)base+0x34,&cid2))return QcomSmmuLeaseIoError;
            if(cid!=cid2)return QcomSmmuLeaseChanged;used[cid&255]=1;
        }
    }
    return 0;
}
static int asids(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,uint8_t used[256],uint32_t skip)
{return asids_except(io,c,used,skip,UINT32_MAX);}
static QcomSmmuLease *smmu_lease_lookup(QcomSmmuLeaseController *c,unsigned client,uint32_t handle){
    for(unsigned i=0;i<c->count;++i)if(c->leases[i].client==client&&c->leases[i].handle==handle)return &c->leases[i];
    return NULL;
}
static int context_read(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned bank,QcomSmmuLeaseContext *v){
    const QcomSmmuReadResult *r=&c->snapshot;uint32_t stride=1u<<r->page_shift,cb=(r->global_pages+bank)*stride;
    memset(v,0,sizeof *v);
    if(io->registers.read32(io->registers.context,stride+4*bank,&v->cbar)||
       io->registers.read32(io->registers.context,stride+0x800+4*bank,&v->cba2r))return QcomSmmuLeaseIoError;
    if(!(v->cba2r&1))return QcomSmmuLeaseChanged;
    if(io->registers.read32(io->registers.context,cb,&v->sctlr)||
       io->registers.read32(io->registers.context,cb+4,&v->actlr)||
       io->registers.read32(io->registers.context,cb+0x30,&v->tcr)||
       io->registers.read32(io->registers.context,cb+0x10,&v->tcr2)||
       io->registers.read32(io->registers.context,cb+0x38,&v->mair0)||
       io->registers.read32(io->registers.context,cb+0x3c,&v->mair1)||
       io->registers.read64(io->registers.context,cb+0x20,&v->ttbr0)||
       io->registers.read64(io->registers.context,cb+0x28,&v->ttbr1))return QcomSmmuLeaseIoError;
    return 0;
}
static int isolated_check(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,QcomSmmuLease *l,const QcomSmmuLeaseContext *expected,unsigned route_mode,unsigned target){
    const QcomSmmuReadResult *r=&c->snapshot;const QcomSmmuReadBank *b=&r->contexts[l->bank];
    if((r->scr0&1)||!(r->scr0&(1u<<10))||(b->fsr&QCOM_SMMU_CONTEXT_FAULT_MASK)||route_mode>2)return QcomSmmuLeaseChanged;
    if(!route_mode){
        if(r->targets[target].matches||b->routes||r->smrs[l->slot]!=l->prior_smr||r->s2crs[l->slot]!=l->prior_s2cr)return QcomSmmuLeaseChanged;
    }else{
        if((r->scr0&0x407)!=0x406)return QcomSmmuLeaseChanged;
        uint32_t smr=(r->exids?0:UINT32_C(0x80000000))|l->sid;
        uint32_t s2cr=(route_mode==1?l->bank:UINT32_C(2)<<16)|(r->exids?0x400:0);
        const QcomSmmuReadRoute *v=&r->targets[target];
        if(v->matches!=1||v->slot!=l->slot||v->mask||r->smrs[l->slot]!=smr||r->s2crs[l->slot]!=s2cr||
           b->routes!=(route_mode==1?1u:0u))return QcomSmmuLeaseChanged;
    }
    QcomSmmuLeaseContext a,b2;int rc=context_read(io,c,l->bank,&a);if(rc)return rc;
    rc=context_read(io,c,l->bank,&b2);if(rc)return rc;
    if(memcmp(&a,&b2,sizeof a)||memcmp(&a,expected,sizeof a)||
       a.actlr!=l->prior_actlr||!(a.cba2r&1)||((a.cbar>>16)&3)!=1||
       (a.ttbr0>>48)!=l->asid||(a.ttbr1>>48)!=l->asid)return QcomSmmuLeaseChanged;
    uint8_t used[256];rc=asids_except(io,c,used,l->handle,l->bank);
    return rc?rc:(used[l->asid]?QcomSmmuLeaseChanged:0);
}
static int reserve(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint16_t sid,unsigned slot,unsigned bank,unsigned asid,uint32_t *handle){
    if(!handle||!asid||asid>255||c->count>=QcomSmmuLeaseMax||!c->next_handle)return QcomSmmuLeaseArgument;
    const QcomSmmuReadResult *r=&c->snapshot;
    if(slot>=r->slots||slot_live(r,slot)||held_slot(c,slot)||!bank_free(c,bank)||r->targets[0].matches)return QcomSmmuLeaseBusy;
    for(unsigned i=0;i<c->count;++i)if(c->leases[i].sid==sid||c->leases[i].asid==asid)return QcomSmmuLeaseBusy;
    uint8_t used[256];int rc=asids(io,c,used,0);if(rc)return rc;if(used[asid])return QcomSmmuLeaseBusy;
    QcomSmmuLease *l=&c->leases[c->count++];memset(l,0,sizeof *l);l->handle=c->next_handle++;l->client=client;l->sid=sid;l->slot=slot;l->bank=bank;l->asid=asid;l->state=QcomSmmuLeaseReserved;l->prior_smr=r->smrs[slot];l->prior_s2cr=r->s2crs[slot];l->prior_bank=r->contexts[bank];*handle=l->handle;return 0;
}
int qcom_smmu_lease_expect(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client){
    int rc=gate(io,c,client);if(rc)return rc;if(c->count||c->running||c->settled)return QcomSmmuLeaseBusy;c->required|=1u<<client;return 0;
}
int qcom_smmu_lease_legacy_begin(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client){
    int rc=gate(io,c,client);if(rc)return rc;uint32_t bit=1u<<client;
    if(!(c->required&bit)||(c->settled&bit)||c->running)return QcomSmmuLeaseBusy;c->running=client;return 0;
}
int qcom_smmu_lease_reserve_exact(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint16_t sid,unsigned slot,unsigned bank,unsigned asid,uint32_t *handle){
    int rc=gate(io,c,client);if(rc)return rc;if(c->running!=client)return QcomSmmuLeaseLock;
    rc=snapshot(io,c,sid);return rc?rc:reserve(io,c,client,sid,slot,bank,asid,handle);
}
int qcom_smmu_lease_legacy_finish(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint32_t handle,unsigned success,unsigned mutated){
    int rc=gate(io,c,client);if(rc)return rc;if(c->running!=client||success>1||mutated>1)return QcomSmmuLeaseArgument;
    QcomSmmuLease *l=smmu_lease_lookup(c,client,handle);
    if(success){
        if(!l||!mutated)rc=QcomSmmuLeaseArgument;
        else if((rc=snapshot(io,c,(uint16_t)l->sid))==0){
            QcomSmmuReadRoute *v=&c->snapshot.targets[0];QcomSmmuReadBank *b=&c->snapshot.contexts[l->bank];
            if(v->matches!=1||v->slot!=l->slot||v->mask||v->type||v->bank!=l->bank||v->bank_routes!=1||!(b->sctlr&1)||!(b->cba2r&1)||((b->cbar>>16)&3)!=1||(b->fsr&QCOM_SMMU_CONTEXT_FAULT_MASK)||((v->ttbr0>>48)&65535)!=l->asid)rc=QcomSmmuLeaseChanged;
            else{l->ttbr0=v->ttbr0;l->ttbr1=v->ttbr1;l->prior_bank=*b;l->state=QcomSmmuLeaseLegacyActive;}
        }
    }
    if(rc||(!success&&mutated))c->poisoned=1;
    c->running=0;c->settled|=1u<<client;
    return rc?rc:(!success&&mutated?QcomSmmuLeasePoisoned:0);
}
int qcom_smmu_lease_reserve(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint16_t sid,uint32_t *handle){
    int rc=gate(io,c,client);if(rc)return rc;if(c->running||!c->required||c->settled!=c->required)return QcomSmmuLeaseBusy;
    rc=snapshot(io,c,sid);if(rc)return rc;uint8_t used[256];rc=asids(io,c,used,0);if(rc)return rc;
    for(unsigned bank=c->snapshot.stage2_banks;bank<c->snapshot.banks;++bank)if(bank_free(c,bank)){
        unsigned asid=bank&&bank<256&&!used[bank]?bank:1;while(asid<256&&used[asid])++asid;if(asid==256)return QcomSmmuLeaseBusy;
        for(unsigned slot=0;slot<c->snapshot.slots;++slot)if(!slot_live(&c->snapshot,slot)&&!held_slot(c,slot))return reserve(io,c,client,sid,slot,bank,asid,handle);
    }
    return QcomSmmuLeaseBusy;
}
static int check_snapshot(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,QcomSmmuLease *l,unsigned target){
    int rc=0;QcomSmmuReadResult *r=&c->snapshot;
    if(target>=2||l->slot>=r->slots||l->bank>=r->banks||!l->asid||l->asid>255||r->targets[target].sid!=l->sid)return QcomSmmuLeaseChanged;
    QcomSmmuReadBank *b=&r->contexts[l->bank];
    if(l->state==QcomSmmuLeaseReserved){
        if(r->targets[target].matches||r->smrs[l->slot]!=l->prior_smr||r->s2crs[l->slot]!=l->prior_s2cr||memcmp(b,&l->prior_bank,sizeof *b))rc=QcomSmmuLeaseChanged;
        if(!rc){uint8_t used[256];rc=asids(io,c,used,l->handle);if(!rc&&used[l->asid])rc=QcomSmmuLeaseChanged;}
    }else if(l->state==QcomSmmuLeaseLegacyActive){
        QcomSmmuReadRoute *v=&r->targets[target];
        if(v->matches!=1||v->slot!=l->slot||v->mask||v->type||v->bank!=l->bank||v->bank_routes!=1||!(b->sctlr&1)||(b->fsr&QCOM_SMMU_CONTEXT_FAULT_MASK)||b->cbar!=l->prior_bank.cbar||b->cba2r!=l->prior_bank.cba2r||v->ttbr0!=l->ttbr0||v->ttbr1!=l->ttbr1)rc=QcomSmmuLeaseChanged;
    }else if(l->state==QcomSmmuLeaseIsolatedActive||l->state==QcomSmmuLeaseDormant||l->state==QcomSmmuLeaseStreamActive||l->state==QcomSmmuLeaseStreamFaulted){
        if((l->state==QcomSmmuLeaseIsolatedActive&&l->route_mode!=0&&l->route_mode!=2)||
           (l->state==QcomSmmuLeaseStreamActive&&l->route_mode!=1)||
           (l->state==QcomSmmuLeaseStreamFaulted&&l->route_mode!=2)||
           (l->state==QcomSmmuLeaseDormant&&l->route_mode!=0&&l->route_mode!=2))rc=QcomSmmuLeaseChanged;
        if(!!(b->sctlr&1)!=(l->state!=QcomSmmuLeaseDormant))rc=QcomSmmuLeaseChanged;
        if(!rc)rc=isolated_check(io,c,l,&l->isolated,l->route_mode,target);
    }else rc=QcomSmmuLeaseChanged;
    return rc;
}
int qcom_smmu_lease_check(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint32_t handle,QcomSmmuLease *out){
    int rc=gate(io,c,client);if(rc)return rc;if(c->running)return QcomSmmuLeaseBusy;
    QcomSmmuLease *l=smmu_lease_lookup(c,client,handle);if(!l||!out)return QcomSmmuLeaseArgument;
    rc=snapshot(io,c,(uint16_t)l->sid);if(!rc)rc=check_snapshot(io,c,l,0);
    if(rc){c->poisoned=1;return rc;}*out=*l;return 0;
}
int qcom_smmu_lease_check_pair(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,
    const unsigned clients[2],const uint32_t handles[2],QcomSmmuLease out[2]){
    if(!out)return QcomSmmuLeaseArgument;memset(out,0,2*sizeof *out);
    if(!clients||!handles||!handles[0]||!handles[1]||handles[0]==handles[1])return QcomSmmuLeaseArgument;
    int rc=gate(io,c,clients[0]);if(rc)return rc;rc=gate(io,c,clients[1]);if(rc)return rc;
    if(c->running)return QcomSmmuLeaseBusy;
    QcomSmmuLease *leases[2]={smmu_lease_lookup(c,clients[0],handles[0]),smmu_lease_lookup(c,clients[1],handles[1])};
    if(!leases[0]||!leases[1]||leases[0]->sid==leases[1]->sid)return QcomSmmuLeaseArgument;
    const uint16_t ids[2]={(uint16_t)leases[0]->sid,(uint16_t)leases[1]->sid};
    rc=snapshot_pair(io,c,ids);
    for(unsigned i=0;!rc&&i<2;++i)rc=check_snapshot(io,c,leases[i],i);
    if(rc){c->poisoned=1;return rc;}
    out[0]=*leases[0];out[1]=*leases[1];return 0;
}
int qcom_smmu_lease_check_active_pair(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,
    const unsigned clients[2],const uint32_t handles[2],QcomSmmuLease out[2]){
    if(!out)return QcomSmmuLeaseArgument;memset(out,0,2*sizeof *out);
    if(!clients||!handles||!handles[0]||!handles[1]||handles[0]==handles[1])return QcomSmmuLeaseArgument;
    int rc=gate(io,c,clients[0]);if(rc)return rc;rc=gate(io,c,clients[1]);if(rc)return rc;
    if(c->running)return QcomSmmuLeaseBusy;if(c->count>QcomSmmuLeaseMax)return QcomSmmuLeaseArgument;
    QcomSmmuLease *leases[2]={smmu_lease_lookup(c,clients[0],handles[0]),smmu_lease_lookup(c,clients[1],handles[1])};
    if(!leases[0]||!leases[1]||leases[0]->sid==leases[1]->sid)return QcomSmmuLeaseArgument;
    for(unsigned i=0;i<2;++i)if(leases[i]->state!=QcomSmmuLeaseStreamActive||leases[i]->route_mode!=1)return QcomSmmuLeaseBusy;
    uint8_t slots[QcomSmmuReadMax]={0},banks[QcomSmmuReadMax]={0};
    for(unsigned i=0;i<c->count;++i){QcomSmmuLease *l=&c->leases[i];if(l->slot>=QcomSmmuReadMax||l->bank>=QcomSmmuReadMax)return QcomSmmuLeaseArgument;slots[l->slot]=banks[l->bank]=1;}
    const uint16_t ids[2]={(uint16_t)leases[0]->sid,(uint16_t)leases[1]->sid};
    rc=qcom_smmu_read_active_routes(&io->registers,ids,slots,banks,&c->snapshot);
    if(rc||c->snapshot.complete!=QcomSmmuReadOperationalComplete||c->snapshot.global_fault)rc=QcomSmmuLeaseIoError;
    if(!rc&&(c->id0!=c->snapshot.id0||c->id1!=c->snapshot.id1||c->id2!=c->snapshot.id2||c->scr0!=c->snapshot.scr0))rc=QcomSmmuLeaseChanged;
    for(unsigned i=0;!rc&&i<2;++i)rc=check_snapshot(io,c,leases[i],i);
    if(rc){c->poisoned=1;return rc;}out[0]=*leases[0];out[1]=*leases[1];return 0;
}
int qcom_smmu_lease_observe_default_fault(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,
    unsigned client,uint32_t handle,QcomSmmuLeaseFaultObservation *out){
    if(!out)return QcomSmmuLeaseArgument;
    memset(out,0,sizeof *out);QcomSmmuLease l;
    int rc=qcom_smmu_lease_check(io,c,client,handle,&l);if(rc)return rc;
    const QcomSmmuReadResult *r=&c->snapshot;
    if(l.state!=QcomSmmuLeaseReserved||(r->scr0&1)||!(r->scr0&(1u<<10))||
       r->targets[0].matches||r->contexts[l.bank].routes||
       (r->contexts[l.bank].sctlr&1))return QcomSmmuLeaseBusy;
    out->lease=l;out->observed=1;out->scr0=r->scr0;out->id0=r->id0;
    out->id1=r->id1;out->id2=r->id2;out->reads=r->reads;
    out->unmatched_fault=1; /* Zero match/route/enabled fields reflect actual reads. */
    return 0;
}
int qcom_smmu_lease_isolated_begin(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint32_t handle,QcomSmmuLease *out){
    if(!out)return QcomSmmuLeaseArgument;
    int rc=gate(io,c,client);if(rc)return rc;if(c->running)return QcomSmmuLeaseBusy;
    QcomSmmuLease *l=smmu_lease_lookup(c,client,handle);if(!l)return QcomSmmuLeaseArgument;
    if(l->state==QcomSmmuLeaseDormant&&l->route_mode==2){
        QcomSmmuLease cur;rc=qcom_smmu_lease_check(io,c,client,handle,&cur);if(rc)return rc;
    }else{
        QcomSmmuLeaseFaultObservation v;rc=qcom_smmu_lease_observe_default_fault(io,c,client,handle,&v);if(rc)return rc;
    }
    uint32_t cb=(c->snapshot.global_pages+l->bank)*(1u<<c->snapshot.page_shift),a=0,b=0;
    if(io->registers.read32(io->registers.context,cb+4,&a)||io->registers.read32(io->registers.context,cb+4,&b))return QcomSmmuLeaseIoError;
    if(a!=b)return QcomSmmuLeaseChanged;
    l->prior_actlr=a;l->mutation_attempted=0;l->state=QcomSmmuLeaseProgramming;c->running=client;*out=*l;return 0;
}
int qcom_smmu_lease_mark_write(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint32_t handle){
    int rc=gate(io,c,client);if(rc)return rc;QcomSmmuLease *l=smmu_lease_lookup(c,client,handle);
    if(!l||c->running!=client||(l->state!=QcomSmmuLeaseProgramming&&l->state!=QcomSmmuLeaseDisabling&&l->state!=QcomSmmuLeaseStreamAttaching&&l->state!=QcomSmmuLeaseStreamFaulting))return QcomSmmuLeaseLock;
    l->mutation_attempted=1;return 0;
}
static int finish_isolated(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint32_t handle,unsigned success,const QcomSmmuLeaseContext *expected,unsigned disabling){
    int rc=gate(io,c,client);if(rc)return rc;QcomSmmuLease *l=smmu_lease_lookup(c,client,handle);
    if(!l||success>1||c->running!=client||l->state!=(disabling?QcomSmmuLeaseDisabling:QcomSmmuLeaseProgramming))return QcomSmmuLeaseArgument;
    if(!success||!l->mutation_attempted||!expected)rc=QcomSmmuLeaseChanged;
    if(!rc)rc=snapshot(io,c,(uint16_t)l->sid);
    if(!rc&&!!(expected->sctlr&1)==!!disabling)rc=QcomSmmuLeaseChanged;
    if(!rc)rc=isolated_check(io,c,l,expected,l->route_mode,0);
    if(rc){l->state=QcomSmmuLeaseFailed;c->poisoned=1;}
    else{l->isolated=*expected;l->ttbr0=expected->ttbr0;l->ttbr1=expected->ttbr1;l->prior_bank=c->snapshot.contexts[l->bank];l->state=disabling?QcomSmmuLeaseDormant:QcomSmmuLeaseIsolatedActive;}
    c->running=0;return rc;
}
int qcom_smmu_lease_isolated_finish(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint32_t handle,unsigned success,const QcomSmmuLeaseContext *expected)
{return finish_isolated(io,c,client,handle,success,expected,0);}
int qcom_smmu_lease_disable_begin(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint32_t handle,QcomSmmuLease *out){
    if(!out)return QcomSmmuLeaseArgument;QcomSmmuLease v;int rc=qcom_smmu_lease_check(io,c,client,handle,&v);if(rc)return rc;
    if(v.state!=QcomSmmuLeaseIsolatedActive&&v.state!=QcomSmmuLeaseStreamFaulted)return QcomSmmuLeaseBusy;
    QcomSmmuLease *l=smmu_lease_lookup(c,client,handle);l->state=QcomSmmuLeaseDisabling;l->mutation_attempted=0;c->running=client;*out=*l;return 0;
}
int qcom_smmu_lease_disable_finish(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint32_t handle,unsigned success){
    if(!c)return QcomSmmuLeaseArgument;int rc=gate(io,c,client);if(rc)return rc;
    QcomSmmuLease *l=smmu_lease_lookup(c,client,handle);if(!l)return QcomSmmuLeaseArgument;
    QcomSmmuLeaseContext expected=l->isolated;expected.sctlr=0;
    return finish_isolated(io,c,client,handle,success,&expected,1);
}

int qcom_smmu_lease_stream_begin(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint32_t handle,unsigned faulting,QcomSmmuLease *out){
    if(!out||faulting>1)return QcomSmmuLeaseArgument;QcomSmmuLease v;
    int rc=qcom_smmu_lease_check(io,c,client,handle,&v);if(rc)return rc;
    if(v.state!=(faulting?QcomSmmuLeaseStreamActive:QcomSmmuLeaseIsolatedActive)||
       (faulting?v.route_mode!=1u:(v.route_mode!=0u&&v.route_mode!=2u)))return QcomSmmuLeaseBusy;
    QcomSmmuLease *l=smmu_lease_lookup(c,client,handle);l->state=faulting?QcomSmmuLeaseStreamFaulting:QcomSmmuLeaseStreamAttaching;
    l->mutation_attempted=0;c->running=client;*out=*l;return 0;
}
int qcom_smmu_lease_stream_finish(const QcomSmmuLeaseIo *io,QcomSmmuLeaseController *c,unsigned client,uint32_t handle,unsigned success,unsigned faulting){
    int rc=gate(io,c,client);if(rc)return rc;QcomSmmuLease *l=smmu_lease_lookup(c,client,handle);
    if(!l||success>1||faulting>1||c->running!=client||l->state!=(faulting?QcomSmmuLeaseStreamFaulting:QcomSmmuLeaseStreamAttaching))return QcomSmmuLeaseArgument;
    if(!success||!l->mutation_attempted)rc=QcomSmmuLeaseChanged;
    if(!rc)rc=snapshot(io,c,(uint16_t)l->sid);
    if(!rc)rc=isolated_check(io,c,l,&l->isolated,faulting?2:1,0);
    if(rc){l->state=QcomSmmuLeaseFailed;c->poisoned=1;}
    else{l->route_mode=faulting?2:1;l->state=faulting?QcomSmmuLeaseStreamFaulted:QcomSmmuLeaseStreamActive;}
    c->running=0;return rc;
}
