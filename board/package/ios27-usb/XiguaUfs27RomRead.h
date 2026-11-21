/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
int x27_ufs_rom_selected(void);
int x27_ufs_rom_ready(void);
int x27_ufs_rom_root_matches(unsigned slot, uint64_t blocks, const uint8_t digest[32]);
int x27_ufs_rom_partition_matches(unsigned slot, uint32_t id, uint64_t base, uint64_t bytes, const char *guid);
int x27_ufs_rom_data_volume_matches(const char *uuid);
int x27_ufs_rom_contains_data(uint64_t block, uint64_t count);
int32_t x27_ufs_rom_open(void);
int32_t x27_ufs_rom_read_root(unsigned slot, uint64_t block, uint32_t count, void *out);
int32_t x27_ufs_rom_read(uint64_t block, uint32_t count, void *out, uint32_t bytes);
#ifdef __cplusplus
}
#endif
