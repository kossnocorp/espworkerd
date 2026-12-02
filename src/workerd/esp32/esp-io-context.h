// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/compatibility-date.capnp.h>

#include <kj/async.h>
#include <kj/debug.h>
#include <kj/memory.h>
#include <kj/time.h>
#include <kj/timer.h>

namespace workerd {

// Slim per-request I/O context for WORKERD_ESP32 builds.
// Provides the same ambient `IoContext::current()` / `tryCurrent()` interface
// expected by real `src/workerd/api/*` (e.g., `headers.c++`, `http`).
class IoContext final: private kj::TaskSet::ErrorHandler {
 public:
  IoContext(CompatibilityFlags::Reader featureFlags, kj::Timer& timer);
  ~IoContext() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(IoContext);

  static IoContext& current();
  static kj::Maybe<IoContext&> tryCurrent();

  CompatibilityFlags::Reader getFeatureFlags() const {
    return featureFlags;
  }

  kj::Timer& getTimer() {
    return timer;
  }

  void addWaitUntil(kj::Promise<void> task) {
    waitUntilTasks.add(kj::mv(task));
  }

  kj::Promise<void> drainWaitUntil() {
    return waitUntilTasks.onEmpty();
  }

  // RAII scope making an IoContext current on the calling thread.
  class Scope {
   public:
    explicit Scope(IoContext& ctx);
    ~Scope() noexcept;
    KJ_DISALLOW_COPY_AND_MOVE(Scope);

   private:
    IoContext* prev = nullptr;
  };

 private:
  void taskFailed(kj::Exception&& exception) override;

  CompatibilityFlags::Reader featureFlags;
  kj::Timer& timer;
  kj::TaskSet waitUntilTasks;
};

}  // namespace workerd
