// SPDX-License-Identifier: BSD-2-Clause-Patent
// Keyboard/consumer/digitizer reports through the selected IOHIDDevice interface.
// Source-interface compilation does not qualify a target family's binary ABI.
#if defined(__arm64e__) && !(defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API)
#error "The original HID ABI path is arm64 iOS 17 only; use the source API build for arm64e."
#endif
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
#include <IOKit/hid/IOHIDDevice.h>
#else
#include "OriginalHidDeviceABI.h"
#endif
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSIterator.h>
#include <pexpert/pexpert.h>
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
#include "XiguaPmicPowerKey27.h"
extern "C" uint32_t system_inshutdown;
#endif
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
extern "C" void native_hid_input_observed(unsigned,int);
extern "C" void native_hid_live_checkpoint(IOService *);
extern "C" bool native_hid_input_requested(void);
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
extern "C" void native_touch_set_sink(void (*)(void *), IOService *) __attribute__((weak_import));
#else
extern "C" void native_touch_set_sink(void (*)(void *), void *) __attribute__((weak_import));
#endif
// Optional hardware buttons fed by the board button driver: a mask of report 2 bits, sent on every change.
extern "C" void native_buttons_set_sink(void (*)(void *, uint32_t), void *) __attribute__((weak_import));
// Optional touch digitizer fed by the board touch probe (kits/sheng/TouchProbe.cpp): finger set published with a seqlock.
extern "C" {
extern volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
extern volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
}
// Keyboard Application collection ensures the original generic keyboard
// personality can match. Report 2 carries the Consumer buttons, bit 0 Menu (Home),
// bit 1 Power, bit 2 Volume Increment, bit 3 Volume Decrement. Report 1 is an
// ordinary boot keyboard report.
static const unsigned char descriptor[]={
    0x05,0x01,0x09,0x06,0xa1,0x01,0x85,0x01,
    0x05,0x07,0x19,0xe0,0x29,0xe7,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x08,0x81,0x02,
    0x75,0x08,0x95,0x01,0x81,0x03,
    0x19,0x00,0x29,0x65,0x15,0x00,0x25,0x65,
    0x75,0x08,0x95,0x06,0x81,0x00,
    0x85,0x02,0x05,0x0c,0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x04,0x81,0x02,
    0x75,0x04,0x95,0x01,0x81,0x03,0xc0
};
// Consumer Control Application collection (0x0C / 0x01) for built-in physical
// Power/Volume buttons: matches real iPhone hardware button services so
// backboardd routes Report 2 to BKButtonHIDEventProcessor instead of treating
// the power button as an external boot keyboard (0x01 / 0x06).
static const unsigned char powerKeyDescriptor[]={
    0x05,0x0c,0x09,0x01,0xa1,0x01,0x85,0x02,
    0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x04,0x81,0x02,
    0x75,0x04,0x95,0x01,0x81,0x03,0xc0
};
// Report 3: ten-finger Touch Screen collection (Tip Switch, Touch Valid, Contact Identifier, X, Y per finger, then Contact Count).
// Touch Valid (0x47) is the finger confidence: IOHIDEventDriver turns a finger transducer whose value is 0 into a hand (palm), which
// multi-finger and system edge gestures ignore, so every finger, down or lifting, sends 1.
// Coordinates are normalised to 0..32767 on both axes by the producer.
#define FINGER_DESC \
    0x09,0x22,0xa1,0x02, 0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02, 0x09,0x47,0x81,0x02, 0x75,0x06,0x95,0x01,0x81,0x03, \
    0x09,0x51,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02, \
    0x05,0x01,0x09,0x30,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x01,0x81,0x02, 0x09,0x31,0x81,0x02, 0x05,0x0d,0xc0,
