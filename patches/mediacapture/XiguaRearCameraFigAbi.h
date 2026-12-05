/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_REAR_CAMERA_FIG_ABI_H
#define XIGUA_REAR_CAMERA_FIG_ABI_H

#include <stddef.h>
#include <stdint.h>
#include <ptrauth.h>

#if !defined(__arm64e__) || !__has_feature(ptrauth_calls)
#error This capture ABI requires arm64e pointer authentication
#endif

/*
 * CoreMedia's 24A446 built-in iPhone capture ABI. Versions come from
 * H16ISP.mediacapture. CMCapture's CMIO tables use different class versions
 * and share the callback and vtable pointer authentication schemas.
 */
typedef struct OpaqueCMBaseObject *XiguaFigObject;
typedef const struct __CFAllocator *XiguaFigAllocator;
typedef const struct __CFString *XiguaFigString;
typedef const struct __CFArray *XiguaFigArray;
typedef const struct __CFDictionary *XiguaFigDictionary;
typedef const void *XiguaFigValue;
typedef struct opaqueCMSampleBuffer *XiguaFigSampleBuffer;
typedef int32_t XiguaFigStatus;
typedef XiguaFigStatus (*XiguaFigDeviceCreate)(XiguaFigAllocator, XiguaFigDictionary,
    XiguaFigObject *);

#define XIGUA_FIG_CODE(discriminator) __ptrauth(ptrauth_key_asia, 1, discriminator)
#define XIGUA_FIG_DATA(discriminator) __ptrauth(ptrauth_key_asda, 1, discriminator)

enum {
    XiguaFigBaseVersion = 1,
    XiguaFigDeviceVersion = 3,
    XiguaFigStreamVersion = 2,
    XiguaFigSyncGroupVersion = 2,
};

typedef struct {
    uint64_t version;
    uint64_t storage_size;
    const void *equal;
    XiguaFigStatus (* XIGUA_FIG_CODE(0x3af8) invalidate)(XiguaFigObject);
    void (* XIGUA_FIG_CODE(0x5680) finalize)(XiguaFigObject);
    XiguaFigString (* XIGUA_FIG_CODE(0xf18e) copy_description)(XiguaFigObject);
    XiguaFigStatus (* XIGUA_FIG_CODE(0x9725) copy_property)(XiguaFigObject, XiguaFigString,
        XiguaFigAllocator, XiguaFigValue *);
    XiguaFigStatus (* XIGUA_FIG_CODE(0x2724) set_property)(XiguaFigObject, XiguaFigString, XiguaFigValue);
    const void *reserved[4];
} XiguaFigBaseClass;

typedef struct {
    uint64_t version;
    const void *processing_session_create;
    XiguaFigStatus (* XIGUA_FIG_CODE(0x0d64) request_control)(XiguaFigObject, XiguaFigArray,
        XiguaFigDictionary);
    XiguaFigStatus (* XIGUA_FIG_CODE(0x8abf) relinquish_control)(XiguaFigObject, XiguaFigArray,
        XiguaFigDictionary);
    const void *reserved[4];
} XiguaFigDeviceClass;

typedef struct {
    uint64_t version;
    XiguaFigStatus (* XIGUA_FIG_CODE(0x0d9f) start)(XiguaFigObject);
    XiguaFigStatus (* XIGUA_FIG_CODE(0x82f5) stop)(XiguaFigObject);
    XiguaFigStatus (* XIGUA_FIG_CODE(0xd980) add_attachments)(XiguaFigObject,
        XiguaFigSampleBuffer, XiguaFigDictionary);
    const void *reaction_effect;
    const void *reserved;
} XiguaFigStreamClass;

typedef struct {
    uint64_t version;
    XiguaFigStatus (* XIGUA_FIG_CODE(0x74b6) stop)(XiguaFigObject);
    const void *reserved;
} XiguaFigSyncGroupClass;

typedef struct {
    const void *reserved;
    const XiguaFigBaseClass * XIGUA_FIG_DATA(0xb911) base;
    const XiguaFigDeviceClass * XIGUA_FIG_DATA(0xe0cc) device;
} XiguaFigDeviceVTable;

typedef struct {
    const void *reserved;
    const XiguaFigBaseClass * XIGUA_FIG_DATA(0xb911) base;
    const XiguaFigStreamClass * XIGUA_FIG_DATA(0x49c6) stream;
} XiguaFigStreamVTable;

typedef struct {
    const void *reserved;
    const XiguaFigBaseClass * XIGUA_FIG_DATA(0xb911) base;
    const XiguaFigSyncGroupClass * XIGUA_FIG_DATA(0x06b0) sync_group;
} XiguaFigSyncGroupVTable;

_Static_assert(sizeof(XiguaFigBaseClass) == 0x60, "24A446 CMBaseClass size");
_Static_assert(sizeof(XiguaFigDeviceClass) == 0x40, "24A446 device class size");
_Static_assert(sizeof(XiguaFigStreamClass) == 0x30, "24A446 stream class size");
_Static_assert(sizeof(XiguaFigSyncGroupClass) == 0x18, "24A446 sync group class size");
_Static_assert(sizeof(XiguaFigDeviceVTable) == 0x18, "24A446 device vtable size");
_Static_assert(sizeof(XiguaFigStreamVTable) == 0x18, "24A446 stream vtable size");
_Static_assert(sizeof(XiguaFigSyncGroupVTable) == 0x18, "24A446 sync group vtable size");
_Static_assert(offsetof(XiguaFigBaseClass, copy_property) == 0x30, "24A446 property slot");
_Static_assert(offsetof(XiguaFigDeviceClass, request_control) == 0x10, "24A446 device control slot");
_Static_assert(offsetof(XiguaFigStreamClass, add_attachments) == 0x18, "24A446 stream attachment slot");

#endif
