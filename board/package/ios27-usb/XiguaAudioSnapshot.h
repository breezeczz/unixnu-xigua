/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XIGUA_AUDIO_SNAPSHOT_H
#define XIGUA_AUDIO_SNAPSHOT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef int (*XiguaAudioRead32)(void *context, uint32_t offset, uint32_t *value);
/* Snapshot only the table and metadata walked by the upstream SMEM decoder,
 * plus SMP2P inbound and GLINK descriptor payloads. No FIFO contents or other
 * host's partition is sampled. One board worker owns this temporary context. */
int xigua_audio_snapshot_smem(void *out, uint32_t bytes, XiguaAudioRead32 read,
                              void *context, uint32_t *reads);
#ifdef __cplusplus
}
#endif
#endif
