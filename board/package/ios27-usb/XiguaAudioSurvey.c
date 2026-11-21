/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "XiguaAudioSurvey.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"

static const uint16_t items[XiguaAudioItems] = {443, 429, 478, 479, 480};

int xigua_audio_survey(const void *smem, uint32_t smem_bytes,
                       const uint8_t *cmd_db, uint32_t cmd_db_bytes, XiguaAudioSurvey *out)
{
    if (!out || !smem || ((uintptr_t)smem & 3) || !cmd_db) return -1;
    *out = (XiguaAudioSurvey){0};
    out->smp2p_status = QcomSmemMissing;
    out->slave_index = -1;
    QcomSmem view = {(volatile uint8_t *)smem, smem_bytes};
    QcomSmemPartition part = {0}, global = {0};
    out->partition_status = qcom_smem_partition(&view, 0, 2, &part);
    for (unsigned i = 0; i < XiguaAudioItems; ++i) {
        out->item_status[i] = out->partition_status ? out->partition_status :
            qcom_smem_find(&view, &part, items[i], &out->item_offset[i], &out->item_size[i]);
        if (!out->item_status[i] && ((out->item_offset[i] & 3) ||
            out->item_offset[i] > smem_bytes || out->item_size[i] > smem_bytes - out->item_offset[i]))
            out->item_status[i] = QcomSmemCorrupt;
    }
    if (!out->item_status[0]) {
        out->smp2p_status = QcomSmemCorrupt;
        if (out->item_size[0] >= QCOM_SMP2P_ITEM_BYTES) {
            QcomSmp2p p2p = {0};
            p2p.in = (volatile uint32_t *)((const uint8_t *)smem + out->item_offset[0]);
            p2p.local_pid = 0; p2p.remote_pid = 2;
            out->smp2p_status = qcom_smp2p_check_in(p2p.in, 0, 2);
            if (!out->smp2p_status) {
                out->slave_index = qcom_smp2p_find_in(&p2p, "slave-kernel");
                if (out->slave_index >= 0)
                    out->slave_bits = qcom_smp2p_in_value(&p2p, out->slave_index);
            }
        }
    }
    if (!out->item_status[2] && out->item_size[2] >= 16) {
        out->glink_valid = !out->item_status[3] && !out->item_status[4];
        const uint32_t *words = (const uint32_t *)((const uint8_t *)smem + out->item_offset[2]);
        for (unsigned i = 0; i < 4; ++i) {
            out->glink_cursors[i] = words[i];
            if ((words[i] & 7) || words[i] >= out->item_size[3 + i / 2]) out->glink_valid = 0;
        }
    }
    out->global_status = qcom_smem_partition(&view, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global);
    uint32_t offset = 0, size = 0;
    if (!out->global_status && !qcom_smem_find(&view, &global, 423, &offset, &size) &&
        offset <= smem_bytes && size <= smem_bytes - offset) {
        const uint8_t *reason = (const uint8_t *)smem + offset;
        for (unsigned i = 0; i < size && i < sizeof(out->crash_reason) - 1 && reason[i]; ++i)
            out->crash_reason[i] = reason[i] >= 32 && reason[i] < 127 ? (char)reason[i] : '.';
    }
    out->rail_status[0] = qcom_cmd_db_find(cmd_db, cmd_db_bytes, "lcx.lvl", &out->rails[0]);
    out->rail_status[1] = qcom_cmd_db_find(cmd_db, cmd_db_bytes, "lmx.lvl", &out->rails[1]);
    return 0;
}
