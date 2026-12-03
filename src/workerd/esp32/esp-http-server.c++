// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-http-server.h>

#ifdef ESP_PLATFORM

#include <workerd/esp32/esp-event-port.h>
#include <workerd/io/worker.h>
#include <workerd/io/worker-interface.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/debug.h>
#include <kj/vector.h>

#include <cstring>

namespace workerd::esp32 {

namespace {

const char* TAG = "workerd-http";

struct HeaderPair {
  kj::String name;
  kj::String value;
};

struct PendingHttpRequest {
  kj::HttpMethod method = kj::HttpMethod::GET;
  kj::String url;
  kj::Vector<HeaderPair> reqHeaders;
  kj::Array<kj::byte> reqBody;

  // Populated by the Worker task before signaling headersSem:
  uint statusCode = 500;
  kj::String statusLine;
  kj::Vector<HeaderPair> respHeaders;
  kj::Vector<kj::byte> respBody;

  // Chunked streaming state (used when expectedBodySize == kj::none):
  bool isChunked = false;
  volatile bool sendFailed = false;
  QueueHandle_t chunkQueue = nullptr;  // carries kj::Array<kj::byte>*; nullptr == EOF sentinel

  SemaphoreHandle_t headersSem = nullptr;     // signals headers (+ buffered body) ready
  SemaphoreHandle_t workerDoneSem = nullptr;  // signals Worker task finished touching `pending`
};

struct PendingReloadRequest {
  kj::StringPtr newCode;
  kj::StringPtr sourceLabel;
  esp_err_t result = ESP_FAIL;
  kj::String error;
  SemaphoreHandle_t doneSem = nullptr;
};

struct WorkerQueueItem {
  enum class Kind : uint8_t { STOP, HTTP_REQUEST, RELOAD };
  Kind kind = Kind::STOP;
  void* ptr = nullptr;
};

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

class VectorOutputStream final: public kj::AsyncOutputStream {
 public:
  explicit VectorOutputStream(kj::Vector<kj::byte>& out): out(out) {}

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

class ChunkedOutputStream final: public kj::AsyncOutputStream {
 public:
  explicit ChunkedOutputStream(PendingHttpRequest& pending): pending(pending) {}

  ~ChunkedOutputStream() noexcept(false) {
    finish();
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    if (pending.sendFailed) {
      return KJ_EXCEPTION(DISCONNECTED, "HTTP client disconnected during chunked response");
    }
    if (buffer.size() == 0) {
      return kj::READY_NOW;
    }
    auto* chunk = new kj::Array<kj::byte>(kj::heapArray<kj::byte>(buffer.size()));
    std::memcpy(chunk->begin(), buffer.begin(), buffer.size());
    if (xQueueSend(pending.chunkQueue, &chunk, portMAX_DELAY) != pdTRUE) {
      delete chunk;
      return KJ_EXCEPTION(FAILED, "Failed to enqueue HTTP chunk");
    }
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    for (auto piece: pieces) {
      auto p = write(piece);
      if (pending.sendFailed) return p;
    }
    return kj::READY_NOW;
  }

  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }

 private:
  void finish() {
    if (finished) return;
    finished = true;
    kj::Array<kj::byte>* eofSentinel = nullptr;
    xQueueSend(pending.chunkQueue, &eofSentinel, portMAX_DELAY);
  }

  PendingHttpRequest& pending;
  bool finished = false;
};

class PendingResponseCapture final: public kj::HttpService::Response {
 public:
  explicit PendingResponseCapture(PendingHttpRequest& pending): pending(pending) {}

  bool headersSignaled() const {
    return signaled;
  }

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize) override {
    pending.statusCode = statusCode;
    pending.statusLine = kj::str(statusCode, " ", statusText);
    headers.forEach([this](kj::StringPtr name, kj::StringPtr value) {
      pending.respHeaders.add(HeaderPair{kj::str(name), kj::str(value)});
    });

    if (expectedBodySize == kj::none) {
      // Streaming response: wake the httpd task immediately so chunks stream live.
      pending.isChunked = true;
      signaled = true;
      xSemaphoreGive(pending.headersSem);
      return kj::heap<ChunkedOutputStream>(pending);
    }

    pending.isChunked = false;
    return kj::heap<VectorOutputStream>(pending.respBody);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders&) override {
    KJ_UNIMPLEMENTED("WebSocket is not supported on ESP32");
  }

