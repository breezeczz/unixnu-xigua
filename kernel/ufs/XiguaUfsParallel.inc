/* Aligned root reads in separate UTP slots. gApiLock protects admission,
 * writer exclusion and slot lifetimes, never the device wait/data copy. */
#include "UfsParallelCodec.h"
#include "XiguaUfsWriteBooster.inc"
struct XpSlot {IOBufferMemoryDescriptor*memory;uint8_t*virt;uint64_t phys;unsigned tag;bool prepared,held;};
static XpSlot xp_slots[8];
static unsigned xp_state,xp_claims,xp_writers,xp_peak,xp_qualified;
static uint64_t xp_ticket,xp_serving,xp_commands,xp_bytes,xp_wait_ns,xp_wait_max;
static uint32_t xp_mask,xp_faults;
static bool xp_coherent;
static uint8_t xp_expected[4096] __attribute__((aligned(64)));
static uint64_t xp_ns(uint64_t ticks){uint64_t ns=0;absolutetime_to_nanoseconds(ticks,&ns);return ns;}
static void xp_wake(){IOLockWakeup(gApiLock,&xp_serving,false);IOLockWakeup(gApiLock,&xp_claims,false);}
static int xp_poison()
{
    if (++xp_faults == 1)
        printf("XIGUA27 UFS parallel fault: state=%u qualified=%u doorbell=%x interrupt=%x\n",
               xp_state, xp_qualified, read32(gHost.hc, 0x58), read32(gHost.hc, 0x20));
    gHost.poisoned = true;
    gHost.ready = false;
    (void)translate(kIOReturnIOError);
    xp_wake();
    return EIO;
}
static bool xp_owned()
{
    const char *why = nullptr;
    return hostOwnedQueueReady(&why) && !(read32(gHost.hc, 0x20) & kUfsFatalStatus) &&
        !(read32(gHost.hc, 0x58) & ~xp_mask) && !read32(gHost.hc, 0x78) &&
        !read32(gHost.smmu, 0x48) && !(read32(gHost.cb, 0x58) & 0xc00001feu);
}
static bool xp_packet(XpSlot&s, x27_rom_range range, uint64_t lba, unsigned blocks){
 uint8_t*utrd=gHost.virt+s.tag*32;
 if(!xp_build(utrd,s.virt,s.phys,bool(gRootDiagnostic.cap&0x01000000),s.tag,range.first,range.count,lba,blocks))return false;
 if(xp_coherent){__asm__ volatile("dsb ishst":::"memory");}
 else{cacheCivac(utrd,64);cacheCivac(s.virt+kUcdOffset,kPrdtOffset+64);cacheCivac(s.virt+kDataOffset,blocks*4096);}
 return true;
}
static int xp_wait(XpSlot&s,unsigned bytes,uint64_t until){
 for(;;){
  uint32_t db=read32(gHost.hc,0x58),is=read32(gHost.hc,0x20);
  if((is&kUfsFatalStatus)||(db&~xp_mask))return EIO;
  if(!(db&(1u<<s.tag))){
   if(xp_coherent){__asm__ volatile("dsb ishld":::"memory");}
   else{cacheInvalidate(gHost.virt+s.tag*32,64);}
   unsigned ocs=*(volatile uint32_t*)(gHost.virt+s.tag*32+8)&255;
   if(ocs!=15){
    if(!xp_coherent)cacheInvalidate(s.virt+kUcdOffset+kRspOffset,512);
    if(!xp_response(s.virt+kUcdOffset+kRspOffset,s.tag,ocs))return EIO;
    if(!xp_coherent)cacheInvalidate(s.virt+kDataOffset,bytes);
    return 0;
   }
  }
  if(mach_absolute_time()>=until)return ETIMEDOUT;
  IODelay(2);
 }
}
static bool xp_chosen_value(DTEntry chosen, const char *name, uint32_t expected)
{
    const void *value = nullptr;
    unsigned length = 0;
    uint32_t actual;
    if (SecureDTGetProperty(chosen, name, &value, &length) != kSuccess ||
        !value || length != sizeof(actual)) return false;
    memcpy(&actual, value, sizeof(actual));
    return actual == expected;
}

