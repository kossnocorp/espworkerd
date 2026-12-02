// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <kj/async.h>
#include <kj/timer.h>

#include <atomic>

#ifdef ESP_PLATFORM
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#else
#include <condition_variable>
#include <mutex>
#endif

namespace workerd::esp32 {

// A kj::EventPort + kj::TimerImpl implementation backed by FreeRTOS + esp_timer on ESP-IDF,
// or std::condition_variable + kj::systemCoarseMonotonicClock on host builds.
//
// This allows real workerd KJ promises, timers, WaitScopes, and cross-thread wakeups
// (e.g. from esp_http_server into the Worker event-loop task) to run identically on ESP32 and host.
class EspEventPort final: public kj::EventPort {
 public:
  EspEventPort();
  ~EspEventPort() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(EspEventPort);

  kj::Timer& getTimer() {
    return timer;
  }

  static kj::TimePoint currentTime();

  bool wait() override;
  bool poll() override;
  void wake() const override;

 private:
  kj::TimerImpl timer;
  mutable std::atomic<bool> woken{false};

#ifdef ESP_PLATFORM
  SemaphoreHandle_t sem = nullptr;
#else
  mutable std::mutex mutex;
  mutable std::condition_variable cv;
#endif
};

}  // namespace workerd::esp32
