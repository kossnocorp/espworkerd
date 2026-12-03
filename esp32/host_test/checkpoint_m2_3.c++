// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Milestone 2.3 Host Checkpoint:
// Verifies real upstream src/per_isolate/webstreams/*.ts running in QuickJS-NG:
//   - ReadableStream (default reader, BYOB byte reader, tee, async iteration, from)
//   - WritableStream, TransformStream, pipeThrough, pipeTo (+ AbortSignal), queuing strategies
//   - Lazy extensions: TextEncoderStream, TextDecoderStream, IdentityTransformStream, FixedLengthStream
//   - Blob.stream() (default + BYOB)
//   - Request/Response body streaming (body getter, bodyUsed, clone() teeing, text/json/bytes/blob)
//   - End-to-end async chunked HTTP Response streaming via kj::HttpService::Response

#include <workerd/esp32/esp-event-port.h>
#include <workerd/esp32/esp-worker.h>

#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/debug.h>
#include <kj/vector.h>

#include <cstdio>
#include <cstring>

namespace {

class BufferInputStream final: public kj::AsyncInputStream {
 public:
  explicit BufferInputStream(kj::ArrayPtr<const kj::byte> data): data(data) {}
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

class ChunkRecordingOutputStream final: public kj::AsyncOutputStream {
 public:
  ChunkRecordingOutputStream(kj::Vector<kj::String>& chunks, kj::Vector<kj::byte>& allBytes)
      : chunks(chunks),
        allBytes(allBytes) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    chunks.add(kj::heapString(reinterpret_cast<const char*>(buffer.begin()), buffer.size()));
    allBytes.addAll(buffer);
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    for (auto piece: pieces) {
      chunks.add(kj::heapString(reinterpret_cast<const char*>(piece.begin()), piece.size()));
      allBytes.addAll(piece);
    }
    return kj::READY_NOW;
  }

  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }

 private:
  kj::Vector<kj::String>& chunks;
  kj::Vector<kj::byte>& allBytes;
};

struct CapturedResponse final: public kj::HttpService::Response {
  uint statusCode = 0;
  kj::String statusText;
  kj::Maybe<uint64_t> expectedBodySize = kj::none;
  kj::Vector<kj::String> chunks;
  kj::Vector<kj::byte> body;

  kj::Own<kj::AsyncOutputStream> send(uint status,
      kj::StringPtr text,
      const kj::HttpHeaders&,
      kj::Maybe<uint64_t> expectedSize) override {
    statusCode = status;
    statusText = kj::str(text);
    expectedBodySize = expectedSize;
    return kj::heap<ChunkRecordingOutputStream>(chunks, body);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders&) override {
    KJ_UNIMPLEMENTED("WebSocket not used");
  }

  kj::String bodyStr() const {
    return kj::heapString(reinterpret_cast<const char*>(body.begin()), body.size());
  }
};

CapturedResponse dispatch(workerd::WorkerInterface& ep,
    kj::WaitScope& ws,
    const kj::HttpHeaderTable& table,
    kj::HttpMethod method,
    kj::StringPtr url,
    kj::StringPtr reqBodyStr = ""_kj) {
  kj::HttpHeaders reqHeaders(table);
  BufferInputStream bodyStream(reqBodyStr.asBytes());
  CapturedResponse resp;
  ep.request(method, url, reqHeaders, bodyStream, resp).wait(ws);
  return resp;
}

