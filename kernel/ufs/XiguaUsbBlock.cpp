#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <kern/clock.h>
#include <libkern/OSKextLib.h>
#include <libkern/compression/compression.h>
#include <libkern/crypto/sha2.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSOrderedSet.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>

#include "XiguaUsbRootProtocol.h"
#include "XiguaRootIdentity.h"
#ifdef XIGUA27_UFS_ROM_ROOT
#include "XiguaUfs27RomRead.h"
#include "XiguaUfs27RomPolicy.h"
#endif
#ifdef XIGUA27_UFS_ROM_WRITE
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include "XiguaUfs27.h"
#include "XiguaUfs27RomWritePolicy.h"
#include "XiguaUfs27RomIdentity.h"
#endif

static unsigned settings_read_active;

#ifdef XIGUA27_UFS_ROM_WRITE
namespace {
struct RomIoSample {
    uint64_t begin, end, service, tid, blocks, copied;
    unsigned region, write, ready;
    IOReturn result;
};

constexpr unsigned romIoCapacity = 4096;
RomIoSample romIoSamples[romIoCapacity];
unsigned romIoIssued;

RomIoSample *rom_io_begin(uint64_t block, uint64_t count, bool write)
{
    if (!__atomic_load_n(&settings_read_active, __ATOMIC_ACQUIRE)) return nullptr;
    const unsigned index = __atomic_fetch_add(&romIoIssued, 1u, __ATOMIC_RELAXED);
    if (index >= romIoCapacity) return nullptr;
    auto &sample = romIoSamples[index];
    sample.begin = mach_absolute_time();
    sample.tid = thread_tid(current_thread());
    sample.blocks = count;
    sample.write = write;
    sample.region = 3;
    const x27_rom_range ranges[] = {x27_rom_expected.roots[0], x27_rom_expected.roots[1],
                                   x27_rom_expected.data};
    for (unsigned i = 0; i < 3; ++i) {
        if (x27_rom_contains(ranges[i], block, count)) {
            sample.region = i;
            break;
        }
    }
    return &sample;
}

void rom_io_end(RomIoSample *sample, IOReturn result, uint64_t copied)
{
    if (!sample) return;
    sample->end = mach_absolute_time();
    sample->result = result;
    sample->copied = copied;
    __atomic_store_n(&sample->ready, 1u, __ATOMIC_RELEASE);
}
}

#include "XiguaUfs27RomBlock.inc"
#endif

