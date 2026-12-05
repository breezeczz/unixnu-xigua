/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraBandwidth.h"
#include "XiguaRearCameraBoard.h"
#include "XiguaRearCameraClocks.h"
#include "XiguaRearCameraCpas.h"
#include "XiguaRearCameraDma.h"
#include "XiguaRearCameraDmaNative.h"
#include "XiguaRearCameraNativeCapture.h"
#include "XiguaRearCameraNoc.h"
#include "XiguaRearCameraResources.h"
#include "XiguaRearCameraStream.h"
#include "XiguaRearCameraTransport.h"
#include "XiguaCameraSensorTables.h"
#include "XiguaCameraAppsSmmu.h"
#include "QcomRpmhTransaction.h"

#include <IOKit/IOLib.h>
#include <arm/machine_routines.h>
#include <arm/memory_types.h>
#include <sys/errno.h>
#include <vm/memory_types.h>
#include <vm/pmap.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern unsigned fuxi_gpu_access(uintptr_t, uint64_t *, unsigned, unsigned);

typedef struct {
    uintptr_t physical;
    size_t size;
    vm_offset_t mapping;
} CameraWindow;

enum {
    CameraWindowCount = 15,
    Camcc = 0x0ade0000,
    TitanGdscr = 0x0adf4058,
    DisplayGdscr = 0x0af09000,
    AppsRsc = 0x17a20000,
    AppsTcs = AppsRsc + 0xd00,
    CmdDbSize = 0x20000,
    GdscCollapse = 1,
    GdscHwControl = 2,
    GdscUpComplete = 1u << 16,
    GdscDownComplete = 1u << 15,

    /* SPMI PMIC Arbiter v7 (SM8550, EE 0) for Front DVDD & PM8550 Flash LED */
    SpmiCore = 0x0c400000,
    SpmiCnfg = 0x0c42d000,
    SpmiObs = 0x0c440000,
    SpmiChn = 0x0c500000,
    SpmiFrontDvddPpid = 0x28b, /* sid=2 (pm8550vs@2), pid=0x8b (0x8800 + 3*0x100 = GPIO4) */
    SpmiFlashLedPpid = 0x1ee,  /* sid=1 (pm8550@1), pid=0xee (qcom,flash_led@ee00) */
    PmicGpioModeCtl = 0x40,
    PmicGpioDigVinCtl = 0x41,
    PmicGpioDigOutSourceCtl = 0x44,
    PmicGpioDigOutCtl = 0x45,
    PmicGpioEnCtl = 0x46,

    /* PM8550 qcom,pm8350c-flash-led registers (verified from xigua leds-qti-flash.ko) */
    FlashRegPerphSubtype = 0x05,
    FlashRegSafetyTimer0 = 0x3e, /* + ch (0..3): bit7=TMR_EN, bits[6:0]=((ms+5)/10)-1 */
    FlashRegItrgt0 = 0x42,       /* + ch (0..3): bits[6:0]=((ma*1000+ires/2)/ires)-1 */
    FlashRegModuleEn = 0x46,     /* 0x80=enable, 0x00=disable */
    FlashRegIres = 0x49,         /* bit ch: 1=5000 uA/step (<=640mA), 0=12500 uA/step */
    FlashRegStrobeCfg0 = 0x4a,   /* + ch (0..3): mask 0x74, 0x00=SW strobe */
    FlashRegStrobeCtrl = 0x4e,   /* bit ch: 1=strobe on, 0=off */
    FlashRegLmhMitigation = 0x65,/* 0x00 for total current < 1000 mA */
};

typedef struct {
    CameraWindow windows[CameraWindowCount];
    uint32_t rails[XiguaCameraRailCount];
    XiguaRearCameraVrmLease phy1200_lease;
    XiguaRearCameraVrmLease phy900_lease;
    QcomRpmhResource parents[XiguaCameraParentCount];
    QcomBcmResource stream_bcm[XiguaCameraBcmCount];
    QcomBcmResource cpas_ahb[2];
    uint32_t rsc_id;
    bool rpmh_fault;

    /* SPMI Front DVDD (PM8550VS_C GPIO4) saved state */
    int front_dvdd_apid;
    bool front_dvdd_saved;
    uint8_t front_dvdd_orig[5]; /* MODE, VIN, OUT_SRC, OUT_CTL, EN */
} CameraNative;

static const uintptr_t CmdDb = 0x81c60000u;
static const uint32_t GdscOn = UINT32_C(1) << 31;
static const uint64_t CameraIova = UINT64_C(0x10000000);

