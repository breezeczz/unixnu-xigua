/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Included by the late-registered block-device translation unit. This is
// one complete GPT disk over the bounded ROM window, not the entire UFS LUN.
class XiguaUfs27RomBlock : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(XiguaUfs27RomBlock)
public:
    bool start(IOService *provider) override {
        if (!xigua27_ufs_rom_data_ready() || !IOBlockStorageDevice::start(provider)) return false;
        registerService();
        return true;
    }
    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    char *getVendorString() override { return const_cast<char *>("xigua"); }
    char *getProductString() override { return const_cast<char *>("128 GiB UFS ROM"); }
    char *getRevisionString() override { return const_cast<char *>("1"); }
    char *getAdditionalDeviceInfoString() override { return const_cast<char *>("Verified GPT, Data writes only"); }
    IOReturn reportBlockSize(UInt64 *value) override { *value = X27_ROM_BLOCK_BYTES; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *value) override { *value = X27_ROM_BLOCKS - 1; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        *present = x27_ufs_rom_ready();
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *value) override { *value = !xigua27_ufs_rom_data_ready(); return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool enabled) override { return enabled ? kIOReturnUnsupported : kIOReturnSuccess; }
    IOReturn doSynchronizeCache() override {
        return xigua27_ufs_rom_data_sync() ? kIOReturnIOError : kIOReturnSuccess;
    }
    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64,
                              IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors(XiguaUfs27RomBlock, IOBlockStorageDevice)

IOReturn
XiguaUfs27RomBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                    IOStorageAttributes *, IOStorageCompletion *completion)
{
    if (!buffer || !completion || !completion->action || !count || block >= X27_ROM_BLOCKS ||
        count > X27_ROM_BLOCKS - block || buffer->getLength() < count * X27_ROM_BLOCK_BYTES)
        return kIOReturnBadArgument;
    if (!x27_ufs_rom_ready()) return kIOReturnNotReady;
    const auto direction = buffer->getDirection();
    if (direction != kIODirectionOut && direction != kIODirectionIn) return kIOReturnBadArgument;
    const bool write = direction == kIODirectionOut;
    // Refuse the entire request before copying if any block escapes Data.
    if (write && (!xigua27_ufs_rom_data_ready() || !x27_ufs_rom_contains_data(block, count)))
        return kIOReturnNotWritable;
    const uint32_t max = write ? X27_ROM_MAX_WRITE_BLOCKS : X27_ROM_MAX_IO_BLOCKS;
    const uint32_t capacity = count < max ? uint32_t(count) : max;
    auto *sample = rom_io_begin(block, count, write);
    void *bounce = IOMallocData(capacity * X27_ROM_BLOCK_BYTES);
    if (!bounce) {
        rom_io_end(sample, kIOReturnNoMemory, 0);
        return kIOReturnNoMemory;
    }
    UInt64 copied = 0;
    IOReturn result = kIOReturnSuccess;
    for (UInt64 at = 0; at < count;) {
        const uint32_t batch = count - at < capacity ? uint32_t(count - at) : capacity;
        const uint32_t bytes = batch * X27_ROM_BLOCK_BYTES;
        if (write && buffer->readBytes(copied, bounce, bytes) != bytes) {
            result = kIOReturnIOError;
            break;
        }
        const uint64_t started = sample ? mach_absolute_time() : 0;
        const int error = write ? xigua27_ufs_rom_data_write(block + at, batch, bounce, bytes) :
                                  x27_ufs_rom_read(block + at, batch, bounce, bytes);
        if (sample) sample->service += mach_absolute_time() - started;
        const bool success = !error && (write || buffer->writeBytes(copied, bounce, bytes) == bytes);
        if (!success) { result = kIOReturnIOError; break; }
        at += batch;
        copied += bytes;
    }
    IOFreeData(bounce, capacity * X27_ROM_BLOCK_BYTES);
    rom_io_end(sample, result, copied);
    completion->action(completion->target, completion->parameter, result, copied);
    return kIOReturnSuccess;
}

static bool
rom_media_is_partition(IOService *origin, IOService *disk, unsigned slot)
{
    if (!origin || !disk || !x27_ufs_rom_ready()) return false;
    for (unsigned depth = 0; origin && origin != disk && depth < 64; ++depth) {
        auto *parent = origin->getProvider();
        if (parent && parent->metaCast("IOGUIDPartitionScheme")) {
            auto *whole = parent->getProvider();
            auto *driver = whole ? whole->getProvider() : nullptr;
            if (!driver || driver->getProvider() != disk || !driver->metaCast("IOBlockStorageDriver") ||
                !whole->metaCast("IOMedia") || !origin->metaCast("IOMedia")) return false;
            const auto *isWhole = OSDynamicCast(OSBoolean, whole->getProperty("Whole"));
            const auto *wholeSize = OSDynamicCast(OSNumber, whole->getProperty("Size"));
            const auto *id = OSDynamicCast(OSNumber, origin->getProperty("Partition ID"));
            const auto *base = OSDynamicCast(OSNumber, origin->getProperty("Base"));
            const auto *size = OSDynamicCast(OSNumber, origin->getProperty("Size"));
            const auto *uuid = OSDynamicCast(OSString, origin->getProperty("UUID"));
            return isWhole && isWhole->isTrue() && wholeSize && wholeSize->unsigned64BitValue() == X27_ROM_BLOCKS * X27_ROM_BLOCK_BYTES &&
                id && id->unsigned64BitValue() <= UINT32_MAX && base && size && uuid && uuid->getLength() == 36 &&
                x27_ufs_rom_partition_matches(slot, id->unsigned32BitValue(), base->unsigned64BitValue(),
                                               size->unsigned64BitValue(), uuid->getCStringNoCopy());
        }
        origin = parent;
    }
    return false;
}