 private:
  PendingHttpRequest& pending;
  bool signaled = false;
};

kj::HttpMethod mapHttpdMethod(int method) {
  switch (method) {
    case HTTP_GET: return kj::HttpMethod::GET;
    case HTTP_HEAD: return kj::HttpMethod::HEAD;
    case HTTP_POST: return kj::HttpMethod::POST;
    case HTTP_PUT: return kj::HttpMethod::PUT;
    case HTTP_DELETE: return kj::HttpMethod::DELETE;
    case HTTP_OPTIONS: return kj::HttpMethod::OPTIONS;
    case HTTP_PATCH: return kj::HttpMethod::PATCH;
    default: return kj::HttpMethod::GET;
  }
}

void copyCommonRequestHeaders(httpd_req_t* req, kj::Vector<HeaderPair>& out) {
  static constexpr const char* kCommonHeaders[] = {
      "Host",
      "User-Agent",
      "Accept",
      "Content-Type",
      "Content-Length",
      "Authorization",
      "Cookie",
      "Origin",
      "Referer",
      "Cache-Control",
      "If-None-Match",
      "X-Forwarded-For",
      "X-Requested-With",
  };
  for (const char* name: kCommonHeaders) {
    size_t len = httpd_req_get_hdr_value_len(req, name);
    if (len > 0) {
      auto val = kj::heapString(len);
      if (httpd_req_get_hdr_value_str(req, name, val.begin(), len + 1) == ESP_OK) {
        out.add(HeaderPair{kj::str(name), kj::mv(val)});
      }
    }
  }
}

}  // namespace

struct EspHttpServer::Impl {
  EspHttpServerConfig config;
  kj::String workerCode;
  kj::String workerName;
  kj::String sourceLabel;
  kj::Maybe<kj::String> envJson;
  uint32_t reloadCount = 0;
  int64_t startedAtUs = 0;
  bool bootFallback = false;

  SemaphoreHandle_t stateMutex = nullptr;
  QueueHandle_t reqQueue = nullptr;
  SemaphoreHandle_t readySem = nullptr;
  TaskHandle_t workerTask = nullptr;
  httpd_handle_t server = nullptr;
  bool workerReady = false;
  volatile bool stopping = false;

  static void workerTaskEntry(void* arg) {
    auto* self = static_cast<Impl*>(arg);
    self->runWorkerLoop();
    vTaskDelete(nullptr);
  }

  struct ActiveWorker {
    kj::Own<const workerd::Worker::Isolate> isolate;
    kj::Own<const workerd::Worker::Script> script;
    kj::Own<const workerd::Worker> worker;
    kj::Own<workerd::WorkerInterface> entrypoint;
  };

  ActiveWorker buildWorker(kj::StringPtr code, kj::Timer& timer, const kj::HttpHeaderTable& headerTable) {
    auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(
        config.jsMemoryLimitBytes, config.jsMaxStackBytes, config.jsCpuLimitMs);
    auto script = kj::atomicRefcounted<workerd::Worker::Script>(
        kj::atomicAddRef(*isolate), code, workerName);

    kj::Maybe<kj::String> envCopy;
    KJ_IF_SOME(e, envJson) {
      envCopy = kj::str(e);
    }
    auto worker = kj::atomicRefcounted<workerd::Worker>(
        kj::atomicAddRef(*script), kj::mv(envCopy));
    auto entrypoint = workerd::newEspWorkerEntrypoint(
        kj::atomicAddRef(*worker), timer, headerTable);

    return ActiveWorker{
        kj::mv(isolate), kj::mv(script), kj::mv(worker), kj::mv(entrypoint)};
  }

