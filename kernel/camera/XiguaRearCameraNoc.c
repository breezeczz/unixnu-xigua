/* SPDX-License-Identifier: BSD-2-Clause */
#include "XiguaRearCameraNoc.h"
#include "XiguaRearCameraRdi.h"

/*
 * OnePlus Kalama interconnect path MASTER_CAMNOC_HF -> SLAVE_MNOC_HF_MEM_NOC.
 * The sink belongs to MM0 and has two 32-byte channels. The source belongs
 * to MM1 with enable_mask=1. The GDSC requests average and peak of 1 kB/s.
 */
#ifndef XIGUA27_MODEM_RUNTIME
static uint32_t divide_vote(uint32_t numerator, uint32_t denominator)
{
    uint32_t value = numerator / denominator;
    return value ? value : 1;
}
#endif

static bool camnoc_valid(const QcomBcmResource *resource)
{
    return resource && resource->address && !(resource->address & 3) &&
        ((resource->address >> 16) & 15u) == 5 && resource->unit_khz;
}

enum {
    VoteMask = 0x3fff,
    AverageShift = 14,
    VoteFields = VoteMask | (VoteMask << AverageShift),
    ValidVote = 1u << 29,
    CommitVote = 1u << 30,
};

#ifndef XIGUA27_MODEM_RUNTIME
bool xigua_rear_camera_noc_plan(const QcomBcmResource *mm0,
    const QcomBcmResource *mm1, XiguaRearCameraNocPlan *plan)
{
    if (!plan)
        return false;
    *plan = (XiguaRearCameraNocPlan){0};
    if (!camnoc_valid(mm0) || !camnoc_valid(mm1) || !mm0->width || mm0->address == mm1->address)
        return false;

    /* The OEM BCM default vote scale converts kB/s to bytes/s. */
    uint32_t average = divide_vote(divide_vote(mm0->width, 64) * 1000, mm0->unit_khz);
    uint32_t peak = divide_vote(divide_vote(mm0->width, 32) * 1000, mm0->unit_khz);
    if (average > VoteMask)
        average = VoteMask;
    if (peak > VoteMask)
        peak = VoteMask;
    uint32_t mm0_vote = ValidVote | (average << AverageShift) | peak;
    uint32_t mm1_vote = ValidVote | 1u;

    /* Sort by VCD and commit only on the final command of a VCD. */
    if (mm0->vcd <= mm1->vcd) {
        plan->addresses[0] = mm0->address;
        plan->addresses[1] = mm1->address;
        plan->commands[0] = mm0_vote | (mm0->vcd != mm1->vcd ? CommitVote : 0);
        plan->commands[1] = mm1_vote | CommitVote;
    } else {
        plan->addresses[0] = mm1->address;
        plan->addresses[1] = mm0->address;
        plan->commands[0] = mm1_vote | CommitVote;
        plan->commands[1] = mm0_vote | CommitVote;
    }
    return true;
}
#endif

static uint32_t bandwidth_vote(const QcomBcmResource *resource, uint32_t kbps, unsigned width)
{
    uint64_t scaled = (uint64_t)kbps * resource->width / width;
    uint64_t vote = (scaled ? scaled : 1) * 1000 / resource->unit_khz;
    if (vote > VoteMask)
        return VoteMask;
    return vote ? (uint32_t)vote : 1;
}

/* The HLOS MM1, SH1 and ACV BCMs use enable masks. The numeric
 * BCMs use the destination node's width and channel count. */
static const uint8_t stream_enable_masks[XiguaCameraBcmCount] = {0, 1, 0, 1, 0, 8};

static uint32_t stream_payload(const QcomBcmResource *resource, uint32_t previous, unsigned id)
{
    /* HLOS cam_hf_0 runs over MMSS, GEM and MC to EBI. Numeric votes come
     * from their destination nodes. The other BCMs have enable-only votes. */
    static const uint8_t channel_widths[] = {32, 0, 16, 0, 4, 0};
    static const uint8_t channel_counts[] = {2, 0, 4, 0, 4, 0};
    if (stream_enable_masks[id])
        return previous | stream_enable_masks[id];

    const uint32_t average_kbps = (XiguaRearCameraRaw10Bytes * 30u + 999u) / 1000u;
    const uint32_t peak_kbps = 3000000; /* CPAS minimum CAMNOC peak from the live FDT. */
    const unsigned width = channel_widths[id];
    uint32_t prev_avg = previous >> AverageShift;
    uint32_t cam_avg = bandwidth_vote(resource, average_kbps, width * channel_counts[id]);
    uint32_t average = prev_avg > cam_avg ? prev_avg : cam_avg;
    uint32_t peak = bandwidth_vote(resource, peak_kbps, width);
    if (average > VoteMask)
        average = VoteMask;
    if (peak < (previous & VoteMask))
        peak = previous & VoteMask;
    return (average << AverageShift) | peak;
}

static bool noc_votes(const QcomBcmResource *resources, const uint32_t *existing,
    unsigned count, bool stream, XiguaRearCameraStreamVotes *plan)
{
    if (!plan)
        return false;
    *plan = (XiguaRearCameraStreamVotes){0};
    if (!resources || !existing)
        return false;

    unsigned order[XiguaCameraBcmCount];
    for (unsigned i = 0; i < count; ++i) {
        if (!camnoc_valid(&resources[i]) || (stream && !stream_enable_masks[i] && !resources[i].width) ||
            (existing[i] & ~(VoteFields | ValidVote | CommitVote)))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (resources[i].address == resources[j].address)
                return false;
        unsigned j = i;
        while (j && resources[order[j - 1]].vcd > resources[i].vcd) {
            order[j] = order[j - 1];
            --j;
        }
        order[j] = i;
    }

    XiguaRearCameraStreamVotes votes = {0};
    unsigned batch = 0;
    for (unsigned start = 0; start < count;) {
        unsigned end = start + 1;
        while (end < count && resources[order[start]].vcd == resources[order[end]].vcd)
            ++end;
        const unsigned group = end - start;
        if (group > 4)
            return false;
        if (votes.batch_size[batch] + group > 4)
            ++batch;
        votes.batch_size[batch] += group;
        for (unsigned j = start; j < end; ++j) {
            unsigned id = order[j];
            uint32_t previous = existing[id] & VoteFields;
            uint32_t commit = j + 1 == end ? CommitVote : 0;
            votes.addresses[j] = resources[id].address;
            uint32_t payload = stream ? stream_payload(&resources[id], previous, id) : previous | 1u;
            votes.acquire[j] = payload | ValidVote | commit;
            /* Never drop shared Display+Media NOC BCMs (MM0/SH0/MC0/etc.) to 0
             * when APPS RSC previously had no vote (UEFI boot proxy), so DPU
             * scanout keeps its MMNOC/DDR bandwidth across camera open/close. */
            votes.release[j] = previous ? (previous | ValidVote | commit) : votes.acquire[j];
        }
        start = end;
    }
    votes.batches = batch + 1;
    *plan = votes;
    return true;
}

bool xigua_rear_camera_stream_votes(const QcomBcmResource resources[XiguaCameraBcmCount],
    const uint32_t existing[XiguaCameraBcmCount], XiguaRearCameraStreamVotes *plan)
{
    return noc_votes(resources, existing, XiguaCameraBcmCount, true, plan);
}

bool xigua_rear_camera_ahb_votes(const QcomBcmResource resources[2],
    const uint32_t existing[2], XiguaRearCameraStreamVotes *plan)
{
    return noc_votes(resources, existing, 2, false, plan);
}
