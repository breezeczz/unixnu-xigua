/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include "XiguaUfs27.h"
#include "XiguaUfs27Gpt.h"
#include "XiguaUfs27RomRead.h"
#include "XiguaUfs27RomPolicy.h"
#include "XiguaUfs27RomIdentity.h"

namespace {
uint32_t state; // 0 cold, 1 loading, 2 ready, 3 failed/quarantined
uint64_t lunBlocks;
uint8_t *leaves[2];
size_t leafBytes[2];
constexpr unsigned primaryBlocks = 6, backupBlocks = 5;
constexpr unsigned identityBlocks = primaryBlocks + backupBlocks + X27_ROM_HEADER_BLOCKS;
uint8_t *fixedIdentity;

void sha(const void *data, size_t bytes, uint8_t digest[32])
{
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, data, bytes);
    SHA256_Final(digest, &ctx);
}

void leafDigest(const void *block, uint8_t digest[32])
{
    const uint8_t tag = 0;
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, &tag, 1);
    SHA256_Update(&ctx, block, X27_ROM_BLOCK_BYTES);
    SHA256_Final(digest, &ctx);
}

int readRelative(uint64_t block, uint32_t count, void *out, uint32_t bytes)
{
    uint64_t absolute;
    if (!out || !x27_rom_translate(x27_rom_partition_first, lunBlocks,
                                   block, count, bytes, &absolute)) return EINVAL;
    return xigua27_ufs_read4k(absolute, count, out, bytes) ? EIO : 0;
}

bool verifySmall(uint64_t first, uint32_t count, uint8_t *scratch, const uint8_t expected[32])
{
    const uint32_t bytes = count * X27_ROM_BLOCK_BYTES;
    uint8_t actual[32];
    if (readRelative(first, count, scratch, bytes)) return false;
    sha(scratch, bytes, actual);
    return !memcmp(actual, expected, sizeof(actual));
}

bool fixedIdentityMatches(uint64_t first, uint32_t count, const void *out)
{
    const uint64_t locations[] = {0, X27_ROM_BLOCKS - backupBlocks, x27_rom_expected.metadata.first};
    const unsigned lengths[] = {primaryBlocks, backupBlocks, X27_ROM_HEADER_BLOCKS};
    const auto *read = static_cast<const uint8_t *>(out);
    const uint8_t *saved = fixedIdentity;
    for (unsigned i = 0; i < 3; ++i) {
        const uint64_t lo = first > locations[i] ? first : locations[i];
        const uint64_t hi = first + count < locations[i] + lengths[i] ? first + count : locations[i] + lengths[i];
        if (lo < hi && memcmp(read + (lo - first) * X27_ROM_BLOCK_BYTES,
                              saved + (lo - locations[i]) * X27_ROM_BLOCK_BYTES,
                              (hi - lo) * X27_ROM_BLOCK_BYTES)) return false;
        saved += lengths[i] * X27_ROM_BLOCK_BYTES;
    }
    return true;
}

bool loadLeaves(unsigned slot, const uint8_t expected[32])
{
    const auto &range = x27_rom_expected.leaves[slot];
    const size_t alloc = range.count * X27_ROM_BLOCK_BYTES;
    leafBytes[slot] = x27_rom_expected.roots[slot].count * X27_ROM_DIGEST_BYTES;
    leaves[slot] = static_cast<uint8_t *>(IOMallocData(alloc));
    if (!leaves[slot]) return false;
    for (uint64_t at = 0; at < range.count;) {
        const uint32_t blocks = range.count - at < X27_ROM_MAX_IO_BLOCKS ?
            uint32_t(range.count - at) : X27_ROM_MAX_IO_BLOCKS;
        if (readRelative(range.first + at, blocks, leaves[slot] + at * X27_ROM_BLOCK_BYTES,
                         blocks * X27_ROM_BLOCK_BYTES)) return false;
        at += blocks;
    }
    uint8_t actual[32];
    sha(leaves[slot], leafBytes[slot], actual);
    return !memcmp(actual, expected, sizeof(actual));
}
}

int x27_ufs_rom_selected(void)
{
    DTEntry chosen;
    const void *value = nullptr;
    unsigned bytes = 0;
    uint32_t selected = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-ufs-rom", &value, &bytes) != kSuccess ||
        !value || bytes != sizeof(selected)) return 0;
    memcpy(&selected, value, sizeof(selected));
    return selected == 1;
}

int x27_ufs_rom_ready(void)
{
    return __atomic_load_n(&state, __ATOMIC_ACQUIRE) == 2;
}

int x27_ufs_rom_root_matches(unsigned slot, uint64_t blocks, const uint8_t digest[32])
{
    const uint8_t *const roots[] = {x27_rom_root0_sha256, x27_rom_root1_sha256};
    return slot < 2 && digest && blocks == x27_rom_expected.roots[slot].count &&
        !memcmp(digest, roots[slot], X27_ROM_DIGEST_BYTES);
}

int x27_ufs_rom_partition_matches(unsigned slot, uint32_t id, uint64_t base, uint64_t bytes, const char *guid)
{
    if (slot > 2 || id != slot + 2 || !guid || !x27_ufs_rom_ready()) return 0;
    const auto range = slot == 2 ? x27_rom_expected.data : x27_rom_expected.roots[slot];
    return base == range.first * X27_ROM_BLOCK_BYTES && bytes == range.count * X27_ROM_BLOCK_BYTES &&
        !strcasecmp(guid, x27_rom_gpt_uuids[slot]);
}

