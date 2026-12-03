/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/types.h>
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/random.h>
#ifdef XIGUA27_KEYSTORE_UFS_ROM
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#endif
#ifndef XIGUA27_KEYSTORE_DATA_UUID
#error "Bind the state provider to the selected Data volume"
#endif
extern "C" {
extern volatile int native_owner_root_accepted, native_owner_cache_stage, native_owner_cache_status;
extern volatile int native_owner_cache_authorized, native_owner_cache_root_recheck;
extern volatile int native_owner_data_stage, native_owner_data_status;
extern volatile dev_t native_owner_data_device;
extern uint32_t system_inshutdown;
int native_ram_block_volume_device(const char *, dev_t *, char *, size_t);
#ifdef XIGUA27_KEYSTORE_UFS_ROM
int xigua27_ufs_rom_data_selected(void);
int xigua27_ufs_rom_data_ready(void);
int xigua27_verified_rom_data_device(const char *, dev_t *, char *, size_t);
#endif
IOService *native_keyevents_allocate(void);
int xigua27_keystore_start(void);
volatile uint32_t xigua27_keystore_stage, xigua27_keystore_opens, xigua27_keystore_refusals;
volatile int xigua27_keystore_result;
}
namespace {
uint8_t bootIdentity[32];
bool persistentIdentity;
uint32_t active, started, completed;
IOService *retainedService;
bool rootReady()
{
    return native_owner_root_accepted == 1 && native_owner_cache_stage == 6 &&
        !native_owner_cache_status && native_owner_cache_authorized == 1 &&
        native_owner_cache_root_recheck == 1 && native_owner_data_stage == 4 &&
        !native_owner_data_status && !__atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE);
}
bool selectedMode()
{
    unsigned state = 0, scope = 0, lock = 0, persist = 0;
    return PE_parse_boot_argn("sheng-aks", &state, sizeof state) && state == 1 &&
        PE_parse_boot_argn("xigua27-ephemeral-keystore", &scope, sizeof scope) && scope == 1 &&
        PE_parse_boot_argn("sheng-aks-sls", &lock, sizeof lock) && lock == 3 &&
        (!PE_parse_boot_argn("sheng-data-persist", &persist, sizeof persist) || !persist);
}
bool selectedData()
{
    DTEntry node = nullptr;
    const void *value = nullptr;
    unsigned size = 0;
    uint32_t noSep = 0;
    if (SecureDTLookupEntry(nullptr, "/filesystems", &node) != kSuccess ||
        SecureDTGetProperty(node, "DoNotUseSEP", &value, &size) != kSuccess || size != 4 || !value)
        return false;
    memcpy(&noSep, value, 4);
    if (noSep != 1) return false;
    dev_t device = NODEV;
    char path[64] = {};
#ifdef XIGUA27_KEYSTORE_UFS_ROM
    if (xigua27_ufs_rom_data_selected()) {
        return xigua27_ufs_rom_data_ready() &&
            xigua27_verified_rom_data_device(XIGUA27_KEYSTORE_DATA_UUID, &device, path, sizeof path) &&
            device != NODEV && device == native_owner_data_device;
    }
#endif
    return native_ram_block_volume_device(XIGUA27_KEYSTORE_DATA_UUID, &device, path, sizeof path) &&
        device != NODEV && device == native_owner_data_device;
}
#ifdef XIGUA27_KEYSTORE_UFS_ROM
bool persistenceSelected()
{
    DTEntry chosen = nullptr;
    const void *value = nullptr;
    unsigned size = 0;
    uint32_t enable = 0;
    if (!xigua27_ufs_rom_data_selected() ||
        SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-aks-data-identity", &value, &size) != kSuccess ||
        size != sizeof(enable) || !value) return false;
    memcpy(&enable, value, sizeof(enable));
    return enable == 1;
}

int transferIdentity(vnode_t file, vfs_context_t context, bool create)
{
    vnode_t device = vfs_devvp(vnode_mount(file));
    const bool selected = device && vnode_specrdev(device) == native_owner_data_device;
    if (device) vnode_put(device);
    if (!selected || vnode_vtype(file) != VREG) return EXDEV;
    struct vnode_attr attributes;
    VATTR_INIT(&attributes);
    VATTR_WANTED(&attributes, va_uid);
    VATTR_WANTED(&attributes, va_mode);
    VATTR_WANTED(&attributes, va_nlink);
    VATTR_WANTED(&attributes, va_data_size);
    int error = vnode_getattr(file, &attributes, context);
    if (error) return error;
    if (!VATTR_IS_SUPPORTED(&attributes, va_uid) || !VATTR_IS_SUPPORTED(&attributes, va_mode) ||
        !VATTR_IS_SUPPORTED(&attributes, va_nlink) || !VATTR_IS_SUPPORTED(&attributes, va_data_size) ||
        attributes.va_uid != 0 || (attributes.va_mode & 07777) != 0600 || attributes.va_nlink != 1) return EAUTH;
    if (!create && attributes.va_data_size == 0) return ENODATA;
    if (attributes.va_data_size != (create ? 0 : sizeof(bootIdentity))) return EAUTH;
    if (create) read_random(bootIdentity, sizeof(bootIdentity));
    int residual = 0;
    error = vn_rdwr(create ? UIO_WRITE : UIO_READ, file, reinterpret_cast<char *>(bootIdentity),
                    sizeof(bootIdentity), 0, UIO_SYSSPACE, create ? IO_UNIT : 0,
                    vfs_context_ucred(context), &residual, vfs_context_proc(context));
    if (!error && residual) error = EIO;
    if (!error && create) error = VNOP_FSYNC(file, MNT_WAIT, context);
    return error;
}