static vm_offset_t camera_address(CameraNative *native, uintptr_t physical)
{
    for (unsigned i = 0; i < CameraWindowCount; ++i) {
        const CameraWindow *window = &native->windows[i];
        if (window->mapping && physical >= window->physical &&
            physical - window->physical < window->size)
            return window->mapping + (physical - window->physical);
    }
    return 0;
}

static bool camera_read(void *context, uintptr_t physical, uint32_t *value)
{
    vm_offset_t address = camera_address(context, physical);
    uint64_t data = 0;
    if (!address || fuxi_gpu_access(address, &data, 0, 0))
        return false;
    *value = (uint32_t)data;
    return true;
}

static bool camera_write(void *context, uintptr_t physical, uint32_t value)
{
    vm_offset_t address = camera_address(context, physical);
    uint64_t data = value;
    return address && fuxi_gpu_access(address, &data, 1, 0) == 0;
}

static void camera_delay(void *context, unsigned microseconds)
{
    (void)context;
    IODelay(microseconds);
}

static uint32_t rpmh_read(void *context, uint32_t offset)
{
    CameraNative *native = context;
    uint32_t value;
    if (!native->rpmh_fault && camera_read(native, AppsTcs + offset, &value))
        return value;
    native->rpmh_fault = true;
    return UINT32_MAX;
}

static void rpmh_write(void *context, uint32_t offset, uint32_t value)
{
    CameraNative *native = context;
    if (!native->rpmh_fault && !camera_write(native, AppsTcs + offset, value))
        native->rpmh_fault = true;
}

static QcomRpmhIo camera_rpmh(CameraNative *native)
{
    return (QcomRpmhIo){rpmh_read, rpmh_write, camera_delay, native, 0x4000 - 0xd00};
}

/* SPMI PMIC Arbiter v7 helpers for PM8550VS_C GPIO4 (FRONT_DVDD_EN, PPID 0x28b). */
static bool spmi_find_apid(uint32_t ppid, int *out_apid)
{
    vm_offset_t core = ml_io_map_unmappable(SpmiCore, 0x4000, VM_WIMG_IO);
    vm_offset_t cnfg = ml_io_map_unmappable(SpmiCnfg & ~0x3fffu, 0x4000, VM_WIMG_IO);
    if (!core || !cnfg) {
        if (core) ml_io_unmap(core, 0x4000);
        if (cnfg) ml_io_unmap(cnfg, 0x4000);
        return false;
    }
    uint64_t ver = 0, feat = 0;
    bool ok = !fuxi_gpu_access(core + 0, &ver, 0, 0) &&
        !fuxi_gpu_access(core + 4, &feat, 0, 0);
    int found = -1;
    uint32_t apids = (uint32_t)(feat & 0x7ffu);
    if (ok && ver >= 0x70000000u && ver < 0x80000000u && apids > 0 && apids <= 1024) {
        const vm_offset_t cnfg_off = cnfg + (SpmiCnfg & 0x3fffu);
        for (uint32_t i = 0; i < apids; ++i) {
            uint64_t map = 0;
            if (fuxi_gpu_access(core + 0x2000u + 4u * i, &map, 0, 0))
                break;
            if (!map || (((uint32_t)map >> 8) & 0xfffu) != ppid)
                continue;
            uint64_t own = 0;
            if (fuxi_gpu_access(cnfg_off + 4u * i, &own, 0, 0))
                break;
            if (found < 0 || (own & 7u) == 0)
                found = (int)i;
        }
    }
    ml_io_unmap(core, 0x4000);
    ml_io_unmap(cnfg, 0x4000);
    if (found < 0)
        return false;
    *out_apid = found;
    return true;
}

static bool spmi_wait_ch(vm_offset_t ch)
{
    for (unsigned n = 0; n < 100000; ++n) {
        uint64_t st = 0;
        if (fuxi_gpu_access(ch + 0x08, &st, 0, 0))
            return false;
        if (st & 1u)
            return (st & 0xeu) == 0;
    }
    return false;
}

static bool spmi_rw8(int apid, uint8_t reg, bool write, uint8_t *val)
{
    const uintptr_t phys = write ?
        (SpmiChn + (uintptr_t)apid * 0x1000u) :
        (SpmiObs + (uintptr_t)apid * 0x20u);
    const uintptr_t page = phys & ~(uintptr_t)0x3fffu;
    const uintptr_t off = phys & 0x3fffu;
    vm_offset_t map = ml_io_map_unmappable(page, 0x4000, VM_WIMG_IO);
    if (!map)
        return false;
    const vm_offset_t ch = map + off;
    bool ok = true;
    if (write) {
        uint64_t wdata = *val;
        uint64_t cmd = ((uint64_t)0u << 27) | ((uint64_t)reg << 4);
        ok = !fuxi_gpu_access(ch + 0x10, &wdata, 1, 0) &&
            !fuxi_gpu_access(ch + 0x00, &cmd, 1, 0) &&
            spmi_wait_ch(ch);
    } else {
        uint64_t cmd = ((uint64_t)1u << 27) | ((uint64_t)reg << 4);
        uint64_t rdata = 0;
        ok = !fuxi_gpu_access(ch + 0x00, &cmd, 1, 0) &&
            spmi_wait_ch(ch) &&
            !fuxi_gpu_access(ch + 0x18, &rdata, 0, 0);
        if (ok)
            *val = (uint8_t)(rdata & 0xffu);
    }
    ml_io_unmap(map, 0x4000);
    return ok;
}

