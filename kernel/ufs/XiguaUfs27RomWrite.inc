/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Included after the existing Native29 API. The outer exclusive lock drains
// parallel read claims before a write or flush uses the inherited queue.
extern "C" int xigua27_ufs_rom_data_selected(void)
{
    DTEntry chosen;
    const void *value = nullptr;
    unsigned bytes = 0;
    uint32_t selected = 0;
    if (!x27_ufs_rom_selected() || SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-ufs-rom-data", &value, &bytes) != kSuccess ||
        !value || bytes != sizeof(selected)) return false;
    memcpy(&selected, value, sizeof(selected));
    return selected == 1;
}

// Requires the API lock. Do not retry a command whose completion is unknown.
static int32_t romWriteOne(uint64_t block, uint32_t count, const void *source, uint32_t bytes)
{
    uint64_t absolute;
    const auto state = romWriteState();
    if (!source || count > X27_ROM_MAX_WRITE_BLOCKS ||
        !x27_rom_write_allowed(&x27_rom_expected, state == kRomWritable,
                                state == kRomQualifying, block, count, bytes) ||
        !x27_rom_translate(x27_rom_partition_first, gCapacityBlocks, block, count, bytes, &absolute) ||
        absolute > UINT32_MAX || !x27_ufs_rom_ready()) return XIGUA_UFS_E_ARGUMENT;
    uint8_t cdb[10] = {0x2a, 8, 0, 0, 0, 0, 0, 0, uint8_t(count), 0};
    putBe32(cdb + 2, uint32_t(absolute));
    IOLockLock(gHost.lock);
    gRootDiagnostic.stage = "ROM WRITE(10) FUA";
    gRootDiagnostic.lba = absolute;
    gRomWriteReceipt = {block, count, true};
    uint32_t scsi = 0xffff;
    IOReturn command = hostStableWrite(cdb, sizeof(cdb), bytes, 2000000, &scsi, source);
    gRomWriteReceipt.pending = false;
    IOLockUnlock(gHost.lock);
    int32_t result = translate(command == kIOReturnSuccess && scsi ? kIOReturnIOError : command);
    if (result) romSetWriteState(kRomWriteFailed);
    return result;
}

// Optional end-to-end write check, selected by /chosen/xigua27-ufs-rom-verify-writes.
// After each completed FUA write the same LBAs are read back through the normal
// read command and compared with the caller's unchanged bounce. A mismatch is
// rewritten once from that bounce; a second mismatch stops all Data writes.
static uint8_t *gRomVerifyBuffer;
static uint64_t gRomVerifyWrites, gRomVerifyBlocks, gRomVerifyNextReport = 4096;
static uint32_t gRomVerifyMismatches, gRomVerifyRepaired;

static uint32_t romChosenU32(const char *name)
{
    DTEntry chosen;
    const void *value = nullptr;
    unsigned bytes = 0;
    uint32_t selected = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, name, &value, &bytes) != kSuccess ||
        !value || bytes != sizeof(selected)) return 0;
    memcpy(&selected, value, sizeof(selected));
    return selected;
}

// Requires the outer exclusive lock. Returns the first differing 64-byte line + 1, or 0.
static uint32_t romVerifyCompare(uint64_t absolute, uint32_t count, const void *source,
                                 uint32_t bytes, uint32_t *lines, int32_t *error)
{
    *lines = 0;
    *error = translate(hostRead4k(0, absolute, count, gRomVerifyBuffer));
    if (*error) return 0;
    uint32_t first = 0;
    const uint8_t *expected = static_cast<const uint8_t *>(source);
    for (uint32_t offset = 0; offset < bytes; offset += 64) {
        if (memcmp(expected + offset, gRomVerifyBuffer + offset, 64)) {
            if (!first) first = offset / 64 + 1;
            ++*lines;
        }
    }
    return first;
}

static int32_t romVerifyWrite(uint64_t block, uint32_t count, const void *source, uint32_t bytes)
{
    uint64_t absolute;
    if (!x27_rom_translate(x27_rom_partition_first, gCapacityBlocks, block, count, bytes, &absolute))
        return XIGUA_UFS_E_ARGUMENT;
    uint32_t lines = 0;
    int32_t error = 0;
    const uint32_t first = romVerifyCompare(absolute, count, source, bytes, &lines, &error);
    if (error) { romSetWriteState(kRomWriteFailed); return error; }
    ++gRomVerifyWrites;
    gRomVerifyBlocks += count;
    if (first) {
        ++gRomVerifyMismatches;
        printf("XIGUA27 ROM: write verify mismatch block=%llu count=%u line=%u lines=%u\n",
               block, count, first - 1, lines);
        error = romWriteOne(block, count, source, bytes);
        uint32_t again = 0;
        if (!error && !romVerifyCompare(absolute, count, source, bytes, &again, &error) && !error) {
            ++gRomVerifyRepaired;
            printf("XIGUA27 ROM: write verify repaired block=%llu\n", block);
        } else {
            romSetWriteState(kRomWriteFailed);
            printf("XIGUA27 ROM: write verify failed block=%llu lines=%u error=%d\n", block, again, error);
            return error ? error : XIGUA_UFS_E_IO;
        }
    }
    if (gRomVerifyBlocks >= gRomVerifyNextReport) {
        gRomVerifyNextReport = gRomVerifyBlocks + 4096;
        printf("XIGUA27 ROM: write verify writes=%llu blocks=%llu mismatches=%u repaired=%u\n",
               gRomVerifyWrites, gRomVerifyBlocks, gRomVerifyMismatches, gRomVerifyRepaired);
    }
    return 0;
}

