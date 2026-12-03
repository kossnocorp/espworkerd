// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Dedicated Admin HTTP server (:8787) providing a REST API and embedded Web IDE
// for hot-reloading and persisting worker.js without reflashing firmware.

#include <workerd/esp32/esp-http-server.h>

#include <esp_err.h>
#include <kj/string.h>

#include <cstddef>
#include <cstdint>

namespace workerd::esp32 {

struct AdminServerConfig {
  uint16_t port = 8787;
  size_t maxWorkerBytes = 128 * 1024;
  kj::StringPtr defaultWorkerCode;
  EspHttpServer* workerServer = nullptr;
};

class AdminServer final {
 public:
  explicit AdminServer(AdminServerConfig config);
  ~AdminServer() noexcept;
  AdminServer(const AdminServer&) = delete;
  AdminServer& operator=(const AdminServer&) = delete;

  esp_err_t start();
  void stop();

 private:
  struct Impl;
  Impl* impl = nullptr;
};

}  // namespace workerd::esp32
