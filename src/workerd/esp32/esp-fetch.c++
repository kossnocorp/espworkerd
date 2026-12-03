// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-fetch.h>

#include <workerd/api/basics.h>
#include <workerd/api/headers.h>
#include <workerd/api/http.h>
#include <workerd/esp32/esp-io-context.h>
#include <workerd/esp32/esp-streams.h>
#include <workerd/jsg/url.h>
#include <workerd/util/strings.h>

#include <kj/async.h>
#include <kj/debug.h>
#include <kj/mutex.h>
#include <kj/vector.h>

#include <atomic>
#include <cstring>

#ifdef ESP_PLATFORM
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <condition_variable>
#include <fcntl.h>
#include <mutex>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#endif

namespace workerd::esp32 {

namespace {

#ifdef ESP_PLATFORM
const char* TAG = "workerd-fetch";
constexpr uint32_t kFetchTaskStackBytes = 8192;
constexpr UBaseType_t kFetchTaskPriority = 4;
constexpr int kFetchConnectTimeoutMs = 15000;
#endif

constexpr int kMaxRedirects = 20;
constexpr size_t kReadChunkSize = 4096;
constexpr size_t kMaxRequestBodyBytes = 256 * 1024;

struct FetchHeader {
  kj::String name;
  kj::String value;
};

struct FetchRequestSpec {
  kj::HttpMethod method = kj::HttpMethod::GET;
  kj::String url;
  api::Request::Redirect redirect = api::Request::Redirect::FOLLOW;
  kj::Vector<FetchHeader> headers;
  kj::Array<kj::byte> body;
};

struct FetchOpenResult {
  bool ok = false;
  int statusCode = 0;
  kj::String statusText;
  kj::Vector<FetchHeader> headers;
  int64_t contentLength = -1;
  bool isChunked = false;
  kj::String error;
};

struct FetchHeadersResult {
  bool ok = false;
  bool aborted = false;
  int statusCode = 0;
  kj::String statusText;
  kj::String finalUrl;
  bool redirected = false;
  bool hasBody = false;
  kj::Vector<FetchHeader> headers;
  kj::String error;
};

struct FetchChunkResult {
  bool ok = true;
  bool eof = false;
  bool aborted = false;
  kj::Array<kj::byte> data;
  kj::String error;
};

bool equalsIgnoreCase(kj::ArrayPtr<const char> a, kj::ArrayPtr<const char> b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char ca = a[i];
    char cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

bool isRedirectStatus(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

bool isNullBodyStatus(int status) {
  return status == 101 || status == 204 || status == 205 || status == 304;
}

kj::Maybe<kj::StringPtr> findHeaderValue(const kj::Vector<FetchHeader>& headers, kj::StringPtr name) {
  for (const auto& h: headers) {
    if (equalsIgnoreCase(h.name, name)) {
      return h.value.asPtr();
    }
  }
  return kj::none;
}

// Abstract single-hop HTTP transport (ESP-IDF esp_http_client vs Host POSIX TCP).
class FetchTransport {
 public:
  virtual ~FetchTransport() noexcept = default;
  virtual FetchOpenResult open(const FetchRequestSpec& req, const std::atomic<bool>& cancelled) = 0;
  // Returns > 0 bytes read, 0 on clean EOF, < 0 on error (setting `errorOut`).
  virtual int read(kj::byte* buf, size_t maxLen, const std::atomic<bool>& cancelled, kj::String& errorOut) = 0;
  virtual void close() = 0;
};

#ifdef ESP_PLATFORM

esp_http_client_method_t mapEspHttpMethod(kj::HttpMethod method) {
  if (method == kj::HttpMethod::GET) return HTTP_METHOD_GET;
  if (method == kj::HttpMethod::HEAD) return HTTP_METHOD_HEAD;
  if (method == kj::HttpMethod::POST) return HTTP_METHOD_POST;
  if (method == kj::HttpMethod::PUT) return HTTP_METHOD_PUT;
  if (method == kj::HttpMethod::DELETE) return HTTP_METHOD_DELETE;
  if (method == kj::HttpMethod::PATCH) return HTTP_METHOD_PATCH;
  if (method == kj::HttpMethod::OPTIONS) return HTTP_METHOD_OPTIONS;
  return HTTP_METHOD_GET;
}

class EspHttpClientTransport final: public FetchTransport {
 public:
  ~EspHttpClientTransport() noexcept override {
    close();
  }

  static esp_err_t onEvent(esp_http_client_event_t* evt) {
    auto* self = static_cast<EspHttpClientTransport*>(evt->user_data);
    if (self == nullptr) return ESP_OK;
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key != nullptr &&
        evt->header_value != nullptr) {
      self->respHeaders.add(FetchHeader{kj::str(evt->header_key), kj::str(evt->header_value)});
    }
    return ESP_OK;
  }

  FetchOpenResult open(const FetchRequestSpec& req, const std::atomic<bool>& cancelled) override {
    close();
    FetchOpenResult res;
    if (cancelled.load(std::memory_order_acquire)) {
      res.error = kj::str("Request aborted");
      return res;
    }

    respHeaders.clear();

    esp_http_client_config_t cfg = {};
    cfg.url = req.url.cStr();
    cfg.method = mapEspHttpMethod(req.method);
    cfg.timeout_ms = kFetchConnectTimeoutMs;
    cfg.disable_auto_redirect = true;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;
    cfg.event_handler = &EspHttpClientTransport::onEvent;
    cfg.user_data = this;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.user_agent = "workerd-esp32/0.1";
#if CONFIG_MBEDTLS_DYNAMIC_BUFFER
    cfg.tls_dyn_buf_strategy = HTTP_TLS_DYN_BUF_RX_STATIC;
#endif

    client = esp_http_client_init(&cfg);
    if (client == nullptr) {
      res.error = kj::str("Failed to initialize esp_http_client");
      return res;
    }

    for (const auto& h: req.headers) {
      if (equalsIgnoreCase(h.name, "host"_kj) || equalsIgnoreCase(h.name, "content-length"_kj)) {
        continue;
      }
      esp_http_client_set_header(client, h.name.cStr(), h.value.cStr());
    }

    int writeLen = static_cast<int>(req.body.size());
    esp_err_t err = esp_http_client_open(client, writeLen);
    if (err != ESP_OK) {
      res.error = kj::str("HTTP connect failed: ", esp_err_to_name(err));
      close();
      return res;
    }

    if (writeLen > 0) {
      size_t sent = 0;
      while (sent < req.body.size()) {
        if (cancelled.load(std::memory_order_acquire)) {
          res.error = kj::str("Request aborted");
          close();
          return res;
        }
        int w = esp_http_client_write(
            client, reinterpret_cast<const char*>(req.body.begin() + sent),
            static_cast<int>(req.body.size() - sent));
        if (w < 0) {
          res.error = kj::str("Failed to write HTTP request body");
          close();
          return res;
        }
        sent += static_cast<size_t>(w);
      }
    }

    int64_t contentLen = esp_http_client_fetch_headers(client);
    if (contentLen < 0) {
      res.error = kj::str("Failed to read HTTP response headers");
      close();
      return res;
    }

    res.ok = true;
    res.statusCode = esp_http_client_get_status_code(client);
    res.contentLength = contentLen;
    res.isChunked = esp_http_client_is_chunked_response(client);
    res.headers = kj::mv(respHeaders);
    return res;
  }

  int read(kj::byte* buf, size_t maxLen, const std::atomic<bool>& cancelled, kj::String& errorOut) override {
    if (client == nullptr) return 0;
    if (cancelled.load(std::memory_order_acquire)) {
      errorOut = kj::str("Request aborted");
      return -1;
    }
    int n = esp_http_client_read(client, reinterpret_cast<char*>(buf), static_cast<int>(maxLen));
    if (n < 0) {
      if (n == -ESP_ERR_HTTP_EAGAIN) {
        errorOut = kj::str("HTTP read timed out");
      } else {
        errorOut = kj::str("HTTP read error");
      }
      return -1;
    }
    return n;
  }

  void close() override {
    if (client != nullptr) {
      esp_http_client_close(client);
      esp_http_client_cleanup(client);
      client = nullptr;
    }
  }

 private:
  esp_http_client_handle_t client = nullptr;
  kj::Vector<FetchHeader> respHeaders;
};

#else  // !ESP_PLATFORM (Host POSIX HTTP/1.1 client for unit/integration tests)

class PosixHttpTransport final: public FetchTransport {
 public:
  ~PosixHttpTransport() noexcept override {
    close();
  }

  FetchOpenResult open(const FetchRequestSpec& req, const std::atomic<bool>& cancelled) override {
    close();
    FetchOpenResult res;

    auto maybeParsed = jsg::Url::tryParse(req.url.asPtr());
    if (maybeParsed == kj::none) {
      res.error = kj::str("Invalid URL: ", req.url);
      return res;
    }
    auto& parsed = KJ_ASSERT_NONNULL(maybeParsed);
    auto proto = parsed.getProtocol();
    if (proto != "http:"_kj) {
      res.error = kj::str("Host test transport only supports http:// (got ", proto, ")");
      return res;
    }

    auto hostStr = kj::str(parsed.getHostname());
    auto portStr = parsed.getPort().size() > 0 ? kj::str(parsed.getPort()) : kj::str("80");
    auto pathStr = parsed.getPathname().size() > 0 ? kj::str(parsed.getPathname()) : kj::str("/");
    if (parsed.getSearch().size() > 0) {
      pathStr = kj::str(pathStr, parsed.getSearch());
    }

    struct addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* addrs = nullptr;
    int gai = ::getaddrinfo(hostStr.cStr(), portStr.cStr(), &hints, &addrs);
    if (gai != 0 || addrs == nullptr) {
      res.error = kj::str("DNS lookup failed for ", hostStr, ": ", ::gai_strerror(gai));
      return res;
    }
    KJ_DEFER({ ::freeaddrinfo(addrs); });

    int s = -1;
    for (struct addrinfo* ai = addrs; ai != nullptr; ai = ai->ai_next) {
      if (cancelled.load(std::memory_order_acquire)) {
        res.error = kj::str("Request aborted");
        return res;
      }
      s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
      if (s < 0) continue;

      int flags = ::fcntl(s, F_GETFL, 0);
      ::fcntl(s, F_SETFL, flags | O_NONBLOCK);
      int rc = ::connect(s, ai->ai_addr, ai->ai_addrlen);
      if (rc < 0 && errno != EINPROGRESS) {
        ::close(s);
        s = -1;
        continue;
      }
      if (rc < 0) {
        int waitedMs = 0;
        bool connected = false;
        while (waitedMs < 10000) {
          if (cancelled.load(std::memory_order_acquire)) {
            ::close(s);
            res.error = kj::str("Request aborted");
            return res;
          }
          struct pollfd pfd = { s, POLLOUT, 0 };
          int pr = ::poll(&pfd, 1, 50);
          if (pr > 0) {
            int soErr = 0;
            socklen_t soLen = sizeof(soErr);
            ::getsockopt(s, SOL_SOCKET, SO_ERROR, &soErr, &soLen);
            connected = (soErr == 0);
            break;
          }
          waitedMs += 50;
        }
        if (!connected) {
          ::close(s);
          s = -1;
          continue;
        }
      }
      break;
    }

    if (s < 0) {
      res.error = kj::str("Failed to connect to ", hostStr, ":", portStr);
      return res;
    }
    fd = s;

    // Build HTTP/1.1 request head.
    kj::Vector<char> head;
    auto appendStr = [&](kj::ArrayPtr<const char> str) {
      head.addAll(str);
    };
    appendStr(kj::toCharSequence(req.method));
    appendStr(" "_kj.asArray());
    appendStr(pathStr.asArray());
    appendStr(" HTTP/1.1\r\n"_kj.asArray());

    bool hasHost = false;
    bool hasConnection = false;
    bool hasContentLength = false;
    for (const auto& h: req.headers) {
      if (equalsIgnoreCase(h.name.asArray(), "host"_kj.asArray())) hasHost = true;
      if (equalsIgnoreCase(h.name.asArray(), "connection"_kj.asArray())) hasConnection = true;
      if (equalsIgnoreCase(h.name.asArray(), "content-length"_kj.asArray())) hasContentLength = true;
      appendStr(h.name.asArray());
      appendStr(": "_kj.asArray());
      appendStr(h.value.asArray());
      appendStr("\r\n"_kj.asArray());
    }
    if (!hasHost) {
      appendStr("Host: "_kj.asArray());
      appendStr(parsed.getHost().size() > 0 ? parsed.getHost() : hostStr.asArray());
      appendStr("\r\n"_kj.asArray());
    }
    if (!hasConnection) {
      appendStr("Connection: close\r\n"_kj.asArray());
    }
    if (!hasContentLength && req.body.size() > 0) {
      auto cl = kj::str(req.body.size());
      appendStr("Content-Length: "_kj.asArray());
      appendStr(cl.asArray());
      appendStr("\r\n"_kj.asArray());
    }
    appendStr("\r\n"_kj.asArray());

    if (!writeAll(reinterpret_cast<const kj::byte*>(head.begin()), head.size(), cancelled, res.error) ||
        (req.body.size() > 0 && !writeAll(req.body.begin(), req.body.size(), cancelled, res.error))) {
      close();
      return res;
    }

    // Read until \r\n\r\n
    kj::Vector<char> raw;
    size_t headerEnd = 0;
    while (true) {
      char tmp[1024];
      int n = readRaw(reinterpret_cast<kj::byte*>(tmp), sizeof(tmp), cancelled, res.error);
      if (n < 0) {
        close();
        return res;
      }
      if (n == 0) {
        res.error = kj::str("Unexpected EOF while reading HTTP response headers");
        close();
        return res;
      }
      raw.addAll(kj::arrayPtr(tmp, static_cast<size_t>(n)));
      bool found = false;
      for (size_t i = 0; i + 3 < raw.size(); ++i) {
        if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
          headerEnd = i + 4;
          found = true;
          break;
        }
      }
      if (found) break;
      if (raw.size() > 32 * 1024) {
        res.error = kj::str("HTTP response headers too large");
        close();
        return res;
      }
    }

    // Stash any body bytes already received after headerEnd.
    leftover.clear();
    leftoverPos = 0;
    if (headerEnd < raw.size()) {
      leftover.addAll(kj::arrayPtr(
          reinterpret_cast<const kj::byte*>(raw.begin() + headerEnd), raw.size() - headerEnd));
    }

    // Parse status line & headers.
    kj::ArrayPtr<const char> hdrBlock(raw.begin(), headerEnd - 4);
    size_t pos = 0;
    auto nextLine = [&]() -> kj::Maybe<kj::ArrayPtr<const char>> {
      if (pos > hdrBlock.size()) return kj::none;
      size_t start = pos;
      while (pos < hdrBlock.size() && hdrBlock[pos] != '\r') ++pos;
      kj::ArrayPtr<const char> line = hdrBlock.slice(start, pos);
      if (pos + 1 < hdrBlock.size() && hdrBlock[pos] == '\r' && hdrBlock[pos + 1] == '\n') {
        pos += 2;
      } else {
        pos = hdrBlock.size() + 1;
      }
      return line;
    };

    auto maybeStatus = nextLine();
    if (maybeStatus == kj::none) {
      res.error = kj::str("Missing HTTP status line");
      close();
      return res;
    }
    auto statusLine = KJ_ASSERT_NONNULL(maybeStatus);
    size_t sp1 = 0;
    while (sp1 < statusLine.size() && statusLine[sp1] != ' ') ++sp1;
    while (sp1 < statusLine.size() && statusLine[sp1] == ' ') ++sp1;
    size_t sp2 = sp1;
    while (sp2 < statusLine.size() && statusLine[sp2] != ' ') ++sp2;
    if (sp2 <= sp1) {
      res.error = kj::str("Malformed HTTP status line");
      close();
      return res;
    }
    int code = 0;
    for (size_t i = sp1; i < sp2; ++i) {
      if (statusLine[i] < '0' || statusLine[i] > '9') {
        res.error = kj::str("Invalid HTTP status code");
        close();
        return res;
      }
      code = code * 10 + (statusLine[i] - '0');
    }
    res.statusCode = code;
    if (sp2 + 1 <= statusLine.size()) {
      size_t rStart = sp2;
      while (rStart < statusLine.size() && statusLine[rStart] == ' ') ++rStart;
      res.statusText = kj::str(statusLine.slice(rStart, statusLine.size()));
    }

    while (true) {
      auto maybeLine = nextLine();
      if (maybeLine == kj::none) break;
      auto line = KJ_ASSERT_NONNULL(maybeLine);
      if (line.size() == 0) continue;
      size_t colon = 0;
      while (colon < line.size() && line[colon] != ':') ++colon;
      if (colon == line.size()) continue;
      auto name = line.slice(0, colon);
      size_t vStart = colon + 1;
      while (vStart < line.size() && (line[vStart] == ' ' || line[vStart] == '\t')) ++vStart;
      size_t vEnd = line.size();
      while (vEnd > vStart && (line[vEnd - 1] == ' ' || line[vEnd - 1] == '\t')) --vEnd;
      auto val = line.slice(vStart, vEnd);
      if (equalsIgnoreCase(name, "transfer-encoding"_kj) && val.findFirst('c') != kj::none) {
        isChunked = true;
      }
      if (equalsIgnoreCase(name, "content-length"_kj)) {
        int64_t cl = 0;
        bool valid = val.size() > 0;
        for (char c: val) {
          if (c < '0' || c > '9') {
            valid = false;
            break;
          }
          cl = cl * 10 + (c - '0');
        }
        if (valid) contentLength = cl;
      }
      res.headers.add(FetchHeader{kj::str(name), kj::str(val)});
    }

    bytesRead = 0;
    chunkRemaining = 0;
    chunkEof = false;
    res.ok = true;
    res.contentLength = contentLength;
    res.isChunked = isChunked;
    return res;
  }

  int read(kj::byte* buf, size_t maxLen, const std::atomic<bool>& cancelled, kj::String& errorOut) override {
    if (isChunked) {
      return readChunked(buf, maxLen, cancelled, errorOut);
    }
    if (contentLength >= 0) {
      if (bytesRead >= contentLength) return 0;
      size_t rem = static_cast<size_t>(contentLength - bytesRead);
      if (maxLen > rem) maxLen = rem;
    }
    int n = readBuffered(buf, maxLen, cancelled, errorOut);
    if (n > 0) bytesRead += n;
    return n;
  }

  void close() override {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
    leftover.clear();
    leftoverPos = 0;
    contentLength = -1;
    bytesRead = 0;
    isChunked = false;
    chunkRemaining = 0;
    chunkEof = false;
  }

 private:
  int fd = -1;
  kj::Vector<kj::byte> leftover;
  size_t leftoverPos = 0;
  int64_t contentLength = -1;
  int64_t bytesRead = 0;
  bool isChunked = false;
  size_t chunkRemaining = 0;
  bool chunkEof = false;

  bool writeAll(const kj::byte* data, size_t len, const std::atomic<bool>& cancelled, kj::String& err) {
    size_t sent = 0;
    while (sent < len) {
      if (cancelled.load(std::memory_order_acquire)) {
        err = kj::str("Request aborted");
        return false;
      }
      struct pollfd pfd = { fd, POLLOUT, 0 };
      int pr = ::poll(&pfd, 1, 50);
      if (pr == 0) continue;
      if (pr < 0) {
        if (errno == EINTR) continue;
        err = kj::str("Socket write poll error");
        return false;
      }
      ssize_t w = ::send(fd, data + sent, len - sent, 0);
      if (w < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
        err = kj::str("Socket send error");
        return false;
      }
      sent += static_cast<size_t>(w);
    }
    return true;
  }

  int readRaw(kj::byte* buf, size_t maxLen, const std::atomic<bool>& cancelled, kj::String& err) {
    while (true) {
      if (cancelled.load(std::memory_order_acquire)) {
        err = kj::str("Request aborted");
        return -1;
      }
      struct pollfd pfd = { fd, POLLIN, 0 };
      int pr = ::poll(&pfd, 1, 50);
      if (pr == 0) continue;
      if (pr < 0) {
        if (errno == EINTR) continue;
        err = kj::str("Socket read poll error");
        return -1;
      }
      ssize_t r = ::recv(fd, buf, maxLen, 0);
      if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
        err = kj::str("Socket recv error");
        return -1;
      }
      return static_cast<int>(r);
    }
  }

