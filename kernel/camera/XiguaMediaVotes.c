/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaMediaVotes.h"
#ifdef KERNEL
#include <libkern/libkern.h>
#define MEDIA_LOG(...) printf(__VA_ARGS__)
#else
#define MEDIA_LOG(...) do {} while (0)
#endif

enum { Slots=32, Leases=16, Limit=6, Active=3, Tcs=2, Polls=500,
       Fields=0x0fffffff, Axis=0x3fff, Valid=1u<<29, Commit=1u<<30 };
typedef struct {
    uint32_t address, baseline, expected, references;
    uint8_t kind;
} Resource;
typedef struct {
    bool used;
    unsigned count;
    uint8_t slot[Limit];
    uint32_t desired[Limit];
} Lease;
static Resource resources[Slots];
static Lease leases[Leases];
static uint32_t held, poisoned;

static void poison(bool *retain)
{
    if (!__atomic_exchange_n(&poisoned,1,__ATOMIC_ACQ_REL))
        MEDIA_LOG("X27MEDIA votes quarantined; live floors retained until reset\n");
    if (retain) *retain=true;
}
void xigua_media_quarantine(void) { poison(0); }
bool xigua_media_domain_quarantined(void)
{
    return __atomic_load_n(&poisoned,__ATOMIC_ACQUIRE)!=0;
}
static bool enter(const QcomRpmhIo *io)
{
    if (!io || !io->delay_us) return false;
    for (unsigned i=0;i<2000;++i) {
        uint32_t zero=0;
        if (__atomic_load_n(&poisoned,__ATOMIC_ACQUIRE)) return false;
        if (__atomic_compare_exchange_n(&held,&zero,1,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))
            return true;
        io->delay_us(io->context,50);
    }
    return false;
}
static void leave(void) { __atomic_store_n(&held,0,__ATOMIC_RELEASE); }
static bool complete(int rc,const QcomRpmhResult *r)
{
    return !rc && r->submitted && r->completed && r->restored && !r->pending;
}
static bool uncertain(const QcomRpmhResult *r)
{
    return r->pending || (r->submitted && (!r->completed || !r->restored));
}
static uint32_t payload(uint32_t value,unsigned kind)
{
    return kind==XiguaMediaArc ? value : value&Fields;
}
static uint32_t merge(uint32_t a,uint32_t b,unsigned kind)
{
    if (kind==XiguaMediaArc) return a>b?a:b;
    if (kind==XiguaMediaBcmMask) return a|b;
    uint32_t x=a>>14, y=a&Axis, bx=b>>14, by=b&Axis;
    return ((x>bx?x:bx)<<14)|(y>by?y:by);
}
static uint32_t aggregate(unsigned slot,int omit)
{
    Resource *r=&resources[slot];
    uint32_t result=r->baseline;
    for (unsigned i=0;i<Leases;++i) {
        if (!leases[i].used || (int)i==omit) continue;
        for (unsigned j=0;j<leases[i].count;++j)
            if (leases[i].slot[j]==slot)
                result=merge(result,leases[i].desired[j],r->kind);
    }
    return result;
}
static bool read_value(const QcomRpmhIo *io,uint32_t drv,uint32_t address,
    unsigned kind,uint32_t *value,bool *retain)
{
    QcomRpmhResult result={0};
    int rc=qcom_rpmh_resource_read(io,drv,Active,Tcs,address,Polls,&result);
    MEDIA_LOG("X27MEDIA read address=%08x kind=%u rc=%d submitted=%u complete=%u restored=%u pending=%u status=%08x value=%08x\n",
        address,kind,rc,result.submitted,result.completed,result.restored,result.pending,
        result.command_status[0],result.response[0]);
    if (uncertain(&result)) poison(retain);
    if (!complete(rc,&result)) return false;
    if (kind!=XiguaMediaArc && (result.response[0]&~(Fields|Valid|Commit))) return false;
    *value=payload(result.response[0],kind);
    return true;
}
static uint32_t command_word(uint32_t value,unsigned kind,uint32_t flags)
{
    return kind==XiguaMediaArc ? value : value|(value?Valid:0)|(flags&Commit);
}
static void drop(unsigned index)
{
    Lease *lease=&leases[index];
    for (unsigned i=0;i<lease->count;++i) {
        Resource *r=&resources[lease->slot[i]];
        if (!--r->references) *r=(Resource){0};
    }
    *lease=(Lease){0};
}
static bool restore_batches(const QcomRpmhIo *io,uint32_t drv,
    const XiguaRearCameraStreamVotes *plan,const uint8_t *slot,
    const uint32_t *target,unsigned batches,bool *retain)
{
    unsigned start=0;
    for (unsigned i=0;i<batches;++i) start+=plan->batch_size[i];
    while (batches) {
        unsigned count=plan->batch_size[--batches];
        start-=count;
        uint32_t values[Limit];
        for (unsigned i=0;i<count;++i) {
            unsigned j=start+i;
            values[i]=command_word(target[j],resources[slot[j]].kind,plan->release[j]);
        }
        QcomRpmhResult result={0};
        int rc=qcom_rpmh_transaction(io,drv,Active,Tcs,plan->addresses+start,
                                    values,count,Polls,&result);
        if (!complete(rc,&result)) { poison(retain); return false; }
        for (unsigned i=0;i<count;++i) {
            unsigned j=start+i;
            Resource *r=&resources[slot[j]];
            uint32_t observed;
            if (!read_value(io,drv,r->address,r->kind,&observed,retain) || observed!=target[j]) {
                poison(retain); return false;
            }
            r->expected=target[j];
        }
    }
    return true;
}