static x27_rom_range xp_rom_range(unsigned slot)
{
    const auto range = x27_rom_expected.roots[slot];
    return {x27_rom_partition_first + range.first, range.count};
}

static bool xp_rom_parallel_ready()
{
    if (!x27_ufs_rom_ready()) return false;
    enum : uint32_t { undecided, disabled, sealedOnly, persistentData };
    static uint32_t selection;
    uint32_t selected = __atomic_load_n(&selection, __ATOMIC_ACQUIRE);
    if (selected == undecided) {
        DTEntry chosen;
        selected = disabled;
        if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess &&
            xp_chosen_value(chosen, "xigua27-ufs-parallel-read", 1)) {
            if (xp_chosen_value(chosen, "xigua27-ufs-rom-data", 0))
                selected = sealedOnly;
            else if (xp_chosen_value(chosen, "xigua27-ufs-rom-data", 1))
                selected = persistentData;
        }
        __atomic_store_n(&selection, selected, __ATOMIC_RELEASE);
    }
    // Keep boot and write qualification on the inherited serial queue.
    // The qualified Data writer and modem UFS readers drain claims via xp_exclusive_lock().
    return selected == sealedOnly || (selected == persistentData && xigua27_ufs_rom_data_ready());
}

static bool xp_rom_read_range(uint64_t lba, uint32_t blocks, x27_rom_range &range)
{
    if (!xp_rom_parallel_ready()) return false;
    for (unsigned slot = 0; slot < 2; ++slot) {
        range = xp_rom_range(slot);
        if (x27_rom_contains(range, lba, blocks)) return true;
    }
    if (xigua27_ufs_rom_data_ready()) {
        range = {x27_rom_partition_first + x27_rom_expected.data.first, x27_rom_expected.data.count};
        if (x27_rom_contains(range, lba, blocks)) return true;
    }
    return false;
}

static int xp_unavailable()
{
    // Only used before any parallel descriptor is submitted to the controller.
    for (auto &slot : xp_slots) {
        if (slot.prepared) (void)slot.memory->complete(kIODirectionInOut);
        if (slot.memory) slot.memory->release();
        slot = {};
    }
    xp_mask = 0;
    xp_state = 3;
    return ENOTSUP;
}