extern "C" void xigua27_settings_rom_io_export(void)
{
#ifdef XIGUA27_UFS_ROM_WRITE
    const unsigned issued = __atomic_load_n(&romIoIssued, __ATOMIC_ACQUIRE);
    const unsigned kept = issued < romIoCapacity ? issued : romIoCapacity;
    unsigned emitted = 0;
    for (unsigned i = 0; i < kept; ++i) {
        const auto &sample = romIoSamples[i];
        if (!__atomic_load_n(&sample.ready, __ATOMIC_ACQUIRE)) continue;
        uint64_t begin, end, service;
        absolutetime_to_nanoseconds(sample.begin, &begin);
        absolutetime_to_nanoseconds(sample.end, &end);
        absolutetime_to_nanoseconds(sample.service, &service);
        printf("X27ROMIO %u %u %u %llu %llu %llu %llu %llu %llu %x\n",
               i, sample.region, sample.write, begin, end, service, sample.tid,
               sample.blocks, sample.copied, unsigned(sample.result));
        if (++emitted % 32 == 0) IOSleep(10);
    }
    printf("X27ROMIO end %u %u %u\n", issued, kept, emitted);
#endif
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" int x27_usb_root_read(unsigned, uint64_t, void *);
extern "C" int x27_usb_root_read_batch(unsigned, uint64_t, unsigned, void *);
extern "C" void x27_usb_block_start(void);
extern "C" int xigua27_start_software_aes(IOService *);
extern "C" void x27_usb_block_diagnose(void);
extern "C" int x27_usb_block_authenticates(IOService *, IOService *, const char *, uint8_t *);
extern "C" const OSMetaClass *native_source_storage_parent(void);
extern "C" void x27_base_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern "C" void x27_block_init(void) __asm__("__GLOBAL__sub_I_XiguaUsbBlock.cpp");
extern "C" void x27_ram_init(void) __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");

class XiguaUsbRootBlock : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(XiguaUsbRootBlock)
    unsigned volume = 0;
    bool rom = false;
public:
    void setVolume(unsigned slot, bool romRoot) { volume = slot; rom = romRoot; }
    bool authenticates(const char *uuid, uint8_t *digest) const;
    bool start(IOService *provider) override;
    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    char *getVendorString() override { return const_cast<char *>("xigua"); }
    char *getProductString() override { return const_cast<char *>(volume ? "SystemOS" : "OS"); }
    char *getRevisionString() override { return const_cast<char *>("1"); }
    char *getAdditionalDeviceInfoString() override { return const_cast<char *>(rom ? "Verified UFS root" : "Verified CDC root"); }
    IOReturn reportBlockSize(UInt64 *value) override { *value = X27_BLOCK_BYTES; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *value) override { *value = x27_roots[volume].blocks - 1; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        *present = true;
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
    IOReturn doSynchronizeCache() override { return kIOReturnSuccess; }
    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnNotWritable; }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64,
                              IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors(XiguaUsbRootBlock, IOBlockStorageDevice)

static uint64_t settings_read_calls, settings_read_blocks, settings_read_errors, settings_read_mach;

extern "C" void xigua27_settings_io_set_active(unsigned active)
{
    __atomic_store_n(&settings_read_active, active, __ATOMIC_RELEASE);
}

extern "C" void xigua27_settings_io_report(unsigned label)
{
    uint64_t elapsed_ns;
    absolutetime_to_nanoseconds(__atomic_load_n(&settings_read_mach, __ATOMIC_RELAXED), &elapsed_ns);
    printf("X27APP io %u %llu %llu %llu %llu\n", label,
           (unsigned long long)__atomic_load_n(&settings_read_calls, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&settings_read_blocks, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&settings_read_errors, __ATOMIC_RELAXED),
           (unsigned long long)elapsed_ns);
}

static bool
read_root(bool rom, unsigned slot, uint64_t block, unsigned count, void *out)
{
#ifdef XIGUA27_UFS_ROM_ROOT
    if (rom) {
        const bool measure = __atomic_load_n(&settings_read_active, __ATOMIC_ACQUIRE) != 0;
        const uint64_t start = measure ? mach_absolute_time() : 0;
        const int error = x27_ufs_rom_read_root(slot, block, count, out);
        if (measure) {
            __atomic_fetch_add(&settings_read_mach, mach_absolute_time() - start, __ATOMIC_RELAXED);
            __atomic_fetch_add(&settings_read_blocks, count, __ATOMIC_RELAXED);
            __atomic_fetch_add(&settings_read_errors, error != 0, __ATOMIC_RELAXED);
            __atomic_fetch_add(&settings_read_calls, 1, __ATOMIC_RELAXED);
        }
        return error == 0;
    }
#else
    if (rom) return false;
#endif
    return x27_usb_root_read_batch(slot, block, count, out) != 0;
}

bool
XiguaUsbRootBlock::start(IOService *provider)
{
    if (!IOBlockStorageDevice::start(provider)) return false;
    registerService();
    return true;
}

IOReturn
XiguaUsbRootBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                   IOStorageAttributes *, IOStorageCompletion *completion)
{
    const uint64_t blocks = x27_roots[volume].blocks;
    if (!buffer || !completion || !completion->action || !count || block >= blocks ||
        count > blocks - block || buffer->getLength() < count * X27_BLOCK_BYTES) {
        return kIOReturnBadArgument;
    }
    if (buffer->getDirection() != kIODirectionIn) return kIOReturnNotWritable;
    unsigned maxBlocks = X27_BATCH_BLOCKS;
#ifdef XIGUA27_UFS_ROM_ROOT
    if (rom) maxBlocks = X27_ROM_MAX_IO_BLOCKS;
#endif
    const unsigned capacity = count < maxBlocks ? (unsigned)count : maxBlocks;
    void *bounce = IOMallocData(capacity * X27_BLOCK_BYTES);
    if (!bounce) return kIOReturnNoMemory;
    UInt64 copied = 0;
    IOReturn result = kIOReturnSuccess;
    for (UInt64 i = 0; i < count;) {
        const unsigned batch = count - i < capacity ? (unsigned)(count - i) : capacity;
        const unsigned bytes = batch * X27_BLOCK_BYTES;
        if (!read_root(rom, volume, block + i, batch, bounce) ||
            buffer->writeBytes(copied, bounce, bytes) != bytes) {
            result = kIOReturnIOError;
            break;
        }
        copied += bytes;
        i += batch;
    }
    IOFreeData(bounce, capacity * X27_BLOCK_BYTES);
    completion->action(completion->target, completion->parameter, result, copied);
    return kIOReturnSuccess;
}

