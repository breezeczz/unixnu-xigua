/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraResources.h"

enum {
    ActiveTcs = 3, CameraTcs = 2, PollLimit = 500,
    ModeMask = 7, EnableMask = 1, VoltageMask = 0x1fff,
    HighPowerMode = 7, StockProxyLevel = 0x180,
};

static bool camres_read(const QcomRpmhIo *io, uint32_t drv_id, uint32_t address,
    uint32_t *value, bool *retain_power)
{
    QcomRpmhResult result;
    int error = qcom_rpmh_resource_read(io, drv_id, ActiveTcs, CameraTcs, address, PollLimit, &result);
    if (result.pending || (result.submitted && !result.restored))
        *retain_power = true;
    if (error || !result.completed || !result.restored)
        return false;
    *value = result.response[0];
    return true;
}

static bool camres_write(const QcomRpmhIo *io, uint32_t drv_id, const uint32_t *addresses,
    const uint32_t *values, unsigned count, QcomRpmhResult *result)
{
    return qcom_rpmh_transaction(io, drv_id, ActiveTcs, CameraTcs, addresses, values,
        count, PollLimit, result) == 0 && result->completed && result->restored;
}

bool xigua_rear_camera_phy_supply(const QcomRpmhIo *io, uint32_t drv_id, uint32_t address,
    unsigned millivolts, unsigned maximum, XiguaRearCameraVrmLease *lease, bool enable)
{
    if (!io || !lease || lease->active == enable || !millivolts || millivolts > maximum ||
        maximum > VoltageMask || (address & 3) || ((address >> 16) & 15u) != 4)
        return false;

    const uint32_t voltage = address, gate = address + 4, mode = address + 8;
    QcomRpmhResult result;
    bool uncertain = false;
    if (enable) {
        if (!camres_read(io, drv_id, mode, &lease->mode, &uncertain) ||
            !camres_read(io, drv_id, voltage, &lease->voltage, &uncertain) ||
            !camres_read(io, drv_id, gate, &lease->enable, &uncertain))
            return false;
        lease->mode &= ModeMask;
        lease->voltage &= VoltageMask;
        lease->enable &= EnableMask;
        if (lease->enable && lease->voltage > maximum)
            return false;
        unsigned target = lease->enable && lease->voltage > millivolts ? lease->voltage : millivolts;
        const uint32_t addresses[] = {mode, voltage, gate};
        const uint32_t values[] = {HighPowerMode, target, 1};
        lease->active = true;
        return camres_write(io, drv_id, addresses, values, 3, &result);
    }

    /* If it was off before capture, remove enable before lowering voltage. */
    const uint32_t addresses[] = {gate, voltage, mode};
    const uint32_t values[] = {lease->enable, lease->voltage, lease->mode};
    if (!camres_write(io, drv_id, addresses, values, 3, &result))
        return false;
    static const uint32_t masks[] = {EnableMask, VoltageMask, ModeMask};
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t observed;
        if (!camres_read(io, drv_id, addresses[i], &observed, &uncertain) ||
            (observed & masks[i]) != values[i])
            return false;
    }
    lease->active = false;
    return true;
}

bool xigua_rear_camera_with_parent_votes(const QcomRpmhIo *io, uint32_t drv_id,
    const QcomRpmhResource resources[XiguaCameraParentCount],
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power)
{
    if (!retain_power)
        return false;
    *retain_power = false;
    if (!io || !resources || !operation)
        return false;

    uint32_t addresses[XiguaCameraParentCount], previous[XiguaCameraParentCount],
        targets[XiguaCameraParentCount];
    unsigned count = 0;
    for (unsigned i = 0; i < XiguaCameraParentCount; ++i) {
        const QcomRpmhResource *resource = &resources[i];
        uint32_t target, current;
        if (((resource->address >> 16) & 15u) != 3 || (resource->address & 3u) ||
            !resource->level_count || resource->level_count > QCOM_RPMH_MAX_LEVELS ||
            qcom_rpmh_level_index(resource, StockProxyLevel, &target) != QcomRpmhOk ||
            resource->levels[target] != StockProxyLevel ||
            !camres_read(io, drv_id, resource->address, &current, retain_power) ||
            current >= resource->level_count)
            return false;
        if (resource->levels[current] >= StockProxyLevel)
            continue;
        addresses[count] = resource->address;
        previous[count] = current;
        targets[count++] = target;
    }
    if (!count)
        return operation(context, retain_power);

    QcomRpmhResult result;
    bool ready = camres_write(io, drv_id, addresses, targets, count, &result);
    if (result.pending || (result.submitted && !result.restored)) {
        *retain_power = true;
        return false;
    }
    if (!result.submitted)
        return false;
    bool ran = ready && operation(context, retain_power);
    if (*retain_power)
        return false;
    /* Reverse acquisition order so the parent MMCX vote is restored last.
     * Never collapse a shared Display+Media parent rail (mmcx/mx/mxc) back to 0
     * when APPS RSC previously had no vote (UEFI boot proxy), or the active DPU
     * display scanout loses MMCX power and blanks permanently. */
    for (unsigned i = count; i; --i) {
        unsigned index = i - 1;
        if (previous[index] == 0)
            continue;
        uint32_t observed;
        if (!camres_write(io, drv_id, &addresses[index], &previous[index], 1, &result) ||
            !camres_read(io, drv_id, addresses[index], &observed, retain_power) || observed != previous[index]) {
            *retain_power = true;
            return false;
        }
    }
    return ran;
}