static int xp_initialize()
{
    if (xp_state) return xp_state == 2 ? 0 : ENOTSUP;
    if ((gRootDiagnostic.cap & 31) < 16 || !gQueueAdopted) return xp_unavailable();
    if (!xp_owned() || read32(gHost.hc, 0x58)) return xp_poison();

    const auto range = xp_rom_range(0);
    constexpr unsigned qualificationBlocks = XP_DATA_MAX / 4096;
    const uint64_t bulkLba = range.first + 16;
    if (!x27_rom_contains(range, bulkLba, qualificationBlocks)) return xp_unavailable();
    constexpr uint64_t allocation = (XP_DMA_BYTES + PAGE_SIZE - 1) & ~uint64_t(PAGE_SIZE - 1);
    unsigned width = (gRootDiagnostic.cap & 0x01000000) ? 36 : 32;
    for (unsigned shift = 0; shift <= 8; shift += 4) {
        const unsigned smmuWidth = ufsSmmuAddressBits((gRootDiagnostic.smmuId2 >> shift) & 15);
        if (!smmuWidth) return xp_unavailable();
        if (smmuWidth < width) width = smmuWidth;
    }
    const uint64_t limit = UINT64_C(1) << width;
    for (unsigned i = 0; i < 8; ++i) {
        auto &slot = xp_slots[i];
        slot.tag = 2 + i * 2;
        const IOOptionBits options = IOOptionBits(kIODirectionInOut) |
            IOOptionBits(kIOMemoryHostPhysicallyContiguous) | IOOptionBits(kIOMemoryMapperNone);
        slot.memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, allocation, limit - 1);
        if (!slot.memory || slot.memory->prepare(kIODirectionInOut) != kIOReturnSuccess)
            return xp_unavailable();
        slot.prepared = true;
        slot.virt = static_cast<uint8_t *>(slot.memory->getBytesNoCopy());
        IOByteCount contiguous = 0;
        slot.phys = slot.memory->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
        const auto virt = reinterpret_cast<uintptr_t>(slot.virt);
        if (!virt || !slot.phys || (virt & (PAGE_SIZE - 1)) || (slot.phys & (PAGE_SIZE - 1)) ||
            virt > UINTPTR_MAX - allocation || contiguous < allocation ||
            slot.phys >= limit || allocation > limit - slot.phys ||
            (slot.phys < gHost.phys + gHostAllocationBytes && gHost.phys < slot.phys + allocation))
            return xp_unavailable();
        for (uint64_t offset = 0; offset < allocation; offset += PAGE_SIZE) {
            const ppnum_t page = pmap_find_phys(kernel_pmap, virt + offset);
            if (!page || (uint64_t(page) << PAGE_SHIFT) != slot.phys + offset ||
                (pmap_cache_attributes(page) & VM_WIMG_MASK) != VM_WIMG_DEFAULT)
                return xp_unavailable();
        }
        for (unsigned j = 0; j < i; ++j)
            if (slot.phys < xp_slots[j].phys + allocation && xp_slots[j].phys < slot.phys + allocation)
                return xp_unavailable();
        bzero(slot.virt, XP_DMA_BYTES);
        cacheCivac(slot.virt, XP_DMA_BYTES);
        xp_mask |= 1u << slot.tag;
    }
    auto *expected = static_cast<uint8_t *>(IOMallocData(XP_DATA_MAX));
    if (!expected) return xp_unavailable();

    // Only READ(10) commands target the sealed OS slice during qualification.
    // Prove all eight tags and then the four-PRDT path against slot zero.
    xp_state = 1;
    bool good = hostRead4k(0, range.first, 1, xp_expected) == kIOReturnSuccess;
    for (auto &slot : xp_slots)
        good = good && xp_packet(slot, range, range.first, 1);
    uint64_t until = 0;
    if (good && xp_owned() && !read32(gHost.hc, 0x58)) {
        clock_interval_to_deadline(1000, kMillisecondScale, &until);
        hostWrite(0x58, xp_mask);
        for (auto &slot : xp_slots) {
            if (xp_wait(slot, 4096, until) || memcmp(xp_expected, slot.virt + kDataOffset, 4096)) {
                good = false;
                break;
            }
            ++xp_qualified;
        }
    } else {
        good = false;
    }
    for (unsigned offset = 0; offset < XP_DATA_MAX && good; offset += 131072)
        good = hostRead4k(0, bulkLba + offset / 4096, 32, expected + offset) == kIOReturnSuccess;
    // Hardware IO-coherency proof: dirty every cache line of slot 0's 256 KiB payload
    // without cleaning, run the 4-PRDT DMA read with barriers only, and memcmp all 256 KiB.
    unsigned wantCoherent = 1;
    PE_parse_boot_argn("x27-ufs-coherent", &wantCoherent, sizeof(wantCoherent));
    xp_coherent = false;
    if (good && wantCoherent && xp_owned() && !read32(gHost.hc, 0x58)) {
        memset(xp_slots[0].virt + kDataOffset, 0x5a, XP_DATA_MAX);
        xp_coherent = true;
        if (xp_packet(xp_slots[0], range, bulkLba, qualificationBlocks)) {
            clock_interval_to_deadline(1000, kMillisecondScale, &until);
            hostWrite(0x58, 1u << xp_slots[0].tag);
            const bool cohOk = !xp_wait(xp_slots[0], XP_DATA_MAX, until) &&
                !memcmp(expected, xp_slots[0].virt + kDataOffset, XP_DATA_MAX);
            if (!cohOk) {
                xp_coherent = false;
                cacheCivac(xp_slots[0].virt, XP_DMA_BYTES);
            }
        } else {
            xp_coherent = false;
        }
    }
    if (!xp_coherent) {
        good = good && xp_packet(xp_slots[0], range, bulkLba, qualificationBlocks);
        if (good && xp_owned() && !read32(gHost.hc, 0x58)) {
            clock_interval_to_deadline(1000, kMillisecondScale, &until);
            hostWrite(0x58, 1u << xp_slots[0].tag);
            good = !xp_wait(xp_slots[0], XP_DATA_MAX, until) &&
                !memcmp(expected, xp_slots[0].virt + kDataOffset, XP_DATA_MAX);
        } else {
            good = false;
        }
    }
    IOFreeData(expected, XP_DATA_MAX);
    if (!good || read32(gHost.hc, 0x58) || !xp_owned()) return xp_poison();
    xp_state = 2;
    printf("XIGUA27 UFS parallel: 8-slot read queue ready mask=0x%x qualified=%u coherent=%u\n",
           xp_mask, xp_qualified, unsigned(xp_coherent));
    return 0;
}
static void xp_exclusive_lock(){
 IOLockLock(gApiLock);++xp_writers;
 while(xp_claims&&!gHost.poisoned)IOLockSleep(gApiLock,&xp_claims,THREAD_UNINT);
}
static void xp_exclusive_unlock(){--xp_writers;xp_wake();IOLockUnlock(gApiLock);}
static int xp_read_chunk(x27_rom_range range, uint64_t lba, unsigned bytes, void *destination)
{
    const uint64_t requested = mach_absolute_time();
    IOLockLock(gApiLock);
    if (requireReady() || !xp_rom_parallel_ready()) {
        IOLockUnlock(gApiLock);
        return EIO;
    }
    const int initialized = xp_initialize();
    if (initialized) {
        IOLockUnlock(gApiLock);
        return initialized;
    }
    if (xp_ticket == UINT64_MAX) {
        IOLockUnlock(gApiLock);
        return EOVERFLOW;
    }

    const uint64_t ticket = xp_ticket++;
    XpSlot *slot = nullptr;
    while (!gHost.poisoned && !slot) {
        if (!xp_writers && ticket == xp_serving) {
            if (!xp_rom_parallel_ready()) {
                ++xp_serving;
                xp_wake();
                break;
            }
            for (auto &candidate : xp_slots) {
                if (!candidate.held) {
                    slot = &candidate;
                    break;
                }
            }
        }
        if (!slot) IOLockSleep(gApiLock, &xp_serving, THREAD_UNINT);
    }
    if (!slot) {
        IOLockUnlock(gApiLock);
        return EIO;
    }
    slot->held = true;
    ++xp_claims;
    ++xp_serving;
    const uint64_t queued = xp_ns(mach_absolute_time() - requested);
    xp_wait_ns += queued;
    if (queued > xp_wait_max) xp_wait_max = queued;
    xp_wake();
    IOLockUnlock(gApiLock);

    // A claim covers descriptor preparation, the device wait and the final CPU copy.
    const bool prepared = xp_packet(*slot, range, lba, bytes / 4096);
    IOLockLock(gApiLock);
    int error = 0;
    if (!prepared || !xp_owned() || (read32(gHost.hc, 0x58) & (1u << slot->tag))) {
        error = xp_poison();
    } else if (!x27_ufs_rom_ready()) {
        error = EIO;
    } else {
        uint64_t until;
        clock_interval_to_deadline(1000, kMillisecondScale, &until);
        hostWrite(0x58, 1u << slot->tag);
        const unsigned active = __builtin_popcount(read32(gHost.hc, 0x58) & xp_mask);
        if (active > xp_peak) xp_peak = active;
        IOLockUnlock(gApiLock);

        error = xp_wait(*slot, bytes, until);
        if (!error) memcpy(destination, slot->virt + kDataOffset, bytes);
        IOLockLock(gApiLock);
        if (error || !xp_owned()) {
            error = xp_poison();
        } else {
            ++xp_commands;
            xp_bytes += bytes;
        }
    }
    slot->held = false;
    --xp_claims;
    xp_wake();
    IOLockUnlock(gApiLock);
    return error;
}