static const unsigned char touchDescriptor[]={
    0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,0x03,
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    0x09,0x54,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02,0xc0
};
#define TOUCH_FINGERS 10
namespace edge {
#if !__has_feature(ptrauth_calls) && ((defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID) || (defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API))
extern "C" {volatile uint32_t native_touch_hid_multi[3];}
extern "C" {volatile uint32_t native_touch_edge_stats[4];}
static void install(IORegistryEntry *) {}
#else
enum {kSlots=256,kDispatch=198,kGetType=18,kGetInteger=23,kSetInteger=24,kGetFixed=25,kContacts=256};
enum : uint32_t {kDigitizer=11,kX=0xB0000,kY=0xB0001,kIndex=0xB0005,kMask=0xB0007,kTouch=0xB0009,kMaskTouch=2,kFromEdgeTip=0x800};
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
static constexpr int32_t kBottomEdgeY = 65536 - 48 * 65536 / 2772;
#else
static const int32_t kEdgeX=48*65536/3048,kEdgeY=48*65536/2032;
#endif
#if __has_feature(ptrauth_calls)
static void (*originalDispatch)(IOService *,OSObject *,IOOptionBits);
#else
static uintptr_t originalDispatch;
#endif
static bool fromEdge[kContacts];
extern "C" {volatile uint32_t native_touch_edge_stats[4];}
extern "C" {volatile uint32_t native_touch_hid_multi[3];}
#if __has_feature(ptrauth_calls)
enum : uint16_t {kDivDispatch=0x1134,kDivGetType=0x8758,kDivGetInteger=0x02c5,kDivSetInteger=0x130e,kDivGetFixed=0xf637,kVptrDiscriminator=0xcda1};
static void **vtableOf(void *object) {
    return reinterpret_cast<void **>(ptrauth_auth_data(*reinterpret_cast<void **>(object),ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(object,kVptrDiscriminator)));
}
template <typename R,typename... A> static R call(void *object,unsigned slot,uint16_t diversity,A... args) {
    void **entry=vtableOf(object)+slot;
    void *function=ptrauth_auth_and_resign(*entry,ptrauth_key_function_pointer,ptrauth_blend_discriminator(entry,diversity),
        ptrauth_key_function_pointer,0);
    return reinterpret_cast<R (*)(void *,A...)>(function)(object,args...);
}
#else
template <typename R,typename... A> static R call(void *object,unsigned slot,uint16_t,A... args) {
    return reinterpret_cast<R (*)(void *,A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object,args...);
}
enum : uint16_t {kDivDispatch=0,kDivGetType=0,kDivGetInteger=0,kDivSetInteger=0,kDivGetFixed=0};
#endif
static bool mark(void *child) {
    if(call<uint32_t,IOOptionBits>(child,kGetType,kDivGetType,0)!=kDigitizer)return false;
    const uint32_t index=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kIndex,0);
    if(index>=kContacts) {native_touch_edge_stats[3]=native_touch_edge_stats[3]+1;return false;}
    const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kMask,0);
    const bool touch=call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kTouch,0)!=0;
    if((mask&kMaskTouch) && touch) {
        const int32_t y=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kDivGetFixed,kY,0);
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
        fromEdge[index] = y >= kBottomEdgeY && y <= 65536;
#else
        const int32_t x=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kDivGetFixed,kX,0);
        fromEdge[index]=x<kEdgeX || x>65536-kEdgeX || y<kEdgeY || y>65536-kEdgeY;
#endif
        native_touch_edge_stats[1]=native_touch_edge_stats[1]+1;
        if (fromEdge[index]) {
            const uint32_t edgeCount = native_touch_edge_stats[2];
            native_touch_edge_stats[2] = edgeCount + 1;
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
            if (!edgeCount) IOLog("XIGUA27 HID: bottom edge contact y=%d\n", y);
#endif
        }
    }
    const bool edged=fromEdge[index];
    if(edged)call<void,uint32_t,int32_t,IOOptionBits>(child,kSetInteger,kDivSetInteger,kMask,(int32_t)(mask|kFromEdgeTip),0);
    if(!touch && (mask&kMaskTouch))fromEdge[index]=false;
    return edged;
}
static void dispatch(IOService *self,OSObject *event,IOOptionBits options) {
    if(event && call<uint32_t,IOOptionBits>(event,kGetType,kDivGetType,0)==kDigitizer) {
        OSArray *children=*reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event)+24);
        if(children && OSDynamicCast(OSArray,children) && children->getCount()) {
            bool any=false;
            for(unsigned i=0;i<children->getCount();++i) {
                OSObject *child=children->getObject(i);
                if(child && child->metaCast("IOHIDEvent"))any|=mark(child);
                else native_touch_edge_stats[3]=native_touch_edge_stats[3]+1;
            }
            if(any) {
                const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(event,kGetInteger,kDivGetInteger,kMask,0);
                call<void,uint32_t,int32_t,IOOptionBits>(event,kSetInteger,kDivSetInteger,kMask,(int32_t)(mask|kFromEdgeTip),0);
            }
        } else if(!children) mark(event);
    }
#if __has_feature(ptrauth_calls)
    originalDispatch(self,event,options);
#else
    reinterpret_cast<void (*)(IOService *,OSObject *,IOOptionBits)>(originalDispatch)(self,event,options);