static bool
authenticate_root_identity(unsigned volume, const char *uuid, uint8_t *digest)
{
    const auto &identity = x27_roots[volume];
    if (strcmp(uuid, identity.uuid) != 0) return false;
    if (digest) {
        static const char domain[] = "XiguaUSBRoot.Merkle.v1";
        SHA384_CTX context;
        SHA384_Init(&context);
        SHA384_Update(&context, domain, sizeof(domain));
        SHA384_Update(&context, identity.uuid, sizeof(identity.uuid));
        SHA384_Update(&context, identity.digest, sizeof(identity.digest));
        SHA384_Final(digest, &context);
    }
    return true;
}

bool
XiguaUsbRootBlock::authenticates(const char *uuid, uint8_t *digest) const
{
#ifdef XIGUA27_UFS_ROM_ROOT
    if (rom && !x27_ufs_rom_ready()) return false;
#endif
    return authenticate_root_identity(volume, uuid, digest);
}

extern "C" int
x27_usb_block_authenticates(IOService *provider, IOService *origin, const char *uuid, uint8_t *digest)
{
#ifdef XIGUA27_UFS_ROM_WRITE
    if (OSDynamicCast(XiguaUfs27RomBlock, provider)) {
        for (unsigned slot = 0; slot < sizeof(x27_roots) / sizeof(x27_roots[0]); ++slot) {
            if (rom_media_is_partition(origin, provider, slot) && authenticate_root_identity(slot, uuid, digest)) return 1;
        }
        return 0;
    }
#else
    (void)origin;
#endif
    auto *block = OSDynamicCast(XiguaUsbRootBlock, provider);
    return block ? block->authenticates(uuid, digest) : -1;
}

#ifdef XIGUA27_UFS_ROM_WRITE
extern "C" int
x27_ufs_rom_authenticates_data(IOService *origin, const char *uuid)
{
    if (!origin || !origin->metaCast("AppleAPFSVolume") || !xigua27_ufs_rom_data_ready() ||
        !x27_ufs_rom_data_volume_matches(uuid)) return 0;
    // The pinned APFS volume implementation removes Encrypted and
    // EncryptionType for its unencrypted path. Reject any other type/value.
    auto *property = origin->getProperty("Encrypted");
    const auto *encrypted = OSDynamicCast(OSBoolean, property);
    if ((property && (!encrypted || encrypted->isTrue())) || origin->getProperty("EncryptionType")) return 0;
    unsigned depth = 0;
    for (auto *provider = origin; provider && depth < 64; provider = provider->getProvider(), ++depth) {
        if (OSDynamicCast(XiguaUfs27RomBlock, provider)) return rom_media_is_partition(origin, provider, 2);
    }
    return 0;
}
#endif

static const OSMetaClass *originalStorage;
static IOService *rootDisks[3];
static unsigned rootDiskCount;

static void
describe_children(IOService *service, unsigned depth)
{
    if (depth > 3) return;
    OSIterator *children = service->getChildIterator(gIOServicePlane);
    if (!children) return;
    unsigned count = 0;
    while (OSObject *object = children->getNextObject()) {
        auto *child = OSDynamicCast(IOService, object);
        if (!child || ++count > 8) break;
        printf("XIGUA27 storage: depth=%u class=%s name=%s busy=%u\n",
               depth, child->getMetaClass()->getClassName(), child->getName(), child->getBusyState());
        describe_children(child, depth + 1);
    }
    children->release();
}

