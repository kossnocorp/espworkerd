// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "board_id.h"

#include <esp_mac.h>
#include <sdkconfig.h>

#include <cctype>
#include <cstdio>
#include <cstring>

namespace workerd::esp32 {

namespace {

constexpr const char* kProduct = "espworkerd";

struct BoardIdentity {
  char series[8] = {};
  char chip[16] = {};
  char family[24] = {};
  char suffix[8] = {};
  char id[40] = {};
  // Wi-Fi SSIDs are capped at 32 bytes; the longest real value ("espworkerd-s3-setup-xxxx") is 24.
  char ssid[48] = {};

  BoardIdentity() {
    // CONFIG_IDF_TARGET is "esp32", "esp32s3", "esp32c3", "esp32c6", ...
    const char* target = CONFIG_IDF_TARGET;
    const char* rest = (std::strncmp(target, "esp32", 5) == 0) ? target + 5 : target;
    std::snprintf(series, sizeof(series), "%s", rest);

    std::snprintf(chip, sizeof(chip), "ESP32");
    if (series[0] != '\0') {
      size_t n = std::strlen(chip);
      chip[n++] = '-';
      for (size_t i = 0; series[i] != '\0' && n + 1 < sizeof(chip); ++i) {
        chip[n++] = static_cast<char>(std::toupper(static_cast<unsigned char>(series[i])));
      }
      chip[n] = '\0';
    }

    if (series[0] != '\0') {
      std::snprintf(family, sizeof(family), "%s-%s", kProduct, series);
    } else {
      std::snprintf(family, sizeof(family), "%s", kProduct);
    }

    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_BASE);
    std::snprintf(suffix, sizeof(suffix), "%02x%02x", mac[4], mac[5]);
    std::snprintf(id, sizeof(id), "%s-%s", family, suffix);
    std::snprintf(ssid, sizeof(ssid), "%s-setup-%s", family, suffix);
  }
};

const BoardIdentity& identity() {
  static const BoardIdentity instance;
  return instance;
}

}  // namespace

const char* boardSeries() {
  return identity().series;
}
const char* chipName() {
  return identity().chip;
}
const char* boardFamily() {
  return identity().family;
}
const char* boardSuffix() {
  return identity().suffix;
}
const char* boardId() {
  return identity().id;
}
const char* setupSsid() {
  return identity().ssid;
}

}  // namespace workerd::esp32
