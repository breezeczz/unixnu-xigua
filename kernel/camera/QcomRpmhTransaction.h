/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_RPMH_TRANSACTION_H
#define QCOM_RPMH_TRANSACTION_H
#include "QcomRpmh.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    uint32_t (*read)(void *, uint32_t);
    void (*write)(void *, uint32_t, uint32_t);
    void (*delay_us)(void *, uint32_t);
    void *context;
    uint32_t bytes;
} QcomRpmhIo;
typedef struct {
    uint32_t submitted, completed, restored, pending, writes, polls;
    uint32_t irq_before, irq_after, irq_enable_before, status_after;
    uint32_t command_status[4], response[4];
} QcomRpmhResult;
enum {QcomRpmhTxArgument=-10, QcomRpmhTxVersion=-11, QcomRpmhTxBusy=-12,
      QcomRpmhTxReadback=-13, QcomRpmhTxTimeout=-14, QcomRpmhTxResponse=-15};
/* MMIO offsets are relative to the DRV's TCS block. Caller owns and serializes
 * the selected ACTIVE TCS and validates resource addresses/data and mapping.
 * Only version3, non-hardware-channel layout is supported. max_polls is bounded
 * to20000 with50us delays. Completed requests restore the selected TCS setup
 * and its IRQ-enable bit, preserving other channels. A pending/uncertain
 * request is never cleared or reused: retain its context until platform reset.
 * Completion acknowledges the request, not a measured peripheral voltage. */
int qcom_rpmh_transaction(const QcomRpmhIo *io, uint32_t drv_id,
                          unsigned active_tcs_count, unsigned tcs,
                          const uint32_t *addresses, const uint32_t *values,
                          unsigned count, unsigned max_polls, QcomRpmhResult *result);
/* Read a single active vote through the same owned TCS. On success the
 * resource value is response[0]. A missing reply retains the TCS. */
int qcom_rpmh_resource_read(const QcomRpmhIo *io, uint32_t drv_id,
                          unsigned active_tcs_count, unsigned tcs, uint32_t address,
                          unsigned max_polls, QcomRpmhResult *result);
#ifdef __cplusplus
}
#endif
#endif