int loadOrCreateIdentity(bool allowCreate)
{
    static constexpr char path[] = "/private/var/.unixnu-aks-identity-v1";
    vfs_context_t context = vfs_context_kernel();
    vnode_t file = nullptr;
    int mode = FREAD;
    printf("XIGUA27 AKS: opening Data identity\n");
    int error = vnode_open(path, mode | O_NONBLOCK, 0,
                           VNODE_LOOKUP_NOFOLLOW_ANY, &file, context);
    if (error == ENOENT && allowCreate) {
        mode = FWRITE;
        error = vnode_open(path, mode | O_CREAT | O_EXCL | O_NONBLOCK, 0600,
                           VNODE_LOOKUP_NOFOLLOW_ANY, &file, context);
        if (error == EEXIST) {
            mode = FREAD;
            error = vnode_open(path, mode | O_NONBLOCK, 0,
                               VNODE_LOOKUP_NOFOLLOW_ANY, &file, context);
        }
    }
    if (error) {
        printf("XIGUA27 AKS: Data identity open result=%d\n", error);
        return error;
    }
    printf("XIGUA27 AKS: Data identity open mode=%s\n", mode == FWRITE ? "create" : "load");
    error = transferIdentity(file, context, mode == FWRITE);
    int closeError = vnode_close(file, mode, context);
    // A reset can leave the exclusively created inode before its atomic write.
    if (error == ENODATA && mode == FREAD && !closeError && allowCreate) {
        mode = FWRITE;
        error = vnode_open(path, mode | O_NONBLOCK, 0,
                           VNODE_LOOKUP_NOFOLLOW_ANY, &file, context);
        if (error) return error;
        error = transferIdentity(file, context, true);
        closeError = vnode_close(file, mode, context);
    }
    if (!error) error = closeError;
    if (!error && mode == FWRITE) {
        vnode_t directory = nullptr;
        error = vnode_lookup("/private/var", VNODE_LOOKUP_NOFOLLOW_ANY, &directory, context);
        if (!error) {
            error = VNOP_FSYNC(directory, MNT_WAIT, context);
            vnode_put(directory);
        }
    }
    printf("XIGUA27 AKS: Data identity %s result=%d\n", mode == FWRITE ? "create" : "load", error);
    return error;
}
#endif
}
extern "C" bool native_aks_state_enabled(void)
{
#ifdef XIGUA27_KEYSTORE_UFS_ROM
    if (xigua27_ufs_rom_data_selected() && !xigua27_ufs_rom_data_ready()) return false;
#endif
    return __atomic_load_n(&active, __ATOMIC_ACQUIRE) && rootReady();
}
extern "C" uint32_t native_aks_lock_state(void) { return 3; } // Selected RAM fixture has no passcode.
extern "C" size_t native_aks_device_id(uint8_t *out, size_t capacity)
{
    if (!native_aks_state_enabled() || !out || capacity < sizeof bootIdentity) return 0;
    memcpy(out, bootIdentity, sizeof bootIdentity);
    return sizeof bootIdentity;
}
extern "C" void native_keyevents_open_refused(void)
{
    __atomic_fetch_add(&xigua27_keystore_refusals, 1u, __ATOMIC_RELAXED);
}
extern "C" void native_aks_opened(void)
{
    uint32_t n = __atomic_add_fetch(&xigua27_keystore_opens, 1u, __ATOMIC_RELAXED);
    if (n <= 8) IOLog("XIGUA27 AKS: real user-client open count=%u\n", n);
}
extern "C" void native_aks_call(uint32_t selector, int32_t result)
{
#ifdef XIGUA27_KEYSTORE_TRACE_WRAPPING
    if (selector == 10 || selector == 11 || selector == 23 || selector == 107) {
        static uint32_t wrappingCalls;
        const uint32_t call = __atomic_fetch_add(&wrappingCalls, 1u, __ATOMIC_RELAXED);
        if (call < 192) IOLog("XIGUA27 AKS: keychain selector=%u result=0x%x\n", selector, unsigned(result));
    }
#endif
    static uint32_t calls;
    uint32_t n = __atomic_add_fetch(&calls, 1u, __ATOMIC_RELAXED);
    if (n <= 32) IOLog("XIGUA27 AKS: selector=%u result=0x%x\n", selector, unsigned(result));
}
extern "C" int xigua27_keystore_start(void)
{
    uint32_t zero = 0;
    if (!__atomic_compare_exchange_n(&started, &zero, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        uint64_t deadline;
        clock_interval_to_deadline(2, NSEC_PER_SEC, &deadline);
        while (!__atomic_load_n(&completed, __ATOMIC_ACQUIRE)) {
            if (mach_absolute_time() >= deadline) return ETIMEDOUT;
            IOSleep(1);
        }
        return xigua27_keystore_result;
    }
    xigua27_keystore_stage = 1;
    int result = EPERM;
    if (!selectedMode() || !rootReady() || !selectedData()) goto done;
#ifdef XIGUA27_KEYSTORE_UFS_ROM
    if (xigua27_ufs_rom_data_selected()) {
        const bool wantCreate = persistenceSelected();
        result = loadOrCreateIdentity(wantCreate);
        if (result) {
            memset(bootIdentity, 0, sizeof(bootIdentity));
            if (wantCreate || result != ENOENT)
                printf("XIGUA27 AKS: using per-boot identity after Data identity error=%d\n", result);
        } else {
            persistentIdentity = true;
        }
    }
#endif
    if (!persistentIdentity) read_random(bootIdentity, sizeof(bootIdentity));
    __atomic_store_n(&active, 1u, __ATOMIC_RELEASE);
    xigua27_keystore_stage = 2;
    {
        IOService *parent = IOService::getResourceService();
        retainedService = native_keyevents_allocate();
        if (!parent || !retainedService || !retainedService->init() ||
            !retainedService->attach(parent) || !retainedService->start(parent)) {
            __atomic_store_n(&active, 0u, __ATOMIC_RELEASE);
            memset(bootIdentity, 0, sizeof bootIdentity);
            result = EIO; // Partial service ownership remains retained until reset.
            goto done;
        }
    }
    result = 0;
done:
    xigua27_keystore_result = result;
    xigua27_keystore_stage = result ? 0xdead : 3;
    __atomic_store_n(&completed, 1u, __ATOMIC_RELEASE);
#ifdef XIGUA27_KEYSTORE_UFS_ROM
    if (xigua27_ufs_rom_data_selected()) {
        if (persistentIdentity)
            IOLog("XIGUA27 AKS: stage=%u result=0x%x scope=UFS-Data persistent software-only\n",
                  xigua27_keystore_stage, unsigned(result));
        else
            IOLog("XIGUA27 AKS: stage=%u result=0x%x scope=UFS-Data per-boot software-only\n",
                  xigua27_keystore_stage, unsigned(result));
        return result;
    }
#endif
    IOLog("XIGUA27 AKS: stage=%u result=0x%x scope=volatile-RAM software-only\n",
          xigua27_keystore_stage, unsigned(result));
    return result;
}

extern "C" void xigua27_gpu_start_async(void);
extern "C" volatile uint32_t xigua27_gpu_startup_stage;
extern "C" volatile uint32_t xigua27_display_startup_stage;

extern "C" int xigua27_keystore_start_prelaunchd(void)
{
    const int result = xigua27_keystore_start();
    if (result) return result;
    if (retainedService->waitQuiet(UINT64_C(2000000000)) != kIOReturnSuccess) return ETIMEDOUT;
    unsigned gpu_on = 0, disp_on = 0;
    if (PE_parse_boot_argn("xigua27-gpu-start", &gpu_on, sizeof(gpu_on)) && gpu_on == 1 &&
        PE_parse_boot_argn("xigua27-display-start", &disp_on, sizeof(disp_on)) && disp_on == 1) {
        xigua27_gpu_start_async();
        uint64_t deadline;
        clock_interval_to_deadline(8, NSEC_PER_SEC, &deadline);
        while (__atomic_load_n(&xigua27_display_startup_stage, __ATOMIC_ACQUIRE) < 3 &&
               __atomic_load_n(&xigua27_gpu_startup_stage, __ATOMIC_ACQUIRE) < 3 &&
               mach_absolute_time() < deadline &&
               !__atomic_load_n(&system_inshutdown, __ATOMIC_ACQUIRE)) {
            IOSleep(10);
        }
        IOLog("XIGUA27 PRELAUNCHD: gpu_stage=%u display_stage=%u\n",
              xigua27_gpu_startup_stage, xigua27_display_startup_stage);
    }
    return 0;
}
