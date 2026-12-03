// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Slim Worker / Worker::Isolate / Worker::Script / Worker::Api / Worker::Lock
// and WorkerInterface entrypoint for WORKERD_ESP32 builds (QuickJS-NG backend).

#include <workerd/esp32/esp-io-context.h>
#include <workerd/esp32/esp-streams.h>
#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/jsg.h>

#include <capnp/message.h>
#include <kj/compat/http.h>
#include <kj/memory.h>
#include <kj/refcount.h>
#include <kj/string.h>
#include <kj/time.h>

namespace workerd {

class Worker final: public kj::AtomicRefcounted {
 public:
  // Matches upstream Worker::Api so real src/workerd/io/features.c++ compiles unmodified.
  class Api {
   public:
    explicit Api(CompatibilityFlags::Reader flags): featureFlags(flags) {}
    virtual ~Api() noexcept(false) = default;

    static const Api& current();
    static kj::Maybe<const Api&> tryCurrent();

    CompatibilityFlags::Reader getFeatureFlags() const {
      return featureFlags;
    }

   private:
    CompatibilityFlags::Reader featureFlags;
  };

  class Isolate;
  class Script;
  class Lock;

  // Holds a QuickJS-NG isolate + registered Workers Web APIs.
  class Isolate final: public kj::AtomicRefcounted {
   public:
    class LimitEnforcer {
     public:
      explicit LimitEnforcer(size_t maxBlobBytes = 512 * 1024): maxBlobBytes(maxBlobBytes) {}
      size_t getBlobSizeLimit() const {
        return maxBlobBytes;
      }

     private:
      size_t maxBlobBytes;
    };

    explicit Isolate(
        size_t memoryLimitBytes = 256 * 1024,
        size_t maxStackBytes = 16 * 1024,
        uint64_t cpuLimitMs = 5000);
    ~Isolate() noexcept(false);
    KJ_DISALLOW_COPY_AND_MOVE(Isolate);

    uint64_t getCpuLimitMs() const {
      return cpuLimitMs;
    }
    void setCpuLimitMs(uint64_t ms) const {
      cpuLimitMs = ms;
    }

    static const Isolate& from(jsg::Lock& js) {
      auto* owner = static_cast<const Isolate*>(js.getIsolate().getEmbedderOwner());
      KJ_ASSERT(owner != nullptr, "jsg::IsolateBase has no Worker::Isolate owner");
      return *owner;
    }

    jsg::IsolateBase& getJsgIsolate() const {
      return *const_cast<jsg::IsolateBase*>(jsgIsolate.get());
    }
    const Api& getApi() const {
      return *api;
    }
    const LimitEnforcer& getLimitEnforcer() const {
      return limitEnforcer;
    }
    CompatibilityFlags::Reader getFeatureFlags() const {
      return featureFlags;
    }
    TimeoutId::Generator& getTimeoutIdGenerator() const {
      return timeoutIdGenerator;
    }
    esp32::PerIsolateStreamsState& getStreamsState() const {
      return *const_cast<esp32::PerIsolateStreamsState*>(streamsState.get());
    }

   private:
    capnp::MallocMessageBuilder flagsMessage;
    CompatibilityFlags::Reader featureFlags;
    kj::Own<Api> api;
    kj::Own<jsg::IsolateBase> jsgIsolate;
    // Declared after jsgIsolate so its JSValue handles are released before JS_FreeContext/Runtime.
    kj::Own<esp32::PerIsolateStreamsState> streamsState;
    LimitEnforcer limitEnforcer;
    mutable TimeoutId::Generator timeoutIdGenerator;
    mutable uint64_t cpuLimitMs = 5000;
  };

  // Compiled & evaluated ES module Worker script bound to a Worker::Isolate.
  class Script final: public kj::AtomicRefcounted {
   public:
    Script(kj::Own<const Isolate> isolate,
        kj::StringPtr esModuleCode,
        kj::StringPtr moduleName = "worker.js"_kj);
    ~Script() noexcept(false);
    KJ_DISALLOW_COPY_AND_MOVE(Script);

    const Isolate& getIsolate() const {
      return *isolate;
    }

    jsg::JsObject getModuleNamespace(jsg::Lock& js) const;

   private:
    kj::Own<const Isolate> isolate;
    jsg::Value moduleNamespace;
  };

  // Acquires jsg::Lock and binds Worker::Api::current() on the current thread.
  class Lock final {
   public:
    explicit Lock(const Isolate& isolate);
    ~Lock() noexcept;
    KJ_DISALLOW_COPY_AND_MOVE(Lock);

    jsg::Lock& getJsgLock() {
      return jsgLock;
    }
    operator jsg::Lock&() {
      return jsgLock;
    }

   private:
    jsg::Lock jsgLock;
    const Api* prevApi = nullptr;
  };

  explicit Worker(kj::Own<const Script> script, kj::Maybe<kj::String> envJson = kj::none);
  ~Worker() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(Worker);

  const Script& getScript() const {
    return *script;
  }
  const Isolate& getIsolate() const {
    return script->getIsolate();
  }
  kj::Maybe<kj::StringPtr> getEnvJson() const {
    return envJson.map([](const kj::String& s) { return s.asPtr(); });
  }

 private:
  kj::Own<const Script> script;
  kj::Maybe<kj::String> envJson;
};

// Creates a WorkerInterface (kj::HttpService) dispatching HTTP requests to the Worker's
// `export default { async fetch(request, env, ctx) }` handler.
kj::Own<WorkerInterface> newEspWorkerEntrypoint(
    kj::Own<const Worker> worker,
    kj::Timer& timer,
    const kj::HttpHeaderTable& headerTable);

}  // namespace workerd
