// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Milestone 2.2 host checkpoint: exercises real upstream Event, EventTarget,
// AbortController, AbortSignal (abort/timeout/any/onabort/throwIfAborted),
// DOMException, Request.signal, and scheduler.wait(ms, { signal }).

#include <workerd/esp32/esp-event-port.h>
#include <workerd/io/worker.h>
#include <workerd/io/worker-interface.h>

#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/debug.h>

#include <cstdio>
#include <cstring>

namespace {

class MemoryInputStream final: public kj::AsyncInputStream {
 public:
  explicit MemoryInputStream(kj::ArrayPtr<const kj::byte> data): data(data) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t, size_t maxBytes) override {
    size_t avail = data.size() - pos;
    size_t n = kj::min(avail, maxBytes);
    if (n > 0) {
      std::memcpy(buffer, data.begin() + pos, n);
      pos += n;
    }
    return n;
  }

 private:
  kj::ArrayPtr<const kj::byte> data;
  size_t pos = 0;
};

class MemoryOutputStream final: public kj::AsyncOutputStream {
 public:
  explicit MemoryOutputStream(kj::Vector<kj::byte>& out): out(out) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    out.addAll(buffer);
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    for (auto piece: pieces) {
      out.addAll(piece);
    }
    return kj::READY_NOW;
  }

  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }

 private:
  kj::Vector<kj::byte>& out;
};

class CaptureResponse final: public kj::HttpService::Response {
 public:
  explicit CaptureResponse(const kj::HttpHeaderTable& table): headers(table) {}

  kj::Own<kj::AsyncOutputStream> send(uint code,
      kj::StringPtr text,
      const kj::HttpHeaders& hdrs,
      kj::Maybe<uint64_t>) override {
    statusCode = code;
    statusText = kj::str(text);
    headers = hdrs.clone();
    return kj::heap<MemoryOutputStream>(body);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders&) override {
    KJ_UNIMPLEMENTED("WebSocket not used");
  }

  kj::String bodyAsString() const {
    return kj::heapString(reinterpret_cast<const char*>(body.begin()), body.size());
  }

  uint statusCode = 0;
  kj::String statusText;
  kj::HttpHeaders headers;
  kj::Vector<kj::byte> body;
};

}  // namespace

