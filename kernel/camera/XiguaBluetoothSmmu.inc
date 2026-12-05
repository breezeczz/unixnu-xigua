/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Include after XiguaAudioSmmuLease27.inc in the ONE existing broker TU. */
#include "XiguaBluetoothSmmu.h"
namespace {
constexpr unsigned kBluetoothClient = 4;
constexpr unsigned kBluetoothSid = 0x423;
constexpr uint32_t kTcr2Tbi = 0x60;
constexpr uint32_t kSctlrAsidpne = 0x1000;
struct BluetoothSmmuTransaction {
    QcomSmmuLease lease;
    ArmSmmu4KContextImage image;
    uint32_t gr1, cb, tcr2_readback, sctlr_readback;
    unsigned stream, writes;
};
int bluetoothBaseline(unsigned count)
{
    if (!apps_locked(nullptr) || !audioRoutesInstalled || apps_option() != 1 ||
        apps_controller.poisoned || apps_controller.running ||
        apps_controller.required != kWifiLeaseBit || apps_controller.settled != kWifiLeaseBit ||
        apps_controller.count < count) return EBUSY;
    unsigned seen = 0;
    for (unsigned i = 0; i < apps_controller.count; ++i) {
        const QcomSmmuLease &l = apps_controller.leases[i];
        if (l.client == 6 || l.client == 7) continue;
        if (l.client < 1 || l.client > 4 || (seen & (1u << l.client))) return EBUSY;
        seen |= 1u << l.client;
        const unsigned sid = l.client == 1 ? 0x1401 : l.client == 2 ? 0x4a0 : l.client == 3 ? 0x4a2 : kBluetoothSid;
        if (l.sid != sid || l.state != (l.client == 1 ? QcomSmmuLeaseLegacyActive : QcomSmmuLeaseStreamActive)) return EBUSY;
        QcomSmmuLease fresh = {};
        if (qcom_smmu_lease_check(&apps_io, &apps_controller, l.client, l.handle, &fresh)) return EIO;
    }
    return seen == (count == 3 ? 0x0eu : 0x1eu) ? 0 : EBUSY;
}
int bluetoothOwned(const BluetoothSmmuTransaction *t)
{
    if (!t || !apps_locked(nullptr) || apps_controller.running != kBluetoothClient ||
        apps_controller.poisoned || apps_controller.count < 4) return EACCES;
    for (unsigned i = 0; i < apps_controller.count; ++i) {
        const QcomSmmuLease &l = apps_controller.leases[i];
        if (l.client != kBluetoothClient || l.handle != t->lease.handle) continue;
        const uint32_t stride = 1u << apps_controller.snapshot.page_shift;
        return l.sid == kBluetoothSid && l.slot == t->lease.slot && l.bank == t->lease.bank &&
            l.asid == t->lease.asid && l.state == (t->stream ? QcomSmmuLeaseStreamAttaching : QcomSmmuLeaseProgramming) &&
            t->gr1 == stride && t->cb == (apps_controller.snapshot.global_pages + l.bank) * stride ? 0 : EACCES;
    }
    return EACCES;
}
int bluetoothRead32(void *cookie, size_t at, uint32_t *out)
{
    auto *t = static_cast<BluetoothSmmuTransaction *>(cookie);
    if (!out || bluetoothOwned(t) || (at & 3) || at > 0xffffc) return EACCES;
    const bool allowed = at == 0x20 || at == 0x24 || at == 0x28 ||
        at == t->gr1 + 4*t->lease.bank || at == t->gr1 + 0x800 + 4*t->lease.bank ||
        at == t->cb || at == t->cb + 4 || at == t->cb + 0x10 || at == t->cb + 0x30 ||
        at == t->cb + 0x38 || at == t->cb + 0x3c || at == t->cb + 0x58 || at == t->cb + 0x7f4 ||
        (t->stream && (at == 0x800 + 4*t->lease.slot || at == 0xc00 + 4*t->lease.slot));
    return allowed ? apps_read32(nullptr, static_cast<uint32_t>(at), out) : EACCES;
}
int bluetoothRead64(void *cookie, size_t at, uint64_t *out)
{
    auto *t = static_cast<BluetoothSmmuTransaction *>(cookie);
    return out && !bluetoothOwned(t) && (at == t->cb + 0x20 || at == t->cb + 0x28) ?
        apps_read64(nullptr, static_cast<uint32_t>(at), out) : EACCES;
}
int bluetoothWrite32(void *cookie, size_t at, uint32_t value)
{
    auto *t = static_cast<BluetoothSmmuTransaction *>(cookie);
    if (bluetoothOwned(t)) return EACCES;
    const auto &v = t->image;
    const bool allowed = t->stream ?
        ((at == 0x800 + 4*t->lease.slot && value == (0x80000000u | kBluetoothSid)) ||
         (at == 0xc00 + 4*t->lease.slot && (value == (2u << 16) || value == t->lease.bank))) :
        ((at == t->gr1 + 4*t->lease.bank && value == v.cbar) ||
         (at == t->gr1 + 0x800 + 4*t->lease.bank && value == v.cba2r) ||
         (at == t->cb + 0x30 && value == v.tcr) || (at == t->cb + 0x10 && value == v.tcr2) ||
         (at == t->cb + 0x38 && value == v.mair0) || (at == t->cb + 0x3c && value == v.mair1) ||
         (at == t->cb && value == v.sctlr) || (at == t->cb + 0x610 && value == t->lease.asid) ||
         (at == t->cb + 0x7f0 && value == UINT32_MAX));
    if (!allowed) return EACCES;
    const int error = qcom_smmu_lease_mark_write(&apps_io, &apps_controller, kBluetoothClient, t->lease.handle);
    if (error) return error;
    ++t->writes;
    return apps_raw_write32(static_cast<uint32_t>(at), value);
}
int bluetoothWrite64(void *cookie, size_t at, uint64_t value)
{
    auto *t = static_cast<BluetoothSmmuTransaction *>(cookie);
    if (bluetoothOwned(t) || t->stream ||
        !((at == t->cb + 0x20 && value == t->image.ttbr0) ||
          (at == t->cb + 0x28 && value == t->image.ttbr1))) return EACCES;
    const int error = qcom_smmu_lease_mark_write(&apps_io, &apps_controller, kBluetoothClient, t->lease.handle);
    if (error) return error;
    ++t->writes;
    return apps_raw_write64(static_cast<uint32_t>(at), value);
}
int bluetoothBarrier(void *cookie)
{
    return bluetoothOwned(static_cast<BluetoothSmmuTransaction *>(cookie)) ? EACCES : apps_program_barrier();
}
int bluetoothCompare32(BluetoothSmmuTransaction &t, size_t at, uint32_t expected)
{
    uint32_t value = 0;
    const int error = bluetoothRead32(&t, at, &value);
    return error ? error : value == expected ? 0 : EIO;
}
int bluetoothProgram(BluetoothSmmuTransaction &t)
{
    const auto &v = t.image;
    int error = bluetoothCompare32(t, t.cb, t.lease.prior_bank.sctlr);
    uint32_t fsr = 0;
    if (!error) error = bluetoothRead32(&t, t.cb + 0x58, &fsr);
    if (!error && (fsr & QCOM_SMMU_CONTEXT_FAULT_MASK)) error = EIO;
    const uint32_t offsets[] = {t.gr1 + 4*t.lease.bank, t.gr1 + 0x800 + 4*t.lease.bank,
        t.cb + 0x30, t.cb + 0x10, t.cb + 0x38, t.cb + 0x3c};
    const uint32_t values[] = {v.cbar, v.cba2r, v.tcr, v.tcr2, v.mair0, v.mair1};
    for (unsigned i = 0; !error && i < 6; ++i) error = bluetoothWrite32(&t, offsets[i], values[i]);
    if (!error) error = bluetoothWrite64(&t, t.cb + 0x20, v.ttbr0);
    if (!error) error = bluetoothWrite64(&t, t.cb + 0x28, v.ttbr1);
    if (!error) error = bluetoothBarrier(&t);
    for (unsigned i = 0; !error && i < 6; ++i) {
        if (offsets[i] != t.cb + 0x10) {
            error = bluetoothCompare32(t, offsets[i], values[i]);
            continue;
        }
        // AppsSMMU may read TBI0/TBI1 as set after a write of zero.
        error = bluetoothRead32(&t, offsets[i], &t.tcr2_readback);
        if (!error && (t.tcr2_readback & ~(kTcr2Tbi & ~v.tcr2)) != v.tcr2) error = EIO;
    }
    uint64_t lo = 0, hi = 0;
    if (!error) error = bluetoothRead64(&t, t.cb + 0x20, &lo);
    if (!error) error = bluetoothRead64(&t, t.cb + 0x28, &hi);
    if (!error && (lo != v.ttbr0 || hi != v.ttbr1)) error = EIO;
    ArmSmmu4KIo io = {&t, 0x100000, bluetoothRead32, bluetoothRead64, bluetoothWrite32, bluetoothWrite64, bluetoothBarrier};
    ArmSmmu4KProgramResult sync = {};
    if (!error && ArmSmmu4KSyncContextTlb(&io, t.cb, t.lease.asid, 0, 10000, &sync)) error = EIO;
    if (!error) error = bluetoothRead32(&t, t.cb + 0x58, &fsr);
    if (!error && (fsr & QCOM_SMMU_CONTEXT_FAULT_MASK)) error = EIO;
    if (!error) error = bluetoothWrite32(&t, t.cb, v.sctlr);
    if (!error) error = bluetoothBarrier(&t);
    if (!error) error = bluetoothRead32(&t, t.cb, &t.sctlr_readback);
    // ASIDPNE may read clear after a write of one. CFIE and all other bits
    // still have to match the BT image exactly.
    if (!error && (t.sctlr_readback | (kSctlrAsidpne & v.sctlr)) != v.sctlr) error = EIO;
    return error;
}
}
extern "C" int xigua_apps_smmu_bluetooth_attach(const ArmSmmu4KContextConfig *cfg,
    XiguaBluetoothSmmuGuard guard, void *cookie, XiguaBluetoothSmmuResult *out)
{
    if (!out) return EINVAL;
    *out = {};
    if (!cfg || !cfg->lower || !cfg->lower_tables || cfg->upper || cfg->upper_tables ||
        cfg->asid || cfg->coherent_walk || cfg->stall_on_fault || cfg->continue_after_fault ||
        !guard || !cookie || apps_option() != 1) return out->error = EINVAL;
    int error = apps_enter();
    if (error) return out->error = error;
    const char *step = "baseline";
    error = apps_open();
    if (!error) error = bluetoothBaseline(3);
    if (!error) {
        step = "idle";
        error = guard(cookie, cfg, 0);
    }
    uint32_t handle = 0;
    BluetoothSmmuTransaction t = {};
    if (!error) {
        step = "reserve";
        error = qcom_smmu_lease_reserve(&apps_io, &apps_controller, kBluetoothClient, kBluetoothSid, &handle);
    }
    if (!error) {
        step = "bank";
        error = qcom_smmu_lease_isolated_begin(&apps_io, &apps_controller, kBluetoothClient, handle, &t.lease);
    }
    ArmSmmu4KContextConfig actual = *cfg;
    if (!error) {
        out->resource = apps_resource(t.lease);
        actual.id0 = apps_controller.id0;
        actual.id2 = apps_controller.id2;
        actual.asid = t.lease.asid;
        t.gr1 = 1u << apps_controller.snapshot.page_shift;
        t.cb = (apps_controller.snapshot.global_pages + t.lease.bank) * t.gr1;
        if (apps_controller.id0 & (1u << 8)) error = ENOTSUP;
        if (!error && ArmSmmu4KEncodeContext(&actual, &t.image)) error = EINVAL;
        t.image.sctlr &= ~(1u << 6);
        if (!error) {
            step = "bank-idle";
            error = guard(cookie, &actual, 1);
        }
        if (!error) {
            step = "program";
            error = apps_program_map();
            if (!error) error = bluetoothProgram(t);
        }
        // Pin the verified raw values so the generic broker still demands
        // the same exact image on its independent and subsequent reads.
        QcomSmmuLeaseContext expected = {t.image.ttbr0,t.image.ttbr1,t.image.cbar,t.image.cba2r,
            t.sctlr_readback,t.image.tcr,t.tcr2_readback,t.image.mair0,t.image.mair1,t.lease.prior_actlr};
        const int finish = qcom_smmu_lease_isolated_finish(&apps_io, &apps_controller, kBluetoothClient, handle, !error, &expected);
        if (!error) {
            step = "bank-verify";
            error = finish;
        }
    }
    if (!error) {
        step = "route";
        error = qcom_smmu_lease_stream_begin(&apps_io, &apps_controller, kBluetoothClient, handle, 0, &t.lease);
    }
    if (!error) {
        t.stream = 1;
        error = guard(cookie, &actual, 2);
        if (!error) error = bluetoothWrite32(&t, 0xc00 + 4*t.lease.slot, 2u << 16);
        if (!error) error = bluetoothBarrier(&t);
        if (!error) error = bluetoothCompare32(t, 0xc00 + 4*t.lease.slot, 2u << 16);
        if (!error) error = bluetoothWrite32(&t, 0x800 + 4*t.lease.slot, 0x80000000u | kBluetoothSid);
        if (!error) error = bluetoothBarrier(&t);
        if (!error) error = bluetoothCompare32(t, 0x800 + 4*t.lease.slot, 0x80000000u | kBluetoothSid);
        if (!error) error = bluetoothWrite32(&t, 0xc00 + 4*t.lease.slot, t.lease.bank);
        if (!error) error = bluetoothBarrier(&t);
        if (!error) error = bluetoothCompare32(t, 0xc00 + 4*t.lease.slot, t.lease.bank);
        const int finish = qcom_smmu_lease_stream_finish(&apps_io, &apps_controller, kBluetoothClient, handle, !error, 0);
        if (!error) error = finish;
    }
    if (!error) {
        step = "final-verify";
        error = bluetoothBaseline(4);
    }
    if (error && handle) apps_controller.poisoned = 1;
    out->mutation_attempted = !!t.writes;
    out->attached = !error;
    out->poisoned = apps_controller.poisoned;
    out->error = error;
    apps_leave();
    if (error) printf("XIGUA27 BT: SMMU attach failed step=%s error=%d writes=%u poisoned=%u\n",
        step, error, t.writes, out->poisoned);
    return error;
}
extern "C" int xigua_apps_smmu_bluetooth_check(uint32_t handle, XiguaAppsSmmuResource *out)
{
    if (!out || !handle) return EINVAL;
    *out = {};
    if (apps_option() != 1) return EACCES;
    int error = apps_enter();
    if (error) return error;
    error = apps_open();
    if (!error) error = bluetoothBaseline(4);
    QcomSmmuLease lease = {};
    if (!error) error = qcom_smmu_lease_check(&apps_io, &apps_controller, kBluetoothClient, handle, &lease);
    if (!error && (lease.sid != kBluetoothSid || lease.state != QcomSmmuLeaseStreamActive)) error = EIO;
    if (!error) *out = apps_resource(lease);
    apps_leave();
    return error;
}

extern "C" int xigua_apps_smmu_bluetooth_ready(void)
{
    if (apps_option() != 1) return EACCES;
    int error = apps_enter();
    if (error) return error;
    error = apps_open();
    if (!error) {
        unsigned want = 3;
        for (unsigned i = 0; i < apps_controller.count; ++i)
            if (apps_controller.leases[i].client == kBluetoothClient) want = 4;
        error = bluetoothBaseline(want);
    }
    apps_leave();
    return error;
}
