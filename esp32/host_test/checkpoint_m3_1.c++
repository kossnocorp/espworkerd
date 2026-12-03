// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Checkpoint M3.1 (host): End-to-end tests for outbound `globalThis.fetch(input, init?)`
// against a local loopback HTTP/1.1 test server:
//  - GET / POST (string, Uint8Array, Blob, ReadableStream bodies) + URL / Request inputs
//  - Immutable response headers, status, statusText, url, redirected, 204/HEAD null body
//  - Redirect modes: follow (relative + 303 POST->GET), manual, error
//  - Streaming chunked response via resp.body.getReader(), streaming proxy passthrough, cancel()
//  - Concurrent Promise.all([fetch(...), fetch(...)])
//  - AbortSignal.timeout(), pre-aborted AbortSignal, and unconsumed body cleanup
//  - Error handling (bad URL, unsupported scheme, connection refused)

#include <workerd/esp32/esp-event-port.h>
#include <workerd/io/worker-interface.h>
#include <workerd/io/worker.h>

#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/debug.h>
#include <kj/vector.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {

// Minimal multi-connection loopback HTTP/1.1 server for deterministic outbound fetch tests.
class LocalTestServer {
 public:
  LocalTestServer() {
    listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    KJ_ASSERT(listenFd >= 0);
    int yes = 1;
    ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;  // ephemeral port
    KJ_ASSERT(::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    KJ_ASSERT(::listen(listenFd, 16) == 0);

    socklen_t len = sizeof(addr);
    KJ_ASSERT(::getsockname(listenFd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    port = ntohs(addr.sin_port);

    acceptThread = std::thread([this]() { acceptLoop(); });
  }

  ~LocalTestServer() {
    stopping.store(true);
    if (listenFd >= 0) {
      ::shutdown(listenFd, SHUT_RDWR);
      ::close(listenFd);
      listenFd = -1;
    }
    if (acceptThread.joinable()) {
      acceptThread.join();
    }
  }

  uint16_t getPort() const {
    return port;
  }

 private:
  int listenFd = -1;
  uint16_t port = 0;
  std::atomic<bool> stopping{false};
  std::thread acceptThread;

  static void sendAll(int fd, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
      ssize_t w = ::send(fd, data.data() + sent, data.size() - sent, 0);
      if (w <= 0) return;
      sent += static_cast<size_t>(w);
    }
  }

  static void handleClient(int fd) {
    KJ_DEFER({ ::close(fd); });
    std::string raw;
    char buf[1024];
    size_t headerEnd = std::string::npos;
    while (headerEnd == std::string::npos) {
      struct pollfd pfd = { fd, POLLIN, 0 };
      if (::poll(&pfd, 1, 2000) <= 0) return;
      ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
      if (r <= 0) return;
      raw.append(buf, static_cast<size_t>(r));
      size_t pos = raw.find("\r\n\r\n");
      if (pos != std::string::npos) {
        headerEnd = pos + 4;
      }
    }

    std::string head = raw.substr(0, headerEnd - 4);
    size_t lineEnd = head.find("\r\n");
    std::string reqLine = (lineEnd == std::string::npos) ? head : head.substr(0, lineEnd);
    size_t sp1 = reqLine.find(' ');
    size_t sp2 = (sp1 != std::string::npos) ? reqLine.find(' ', sp1 + 1) : std::string::npos;
    std::string method = (sp1 != std::string::npos) ? reqLine.substr(0, sp1) : "GET";
    std::string target =
        (sp1 != std::string::npos && sp2 != std::string::npos) ? reqLine.substr(sp1 + 1, sp2 - sp1 - 1) : "/";

    size_t contentLength = 0;
    std::string xToken;
    std::string contentType;
    if (lineEnd != std::string::npos) {
      size_t p = lineEnd + 2;
      while (p < head.size()) {
        size_t e = head.find("\r\n", p);
        std::string line = (e == std::string::npos) ? head.substr(p) : head.substr(p, e - p);
        size_t c = line.find(':');
        if (c != std::string::npos) {
          std::string k = line.substr(0, c);
          std::string v = line.substr(c + 1);
          while (!v.empty() && (v[0] == ' ' || v[0] == '\t')) v.erase(v.begin());
          for (char& ch: k) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
          }
          if (k == "content-length") {
            contentLength = static_cast<size_t>(std::stoul(v));
          } else if (k == "x-token") {
            xToken = v;
          } else if (k == "content-type") {
            contentType = v;
          }
        }
        if (e == std::string::npos) break;
        p = e + 2;
      }
    }

    std::string body = raw.substr(headerEnd);
    while (body.size() < contentLength) {
      struct pollfd pfd = { fd, POLLIN, 0 };
      if (::poll(&pfd, 1, 2000) <= 0) break;
      ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
      if (r <= 0) break;
      body.append(buf, static_cast<size_t>(r));
    }
    if (body.size() > contentLength) body.resize(contentLength);

    if (target == "/hello") {
      std::string payload = "{\"greeting\":\"hello from upstream\",\"method\":\"" + method + "\"}";
      std::string resp =
          "HTTP/1.1 200 OK\r\n"
          "Content-Type: application/json\r\n"
          "X-Upstream: yes\r\n"
          "Content-Length: " + std::to_string(payload.size()) + "\r\n"
          "Connection: close\r\n\r\n";
      if (method != "HEAD") resp += payload;
      sendAll(fd, resp);
      return;
    }

    if (target == "/echo") {
      std::string payload = method + "|" + xToken + "|" + contentType + "|" + body;
      std::string resp =
          "HTTP/1.1 201 Created\r\n"
          "Content-Type: text/plain\r\n"
          "Content-Length: " + std::to_string(payload.size()) + "\r\n"
          "Connection: close\r\n\r\n" + payload;
      sendAll(fd, resp);
      return;
    }

    if (target == "/redirect-302") {
      sendAll(fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: /redirect-target\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n\r\n");
      return;
    }

    if (target == "/redirect-303") {
      sendAll(fd,
          "HTTP/1.1 303 See Other\r\n"
          "Location: /redirect-target\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n\r\n");
      return;
    }

    if (target == "/redirect-target") {
      std::string payload = "arrived:" + method + ":" + body;
      sendAll(fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Type: text/plain\r\n"
          "Content-Length: " + std::to_string(payload.size()) + "\r\n"
          "Connection: close\r\n\r\n" + payload);
      return;
    }

    if (target == "/no-content") {
      sendAll(fd,
          "HTTP/1.1 204 No Content\r\n"
          "X-Empty: 1\r\n"
          "Connection: close\r\n\r\n");
      return;
    }

    if (target == "/chunked") {
      sendAll(fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Type: text/plain\r\n"
          "Transfer-Encoding: chunked\r\n"
          "Connection: close\r\n\r\n");
      for (int i = 1; i <= 4; ++i) {
        std::string part = "part-" + std::to_string(i) + ";";
        char hdr[32];
        std::snprintf(hdr, sizeof(hdr), "%zx\r\n", part.size());
        sendAll(fd, std::string(hdr) + part + "\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
      }
      sendAll(fd, "0\r\n\r\n");
      return;
    }

    if (target.rfind("/slow", 0) == 0) {
      int delayMs = 40;
      std::string id = "x";
      size_t q = target.find('?');
      if (q != std::string::npos) {
        std::string qs = target.substr(q + 1);
        size_t msPos = qs.find("ms=");
        if (msPos != std::string::npos) delayMs = std::stoi(qs.substr(msPos + 3));
        size_t idPos = qs.find("id=");
        if (idPos != std::string::npos) {
          size_t amp = qs.find('&', idPos);
          id = qs.substr(idPos + 3, amp == std::string::npos ? std::string::npos : amp - (idPos + 3));
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
      std::string payload = "slow:" + id;
      sendAll(fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Type: text/plain\r\n"
          "Content-Length: " + std::to_string(payload.size()) + "\r\n"
          "Connection: close\r\n\r\n" + payload);
      return;
    }

    sendAll(fd,
        "HTTP/1.1 404 Not Found\r\n"
        "Content-Length: 9\r\n"
        "Connection: close\r\n\r\nnot found");
  }

  void acceptLoop() {
    while (!stopping.load()) {
      struct pollfd pfd = { listenFd, POLLIN, 0 };
      int pr = ::poll(&pfd, 1, 50);
      if (pr <= 0) continue;
      int clientFd = ::accept(listenFd, nullptr, nullptr);
      if (clientFd >= 0) {
        std::thread([clientFd]() { handleClient(clientFd); }).detach();
      }
    }
  }
};

class EmptyInputStream final: public kj::AsyncInputStream {
 public:
  kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
    return size_t{0};
  }
};

struct CapturedResponse {
  uint statusCode = 0;
  kj::Maybe<uint64_t> expectedBodySize = kj::none;
  kj::Vector<kj::byte> body;
  kj::String bodyStr() const {
    return kj::heapString(reinterpret_cast<const char*>(body.begin()), body.size());
  }
};

class CaptureHttpResponse final: public kj::HttpService::Response {
 public:
  explicit CaptureHttpResponse(CapturedResponse& out): out(out) {}

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr,
      const kj::HttpHeaders&,
      kj::Maybe<uint64_t> expectedBodySize) override {
    out.statusCode = statusCode;
    out.expectedBodySize = expectedBodySize;
    class VecOut final: public kj::AsyncOutputStream {
     public:
      explicit VecOut(kj::Vector<kj::byte>& v): v(v) {}
      kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buf) override {
        v.addAll(buf);
        return kj::READY_NOW;
      }
      kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
        for (auto p: pieces) v.addAll(p);
        return kj::READY_NOW;
      }
      kj::Promise<void> whenWriteDisconnected() override {
        return kj::NEVER_DONE;
      }
     private:
      kj::Vector<kj::byte>& v;
    };
    return kj::heap<VecOut>(out.body);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders&) override {
    KJ_UNIMPLEMENTED("no ws");
  }

 private:
  CapturedResponse& out;
};

CapturedResponse dispatch(workerd::WorkerInterface& ep,
    kj::WaitScope& waitScope,
    const kj::HttpHeaderTable& headerTable,
    kj::StringPtr url) {
  kj::HttpHeaders reqHeaders(headerTable);
  EmptyInputStream reqBody;
  CapturedResponse captured;
  CaptureHttpResponse resp(captured);
  ep.request(kj::HttpMethod::GET, url, reqHeaders, reqBody, resp).wait(waitScope);
  return captured;
}

}  // namespace