  int readBuffered(kj::byte* buf, size_t maxLen, const std::atomic<bool>& cancelled, kj::String& err) {
    if (leftoverPos < leftover.size()) {
      size_t avail = leftover.size() - leftoverPos;
      size_t n = kj::min(avail, maxLen);
      std::memcpy(buf, leftover.begin() + leftoverPos, n);
      leftoverPos += n;
      if (leftoverPos == leftover.size()) {
        leftover.clear();
        leftoverPos = 0;
      }
      return static_cast<int>(n);
    }
    return readRaw(buf, maxLen, cancelled, err);
  }

  bool readLine(kj::Vector<char>& out, const std::atomic<bool>& cancelled, kj::String& err) {
    out.clear();
    while (true) {
      kj::byte b = 0;
      int n = readBuffered(&b, 1, cancelled, err);
      if (n <= 0) {
        if (n == 0) err = kj::str("Unexpected EOF in chunked body");
        return false;
      }
      if (b == '\n') {
        if (out.size() > 0 && out.back() == '\r') {
          out.removeLast();
        }
        return true;
      }
      out.add(static_cast<char>(b));
      if (out.size() > 1024) {
        err = kj::str("Chunk size line too long");
        return false;
      }
    }
  }

  int readChunked(kj::byte* buf, size_t maxLen, const std::atomic<bool>& cancelled, kj::String& err) {
    if (chunkEof) return 0;
    while (chunkRemaining == 0) {
      kj::Vector<char> line;
      if (!readLine(line, cancelled, err)) return -1;
      size_t sz = 0;
      bool any = false;
      for (char c: line) {
        if (c == ';') break;
        if (c >= '0' && c <= '9') {
          sz = (sz << 4) | static_cast<size_t>(c - '0');
          any = true;
        } else if (c >= 'a' && c <= 'f') {
          sz = (sz << 4) | static_cast<size_t>(c - 'a' + 10);
          any = true;
        } else if (c >= 'A' && c <= 'F') {
          sz = (sz << 4) | static_cast<size_t>(c - 'A' + 10);
          any = true;
        } else if (c != ' ' && c != '\t') {
          err = kj::str("Invalid chunk size");
          return -1;
        }
      }
      if (!any) {
        err = kj::str("Empty chunk size");
        return -1;
      }
      if (sz == 0) {
        chunkEof = true;
        // Consume trailing CRLF (or trailers) best-effort.
        return 0;
      }
      chunkRemaining = sz;
    }

    size_t want = kj::min(maxLen, chunkRemaining);
    int n = readBuffered(buf, want, cancelled, err);
    if (n <= 0) {
      if (n == 0) err = kj::str("Unexpected EOF inside HTTP chunk");
      return -1;
    }
    chunkRemaining -= static_cast<size_t>(n);
    if (chunkRemaining == 0) {
      kj::Vector<char> crlf;
      if (!readLine(crlf, cancelled, err)) return -1;
    }
    return n;
  }
};

#endif  // ESP_PLATFORM

kj::Own<FetchTransport> createTransport() {
#ifdef ESP_PLATFORM
  return kj::heap<EspHttpClientTransport>();
#else
  return kj::heap<PosixHttpTransport>();
#endif
}

// Shared cross-thread state for one outbound fetch() call (headers + pull-based streaming body).
struct FetchSession final: public kj::AtomicRefcounted {
  FetchRequestSpec spec;
  kj::Own<kj::CrossThreadPromiseFulfiller<FetchHeadersResult>> headersFulfiller;
  std::atomic<bool> cancelled{false};
  std::atomic<bool> done{false};

#ifdef ESP_PLATFORM
  SemaphoreHandle_t lock = nullptr;
  SemaphoreHandle_t cmdSem = nullptr;
#else
  std::mutex mutex;
  std::condition_variable cv;
#endif

