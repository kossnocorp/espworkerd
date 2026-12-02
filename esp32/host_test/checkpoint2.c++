// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Checkpoint 2 (host): End-to-end test of real workerd::api::Headers,
// workerd::api::{Body, Request, Response}, workerd::FeatureFlags,
// workerd::Worker::{Isolate, Script, Lock}, and workerd::WorkerInterface::request()
// serving an ES module Worker returning "Hello, cruel world!".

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

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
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
      kj::Maybe<uint64_t> expectedBodySize) override {
    statusCode = code;
    statusText = kj::str(text);
    headers = hdrs.clone();
    return kj::heap<MemoryOutputStream>(body);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders&) override {
    KJ_UNIMPLEMENTED("WebSocket not used in checkpoint2");
  }

  uint statusCode = 0;
  kj::String statusText;
  kj::HttpHeaders headers;
  kj::Vector<kj::byte> body;
};

}  // namespace

int main() {
  std::printf("=== Host Checkpoint 2: real workerd + QuickJS-NG ===\n");

  workerd::esp32::EspEventPort eventPort;
  kj::EventLoop loop(eventPort);
  kj::WaitScope waitScope(loop);

  kj::HttpHeaderTable headerTable;

  // Create real Worker::Isolate + Worker::Script + Worker + WorkerInterface
  auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(512 * 1024, 64 * 1024);

  const char* workerCode = R"JS(
    export default {
      async fetch(request, env, ctx) {
        console.log("Incoming request:", request.method, request.url);
        const url = request.url;

        // Exercise real workerd::api::Headers
        if (url === "/headers-test") {
          const h = new Headers({ "X-Custom": "alpha", "Content-Type": "text/plain" });
          h.append("X-Custom", "beta");
          h.append("Set-Cookie", "a=1");
          h.append("Set-Cookie", "b=2");
          const pairs = [];
          h.forEach((v, k) => pairs.push(`${k}=${v}`));
          return Response.json({
            custom: h.get("x-custom"),
            hasCt: h.has("content-type"),
            cookies: h.getSetCookie(),
            pairs,
            reqHeader: request.headers.get("x-test-in"),
          });
        }

        if (request.method === "POST" && url === "/echo") {
          const body = await request.text();
          return new Response(`echo:${body}`, {
            status: 201,
            headers: { "X-Echo": "yes" },
          });
        }

        return new Response("Hello, cruel world!", {
          status: 200,
          headers: {
            "X-Powered-By": "workerd-esp32",
            "X-Greeting": env.GREETING || "default",
          },
        });
      }
    };
  )JS";

  auto script = kj::atomicRefcounted<workerd::Worker::Script>(
      kj::atomicAddRef(*isolate), workerCode, "worker.js"_kj);
  auto worker = kj::atomicRefcounted<workerd::Worker>(
      kj::atomicAddRef(*script), kj::str(R"({"GREETING":"from-esp32"})"));
  auto entrypoint = workerd::newEspWorkerEntrypoint(
      kj::atomicAddRef(*worker), eventPort.getTimer(), headerTable);

  // Test 1: GET / -> 200 "Hello, cruel world!"
  {
    kj::HttpHeaders reqHeaders(headerTable);
    MemoryInputStream reqBody(nullptr);
    CaptureResponse resp(headerTable);

    entrypoint->request(kj::HttpMethod::GET, "/", reqHeaders, reqBody, resp).wait(waitScope);

    kj::String bodyStr = kj::heapString(
        reinterpret_cast<const char*>(resp.body.begin()), resp.body.size());
    std::printf("Test 1: status=%u body=\"%s\"\n", resp.statusCode, bodyStr.cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(bodyStr == "Hello, cruel world!");
    KJ_ASSERT(resp.headers.get(kj::HttpHeaderId::CONTENT_TYPE).orDefault("") ==
              "text/plain;charset=UTF-8");
  }

  // Test 2: GET /headers-test (exercises real workerd::api::Headers!)
  {
    kj::HttpHeaders reqHeaders(headerTable);
    reqHeaders.addPtrPtr("X-Test-In", "hello-from-kj");
    MemoryInputStream reqBody(nullptr);
    CaptureResponse resp(headerTable);

    entrypoint->request(kj::HttpMethod::GET, "/headers-test", reqHeaders, reqBody, resp)
        .wait(waitScope);

    kj::String bodyStr = kj::heapString(
        reinterpret_cast<const char*>(resp.body.begin()), resp.body.size());
    std::printf("Test 2: status=%u body=%s\n", resp.statusCode, bodyStr.cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(resp.headers.get(kj::HttpHeaderId::CONTENT_TYPE).orDefault("") ==
              "application/json");
    KJ_ASSERT(std::strstr(bodyStr.cStr(), "\"custom\":\"alpha, beta\"") != nullptr);
    KJ_ASSERT(std::strstr(bodyStr.cStr(), "\"reqHeader\":\"hello-from-kj\"") != nullptr);
    KJ_ASSERT(std::strstr(bodyStr.cStr(), "\"a=1\",\"b=2\"") != nullptr);
  }

  // Test 3: POST /echo with body
  {
    kj::HttpHeaders reqHeaders(headerTable);
    kj::StringPtr payload = "ping-123"_kj;
    MemoryInputStream reqBody(payload.asBytes());
    CaptureResponse resp(headerTable);

    entrypoint->request(kj::HttpMethod::POST, "/echo", reqHeaders, reqBody, resp).wait(waitScope);

    kj::String bodyStr = kj::heapString(
        reinterpret_cast<const char*>(resp.body.begin()), resp.body.size());
    std::printf("Test 3: status=%u body=\"%s\"\n", resp.statusCode, bodyStr.cStr());
    KJ_ASSERT(resp.statusCode == 201);
    KJ_ASSERT(bodyStr == "echo:ping-123");
  }

  std::printf("=== Host Checkpoint 2 PASSED ===\n");
  return 0;
}
