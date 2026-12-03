// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Milestone 2.1 host checkpoint: exercises true async awaitJs + timers
// (setTimeout/clearTimeout/setInterval/clearInterval/queueMicrotask/waitUntil),
// real workerd::api::TextEncoder/TextDecoder, real workerd::api::Blob/File,
// and real workerd::api::url::URL/URLSearchParams over ada-url.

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
  std::printf("=== Host Checkpoint M2.1: Timers + Encoding + Blob + URL ===\n");

  workerd::esp32::EspEventPort eventPort;
  kj::EventLoop loop(eventPort);
  kj::WaitScope waitScope(loop);
  kj::HttpHeaderTable headerTable;

  auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(1024 * 1024, 64 * 1024);

  const char* workerCode = R"JS(
    let waitUntilState = "pending";

    export default {
      async fetch(request, env, ctx) {
        const u = new URL(request.url, "http://esp32.local");

        if (u.pathname === "/timers") {
          const order = [];
          queueMicrotask(() => order.push("microtask"));

          // Cancelled timer should never fire
          let cancelledFired = false;
          const badId = setTimeout(() => { cancelledFired = true; }, 5);
          clearTimeout(badId);

          // Timer with extra arguments
          const argResult = await new Promise((resolve) => {
            setTimeout((a, b) => {
              order.push("timeout");
              resolve(`${a}:${b}`);
            }, 15, "hello", 42);
          });

          // Interval that ticks 3 times then clears itself
          let ticks = 0;
          await new Promise((resolve) => {
            const iv = setInterval(() => {
              ticks++;
              if (ticks === 3) {
                clearInterval(iv);
                resolve();
              }
            }, 10);
          });

          // Background waitUntil promise completes before request() finishes
          ctx.waitUntil(new Promise((resolve) => {
            setTimeout(() => {
              waitUntilState = "completed";
              resolve();
            }, 15);
          }));

          return Response.json({ order, cancelledFired, argResult, ticks });
        }

        if (u.pathname === "/waituntil-check") {
          return new Response(waitUntilState);
        }

        if (u.pathname === "/encoding") {
          const enc = new TextEncoder();
          const encoded = enc.encode("Hi 🌍");
          const loneSurrogate = enc.encode("\uD800");

          const buf = new Uint8Array(4);
          const intoRes = enc.encodeInto("Hi🌍!", buf);

          // Streaming decode splitting a 4-byte emoji across chunks
          const dec = new TextDecoder();
          const part1 = dec.decode(new Uint8Array([0xF0, 0x9F]), { stream: true });
          const part2 = dec.decode(new Uint8Array([0x8C, 0x8D]));

          // Fatal decoder throws TypeError on invalid UTF-8
          let fatalThrew = false;
          try {
            new TextDecoder("utf-8", { fatal: true }).decode(new Uint8Array([0xFF]));
          } catch (e) {
            fatalThrew = e instanceof TypeError;
          }

          // BOM stripping vs ignoreBOM
          const bomBytes = new Uint8Array([0xEF, 0xBB, 0xBF, 0x61]);
          const bomStripped = new TextDecoder().decode(bomBytes);
          const bomKept = new TextDecoder("utf-8", { ignoreBOM: true }).decode(bomBytes);

          return Response.json({
            encoding: enc.encoding,
            decEncoding: dec.encoding,
            encodedLen: encoded.length,
            loneHex: Array.from(loneSurrogate),
            intoRead: intoRes.read,
            intoWritten: intoRes.written,
            streamed: part1 + part2,
            fatalThrew,
            bomStrippedLen: bomStripped.length,
            bomKeptLen: bomKept.length,
          });
        }

        if (u.pathname === "/blob") {
          const inner = new Blob(["world"]);
          const combined = new Blob(
            ["hello\r\n", new Uint8Array([32]), inner],
            { type: "Text/Plain", endings: "native" }
          );
          const sliced = combined.slice(0, 5, "TEXT/CUSTOM");
          const slicedText = await sliced.text();
          const bytesArr = Array.from(await sliced.bytes());
          const ab = await sliced.arrayBuffer();

          const f = new File(["abc"], "test.txt", { type: "text/plain", lastModified: 1234 });

          if (request.method === "POST") {
            const reqBlob = await request.blob();
            return new Response(new Blob([await reqBlob.text(), ":", slicedText], {
              type: "text/x-blob-echo",
            }));
          }

          return Response.json({
            combinedSize: combined.size,
            combinedType: combined.type,
            combinedText: await combined.text(),
            slicedText,
            slicedType: sliced.type,
            bytesLen: bytesArr.length,
            abLen: ab.byteLength,
            fileName: f.name,
            fileMod: f.lastModified,
            fileText: await f.text(),
          });
        }

        if (u.pathname === "/url") {
          const parsed = new URL("/api/v1?b=2&a=1#frag", "https://example.com:8443/base");
          parsed.searchParams.append("c", "3");
          parsed.searchParams.sort();
          const afterSort = parsed.search;

          parsed.searchParams.delete("a", "wrong");
          const hasAfterWrongDelete = parsed.searchParams.has("a", "1");
          parsed.searchParams.delete("a", "1");
          const hasAfterRightDelete = parsed.searchParams.has("a");

          let invalidHrefThrew = false;
          try {
            parsed.href = "not a valid url";
          } catch (e) {
            invalidHrefThrew = e instanceof TypeError;
          }

          const sp = new URLSearchParams([["k", "1"], ["k", "2"], ["m", "x"]]);
          const iterated = [];
          for (const [k, v] of sp) {
            iterated.push(`${k}=${v}`);
          }

          return Response.json({
            origin: parsed.origin,
            protocol: parsed.protocol,
            hostname: parsed.hostname,
            port: parsed.port,
            pathname: parsed.pathname,
            hash: parsed.hash,
            afterSort,
            hasAfterWrongDelete,
            hasAfterRightDelete,
            hrefAfterDelete: parsed.search,
            invalidHrefThrew,
            canParseGood: URL.canParse("https://cloudflare.com"),
            canParseBad: URL.canParse("not a url"),
            parsedNull: URL.parse("not a url") === null,
            parsedOk: URL.parse("/x", "https://cf.dev")?.href,
            spAll: sp.getAll("k"),
            spSize: sp.size,
            iterated,
          });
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

  auto runReq = [&](kj::HttpMethod method,
                    kj::StringPtr path,
                    kj::StringPtr body = ""_kj,
                    kj::Maybe<kj::StringPtr> contentType = kj::none) {
    kj::HttpHeaders reqHeaders(headerTable);
    KJ_IF_SOME(ct, contentType) {
      reqHeaders.setPtr(kj::HttpHeaderId::CONTENT_TYPE, ct);
    }
    MemoryInputStream reqBody(body.asBytes());
    CaptureResponse resp(headerTable);
    entrypoint->request(method, path, reqHeaders, reqBody, resp).wait(waitScope);
    return resp;
  };

  // 1. Timers + awaitJs + waitUntil
  {
    auto resp = runReq(kj::HttpMethod::GET, "/timers");
    auto body = resp.bodyAsString();
    std::printf("Timers: status=%u body=%s\n", resp.statusCode, body.cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(std::strstr(body.cStr(), "\"order\":[\"microtask\",\"timeout\"]") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"cancelledFired\":false") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"argResult\":\"hello:42\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"ticks\":3") != nullptr);

    auto check = runReq(kj::HttpMethod::GET, "/waituntil-check");
    auto state = check.bodyAsString();
    std::printf("WaitUntil check: %s\n", state.cStr());
    KJ_ASSERT(state == "completed");
  }

  // 2. TextEncoder / TextDecoder
  {
    auto resp = runReq(kj::HttpMethod::GET, "/encoding");
    auto body = resp.bodyAsString();
    std::printf("Encoding: status=%u body=%s\n", resp.statusCode, body.cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(std::strstr(body.cStr(), "\"encoding\":\"utf-8\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"encodedLen\":7") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"loneHex\":[239,191,189]") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"intoRead\":2") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"intoWritten\":2") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"streamed\":\"🌍\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"fatalThrew\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"bomStrippedLen\":1") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"bomKeptLen\":2") != nullptr);
  }

  // 3. Blob / File + Body round-trip
  {
    auto resp = runReq(kj::HttpMethod::GET, "/blob");
    auto body = resp.bodyAsString();
    std::printf("Blob GET: status=%u body=%s\n", resp.statusCode, body.cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(std::strstr(body.cStr(), "\"combinedSize\":12") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"combinedType\":\"text/plain\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"slicedText\":\"hello\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"slicedType\":\"text/custom\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"bytesLen\":5") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"abLen\":5") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"fileName\":\"test.txt\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"fileMod\":1234") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"fileText\":\"abc\"") != nullptr);

    auto post = runReq(kj::HttpMethod::POST, "/blob", "payload"_kj, "text/plain"_kj);
    auto postBody = post.bodyAsString();
    std::printf("Blob POST: status=%u ct=%s body=%s\n", post.statusCode,
        post.headers.get(kj::HttpHeaderId::CONTENT_TYPE).orDefault("").cStr(), postBody.cStr());
    KJ_ASSERT(post.statusCode == 200);
    KJ_ASSERT(postBody == "payload:hello");
    KJ_ASSERT(post.headers.get(kj::HttpHeaderId::CONTENT_TYPE).orDefault("") == "text/x-blob-echo");
  }

  // 4. URL / URLSearchParams (real ada-url)
  {
    auto resp = runReq(kj::HttpMethod::GET, "/url");
    auto body = resp.bodyAsString();
    std::printf("URL: status=%u body=%s\n", resp.statusCode, body.cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(std::strstr(body.cStr(), "\"origin\":\"https://example.com:8443\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"afterSort\":\"?a=1&b=2&c=3\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"hasAfterWrongDelete\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"hasAfterRightDelete\":false") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"hrefAfterDelete\":\"?b=2&c=3\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"invalidHrefThrew\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"canParseGood\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"canParseBad\":false") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"parsedNull\":true") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"parsedOk\":\"https://cf.dev/x\"") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"spAll\":[\"1\",\"2\"]") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"spSize\":3") != nullptr);
    KJ_ASSERT(std::strstr(body.cStr(), "\"iterated\":[\"k=1\",\"k=2\",\"m=x\"]") != nullptr);
  }

  std::printf("=== Host Checkpoint M2.1 PASSED ===\n");
  return 0;
}