  // Guarded by lock / mutex:
  kj::Maybe<kj::Own<kj::CrossThreadPromiseFulfiller<FetchChunkResult>>> pendingPull;
  bool headersDelivered = false;

  FetchSession(FetchRequestSpec spec,
      kj::Own<kj::CrossThreadPromiseFulfiller<FetchHeadersResult>> headersFulfiller)
      : spec(kj::mv(spec)),
        headersFulfiller(kj::mv(headersFulfiller)) {
#ifdef ESP_PLATFORM
    lock = xSemaphoreCreateMutex();
    cmdSem = xSemaphoreCreateBinary();
#endif
  }

  ~FetchSession() noexcept {
#ifdef ESP_PLATFORM
    if (lock != nullptr) vSemaphoreDelete(lock);
    if (cmdSem != nullptr) vSemaphoreDelete(cmdSem);
#endif
  }

  void cancel() {
    cancelled.store(true, std::memory_order_release);
#ifdef ESP_PLATFORM
    if (lock != nullptr) {
      xSemaphoreTake(lock, portMAX_DELAY);
      KJ_IF_SOME(f, pendingPull) {
        FetchChunkResult r;
        r.ok = false;
        r.aborted = true;
        r.error = kj::str("The operation was aborted");
        f->fulfill(kj::mv(r));
        pendingPull = kj::none;
      }
      xSemaphoreGive(lock);
    }
    if (cmdSem != nullptr) {
      xSemaphoreGive(cmdSem);
    }
#else
    {
      std::lock_guard<std::mutex> guard(mutex);
      KJ_IF_SOME(f, pendingPull) {
        FetchChunkResult r;
        r.ok = false;
        r.aborted = true;
        r.error = kj::str("The operation was aborted");
        f->fulfill(kj::mv(r));
        pendingPull = kj::none;
      }
    }
    cv.notify_all();
#endif
  }

