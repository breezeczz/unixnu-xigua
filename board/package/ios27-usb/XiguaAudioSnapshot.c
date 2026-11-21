/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "XiguaAudioSnapshot.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#ifndef XIGUA_AUDIO_SMEM_HOOK
#error "Compile the snapshot and QcomSmem with XIGUA_AUDIO_SMEM_HOOK"
#endif
static struct {
    uint32_t *out, bytes, reads, busy;
    int failed;
    XiguaAudioRead32 read;
    void *context;
} capture;

/* QcomSmem's opt-in read hook. Ordinary stable-buffer users retain the
 * upstream reader; only this private tagged view invokes the MMIO callback. */
uint32_t xigua_audio_smem_read32(const QcomSmem *smem, uint32_t offset) {
    if (smem->base != (volatile uint8_t *)&capture)
        return *(volatile uint32_t *)(smem->base + offset);
    if (capture.failed || (offset & 3) || offset > capture.bytes - 4) {
        capture.failed = 1; return 0;
    }
    uint32_t value = 0;
    capture.reads++;
    if (capture.read(capture.context, offset, &value)) {capture.failed = 1; return 0;}
    capture.out[offset / 4] = value;
    return value;
}

int xigua_audio_snapshot_smem(void *out, uint32_t bytes, XiguaAudioRead32 read,
                              void *context, uint32_t *reads) {
    if (!out || ((uintptr_t)out & 3) || bytes < 0x2000 || (bytes & 0xfff) || !read || !reads) return -1;
    if (__atomic_exchange_n(&capture.busy, 1u, __ATOMIC_ACQ_REL)) return -2;
    capture.out = out; capture.bytes = bytes; capture.reads = 0; capture.failed = 0;
    capture.read = read; capture.context = context;
    for (uint32_t i = 0; i < bytes / 4; ++i) capture.out[i] = 0;
    QcomSmem live = {(volatile uint8_t *)&capture, bytes};
    /* The complete TOC is one shared page; private payload pages are not. */
    for (uint32_t at = bytes - 0x1000; at < bytes && !capture.failed; at += 4)
        (void)xigua_audio_smem_read32(&live, at);
    QcomSmemPartition part;
    const uint16_t ids[] = {443, 429, 478, 479, 480};
    if (!capture.failed && !qcom_smem_partition(&live, 0, 2, &part)) {
        for (unsigned i = 0; i < sizeof ids / sizeof *ids && !capture.failed; ++i) {
            uint32_t offset = 0, size = 0;
            if (qcom_smem_find(&live, &part, ids[i], &offset, &size)) continue;
            uint32_t wanted = i == 0 ? QCOM_SMP2P_ITEM_BYTES : i == 2 ? 16 : 0;
            if (wanted > size) wanted = 0; /* parser reports a truncated item */
            if ((offset & 3) || offset > bytes || wanted > bytes - offset) {capture.failed = 1; break;}
            for (uint32_t at = 0; at < wanted && !capture.failed; at += 4)
                (void)xigua_audio_smem_read32(&live, offset + at);
        }
    }
    *reads = capture.reads;
    const int result = capture.failed ? -1 : 0;
    capture.out = 0; capture.read = 0; capture.context = 0;
    __atomic_store_n(&capture.busy, 0u, __ATOMIC_RELEASE);
    return result;
}
