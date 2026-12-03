// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Outbound Fetch API (`globalThis.fetch(input, init?)`) for WORKERD_ESP32 builds.
// Uses ESP-IDF `esp_http_client` + mbedTLS CA bundle on ESP_PLATFORM and a lightweight
// POSIX HTTP/1.1 client on native host builds, running off the KJ EventLoop thread and
// bridging headers + pull-based ReadableStream body chunks back via KJ cross-thread fulfillers.

#include <workerd/jsg/jsg.h>

namespace workerd::esp32 {

// Installs `globalThis.fetch` on the isolate's global object.
void installFetchGlobal(jsg::Lock& js);

}  // namespace workerd::esp32