  kj::Promise<FetchChunkResult> requestNextChunk() {
    auto paf = kj::newPromiseAndCrossThreadFulfiller<FetchChunkResult>();
    if (cancelled.load(std::memory_order_acquire)) {
      FetchChunkResult r;
      r.ok = false;
      r.aborted = true;
      r.error = kj::str("The operation was aborted");
      paf.fulfiller->fulfill(kj::mv(r));
      return kj::mv(paf.promise);
    }
    if (done.load(std::memory_order_acquire)) {
      FetchChunkResult r;
      r.ok = true;
      r.eof = true;
      paf.fulfiller->fulfill(kj::mv(r));
      return kj::mv(paf.promise);
    }
#ifdef ESP_PLATFORM
    xSemaphoreTake(lock, portMAX_DELAY);
    if (cancelled.load(std::memory_order_acquire)) {
      xSemaphoreGive(lock);
      FetchChunkResult r;
      r.ok = false;
      r.aborted = true;
      r.error = kj::str("The operation was aborted");
      paf.fulfiller->fulfill(kj::mv(r));
      return kj::mv(paf.promise);
    }
    if (done.load(std::memory_order_acquire)) {
      xSemaphoreGive(lock);
      FetchChunkResult r;
      r.ok = true;
      r.eof = true;
      paf.fulfiller->fulfill(kj::mv(r));
      return kj::mv(paf.promise);
    }
    pendingPull = kj::mv(paf.fulfiller);
    xSemaphoreGive(lock);
    xSemaphoreGive(cmdSem);
#else
    {
      std::lock_guard<std::mutex> guard(mutex);
      if (cancelled.load(std::memory_order_acquire)) {
        FetchChunkResult r;
        r.ok = false;
        r.aborted = true;
        r.error = kj::str("The operation was aborted");
        paf.fulfiller->fulfill(kj::mv(r));
        return kj::mv(paf.promise);
      }
      if (done.load(std::memory_order_acquire)) {
        FetchChunkResult r;
        r.ok = true;
        r.eof = true;
        paf.fulfiller->fulfill(kj::mv(r));
        return kj::mv(paf.promise);
      }
      pendingPull = kj::mv(paf.fulfiller);
    }
    cv.notify_one();
#endif
    return kj::mv(paf.promise);
  }