static bool spmi_update_bits(int apid, uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t cur = 0;
    if (!spmi_rw8(apid, reg, false, &cur))
        return false;
    uint8_t next = (uint8_t)((cur & (uint8_t)~mask) | (val & mask));
    return spmi_rw8(apid, reg, true, &next);
}

/* Standalone PM8550 SPMI Flash/Torch LED driver (PPID 0x1ee, qcom,pm8350c-flash-led).
 * Channels 0 and 1 are driven symmetrically matching xigua's DT led:switch_2 (symmetry-en).
 * Callable whether or not a camera stream is active (supports Control Center Flashlight). */
int xigua27_camera_set_flash(uint32_t mode, uint32_t current_ma, uint32_t duration_ms)
{
    static int s_flash_apid = -1;
    static bool s_flash_inited = false;
    if (s_flash_apid < 0) {
        int found = -1;
        if (!spmi_find_apid(SpmiFlashLedPpid, &found))
            return ENODEV;
        s_flash_apid = found;
    }
    const int apid = s_flash_apid;
    if (!s_flash_inited) {
        uint8_t subtype = 0;
        if (!spmi_rw8(apid, FlashRegPerphSubtype, false, &subtype))
            return EIO;
        /* Match qti_flash_led_setup: timer off + SW strobe on ch 0 & ch 1. */
        for (uint8_t ch = 0; ch < 2u; ++ch) {
            if (!spmi_update_bits(apid, (uint8_t)(FlashRegSafetyTimer0 + ch), 0x80u, 0x00u) ||
                !spmi_update_bits(apid, (uint8_t)(FlashRegStrobeCfg0 + ch), 0x74u, 0x00u))
                return EIO;
        }
        s_flash_inited = true;
    }

    if (mode == XiguaCameraFlashOff || current_ma == 0u) {
        uint8_t zero = 0x00u;
        bool ok = spmi_update_bits(apid, FlashRegStrobeCtrl, 0x03u, 0x00u);
        (void)spmi_rw8(apid, FlashRegLmhMitigation, true, &zero);
        ok &= spmi_rw8(apid, FlashRegModuleEn, true, &zero);
        for (uint8_t ch = 0; ch < 2u; ++ch) {
            ok &= spmi_update_bits(apid, (uint8_t)(FlashRegItrgt0 + ch), 0x7fu, 0x00u);
            ok &= spmi_update_bits(apid, (uint8_t)(FlashRegSafetyTimer0 + ch), 0x80u, 0x00u);
        }
        return ok ? 0 : EIO;
    }

    if (mode != XiguaCameraFlashTorch && mode != XiguaCameraFlashStrobe)
        return EINVAL;

    const bool is_strobe = (mode == XiguaCameraFlashStrobe);
    const uint32_t max_total = is_strobe ? 900u : 400u;
    const uint32_t min_total = is_strobe ? 100u : 10u;
    if (current_ma < min_total)
        current_ma = min_total;
    if (current_ma > max_total)
        current_ma = max_total;

    /* Split evenly across ch 0 & ch 1 (50..450 mA/ch <= 640 mA -> 5000 uA/step fine IRES). */
    const uint32_t per_ch_ma = current_ma >> 1;
    uint32_t step = (per_ch_ma * 1000u + 2500u) / 5000u;
    if (step > 0u)
        --step;
    if (step > 0x7fu)
        step = 0x7fu;

    if (is_strobe) {
        /* De-strobe first so the PM8550 hardware safety timer starts fresh on strobe edge. */
        if (!spmi_update_bits(apid, FlashRegStrobeCtrl, 0x03u, 0x00u))
            return EIO;
    }

    /* Select 5000 uA/step resolution (bit ch = 1 in 0x49) for ch 0 & ch 1. */
    if (!spmi_update_bits(apid, FlashRegIres, 0x03u, 0x03u))
        return EIO;

    uint8_t timer_reg = 0x00u;
    if (is_strobe) {
        if (duration_ms == 0u)
            duration_ms = 450u;
        if (duration_ms < 50u)
            duration_ms = 50u;
        if (duration_ms > 600u)
            duration_ms = 600u;
        uint32_t tcode = (duration_ms + 5u) / 10u;
        if (tcode > 0u)
            --tcode;
        if (tcode > 0x7fu)
            tcode = 0x7fu;
        timer_reg = (uint8_t)(0x80u | tcode);
    }

    for (uint8_t ch = 0; ch < 2u; ++ch) {
        if (!spmi_update_bits(apid, (uint8_t)(FlashRegStrobeCfg0 + ch), 0x74u, 0x00u) ||
            !spmi_update_bits(apid, (uint8_t)(FlashRegItrgt0 + ch), 0x7fu, (uint8_t)step))
            return EIO;
        if (is_strobe) {
            if (!spmi_rw8(apid, (uint8_t)(FlashRegSafetyTimer0 + ch), true, &timer_reg))
                return EIO;
        } else {
            if (!spmi_update_bits(apid, (uint8_t)(FlashRegSafetyTimer0 + ch), 0x80u, 0x00u))
                return EIO;
        }
    }

    uint8_t zero = 0x00u;
    uint8_t mod_en = 0x80u;
    (void)spmi_rw8(apid, FlashRegLmhMitigation, true, &zero);
    if (!spmi_rw8(apid, FlashRegModuleEn, true, &mod_en) ||
        !spmi_update_bits(apid, FlashRegStrobeCtrl, 0x03u, 0x03u))
        return EIO;
    return 0;
}