#endif
}
#if __has_feature(ptrauth_calls)
extern "C" {volatile uint32_t native_touch_edge_install[3];}
static const uint16_t kSlotDiversity[]={
    0x3771,0x56b7,0xbaa2,0x3607,0x2e4a,0x3a87,0x89a9,0xfffc,0xfc74,0x5635,0xbe60,0x32e5,
    0x9209,0x4a6a,0xedc5,0x5c68,0x6a10,0x7a2a,0xaf75,0x137e,0x0655,0x43aa,0x12e9,0x4578,
    0x4275,0xff53,0x1814,0x122e,0x13f6,0x1d35,0xacb1,0x7eb0,0x1262,0x82eb,0x164e,0x37a5,
    0xb659,0x6c51,0xa20f,0xb3b6,0x6bcb,0x5a20,0x5062,0x00d7,0x7c85,0x8a26,0x3539,0x688b,
    0x1e60,0x1955,0x0689,0xc256,0xa383,0xf021,0x1f0a,0xb4bb,0x8ffc,0xb5b9,0x8764,0x5d96,
    0x80d9,0x0c9c,0x5d0a,0xcbcc,0x617d,0x848a,0x2312,0x3540,0xc257,0x3025,0x9fc2,0x5038,
    0xc666,0x6cc3,0x550c,0xa19a,0xa51b,0x4577,0x573c,0x1a4e,0x6c3d,0xb049,0xc4b2,0xc90d,
    0x7d59,0x4897,0x3c68,0xb085,0x4529,0x639f,0xccfb,0x55eb,0xe933,0xaec3,0x5ec5,0x5219,
    0xc6b2,0x8a43,0x4a20,0xd9f2,0x981a,0xa27f,0xc4f9,0x6b87,0x60a1,0x7e78,0x36aa,0x86ef,
    0x9be9,0x7318,0x93b7,0x638e,0x61a6,0x9175,0x136b,0xdb58,0x4a31,0x0988,0x5393,0xabe0,
    0x0ad9,0x6c99,0xd52d,0xe213,0x308f,0xd78d,0x3a1d,0xa390,0x240b,0x1b89,0x8d3c,0x2652,
    0x7f14,0x0759,0x63c4,0x800f,0x9cc2,0x02ac,0x785f,0xcc6b,0x82cd,0x808e,0x37ce,0xa4c7,
    0xe8de,0xa343,0x4bc0,0xf8a6,0xac7f,0x7974,0xea1b,0x4b35,0x9eb4,0x595a,0x5b2b,0x699e,
    0x2b52,0xf40e,0x0ddb,0x0f88,0x8700,0x36c3,0x058e,0xf16e,0x3a71,0xda1e,0x10b6,0x8654,
    0x96c3,0x4cb5,0x19b8,0x6518,0x5717,0xd2bf,0x09fa,0xad91,0xd335,0x4902,0xae57,0xaad9,
    0x5299,0xe604,0x8660,0x0189,0xc3de,0x41f6,0x5c1e,0xb54e,0xef25,0x4bdd,0xefa8,0x9835,
    0xae71,0x67cf,0xa85e,0x7b4f,0x4abb,0xc0d0,0x1134,0x7eca,0xf128,0xc748,0xa49a,0xde1d,
    0x90ba,0xea29,0xce88,0xc62d,0x0078,0x0dce,0x454b,0xc58b,0xe23b,0x2684,0xcca1,0xfe11,
    0x69fc,0xaaca,0x6518,0x7547,
};
static constexpr unsigned kDriverSlots=sizeof(kSlotDiversity)/sizeof(kSlotDiversity[0]);
static_assert(kDriverSlots>kDispatch && kDriverSlots<=kSlots,"the dispatch slot lies in the table");
static void install(IORegistryEntry *driver) {
    if(originalDispatch || !driver)return;
    if(kSlotDiversity[kDispatch]!=kDivDispatch)return;
    const OSMetaClass *meta=driver->getMetaClass();
    const char *name=meta?meta->getClassName():nullptr;
    if(!name || (strcmp(name,"IOHIDEventDriver") && strcmp(name,"AppleUserHIDEventService"))) {native_touch_edge_install[0]=1;return;}
    void **table=vtableOf(driver);
    void **copy=static_cast<void **>(IOMalloc(kDriverSlots*sizeof(void *)));
    if(!copy)return;
    unsigned copied=0;
    native_touch_edge_install[2]=kSlots;
    for(unsigned i=0;i<kDriverSlots;++i) {
        void *entry=table[i];
        void *function=entry?ptrauth_strip(entry,ptrauth_key_function_pointer):nullptr;
        if(!entry || ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,
               ptrauth_blend_discriminator(&table[i],kSlotDiversity[i]))!=entry) {
            native_touch_edge_install[2]=i;copied=0;break;
        }
        if(i==kDispatch) {
            originalDispatch=reinterpret_cast<void (*)(IOService *,OSObject *,IOOptionBits)>(
                ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,0));
            function=ptrauth_strip(reinterpret_cast<void *>(&dispatch),ptrauth_key_function_pointer);
        }
        copy[i]=ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,ptrauth_blend_discriminator(&copy[i],kSlotDiversity[i]));
        copied=i+1;
    }
    native_touch_edge_install[1]=copied;
    if(copied!=kDriverSlots || !originalDispatch) {
        native_touch_edge_install[0]=2;originalDispatch=nullptr;IOFree(copy,kDriverSlots*sizeof(void *));
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
        IOLog("XIGUA27 HID: bottom edge dispatch refused at PAC slot %u\n", native_touch_edge_install[2]);
#endif
        return;
    }
    native_touch_edge_install[0]=3;
    __asm__ volatile("dmb ish":::"memory");
    *reinterpret_cast<void **>(driver)=ptrauth_sign_unauthenticated(copy,ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(driver,kVptrDiscriminator));
    native_touch_edge_stats[0]=1;
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
    IOLog("XIGUA27 HID: bottom edge dispatch installed\n");
