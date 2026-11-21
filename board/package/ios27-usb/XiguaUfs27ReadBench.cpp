/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include "XiguaUfs27.h"
#include "XiguaUfs27RomPolicy.h"
#include "XiguaUfs27RomIdentity.h"
#include "XiguaUfs27RomRead.h"
#include "XiguaUfs27BenchWorkload.h"

extern "C" {
void kx_qsort(void *, size_t, size_t, int (*)(const void *, const void *));
void xigua27_ufs_read_benchmark_start(void);
int xigua_ufs_parallel_snapshot(uint64_t *, uint32_t);
}

namespace {
constexpr unsigned maxWorkers = 8;
constexpr unsigned maxOperations = 8192;
struct Workload {
    unsigned block, operations, workers;
    bool random;
};
constexpr Workload workloads[] = {
    {131072, 2048, 1, false}, {1048576, 512, 1, false},
    {4096, 8192, 1, true}, {4096, 8192, 8, true},
};
struct Case;
struct Job {
    Case *test;
    unsigned char *buffer;
    unsigned index, completed, checksum;
    uint64_t finished, fingerprint;
    int error;
};
struct Case {
    Workload work;
    bool verified;
    unsigned go, ready, done;
    uint64_t deadline;
    uint64_t latency[maxOperations];
    Job jobs[maxWorkers];
};
unsigned claimed;

uint64_t nowNs()
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

void finish()
{
    thread_terminate(current_thread());
    thread_block(THREAD_CONTINUE_NULL);
}

void reader(void *context, wait_result_t)
{
    auto &job = *static_cast<Job *>(context);
    auto &test = *job.test;
    const auto &work = test.work;
    __atomic_add_fetch(&test.ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&test.go, __ATOMIC_ACQUIRE)) {
        if (assert_wait(&test.go, THREAD_UNINT) == THREAD_WAITING) {
            if (__atomic_load_n(&test.go, __ATOMIC_ACQUIRE)) clear_wait(current_thread(), THREAD_AWAKENED);
            thread_block(THREAD_CONTINUE_NULL);
        }
    }
    const unsigned count = work.operations / work.workers;
    const unsigned blocks = work.block / X27_ROM_BLOCK_BYTES;
    uint64_t seed = X27_UB_SEED + job.index;
    job.fingerprint = X27_UB_FINGERPRINT ^ job.index;
    for (unsigned i = 0; i < count; ++i) {
        if (mach_absolute_time() >= test.deadline) { job.error = ETIMEDOUT; break; }
        const uint64_t offset = x27_ub_position(&seed, work.block, i, work.workers, job.index, work.random);
        const uint64_t relative = offset / X27_ROM_BLOCK_BYTES;
        const uint64_t absolute = x27_rom_partition_first + x27_rom_expected.roots[0].first + relative;
        const uint64_t start = nowNs();
        const int status = test.verified ? x27_ufs_rom_read_root(0, relative, blocks, job.buffer) :
            xigua27_ufs_read4k(absolute, blocks, job.buffer, work.block);
        test.latency[job.index * count + i] = nowNs() - start;
        if (status) { job.error = status; break; }
        job.checksum ^= job.buffer[0] + job.buffer[work.block - 1];
        job.fingerprint = x27_ub_fingerprint(job.fingerprint, offset, job.buffer, work.block);
        ++job.completed;
    }
    job.finished = nowNs();
    __atomic_add_fetch(&test.done, 1, __ATOMIC_ACQ_REL);
    finish();
}

int compare(const void *a, const void *b)
{
    const auto x = *static_cast<const uint64_t *>(a), y = *static_cast<const uint64_t *>(b);
    return (x > y) - (x < y);
}