int x27_ufs_rom_data_volume_matches(const char *uuid)
{
    return uuid && !strcmp(uuid, x27_rom_data_uuid);
}

int x27_ufs_rom_contains_data(uint64_t block, uint64_t count)
{
    return x27_ufs_rom_ready() && x27_rom_contains(x27_rom_expected.data, block, count);
}

int32_t x27_ufs_rom_open(void)
{
    if (!x27_ufs_rom_selected()) return ENODEV;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&state, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == 2 ? 0 : expected == 1 ? EBUSY : EIO;
    constexpr size_t scratchBytes = X27_ROM_HEADER_BLOCKS * X27_ROM_BLOCK_BYTES;
    uint8_t *scratch = static_cast<uint8_t *>(IOMallocData(scratchBytes));
    struct xigua27_ufs_capacity capacity = {};
    struct xigua27_ufs_partition partition = {};
    const char *failure = "controller or allocation";
    int result = EIO;
    if (!scratch || xigua27_ufs_initialize_readonly(XIGUA27_UFS_ABI) || xigua27_ufs_capacity(&capacity) ||
        capacity.abi_version != XIGUA27_UFS_ABI || capacity.struct_bytes != sizeof(capacity) ||
        capacity.block_bytes != X27_ROM_BLOCK_BYTES || capacity.max_read_blocks < X27_ROM_MAX_IO_BLOCKS)
        goto out;
    failure = xigua27UfsSelectUnixnu(capacity.blocks, [](uint64_t lba, uint32_t count, void *out) {
        return xigua27_ufs_read4k(lba, count, out, count * X27_ROM_BLOCK_BYTES);
    }, scratch, scratchBytes, &partition);
    if (failure) goto out;
    failure = "outer GPT range differs";
    if (partition.first_lba != x27_rom_partition_first ||
        partition.last_lba - partition.first_lba + 1 != x27_rom_partition_blocks ||
        !x27_rom_layout_valid(&x27_rom_expected, x27_rom_partition_blocks)) goto out;
    lunBlocks = capacity.blocks;
    failure = "ROM GPT or header digest";
    fixedIdentity = static_cast<uint8_t *>(IOMallocData(identityBlocks * X27_ROM_BLOCK_BYTES));
    if (!fixedIdentity || !verifySmall(0, primaryBlocks, fixedIdentity, x27_rom_primary_sha256) ||
        !verifySmall(X27_ROM_BLOCKS - backupBlocks, backupBlocks, fixedIdentity + primaryBlocks * X27_ROM_BLOCK_BYTES,
                     x27_rom_backup_sha256) ||
        !verifySmall(x27_rom_expected.metadata.first, X27_ROM_HEADER_BLOCKS,
                     fixedIdentity + (primaryBlocks + backupBlocks) * X27_ROM_BLOCK_BYTES, x27_rom_header_sha256)) goto out;
    failure = "ROM leaf table digest";
    if (!loadLeaves(0, x27_rom_leaf0_sha256) || !loadLeaves(1, x27_rom_leaf1_sha256)) goto out;
    result = 0;
out:
    if (scratch) IOFreeData(scratch, scratchBytes);
    if (result) {
        if (fixedIdentity) IOFreeData(fixedIdentity, identityBlocks * X27_ROM_BLOCK_BYTES);
        fixedIdentity = nullptr;
        for (unsigned i = 0; i < 2; ++i) {
            if (leaves[i]) IOFreeData(leaves[i], x27_rom_expected.leaves[i].count * X27_ROM_BLOCK_BYTES);
            leaves[i] = nullptr;
        }
        printf("XIGUA27 ROM: admission failed: %s\n", failure);
    } else {
        printf("XIGUA27 ROM: 128GiB GPT and trusted OS/SystemOS leaves verified\n");
    }
    __atomic_store_n(&state, result ? 3 : 2, __ATOMIC_RELEASE);
    return result;
}

int32_t x27_ufs_rom_read(uint64_t block, uint32_t count, void *out, uint32_t bytes)
{
    if (!x27_ufs_rom_ready()) return ENXIO;
    int error = readRelative(block, count, out, bytes);
    if (error) return error;
    const uint8_t *const tables[2] = {leaves[0], leaves[1]};
    if (!fixedIdentityMatches(block, count, out) ||
        !x27_rom_verify_read(&x27_rom_expected, tables, leafBytes, block, count, out, bytes, leafDigest)) {
        // Preserve retained tables for any other CPU already checking a read.
        __atomic_store_n(&state, 3, __ATOMIC_RELEASE);
        printf("XIGUA27 ROM: protected block verification failed; media quarantined\n");
        return EIO;
    }
    return x27_ufs_rom_ready() ? 0 : EIO;
}

int32_t x27_ufs_rom_read_root(unsigned slot, uint64_t block, uint32_t count, void *out)
{
    if (slot > 1 || !count || count > X27_ROM_MAX_IO_BLOCKS ||
        block >= x27_rom_expected.roots[slot].count ||
        count > x27_rom_expected.roots[slot].count - block) return EINVAL;
    return x27_ufs_rom_read(x27_rom_expected.roots[slot].first + block,
                           count, out, count * X27_ROM_BLOCK_BYTES);
}