int main() {
  std::printf("=== Host Checkpoint M2.2: Event + EventTarget + AbortSignal + Scheduler ===\n");

  workerd::esp32::EspEventPort eventPort;
  kj::EventLoop loop(eventPort);
  kj::WaitScope waitScope(loop);
  kj::HttpHeaderTable headerTable;

  auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(1024 * 1024, 64 * 1024);

  const char* workerCode = R"JS(
    export default {
      async fetch(request, env, ctx) {
        const u = new URL(request.url, "http://esp32.local");

        if (u.pathname === "/events") {
          const target = new EventTarget();
          const log = [];

          // Function listener receives target as `this`
          const fnListener = function (e) {
            log.push(`fn:${e.type}:this=${this === target}:phase=${e.eventPhase}:path=${e.composedPath().length}`);
          };
          target.addEventListener("ping", fnListener);
          target.addEventListener("ping", fnListener); // deduped

          // Object listener receives itself as `this`
          const objListener = {
            tag: "obj",
            handleEvent(e) {
              log.push(`${this.tag}:${e.type}`);
            },
          };
          target.addEventListener("ping", objListener);

          // Once listener
          target.addEventListener("ping", () => log.push("once"), { once: true });

          // Signal-controlled listener
          const ac = new AbortController();
          target.addEventListener("ping", () => log.push("with-signal"), { signal: ac.signal });

          // Legacy on<type> reflection
          target.onping = () => log.push("onping");

          const ev1 = new Event("ping", { cancelable: true, bubbles: true });
          const notCanceled1 = target.dispatchEvent(ev1);

          // Remove fnListener and abort ac before second dispatch
          target.removeEventListener("ping", fnListener);
          ac.abort();
          target.onping = null;
          target.dispatchEvent(new Event("ping"));

          // Passive listener cannot preventDefault, non-passive can
          const t2 = new EventTarget();
          t2.addEventListener("c", (e) => e.preventDefault(), { passive: true });
          const passiveCanceled = !t2.dispatchEvent(new Event("c", { cancelable: true }));

          t2.addEventListener("c", (e) => e.preventDefault());
          const activeCanceled = !t2.dispatchEvent(new Event("c", { cancelable: true }));

          // stopImmediatePropagation + exception isolation
          const t3 = new EventTarget();
          const t3Log = [];
          t3.addEventListener("boom", () => {
            t3Log.push("first-throws");
            throw new Error("listener-err");
          });
          t3.addEventListener("boom", (e) => {
            t3Log.push("second-stops");
            e.stopImmediatePropagation();
          });
          t3.addEventListener("boom", () => {
            t3Log.push("third-skipped");
          });
          t3.dispatchEvent(new Event("boom"));

          // Nested re-dispatch throws InvalidStateError
          let redispatchName = "";
          t3.addEventListener("nested", (e) => {
            try {
              t3.dispatchEvent(e);
            } catch (err) {
              redispatchName = err.name;
            }
          });
          t3.dispatchEvent(new Event("nested"));

          return Response.json({
            constants: [Event.NONE, Event.CAPTURING_PHASE, Event.AT_TARGET, Event.BUBBLING_PHASE],
            isTrustedUser: ev1.isTrusted,
            notCanceled1,
            log,
            passiveCanceled,
            activeCanceled,
            t3Log,
            redispatchName,
          });
        }

        if (u.pathname === "/abort") {
          const ac = new AbortController();
          const order = [];
          let trustedAbort = false;

          ac.signal.onabort = (e) => {
            trustedAbort = e.isTrusted;
            order.push("onabort-1");
          };
          ac.signal.addEventListener("abort", () => order.push("listener"));
          // Reassigning onabort keeps its position BEFORE listener!
          ac.signal.onabort = (e) => {
            trustedAbort = e.isTrusted;
            order.push("onabort-2");
          };

          const preAborted = ac.signal.aborted;
          ac.abort();
          ac.abort("ignored-second");

          let thrownName = "";
          let thrownIsDom = false;
          try {
            ac.signal.throwIfAborted();
          } catch (e) {
            thrownName = e.name;
            thrownIsDom = e instanceof DOMException && e instanceof Error;
          }

          // AbortSignal.abort(custom)
          const pre = AbortSignal.abort("custom-reason");

          // AbortSignal.any() with nested dependent flattening
          const a = new AbortController();
          const b = new AbortController();
          const c = new AbortController();
          const ab = AbortSignal.any([a.signal, b.signal]);
          const abc = AbortSignal.any([ab, c.signal]);
          let abcFired = false;
          abc.addEventListener("abort", () => { abcFired = true; });
          b.abort("from-b");

          // AbortSignal.timeout()
          const tSig = AbortSignal.timeout(20);
          const timeoutReasonName = await new Promise((resolve) => {
            tSig.addEventListener("abort", () => {
              resolve(`${tSig.reason instanceof DOMException}:${tSig.reason.name}:${tSig.reason.code}`);
            });
          });

          // Request.signal & clone propagation
          const reqAc = new AbortController();
          const r1 = new Request("https://esp32.local/x", { signal: reqAc.signal });
          const r2 = r1.clone();
          const incomingOk = request.signal instanceof AbortSignal && !request.signal.aborted;
          reqAc.abort("req-stop");

          return Response.json({
            isEventTarget: ac.signal instanceof EventTarget,
            preAborted,
            postAborted: ac.signal.aborted,
            order,
            trustedAbort,
            thrownName,
            thrownIsDom,
            preReason: pre.reason,
            abcAborted: abc.aborted,
            abcReason: abc.reason,
            abcFired,
            timeoutReasonName,
            incomingOk,
            r1Aborted: r1.signal.aborted,
            r2Reason: r2.signal.reason,
          });
        }

        if (u.pathname === "/scheduler") {
          // Normal wait
          const t0 = Date.now();
          await scheduler.wait(20);
          const waited = true;

          // Canceled wait via AbortSignal.timeout()
          let cancelErr = "";
          const ac = new AbortController();
          setTimeout(() => ac.abort("stop-wait"), 15);
          try {
            await scheduler.wait(5000, { signal: ac.signal });
          } catch (e) {
            cancelErr = String(e);
          }

          return Response.json({ waited, cancelErr });
        }

        return new Response("not found", { status: 404 });
      }
    };
  )JS";

  auto script = kj::atomicRefcounted<workerd::Worker::Script>(
      kj::atomicAddRef(*isolate), workerCode, "worker.js"_kj);
  auto worker = kj::atomicRefcounted<workerd::Worker>(kj::atomicAddRef(*script));
  auto entrypoint = workerd::newEspWorkerEntrypoint(
      kj::atomicAddRef(*worker), eventPort.getTimer(), headerTable);

  auto runReq = [&](kj::HttpMethod method, kj::StringPtr path) {
    kj::HttpHeaders reqHeaders(headerTable);
    MemoryInputStream reqBody(nullptr);
    CaptureResponse resp(headerTable);
    entrypoint->request(method, path, reqHeaders, reqBody, resp).wait(waitScope);
    return resp;
  };

  // 1. Event & EventTarget
  {
    auto resp = runReq(kj::HttpMethod::GET, "/events");
    auto body = resp.bodyAsString();
    std::printf("Events: status=%u body=%s\n", resp.statusCode, body.cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(std::strstr(body.cStr(), "\"constants\":[0,1,2,3]") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"isTrustedUser\":false") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"notCanceled1\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(),
        "\"log\":[\"onping\",\"fn:ping:this=true:phase=2:path=1\",\"obj:ping\",\"once\",\"with-signal\",\"obj:ping\"]") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"passiveCanceled\":false") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"activeCanceled\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"t3Log\":[\"first-throws\",\"second-stops\"]") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"redispatchName\":\"InvalidStateError\"") != nullptr);
  }

  // 2. AbortController, AbortSignal, Request.signal
  {
    auto resp = runReq(kj::HttpMethod::GET, "/abort");
    auto body = resp.bodyAsString();
    std::printf("Abort: status=%u body=%s\n", resp.statusCode, body.cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(std::strstr(body.cStr(), "\"isEventTarget\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"preAborted\":false") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"postAborted\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"order\":[\"onabort-2\",\"listener\"]") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"trustedAbort\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"thrownName\":\"AbortError\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"thrownIsDom\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"preReason\":\"custom-reason\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"abcAborted\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"abcReason\":\"from-b\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"abcFired\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"timeoutReasonName\":\"true:TimeoutError:23\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"incomingOk\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"r1Aborted\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"r2Reason\":\"req-stop\"") != nullptr);
  }

  // 3. scheduler.wait() + AbortSignal cancellation
  {
    auto resp = runReq(kj::HttpMethod::GET, "/scheduler");
    auto body = resp.bodyAsString();
    std::printf("Scheduler: status=%u body=%s\n", resp.statusCode, body.cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(std::strstr(body.cStr(), "\"waited\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "stop-wait") != nullptr);
  }

  std::printf("=== Host Checkpoint M2.2 PASSED ===\n");
  return 0;
}
