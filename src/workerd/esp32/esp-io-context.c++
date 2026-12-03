// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-io-context.h>

#include <cmath>
#include <cstdint>

namespace workerd {

namespace {
thread_local IoContext* currentIoContext = nullptr;
}  // namespace

bool IoCrossContextExecutor::isCurrent() const {
  auto* target = liveness->ctx.load(std::memory_order_acquire);
  return IoContext::tryCurrent()
      .map([target](IoContext& c) { return target == &c; })
      .orDefault(false);
}

bool IoCrossContextExecutor::tryExecute(kj::Function<void(jsg::Lock&)>&& action) const {
  auto* target = liveness->ctx.load(std::memory_order_acquire);
  if (target == nullptr) {
    return false;
  }
  target->addTask(kj::evalLater([liveness = liveness.addRef(), action = kj::mv(action)]() mutable {
    if (auto* live = liveness->ctx.load(std::memory_order_acquire)) {
      live->runInJsLock(kj::mv(action));
    }
  }));
  return true;
}

IoContext::IoContext(
    CompatibilityFlags::Reader featureFlags, kj::Timer& timer, kj::Maybe<LockRunner> lockRunner)
    : featureFlags(featureFlags),
      timer(timer),
      lockRunner(kj::mv(lockRunner)),
      liveness(kj::arc<IoCrossContextExecutor::Liveness>(this)),
      ioTasks(*this),
      waitUntilTasks(*this) {}

IoContext::~IoContext() noexcept(false) {
  liveness->ctx.store(nullptr, std::memory_order_release);
  for (auto& cb: destroyCallbacks) {
    cb();
  }
  destroyCallbacks.clear();
  for (auto& entry: activeTimers) {
    entry.value->cancelled = true;
    entry.value->callback = kj::none;
    entry.value->canceler.cancel("IoContext destroyed");
  }
  activeTimers.clear();
}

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

void IoContext::runInJsLock(kj::Function<void(jsg::Lock&)> fn) {
  auto& runner = KJ_REQUIRE_NONNULL(lockRunner, "IoContext has no JS lock runner configured");
  Scope scope(*this);
  runner(kj::mv(fn));
}

TimeoutId IoContext::setTimeoutImpl(TimeoutId::Generator& generator,
    bool repeat,
    int64_t msDelay,
    jsg::Function<void()> function) {
  if (msDelay < 0) {
    msDelay = 0;
  }
  TimeoutId id = generator.getNext();
  auto rawId = static_cast<TimeoutId::ValueType>(id.toNumber());
  auto entry = kj::refcounted<TimerEntry>(rawId, repeat, msDelay, kj::mv(function));
  activeTimers.insert(rawId, kj::addRef(*entry));
  scheduleTimerTick(kj::mv(entry));
  return id;
}

TimeoutId::NumberType IoContext::setTimeoutInternal(
    jsg::Function<void()> function, double msDelay, kj::StringPtr) {
  int64_t clamped = 0;
  if (std::isfinite(msDelay) && msDelay > 0.0) {
    if (msDelay > static_cast<double>(INT32_MAX)) {
      clamped = INT32_MAX;
    } else {
      clamped = static_cast<int64_t>(msDelay);
    }
  }
  return setTimeoutImpl(internalTimeoutIdGenerator, /*repeat=*/false, clamped, kj::mv(function))
      .toNumber();
}

void IoContext::clearTimeoutImpl(TimeoutId key) {
  auto rawId = static_cast<TimeoutId::ValueType>(key.toNumber());
  KJ_IF_SOME(entry, activeTimers.find(rawId)) {
    entry->cancelled = true;
    entry->callback = kj::none;
    entry->canceler.cancel("Timer cleared");
    activeTimers.erase(rawId);
  }
}

void IoContext::scheduleTimerTick(kj::Own<TimerEntry> entry) {
  auto delay = entry->msDelay * kj::MILLISECONDS;
  auto waitPromise = entry->canceler.wrap(timer.afterDelay(delay));
  auto task = waitPromise
      .then([this, entry = kj::mv(entry)]() mutable {
        if (entry->cancelled) {
          return;
        }
        if (!entry->repeat) {
          activeTimers.erase(entry->id);
          kj::Maybe<jsg::Function<void()>> fn = kj::mv(entry->callback);
          entry->callback = kj::none;
          KJ_IF_SOME(cb, fn) {
            runInJsLock([cb = kj::mv(cb)](jsg::Lock& js) mutable {
              try {
                cb(js);
              } catch (jsg::JsExceptionThrown&) {
                auto exc = jsg::quickJsExceptionToKj(js.getContext());
                KJ_LOG(ERROR, "Timer callback threw JS exception", exc);
              } catch (kj::Exception& e) {
                KJ_LOG(ERROR, "Timer callback threw exception", e);
              }
            });
          }
          return;
        }

        // Repeating interval: invoke a ref-copied handle, then re-arm if still active.
        runInJsLock([&entry](jsg::Lock& js) {
          KJ_IF_SOME(cb, entry->callback) {
            auto copy = cb.addRef(js);
            try {
              copy(js);
            } catch (jsg::JsExceptionThrown&) {
              auto exc = jsg::quickJsExceptionToKj(js.getContext());
              KJ_LOG(ERROR, "Interval callback threw JS exception", exc);
            } catch (kj::Exception& e) {
              KJ_LOG(ERROR, "Interval callback threw exception", e);
            }
          }
        });

        if (!entry->cancelled && activeTimers.find(entry->id) != kj::none) {
          scheduleTimerTick(kj::mv(entry));
        }
      })
      .catch_([](kj::Exception&&) {
        // Timer was cancelled via clearTimeout/clearInterval or IoContext teardown.
      });
  ioTasks.add(kj::mv(task));
}

void IoContext::taskFailed(kj::Exception&& exception) {
  KJ_LOG(ERROR, "IoContext background task failed", exception);
}

IoContext::Scope::Scope(IoContext& ctx): prev(currentIoContext) {
  currentIoContext = &ctx;
}

IoContext::Scope::~Scope() noexcept {
  currentIoContext = prev;
}

}  // namespace workerd
