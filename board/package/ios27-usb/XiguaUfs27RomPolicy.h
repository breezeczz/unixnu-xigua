/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* All windows use the observed 4 KiB logical sector, not the CPU page size. */
#define X27_ROM_BLOCK_BYTES 4096u
#define X27_ROM_BLOCKS (UINT64_C(128) << 18)
#define X27_ROM_MAX_IO_BLOCKS 256u
#define X27_ROM_DIGEST_BYTES 32u
#define X27_ROM_HEADER_BLOCKS 16u

struct x27_rom_range { uint64_t first, count; };
struct x27_rom_layout {
    uint64_t blocks;
    struct x27_rom_range metadata, roots[2], leaves[2], data, scratch;
};

static inline bool
x27_rom_contains(struct x27_rom_range outer, uint64_t first, uint64_t count)
{
    if (!count || first < outer.first) return false;
    const uint64_t offset = first - outer.first;
    return offset < outer.count && count <= outer.count - offset;
}

static inline bool
x27_rom_before(struct x27_rom_range a, struct x27_rom_range b)
{
    return a.first <= b.first && a.count <= b.first - a.first;
}

/* Only a complete128GiB image within the independently checked GPT unixnu
 * partition can be published. Keep both GPT tables outside all writes. */
static inline bool
x27_rom_layout_valid(const struct x27_rom_layout *l, uint64_t partition_blocks)
{
    if (!l || l->blocks != X27_ROM_BLOCKS || partition_blocks < l->blocks) return false;
    const struct x27_rom_range usable = {6, l->blocks - 11};
    if (!x27_rom_contains(usable, l->metadata.first, l->metadata.count) ||
        !x27_rom_contains(usable, l->roots[0].first, l->roots[0].count) ||
        !x27_rom_contains(usable, l->roots[1].first, l->roots[1].count) ||
        !x27_rom_contains(usable, l->data.first, l->data.count) ||
        !x27_rom_before(l->metadata, l->roots[0]) ||
        !x27_rom_before(l->roots[0], l->roots[1]) ||
        !x27_rom_before(l->roots[1], l->data)) return false;
    const struct x27_rom_range header = {l->metadata.first, X27_ROM_HEADER_BLOCKS};
    if (!x27_rom_contains(l->metadata, header.first, header.count) ||
        !x27_rom_contains(l->metadata, l->scratch.first, l->scratch.count) ||
        !x27_rom_before(header, l->leaves[0]) ||
        !x27_rom_before(l->leaves[0], l->leaves[1]) ||
        !x27_rom_before(l->leaves[1], l->scratch)) return false;
    for (unsigned slot = 0; slot < 2; ++slot) {
        const uint64_t bytes = l->roots[slot].count * X27_ROM_DIGEST_BYTES;
        if (!x27_rom_contains(l->metadata, l->leaves[slot].first, l->leaves[slot].count) ||
            l->leaves[slot].count != (bytes + X27_ROM_BLOCK_BYTES - 1) / X27_ROM_BLOCK_BYTES)
            return false;
    }
    return true;
}

static inline bool
x27_rom_translate(uint64_t partition_first, uint64_t lun_blocks,
                  uint64_t relative, uint32_t count, uint32_t bytes, uint64_t *absolute)
{
    const struct x27_rom_range rom = {0, X27_ROM_BLOCKS};
    if (!absolute || !count || count > X27_ROM_MAX_IO_BLOCKS ||
        bytes != count * X27_ROM_BLOCK_BYTES || !x27_rom_contains(rom, relative, count) ||
        partition_first > lun_blocks || X27_ROM_BLOCKS > lun_blocks - partition_first)
        return false;
    *absolute = partition_first + relative;
    return true;
}

static inline bool
x27_rom_write_allowed(const struct x27_rom_layout *l, bool data_authorized,
                      bool qualification, uint64_t first, uint32_t count, uint32_t bytes)
{
    if (!x27_rom_layout_valid(l, X27_ROM_BLOCKS) || !count || count > X27_ROM_MAX_IO_BLOCKS ||
        bytes != count * X27_ROM_BLOCK_BYTES)
        return false;
    if (qualification)
        return !data_authorized && count == 1 && first == l->scratch.first && l->scratch.count;
    return data_authorized && x27_rom_contains(l->data, first, count);
}

typedef void (*x27_rom_leaf_digest)(const void *block, uint8_t digest[X27_ROM_DIGEST_BYTES]);

/* The caller keeps the bounce private until this succeeds. Leaf arrays must
 * first be matched to the trusted build manifest, not read on demand from an
 * untrusted disk. A mixed request checks every protected block. */
static inline bool
x27_rom_verify_read(const struct x27_rom_layout *l, const uint8_t *const leaves[2],
                    const size_t leaf_bytes[2], uint64_t first, uint32_t count,
                    const void *buffer, uint32_t bytes, x27_rom_leaf_digest digest)
{
    const struct x27_rom_range rom = {0, X27_ROM_BLOCKS};
    if (!x27_rom_layout_valid(l, X27_ROM_BLOCKS) || !leaves || !leaf_bytes || !buffer || !digest ||
        !count || count > X27_ROM_MAX_IO_BLOCKS ||
        bytes != count * X27_ROM_BLOCK_BYTES || !x27_rom_contains(rom, first, count)) return false;
    for (unsigned slot = 0; slot < 2; ++slot) {
        if (!leaves[slot] || l->roots[slot].count > SIZE_MAX / X27_ROM_DIGEST_BYTES ||
            leaf_bytes[slot] != l->roots[slot].count * X27_ROM_DIGEST_BYTES) return false;
    }
    const uint8_t *data = (const uint8_t *)buffer;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t lba = first + i;
        for (unsigned slot = 0; slot < 2; ++slot) {
            if (!x27_rom_contains(l->roots[slot], lba, 1)) continue;
            uint8_t actual[X27_ROM_DIGEST_BYTES];
            digest(data + i * X27_ROM_BLOCK_BYTES, actual);
            if (memcmp(actual, leaves[slot] + (lba - l->roots[slot].first) * X27_ROM_DIGEST_BYTES,
                       X27_ROM_DIGEST_BYTES)) return false;
        }
    }
    return true;
}