  void runWorkerLoop() {
    ESP_LOGI(TAG, "Worker task started on core %d (free internal: %lu bytes, PSRAM: %lu bytes)",
        (int)xPortGetCoreID(),
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    try {
      EspEventPort eventPort;
      kj::EventLoop loop(eventPort);
      kj::WaitScope waitScope(loop);
      kj::HttpHeaderTable headerTable;

      kj::Maybe<ActiveWorker> active = buildWorker(workerCode, eventPort.getTimer(), headerTable);
      startedAtUs = esp_timer_get_time();

      ESP_LOGI(TAG,
          "workerd Worker initialized! Free internal: %lu bytes (min: %lu), PSRAM: %lu bytes (JS limit: %lu bytes)",
          (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
          (unsigned long)config.jsMemoryLimitBytes);

      workerReady = true;
      xSemaphoreGive(readySem);

      // Process incoming HTTP requests and hot-reload commands sequentially on the KJ EventLoop.
      WorkerQueueItem item{};
      while (!stopping) {
        if (xQueueReceive(reqQueue, &item, pdMS_TO_TICKS(100)) != pdTRUE) {
          continue;
        }
        if (item.kind == WorkerQueueItem::Kind::STOP || item.ptr == nullptr) {
          break;
        }

        if (item.kind == WorkerQueueItem::Kind::RELOAD) {
          auto* reload = static_cast<PendingReloadRequest*>(item.ptr);
          handleReload(active, *reload, eventPort.getTimer(), headerTable);
          xSemaphoreGive(reload->doneSem);
          continue;
        }

        auto* pending = static_cast<PendingHttpRequest*>(item.ptr);
        bool headersAlreadySignaled = false;
        try {
          // Sync kj::Timer to current esp_timer wall clock before scheduling any request timers.
          eventPort.poll();
          kj::HttpHeaders kjHeaders(headerTable);
          for (const auto& hdr: pending->reqHeaders) {
            kjHeaders.addPtrPtr(hdr.name, hdr.value);
          }
          BufferInputStream bodyStream(pending->reqBody.asPtr());
          PendingResponseCapture capture(*pending);

          KJ_ASSERT_NONNULL(active).entrypoint->request(
              pending->method, pending->url, kjHeaders, bodyStream, capture)
              .wait(waitScope);
          headersAlreadySignaled = capture.headersSignaled();
        } catch (kj::Exception& e) {
          ESP_LOGE(TAG, "Dispatch exception: %s", e.getDescription().cStr());
          if (!pending->isChunked) {
            pending->statusCode = 500;
            pending->statusLine = kj::str("500 Internal Server Error");
            auto msg = kj::str("Internal error: ", e.getDescription());
            pending->respBody.clear();
            pending->respBody.addAll(msg.asBytes());
          }
        }
        if (!headersAlreadySignaled && !pending->isChunked) {
          xSemaphoreGive(pending->headersSem);
        }
        xSemaphoreGive(pending->workerDoneSem);
      }
    } catch (kj::Exception& e) {
      ESP_LOGE(TAG, "Worker initialization failed: %s", e.getDescription().cStr());
      workerReady = false;
      xSemaphoreGive(readySem);
    }
  }

  void handleReload(kj::Maybe<ActiveWorker>& active,
      PendingReloadRequest& reload,
      kj::Timer& timer,
      const kj::HttpHeaderTable& headerTable) {
    bool canSideBySide = (config.jsMemoryLimitBytes >= 1024 * 1024);

    if (canSideBySide) {
      // PSRAM build: build & validate the new isolate side-by-side so errors never disrupt traffic.
      try {
        auto next = buildWorker(reload.newCode, timer, headerTable);
        // Destroy old worker before moving new one in to minimize peak fragmentation.
        active = kj::none;
        active = kj::mv(next);
      } catch (kj::Exception& e) {
        reload.result = ESP_ERR_INVALID_ARG;
        reload.error = kj::str(e.getDescription());
        ESP_LOGW(TAG, "Worker reload rejected: %s", reload.error.cStr());
        return;
      }
    } else {
      // Constrained RAM build (C3/C6 without PSRAM): syntax-check first before tearing down old isolate.
      try {
        auto& cur = KJ_ASSERT_NONNULL(active);
        workerd::Worker::Lock lock(*cur.isolate);
        lock.getJsgLock().compileModuleSyntaxCheck(reload.newCode, workerName);
      } catch (kj::Exception& e) {
        reload.result = ESP_ERR_INVALID_ARG;
        reload.error = kj::str(e.getDescription());
        ESP_LOGW(TAG, "Worker syntax check failed: %s", reload.error.cStr());
        return;
      }

      kj::String prevCode;
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      prevCode = kj::str(workerCode);
      xSemaphoreGive(stateMutex);

      active = kj::none;
      try {
        active = buildWorker(reload.newCode, timer, headerTable);
      } catch (kj::Exception& e) {
        reload.result = ESP_ERR_INVALID_ARG;
        reload.error = kj::str(e.getDescription());
        ESP_LOGW(TAG, "Worker reload eval failed (rolling back): %s", reload.error.cStr());
        try {
          active = buildWorker(prevCode, timer, headerTable);
        } catch (kj::Exception& rbErr) {
          ESP_LOGE(TAG, "Worker rollback failed: %s", rbErr.getDescription().cStr());
        }
        return;
      }
    }

    xSemaphoreTake(stateMutex, portMAX_DELAY);
    workerCode = kj::str(reload.newCode);
    sourceLabel = kj::str(reload.sourceLabel);
    reloadCount++;
    bootFallback = false;
    xSemaphoreGive(stateMutex);

    reload.result = ESP_OK;
    ESP_LOGI(TAG,
        "Hot-reloaded Worker (%u bytes, source=%s, reload #%lu, free internal: %lu, PSRAM: %lu)",
        (unsigned)reload.newCode.size(),
        reload.sourceLabel.cStr(),
        (unsigned long)reloadCount,
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  }

  static esp_err_t wildcardHandler(httpd_req_t* req) {
    auto* self = static_cast<Impl*>(req->user_ctx);
    if (self == nullptr || self->stopping) {
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Server stopping");
      return ESP_FAIL;
    }

    PendingHttpRequest pending;
    pending.method = mapHttpdMethod(req->method);

    // Construct full URL from Host header + URI (or fallback http://localhost)
    size_t hostLen = httpd_req_get_hdr_value_len(req, "Host");
    if (hostLen > 0) {
      auto host = kj::heapString(hostLen);
      if (httpd_req_get_hdr_value_str(req, "Host", host.begin(), hostLen + 1) == ESP_OK) {
        pending.url = kj::str("http://", host, req->uri);
      } else {
        pending.url = kj::str("http://localhost", req->uri);
      }
    } else {
      pending.url = kj::str("http://localhost", req->uri);
    }

    copyCommonRequestHeaders(req, pending.reqHeaders);

    // Read request body (if present)
    if (req->content_len > 0) {
      if (req->content_len > self->config.maxRequestBodyBytes) {
        httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "Request body too large");
        return ESP_OK;
      }
      auto buf = kj::heapArray<kj::byte>(req->content_len);
      size_t received = 0;
      while (received < req->content_len) {
        int r = httpd_req_recv(
            req, reinterpret_cast<char*>(buf.begin() + received), req->content_len - received);
        if (r <= 0) {
          if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
          return ESP_FAIL;
        }
        received += static_cast<size_t>(r);
      }
      pending.reqBody = kj::mv(buf);
    }

    pending.headersSem = xSemaphoreCreateBinary();
    pending.workerDoneSem = xSemaphoreCreateBinary();
    pending.chunkQueue = xQueueCreate(4, sizeof(kj::Array<kj::byte>*));
    if (pending.headersSem == nullptr || pending.workerDoneSem == nullptr ||
        pending.chunkQueue == nullptr) {
      if (pending.headersSem) vSemaphoreDelete(pending.headersSem);
      if (pending.workerDoneSem) vSemaphoreDelete(pending.workerDoneSem);
      if (pending.chunkQueue) vQueueDelete(pending.chunkQueue);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
      return ESP_FAIL;
    }

    WorkerQueueItem item{WorkerQueueItem::Kind::HTTP_REQUEST, &pending};
    if (xQueueSend(self->reqQueue, &item, pdMS_TO_TICKS(5000)) != pdTRUE) {
      vSemaphoreDelete(pending.headersSem);
      vSemaphoreDelete(pending.workerDoneSem);
      vQueueDelete(pending.chunkQueue);
      httpd_resp_set_status(req, "503 Service Unavailable");
      httpd_resp_sendstr(req, "Worker queue full");
      return ESP_OK;
    }

    xSemaphoreTake(pending.headersSem, portMAX_DELAY);

    // Send response status and headers back via esp_http_server.
    if (pending.statusLine.size() > 0) {
      httpd_resp_set_status(req, pending.statusLine.cStr());
    }
    for (const auto& hdr: pending.respHeaders) {
      if (strcasecmp(hdr.name.cStr(), "content-type") == 0) {
        httpd_resp_set_type(req, hdr.value.cStr());
      } else if (strcasecmp(hdr.name.cStr(), "content-length") == 0 ||
                 strcasecmp(hdr.name.cStr(), "transfer-encoding") == 0) {
        // httpd_resp_send / httpd_resp_send_chunk manage Content-Length and Transfer-Encoding.
      } else {
        httpd_resp_set_hdr(req, hdr.name.cStr(), hdr.value.cStr());
      }
    }

    esp_err_t sendRes = ESP_OK;
    if (pending.isChunked) {
      // Live chunked HTTP/1.1 streaming: send each chunk as it arrives from ReadableStream.
      kj::Array<kj::byte>* chunk = nullptr;
      while (xQueueReceive(pending.chunkQueue, &chunk, portMAX_DELAY) == pdTRUE) {
        if (chunk == nullptr) {
          break;
        }
        if (!pending.sendFailed && chunk->size() > 0) {
          sendRes = httpd_resp_send_chunk(
              req, reinterpret_cast<const char*>(chunk->begin()), static_cast<ssize_t>(chunk->size()));
          if (sendRes != ESP_OK) {
            pending.sendFailed = true;
          }
        }
        delete chunk;
      }
      if (!pending.sendFailed) {
        sendRes = httpd_resp_send_chunk(req, nullptr, 0);
      }
    } else {
      sendRes = httpd_resp_send(req,
          reinterpret_cast<const char*>(pending.respBody.begin()),
          static_cast<ssize_t>(pending.respBody.size()));
    }

    // Wait for Worker task to finish touching `pending` before freeing stack state.
    xSemaphoreTake(pending.workerDoneSem, portMAX_DELAY);
    vSemaphoreDelete(pending.headersSem);
    vSemaphoreDelete(pending.workerDoneSem);
    vQueueDelete(pending.chunkQueue);
    return sendRes;
  }
};

EspHttpServer::EspHttpServer(EspHttpServerConfig config) {
  impl = new Impl{};
  impl->config = config;
  impl->workerCode = kj::str(config.workerModuleCode);
  impl->workerName = kj::str(config.workerModuleName);
  impl->sourceLabel = kj::str(config.initialSourceLabel);
  impl->bootFallback = config.bootFallback;
  impl->stateMutex = xSemaphoreCreateMutex();
  KJ_IF_SOME(e, config.envJson) {
    impl->envJson = kj::str(e);
  }
}

EspHttpServer::~EspHttpServer() noexcept {
  stop();
  if (impl != nullptr) {
    if (impl->stateMutex != nullptr) vSemaphoreDelete(impl->stateMutex);
    if (impl->readySem != nullptr) vSemaphoreDelete(impl->readySem);
    if (impl->reqQueue != nullptr) vQueueDelete(impl->reqQueue);
    delete impl;
    impl = nullptr;
  }
}

esp_err_t EspHttpServer::start() {
  impl->reqQueue = xQueueCreate(8, sizeof(WorkerQueueItem));
  impl->readySem = xSemaphoreCreateBinary();
  if (impl->reqQueue == nullptr || impl->readySem == nullptr || impl->stateMutex == nullptr) {
    return ESP_ERR_NO_MEM;
  }

  // Pin Worker task to core 1 on dual-core chips (ESP32-S3) or core 0 on single-core (C3/C6).
  BaseType_t core = (portNUM_PROCESSORS > 1) ? 1 : 0;
  BaseType_t ok = xTaskCreatePinnedToCore(
      &Impl::workerTaskEntry,
      "workerd_worker",
      impl->config.workerTaskStackBytes,
      impl,
      5,
      &impl->workerTask,
      core);
  if (ok != pdPASS) {
    return ESP_ERR_NO_MEM;
  }

  xSemaphoreTake(impl->readySem, portMAX_DELAY);
  if (!impl->workerReady) {
    return ESP_FAIL;
  }

  httpd_config_t httpdCfg = HTTPD_DEFAULT_CONFIG();
  httpdCfg.server_port = impl->config.port;
  httpdCfg.uri_match_fn = httpd_uri_match_wildcard;
  httpdCfg.stack_size = 8192;
  httpdCfg.max_uri_handlers = 8;

  esp_err_t err = httpd_start(&impl->server, &httpdCfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
    return err;
  }

  static constexpr httpd_method_t kMethods[] = {
      HTTP_GET, HTTP_POST, HTTP_PUT, HTTP_DELETE, HTTP_HEAD, HTTP_OPTIONS, HTTP_PATCH,
  };
  for (auto m: kMethods) {
    httpd_uri_t uri{};
    uri.uri = "/*";
    uri.method = m;
    uri.handler = &Impl::wildcardHandler;
    uri.user_ctx = impl;
    httpd_register_uri_handler(impl->server, &uri);
  }

  ESP_LOGI(TAG, "workerd HTTP server listening on port %u", (unsigned)impl->config.port);
  return ESP_OK;
}

void EspHttpServer::stop() {
  if (impl == nullptr) return;
  impl->stopping = true;
  if (impl->server != nullptr) {
    httpd_stop(impl->server);
    impl->server = nullptr;
  }
  if (impl->reqQueue != nullptr) {
    WorkerQueueItem sentinel{WorkerQueueItem::Kind::STOP, nullptr};
    xQueueSend(impl->reqQueue, &sentinel, pdMS_TO_TICKS(100));
  }
}

esp_err_t EspHttpServer::reloadWorker(
    kj::StringPtr newCode, kj::StringPtr sourceLabel, kj::String& errorOut) {
  if (impl == nullptr || impl->stopping || !impl->workerReady || impl->reqQueue == nullptr) {
    errorOut = kj::str("Worker server is not running");
    return ESP_ERR_INVALID_STATE;
  }

  PendingReloadRequest reload;
  reload.newCode = newCode;
  reload.sourceLabel = sourceLabel;
  reload.doneSem = xSemaphoreCreateBinary();
  if (reload.doneSem == nullptr) {
    errorOut = kj::str("Out of memory");
    return ESP_ERR_NO_MEM;
  }

  WorkerQueueItem item{WorkerQueueItem::Kind::RELOAD, &reload};
  if (xQueueSend(impl->reqQueue, &item, pdMS_TO_TICKS(10000)) != pdTRUE) {
    vSemaphoreDelete(reload.doneSem);
    errorOut = kj::str("Timed out waiting for Worker queue");
    return ESP_ERR_TIMEOUT;
  }

  xSemaphoreTake(reload.doneSem, portMAX_DELAY);
  vSemaphoreDelete(reload.doneSem);

  if (reload.result != ESP_OK) {
    errorOut = kj::mv(reload.error);
  }
  return reload.result;
}

kj::String EspHttpServer::getWorkerCode() const {
  if (impl == nullptr) return kj::str();
  xSemaphoreTake(impl->stateMutex, portMAX_DELAY);
  auto copy = kj::str(impl->workerCode);
  xSemaphoreGive(impl->stateMutex);
  return copy;
}

EspWorkerStatus EspHttpServer::getStatus() const {
  EspWorkerStatus status;
  if (impl == nullptr) return status;
  xSemaphoreTake(impl->stateMutex, portMAX_DELAY);
  status.running = impl->workerReady && !impl->stopping;
  status.source = kj::str(impl->sourceLabel);
  status.moduleName = kj::str(impl->workerName);
  status.codeBytes = impl->workerCode.size();
  status.reloadCount = impl->reloadCount;
  status.bootFallback = impl->bootFallback;
  if (impl->startedAtUs > 0) {
    int64_t nowUs = esp_timer_get_time();
    status.uptimeMs = nowUs > impl->startedAtUs
        ? static_cast<uint64_t>((nowUs - impl->startedAtUs) / 1000)
        : 0;
  }
  xSemaphoreGive(impl->stateMutex);
  return status;
}

uint16_t EspHttpServer::getPort() const {
  return impl != nullptr ? impl->config.port : 80;
}

}  // namespace workerd::esp32

#endif  // ESP_PLATFORM