bool xigua_media_owner_update(const QcomRpmhIo *io,uint32_t drv,unsigned owner,
    const uint8_t *kinds,unsigned count,const XiguaRearCameraStreamVotes *plan,
    bool *retain)
{
    if (!retain) return false;
    *retain=false;
    if (drv!=0x30000 || owner>=XiguaMediaOwnerCount || !kinds || !plan ||
        !count || count>Limit || !plan->batches || plan->batches>Limit)
        return false;
    unsigned extent=0;
    for (unsigned i=0;i<plan->batches;++i) {
        if (!plan->batch_size[i] || plan->batch_size[i]>4) return false;
        extent+=plan->batch_size[i];
    }
    if (extent!=count) return false;
    for (unsigned i=0;i<count;++i) {
        unsigned type=kinds[i]==XiguaMediaArc ? 3 : 5;
        if (kinds[i]>XiguaMediaBcmMask || !plan->addresses[i] ||
            (plan->addresses[i]&3) || ((plan->addresses[i]>>16)&15)!=type ||
            (kinds[i]!=XiguaMediaArc && (plan->acquire[i]&~(Fields|Valid|Commit))))
            return false;
        for (unsigned j=0;j<i;++j)
            if (plan->addresses[i]==plan->addresses[j]) return false;
    }
    if (!enter(io)) return false;
    /* Before the first submission this is a software-only reservation and
     * may be rolled back. After submission any uncertain state is retained. */
    Resource before[Slots];
    for (unsigned i=0;i<Slots;++i) before[i]=resources[i];
    uint8_t slot[Limit];
    uint32_t target[Limit];
    for (unsigned i=0;i<count;++i) {
        unsigned found=Slots;
        for (unsigned j=0;j<Slots;++j)
            if ((resources[j].owner_mask || resources[j].references) &&
                resources[j].address==plan->addresses[i]) { found=j; break; }
        if (found==Slots) {
            for (unsigned j=0;j<Slots;++j)
                if (!resources[j].owner_mask && !resources[j].references) { found=j; break; }
            if (found!=Slots)
                resources[found]=(Resource){.address=plan->addresses[i],.kind=kinds[i]};
        }
        if (found==Slots || resources[found].kind!=kinds[i]) {
            for (unsigned j=0;j<Slots;++j) resources[j]=before[j];
            leave(); return false;
        }
        Resource *r=&resources[found];
        r->owner_floor[owner]=payload(plan->acquire[i],r->kind);
        r->owner_mask|=(uint8_t)(1u<<owner);
        r->baseline=0;
        for (unsigned j=0;j<XiguaMediaOwnerCount;++j)
            r->baseline=merge(r->baseline,r->owner_floor[j],r->kind);
        slot[i]=(uint8_t)found;
        target[i]=aggregate(found,-1);
    }
    unsigned start=0,applied=0;
    for (;applied<plan->batches;++applied) {
        unsigned n=plan->batch_size[applied];
        uint32_t values[Limit];
        for (unsigned j=0;j<n;++j) {
            unsigned k=start+j;
            values[j]=command_word(target[k],resources[slot[k]].kind,plan->acquire[k]);
        }
        QcomRpmhResult result={0};
        int rc=qcom_rpmh_transaction(io,drv,Active,Tcs,plan->addresses+start,
                                    values,n,Polls,&result);
        if (!complete(rc,&result)) {
            if (applied || result.submitted || uncertain(&result)) poison(retain);
            else for (unsigned j=0;j<Slots;++j) resources[j]=before[j];
            leave(); return false;
        }
        for (unsigned j=0;j<n;++j) resources[slot[start+j]].expected=target[start+j];
        start+=n;
    }
    MEDIA_LOG("X27MEDIA owner acknowledged owner=%u resources=%u\n",owner,count);
    leave(); return true;
}

