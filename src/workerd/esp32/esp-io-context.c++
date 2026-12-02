// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-io-context.h>

namespace workerd {

namespace {
thread_local IoContext* currentIoContext = nullptr;
}  // namespace

IoContext::IoContext(CompatibilityFlags::Reader featureFlags, kj::Timer& timer)
    : featureFlags(featureFlags),
      timer(timer),
      waitUntilTasks(*this) {}

IoContext::~IoContext() noexcept(false) = default;

IoContext& IoContext::current() {
  KJ_REQUIRE(currentIoContext != nullptr, "No active IoContext on current thread");
  return *currentIoContext;
}

kj::Maybe<IoContext&> IoContext::tryCurrent() {
  if (currentIoContext != nullptr) {
    return *currentIoContext;
  }
  return kj::none;
}

void IoContext::taskFailed(kj::Exception&& exception) {
  KJ_LOG(ERROR, "waitUntil task failed", exception);
}

IoContext::Scope::Scope(IoContext& ctx): prev(currentIoContext) {
  currentIoContext = &ctx;
}

IoContext::Scope::~Scope() noexcept {
  currentIoContext = prev;
}

}  // namespace workerd