int main() {
  std::signal(SIGPIPE, SIG_IGN);
  std::printf("=== Milestone 3.1 Host Checkpoint: Outbound fetch() ===\n");

  LocalTestServer server;
  uint16_t port = server.getPort();
  std::printf("Loopback test server listening on 127.0.0.1:%u\n", port);

  workerd::esp32::EspEventPort eventPort;
  kj::EventLoop loop(eventPort);
  kj::WaitScope waitScope(loop);
  kj::HttpHeaderTable headerTable;

  auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(2 * 1024 * 1024, 128 * 1024);
  auto workerCode = kj::str(R"JS(
export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    const base = `http://127.0.0.1:)JS",
      port,
      R"JS(`;

    if (url.pathname === "/basic") {
      const r1 = await fetch(`${base}/hello`);
      const data1 = await r1.json();
      let immutableThrew = false;
      try { r1.headers.set("X-Mutate", "nope"); } catch (e) { immutableThrew = (e instanceof TypeError); }

      // fetch(new URL(...))
      const r2 = await fetch(new URL(`${base}/hello`));
      const t2 = await r2.text();

      // HEAD & 204 null body
      const rHead = await fetch(`${base}/hello`, { method: "HEAD" });
      const r204 = await fetch(`${base}/no-content`);

      // Unconsumed body (must not hang or leak when request completes)
      const rUnconsumed = await fetch(`${base}/chunked`);

      return Response.json({
        status: r1.status,
        ok: r1.ok,
        redirected: r1.redirected,
        url: r1.url,
        upstreamHdr: r1.headers.get("x-upstream"),
        immutableThrew,
        greeting: data1.greeting,
        urlInputOk: t2.includes("hello from upstream"),
        headBodyNull: rHead.body === null,
        noContentStatus: r204.status,
        noContentBodyNull: r204.body === null,
        unconsumedStatus: rUnconsumed.status,
      });
    }

    if (url.pathname === "/post") {
      // 1. String body + custom header
      const rStr = await fetch(`${base}/echo`, {
        method: "POST",
        headers: { "X-Token": "tok1" },
        body: "hello-str",
      });
      // 2. Uint8Array body
      const rU8 = await fetch(new Request(`${base}/echo`, {
        method: "POST",
        headers: { "X-Token": "tok2", "Content-Type": "application/octet-stream" },
        body: new TextEncoder().encode("u8-bytes"),
      }));
      // 3. Blob body
      const rBlob = await fetch(`${base}/echo`, {
        method: "POST",
        headers: { "X-Token": "tok3" },
        body: new Blob(["blob-data"], { type: "text/x-blob" }),
      });
      // 4. ReadableStream body
      const rs = new ReadableStream({
        start(c) {
          c.enqueue(new TextEncoder().encode("stream-"));
          c.enqueue(new TextEncoder().encode("body"));
          c.close();
        },
      });
      const rStream = await fetch(`${base}/echo`, {
        method: "POST",
        headers: { "X-Token": "tok4", "Content-Type": "text/plain" },
        body: rs,
      });

      return Response.json({
        strStatus: rStr.status,
        strBody: await rStr.text(),
        u8Body: await rU8.text(),
        blobBody: await rBlob.text(),
        streamBody: await rStream.text(),
      });
    }

    if (url.pathname === "/redirects") {
      const rFollow = await fetch(`${base}/redirect-302`);
      const followText = await rFollow.text();

      const r303 = await fetch(`${base}/redirect-303`, {
        method: "POST",
        body: "should-be-dropped",
      });
      const text303 = await r303.text();

      const rManual = await fetch(`${base}/redirect-302`, { redirect: "manual" });

      let errorRejected = false;
      try {
        await fetch(`${base}/redirect-302`, { redirect: "error" });
      } catch (e) {
        errorRejected = (e instanceof TypeError);
      }

      return Response.json({
        followStatus: rFollow.status,
        followRedirected: rFollow.redirected,
        followEndsTarget: rFollow.url.endsWith("/redirect-target"),
        followText,
        text303,
        manualStatus: rManual.status,
        manualRedirected: rManual.redirected,
        manualLoc: rManual.headers.get("location"),
        errorRejected,
      });
    }

    if (url.pathname === "/stream") {
      // Read chunk-by-chunk
      const r1 = await fetch(`${base}/chunked`);
      const reader = r1.body.getReader();
      const dec = new TextDecoder();
      let chunks = 0;
      let text = "";
      while (true) {
        const { done, value } = await reader.read();
        if (done) break;
        chunks++;
        text += dec.decode(value, { stream: true });
      }

      // Cancel mid-stream
      const r2 = await fetch(`${base}/chunked`);
      const reader2 = r2.body.getReader();
      const first = await reader2.read();
      await reader2.cancel("done early");

      return Response.json({
        chunks,
        text,
        firstNonEmpty: !first.done && first.value.byteLength > 0,
      });
    }

    if (url.pathname === "/proxy") {
      // Stream directly from upstream fetch() into outgoing Response!
      const upstream = await fetch(`${base}/chunked`);
      return new Response(upstream.body, {
        status: upstream.status,
        headers: { "Content-Type": "text/plain" },
      });
    }

    if (url.pathname === "/concurrent") {
      const t0 = Date.now();
      const [ra, rb] = await Promise.all([
        fetch(`${base}/slow?ms=40&id=a`),
        fetch(`${base}/slow?ms=40&id=b`),
      ]);
      const [ta, tb] = await Promise.all([ra.text(), rb.text()]);
      return Response.json({ ta, tb, elapsedMs: Date.now() - t0 });
    }

    if (url.pathname === "/abort-errors") {
      // 1. AbortSignal.timeout
      let timeoutName = "";
      try {
        await fetch(`${base}/slow?ms=500&id=late`, { signal: AbortSignal.timeout(35) });
      } catch (e) {
        timeoutName = e.name || String(e);
      }

      // 2. Pre-aborted signal with custom reason
      let preReason = "";
      try {
        await fetch(`${base}/hello`, { signal: AbortSignal.abort("already-aborted") });
      } catch (e) {
        preReason = String(e);
      }

      // 3. Unsupported scheme
      let schemeErr = false;
      try {
        await fetch("ftp://example.com/file");
      } catch (e) {
        schemeErr = (e instanceof TypeError);
      }

      // 4. Connection refused (port 1)
      let netErr = false;
      try {
        await fetch("http://127.0.0.1:1/nope");
      } catch (e) {
        netErr = (e instanceof TypeError);
      }

      return Response.json({ timeoutName, preReason, schemeErr, netErr });
    }

    return new Response("unknown", { status: 404 });
  }
};
)JS");

  auto script = kj::atomicRefcounted<workerd::Worker::Script>(
      kj::atomicAddRef(*isolate), workerCode, "m3_1.js"_kj);
  auto worker = kj::atomicRefcounted<workerd::Worker>(kj::atomicAddRef(*script));
  auto ep = workerd::newEspWorkerEntrypoint(
      kj::atomicAddRef(*worker), eventPort.getTimer(), headerTable);

  // 1. Basic GET + URL input + immutable headers + HEAD/204 + unconsumed body
  {
    auto r = dispatch(*ep, waitScope, headerTable, "http://localhost/basic"_kj);
    std::printf("[1] /basic -> status=%u body=%s\n", r.statusCode, r.bodyStr().cStr());
    KJ_ASSERT(r.statusCode == 200);
    auto b = r.bodyStr();
    KJ_ASSERT(b.find("\"status\":200") != kj::none);
    KJ_ASSERT(b.find("\"ok\":true") != kj::none);
    KJ_ASSERT(b.find("\"redirected\":false") != kj::none);
    KJ_ASSERT(b.find("\"upstreamHdr\":\"yes\"") != kj::none);
    KJ_ASSERT(b.find("\"immutableThrew\":true") != kj::none);
    KJ_ASSERT(b.find("\"greeting\":\"hello from upstream\"") != kj::none);
    KJ_ASSERT(b.find("\"urlInputOk\":true") != kj::none);
    KJ_ASSERT(b.find("\"headBodyNull\":true") != kj::none);
    KJ_ASSERT(b.find("\"noContentStatus\":204") != kj::none);
    KJ_ASSERT(b.find("\"noContentBodyNull\":true") != kj::none);
    KJ_ASSERT(b.find("\"unconsumedStatus\":200") != kj::none);
  }

  // 2. POST bodies (string, Uint8Array, Blob, ReadableStream)
  {
    auto r = dispatch(*ep, waitScope, headerTable, "http://localhost/post"_kj);
    std::printf("[2] /post -> status=%u body=%s\n", r.statusCode, r.bodyStr().cStr());
    KJ_ASSERT(r.statusCode == 200);
    auto b = r.bodyStr();
    KJ_ASSERT(b.find("\"strStatus\":201") != kj::none);
    KJ_ASSERT(b.find("\"strBody\":\"POST|tok1|text/plain;charset=UTF-8|hello-str\"") != kj::none);
    KJ_ASSERT(b.find("\"u8Body\":\"POST|tok2|application/octet-stream|u8-bytes\"") != kj::none);
    KJ_ASSERT(b.find("\"blobBody\":\"POST|tok3|text/x-blob|blob-data\"") != kj::none);
    KJ_ASSERT(b.find("\"streamBody\":\"POST|tok4|text/plain|stream-body\"") != kj::none);
  }

  // 3. Redirects (follow, 303 POST->GET, manual, error)
  {
    auto r = dispatch(*ep, waitScope, headerTable, "http://localhost/redirects"_kj);
    std::printf("[3] /redirects -> status=%u body=%s\n", r.statusCode, r.bodyStr().cStr());
    KJ_ASSERT(r.statusCode == 200);
    auto b = r.bodyStr();
    KJ_ASSERT(b.find("\"followStatus\":200") != kj::none);
    KJ_ASSERT(b.find("\"followRedirected\":true") != kj::none);
    KJ_ASSERT(b.find("\"followEndsTarget\":true") != kj::none);
    KJ_ASSERT(b.find("\"followText\":\"arrived:GET:\"") != kj::none);
    KJ_ASSERT(b.find("\"text303\":\"arrived:GET:\"") != kj::none);
    KJ_ASSERT(b.find("\"manualStatus\":302") != kj::none);
    KJ_ASSERT(b.find("\"manualRedirected\":false") != kj::none);
    KJ_ASSERT(b.find("\"manualLoc\":\"/redirect-target\"") != kj::none);
    KJ_ASSERT(b.find("\"errorRejected\":true") != kj::none);
  }

  // 4. Streaming chunked response + mid-stream cancel()
  {
    auto r = dispatch(*ep, waitScope, headerTable, "http://localhost/stream"_kj);
    std::printf("[4] /stream -> status=%u body=%s\n", r.statusCode, r.bodyStr().cStr());
    KJ_ASSERT(r.statusCode == 200);
    auto b = r.bodyStr();
    KJ_ASSERT(b.find("\"text\":\"part-1;part-2;part-3;part-4;\"") != kj::none);
    KJ_ASSERT(b.find("\"firstNonEmpty\":true") != kj::none);
  }

  // 5. Streaming proxy passthrough (fetch().body -> new Response(upstream.body))
  {
    auto r = dispatch(*ep, waitScope, headerTable, "http://localhost/proxy"_kj);
    std::printf("[5] /proxy -> status=%u chunked=%s body=%s\n",
        r.statusCode, r.expectedBodySize == kj::none ? "true" : "false", r.bodyStr().cStr());
    KJ_ASSERT(r.statusCode == 200);
    KJ_ASSERT(r.expectedBodySize == kj::none);
    KJ_ASSERT(r.bodyStr() == "part-1;part-2;part-3;part-4;"_kj);
  }

  // 6. Concurrent Promise.all([fetch, fetch])
  {
    auto r = dispatch(*ep, waitScope, headerTable, "http://localhost/concurrent"_kj);
    std::printf("[6] /concurrent -> status=%u body=%s\n", r.statusCode, r.bodyStr().cStr());
    KJ_ASSERT(r.statusCode == 200);
    auto b = r.bodyStr();
    KJ_ASSERT(b.find("\"ta\":\"slow:a\"") != kj::none);
    KJ_ASSERT(b.find("\"tb\":\"slow:b\"") != kj::none);
  }

  // 7. AbortSignal.timeout + pre-aborted + scheme error + connection refused
  {
    auto r = dispatch(*ep, waitScope, headerTable, "http://localhost/abort-errors"_kj);
    std::printf("[7] /abort-errors -> status=%u body=%s\n", r.statusCode, r.bodyStr().cStr());
    KJ_ASSERT(r.statusCode == 200);
    auto b = r.bodyStr();
    KJ_ASSERT(b.find("\"timeoutName\":\"TimeoutError\"") != kj::none);
    KJ_ASSERT(b.find("\"preReason\":\"already-aborted\"") != kj::none);
    KJ_ASSERT(b.find("\"schemeErr\":true") != kj::none);
    KJ_ASSERT(b.find("\"netErr\":true") != kj::none);
  }

  std::printf("=== Milestone 3.1 Host Checkpoint PASSED ===\n");
  return 0;
}
