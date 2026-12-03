// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <esp_netif_ip_addr.h>

namespace workerd::esp32 {

struct WifiPortalResult {
  bool connected = false;
  esp_ip4_addr_t ip = {};
};

// Connects to saved Wi-Fi credentials in NVS (STA mode), or launches a browser-based
// Captive Portal (`espworkerd-<series>-setup-<id>` on 192.168.4.1 with DNS hijack) if unprovisioned,
// if saved Wi-Fi is unreachable, or if the hardware BOOT button is held at startup.
//
// Once STA connects and gets a DHCP IP, shuts down the portal's DNS server, temporary
// HTTP server, and SoftAP, leaving pure WIFI_MODE_STA active with auto-reconnect and
// starting a low-priority runtime BOOT-button long-press monitor (3s hold to reset Wi-Fi).
WifiPortalResult connectWifiWithCaptivePortal();

}  // namespace workerd::esp32
