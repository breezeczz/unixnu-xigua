/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define XIGUA27_UFS_ABI 1u
#define XIGUA27_UFS_BLOCK_BYTES 4096u
#define XIGUA27_UFS_MAX_READ_BLOCKS 256u
struct xigua27_ufs_capacity {
    uint32_t abi_version, struct_bytes;
    uint64_t blocks;
    uint32_t block_bytes, max_read_blocks;
};
int32_t xigua27_ufs_initialize_readonly(uint32_t);
int32_t xigua27_ufs_capacity(struct xigua27_ufs_capacity *);
int32_t xigua27_ufs_read4k(uint64_t, uint32_t, void *, uint32_t);
/* Only present in the separate ROM write composition. All addresses below
 * are relative to the verified 128 GiB image. */
int32_t xigua27_ufs_rom_qualify_data(void);
int32_t xigua27_ufs_rom_data_write(uint64_t, uint32_t, const void *, uint32_t);
int32_t xigua27_ufs_rom_data_sync(void);
int xigua27_ufs_rom_data_selected(void);
int xigua27_ufs_rom_data_ready(void);
struct xigua27_ufs_read_counters {
    uint64_t requests, completed_blocks, failures;
};
void xigua27_ufs_block_get_stats(struct xigua27_ufs_read_counters *);
int32_t xigua27_ufs_publish_readonly(uint32_t);
void xigua27_ufs_publication_report(void);
#ifdef __cplusplus
}
#endif