#endif
}
#else
static void install(IORegistryEntry *driver) {
    if(originalDispatch || !driver)return;
    uintptr_t *table=*reinterpret_cast<uintptr_t **>(driver);
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kSlots*sizeof(uintptr_t)));
    if(!copy)return;
    memcpy(copy,table,kSlots*sizeof(uintptr_t));
    originalDispatch=copy[kDispatch];copy[kDispatch]=(uintptr_t)&dispatch;
    __asm__ volatile("dmb ish":::"memory");
    *reinterpret_cast<uintptr_t **>(driver)=copy;
    native_touch_edge_stats[0]=1;
}
#endif
#endif
}  // namespace edge
class NativeHidInput : public IOHIDDevice {
    OSDeclareDefaultStructors(NativeHidInput)
    IOWorkLoop *inputLoop=nullptr;
    IOTimerEventSource *timer=nullptr;
    bool down=false;
    uint8_t buttons=0;   // report 2 bits held by the hardware buttons
    bool touchEnabled=false;
    bool touchOnly=false;
    bool eventDriverFound=false;
    bool powerKeyOnly=false;
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
    XiguaPmicPowerKey27 powerKey;
    bool powerInputActive=false;
    uint8_t keysArmedMask=0;
    bool powerArmedLogged=false;
    bool allKeysArmedLogged=false;
    uint8_t previousKeySample=0;
    bool previousKeySampleValid=false;
    uint8_t keysPressed=0;
    uint64_t keyPressStartTicks[4]={};
    uint8_t keyReleaseSamples[4]={};
    bool homeTestHeld=false;
    bool powerTestHeld=false;
    IOTimerEventSource *powerTestReleaseTimer=nullptr;
    bool retryPowerReport=false;
    unsigned powerReadErrors=0;
    unsigned powerReportLogs=0;
#endif
    bool acceptingTouch=false;
    static IOReturn closeTouchAction(OSObject *owner,void *,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);
        if(self) {
            self->acceptingTouch=false;
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
            self->powerInputActive=false;
            const bool held=(self->keysPressed != 0)||self->powerTestHeld||self->homeTestHeld;
            self->keysPressed=0;
            self->powerTestHeld=self->homeTestHeld=false;
            if(self->powerTestReleaseTimer)self->powerTestReleaseTimer->cancelTimeout();
            if (held && !__atomic_load_n(&system_inshutdown,__ATOMIC_ACQUIRE))
                (void)self->submitKeysReport(0);
#endif
        }
        return kIOReturnSuccess;
    }
    IOReturn submitReport(IOMemoryDescriptor *report) {
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
        return handleReport(report,kIOHIDReportTypeInput,0);
#else
        return handleReport(report,0,0);
#endif
    }
    uint32_t lastSeq=0;
    int prevIds[TOUCH_FINGERS]={-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
    int prevX[TOUCH_FINGERS]={},prevY[TOUCH_FINGERS]={};
    static unsigned transformCoordinate(int value,int maximum) {
        if(value<0)value=0;if(value>=maximum)value=maximum-1;
        return (unsigned)((long long)value*32767/(maximum-1));
    }
    static void touchNotify(void *context) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(self && self->inputLoop)self->inputLoop->runAction(&NativeHidInput::touchAction,self);
    }
    static IOReturn touchAction(OSObject *owner,void *,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self || !self->acceptingTouch)return kIOReturnNotReady;
        self->touchSend();
        return kIOReturnSuccess;
    }
    void touchSend() {
        NativeHidInput *self=this;
        if(!self->hasEventDriverCached())return;
        uint32_t before=native_touch_seq;
        if((before&1) || before==self->lastSeq)return;
        __asm__ volatile("dmb ish":::"memory");
        unsigned count=native_touch_count;if(count>TOUCH_FINGERS)count=TOUCH_FINGERS;
        int ids[TOUCH_FINGERS],xs[TOUCH_FINGERS],ys[TOUCH_FINGERS];
        for(unsigned i=0;i<count;++i){ids[i]=native_touch_ids[i];xs[i]=native_touch_xs[i];ys[i]=native_touch_ys[i];}
        __asm__ volatile("dmb ish":::"memory");
        if(native_touch_seq!=before)return;
        self->lastSeq=before;
        unsigned char report[1+TOUCH_FINGERS*6+1]={3};
        unsigned slot=0;
        int nextIds[TOUCH_FINGERS],nextX[TOUCH_FINGERS],nextY[TOUCH_FINGERS];
        for(unsigned i=0;i<count && slot<TOUCH_FINGERS;++i,++slot) {
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
            unsigned x=transformCoordinate(xs[i],65536),y=transformCoordinate(ys[i],65536);
#else
            unsigned x=transformCoordinate(xs[i],30480),y=transformCoordinate(ys[i],20320);
#endif
            unsigned char *f=report+1+slot*6;
            f[0]=3;f[1]=(unsigned char)(ids[i]&0xff);f[2]=(unsigned char)x;f[3]=(unsigned char)(x>>8);f[4]=(unsigned char)y;f[5]=(unsigned char)(y>>8);
            nextIds[slot]=ids[i];nextX[slot]=(int)x;nextY[slot]=(int)y;
        }
        const unsigned downCount=slot;
        if(downCount>=2)edge::native_touch_hid_multi[0]=edge::native_touch_hid_multi[0]+1;
        if(downCount>edge::native_touch_hid_multi[1])edge::native_touch_hid_multi[1]=downCount;
        for(unsigned j=0;j<TOUCH_FINGERS;++j) {
            const int id=self->prevIds[j];
            if(id<0)continue;
            bool kept=false;
            for(unsigned i=0;i<downCount && !kept;++i)kept=(ids[i]&0xff)==(id&0xff);
            if(kept || slot>=TOUCH_FINGERS)continue;
            unsigned char *f=report+1+slot*6;
            f[0]=2;f[1]=(unsigned char)(id&0xff);
            f[2]=(unsigned char)self->prevX[j];f[3]=(unsigned char)(self->prevX[j]>>8);
            f[4]=(unsigned char)self->prevY[j];f[5]=(unsigned char)(self->prevY[j]>>8);
            ++slot;edge::native_touch_hid_multi[2]=edge::native_touch_hid_multi[2]+1;
        }
        if(!slot)return;
        report[1+TOUCH_FINGERS*6]=(unsigned char)slot;
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        if(result==kIOReturnSuccess) {
        for(unsigned j=0;j<TOUCH_FINGERS;++j) {
            self->prevIds[j]=j<downCount?nextIds[j]:-1;
            if(j<downCount){self->prevX[j]=nextX[j];self->prevY[j]=nextY[j];}
        }
        }
        native_hid_input_observed(6,result);
        native_touch_hid_reports=native_touch_hid_reports+1;
    }
    static void buttonsNotify(void *context,uint32_t mask) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(self && self->inputLoop)self->inputLoop->runAction(&NativeHidInput::buttonsAction,self,reinterpret_cast<void *>(uintptr_t(mask)));
    }
    static IOReturn buttonsAction(OSObject *owner,void *mask,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return kIOReturnSuccess;
        self->buttons=static_cast<uint8_t>(uintptr_t(mask)&0xe);
        if(!self->hasEventDriverCached())return kIOReturnSuccess;
        unsigned char report[]={2,static_cast<unsigned char>((self->down?1:0)|self->buttons)};
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(4,result);
        return kIOReturnSuccess;
    }
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
    uint8_t combinedReportMask(uint8_t physicalMask) const {
        return static_cast<uint8_t>((physicalMask & XiguaPmicPowerKey27::kAllKeysMask) |
                                    (powerTestHeld ? XiguaPmicPowerKey27::kKeyPower : 0u) |
                                    (homeTestHeld ? 1u : 0u));
    }
    IOReturn submitConsumerReport(uint8_t mask) {
        const unsigned char report[] = {2, mask};
        IOBufferMemoryDescriptor *buffer =
            IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result = buffer ? submitReport(buffer) : kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        return result;
    }
    IOReturn submitKeysReport(uint8_t physicalMask) {
        const uint8_t mask = combinedReportMask(physicalMask);
        IOReturn result = submitConsumerReport(mask);
        if (powerReportLogs < 64) {
            ++powerReportLogs;
            IOLog("XIGUA27 PWRKEY: physical HID pressed=%u mask=0x%x (volup=%u voldn=%u) result=0x%x\n",
                  unsigned((physicalMask & XiguaPmicPowerKey27::kKeyPower) != 0),
                  unsigned(mask),
                  unsigned((physicalMask & XiguaPmicPowerKey27::kKeyVolumeUp) != 0),
                  unsigned((physicalMask & XiguaPmicPowerKey27::kKeyVolumeDown) != 0),
                  unsigned(result));
        }
        return result;
    }
    static IOReturn homeTestAction(OSObject *owner,void *pressed,void *,void *,void *) {
        auto *self = OSDynamicCast(NativeHidInput,owner);
        if (!self || !self->powerKeyOnly || !self->powerInputActive ||
            !self->hasEventDriverCached()) return kIOReturnNotReady;
        self->homeTestHeld = pressed != nullptr;
        return self->submitConsumerReport(self->combinedReportMask(self->keysPressed));
    }
    __attribute__((minsize,noinline)) static void powerTestAutoRelease(OSObject *owner,IOTimerEventSource *) {
        auto *self=OSDynamicCast(NativeHidInput,owner);
        if(!self||!self->powerInputActive||!self->powerTestHeld)return;
        self->powerTestHeld=false;
        self->retryPowerReport=self->submitConsumerReport(self->combinedReportMask(self->keysPressed))!=kIOReturnSuccess;
    }
    __attribute__((minsize,noinline)) static IOReturn powerTestAction(OSObject *owner,void *pressed,void *,void *,void *) {
        auto *self=OSDynamicCast(NativeHidInput,owner);
        if(!self||!self->powerKeyOnly||!self->powerInputActive||!self->hasEventDriverCached())return kIOReturnNotReady;
        const bool powerArmed = (self->keysArmedMask & XiguaPmicPowerKey27::kKeyPower) != 0;
        const bool powerHeld = (self->keysPressed & XiguaPmicPowerKey27::kKeyPower) != 0;
        if(pressed&&(!powerArmed||powerHeld||self->powerTestHeld))return kIOReturnBusy;
        if(pressed&&!self->powerTestReleaseTimer){
            auto *timer=IOTimerEventSource::timerEventSource(self,powerTestAutoRelease);
            if(!timer)return kIOReturnNoMemory;
            const IOReturn status=self->inputLoop->addEventSource(timer);
            if(status!=kIOReturnSuccess){timer->release();return status;}
            self->powerTestReleaseTimer=timer;
        }
        self->powerTestHeld=pressed!=nullptr;
        if(self->powerTestReleaseTimer){
            if(pressed)self->powerTestReleaseTimer->setTimeoutMS(150);
            else self->powerTestReleaseTimer->cancelTimeout();
        }
        const IOReturn result=self->submitConsumerReport(self->combinedReportMask(self->keysPressed));
        self->retryPowerReport=result!=kIOReturnSuccess;
        return result;
    }
    static void schedulePowerPoll(IOTimerEventSource *source, uint32_t ms) {
        AbsoluteTime interval = 0;
        nanoseconds_to_absolutetime(static_cast<uint64_t>(ms) * NSEC_PER_MSEC, &interval);
        source->setTimeout(kIOTimeOptionsWithLeeway, interval, 0);
    }
    void pollPowerKey(IOTimerEventSource *source) {
        if (!powerInputActive || __atomic_load_n(&system_inshutdown,__ATOMIC_ACQUIRE)) return;
        if (!hasEventDriverCached()) {
            schedulePowerPoll(source, 100);
            return;
        }
        uint8_t sample = 0;
        int result = powerKey.readKeys(sample);
        if (result) {
            previousKeySampleValid = false;
            if (powerReadErrors < 8) {
                ++powerReadErrors;
                IOLog("XIGUA27 PWRKEY: PON read result=%d\n",result);
            }
            schedulePowerPoll(source, 16);
            return;
        }
        sample &= XiguaPmicPowerKey27::kAllKeysMask;

        // Require two consecutive released samples to arm each key at boot so a held key never misfires.
        if (previousKeySampleValid) {
            const uint8_t newlyReleased = static_cast<uint8_t>((~previousKeySample & ~sample) & XiguaPmicPowerKey27::kAllKeysMask);
            if (newlyReleased) {
                keysArmedMask = static_cast<uint8_t>(keysArmedMask | newlyReleased);
                if (!powerArmedLogged && (keysArmedMask & XiguaPmicPowerKey27::kKeyPower)) {
                    powerArmedLogged = true;
                    IOLog("XIGUA27 PWRKEY: physical input armed\n");
                }
                const uint8_t expectedMask = powerKey.hasVolumeDown()
                    ? XiguaPmicPowerKey27::kAllKeysMask
                    : static_cast<uint8_t>(XiguaPmicPowerKey27::kKeyPower | XiguaPmicPowerKey27::kKeyVolumeUp);
                if (!allKeysArmedLogged && (keysArmedMask & expectedMask) == expectedMask) {
                    allKeysArmedLogged = true;
                    IOLog("XIGUA27 KEYS: armed mask=0x%x (pwr=1 volup=1 voldn=%u)\n",
                          unsigned(keysArmedMask), unsigned(powerKey.hasVolumeDown()));
                }
            }
        }

        // Once armed: detect press on the very first pressed sample (zero dropped quick taps),
        // require >= 32 ms minimum press hold + 2 consecutive released samples (16 ms) to release.
        uint64_t nowTicks = 0;
        clock_get_uptime(&nowTicks);
        uint64_t minHoldTicks = 0;
        nanoseconds_to_absolutetime(32ULL * NSEC_PER_MSEC, &minHoldTicks);
        uint8_t nextPressed = keysPressed;
        static constexpr uint8_t kKeyBits[3] = {
            XiguaPmicPowerKey27::kKeyPower,
            XiguaPmicPowerKey27::kKeyVolumeUp,
            XiguaPmicPowerKey27::kKeyVolumeDown,
        };
        for (unsigned idx = 0; idx < 3; ++idx) {
            const uint8_t bit = kKeyBits[idx];
            if (!(keysArmedMask & bit)) continue;
            if (sample & bit) {
                keyReleaseSamples[idx] = 0;
                if (!(nextPressed & bit)) {
                    nextPressed = static_cast<uint8_t>(nextPressed | bit);
                    keyPressStartTicks[idx] = nowTicks;
                }
            } else if (nextPressed & bit) {
                if (keyReleaseSamples[idx] < 255) ++keyReleaseSamples[idx];
                if (keyReleaseSamples[idx] >= 2 && (nowTicks - keyPressStartTicks[idx]) >= minHoldTicks) {
                    nextPressed = static_cast<uint8_t>(nextPressed & ~bit);
                    keyReleaseSamples[idx] = 0;
                }
            }
        }
        if (keysPressed != nextPressed || retryPowerReport) {
            keysPressed = nextPressed;
            retryPowerReport = submitKeysReport(keysPressed) != kIOReturnSuccess;
        }
        previousKeySample = sample;
        previousKeySampleValid = true;
        schedulePowerPoll(source, 8);
    }
