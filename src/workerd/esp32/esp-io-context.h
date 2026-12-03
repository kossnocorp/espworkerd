// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/io/io-timers.h>
#include <workerd/jsg/jsg.h>

#include <kj/async.h>
#include <kj/debug.h>
#include <kj/function.h>
#include <kj/map.h>
#include <kj/memory.h>
#include <kj/mutex.h>
#include <kj/refcount.h>
#include <kj/time.h>
#include <kj/timer.h>

#include <atomic>

namespace workerd {

class IoContext;

// Lightweight cross-context action router for WORKERD_ESP32 builds, matching the
// interface used by real workerd::api::AbortSignal::RegistrationCell.
class IoCrossContextExecutor {
 public:
  struct Liveness final: public kj::AtomicRefcounted {
    mutable std::atomic<IoContext*> ctx;
    explicit Liveness(IoContext* c): ctx(c) {}
  };

  explicit IoCrossContextExecutor(kj::Arc<Liveness> liveness): liveness(kj::mv(liveness)) {}

  bool isCurrent() const;
  bool isTargetDestroyed() const {
    return liveness->ctx.load(std::memory_order_acquire) == nullptr;
  }
  bool tryExecute(kj::Function<void(jsg::Lock&)>&& action) const;

 private:
  kj::Arc<Liveness> liveness;
};

// Slim per-request I/O context for WORKERD_ESP32 builds.
// Provides the same ambient `IoContext::current()` / `tryCurrent()`, timer scheduling,
// `awaitIo()`, and `waitUntil()` interfaces expected by real `src/workerd/api/*`.
class IoContext final: private kj::TaskSet::ErrorHandler {
 public:
  using LockRunner = kj::Function<void(kj::Function<void(jsg::Lock&)>)>;

  IoContext(CompatibilityFlags::Reader featureFlags,
      kj::Timer& timer,
      kj::Maybe<LockRunner> lockRunner = kj::none);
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

  kj::Date now() const {
    return kj::systemCoarseCalendarClock().now();
  }

  // Executes `fn` with this IoContext current and the Worker's jsg::Lock held,
  // draining microtasks before releasing the lock.
  void runInJsLock(kj::Function<void(jsg::Lock&)> fn);

  // Bridges a KJ promise to a QuickJS Promise<T>. When `kjPromise` settles on the
  // KJ EventLoop, acquires the JS lock, resolves/rejects the JS promise, and drains microtasks.
  template <typename T>
  jsg::Promise<T> awaitIo(jsg::Lock& js, kj::Promise<T> kjPromise) {
    struct ResolverBox final: public kj::Refcounted {
      kj::Maybe<typename jsg::Promise<T>::Resolver> resolver;
      explicit ResolverBox(typename jsg::Promise<T>::Resolver r): resolver(kj::mv(r)) {}
    };

    auto pair = js.newPromiseAndResolver<T>();
    auto box = kj::refcounted<ResolverBox>(kj::mv(pair.resolver));

    if constexpr (std::is_void_v<T>) {
      auto task = kjPromise.then(
          [this, box = kj::addRef(*box)]() mutable {
            runInJsLock([box = kj::mv(box)](jsg::Lock& cbJs) mutable {
              KJ_IF_SOME(r, box->resolver) {
                auto owned = kj::mv(r);
                box->resolver = kj::none;
                owned.resolve(cbJs);
              }
            });
          },
          [this, box = kj::mv(box)](kj::Exception&& e) mutable {
            runInJsLock([box = kj::mv(box), e = kj::mv(e)](jsg::Lock& cbJs) mutable {
              KJ_IF_SOME(r, box->resolver) {
                auto owned = kj::mv(r);
                box->resolver = kj::none;
                owned.reject(cbJs, kj::mv(e));
              }
            });
          });
      ioTasks.add(kj::mv(task));
    } else {
      auto task = kjPromise.then(
          [this, box = kj::addRef(*box)](T value) mutable {
            runInJsLock([box = kj::mv(box), value = kj::mv(value)](jsg::Lock& cbJs) mutable {
              KJ_IF_SOME(r, box->resolver) {
                auto owned = kj::mv(r);
                box->resolver = kj::none;
                owned.resolve(cbJs, kj::mv(value));
              }
            });
          },
          [this, box = kj::mv(box)](kj::Exception&& e) mutable {
            runInJsLock([box = kj::mv(box), e = kj::mv(e)](jsg::Lock& cbJs) mutable {
              KJ_IF_SOME(r, box->resolver) {
                auto owned = kj::mv(r);
                box->resolver = kj::none;
                owned.reject(cbJs, kj::mv(e));
              }
            });
          });
      ioTasks.add(kj::mv(task));
    }

    return kj::mv(pair.promise);
  }

  // Schedules a one-shot or repeating timer over `kj::Timer`.
  TimeoutId setTimeoutImpl(TimeoutId::Generator& generator,
      bool repeat,
      int64_t msDelay,
      jsg::Function<void()> function);
  TimeoutId::NumberType setTimeoutInternal(
      jsg::Function<void()> function, double msDelay, kj::StringPtr asyncTraceName = ""_kj);
  void clearTimeoutImpl(TimeoutId key);

  IoCrossContextExecutor getCrossContextExecutor() const {
    return IoCrossContextExecutor(liveness.addRef());
  }

  template <typename T>
  kj::Own<T> addObject(kj::Own<T> obj) {
    return kj::mv(obj);
  }

  void addTask(kj::Promise<void> task) {
    ioTasks.add(kj::mv(task));
  }

  void addWaitUntil(kj::Promise<void> task) {
    waitUntilTasks.add(kj::mv(task));
  }

  kj::Promise<void> drainWaitUntil() {
    return waitUntilTasks.onEmpty();
  }

  // Registers a cleanup callback invoked when this IoContext is destroyed (e.g., to cancel
  // any unconsumed outbound fetch() connections when the Worker request finishes).
  void onDestroy(kj::Function<void()> cb) {
    destroyCallbacks.add(kj::mv(cb));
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
  struct TimerEntry final: public kj::Refcounted {
    TimeoutId::ValueType id;
    bool repeat;
    int64_t msDelay;
    bool cancelled = false;
    kj::Canceler canceler;
    kj::Maybe<jsg::Function<void()>> callback;

    TimerEntry(TimeoutId::ValueType id,
        bool repeat,
        int64_t msDelay,
        jsg::Function<void()> cb)
        : id(id),
          repeat(repeat),
          msDelay(msDelay < 0 ? 0 : msDelay),
          callback(kj::mv(cb)) {}
  };

  void scheduleTimerTick(kj::Own<TimerEntry> entry);
  void taskFailed(kj::Exception&& exception) override;

  CompatibilityFlags::Reader featureFlags;
  kj::Timer& timer;
  kj::Maybe<LockRunner> lockRunner;
  kj::Arc<IoCrossContextExecutor::Liveness> liveness;
  TimeoutId::Generator internalTimeoutIdGenerator;
  kj::HashMap<TimeoutId::ValueType, kj::Own<TimerEntry>> activeTimers;
  kj::Vector<kj::Function<void()>> destroyCallbacks;
  kj::TaskSet ioTasks;
  kj::TaskSet waitUntilTasks;
};

}  // namespace workerd