static bool front_dvdd_gpio_set(CameraNative *native, bool enable)
{
    static int s_cached_front_dvdd_apid = -1;
    if (native->front_dvdd_apid < 0) {
        if (s_cached_front_dvdd_apid >= 0) {
            native->front_dvdd_apid = s_cached_front_dvdd_apid;
        } else if (spmi_find_apid(SpmiFrontDvddPpid, &native->front_dvdd_apid)) {
            s_cached_front_dvdd_apid = native->front_dvdd_apid;
        } else {
            return false;
        }
    }
    const int apid = native->front_dvdd_apid;
    static const uint8_t XIGUA_CAM_TABLE_SEC regs[5] = {
        PmicGpioModeCtl, PmicGpioDigVinCtl, PmicGpioDigOutSourceCtl,
        PmicGpioDigOutCtl, PmicGpioEnCtl,
    };
    static const uint8_t XIGUA_CAM_TABLE_SEC on_seq[5][2] = {
        {PmicGpioDigVinCtl, 0x01}, {PmicGpioDigOutCtl, 0x02},
        {PmicGpioDigOutSourceCtl, 0x80}, {PmicGpioModeCtl, 0x01}, {PmicGpioEnCtl, 0x80},
    };
    if (enable) {
        if (!native->front_dvdd_saved) {
            for (unsigned i = 0; i < 5; ++i)
                if (!spmi_rw8(apid, regs[i], false, &native->front_dvdd_orig[i]))
                    return false;
            native->front_dvdd_saved = true;
        }
        bool ok = true;
        for (unsigned i = 0; i < 5 && ok; ++i) {
            uint8_t v = on_seq[i][1];
            ok = spmi_rw8(apid, on_seq[i][0], true, &v);
        }
        if (ok)
            IODelay(200);
        return ok;
    }
    uint8_t v_low = 0x00;
    bool ok = spmi_rw8(apid, PmicGpioDigOutSourceCtl, true, &v_low);
    if (ok && native->front_dvdd_saved) {
        for (int i = 4; i >= 0; --i) {
            uint8_t v = native->front_dvdd_orig[i];
            if (!spmi_rw8(apid, regs[i], true, &v)) {
                ok = false;
                break;
            }
        }
    }
    return ok;
}

static bool camera_rail(void *context, XiguaRearCameraRail rail, bool enable)
{
    CameraNative *native = context;
    if (rail == XiguaCameraFrontDigital)
        return front_dvdd_gpio_set(native, enable);
    QcomRpmhIo io = camera_rpmh(native);
    if (rail == XiguaCameraPhy1200) {
        bool ok = xigua_rear_camera_phy_supply(&io, native->rsc_id,
            native->rails[rail], 1200, 1264, &native->phy1200_lease, enable);
        return ok && !native->rpmh_fault;
    }
    if (rail == XiguaCameraPhy900) {
        bool ok = xigua_rear_camera_phy_supply(&io, native->rsc_id,
            native->rails[rail], 904, 960, &native->phy900_lease, enable);
        return ok && !native->rpmh_fault;
    }
    static const uint32_t XIGUA_CAM_TABLE_SEC millivolts[XiguaCameraRailCount] = {
        [XiguaCameraAnalog] = 2800,
        [XiguaCameraIo] = 1800,
        [XiguaCameraDigital] = 1104,
        [XiguaCameraAuxiliary1] = 1800,
        [XiguaCameraAuxiliary2] = 2800,
        [XiguaCameraFrontAnalog] = 2800,
        [XiguaCameraUltraWideAnalog] = 2850,
        [XiguaCameraUltraWideDigital] = 1200,
    };
    uint32_t resource = native->rails[rail];
    QcomRpmhResult result;
    const uint32_t addresses[] = {resource + 8, resource, resource + 4};
    const uint32_t values[] = {7, millivolts[rail], enable};
    unsigned first = enable ? 0 : 2;
    int rc = qcom_rpmh_transaction(&io, native->rsc_id, 3, 2,
        addresses + first, values + first, 3 - first, 500, &result);
    return !native->rpmh_fault && !rc && result.completed && result.restored;
}