extern "C" int xigua27_ufs_rom_data_ready(void)
{
    return romWriteState() == kRomWritable && !requireReady() && x27_ufs_rom_ready();
}

extern "C" int32_t xigua27_ufs_rom_qualify_data(void)
{
    if (!xigua27_ufs_rom_data_selected() || !x27_ufs_rom_ready()) return XIGUA_UFS_E_DISABLED;
    int32_t result = requireReady();
    if (result) return result;
    constexpr uint32_t bytes = X27_ROM_BLOCK_BYTES;
    auto *buffers = static_cast<uint8_t *>(IOMallocData(3 * bytes));
    if (!buffers) return XIGUA_UFS_E_MEMORY;
    uint8_t *const original = buffers, *const pattern = original + bytes, *const actual = pattern + bytes;
    read_random(pattern, bytes);
    xp_exclusive_lock();
    result = requireReady();
    if (!result && romWriteState() != kRomCold) result = XIGUA_UFS_E_ALREADY_ATTEMPTED;
    if (!result) {
        romSetWriteState(kRomQualifying);
        const uint64_t scratch = x27_rom_expected.scratch.first;
        uint64_t lba;
        if (!x27_rom_translate(x27_rom_partition_first, gCapacityBlocks, scratch, 1, bytes, &lba)) {
            result = XIGUA_UFS_E_ARGUMENT;
        } else {
            result = translate(hostRead4k(0, lba, 1, original));
            if (!result && !memcmp(original, pattern, bytes)) result = XIGUA_UFS_E_IO;
            if (!result) result = romWriteOne(scratch, 1, pattern, bytes);
            if (!result) result = translate(hostRead4k(0, lba, 1, actual));
            if (!result && memcmp(pattern, actual, bytes)) result = XIGUA_UFS_E_IO;
            if (!result) result = romWriteOne(scratch, 1, original, bytes);
            if (!result) result = translate(hostRead4k(0, lba, 1, actual));
            if (!result && memcmp(original, actual, bytes)) result = XIGUA_UFS_E_IO;
        }
        if (!result && romChosenU32("xigua27-ufs-rom-verify-writes") == 1) {
            gRomVerifyBuffer = static_cast<uint8_t *>(IOMallocData(X27_ROM_MAX_WRITE_BLOCKS * X27_ROM_BLOCK_BYTES));
            if (!gRomVerifyBuffer) result = XIGUA_UFS_E_MEMORY;
        }
        if (!result) {
            wb_configure();
            printf("XIGUA27 ROM: WriteBooster state=%llu flags=0x%llx->0x%llx cur=%llu/%llu\n",
                   (unsigned long long)wb_report[0], (unsigned long long)wb_report[6],
                   (unsigned long long)wb_report[7], (unsigned long long)wb_report[10],
                   (unsigned long long)wb_report[3]);
        }
        romSetWriteState(result ? kRomWriteFailed : kRomWritable);
        printf("XIGUA27 ROM: scratch FUA write/readback and restore result=%d\n", result);
        printf("XIGUA27 ROM: DMA buffer noncached=%u pages=%u mask=%x verify=%u\n",
               unsigned(gHostNonCached), gHostVerifiedPages, gHostCacheMask, unsigned(gRomVerifyBuffer != nullptr));
    }
    xp_exclusive_unlock();
    IOFreeData(buffers, 3 * bytes);
    return result;
}

extern "C" int32_t xigua27_ufs_rom_data_write(uint64_t block, uint32_t count,
                                             const void *source, uint32_t bytes)
{
    if (!xigua27_ufs_rom_data_ready()) return XIGUA_UFS_E_READ_ONLY;
    xp_exclusive_lock();
    int32_t result = xigua27_ufs_rom_data_ready() ? romWriteOne(block, count, source, bytes) :
        XIGUA_UFS_E_READ_ONLY;
    if (!result && gRomVerifyBuffer) result = romVerifyWrite(block, count, source, bytes);
    xp_exclusive_unlock();
    return result;
}

extern "C" int32_t xigua27_ufs_rom_data_sync(void)
{
    if (!xigua27_ufs_rom_data_ready()) return XIGUA_UFS_E_READ_ONLY;
    xp_exclusive_lock();
    int32_t result = XIGUA_UFS_E_READ_ONLY;
    if (xigua27_ufs_rom_data_ready()) {
        IOLockLock(gHost.lock);
        result = translate(stableFlush(2000000));
        IOLockUnlock(gHost.lock);
        if (result) romSetWriteState(kRomWriteFailed);
    }
    xp_exclusive_unlock();
    return result;
}
