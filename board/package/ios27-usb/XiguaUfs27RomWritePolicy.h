/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include "XiguaUfs27RomPolicy.h"

/* Native29 already qualified FUA for commands up to 128 KiB. Keep that
 * command size and do not enable the large-write flush emulation path. */
#define X27_ROM_MAX_WRITE_BLOCKS 32u

struct x27_rom_write_receipt {
    uint64_t relative;
    uint32_t count;
    bool pending;
};

static inline bool
x27_rom_write_cdb(const struct x27_rom_layout *layout, uint64_t partition_first,
                  uint64_t lun_blocks, bool data_authorized, bool qualification,
                  const struct x27_rom_write_receipt *receipt, uint8_t lun,
                  const uint8_t *cdb, unsigned length, unsigned direction, uint32_t bytes)
{
    if (!receipt || !receipt->pending || !cdb || lun || length != 10 || direction != 1 ||
        cdb[0] != 0x2a || cdb[1] != 8 || cdb[6] || cdb[9] ||
        !receipt->count || receipt->count > X27_ROM_MAX_WRITE_BLOCKS ||
        (((uint32_t)cdb[7] << 8) | cdb[8]) != receipt->count) return false;
    const uint64_t wire = ((uint32_t)cdb[2] << 24) | ((uint32_t)cdb[3] << 16) |
                          ((uint32_t)cdb[4] << 8) | cdb[5];
    uint64_t absolute;
    return x27_rom_write_allowed(layout, data_authorized, qualification, receipt->relative,
                                 receipt->count, bytes) &&
           x27_rom_translate(partition_first, lun_blocks, receipt->relative, receipt->count,
                             bytes, &absolute) && wire == absolute;
}