bool xigua_media_votes_with(const QcomRpmhIo *io,uint32_t drv,
    const uint32_t *addresses,const uint8_t *kinds,unsigned count,
    XiguaMediaVotePlanner planner,const void *planner_context,
    XiguaRearCameraClockOperation operation,void *context,bool *retain,bool *submitted)
{
    if (submitted) *submitted=false;
    if (!retain) return false;
    *retain=false;
    if (drv!=0x30000 || !io || !addresses || !kinds || !planner || !operation || !count || count>Limit)
        return false;
    for (unsigned i=0;i<count;++i) {
        unsigned expected=kinds[i]==XiguaMediaArc?3:5;
        if (kinds[i]>XiguaMediaBcmMask || !addresses[i] || (addresses[i]&3) ||
            ((addresses[i]>>16)&15)!=expected) return false;
        for (unsigned j=0;j<i;++j) if (addresses[i]==addresses[j]) return false;
    }
    uint32_t existing[Limit]={0};
    XiguaRearCameraStreamVotes plan={0};
    if (!planner(planner_context,existing,&plan) || !enter(io)) return false;
    unsigned index=Leases;
    for (unsigned i=0;i<Leases;++i) if (!leases[i].used) { index=i; break; }
    if (index==Leases) { leave(); return false; }
    uint8_t input_slot[Limit];
    unsigned free_count=0,needed=0;
    for (unsigned i=0;i<Slots;++i) free_count+=resources[i].references==0;
    for (unsigned i=0;i<count;++i) {
        input_slot[i]=Slots;
        for (unsigned j=0;j<Slots;++j)
            if (resources[j].references && resources[j].address==addresses[i]) input_slot[i]=(uint8_t)j;
        needed+=input_slot[i]==Slots;
    }
    if (needed>free_count) { leave(); return false; }
    for (unsigned i=0;i<count;++i) {
        if (!read_value(io,drv,addresses[i],kinds[i],&existing[i],retain)) { leave(); return false; }
        if (input_slot[i]!=Slots) {
            Resource *r=&resources[input_slot[i]];
            if (r->kind!=kinds[i] || r->expected!=existing[i]) {
                MEDIA_LOG("X27MEDIA existing mismatch address=%08x kind=%u/%u expected=%08x observed=%08x\n",
                    r->address,r->kind,kinds[i],r->expected,existing[i]);
                poison(retain); leave(); return false;
            }
        }
    }
    if (!planner(planner_context,existing,&plan) || !plan.batches || plan.batches>Limit) {
        leave(); return false;
    }
    unsigned extent=0;
    for (unsigned i=0;i<plan.batches;++i) {
        if (!plan.batch_size[i] || plan.batch_size[i]>4) { leave(); return false; }
        extent+=plan.batch_size[i];
    }
    if (extent!=count) { leave(); return false; }
    uint8_t ordered_input[Limit];
    unsigned seen=0;
    for (unsigned i=0;i<count;++i) {
        unsigned found=count;
        for (unsigned j=0;j<count;++j) if (plan.addresses[i]==addresses[j]) found=j;
        if (found==count || (seen&(1u<<found))) { leave(); return false; }
        seen|=1u<<found;
        ordered_input[i]=(uint8_t)found;
        if (kinds[found]!=XiguaMediaArc && (plan.acquire[i]&~(Fields|Valid|Commit))) {
            leave(); return false;
        }
    }
    Lease *lease=&leases[index];
    lease->used=true;
    lease->count=count;
    uint32_t before[Limit],target[Limit];
    for (unsigned i=0;i<count;++i) {
        unsigned input=ordered_input[i],slot=input_slot[input];
        if (slot==Slots) {
            for (slot=0;slot<Slots;++slot) if (!resources[slot].references) break;
            resources[slot]=(Resource){addresses[input],existing[input],existing[input],0,kinds[input]};
        }
        lease->slot[i]=(uint8_t)slot;
        ++resources[slot].references;
        lease->desired[i]=payload(plan.acquire[i],kinds[input]);
        before[i]=existing[input];
    }
    for (unsigned i=0;i<count;++i) target[i]=aggregate(lease->slot[i],-1);
    for (unsigned i=0;i<count;++i)
        MEDIA_LOG("X27MEDIA acquire plan lease=%u address=%08x kind=%u before=%08x desired=%08x target=%08x\n",
            index,plan.addresses[i],resources[lease->slot[i]].kind,before[i],lease->desired[i],target[i]);
    unsigned start=0,applied=0;
    for (;applied<plan.batches;++applied) {
        unsigned n=plan.batch_size[applied];
        uint32_t values[Limit];
        for (unsigned j=0;j<n;++j) {
            unsigned k=start+j;
            values[j]=command_word(target[k],resources[lease->slot[k]].kind,plan.acquire[k]);
        }
        QcomRpmhResult result={0};
        int rc=qcom_rpmh_transaction(io,drv,Active,Tcs,plan.addresses+start,values,n,Polls,&result);
        MEDIA_LOG("X27MEDIA acquire batch lease=%u first=%08x count=%u rc=%d submitted=%u complete=%u restored=%u pending=%u status=%08x\n",
            index,plan.addresses[start],n,rc,result.submitted,result.completed,result.restored,
            result.pending,result.command_status[0]);
        if (submitted && result.submitted) *submitted=true;
        if (!complete(rc,&result)) {
            if (result.submitted || uncertain(&result)) { poison(retain); leave(); return false; }
            bool restored=!applied || restore_batches(io,drv,&plan,lease->slot,before,applied,retain);
            if (restored) drop(index);
            leave(); return false;
        }
        for (unsigned j=0;j<n;++j) resources[lease->slot[start+j]].expected=target[start+j];
        start+=n;
    }
    for (unsigned i=0;i<count;++i) {
        Resource *r=&resources[lease->slot[i]];
        uint32_t observed;
        if (!read_value(io,drv,r->address,r->kind,&observed,retain) || observed!=r->expected) {
            MEDIA_LOG("X27MEDIA acquire readback address=%08x expected=%08x observed=%08x\n",
                r->address,r->expected,observed);
            poison(retain); leave(); return false;
        }
    }
    MEDIA_LOG("X27MEDIA votes acquired lease=%u resources=%u\n",index,count);
    leave();
    bool ran=operation(context,retain);
    if (*retain) { poison(retain); return false; }
    if (!enter(io)) { poison(retain); return false; }
    for (unsigned i=0;i<count;++i) {
        Resource *r=&resources[lease->slot[i]];
        uint32_t observed;
        if (!read_value(io,drv,r->address,r->kind,&observed,retain) || observed!=r->expected) {
            poison(retain); leave(); return false;
        }
        target[i]=aggregate(lease->slot[i],(int)index);
    }
    if (!restore_batches(io,drv,&plan,lease->slot,target,plan.batches,retain)) {
        leave(); return false;
    }
    drop(index);
    MEDIA_LOG("X27MEDIA votes released lease=%u resources=%u\n",index,count);
    leave();
    return ran;
}