extern "C" void
x27_usb_block_diagnose(void)
{
    const unsigned count = __atomic_load_n(&rootDiskCount, __ATOMIC_ACQUIRE);
    printf("XIGUA27 storage: observed disks=%u\n", count);
    for (unsigned index = 0; index < count; index++) {
        IOService *disk = rootDisks[index];
        auto *type = OSDynamicCast(OSString, disk->getProperty("device-type"));
        printf("XIGUA27 storage: disk=%u class=%s type=%s busy=%u\n", index,
               disk->getMetaClass()->getClassName(), type ? type->getCStringNoCopy() : "absent",
               disk->getBusyState());
        SInt32 generation = 0;
        auto drivers = gIOCatalogue->findDrivers(disk, &generation);
        printf("XIGUA27 storage: candidates=%u generation=%d\n", drivers ? drivers->getCount() : 0, generation);
        if (drivers) {
            for (unsigned candidate = 0; candidate < drivers->getCount() && candidate < 8; candidate++) {
                auto *personality = OSDynamicCast(OSDictionary, drivers->getObject(candidate));
                auto *name = personality ? OSDynamicCast(OSString, personality->getObject("IOClass")) : nullptr;
                printf("XIGUA27 storage: candidate=%s\n", name ? name->getCStringNoCopy() : "absent");
            }
        }
        describe_children(disk, 1);
    }
}

extern "C" const OSMetaClass *
native_source_storage_parent(void)
{
    return originalStorage;
}

static void
start_disk(IOService *disk, IOService *provider)
{
    if (!disk || !disk->init() || !disk->attach(provider) || !disk->start(provider)) {
        panic("XIGUA27 USB root: cannot start block device");
    }
    const unsigned index = __atomic_load_n(&rootDiskCount, __ATOMIC_RELAXED);
    if (index >= sizeof(rootDisks) / sizeof(rootDisks[0])) panic("XIGUA27 USB root: excess disk");
    rootDisks[index] = disk;
    __atomic_store_n(&rootDiskCount, index + 1, __ATOMIC_RELEASE);
}

extern "C" void
xigua27_register_parity_compression()
{
    int selected = 0;
    if (!PE_parse_boot_argn("xigua27-parity-tmpfs", &selected, sizeof(selected)) || selected != 1)
        return;
    if (compression_ki_ptr) {
        IOLog("X27PARITY compression already_registered=1\n");
        return;
    }
    const OSReturn status = OSKextLoadKextWithIdentifier("com.apple.kec.Compression");
    IOLog("X27PARITY software-load compression=0x%x registered=%u\n",
          static_cast<unsigned>(status), compression_ki_ptr != nullptr);
}

static void
xigua27_start_parity_software()
{
    int selected = 0;
    if (!PE_parse_boot_argn("xigua27-parity-tmpfs", &selected, sizeof(selected)) || selected != 1)
        return;

    const compression_ki_t *api = compression_ki_ptr;
    if (!api ||
        !api->compression_encode_scratch_buffer_size || !api->compression_encode_buffer ||
        !api->compression_decode_scratch_buffer_size || !api->compression_decode_buffer)
        return;

    constexpr compression_algorithm_t algorithm = COMPRESSION_LZ4_RAW;
    const size_t encode_size = api->compression_encode_scratch_buffer_size(algorithm);
    const size_t decode_size = api->compression_decode_scratch_buffer_size(algorithm);
    const size_t scratch_size = encode_size > decode_size ? encode_size : decode_size;
    if (scratch_size > (1U << 20)) {
        IOLog("X27PARITY compression unexpected_scratch=%zu\n", scratch_size);
        return;
    }
    void *scratch = scratch_size ? IOMallocData(scratch_size) : nullptr;
    if (scratch_size && !scratch) {
        IOLog("X27PARITY compression scratch_alloc_failed=1\n");
        return;
    }
    uint8_t input[256];
    uint8_t encoded[512] = {};
    uint8_t decoded[sizeof(input)] = {};
    memset(input, 'X', sizeof(input));
    const size_t size = api->compression_encode_buffer(encoded, sizeof(encoded), input,
                                                        sizeof(input), scratch, algorithm);
    const size_t restored = (size && size <= sizeof(encoded)) ?
        api->compression_decode_buffer(decoded, sizeof(decoded), encoded, size, scratch, algorithm) : 0;
    const bool passed = size && size < sizeof(input) && restored == sizeof(input) &&
        memcmp(input, decoded, sizeof(input)) == 0;
    if (scratch)
        IOFreeData(scratch, scratch_size);
    IOLog("X27PARITY compression lz4_roundtrip=%u input=%zu encoded=%zu decoded=%zu\n",
          passed, sizeof(input), size, restored);
}