  void runBackground() {
    auto transport = createTransport();
    KJ_DEFER({
      transport->close();
      done.store(true, std::memory_order_release);
    });

    FetchRequestSpec cur = FetchRequestSpec{
        spec.method,
        kj::str(spec.url),
        spec.redirect,
        {},
        kj::heapArray<kj::byte>(spec.body.size()),
    };
    if (spec.body.size() > 0) {
      std::memcpy(cur.body.begin(), spec.body.begin(), spec.body.size());
    }
    for (const auto& h: spec.headers) {
      cur.headers.add(FetchHeader{kj::str(h.name), kj::str(h.value)});
    }

    bool redirected = false;
    int redirectCount = 0;
    FetchOpenResult opened;

    while (true) {
      if (cancelled.load(std::memory_order_acquire)) {
        FetchHeadersResult out;
        out.ok = false;
        out.aborted = true;
        out.error = kj::str("The operation was aborted");
        headersFulfiller->fulfill(kj::mv(out));
        return;
      }

      opened = transport->open(cur, cancelled);
      if (!opened.ok) {
        FetchHeadersResult out;
        out.ok = false;
        out.aborted = cancelled.load(std::memory_order_acquire);
        out.error = kj::mv(opened.error);
        headersFulfiller->fulfill(kj::mv(out));
        return;
      }

      if (isRedirectStatus(opened.statusCode)) {
        auto maybeLoc = findHeaderValue(opened.headers, "location"_kj);
        if (maybeLoc != kj::none) {
          if (cur.redirect == api::Request::Redirect::ERROR) {
            FetchHeadersResult out;
            out.ok = false;
            out.error = kj::str("Fetch redirect mode is 'error' but server returned ", opened.statusCode);
            headersFulfiller->fulfill(kj::mv(out));
            return;
          }
          if (cur.redirect == api::Request::Redirect::FOLLOW) {
            if (++redirectCount > kMaxRedirects) {
              FetchHeadersResult out;
              out.ok = false;
              out.error = kj::str("Too many redirects (> 20)");
              headersFulfiller->fulfill(kj::mv(out));
              return;
            }
            auto prevParsed = jsg::Url::tryParse(cur.url.asPtr());
            auto nextParsed = jsg::Url::tryParse(
                KJ_ASSERT_NONNULL(maybeLoc), kj::Maybe<kj::StringPtr>(cur.url.asPtr()));
            if (nextParsed == kj::none) {
              FetchHeadersResult out;
              out.ok = false;
              out.error = kj::str("Invalid redirect Location URL");
              headersFulfiller->fulfill(kj::mv(out));
              return;
            }
            auto& nextUrlObj = KJ_ASSERT_NONNULL(nextParsed);
            auto nextProto = nextUrlObj.getProtocol();
            if (nextProto != "http:"_kj && nextProto != "https:"_kj) {
              FetchHeadersResult out;
              out.ok = false;
              out.error = kj::str("Unsupported redirect URL scheme: ", nextProto);
              headersFulfiller->fulfill(kj::mv(out));
              return;
            }

            // Strip Authorization header on cross-origin redirect.
            bool crossOrigin = false;
            KJ_IF_SOME(prevUrlObj, prevParsed) {
              auto prevOrigin = prevUrlObj.getOrigin();
              auto nextOrigin = nextUrlObj.getOrigin();
              crossOrigin = (prevOrigin.size() != nextOrigin.size() ||
                             (prevOrigin.size() > 0 &&
                                 std::memcmp(prevOrigin.begin(), nextOrigin.begin(), prevOrigin.size()) != 0));
            }

            // Fetch spec: 303 always becomes GET; 301/302 turn POST into GET.
            bool dropBody = (opened.statusCode == 303 && cur.method != kj::HttpMethod::HEAD) ||
                ((opened.statusCode == 301 || opened.statusCode == 302) &&
                    cur.method == kj::HttpMethod::POST);
            if (dropBody) {
              cur.method = kj::HttpMethod::GET;
              cur.body = kj::heapArray<kj::byte>(0);
            }

            if (crossOrigin || dropBody) {
              kj::Vector<FetchHeader> filtered;
              for (auto& h: cur.headers) {
                if (crossOrigin && equalsIgnoreCase(h.name, "authorization"_kj)) continue;
                if (dropBody && (equalsIgnoreCase(h.name, "content-type"_kj) ||
                                    equalsIgnoreCase(h.name, "content-length"_kj))) {
                  continue;
                }
                filtered.add(kj::mv(h));
              }
              cur.headers = kj::mv(filtered);
            }

            cur.url = kj::str(nextUrlObj.getHref());
            redirected = true;
            transport->close();
            continue;
          }
        }
      }
      break;
    }

    bool hasBody = (cur.method != kj::HttpMethod::HEAD) &&
        !isNullBodyStatus(opened.statusCode) &&
        (opened.isChunked || opened.contentLength != 0);

    {
      FetchHeadersResult out;
      out.ok = true;
      out.statusCode = opened.statusCode;
      out.statusText = kj::mv(opened.statusText);
      out.finalUrl = kj::mv(cur.url);
      out.redirected = redirected;
      out.hasBody = hasBody;
      out.headers = kj::mv(opened.headers);
      if (!hasBody) {
        transport->close();
        done.store(true, std::memory_order_release);
      }
      headersFulfiller->fulfill(kj::mv(out));
    }

    if (!hasBody) {
      return;
    }

    // Phase 2: Pull-driven body streaming loop.
    auto chunkBuf = kj::heapArray<kj::byte>(kReadChunkSize);
    while (!cancelled.load(std::memory_order_acquire)) {
      kj::Maybe<kj::Own<kj::CrossThreadPromiseFulfiller<FetchChunkResult>>> pullFulfiller;

#ifdef ESP_PLATFORM
      xSemaphoreTake(lock, portMAX_DELAY);
      pullFulfiller = kj::mv(pendingPull);
      pendingPull = kj::none;
      xSemaphoreGive(lock);

      if (pullFulfiller == kj::none) {
        if (cancelled.load(std::memory_order_acquire)) break;
        xSemaphoreTake(cmdSem, pdMS_TO_TICKS(100));
        continue;
      }
#else
      {
        std::unique_lock<std::mutex> guard(mutex);
        cv.wait_for(guard, std::chrono::milliseconds(100), [this]() {
          return cancelled.load(std::memory_order_acquire) || pendingPull != kj::none;
        });
        if (cancelled.load(std::memory_order_acquire)) break;
        pullFulfiller = kj::mv(pendingPull);
        pendingPull = kj::none;
      }
      if (pullFulfiller == kj::none) continue;
#endif

      auto fulfiller = KJ_ASSERT_NONNULL(kj::mv(pullFulfiller));
      kj::String readErr;
      int n = transport->read(chunkBuf.begin(), chunkBuf.size(), cancelled, readErr);
      if (n > 0) {
        FetchChunkResult res;
        res.ok = true;
        res.eof = false;
        res.data = kj::heapArray<kj::byte>(static_cast<size_t>(n));
        std::memcpy(res.data.begin(), chunkBuf.begin(), static_cast<size_t>(n));
        fulfiller->fulfill(kj::mv(res));
      } else if (n == 0) {
        transport->close();
        done.store(true, std::memory_order_release);
        FetchChunkResult res;
        res.ok = true;
        res.eof = true;
        fulfiller->fulfill(kj::mv(res));
        return;
      } else {
        transport->close();
        done.store(true, std::memory_order_release);
        FetchChunkResult res;
        res.ok = false;
        res.aborted = cancelled.load(std::memory_order_acquire);
        res.error = readErr.size() > 0 ? kj::mv(readErr) : kj::str("HTTP stream read error");
        fulfiller->fulfill(kj::mv(res));
        return;
      }
    }
  }
};

void spawnFetchTask(kj::Own<const FetchSession> session) {
  auto* raw = new kj::Own<const FetchSession>(kj::mv(session));
#ifdef ESP_PLATFORM
  auto entry = [](void* arg) {
    auto* box = static_cast<kj::Own<const FetchSession>*>(arg);
    auto owned = kj::mv(*box);
    delete box;
    const_cast<FetchSession*>(owned.get())->runBackground();
    vTaskDelete(nullptr);
  };
  BaseType_t ok = xTaskCreate(
      entry, "wd_fetch", kFetchTaskStackBytes / sizeof(StackType_t), raw, kFetchTaskPriority, nullptr);
  if (ok != pdPASS) {
    ESP_LOGE(TAG, "Failed to create fetch FreeRTOS task");
    auto owned = kj::mv(*raw);
    delete raw;
    FetchHeadersResult err;
    err.ok = false;
    err.error = kj::str("Out of memory starting outbound fetch task");
    const_cast<FetchSession*>(owned.get())->headersFulfiller->fulfill(kj::mv(err));
  }
#else
  std::thread([raw]() {
    auto owned = kj::mv(*raw);
    delete raw;
    const_cast<FetchSession*>(owned.get())->runBackground();
  }).detach();
#endif
}

// Helper: creates a rejected JS Promise with a TypeError message.
JSValue makeRejectedTypeError(jsg::Lock& js, kj::StringPtr msg) {
  JSContext* ctx = js.getContext();
  JSValue funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, funcs);
  if (JS_IsException(promise)) return JS_EXCEPTION;
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue typeErrCtor = JS_GetPropertyStr(ctx, global, "TypeError");
  JS_FreeValue(ctx, global);
  JSValue msgVal = JS_NewStringLen(ctx, msg.begin(), msg.size());
  JSValue errVal = JS_CallConstructor(ctx, typeErrCtor, 1, &msgVal);
  JS_FreeValue(ctx, msgVal);
  JS_FreeValue(ctx, typeErrCtor);
  JSValue r = JS_Call(ctx, funcs[1], JS_UNDEFINED, 1, &errVal);
  JS_FreeValue(ctx, r);
  JS_FreeValue(ctx, errVal);
  JS_FreeValue(ctx, funcs[0]);
  JS_FreeValue(ctx, funcs[1]);
  return promise;
}

