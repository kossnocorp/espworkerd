// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Board identity derived from the chip series (CONFIG_IDF_TARGET) and the factory base MAC.
//
//   boardSeries()  "s3"                        chip series suffix ("" on the original ESP32)
//   chipName()     "ESP32-S3"                  human-readable chip name
//   boardFamily()  "espworkerd-s3"             build/firmware identifier
//   boardSuffix()  "cf94"                      last 2 bytes of the base MAC
//   boardId()      "espworkerd-s3-cf94"        per-device id (also the DHCP hostname)
//   setupSsid()    "espworkerd-s3-setup-cf94"  Captive Portal SoftAP SSID

namespace workerd::esp32 {

const char* boardSeries();
const char* chipName();
const char* boardFamily();
const char* boardSuffix();
const char* boardId();
const char* setupSsid();

}  // namespace workerd::esp32
