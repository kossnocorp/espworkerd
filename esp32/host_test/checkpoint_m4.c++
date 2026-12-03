// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Milestone 4 host checkpoint:
// Verifies module syntax pre-check, export default.fetch validation,
// QuickJS JS_SetInterruptHandler CPU timeout (top-level & per-request),
// async I/O/timer immunity from synchronous CPU limits, and hot-reload swapping.

#include <workerd/esp32/esp-event-port.h>
#include <workerd/esp32/esp-worker.h>

#include <kj/compat/http.h>
#include <kj/debug.h>
#include <kj/vector.h>

#include <chrono>
#include <cstdio>
#include <cstring>

namespace {

class EmptyInputStream final: public kj::AsyncInputStream {
 public:
  kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
    return size_t(0);
  }
};

class CaptureOutputStream final: public kj::AsyncOutputStream {
 public:
  explicit CaptureOutputStream(kj::Vector<kj::byte>& out): out(out) {}
  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    out.addAll(buffer);
    return kj::READY_NOW;
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    for (auto p: pieces) out.addAll(p);
    return kj::READY_NOW;
  }
  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }
 private:
  kj::Vector<kj::byte>& out;
};

struct CapturedResponse {
  uint status = 0;
  kj::Vector<kj::byte> body;
  kj::String bodyText() const {
    return kj::str(kj::arrayPtr(reinterpret_cast<const char*>(body.begin()), body.size()));
  }
};

class CaptureResponse final: public kj::HttpService::Response {
 public:
  explicit CaptureResponse(CapturedResponse& cap): cap(cap) {}
  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr,
      const kj::HttpHeaders&,
      kj::Maybe<uint64_t>) override {
    cap.status = statusCode;
    return kj::heap<CaptureOutputStream>(cap.body);
  }
  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders&) override {
    KJ_UNIMPLEMENTED("WebSocket");
  }
 private:
  CapturedResponse& cap;
};