#endif
    bool hasEventDriverCached() {
        if(!eventDriverFound) {
            IORegistryEntry *driver=eventDriver(this,4);
            eventDriverFound=driver!=nullptr;
            if(driver && (touchEnabled || touchOnly))edge::install(driver);
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
            if(driver && powerKeyOnly) {
                const OSMetaClass *mc = driver->getMetaClass();
                IOLog("XIGUA27 PWRKEY: IOHIDEventDriver matched (%s)\n", mc ? mc->getClassName() : "unknown");
            }
            if(driver && !powerKeyOnly)native_hid_input_observed(7,0);
#endif
        }
        return eventDriverFound;
    }
    static bool hasEventDriver(IORegistryEntry *parent,unsigned depth) {return eventDriver(parent,depth)!=nullptr;}
    static IORegistryEntry *eventDriver(IORegistryEntry *parent,unsigned depth) {
        if(!depth)return nullptr;
        OSIterator *it=parent->getChildIterator(gIOServicePlane);if(!it)return nullptr;
        IORegistryEntry *found=nullptr;
        while(OSObject *child=it->getNextObject()) {
            IORegistryEntry *entry=OSDynamicCast(IORegistryEntry,child);
            if(!entry)continue;
            found=entry->metaCast("IOHIDEventDriver")?entry:eventDriver(entry,depth-1);
            if(found)break;
        }
        it->release();return found;
    }
    static void tick(OSObject *owner,IOTimerEventSource *source) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return;
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
        if(self->powerKeyOnly) {
            self->pollPowerKey(source);
            return;
        }
        if(!self->acceptingTouch)return;
        if(self->touchOnly)(void)self->hasEventDriverCached();
