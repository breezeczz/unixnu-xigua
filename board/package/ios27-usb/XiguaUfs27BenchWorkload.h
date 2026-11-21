/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>

#define X27_UB_OFFSET (UINT64_C(16) << 20)
#define X27_UB_WINDOW (UINT64_C(4) << 30)
#define X27_UB_SEED UINT64_C(0x12345678)
#define X27_UB_FINGERPRINT UINT64_C(14695981039346656037)

static inline uint64_t x27_ub_position(uint64_t *seed, unsigned block, unsigned index,
                                      unsigned workers, unsigned worker, int random)
{
    *seed = *seed * UINT64_C(6364136223846793005) + 1;
    const uint64_t position = random ? (*seed >> 32) : (uint64_t)index * workers + worker;
    return X27_UB_OFFSET + (position % (X27_UB_WINDOW / block)) * block;
}

static inline uint64_t x27_ub_fingerprint(uint64_t hash, uint64_t offset,
                                        const unsigned char *buffer, unsigned bytes)
{
    hash = (hash ^ offset) * UINT64_C(1099511628211);
    for (unsigned i = 0; i < 8; ++i) {
        hash = (hash ^ buffer[i]) * UINT64_C(1099511628211);
        hash = (hash ^ buffer[bytes - 8 + i]) * UINT64_C(1099511628211);
    }
    return hash;
}