constexpr const char* kTestWorker = R"JS(
export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);

    // 1. ReadableStream default reader + tee + WritableStream + TransformStream + pipeTo/pipeThrough
    if (url.pathname === "/core") {
      // Basic ReadableStream + async iteration
      const rs = new ReadableStream({
        start(c) {
          c.enqueue("a");
          c.enqueue("b");
          c.enqueue("c");
          c.close();
        }
      });
      const collected = [];
      for await (const ch of rs) collected.push(ch);

      // tee()
      const [b1, b2] = new ReadableStream({
        start(c) { c.enqueue("x"); c.enqueue("y"); c.close(); }
      }).tee();
      const readAll = async (s) => {
        const r = s.getReader();
        let out = "";
        while (true) {
          const { value, done } = await r.read();
          if (done) break;
          out += value;
        }
        return out;
      };
      const [t1, t2] = await Promise.all([readAll(b1), readAll(b2)]);

      // TransformStream + pipeThrough + WritableStream + pipeTo + queuing strategies
      const upper = new TransformStream({
        transform(chunk, controller) {
          controller.enqueue(new TextEncoder().encode(chunk.toUpperCase()));
        }
      }, new CountQueuingStrategy({ highWaterMark: 4 }),
         new ByteLengthQueuingStrategy({ highWaterMark: 64 }));
      const sinkChunks = [];
      const ws = new WritableStream({
        write(chunk) { sinkChunks.push(new TextDecoder().decode(chunk)); }
      }, new ByteLengthQueuingStrategy({ highWaterMark: 64 }));
      await ReadableStream.from(["hi", " ", "esp32"]).pipeThrough(upper).pipeTo(ws);

      // pipeTo with AbortSignal
      const ac = new AbortController();
      let cancelledReason = null;
      const slowSrc = new ReadableStream({
        pull(controller) {
          return new Promise((resolve) => setTimeout(() => {
            controller.enqueue("tick");
            resolve();
          }, 15));
        },
        cancel(reason) {
          cancelledReason = reason;
        }
      });
      const slowDst = new WritableStream({ write() {} });
      setTimeout(() => ac.abort("stop-pipe"), 5);
      let abortCaught = null;
      try {
        await slowSrc.pipeTo(slowDst, { signal: ac.signal });
      } catch (e) {
        abortCaught = e;
      }

      return Response.json({
        collected: collected.join(","),
        tee: [t1, t2],
        piped: sinkChunks.join(""),
        abortCaught,
        cancelledReason,
      });
    }

    // 2. Byte stream + BYOB reader + Blob.stream()
    if (url.pathname === "/byob") {
      const blob = new Blob(["Hello BYOB ESP32!"], { type: "text/plain" });
      // Default reader on Blob.stream()
      const defReader = blob.stream().getReader();
      let defText = "";
      const dec = new TextDecoder();
      while (true) {
        const { value, done } = await defReader.read();
        if (done) break;
        defText += dec.decode(value, { stream: true });
      }
      defText += dec.decode();

      // BYOB reader on Blob.stream() reading in 5-byte chunks
      const byobReader = blob.stream().getReader({ mode: "byob" });
      const parts = [];
      while (true) {
        const buf = new Uint8Array(5);
        const { value, done } = await byobReader.read(buf);
        if (done) break;
        parts.push(new TextDecoder().decode(value));
      }

      return Response.json({
        defText,
        byobParts: parts,
        byobJoined: parts.join(""),
      });
    }

    // 3. Lazy extensions: TextEncoderStream, TextDecoderStream, IdentityTransformStream, FixedLengthStream
    if (url.pathname === "/extensions") {
      const encoded = ReadableStream.from(["hello ", "streams ", "\u2603"])
        .pipeThrough(new TextEncoderStream());
      const throughFixed = encoded.pipeThrough(new FixedLengthStream(17));
      const throughId = throughFixed.pipeThrough(new IdentityTransformStream());
      const decoded = throughId.pipeThrough(new TextDecoderStream());
      let out = "";
      for await (const s of decoded) out += s;
      return Response.json({ out });
    }

    // 4. Request/Response body streaming + clone() teeing + consumption methods
    if (url.pathname === "/body") {
      // Read incoming request.body as a ReadableStream
      const reqChunks = [];
      for await (const ch of request.body) {
        reqChunks.push(new TextDecoder().decode(ch));
      }

      // Construct Response from an async ReadableStream and clone() it
      const makeStream = () => new ReadableStream({
        async start(controller) {
          const enc = new TextEncoder();
          controller.enqueue(enc.encode('{"msg":'));
          await new Promise((r) => setTimeout(r, 5));
          controller.enqueue(enc.encode('"streamed"}'));
          controller.close();
        }
      });
      const r1 = new Response(makeStream(), { headers: { "Content-Type": "application/json" } });
      const usedBefore = r1.bodyUsed;
      const r2 = r1.clone();
      const [j1, t2] = await Promise.all([r1.json(), r2.text()]);
      const usedAfter = r1.bodyUsed;

      // Also test new Request(url, { method: "POST", body: readableStream })
      const postReq = new Request("http://example.com/upload", {
        method: "POST",
        body: new Blob(["uploaded-via-stream"]).stream(),
      });
      const postText = await postReq.text();

      return Response.json({
        reqBody: reqChunks.join(""),
        usedBefore,
        usedAfter,
        j1,
        t2,
        postText,
      });
    }

    // 5. Live async chunked HTTP Response streaming
    if (url.pathname === "/stream") {
      const enc = new TextEncoder();
      const stream = new ReadableStream({
        async start(controller) {
          for (let i = 1; i <= 3; i++) {
            await new Promise((r) => setTimeout(r, 8));
            controller.enqueue(enc.encode(`chunk-${i}\n`));
          }
          controller.close();
        }
      });
      return new Response(stream, {
        status: 200,
        headers: { "Content-Type": "text/plain; charset=utf-8" },
      });
    }

    return new Response("not found", { status: 404 });
  }
};
)JS";

}  // namespace