#endif
        native_hid_live_checkpoint(self);
        if(self->touchOnly){source->setTimeoutMS(1000);return;}
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
        source->setTimeoutMS(1000);return;
#else
        if(!self->down && !hasEventDriver(self,4)) {
            native_hid_input_observed(3,0);
            source->setTimeoutMS(1000);
            return;
        }
        native_hid_input_observed(3,1);
        if(!self->down && !native_hid_input_requested()) {source->setTimeoutMS(1000);return;}
        unsigned char report[]={2,static_cast<unsigned char>((self->down?0:1)|self->buttons)};
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(self->down?5:4,result);
        if(!self->down) {self->down=true;source->setTimeoutMS(100);}
        else {self->down=false;source->setTimeoutMS(1000);}
#endif
    }
public:
    void setTouchOnly() {touchOnly=true;}
    void setPowerKeyOnly() {powerKeyOnly=true;}
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
    IOReturn homeTestReport(bool pressed) {
        if (!inputLoop) return kIOReturnNotReady;
        return inputLoop->runAction(homeTestAction, this,
                                    reinterpret_cast<void *>(uintptr_t(pressed)));
    }
    IOReturn powerTestReport(bool pressed) {
        if(!inputLoop)return kIOReturnNotReady;
        return inputLoop->runAction(powerTestAction,this,reinterpret_cast<void *>(uintptr_t(pressed)));
    }