static bool resolve_resources(CameraNative *native)
{
    static struct {
        bool valid;
        uint32_t rails[XiguaCameraRailCount];
        QcomRpmhResource parents[XiguaCameraParentCount];
        QcomBcmResource stream_bcm[XiguaCameraBcmCount];
        QcomBcmResource cpas_ahb[2];
    } s_cmd_db_cache;
    if (s_cmd_db_cache.valid) {
        memcpy(native->rails, s_cmd_db_cache.rails, sizeof(native->rails));
        memcpy(native->parents, s_cmd_db_cache.parents, sizeof(native->parents));
        memcpy(native->stream_bcm, s_cmd_db_cache.stream_bcm, sizeof(native->stream_bcm));
        memcpy(native->cpas_ahb, s_cmd_db_cache.cpas_ahb, sizeof(native->cpas_ahb));
        return true;
    }
    static const char *const XIGUA_CAM_TABLE_SEC rail_names[XiguaCameraRailCount] = {
        [XiguaCameraAnalog] = "ldom3",
        [XiguaCameraIo] = "ldob10",
        [XiguaCameraDigital] = "ldom1",
        [XiguaCameraAuxiliary1] = "ldom5",
        [XiguaCameraAuxiliary2] = "ldom7",
        [XiguaCameraPhy1200] = "ldoe3",
        [XiguaCameraPhy900] = "ldoe1",
        [XiguaCameraFrontAnalog] = "ldom4",
        [XiguaCameraFrontDigital] = NULL, /* SPMI PM8550VS_C GPIO4 */
        [XiguaCameraUltraWideAnalog] = "ldom6",
        [XiguaCameraUltraWideDigital] = "ldom2",
    };
    static const char *const XIGUA_CAM_TABLE_SEC parent_names[XiguaCameraParentCount] = {
        "mmcx.lvl", "mx.lvl", "mxc.lvl",
    };
    static const char *const XIGUA_CAM_TABLE_SEC bcm_names[XiguaCameraBcmCount] = {
        [XiguaCameraBcmMM0] = "MM0",
        [XiguaCameraBcmMM1] = "MM1",
        [XiguaCameraBcmSH0] = "SH0",
        [XiguaCameraBcmSH1] = "SH1",
        [XiguaCameraBcmMC0] = "MC0",
        [XiguaCameraBcmACV] = "ACV",
    };
    vm_offset_t mapping = ml_io_map_unmappable(CmdDb, CmdDbSize, VM_WIMG_IO);
    if (!mapping)
        return false;
    uint32_t *copy = IOMallocData(CmdDbSize);
    bool ok = copy != NULL;
    for (unsigned word = 0; ok && word < CmdDbSize / sizeof(*copy); ++word) {
        uint64_t value = 0;
        ok = !fuxi_gpu_access(mapping + word * sizeof(*copy), &value, 0, 0);
        copy[word] = (uint32_t)value;
    }
    for (unsigned i = 0; ok && i < XiguaCameraRailCount; ++i) {
        if (!rail_names[i])
            continue;
        QcomRpmhResource resource = {0};
        ok = qcom_cmd_db_find((const uint8_t *)copy, CmdDbSize, rail_names[i], &resource) == 0 &&
            resource.address && !(resource.address & 3u) && resource.address <= UINT32_MAX - 8;
        native->rails[i] = resource.address;
    }
    for (unsigned i = 0; ok && i < XiguaCameraParentCount; ++i) {
        ok = qcom_cmd_db_find((const uint8_t *)copy, CmdDbSize, parent_names[i],
            &native->parents[i]) == 0;
    }
    for (unsigned i = 0; ok && i < XiguaCameraBcmCount; ++i) {
        ok = qcom_cmd_db_bcm((const uint8_t *)copy, CmdDbSize, bcm_names[i],
            &native->stream_bcm[i]) == QcomBcmOk;
    }
    if (ok) {
        ok = qcom_cmd_db_bcm((const uint8_t *)copy, CmdDbSize, "SH1", &native->cpas_ahb[0]) == QcomBcmOk &&
            qcom_cmd_db_bcm((const uint8_t *)copy, CmdDbSize, "CN0", &native->cpas_ahb[1]) == QcomBcmOk;
    }
    if (copy)
        IOFreeData(copy, CmdDbSize);
    ml_io_unmap(mapping, CmdDbSize);
    if (ok) {
        memcpy(s_cmd_db_cache.rails, native->rails, sizeof(native->rails));
        memcpy(s_cmd_db_cache.parents, native->parents, sizeof(native->parents));
        memcpy(s_cmd_db_cache.stream_bcm, native->stream_bcm, sizeof(native->stream_bcm));
        memcpy(s_cmd_db_cache.cpas_ahb, native->cpas_ahb, sizeof(native->cpas_ahb));
        s_cmd_db_cache.valid = true;
    }
    return ok;
}