extern "C" void
x27_usb_block_start(void)
{
    bool rom = false;
    bool persistent = false;
#ifdef XIGUA27_UFS_ROM_ROOT
    rom = x27_ufs_rom_selected();
    if (rom) {
        for (unsigned slot = 0; slot < sizeof(x27_roots) / sizeof(x27_roots[0]); slot++) {
            if (!x27_ufs_rom_root_matches(slot, x27_roots[slot].blocks, x27_roots[slot].digest))
                panic("XIGUA27 ROM: root identity differs for %u", slot);
        }
    }
#endif
    // Verify a real APFS block in both images before publication.
    auto *first = static_cast<uint8_t *>(IOMallocData(X27_BLOCK_BYTES));
    if (!first) panic("XIGUA27 USB root: cannot allocate proof buffer");
    for (unsigned slot = 0; slot < sizeof(x27_roots) / sizeof(x27_roots[0]); slot++) {
        if (!read_root(rom, slot, 0, 1, first) || memcmp(first + 32, "NXSB", 4) != 0) {
            panic("XIGUA27 root: APFS container proof failed for %u", slot);
        }
    }
    IOFreeData(first, X27_BLOCK_BYTES);
#ifdef XIGUA27_UFS_ROM_WRITE
    persistent = rom && xigua27_ufs_rom_data_selected();
    if (persistent && xigua27_ufs_rom_qualify_data()) panic("XIGUA27 ROM: Data write qualification failed");
#endif
    if (OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily") != kOSReturnSuccess) {
        panic("XIGUA27 USB root: cannot load original IOStorageFamily");
    }
    const OSSymbol *name = OSSymbol::withCString("IOBlockStorageDevice");
    originalStorage = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (!originalStorage || originalStorage->getClassSize() != sizeof(IOBlockStorageDevice)) {
        panic("XIGUA27 USB root: original IOBlockStorageDevice ABI differs");
    }
    if (OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs") != kOSReturnSuccess) {
        panic("XIGUA27 USB root: cannot load original APFS");
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) panic("XIGUA27 USB root: cannot begin class registration");
    x27_base_init();
    x27_block_init();
    if (!persistent) x27_ram_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        panic("XIGUA27 USB root: class registration failed");
    }
    OSDictionary *matching = IOService::serviceMatching("IOPlatformExpertDevice");
    IOService *provider = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    if (!provider) panic("XIGUA27 USB root: no platform provider");
#ifdef XIGUA27_UFS_ROM_WRITE
    if (persistent) {
        xigua27_start_parity_software();
        int aes = xigua27_start_software_aes(provider);
        IOLog("XIGUA27 SOFTWARE-AES: result=%d\n", aes);
        start_disk(OSDynamicCast(IOService, OSMetaClass::allocClassWithName("XiguaUfs27RomBlock")), provider);
        printf("XIGUA27 ROM: published 128 GiB UFS disk with scoped APFS Data writes\n");
        x27_usb_block_diagnose();
        return;
    }
#endif
    for (unsigned slot = 0; slot < sizeof(x27_roots) / sizeof(x27_roots[0]); slot++) {
        auto *disk = OSDynamicCast(XiguaUsbRootBlock, OSMetaClass::allocClassWithName("XiguaUsbRootBlock"));
        if (!disk) panic("XIGUA27 USB root: cannot allocate root disk");
        disk->setVolume(slot, rom);
        start_disk(disk, provider);
    }
    start_disk(OSDynamicCast(IOService, OSMetaClass::allocClassWithName("NativeRamBlock")), provider);
    printf("XIGUA27 %s root: published verified OS, SystemOS and volatile Data disks\n", rom ? "UFS" : "USB");
    x27_usb_block_diagnose();
}
