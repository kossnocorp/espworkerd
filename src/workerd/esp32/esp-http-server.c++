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

  // Populated by the Worker task before signaling doneSem:
  uint statusCode = 500;
  kj::String statusLine;
  kj::Vector<HeaderPair> respHeaders;
  kj::Vector<kj::byte> respBody;

  SemaphoreHandle_t doneSem = nullptr;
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

class PendingResponseCapture final: public kj::HttpService::Response {
 public:
  explicit PendingResponseCapture(PendingHttpRequest& pending): pending(pending) {}

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t>) override {
    pending.statusCode = statusCode;
    pending.statusLine = kj::str(statusCode, " ", statusText);
    headers.forEach([this](kj::StringPtr name, kj::StringPtr value) {
      pending.respHeaders.add(HeaderPair{kj::str(name), kj::str(value)});
    });
    return kj::heap<VectorOutputStream>(pending.respBody);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders&) override {
    KJ_UNIMPLEMENTED("WebSocket is not supported on ESP32");
  }

 private:
  PendingHttpRequest& pending;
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
  kj::Maybe<kj::String> envJson;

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

      auto isolate = kj::atomicRefcounted<workerd::Worker::Isolate>(
          config.jsMemoryLimitBytes, config.jsMaxStackBytes);
      auto script = kj::atomicRefcounted<workerd::Worker::Script>(
          kj::atomicAddRef(*isolate), workerCode, workerName);

      kj::Maybe<kj::String> envCopy;
      KJ_IF_SOME(e, envJson) {
        envCopy = kj::str(e);
      }
      auto worker = kj::atomicRefcounted<workerd::Worker>(
          kj::atomicAddRef(*script), kj::mv(envCopy));
      auto entrypoint = workerd::newEspWorkerEntrypoint(
          kj::atomicAddRef(*worker), eventPort.getTimer(), headerTable);

      ESP_LOGI(TAG,
          "workerd Worker initialized! Free internal: %lu bytes (min: %lu), PSRAM: %lu bytes (JS limit: %lu bytes)",
          (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
          (unsigned long)config.jsMemoryLimitBytes);

      workerReady = true;
      xSemaphoreGive(readySem);

      // Process incoming HTTP requests sequentially on the KJ EventLoop.
      PendingHttpRequest* pending = nullptr;
      while (!stopping) {
        if (xQueueReceive(reqQueue, &pending, pdMS_TO_TICKS(100)) == pdTRUE) {
          if (pending == nullptr) {
            break;
          }
          try {
            // Sync kj::Timer to current esp_timer wall clock before scheduling any request timers.
            eventPort.poll();
            kj::HttpHeaders kjHeaders(headerTable);
            for (const auto& hdr: pending->reqHeaders) {
              kjHeaders.addPtrPtr(hdr.name, hdr.value);
            }
            BufferInputStream bodyStream(pending->reqBody.asPtr());
            PendingResponseCapture capture(*pending);

            entrypoint->request(
                pending->method, pending->url, kjHeaders, bodyStream, capture)
                .wait(waitScope);
          } catch (kj::Exception& e) {
            ESP_LOGE(TAG, "Dispatch exception: %s", e.getDescription().cStr());
            pending->statusCode = 500;
            pending->statusLine = kj::str("500 Internal Server Error");
            auto msg = kj::str("Internal error: ", e.getDescription());
            pending->respBody.clear();
            pending->respBody.addAll(msg.asBytes());
          }
          xSemaphoreGive(pending->doneSem);
        }
      }
    } catch (kj::Exception& e) {
      ESP_LOGE(TAG, "Worker initialization failed: %s", e.getDescription().cStr());
      workerReady = false;
      xSemaphoreGive(readySem);
    }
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

    pending.doneSem = xSemaphoreCreateBinary();
    if (pending.doneSem == nullptr) {
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
      return ESP_FAIL;
    }

    PendingHttpRequest* ptr = &pending;
    if (xQueueSend(self->reqQueue, &ptr, pdMS_TO_TICKS(5000)) != pdTRUE) {
      vSemaphoreDelete(pending.doneSem);
      httpd_resp_set_status(req, "503 Service Unavailable");
      httpd_resp_sendstr(req, "Worker queue full");
      return ESP_OK;
    }

    xSemaphoreTake(pending.doneSem, portMAX_DELAY);
    vSemaphoreDelete(pending.doneSem);

    // Send response status, headers, and body back via esp_http_server.
    if (pending.statusLine.size() > 0) {
      httpd_resp_set_status(req, pending.statusLine.cStr());
    }
    for (const auto& hdr: pending.respHeaders) {
      if (strcasecmp(hdr.name.cStr(), "content-type") == 0) {
        httpd_resp_set_type(req, hdr.value.cStr());
      } else if (strcasecmp(hdr.name.cStr(), "content-length") == 0) {
        // httpd_resp_send sets Content-Length automatically.
      } else {
        httpd_resp_set_hdr(req, hdr.name.cStr(), hdr.value.cStr());
      }
    }

    return httpd_resp_send(req,
        reinterpret_cast<const char*>(pending.respBody.begin()),
        static_cast<ssize_t>(pending.respBody.size()));
  }
};

EspHttpServer::EspHttpServer(EspHttpServerConfig config) {
  impl = new Impl{};
  impl->config = config;
  impl->workerCode = kj::str(config.workerModuleCode);
  impl->workerName = kj::str(config.workerModuleName);
  KJ_IF_SOME(e, config.envJson) {
    impl->envJson = kj::str(e);
  }
}

EspHttpServer::~EspHttpServer() noexcept {
  stop();
  delete impl;
  impl = nullptr;
}

esp_err_t EspHttpServer::start() {
  impl->reqQueue = xQueueCreate(4, sizeof(PendingHttpRequest*));
  impl->readySem = xSemaphoreCreateBinary();
  if (impl->reqQueue == nullptr || impl->readySem == nullptr) {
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
    PendingHttpRequest* sentinel = nullptr;
    xQueueSend(impl->reqQueue, &sentinel, pdMS_TO_TICKS(100));
  }
}

}  // namespace workerd::esp32

#endif  // ESP_PLATFORM