int main() {
  std::printf("=== Milestone 2.3 Host Checkpoint: Real Upstream Web Streams on QuickJS-NG ===\n");

  workerd::esp32::EspEventPort eventPort;
  kj::EventLoop loop(eventPort);
  kj::WaitScope waitScope(loop);
  kj::HttpHeaderTable headerTable;

  // Test eager isolate (PSRAM/host configuration: >= 1 MB)
  {
    auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(2 * 1024 * 1024, 128 * 1024);
    auto script = kj::atomicRefcounted<workerd::Worker::Script>(
        kj::atomicAddRef(*isolate), kTestWorker, "worker.js"_kj);
    auto worker = kj::atomicRefcounted<workerd::Worker>(kj::atomicAddRef(*script));
    auto ep = workerd::newEspWorkerEntrypoint(
        kj::atomicAddRef(*worker), eventPort.getTimer(), headerTable);

    // 1. Core Web Streams (Readable, Writable, Transform, tee, pipeThrough, pipeTo + AbortSignal)
    {
      auto resp = dispatch(*ep, waitScope, headerTable, kj::HttpMethod::GET, "http://localhost/core"_kj);
      std::printf("[1] /core -> status=%u body=%s\n", resp.statusCode, resp.bodyStr().cStr());
      KJ_ASSERT(resp.statusCode == 200);
      KJ_ASSERT(resp.bodyStr() ==
          "{\"collected\":\"a,b,c\",\"tee\":[\"xy\",\"xy\"],\"piped\":\"HI ESP32\","
          "\"abortCaught\":\"stop-pipe\",\"cancelledReason\":\"stop-pipe\"}"_kj);
    }

    // 2. Byte streams + BYOB reader + Blob.stream()
    {
      auto resp = dispatch(*ep, waitScope, headerTable, kj::HttpMethod::GET, "http://localhost/byob"_kj);
      std::printf("[2] /byob -> status=%u body=%s\n", resp.statusCode, resp.bodyStr().cStr());
      KJ_ASSERT(resp.statusCode == 200);
      KJ_ASSERT(resp.bodyStr() ==
          "{\"defText\":\"Hello BYOB ESP32!\",\"byobParts\":[\"Hello\",\" BYOB\",\" ESP3\",\"2!\"],"
          "\"byobJoined\":\"Hello BYOB ESP32!\"}"_kj);
    }

    // 3. Lazy extensions: TextEncoderStream, FixedLengthStream, IdentityTransformStream, TextDecoderStream
    {
      auto resp = dispatch(
          *ep, waitScope, headerTable, kj::HttpMethod::GET, "http://localhost/extensions"_kj);
      std::printf("[3] /extensions -> status=%u body=%s\n", resp.statusCode, resp.bodyStr().cStr());
      KJ_ASSERT(resp.statusCode == 200);
      KJ_ASSERT(resp.bodyStr() == "{\"out\":\"hello streams \xE2\x98\x83\"}"_kj);
    }

    // 4. Request/Response body streaming + clone() teeing + consumption methods
    {
      auto resp = dispatch(*ep, waitScope, headerTable, kj::HttpMethod::POST,
          "http://localhost/body"_kj, "incoming-stream-payload"_kj);
      std::printf("[4] /body -> status=%u body=%s\n", resp.statusCode, resp.bodyStr().cStr());
      KJ_ASSERT(resp.statusCode == 200);
      KJ_ASSERT(resp.bodyStr() ==
          "{\"reqBody\":\"incoming-stream-payload\",\"usedBefore\":false,\"usedAfter\":true,"
          "\"j1\":{\"msg\":\"streamed\"},\"t2\":\"{\\\"msg\\\":\\\"streamed\\\"}\","
          "\"postText\":\"uploaded-via-stream\"}"_kj);
    }

    // 5. Live async chunked HTTP Response streaming
    {
      auto resp = dispatch(*ep, waitScope, headerTable, kj::HttpMethod::GET, "http://localhost/stream"_kj);
      std::printf("[5] /stream -> status=%u chunked=%s chunks=%zu body=%s\n",
          resp.statusCode,
          resp.expectedBodySize == kj::none ? "true" : "false",
          resp.chunks.size(),
          resp.bodyStr().cStr());
      KJ_ASSERT(resp.statusCode == 200);
      KJ_ASSERT(resp.expectedBodySize == kj::none);
      KJ_ASSERT(resp.chunks.size() == 3);
      KJ_ASSERT(resp.chunks[0] == "chunk-1\n"_kj);
      KJ_ASSERT(resp.chunks[1] == "chunk-2\n"_kj);
      KJ_ASSERT(resp.chunks[2] == "chunk-3\n"_kj);
      KJ_ASSERT(resp.bodyStr() == "chunk-1\nchunk-2\nchunk-3\n"_kj);
    }
  }

  // 6. Test lazy-mode isolates (< 1 MB):
  // (a) non-streaming worker at 256 KB verifying 0-overhead lazy globals
  // (b) streaming worker at 768 KB verifying lazy-loading triggers cleanly on first use
  {
    auto lazyIso = kj::atomicRefcounted<workerd::Worker::Isolate>(256 * 1024, 64 * 1024);
    auto lazyScript = kj::atomicRefcounted<workerd::Worker::Script>(
        kj::atomicAddRef(*lazyIso),
        "export default { fetch() { return new Response('no-streams-ok'); } };"_kj,
        "lazy.js"_kj);
    auto lazyWorker = kj::atomicRefcounted<workerd::Worker>(kj::atomicAddRef(*lazyScript));
    auto lazyEp = workerd::newEspWorkerEntrypoint(
        kj::atomicAddRef(*lazyWorker), eventPort.getTimer(), headerTable);
    auto resp = dispatch(*lazyEp, waitScope, headerTable, kj::HttpMethod::GET, "http://localhost/"_kj);
    std::printf("[6a] lazy non-streaming isolate -> status=%u body=%s\n",
        resp.statusCode, resp.bodyStr().cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(resp.bodyStr() == "no-streams-ok"_kj);
  }
  {
    auto lazyIso = kj::atomicRefcounted<workerd::Worker::Isolate>(768 * 1024, 128 * 1024);
    auto lazyScript = kj::atomicRefcounted<workerd::Worker::Script>(
        kj::atomicAddRef(*lazyIso),
        "export default { async fetch() {\n"
        "  const rs = new ReadableStream({ start(c) { c.enqueue(new TextEncoder().encode('lazy-stream-ok')); c.close(); } });\n"
        "  return new Response(rs);\n"
        "} };"_kj,
        "lazy-stream.js"_kj);
    auto lazyWorker = kj::atomicRefcounted<workerd::Worker>(kj::atomicAddRef(*lazyScript));
    auto lazyEp = workerd::newEspWorkerEntrypoint(
        kj::atomicAddRef(*lazyWorker), eventPort.getTimer(), headerTable);
    auto resp = dispatch(*lazyEp, waitScope, headerTable, kj::HttpMethod::GET, "http://localhost/"_kj);
    std::printf("[6b] lazy streaming isolate -> status=%u chunked=%s body=%s\n",
        resp.statusCode, resp.expectedBodySize == kj::none ? "true" : "false", resp.bodyStr().cStr());
    KJ_ASSERT(resp.statusCode == 200);
    KJ_ASSERT(resp.expectedBodySize == kj::none);
    KJ_ASSERT(resp.bodyStr() == "lazy-stream-ok"_kj);
  }

  std::printf("ALL MILESTONE 2.3 HOST CHECKS PASSED!\n");
  return 0;
}
