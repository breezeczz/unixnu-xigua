/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraBandwidth.h"

#ifdef XIGUA_CAM_VERBOSE_LOG
#include <kern/misc_protos.h>
#define VOTE_LOG(...) printf(__VA_ARGS__)
#else
#define VOTE_LOG(...) do {} while (0)
#endif

enum { ActiveTcs = 3, CameraTcs = 2, PollLimit = 500, BcmPayload = 0x0fffffff };

static bool read_vote(const QcomRpmhIo *io, uint32_t drv_id, uint32_t address,
    uint32_t *vote, bool *retain_power)
{
    QcomRpmhResult result;
    int error = qcom_rpmh_resource_read(io, drv_id, ActiveTcs, CameraTcs, address, PollLimit, &result);
    VOTE_LOG("X27CAM BCM read addr=%08x rc=%d submitted=%u done=%u restored=%u status=%08x response=%08x\n",
        address, error, result.submitted, result.completed, result.restored,
        result.command_status[0], result.response[0]);
    if (result.pending || (result.submitted && !result.restored))
        *retain_power = true;
    if (error || !result.completed || !result.restored)
        return false;
    *vote = result.response[0];
    return true;
}

typedef bool (*VotePlanner)(const QcomBcmResource *, const uint32_t *, XiguaRearCameraStreamVotes *);

static bool with_votes(const QcomRpmhIo *io, uint32_t drv_id,
    const QcomBcmResource *resources, unsigned resource_count, VotePlanner plan_votes,
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power, bool *vote_submitted)
{
    if (vote_submitted)
        *vote_submitted = false;
    if (!retain_power)
        return false;
    *retain_power = false;
    if (!io || !resources || !operation)
        return false;

    uint32_t existing[XiguaCameraBcmCount] = {0};
    XiguaRearCameraStreamVotes plan;
    /* Validate the command DB addresses and VCD grouping before any read. */
    if (!plan_votes(resources, existing, &plan)) {
        VOTE_LOG("X27CAM BCM topology rejected count=%u\n", resource_count);
        return false;
    }
    for (unsigned i = 0; i < resource_count; ++i)
        if (!read_vote(io, drv_id, resources[i].address, &existing[i], retain_power))
            return false;
    if (!plan_votes(resources, existing, &plan)) {
        VOTE_LOG("X27CAM BCM previous votes rejected count=%u\n", resource_count);
        return false;
    }

    unsigned start = 0, applied = 0;
    bool ready = true;
    while (applied < plan.batches) {
        unsigned count = plan.batch_size[applied];
        QcomRpmhResult result;
        int error = qcom_rpmh_transaction(io, drv_id, ActiveTcs, CameraTcs,
            plan.addresses + start, plan.acquire + start, count, PollLimit, &result);
        if (vote_submitted && result.submitted)
            *vote_submitted = true;
        VOTE_LOG("X27CAM BCM write count=%u rc=%d submitted=%u done=%u restored=%u\n",
            count, error, result.submitted, result.completed, result.restored);
        if (result.pending || (result.submitted && !result.restored)) {
            *retain_power = true;
            return false;
        }
        if (result.submitted) {
            start += count;
            ++applied;
        }
        if (error || !result.submitted || !result.completed || !result.restored) {
            ready = false;
            break;
        }
    }

    bool ran = ready && operation(context, retain_power);
    if (*retain_power)
        return false;
    while (applied) {
        unsigned count = plan.batch_size[--applied];
        start -= count;
        uint32_t target_rel[XiguaCameraBcmCount];
        bool unchanged = true;
        for (unsigned i = 0; i < count; ++i) {
            uint32_t idx = start + i;
            uint32_t rel = plan.release[idx];
            if ((rel & BcmPayload) != (plan.acquire[idx] & BcmPayload)) {
                uint32_t live = 0;
                if (read_vote(io, drv_id, plan.addresses[idx], &live, retain_power) &&
                    (live & BcmPayload) != (plan.acquire[idx] & BcmPayload)) {
                    /* Another subsystem (e.g. GPU-DCVS / DPU) updated this shared BCM while
                     * camera was active; preserve its live vote rather than stepping it down. */
                    rel = (rel & ~BcmPayload) | (live & BcmPayload);
                }
            }
            target_rel[i] = rel;
            if ((rel & BcmPayload) != (plan.acquire[idx] & BcmPayload))
                unchanged = false;
        }
        if (unchanged)
            continue;
        QcomRpmhResult result;
        if (qcom_rpmh_transaction(io, drv_id, ActiveTcs, CameraTcs,
            plan.addresses + start, target_rel, count, PollLimit, &result) ||
            !result.completed || !result.restored) {
            *retain_power = true;
            return false;
        }
        for (unsigned i = 0; i < count; ++i) {
            uint32_t idx = start + i;
            if ((target_rel[i] & BcmPayload) == (plan.acquire[idx] & BcmPayload))
                continue;
            uint32_t observed;
            if (!read_vote(io, drv_id, plan.addresses[idx], &observed, retain_power) ||
                (observed & BcmPayload) != (target_rel[i] & BcmPayload)) {
                *retain_power = true;
                return false;
            }
        }
    }
    return ran;
}

bool xigua_rear_camera_with_stream_bandwidth(const QcomRpmhIo *io, uint32_t drv_id,
    const QcomBcmResource resources[XiguaCameraBcmCount],
    XiguaRearCameraClockOperation operation, void *context, bool *retain_power)
{
    return with_votes(io, drv_id, resources, XiguaCameraBcmCount, xigua_rear_camera_stream_votes,
        operation, context, retain_power, NULL);
}

bool xigua_rear_camera_with_cpas_ahb(const QcomRpmhIo *io, uint32_t drv_id,
    const QcomBcmResource resources[2], XiguaRearCameraClockOperation operation,
    void *context, bool *retain_power, bool *vote_submitted)
{
    return with_votes(io, drv_id, resources, 2, xigua_rear_camera_ahb_votes,
        operation, context, retain_power, vote_submitted);
}
