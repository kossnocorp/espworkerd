// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-event-port.h>

#include <kj/debug.h>

#ifdef ESP_PLATFORM
#include <esp_timer.h>
#else
#include <chrono>
#endif

namespace workerd::esp32 {

kj::TimePoint EspEventPort::currentTime() {
#ifdef ESP_PLATFORM
  int64_t us = esp_timer_get_time();
  return kj::origin<kj::TimePoint>() + us * kj::MICROSECONDS;
#else
  return kj::systemCoarseMonotonicClock().now();
#endif
}

EspEventPort::EspEventPort(): timer(currentTime()) {
#ifdef ESP_PLATFORM
  sem = xSemaphoreCreateBinary();
  KJ_ASSERT(sem != nullptr, "Failed to create FreeRTOS semaphore for EspEventPort");
#endif
}

EspEventPort::~EspEventPort() noexcept(false) {
#ifdef ESP_PLATFORM
  if (sem != nullptr) {
    vSemaphoreDelete(sem);
    sem = nullptr;
  }
#endif
}

bool EspEventPort::poll() {
  timer.advanceTo(currentTime());
  return woken.exchange(false, std::memory_order_acq_rel);
}

bool EspEventPort::wait() {
  if (woken.exchange(false, std::memory_order_acq_rel)) {
    timer.advanceTo(currentTime());
    return true;
  }

  auto now = currentTime();
  auto timeoutMs = timer.timeoutToNextEvent(now, kj::MILLISECONDS, 60000);
  KJ_IF_SOME(ms, timeoutMs) {
    if (ms == 0) {
      // At least one timer is already due; fire it and return to the KJ EventLoop immediately
      // instead of sleeping.
      timer.advanceTo(now);
      return woken.exchange(false, std::memory_order_acq_rel);
    }
  }
  timer.advanceTo(now);

#ifdef ESP_PLATFORM
  TickType_t ticks = portMAX_DELAY;
  KJ_IF_SOME(ms, timeoutMs) {
    ticks = pdMS_TO_TICKS(ms);
    if (ticks == 0) {
      ticks = 1;
    }
  }
  xSemaphoreTake(sem, ticks);
#else
  std::unique_lock<std::mutex> lock(mutex);
  if (!woken.load(std::memory_order_acquire)) {
    KJ_IF_SOME(ms, timeoutMs) {
      cv.wait_for(lock, std::chrono::milliseconds(ms), [this]() {
        return woken.load(std::memory_order_acquire);
      });
    } else {
      cv.wait(lock, [this]() { return woken.load(std::memory_order_acquire); });
    }
  }
#endif

  timer.advanceTo(currentTime());
  return woken.exchange(false, std::memory_order_acq_rel);
}

void EspEventPort::wake() const {
  woken.store(true, std::memory_order_release);
#ifdef ESP_PLATFORM
  if (sem != nullptr) {
    xSemaphoreGive(sem);
  }
#else
  {
    std::lock_guard<std::mutex> lock(mutex);
  }
  cv.notify_one();
#endif
}

}  // namespace workerd::esp32