int runCase(Case &test, unsigned index, bool verified, uint64_t deadline)
{
    test.work = workloads[index];
    const auto &work = test.work;
    test.verified = verified;
    test.go = test.ready = test.done = 0;
    test.deadline = deadline;
    unsigned started = 0;
    int error = 0;
    for (; started < work.workers; ++started) {
        auto &job = test.jobs[started];
        job = {};
        job.test = &test;
        job.index = started;
        job.buffer = static_cast<unsigned char *>(IOMallocData(work.block));
        thread_t thread = THREAD_NULL;
        if (!job.buffer || kernel_thread_start(reader, &job, &thread) != KERN_SUCCESS) {
            if (job.buffer) IOFreeData(job.buffer, work.block);
            error = ENOMEM;
            break;
        }
        thread_deallocate(thread);
    }
    while (__atomic_load_n(&test.ready, __ATOMIC_ACQUIRE) < started && mach_absolute_time() < deadline) IOSleep(1);
    if (error) test.deadline = mach_absolute_time();
    const uint64_t start = nowNs();
    __atomic_store_n(&test.go, 1, __ATOMIC_RELEASE);
    thread_wakeup(&test.go);
    while (__atomic_load_n(&test.done, __ATOMIC_ACQUIRE) < started) IOSleep(1);
    uint64_t end = start, fingerprint = 0;
    unsigned completed = 0, checksum = 0;
    for (unsigned i = 0; i < started; ++i) {
        auto &job = test.jobs[i];
        if (job.finished > end) end = job.finished;
        if (!error && job.error) error = job.error;
        completed += job.completed;
        checksum ^= job.checksum;
        fingerprint ^= job.fingerprint;
        IOFreeData(job.buffer, work.block);
    }
    if (!error && completed != work.operations) error = EIO;
    uint64_t p50 = 0, p95 = 0, p99 = 0, maximum = 0;
    if (!error) {
        kx_qsort(test.latency, work.operations, sizeof(test.latency[0]), compare);
        p50 = test.latency[work.operations / 2];
        p95 = test.latency[work.operations * 95 / 100];
        p99 = test.latency[work.operations * 99 / 100];
        maximum = test.latency[work.operations - 1];
    }
    printf("X27UB case %u %u %u %u %u %u %d %llu %llu %llu %llu %llu %u %016llx\n",
           unsigned(verified), index, work.block, work.workers, work.operations, completed, error,
           (unsigned long long)(end - start), (unsigned long long)p50, (unsigned long long)p95,
           (unsigned long long)p99, (unsigned long long)maximum, checksum, (unsigned long long)fingerprint);
    return error;
}

void benchmark(void *, wait_result_t)
{
    auto *test = static_cast<Case *>(IOMallocData(sizeof(Case)));
    int error = test ? 0 : ENOMEM;
    uint64_t deadline;
    clock_interval_to_deadline(40, NSEC_PER_SEC, &deadline);
    printf("X27UB begin %llu %llu %llu\n", (unsigned long long)x27_rom_partition_first,
           (unsigned long long)x27_rom_expected.roots[0].first, (unsigned long long)X27_UB_WINDOW);
    for (unsigned mode = 0; mode < 2 && !error; ++mode)
        for (unsigned i = 0; i < sizeof(workloads) / sizeof(workloads[0]) && !error; ++i)
            error = runCase(*test, i, mode != 0, deadline);
    uint64_t slots[10] = {};
    const int snapshot = xigua_ufs_parallel_snapshot(slots, sizeof(slots));
    printf("X27UB slots %d %llu %llu %llu %llu %llu %llu %llu\n", snapshot,
           (unsigned long long)slots[0], (unsigned long long)slots[1],
           (unsigned long long)slots[2], (unsigned long long)slots[3],
           (unsigned long long)slots[4], (unsigned long long)slots[8],
           (unsigned long long)slots[9]);
    printf("X27UB end %d\n", error);
    if (test) IOFreeData(test, sizeof(Case));
    finish();
}
}

extern "C" void xigua27_ufs_read_benchmark_start(void)
{
    DTEntry chosen;
    const void *value = nullptr;
    unsigned length = 0;
    uint32_t selected;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "xigua27-ufs-read-bench", &value, &length) != kSuccess ||
        !value || length != sizeof(selected)) return;
    memcpy(&selected, value, sizeof(selected));
    if (selected != 1 || SecureDTGetProperty(chosen, "xigua27-ufs-rom-data", &value, &length) != kSuccess ||
        !value || length != sizeof(selected)) return;
    memcpy(&selected, value, sizeof(selected));
    if (selected || !x27_ufs_rom_ready() ||
        X27_UB_OFFSET + X27_UB_WINDOW > x27_rom_expected.roots[0].count * X27_ROM_BLOCK_BYTES ||
        __atomic_exchange_n(&claimed, 1, __ATOMIC_ACQ_REL)) return;
    thread_t thread = THREAD_NULL;
    const int error = kernel_thread_start(benchmark, nullptr, &thread);
    if (error) printf("X27UB end %d\n", error);
    else thread_deallocate(thread);
}