CapturedResponse dispatchGet(workerd::WorkerInterface& ep,
    kj::WaitScope& ws,
    const kj::HttpHeaderTable& ht,
    kj::StringPtr url) {
  CapturedResponse cap;
  CaptureResponse resp(cap);
  EmptyInputStream body;
  kj::HttpHeaders hdrs(ht);
  ep.request(kj::HttpMethod::GET, url, hdrs, body, resp).wait(ws);
  return cap;
}

}  // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  try {
  std::printf("=== Checkpoint M4: Dynamic Reload Validation & CPU Interrupt Guard ===\n");

  workerd::esp32::EspEventPort eventPort;
  kj::EventLoop loop(eventPort);
  kj::WaitScope ws(loop);
  kj::HttpHeaderTable headerTable;

  // 1. compileModuleSyntaxCheck passes on valid module and catches syntax error without executing.
  {
    auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(1024 * 1024, 128 * 1024, 500);
    workerd::Worker::Lock lock(*isolate);
    auto& js = lock.getJsgLock();

    js.compileModuleSyntaxCheck("export default { fetch() { return new Response('ok'); } };"_kj,
        "worker.js"_kj);

    // Side effect should NOT run during compile-only check.
    js.compileModuleSyntaxCheck(
        "globalThis.__SHOULD_NOT_RUN = true; export default { fetch() {} };"_kj, "worker.js"_kj);
    auto flag = js.getGlobal().get(js, "__SHOULD_NOT_RUN"_kj);
    KJ_ASSERT(flag.isUndefined(), "compileModuleSyntaxCheck must not evaluate top-level code");

    bool syntaxThrew = false;
    try {
      js.compileModuleSyntaxCheck("export default { fetch( { broken };"_kj, "worker.js"_kj);
    } catch (kj::Exception& e) {
      syntaxThrew = true;
      std::printf("[PASS] 1. Syntax check caught error: %s\n", e.getDescription().cStr());
    }
    KJ_ASSERT(syntaxThrew, "Expected syntax error on malformed module");
  }

  // 2. Worker::Script rejects missing default export or missing fetch() method.
  {
    auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(1024 * 1024, 128 * 1024, 500);

    bool missingDefault = false;
    try {
      auto s = kj::atomicRefcounted<workerd::Worker::Script>(
          kj::atomicAddRef(*isolate), "export const x = 42;"_kj, "worker.js"_kj);
    } catch (kj::Exception& e) {
      missingDefault = true;
      KJ_ASSERT(std::strstr(e.getDescription().cStr(), "default") != nullptr);
    }
    KJ_ASSERT(missingDefault, "Expected rejection when default export is missing");

    bool missingFetch = false;
    try {
      auto s = kj::atomicRefcounted<workerd::Worker::Script>(
          kj::atomicAddRef(*isolate), "export default { hello: 123 };"_kj, "worker.js"_kj);
    } catch (kj::Exception& e) {
      missingFetch = true;
      KJ_ASSERT(std::strstr(e.getDescription().cStr(), "fetch") != nullptr);
    }
    KJ_ASSERT(missingFetch, "Expected rejection when default.fetch is missing");
    std::printf("[PASS] 2. Worker::Script validated export default.fetch requirement\n");
  }

  // 3. Top-level infinite loop is aborted cleanly by JS_SetInterruptHandler within CPU limit.
  {
    auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(1024 * 1024, 128 * 1024, 150);
    auto t0 = std::chrono::steady_clock::now();
    bool interrupted = false;
    try {
      auto s = kj::atomicRefcounted<workerd::Worker::Script>(
          kj::atomicAddRef(*isolate),
          "while (true) {} export default { fetch() { return new Response('nope'); } };"_kj,
          "worker.js"_kj);
    } catch (kj::Exception& e) {
      interrupted = true;
      KJ_ASSERT(std::strstr(e.getDescription().cStr(), "interrupted") != nullptr,
          e.getDescription());
    }
    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    KJ_ASSERT(interrupted, "Top-level infinite loop must be interrupted");
    KJ_ASSERT(elapsedMs < 1500, "Interrupt took too long", elapsedMs);
    std::printf("[PASS] 3. Top-level infinite loop interrupted in %lld ms\n", (long long)elapsedMs);
  }

  // 4. Per-request infinite loop is interrupted, subsequent requests recover,
  //    and async timers longer than cpuLimitMs succeed!
  {
    auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(1024 * 1024, 128 * 1024, 150);
    auto script = kj::atomicRefcounted<workerd::Worker::Script>(
        kj::atomicAddRef(*isolate),
        R"JS(
export default {
  async fetch(req) {
    const url = new URL(req.url);
    if (url.pathname === "/hang") {
      while (true) {}
    }
    if (url.pathname === "/sleep") {
      await new Promise((r) => setTimeout(r, 260));
      return new Response("slept-ok");
    }
    return new Response("healthy");
  }
};
)JS"_kj,
        "worker.js"_kj);
    auto worker = kj::atomicRefcounted<workerd::Worker>(kj::atomicAddRef(*script));
    auto ep = workerd::newEspWorkerEntrypoint(kj::atomicAddRef(*worker), eventPort.getTimer(), headerTable);

    auto rHang = dispatchGet(*ep, ws, headerTable, "http://localhost/hang"_kj);
    KJ_ASSERT(rHang.status == 500, rHang.status);
    auto hangText = rHang.bodyText();
    KJ_ASSERT(std::strstr(hangText.cStr(), "interrupted") != nullptr, hangText);

    // Isolate must stay healthy for subsequent requests after an interrupted request.
    auto rOk = dispatchGet(*ep, ws, headerTable, "http://localhost/"_kj);
    KJ_ASSERT(rOk.status == 200 && rOk.bodyText() == "healthy"_kj, rOk.bodyText());

    // Async timer (260ms) exceeds cpuLimitMs (150ms) and must NOT be interrupted.
    auto rSleep = dispatchGet(*ep, ws, headerTable, "http://localhost/sleep"_kj);
    KJ_ASSERT(rSleep.status == 200 && rSleep.bodyText() == "slept-ok"_kj, rSleep.bodyText());
    std::printf("[PASS] 4. Per-request hang aborted cleanly, isolate recovered, async sleep > cpuLimit succeeded\n");
  }

  // 5. Side-by-side hot-reload swap (v1 -> v2, reject bad v3 keeping v2 active).
  {
    auto buildEp = [&](kj::StringPtr code) {
      auto iso = kj::atomicRefcounted<workerd::Worker::Isolate>(1024 * 1024, 128 * 1024, 500);
      auto scr = kj::atomicRefcounted<workerd::Worker::Script>(kj::atomicAddRef(*iso), code, "worker.js"_kj);
      auto wrk = kj::atomicRefcounted<workerd::Worker>(kj::atomicAddRef(*scr));
      return workerd::newEspWorkerEntrypoint(kj::atomicAddRef(*wrk), eventPort.getTimer(), headerTable);
    };

    auto active = buildEp("export default { fetch() { return new Response('v1'); } };"_kj);
    KJ_ASSERT(dispatchGet(*active, ws, headerTable, "http://localhost/"_kj).bodyText() == "v1"_kj);

    // Hot-swap to v2
    active = buildEp("export default { fetch() { return new Response('v2-reloaded'); } };"_kj);
    KJ_ASSERT(dispatchGet(*active, ws, headerTable, "http://localhost/"_kj).bodyText() == "v2-reloaded"_kj);

    // Attempt bad v3 -> throws, active remains v2
    bool v3Failed = false;
    try {
      auto bad = buildEp("throw new Error('boom at top level'); export default { fetch() {} };"_kj);
      (void)bad;
    } catch (kj::Exception& e) {
      v3Failed = true;
      KJ_ASSERT(std::strstr(e.getDescription().cStr(), "boom at top level") != nullptr);
    }
    KJ_ASSERT(v3Failed);
    KJ_ASSERT(dispatchGet(*active, ws, headerTable, "http://localhost/"_kj).bodyText() == "v2-reloaded"_kj);
    std::printf("[PASS] 5. Hot-reload v1 -> v2 succeeded and bad v3 kept v2 live\n");
  }

  std::printf("=== ALL CHECKPOINT M4 TESTS PASSED ===\n");
  return 0;
  } catch (kj::Exception& e) {
    std::fprintf(stderr, "UNCAUGHT kj::Exception: %s\n", e.getDescription().cStr());
    return 1;
  }
}