#endif
    IOWorkLoop *getWorkLoop() const override {return inputLoop;}
    OSString *newTransportString() const override {
        if (powerKeyOnly) return OSString::withCString("SPMI");
        return OSString::withCString(touchOnly?"SPI":"Virtual");
    }
    OSString *newProductString() const override {
        if (powerKeyOnly) return OSString::withCString("xigua PMIC Power/Volume Keys");
        return OSString::withCString(touchOnly?"xigua S3910 Touch Screen":"Offline HID input probe");
    }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if(!out)return kIOReturnBadArgument;
        unsigned char combined[sizeof(descriptor)+sizeof(touchDescriptor)];
        size_t size;
        if(touchOnly){size=sizeof(touchDescriptor);memcpy(combined,touchDescriptor,size);}
        else if(powerKeyOnly){size=sizeof(powerKeyDescriptor);memcpy(combined,powerKeyDescriptor,size);}
        else{
            size=sizeof(descriptor);memcpy(combined,descriptor,size);
            if(touchEnabled){memcpy(combined+size,touchDescriptor,sizeof(touchDescriptor));size+=sizeof(touchDescriptor);}
        }
        *out=IOBufferMemoryDescriptor::withBytes(combined,size,kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
    __attribute__((minsize)) bool start(IOService *provider) override {
        inputLoop=IOWorkLoop::workLoop();if(!inputLoop)return false;
        if(!setProperty("HIDDefaultBehavior",true))return false;
        unsigned touch=0;
        touchEnabled=!powerKeyOnly && PE_parse_boot_argn("sheng-touch-hid",&touch,sizeof(touch)) && touch==1;
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
        if (powerKeyOnly) {
            if (!setProperty("Built-In",true)) return false;
            int status = powerKey.open();
            if (status) {
                IOLog("XIGUA27 PWRKEY: PMK8550 observer setup result=%d\n",status);
                return false;
            }
            powerInputActive = true;
        }
#endif
        if(touchOnly||touchEnabled){setProperty("Built-In",true);setProperty("DisplayIntegrated",true);setProperty("DigitizerCollectionDispatch",true);}
        if(!IOHIDDevice::start(provider))return false;
        timer=IOTimerEventSource::timerEventSource(this,tick);
        if(!timer || inputLoop->addEventSource(timer)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(timer);IOHIDDevice::stop(provider);return false;
        }
        if(touchOnly||touchEnabled) {
            acceptingTouch=true;
            if(&native_touch_set_sink)native_touch_set_sink(&NativeHidInput::touchNotify,this);
        }
#if !defined(XIGUA27_PHYSICAL_HID) || !XIGUA27_PHYSICAL_HID
        if(!touchOnly && &native_buttons_set_sink)native_buttons_set_sink(&NativeHidInput::buttonsNotify,this);
#endif
        if (!powerKeyOnly) {
            setProperty("OfflineInputProbe",true);
            native_hid_input_observed(2,0);
            timer->setTimeoutMS(1000);
        } else {
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
            schedulePowerPoll(timer, 50);
#else
            timer->setTimeoutMS(1000);
#endif
        }
        return true;
    }
    void stop(IOService *provider) override {
        if(inputLoop)inputLoop->runAction(&NativeHidInput::closeTouchAction,this);
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
        if(powerTestReleaseTimer){
            powerTestReleaseTimer->cancelTimeout();inputLoop->removeEventSource(powerTestReleaseTimer);OSSafeReleaseNULL(powerTestReleaseTimer);
        }
#endif
        if((touchOnly||touchEnabled) && &native_touch_set_sink)native_touch_set_sink(nullptr,this);
#if !defined(XIGUA27_PHYSICAL_HID) || !XIGUA27_PHYSICAL_HID
        if(!touchOnly && &native_buttons_set_sink)native_buttons_set_sink(nullptr,nullptr);
#endif
        if(timer){timer->cancelTimeout();inputLoop->removeEventSource(timer);OSSafeReleaseNULL(timer);}
        IOHIDDevice::stop(provider);
    }
    void free() override {
#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
        powerKey.close();
#endif
        OSSafeReleaseNULL(inputLoop);
        IOHIDDevice::free();
    }
};
OSDefineMetaClassAndStructors(NativeHidInput,IOHIDDevice)
extern "C" __attribute__((minsize,noinline)) IOService *native_hid_input_allocate(void) {return new NativeHidInput;}
extern "C" __attribute__((minsize,noinline)) IOService *native_hid_touch_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setTouchOnly();return device;}

#if defined(XIGUA27_PHYSICAL_HID) && XIGUA27_PHYSICAL_HID
extern "C" IOReturn native_hid_home_test_report(IOService *device, bool pressed) {
    auto *input = OSDynamicCast(NativeHidInput,device);
    return input ? input->homeTestReport(pressed) : kIOReturnNotReady;
}
extern "C" __attribute__((minsize,noinline)) IOReturn native_hid_power_test_report(IOService *device,bool pressed) {
    auto *input=OSDynamicCast(NativeHidInput,device);
    return input?input->powerTestReport(pressed):kIOReturnNotReady;
}
extern "C" __attribute__((minsize,noinline)) IOService *native_hid_power_key_allocate(void) {
    NativeHidInput *device = new NativeHidInput;
    if (device) device->setPowerKeyOnly();
    return device;
}
#endif