static bool wait_domain(CameraNative *native, bool on)
{
    uint32_t mask = on ? GdscUpComplete : GdscDownComplete;
    for (unsigned poll = 0; poll < 1500; ++poll) {
        uint32_t status;
        if (!camera_read(native, TitanGdscr + 4, &status))
            return false;
        if (status & mask)
            return true;
        IODelay(1);
    }
    return false;
}

typedef struct {
    CameraNative *native;
    const XiguaRearCameraStreamRequest *stream;
    int error;
} StreamSession;

static bool stream_with_cpas_active(void *context, bool *retain)
{
    StreamSession *sess = context;
    CameraNative *native = sess->native;
    typedef struct {
        XiguaRearCameraMode mode;
        XiguaRearCameraRdiInput rdi;
        const XiguaRearCameraPhyProgram *phy;
        unsigned phy_index;
    } CamSpec;
    static const CamSpec XIGUA_CAM_TABLE_SEC kCamSpecs[XiguaCameraCount] = {
        [XiguaCameraIdRear] = {
            .mode = {
                kImx890InitRegs, sizeof(kImx890InitRegs) / sizeof(kImx890InitRegs[0]),
                kImx890Mode4096x3072Regs, sizeof(kImx890Mode4096x3072Regs) / sizeof(kImx890Mode4096x3072Regs[0]),
                kImx890StreamOnRegs, sizeof(kImx890StreamOnRegs) / sizeof(kImx890StreamOnRegs[0]),
                kImx890StreamOffRegs, sizeof(kImx890StreamOffRegs) / sizeof(kImx890StreamOffRegs[0]),
                XiguaCameraTransportWidth, XiguaCameraTransportHeight, XiguaCameraTransportFrameBytes,
            },
            .rdi = {0, 0, 0x210u, 3, 3, true, CameraIova,
                    XiguaRearCameraStreamSlots * XiguaRearCameraRaw10Bytes, XiguaCameraTransportFrameBytes},
            .phy = &kImx890PhyProgram,
            .phy_index = 2u,
        },
        [XiguaCameraIdFront] = {
            .mode = {
                kS5k3p9InitRegs, sizeof(kS5k3p9InitRegs) / sizeof(kS5k3p9InitRegs[0]),
                kS5k3p9Mode2304x1728Regs, sizeof(kS5k3p9Mode2304x1728Regs) / sizeof(kS5k3p9Mode2304x1728Regs[0]),
                kS5k3p9StreamOnRegs, sizeof(kS5k3p9StreamOnRegs) / sizeof(kS5k3p9StreamOnRegs[0]),
                kS5k3p9StreamOffRegs, sizeof(kS5k3p9StreamOffRegs) / sizeof(kS5k3p9StreamOffRegs[0]),
                XiguaCameraFrontWidth, XiguaCameraFrontHeight, XiguaCameraFrontFrameBytes,
            },
            .rdi = {0, 0, 0x3210u, 4, 2, false, CameraIova,
                    XiguaRearCameraStreamSlots * XiguaRearCameraRaw10Bytes, XiguaCameraFrontFrameBytes},
            .phy = &kS5k3p9PhyProgram,
            .phy_index = 1u,
        },
        [XiguaCameraIdUltraWide] = {
            .mode = {
                kImx355InitRegs, sizeof(kImx355InitRegs) / sizeof(kImx355InitRegs[0]),
                kImx355Mode3264x2448Regs, sizeof(kImx355Mode3264x2448Regs) / sizeof(kImx355Mode3264x2448Regs[0]),
                kImx355StreamOnRegs, sizeof(kImx355StreamOnRegs) / sizeof(kImx355StreamOnRegs[0]),
                kImx355StreamOffRegs, sizeof(kImx355StreamOffRegs) / sizeof(kImx355StreamOffRegs[0]),
                XiguaCameraUltraWideWidth, XiguaCameraUltraWideHeight, XiguaCameraUltraWideFrameBytes,
            },
            .rdi = {0, 0, 0x3210u, 4, 5, false, CameraIova,
                    XiguaRearCameraStreamSlots * XiguaRearCameraRaw10Bytes, XiguaCameraUltraWideFrameBytes},
            .phy = &kImx355PhyProgram,
            .phy_index = 4u,
        },
    };
    const uint32_t cam = sess->stream->camera_id;
    const CamSpec *sp = &kCamSpecs[cam];
    const XiguaRearCameraBoardIo board_io = {
        native, camera_read, camera_write, camera_delay, camera_rail,
    };
    const XiguaRearCameraRdiIo receiver_io = {native, camera_read, camera_write};
    const XiguaRearCameraNativeCaptureInput input = {
        .board = &board_io,
        .receiver = &receiver_io,
        .receiver_delay_us = camera_delay,
        .camera_id = cam,
        .phy_index = sp->phy_index,
        .mode = &sp->mode,
        .phy = sp->phy,
        .rdi = &sp->rdi,
        .frame_polls = 800,
        .on_frame = sess->stream->on_frame,
        .pick_next_slot = sess->stream->pick_next_slot,
        .stop_requested = sess->stream->stop_requested,
        .poll_ae = sess->stream->poll_ae,
        .poll_focus = sess->stream->poll_focus,
        .dma_storage = sess->stream->dma_storage,
        .cached_dma = (XiguaRearCameraDmaNative **)sess->stream->cached_dma,
        .stream_context = sess->stream->context,
    };
    XiguaRearCameraNativeCaptureResult result = xigua_rear_camera_native_capture(&input);
    *retain = result.retain_power;
    if (result.frame && !*retain && !xigua_rear_camera_dma_destroy(result.frame))
        *retain = true;
    printf("X27CAM c%u id=%04x b=%d rx=%u %08x/%08x cap=%d dma=%d f=%llu r=%u\n",
        sess->stream->camera_id, result.board.cci.value, result.board.status, result.receiver_ready,
        result.csid_version, result.ife_version, result.capture.status, result.dma_error,
        (unsigned long long)result.capture.frames_delivered, *retain);
    sess->error = (!*retain && result.board.status == XiguaCameraBoardOk &&
        result.capture.status == XiguaCameraCaptureOk) ? 0 : EIO;
    return sess->error == 0;
}

