/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef XIGUA_MEDIA_VOTES_H
#define XIGUA_MEDIA_VOTES_H
#include "XiguaRearCameraBandwidth.h"
#ifdef __cplusplus
extern "C" {
#endif
enum { XiguaMediaArc, XiguaMediaBcmNumeric, XiguaMediaBcmMask };
typedef bool (*XiguaMediaVotePlanner)(const void *, const uint32_t *,
    XiguaRearCameraStreamVotes *);
/* One TCS2 command owner, with overlapping Camera/Iris resource lifetimes.
 * A later user may overvote until its own CLOSE; no user can lower another
 * live user's floor. The first baseline is restored by the final user. */
bool xigua_media_votes_with(const QcomRpmhIo *, uint32_t drv,
    const uint32_t *addresses, const uint8_t *kinds, unsigned count,
    XiguaMediaVotePlanner, const void *planner_context,
    XiguaRearCameraClockOperation, void *operation_context,
    bool *retain, bool *submitted);
int xigua_media_tcs_read(const QcomRpmhIo *, uint32_t, unsigned, unsigned,
    uint32_t, unsigned, QcomRpmhResult *);
int xigua_media_tcs_write(const QcomRpmhIo *, uint32_t, unsigned, unsigned,
    const uint32_t *, const uint32_t *, unsigned, unsigned, QcomRpmhResult *);
#ifdef __cplusplus
}
#endif
#endif
