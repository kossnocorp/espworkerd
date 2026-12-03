// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Bridges ESP-IDF's esp_http_server to a real workerd::WorkerInterface (kj::HttpService)
// running on a dedicated FreeRTOS Worker task with QuickJS-NG + KJ EventLoop.

#ifdef ESP_PLATFORM

#include <esp_err.h>
#include <esp_http_server.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <kj/string.h>

namespace workerd::esp32 {

struct EspHttpServerConfig {
  uint16_t port = 80;
  kj::StringPtr workerModuleCode;
  kj::StringPtr workerModuleName = "worker.js"_kj;
  kj::StringPtr initialSourceLabel = "builtin"_kj;
  kj::Maybe<kj::StringPtr> envJson = kj::none;
  size_t jsMemoryLimitBytes = 256 * 1024;
  size_t jsMaxStackBytes = 12 * 1024;
  uint64_t jsCpuLimitMs = 5000;
  uint32_t workerTaskStackBytes = 24 * 1024;
  size_t maxRequestBodyBytes = 16 * 1024;
  bool bootFallback = false;
};

struct EspWorkerStatus {
  bool running = false;
  kj::String source;
  kj::String moduleName;
  size_t codeBytes = 0;
  uint32_t reloadCount = 0;
  uint64_t uptimeMs = 0;
  bool bootFallback = false;
};

class EspHttpServer final {
 public:
  explicit EspHttpServer(EspHttpServerConfig config);
  ~EspHttpServer() noexcept;
  EspHttpServer(const EspHttpServer&) = delete;
  EspHttpServer& operator=(const EspHttpServer&) = delete;

  // Starts the Worker FreeRTOS task (waiting until Worker::Script finishes evaluating)
  // and then starts esp_http_server listening on config.port.
  esp_err_t start();

  // Stops esp_http_server and signals the Worker task to exit.
  void stop();

  // Validates and hot-reloads the Worker ES module in-place without rebooting.
  // On failure (syntax error, top-level throw, missing export default.fetch),
  // populates errorOut, keeps the previous Worker running, and returns ESP_ERR_INVALID_ARG.
  esp_err_t reloadWorker(
      kj::StringPtr newCode, kj::StringPtr sourceLabel, kj::String& errorOut);

  // Thread-safe snapshot of the currently active Worker JS source and runtime status.
  kj::String getWorkerCode() const;
  EspWorkerStatus getStatus() const;
  uint16_t getPort() const;

 private:
  struct Impl;
  Impl* impl = nullptr;
};

}  // namespace workerd::esp32

#endif  // ESP_PLATFORM
