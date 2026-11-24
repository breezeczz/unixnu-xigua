/* Standard UFS WB runtime flags only. Never changes allocation units,
 * capacity/preservation mode, configuration descriptors, protection or purge.
 * Protocol IDs: Linux include/ufs/ufs.h; policy matches captured xiguaAndroid. */
static uint64_t wb_report[12];
static IOReturn wb_descriptor(uint32_t*features,uint8_t*kind,uint8_t*preserve,uint32_t*units){
 if(!hostClearUcd())return kIOReturnNotReady;
 uint8_t*c=gHost.virt+kUcdOffset;c[0]=0x16;c[3]=1;c[5]=1;c[12]=1;c[19]=255;
 uint32_t ocs=15;IOReturn result=hostSubmit(0,0,200000,&ocs);if(result)return result;
 result=hostResponseHeader(0x36,0,1);if(result)return result;
 const uint8_t*r=c+kRspOffset;
 if(r[12]!=1||r[13]||r[14]||r[15])return hostProtocolError(5);
 if(r[6])return kIOReturnError;
 unsigned segment=(unsigned(r[10])<<8)|r[11],length=(unsigned(r[18])<<8)|r[19];
 if(length<0x59||length>255||segment!=length||r[32]<0x59||r[32]>length||r[33])return kIOReturnUnsupported;
 const uint8_t*d=r+32;unsigned version=(unsigned(d[0x10])<<8)|d[0x11];
 if(version<0x310&&version!=0x220)return kIOReturnUnsupported;
 *features=loadBe32(d+0x4f);*preserve=d[0x53];*kind=d[0x54];*units=loadBe32(d+0x55);return kIOReturnSuccess;
}
static bool wb_flag_allowed(unsigned idn){return idn==0x0e||idn==0x0f||idn==0x10;}
static IOReturn wb_set_flag(unsigned idn){
 if(!wb_flag_allowed(idn))return kIOReturnBadArgument;
 if(!hostClearUcd())return kIOReturnNotReady;
 uint8_t*c=gHost.virt+kUcdOffset;c[0]=0x16;c[3]=1;c[5]=0x81;c[12]=6;c[13]=idn;
 uint32_t ocs=15;IOReturn result=hostSubmit(0,0,200000,&ocs);if(result)return result;
 result=hostResponseHeader(0x36,0,1);if(result)return result;
 const uint8_t*r=c+kRspOffset;
 if(r[10]||r[11])return hostProtocolError(4);
 if(r[12]!=6||r[13]!=idn||r[14]||r[15])return hostProtocolError(5);
 return r[6]?kIOReturnError:kIOReturnSuccess;
}
static void wb_configure(){
 if(wb_report[0])return;
 wb_report[0]=1;
 uint32_t features=0,units=0,life=0,available=0,current=0;uint8_t kind=0,preserve=0;
 IOReturn status=wb_descriptor(&features,&kind,&preserve,&units);
 wb_report[1]=features;wb_report[2]=kind;wb_report[3]=units;wb_report[11]=preserve;
 if(status){wb_report[0]=3;wb_report[9]=uint32_t(status);return;}
 // Match the actual shared, capacity-preserving WB configuration. Noresize.
 if(!(features&0x100)||kind!=1||preserve!=1||!units)return;
 status=hostQueryRead(3,0x1e,&life);if(!status)status=hostQueryRead(3,0x1d,&available);if(!status)status=hostQueryRead(3,0x1f,&current);
 wb_report[4]=life;wb_report[5]=available;wb_report[10]=current;
 if(status){wb_report[0]=3;wb_report[9]=uint32_t(status);return;}
 if(!life||life>=0x0b||available>10||current>units)return;
 uint32_t flags[3]={0};
 for(unsigned i=0;i<3;i++){status=hostQueryRead(5,0x0e + i,flags+i);if(status||flags[i]>1){wb_report[0]=3;wb_report[9]=status?uint32_t(status):uint32_t(kIOReturnError);return;}if(flags[i])wb_report[6]|=1u<<i;}
 wb_report[7]=wb_report[6];
 // Follow the Linux enable thenhibern8-flush ordering, and match the stock
 // explicitflush flag. No media write can interleave while gApiLock isheld.
 // Existingtrueflags arepreserved; noCLEAR_FLAG ordescriptorwrite isemitted.
 static const unsigned order[3]={0,2,1};
 for(unsigned n=0;n<3;n++){unsigned i=order[n];if(flags[i])continue;
  status=wb_set_flag(0x0e + i);if(!status){wb_report[8]++;status=hostQueryRead(5,0x0e + i,flags+i);}
  if(status||flags[i]!=1){wb_report[0]=3;wb_report[9]=status?uint32_t(status):uint32_t(kIOReturnError);return;}
  wb_report[7]|=1u<<i;
 }
 // A disabled buffer may report zero before enable; reread its size after
 // the confirmed flag transition without changing its allocation geometry.
 status=hostQueryRead(3,0x1f,&current);wb_report[10]=current;
 if(status||!current||current>units){wb_report[0]=3;wb_report[9]=status?uint32_t(status):uint32_t(kIOReturnError);return;}
 wb_report[0]=2;
}
