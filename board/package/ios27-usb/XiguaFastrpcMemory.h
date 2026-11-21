/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XIGUA_FASTRPC_MEMORY_H
#define XIGUA_FASTRPC_MEMORY_H
#include <stdint.h>
struct XiguaFastrpcRange {uint64_t address,bytes;};
static inline bool xigua_fastrpc_range(const XiguaFastrpcRange &range,uint64_t expected){
    return expected>=16384&&expected<=0x400000&&!(expected&16383)&&
           range.bytes==expected&&!(range.address&16383)&&range.address>=0xbab00000ULL&&
           range.address<=0xc7cc0000ULL-expected;
}
static inline bool xigua_fastrpc_memory(const XiguaFastrpcRange &rpc,const XiguaFastrpcRange &audio,
    const XiguaFastrpcRange &modem,const XiguaFastrpcRange &gpu)
{
    if(!xigua_fastrpc_range(rpc,0x100000)||!xigua_fastrpc_range(audio,65536)||
       !xigua_fastrpc_range(modem,0x290000)||!xigua_fastrpc_range(gpu,16384))return false;
    const XiguaFastrpcRange ranges[]={rpc,audio,modem,gpu};
    for(unsigned i=0;i<4;++i)for(unsigned j=0;j<i;++j)
        if(ranges[i].address<ranges[j].address+ranges[j].bytes&&
           ranges[j].address<ranges[i].address+ranges[i].bytes)return false;
    return true;
}
#endif
