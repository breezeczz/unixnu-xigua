// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace xigua_wifi {

constexpr size_t kAssociateSize16 = 0x250;
constexpr size_t kAssociateSize27 = 0x290;

struct Association {
  uint8_t ssid[32];
  uint8_t bssid[6];
  char key[65];
  uint32_t ssid_length;
  uint32_t key_length;
  uint32_t key_cipher;
  bool has_bssid;
};

// 24A446 IO80211 __performAssociation writes request 20 with a 0x290
// byte payload. The original 0x250 byte request remains supported.
inline bool decodeAssociation(const uint8_t *wire, size_t size, Association &result)
{
  const bool modern = size == kAssociateSize27;
  if (!modern && size != kAssociateSize16) {
    return false;
  }
  const size_t ssid_length_offset = modern ? 0x10 : 0x0c;
  const size_t ssid_offset = modern ? 0x14 : 0x10;
  const size_t bssid_offset = modern ? 0x34 : 0x30;
  const size_t key_length_offset = modern ? 0x40 : 0x3c;
  const size_t key_offset = modern ? 0x4c : 0x48;
  uint32_t ssid_length, key_length, cipher;
  memcpy(&ssid_length, wire + ssid_length_offset, sizeof ssid_length);
  memcpy(&key_length, wire + key_length_offset, sizeof key_length);
  memcpy(&cipher, wire + key_length_offset + sizeof key_length, sizeof cipher);
  if (ssid_length == 0 || ssid_length > sizeof result.ssid || key_length > 64) {
    return false;
  }
  if (modern && cipher == 10 && key_length != 0 &&
      (key_length < 8 || key_length > 63)) {
    return false;
  }

  memcpy(result.ssid, wire + ssid_offset, ssid_length);
  memcpy(result.bssid, wire + bssid_offset, sizeof result.bssid);
  result.ssid_length = ssid_length;
  result.key_length = key_length;
  result.key_cipher = cipher;
  result.has_bssid = false;
  for (uint8_t octet : result.bssid) {
    result.has_bssid |= octet != 0;
  }
  if (key_length == 32 && cipher == 6) {
    // The radio takes a pre-derived WPA2 PMK as 64 hex digits.
    static constexpr char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < key_length; ++i) {
      const uint8_t octet = wire[key_offset + i];
      result.key[2 * i] = hex[octet >> 4];
      result.key[2 * i + 1] = hex[octet & 15];
    }
    result.key_length = 64;
  } else {
    memcpy(result.key, wire + key_offset, key_length);
  }
  result.key[result.key_length] = '\0';
  return true;
}

}  // namespace xigua_wifi
