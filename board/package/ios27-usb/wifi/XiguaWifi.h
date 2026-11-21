/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
int xigua_wifi_parse_arg(const char *, void *, int);
int xigua_wifi_firmware(const char *, const uint8_t **, size_t *);
int xigua_wifi_dma_prepare(void);
int xigua_wifi_mac(uint8_t address[6]);
int xigua_wifi_test_file(const uint8_t **, size_t *);
void xigua_wifi_forget_test_file(void);
void xigua_wifi_log(int, const char *);
void xigua_wifi_start(void);
void xigua_wifi_log_start(void);
unsigned xigua_wifi_snapshot(char *, unsigned);
void xigua_wifi_process_census(void);
#ifdef __cplusplus
}
#endif