static bool stream_with_cpas_clocks(void *context, bool *retain)
{
    StreamSession *sess = context;
    const XiguaRearCameraRdiIo receiver = {sess->native, camera_read, camera_write};
    bool active = xigua_rear_camera_cpas_activate(&receiver, camera_delay, retain);
    if (!active)
        return false;
    bool ran = stream_with_cpas_active(sess, retain);
    if (!*retain && !xigua_rear_camera_cpas_finish(&receiver, camera_delay))
        *retain = true;
    return ran && !*retain;
}

static bool stream_with_cpas_ahb(void *context, bool *retain)
{
    StreamSession *sess = context;
    const XiguaRearCameraBoardIo io = {
        sess->native, camera_read, camera_write, camera_delay, camera_rail,
    };
    return xigua_rear_camera_with_cpas_clocks(&io, stream_with_cpas_clocks, sess, retain);
}

static bool stream_with_bandwidth(void *context, bool *retain)
{
    StreamSession *sess = context;
    CameraNative *native = sess->native;
    uint32_t titan = 0, display = 0;
    if (!camera_read(native, TitanGdscr, &titan))
        return false;
    bool requested = false;
    if (!(titan & GdscOn)) {
        if (!(titan & GdscCollapse) || (titan & GdscHwControl) ||
            !camera_read(native, DisplayGdscr, &display) || !(display & GdscOn))
            return false;
        requested = true;
        if (!camera_write(native, TitanGdscr, titan & ~GdscCollapse) ||
            !wait_domain(native, true)) {
            *retain = true;
            return false;
        }
    }
    QcomRpmhIo rpmh = camera_rpmh(native);
    bool vote_submitted = false;
    bool ok = xigua_rear_camera_with_cpas_ahb(&rpmh, native->rsc_id, native->cpas_ahb,
        stream_with_cpas_ahb, sess, retain, &vote_submitted);
    if (requested && !*retain) {
        uint32_t current = 0;
        bool restored = camera_read(native, TitanGdscr, &current) &&
            ((current & GdscCollapse) ||
                camera_write(native, TitanGdscr, current | GdscCollapse)) &&
            wait_domain(native, false);
        if (!restored) {
            *retain = true;
            ok = false;
        }
    }
    return ok && !*retain;
}