JSValue makeRejectedWithValue(jsg::Lock& js, JSValueConst reason) {
  JSContext* ctx = js.getContext();
  JSValue funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, funcs);
  if (JS_IsException(promise)) return JS_EXCEPTION;
  JSValue arg = JS_DupValue(ctx, reason);
  JSValue r = JS_Call(ctx, funcs[1], JS_UNDEFINED, 1, &arg);
  JS_FreeValue(ctx, r);
  JS_FreeValue(ctx, arg);
  JS_FreeValue(ctx, funcs[0]);
  JS_FreeValue(ctx, funcs[1]);
  return promise;
}

// Starts the actual outbound HTTP transaction once the request body bytes are ready.
JSValue startOutboundFetch(jsg::Lock& js,
    IoContext& ioCtx,
    FetchRequestSpec spec,
    jsg::Ref<api::AbortSignal> signal) {
  if (signal->getAborted(js)) {
    auto reason = signal->getReason(js);
    return makeRejectedWithValue(js, reason.raw());
  }

  auto headersPaf = kj::newPromiseAndCrossThreadFulfiller<FetchHeadersResult>();
  auto session = kj::atomicRefcounted<FetchSession>(kj::mv(spec), kj::mv(headersPaf.fulfiller));

  // Ensure unconsumed fetch connections are torn down when the incoming Worker request ends.
  ioCtx.onDestroy([sess = kj::atomicAddRef(*session)]() {
    const_cast<FetchSession*>(sess.get())->cancel();
  });

  // Create the JS Promise returned by fetch().
  auto jsPair = js.newPromiseAndResolver<jsg::Ref<api::Response>>();

  struct FetchState final: public kj::Refcounted {
    kj::Maybe<jsg::Promise<jsg::Ref<api::Response>>::Resolver> resolver;
    kj::Own<const FetchSession> session;
    jsg::Ref<api::AbortSignal> signal;
    kj::Maybe<kj::Own<void>> abortReg;
    bool settled = false;

    FetchState(jsg::Promise<jsg::Ref<api::Response>>::Resolver r,
        kj::Own<const FetchSession> s,
        jsg::Ref<api::AbortSignal> sig)
        : resolver(kj::mv(r)),
          session(kj::mv(s)),
          signal(kj::mv(sig)) {}
  };

  auto state = kj::refcounted<FetchState>(
      kj::mv(jsPair.resolver), kj::atomicAddRef(*session), signal.addRef());

  // Wire AbortSignal -> immediate cancellation of both headers promise and background task.
  state->abortReg = signal->addAbortAlgorithm(js,
      jsg::Function<void()>([state = kj::addRef(*state)](jsg::Lock& cbJs) mutable {
        const_cast<FetchSession*>(state->session.get())->cancel();
        if (!state->settled) {
          state->settled = true;
          KJ_IF_SOME(r, state->resolver) {
            auto owned = kj::mv(r);
            state->resolver = kj::none;
            owned.reject(cbJs, state->signal->getReason(cbJs));
          }
        }
        state->abortReg = kj::none;
      }));

  // Launch background HTTP task.
  spawnFetchTask(kj::atomicAddRef(*session));

  // Wait for response headers on the KJ EventLoop and construct the Response on the JS lock.
  auto* ioCtxPtr = &ioCtx;
  ioCtx.addTask(headersPaf.promise.then(
      [ioCtxPtr, state = kj::addRef(*state)](FetchHeadersResult res) mutable {
        ioCtxPtr->runInJsLock([state = kj::mv(state), res = kj::mv(res)](jsg::Lock& cbJs) mutable {
          // Always drop header-phase abort registration now so FetchState has no self-cycle.
          state->abortReg = kj::none;
          if (state->settled) {
            // Already rejected via AbortSignal.
            const_cast<FetchSession*>(state->session.get())->cancel();
            return;
          }
          state->settled = true;
          KJ_IF_SOME(r, state->resolver) {
            auto ownedResolver = kj::mv(r);
            state->resolver = kj::none;

            if (!res.ok) {
              if (res.aborted && state->signal->getAborted(cbJs)) {
                ownedResolver.reject(cbJs, state->signal->getReason(cbJs));
              } else {
                JSContext* ctx = cbJs.getContext();
                JSValue global = JS_GetGlobalObject(ctx);
                JSValue typeErrCtor = JS_GetPropertyStr(ctx, global, "TypeError");
                JS_FreeValue(ctx, global);
                auto errMsg = kj::str("fetch failed: ", res.error);
                JSValue msgVal = JS_NewStringLen(ctx, errMsg.begin(), errMsg.size());
                JSValue errVal = JS_CallConstructor(ctx, typeErrCtor, 1, &msgVal);
                JS_FreeValue(ctx, msgVal);
                JS_FreeValue(ctx, typeErrCtor);
                ownedResolver.reject(cbJs, jsg::JsValue(ctx, errVal, true));
              }
              return;
            }

            // Build immutable Headers from received response headers.
            auto headers = cbJs.alloc<api::Headers>(api::Headers::Guard::IMMUTABLE);
            for (auto& h: res.headers) {
              headers->appendUnguarded(cbJs, kj::mv(h.name), kj::mv(h.value));
            }

            kj::Maybe<api::Body::ExtractedBody> body = kj::none;
            if (res.hasBody) {
              struct BodyStreamState final: public kj::Refcounted {
                kj::Own<const FetchSession> session;
                jsg::Ref<api::AbortSignal> signal;
                kj::Maybe<kj::Own<void>> abortReg;

                BodyStreamState(kj::Own<const FetchSession> s, jsg::Ref<api::AbortSignal> sig)
                    : session(kj::mv(s)),
                      signal(kj::mv(sig)) {}
              };

              auto bodyState = kj::refcounted<BodyStreamState>(
                  kj::atomicAddRef(*state->session), state->signal.addRef());
              if (!bodyState->signal->getAborted(cbJs)) {
                // Capture only FetchSession (no BodyStreamState ref) to avoid cycles.
                bodyState->abortReg = bodyState->signal->addAbortAlgorithm(cbJs,
                    jsg::Function<void()>([sess = kj::atomicAddRef(*bodyState->session)](jsg::Lock&) {
                      const_cast<FetchSession*>(sess.get())->cancel();
                    }));
              }

              auto pullStream = createPullReadableStream(cbJs,
                  [bodyState = kj::addRef(*bodyState)](
                      jsg::Lock& pullJs, int, JSValueConst*) mutable -> JSValue {
                    if (bodyState->signal->getAborted(pullJs)) {
                      const_cast<FetchSession*>(bodyState->session.get())->cancel();
                      bodyState->abortReg = kj::none;
                      return makeRejectedWithValue(pullJs, bodyState->signal->getReason(pullJs).raw());
                    }
                    auto maybeIo = IoContext::tryCurrent();
                    if (maybeIo == kj::none) {
                      const_cast<FetchSession*>(bodyState->session.get())->cancel();
                      bodyState->abortReg = kj::none;
                      return makeRejectedTypeError(pullJs, "Cannot read fetch stream outside request context"_kj);
                    }
                    auto& pullIo = KJ_ASSERT_NONNULL(maybeIo);
                    auto* pullIoPtr = &pullIo;

                    auto chunkPromise = const_cast<FetchSession*>(bodyState->session.get())->requestNextChunk();
                    auto chunkPair = pullJs.newPromiseAndResolver<jsg::JsValue>();

                    struct ChunkResolverBox final: public kj::Refcounted {
                      kj::Maybe<jsg::Promise<jsg::JsValue>::Resolver> resolver;
                      kj::Own<BodyStreamState> bodyState;
                      ChunkResolverBox(jsg::Promise<jsg::JsValue>::Resolver r,
                          kj::Own<BodyStreamState> bs)
                          : resolver(kj::mv(r)),
                            bodyState(kj::mv(bs)) {}
                    };
                    auto box = kj::refcounted<ChunkResolverBox>(
                        kj::mv(chunkPair.resolver), kj::addRef(*bodyState));

                    pullIo.addTask(chunkPromise.then(
                        [pullIoPtr, box = kj::mv(box)](FetchChunkResult chunk) mutable {
                          pullIoPtr->runInJsLock(
                              [box = kj::mv(box), chunk = kj::mv(chunk)](jsg::Lock& cJs) mutable {
                                KJ_IF_SOME(cr, box->resolver) {
                                  auto ownedCr = kj::mv(cr);
                                  box->resolver = kj::none;
                                  if (!chunk.ok) {
                                    box->bodyState->abortReg = kj::none;
                                    if (chunk.aborted && box->bodyState->signal->getAborted(cJs)) {
                                      ownedCr.reject(cJs, box->bodyState->signal->getReason(cJs));
                                    } else {
                                      JSContext* c = cJs.getContext();
                                      JSValue g = JS_GetGlobalObject(c);
                                      JSValue te = JS_GetPropertyStr(c, g, "TypeError");
                                      JS_FreeValue(c, g);
                                      JSValue mv = JS_NewStringLen(c, chunk.error.begin(), chunk.error.size());
                                      JSValue ev = JS_CallConstructor(c, te, 1, &mv);
                                      JS_FreeValue(c, mv);
                                      JS_FreeValue(c, te);
                                      ownedCr.reject(cJs, jsg::JsValue(c, ev, true));
                                    }
                                    return;
                                  }
                                  if (chunk.eof) {
                                    box->bodyState->abortReg = kj::none;
                                    ownedCr.resolve(cJs, jsg::JsValue(cJs.getContext(), JS_NULL, false));
                                  } else {
                                    ownedCr.resolve(cJs, cJs.uint8Array(chunk.data.asPtr()));
                                  }
                                }
                              });
                        }));

                    return JS_DupValue(pullJs.getContext(), chunkPair.promise.raw());
                  },
                  [bodyState = kj::addRef(*bodyState)](jsg::Lock&, int, JSValueConst*) mutable -> JSValue {
                    const_cast<FetchSession*>(bodyState->session.get())->cancel();
                    bodyState->abortReg = kj::none;
                    return JS_UNDEFINED;
                  });

              body = api::Body::ExtractedBody{
                  api::Body::Storage(kj::mv(pullStream)), kj::none};
            }

            kj::Maybe<kj::String> statusText = kj::none;
            if (res.statusText.size() > 0) {
              statusText = kj::mv(res.statusText);
            }
            auto resp = cbJs.alloc<api::Response>(cbJs,
                res.statusCode,
                kj::mv(statusText),
                kj::mv(headers),
                kj::mv(body),
                kj::mv(res.finalUrl),
                res.redirected);
            ownedResolver.resolve(cbJs, kj::mv(resp));
          }
        });
      }));

  return JS_DupValue(js.getContext(), jsPair.promise.raw());
}

