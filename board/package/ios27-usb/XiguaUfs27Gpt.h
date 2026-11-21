// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only GPT selection derived from Native29/ShengUfs RootLayout.h.
// Validate CRCs, complete entry bounds and exact canonical name; no fixed old
// partition size or HFS/write authorization is inherited by this observer.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "XiguaUfs27.h"
struct xigua27_ufs_partition { uint64_t first_lba, last_lba; };

static uint32_t xigua27GptLe32(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
static uint64_t xigua27GptLe64(const uint8_t *p) {
    return uint64_t(xigua27GptLe32(p)) | uint64_t(xigua27GptLe32(p + 4)) << 32;
}
static uint32_t xigua27GptCrc32(const uint8_t *p, size_t bytes, bool header = false) {
    uint32_t crc = 0xffffffffU;
    for (size_t i = 0; i < bytes; ++i) {
        crc ^= header && i >= 16 && i < 20 ? 0 : p[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
    }
    return ~crc;
}
static bool xigua27GptUsed(const uint8_t *p) {
    uint8_t used = 0;
    for (unsigned i = 0; i < 16; ++i) used |= p[i];
    return used != 0;
}

template<class Read>
static const char *xigua27UfsSelectUnixnu(uint64_t capacity, Read read4k,
                                      uint8_t *scratch, size_t scratch_bytes,
                                      xigua27_ufs_partition *out) {
    if (!out) return "GPT output missing";
    memset(out, 0, sizeof(*out));
    if (!scratch || scratch_bytes < 4 * 4096 || capacity < 8 ||
        capacity > UINT64_C(0x100000000)) return "GPT capacity/scratch unsupported";
    if (read4k(1, 1, scratch)) return "GPT header read";
    if (xigua27GptLe32(scratch) != 0x20494645 || xigua27GptLe32(scratch + 4) != 0x54524150 ||
        xigua27GptLe32(scratch + 8) != 0x10000 || xigua27GptLe32(scratch + 20) ||
        xigua27GptLe64(scratch + 24) != 1) return "GPT header/revision";
    uint32_t header_bytes = xigua27GptLe32(scratch + 12);
    if (header_bytes < 92 || header_bytes > 4096 ||
        xigua27GptCrc32(scratch, header_bytes, true) != xigua27GptLe32(scratch + 16))
        return "GPT header CRC";
    const uint64_t backup = xigua27GptLe64(scratch + 32);
    const uint64_t first = xigua27GptLe64(scratch + 40), last = xigua27GptLe64(scratch + 48);
    const uint64_t entries_lba = xigua27GptLe64(scratch + 72);
    const uint32_t count = xigua27GptLe32(scratch + 80), entry_bytes = xigua27GptLe32(scratch + 84);
    const uint32_t array_crc = xigua27GptLe32(scratch + 88);
    if (entries_lba < 2 || entries_lba > 64 || !count || count > 128 || entry_bytes != 128)
        return "GPT entry geometry";
    const uint32_t blocks = (count * 128 + 4095) / 4096;
    if (backup != capacity - 1 || first < entries_lba + blocks || last < first ||
        last >= backup || backup - last <= blocks) return "GPT usable/capacity bounds";
    xigua27_ufs_partition result = {};
    if (read4k(entries_lba, blocks, scratch)) return "GPT entries read";
    if (xigua27GptCrc32(scratch, count * 128) != array_crc) return "GPT entries CRC";
    static const char wanted[] = "unixnu";
    bool found = false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *e = scratch + i * 128;
        if (!xigua27GptUsed(e)) continue;
        const uint64_t begin = xigua27GptLe64(e + 32), end = xigua27GptLe64(e + 40);
        if (begin < first || end < begin || end > last) return "GPT partition bounds";
        for (uint32_t j = 0; j < i; ++j) {
            const uint8_t *other = scratch + j * 128;
            if (xigua27GptUsed(other) && begin <= xigua27GptLe64(other + 40) &&
                xigua27GptLe64(other + 32) <= end) return "GPT partition overlap";
        }
        bool match = true;
        for (unsigned c = 0; c < sizeof(wanted); ++c)
            if (e[56 + c * 2] != uint8_t(wanted[c]) || e[57 + c * 2]) match = false;
        if (!match) continue;
        for (unsigned c = sizeof(wanted) * 2; c < 72; ++c)
            if (e[56 + c]) return "GPT noncanonical unixnu name";
        if (found) return "GPT duplicate unixnu";
        if (end - begin + 1 < XIGUA27_UFS_MAX_READ_BLOCKS) return "GPT unixnu prefix too small";
        found = true; result.first_lba = begin; result.last_lba = end;
    }
    if (!found) return "GPT no unixnu partition";
    *out = result;
    return nullptr;
}