static bool stream_with_parents(void *context, bool *retain)
{
    StreamSession *sess = context;
    QcomRpmhIo rpmh = camera_rpmh(sess->native);
    return xigua_rear_camera_with_stream_bandwidth(&rpmh, sess->native->rsc_id,
        sess->native->stream_bcm, stream_with_bandwidth, sess, retain);
}

int xigua27_rear_camera_stream(const XiguaRearCameraStreamRequest *stream, bool *retain)
{
    if (!stream || !stream->on_frame || !stream->stop_requested || !retain ||
        stream->camera_id >= XiguaCameraCount)
        return EINVAL;
    *retain = false;

    /* Wait for the shared APPS SMMU broker (Wi-Fi legacy lease) to settle before
     * powering any camera rails, clocks, or RPMh resources. */
    for (unsigned wait = 0; wait < 450; ++wait) {
        if (stream->stop_requested(stream->context))
            return 0;
        int smmu_rc = xigua_apps_smmu_camera_ready();
        if (smmu_rc == 0)
            break;
        if (smmu_rc != EAGAIN)
            return smmu_rc;
        IOSleep(100);
    }
    if (stream->stop_requested(stream->context))
        return 0;
    if (xigua_apps_smmu_camera_ready() != 0)
        return EAGAIN;

    CameraNative *native = IOMallocData(sizeof(*native));
    if (!native)
        return ENOMEM;
    bzero(native, sizeof(*native));
    native->front_dvdd_apid = -1;
    static const CameraWindow XIGUA_CAM_TABLE_SEC init_windows[CameraWindowCount] = {
        {Camcc, 0x20000, 0},
        {DisplayGdscr & ~0x3fffu, 0x4000, 0},
        {0x0ac14000, 0x4000, 0},  /* CCI0 (0xac15000) + CCI1 (0xac16000) */
        {0x17100000, 0x4000, 0},  /* GIC */
        {AppsRsc, 0x4000, 0},     /* APPS RSC/TCS */
        {0x0f134000, 0x4000, 0},  /* TLMM GPIO 52 (AF) */
        {0x0f164000, 0x8000, 0},  /* TLMM GPIO 101/102/104 (MCLK1/MCLK2/MCLK4) */
        {0x0f16c000, 0x8000, 0},  /* TLMM GPIO 110/111 (CCI0 M0) + 112/113 (CCI0 M1) */
        {0x0f174000, 0x8000, 0},  /* TLMM GPIO 117/118/120 (RST1/RST2/RST4) */
        {0x0f1d0000, 0x4000, 0},  /* TLMM GPIO 208/209 (AON_CCI / CCI1 M1) */
        {0x00124000, 0x4000, 0},  /* GCC HF/SF branches */
        {0x0ace4000, 0xc000, 0},  /* CSIPHY1 (0xace6000) + CSIPHY2 (0xace8000) + CSIPHY4 (0xacec000) */
        {0x0acb4000, 0x4000, 0},  /* CSID0 (0xacb7000) + CSIDTop (0xacb6000) */
        {0x0ac60000, 0x14000, 0}, /* IFE0 (0xac62000) */
        {0x0ac10000, 0x4000, 0},  /* CPAS (0xac13000) */
    };
    memcpy(native->windows, init_windows, sizeof(init_windows));

    int error = ENOMEM;
    for (unsigned i = 0; i < CameraWindowCount; ++i) {
        CameraWindow *w = &native->windows[i];
        /* Stock SM8550 arm64 ioremap uses Device-nGnRE (posted) for CAMCC and CSIPHY. */
        const bool posted = w->physical == Camcc || w->physical == 0x0ace4000;
        const unsigned attrs = posted ? VM_WIMG_POSTED : VM_WIMG_IO;
        w->mapping = ml_io_map_unmappable(w->physical, w->size, attrs);
        if (!w->mapping)
            goto unmap;
    }

    error = ENXIO;
    if (!resolve_resources(native) || !camera_read(native, AppsRsc, &native->rsc_id) ||
        native->rsc_id != 0x30000)
        goto unmap;

    StreamSession sess = {.native = native, .stream = stream, .error = EIO};
    QcomRpmhIo rpmh = camera_rpmh(native);
    bool ok = xigua_rear_camera_with_parent_votes(&rpmh, native->rsc_id,
        native->parents, stream_with_parents, &sess, retain);
    error = (ok && !*retain) ? 0 : (sess.error ? sess.error : EIO);

unmap:
    for (unsigned i = 0; i < CameraWindowCount; ++i) {
        if (native->windows[i].mapping)
            ml_io_unmap(native->windows[i].mapping, native->windows[i].size);
    }
    IOFreeData(native, sizeof(*native));
    return error;
}
