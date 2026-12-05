/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomRpmhTransaction.h"
#include <stdbool.h>
#include <string.h>

static uint32_t rd(const QcomRpmhIo *io,uint32_t offset) {return io->read(io->context,offset);}
static void wr(const QcomRpmhIo *io,QcomRpmhResult *r,uint32_t offset,uint32_t value) {
    io->write(io->context,offset,value);++r->writes;
}
static int transaction(const QcomRpmhIo *io,uint32_t drv_id,
                          unsigned active_tcs_count,unsigned tcs,
                          const uint32_t *addresses,const uint32_t *values,
                          unsigned count,unsigned max_polls,bool read,QcomRpmhResult *r) {
    if(!r)return QcomRpmhTxArgument;
    memset(r,0,sizeof *r);
    if(!io || !io->read || !io->write || !io->delay_us || !addresses || !values ||
       !count || count>4 || !active_tcs_count || active_tcs_count>32 || tcs>=active_tcs_count ||
       !max_polls || max_polls>20000) return QcomRpmhTxArgument;
    if(drv_id!=0x30000) return QcomRpmhTxVersion;
    QcomRscLayout l=qcom_rsc_layout(drv_id);
    const uint32_t base=tcs*l.tcs_stride, bit=1u<<tcs;
    if(io->bytes<base+(count-1)*l.cmd_stride+0x48) return QcomRpmhTxArgument;
    for(unsigned i=0;i<count;++i)if(!addresses[i] || (addresses[i]&3))return QcomRpmhTxArgument;
    r->irq_before=rd(io,l.irq_status);r->irq_enable_before=rd(io,0);
    if(rd(io,base+l.status)!=1 || rd(io,base+l.control)!=0 ||
       rd(io,base+l.cmd_enable)!=0 || (r->irq_before&bit)) return QcomRpmhTxBusy;
    uint32_t old_wait=rd(io,base+l.wait_for_cmpl), saved[4][3];
    for(unsigned i=0;i<count;++i) {
        uint32_t at=base+i*l.cmd_stride;
        saved[i][0]=rd(io,at+l.cmd_msgid);saved[i][1]=rd(io,at+l.cmd_addr);saved[i][2]=rd(io,at+l.cmd_data);
    }
    QcomRpmhWrite plan[18];
    unsigned n=qcom_rpmh_active_request(&l,tcs,addresses,values,count,plan,18);
    if(!n)return QcomRpmhTxArgument;
    wr(io,r,0,r->irq_enable_before|bit);
    if(!(rd(io,0)&bit)){r->pending=1;return QcomRpmhTxReadback;}
    for(unsigned i=0;i<n-1;++i) {
        /* A single RPMh read clears the MSGID write bit and obtains the
         * result from CMD_RESP_DATA. Leave the command payload unchanged. */
        if(read && plan[i].offset==base+l.cmd_data)continue;
        if(read && plan[i].offset==base+l.cmd_msgid)plan[i].value&=~(1u<<16);
        wr(io,r,plan[i].offset,plan[i].value);
        if(plan[i].offset!=l.irq_clear && rd(io,plan[i].offset)!=plan[i].value) {
            r->pending=1;return QcomRpmhTxReadback;
        }
    }
    r->submitted=1;
    wr(io,r,plan[n-1].offset,plan[n-1].value);
    for(unsigned i=0;i<max_polls;++i) {
        r->polls=i+1;r->irq_after=rd(io,l.irq_status);r->status_after=rd(io,base+l.status);
        if((r->irq_after&bit) && r->status_after==1){r->completed=1;break;}
        io->delay_us(io->context,50);
    }
    if(!r->completed){r->pending=1;return QcomRpmhTxTimeout;}
    int rc=0;
    for(unsigned i=0;i<count;++i) {
        uint32_t at=base+i*l.cmd_stride;
        r->command_status[i]=rd(io,at+0x40);r->response[i]=rd(io,at+0x44);
        if((r->command_status[i]&0x10100u)!=0x10100u)rc=QcomRpmhTxResponse;
    }
    // Only acknowledged idle transactions may be reclaimed. Other TCSs and
    // IRQ-enable bits can be live and must be preserved.
    wr(io,r,base+l.cmd_enable,0);wr(io,r,base+l.wait_for_cmpl,0);
    wr(io,r,base+l.control,0);wr(io,r,l.irq_clear,bit);
    for(unsigned i=0;i<count;++i) {
        uint32_t at=base+i*l.cmd_stride;
        wr(io,r,at+l.cmd_msgid,saved[i][0]);wr(io,r,at+l.cmd_addr,saved[i][1]);
        if(!read)wr(io,r,at+l.cmd_data,saved[i][2]);
    }
    wr(io,r,base+l.wait_for_cmpl,old_wait);
    wr(io,r,0,(rd(io,0)&~bit)|(r->irq_enable_before&bit));
    r->restored=1;
    if(rd(io,base+l.cmd_enable) || rd(io,base+l.control) || rd(io,base+l.wait_for_cmpl)!=old_wait ||
       ((rd(io,0)^r->irq_enable_before)&bit) || (rd(io,l.irq_status)&bit))r->restored=0;
    for(unsigned i=0;i<count;++i) {
        uint32_t at=base+i*l.cmd_stride;
        if(rd(io,at+l.cmd_msgid)!=saved[i][0] || rd(io,at+l.cmd_addr)!=saved[i][1] ||
           rd(io,at+l.cmd_data)!=saved[i][2])r->restored=0;
    }
    if(!r->restored){r->pending=1;return QcomRpmhTxReadback;}
    return rc;
}

int qcom_rpmh_transaction(const QcomRpmhIo *io,uint32_t drv_id,
                          unsigned active_tcs_count,unsigned tcs,
                          const uint32_t *addresses,const uint32_t *values,
                          unsigned count,unsigned max_polls,QcomRpmhResult *result)
{
    return transaction(io,drv_id,active_tcs_count,tcs,addresses,values,count,max_polls,false,result);
}

int qcom_rpmh_resource_read(const QcomRpmhIo *io,uint32_t drv_id,
                          unsigned active_tcs_count,unsigned tcs,uint32_t address,
                          unsigned max_polls,QcomRpmhResult *result)
{
    const uint32_t ignored=0;
    return transaction(io,drv_id,active_tcs_count,tcs,&address,&ignored,1,max_polls,true,result);
}
