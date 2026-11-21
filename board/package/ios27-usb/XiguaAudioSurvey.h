/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XIGUA_AUDIO_SURVEY_H
#define XIGUA_AUDIO_SURVEY_H
#include <stdint.h>
#include "QcomRpmh.h"
#ifdef __cplusplus
extern "C" {
#endif
enum {XiguaAudioItems = 5};
typedef struct {
    int32_t partition_status, global_status, smp2p_status, slave_index;
    int32_t item_status[XiguaAudioItems], rail_status[2];
    uint32_t item_offset[XiguaAudioItems], item_size[XiguaAudioItems];
    uint32_t slave_bits, glink_cursors[4], glink_valid;
    QcomRpmhResource rails[2];
    char crash_reason[80];
} XiguaAudioSurvey;

/* Operates on stable, aligned host-memory copies, never on live MMIO. */
int xigua_audio_survey(const void *smem, uint32_t smem_bytes,
                       const uint8_t *cmd_db, uint32_t cmd_db_bytes, XiguaAudioSurvey *out);
#ifdef __cplusplus
}
#endif
#endif