int xigua_media_tcs_read(const QcomRpmhIo *io,uint32_t drv,unsigned active,unsigned tcs,
    uint32_t address,unsigned polls,QcomRpmhResult *result)
{
    if (!result) return QcomRpmhTxArgument;
    *result=(QcomRpmhResult){0};
    if (drv!=0x30000 || active!=Active || tcs!=Tcs) return QcomRpmhTxArgument;
    if (!enter(io)) return QcomRpmhTxBusy;
    int rc=qcom_rpmh_resource_read(io,drv,active,tcs,address,polls,result);
    if (uncertain(result)) poison(0);
    leave();
    return rc;
}
int xigua_media_tcs_write(const QcomRpmhIo *io,uint32_t drv,unsigned active,unsigned tcs,
    const uint32_t *addresses,const uint32_t *values,unsigned count,unsigned polls,QcomRpmhResult *result)
{
    if (!result) return QcomRpmhTxArgument;
    *result=(QcomRpmhResult){0};
    if (drv!=0x30000 || active!=Active || tcs!=Tcs || !addresses || !values || !count || count>4)
        return QcomRpmhTxArgument;
    if (!enter(io)) return QcomRpmhTxBusy;
    /* Direct writes are sensor/PHY rail operations. Shared ARC and BCM
     * lifetimes must go through the vote lease API. */
    for (unsigned i=0;i<count;++i)
        if (((addresses[i]>>16)&15)!=4) { leave(); return QcomRpmhTxArgument; }
    int rc=qcom_rpmh_transaction(io,drv,active,tcs,addresses,values,count,polls,result);
    if (uncertain(result) || (rc && result->submitted)) {
        result->pending=1;
        poison(0);
    }
    leave();
    return rc;
}