JSValue fetchNativeCallback(jsg::Lock& js, int argc, JSValueConst* argv) {
  JSContext* ctx = js.getContext();

  auto maybeIoCtx = IoContext::tryCurrent();
  if (maybeIoCtx == kj::none) {
    return makeRejectedTypeError(js,
        "Some functionality, such as asynchronous I/O, timeouts, and generating random values, "
        "can only be performed while handling a request."_kj);
  }
  auto& ioCtx = KJ_ASSERT_NONNULL(maybeIoCtx);

  if (argc < 1) {
    return makeRejectedTypeError(js, "fetch() requires at least 1 argument."_kj);
  }

  // Construct Request from (input, init?) catching JS exceptions to reject the returned Promise.
  jsg::Ref<api::Request> req;
  try {
    auto info = jsg::fromQuickJs<api::Request::Info>(js, argv[0]);
    jsg::Optional<api::Request::Initializer> init = kj::none;
    if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
      init = jsg::fromQuickJs<api::Request::Initializer>(js, argv[1]);
    }
    req = api::Request::constructor(js, kj::mv(info), kj::mv(init));
  } catch (jsg::JsExceptionThrown&) {
    JSValue exc = JS_GetException(ctx);
    JSValue rej = makeRejectedWithValue(js, exc);
    JS_FreeValue(ctx, exc);
    return rej;
  } catch (kj::Exception& e) {
    return makeRejectedTypeError(js, e.getDescription());
  }

  // Validate URL scheme.
  auto parsedUrl = jsg::Url::tryParse(req->getUrl());
  if (parsedUrl == kj::none) {
    return makeRejectedTypeError(js, kj::str("Invalid URL: ", req->getUrl()));
  }
  auto proto = KJ_ASSERT_NONNULL(parsedUrl).getProtocol();
  if (proto != "http:"_kj && proto != "https:"_kj) {
    return makeRejectedTypeError(js, kj::str("Fetch API cannot load ", req->getUrl(), ". URL scheme must be 'http' or 'https'."));
  }

  auto signal = req->getSignal(js);
  if (signal->getAborted(js)) {
    return makeRejectedWithValue(js, signal->getReason(js).raw());
  }

  // Snapshot headers into plain C++ vector.
  FetchRequestSpec spec;
  spec.method = req->getMethodEnum();
  spec.url = kj::str(KJ_ASSERT_NONNULL(parsedUrl).getHref());
  spec.redirect = req->getRedirectEnum();

  kj::HttpHeaderTable tmpTable;
  kj::HttpHeaders kjHdrs(tmpTable);
  req->shallowCopyHeadersTo(kjHdrs);
  kjHdrs.forEach([&spec](kj::StringPtr name, kj::StringPtr value) {
    spec.headers.add(FetchHeader{kj::str(name), kj::str(value)});
  });

  // Extract body (buffered bytes or ReadableStream).
  kj::Maybe<api::Body::Storage> bodyStorage;
  try {
    bodyStorage = req->takeStorageForFetch(js);
  } catch (jsg::JsExceptionThrown&) {
    JSValue exc = JS_GetException(ctx);
    JSValue rej = makeRejectedWithValue(js, exc);
    JS_FreeValue(ctx, exc);
    return rej;
  }

  KJ_IF_SOME(storage, bodyStorage) {
    KJ_SWITCH_ONEOF(storage) {
      KJ_CASE_ONEOF(bytes, kj::Array<kj::byte>) {
        spec.body = kj::mv(bytes);
        return startOutboundFetch(js, ioCtx, kj::mv(spec), kj::mv(signal));
      }
      KJ_CASE_ONEOF(stream, ReadableStreamHandle) {
        // Consume request body ReadableStream to ArrayBuffer, then start outbound fetch.
        auto abPromise = consumeReadableStreamToArrayBuffer(js, stream, kMaxRequestBodyBytes);
        auto specBox = kj::heap<FetchRequestSpec>(kj::mv(spec));
        auto sigBox = kj::heap<jsg::Ref<api::AbortSignal>>(kj::mv(signal));
        auto onBodyReady = js.makeNativeCallback(
            [specBox = kj::mv(specBox), sigBox = kj::mv(sigBox)](
                jsg::Lock& cbJs, int cbArgc, JSValueConst* cbArgv) mutable -> JSValue {
              auto maybeIo = IoContext::tryCurrent();
              if (maybeIo == kj::none) {
                return makeRejectedTypeError(cbJs, "Cannot start fetch outside request context"_kj);
              }
              JSContext* c = cbJs.getContext();
              if (cbArgc >= 1 && JS_IsArrayBuffer(cbArgv[0])) {
                size_t len = 0;
                uint8_t* ptr = JS_GetArrayBuffer(c, &len, cbArgv[0]);
                specBox->body = kj::heapArray<kj::byte>(len);
                if (len > 0 && ptr != nullptr) {
                  std::memcpy(specBox->body.begin(), ptr, len);
                }
              }
              return startOutboundFetch(cbJs, KJ_ASSERT_NONNULL(maybeIo), kj::mv(*specBox), kj::mv(*sigBox));
            });

        JSValue thenMethod = JS_GetPropertyStr(ctx, abPromise.raw(), "then");
        JSValue cbArg = onBodyReady.raw();
        JSValue chained = JS_Call(ctx, thenMethod, abPromise.raw(), 1, &cbArg);
        JS_FreeValue(ctx, thenMethod);
        return chained;
      }
    }
  }

  return startOutboundFetch(js, ioCtx, kj::mv(spec), kj::mv(signal));
}

}  // namespace

void installFetchGlobal(jsg::Lock& js) {
  auto global = js.getGlobal();
  global.set(js, "fetch"_kj, js.makeNativeCallback(&fetchNativeCallback));
}

}  // namespace workerd::esp32
