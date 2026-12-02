// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-worker.h>

#include <workerd/api/headers.h>
#include <workerd/api/http.h>
#include <workerd/io/features.h>

namespace workerd {

namespace {

thread_local const Worker::Api* currentWorkerApi = nullptr;

// Minimal ExecutionContext passed as the 3rd arg (`ctx`) to `fetch(request, env, ctx)`.
class ExecutionContext final: public jsg::Object {
 public:
  void waitUntil(jsg::Lock& js, jsg::JsValue promise) {
    // Microtasks are drained before completing the request in M1.
    (void)js;
    (void)promise;
  }
  void passThroughOnException() {}

  JSG_RESOURCE_TYPE(ExecutionContext) {
    JSG_METHOD(waitUntil);
    JSG_METHOD(passThroughOnException);
  }
};

kj::Promise<kj::Array<kj::byte>> readAllBody(kj::AsyncInputStream& stream) {
  struct Reader {
    kj::AsyncInputStream& stream;
    kj::Vector<kj::byte> buf;
    kj::byte chunk[1024];

    kj::Promise<kj::Array<kj::byte>> next() {
      return stream.tryRead(chunk, 1, sizeof(chunk))
          .then([this](size_t n) -> kj::Promise<kj::Array<kj::byte>> {
            if (n == 0) {
              return buf.releaseAsArray();
            }
            buf.addAll(kj::arrayPtr(chunk, n));
            return next();
          });
    }
  };
  auto reader = kj::heap<Reader>(Reader{stream, {}, {}});
  auto promise = reader->next();
  return promise.attach(kj::mv(reader));
}

class EspWorkerEntrypoint final: public WorkerInterface {
 public:
  EspWorkerEntrypoint(
      kj::Own<const Worker> worker, kj::Timer& timer, const kj::HttpHeaderTable& headerTable)
      : worker(kj::mv(worker)),
        timer(timer),
        headerTable(headerTable) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    bool hasBody = (method != kj::HttpMethod::GET && method != kj::HttpMethod::HEAD);
    kj::Promise<kj::Array<kj::byte>> bodyPromise =
        hasBody ? readAllBody(requestBody) : kj::Promise<kj::Array<kj::byte>>(kj::heapArray<kj::byte>(0));

    auto urlCopy = kj::str(url);
    auto headersCopy = headers.clone();

    return bodyPromise.then(
        [this, method, url = kj::mv(urlCopy), headers = kj::mv(headersCopy), &response](
            kj::Array<kj::byte> bodyBytes) mutable -> kj::Promise<void> {
          auto flags = worker->getIsolate().getFeatureFlags();
          IoContext ioCtx(flags, timer);
          IoContext::Scope ioScope(ioCtx);
          Worker::Lock lock(worker->getIsolate());
          jsg::Lock& js = lock.getJsgLock();

          try {
            // 1. Build real workerd::api::Headers & Request
            auto reqHeaders = js.alloc<api::Headers>(js, headers, api::Headers::Guard::NONE);
            kj::Maybe<api::Body::ExtractedBody> reqBody = kj::none;
            if (bodyBytes.size() > 0) {
              reqBody = api::Body::ExtractedBody{kj::mv(bodyBytes), kj::none};
            }
            auto req = js.alloc<api::Request>(js, method, url, kj::mv(reqHeaders), kj::mv(reqBody));

            // 2. Build env & ctx
            jsg::JsValue envVal = js.obj();
            KJ_IF_SOME(envJson, worker->getEnvJson()) {
              envVal = js.jsonParse(envJson);
            }
            auto ctxObj = js.alloc<ExecutionContext>();

            // 3. Look up export default.fetch
            auto ns = worker->getScript().getModuleNamespace(js);
            auto defExport = ns.get(js, "default"_kj);
            KJ_REQUIRE(defExport.isObject(), "Worker ES module must export a default object");
            jsg::JsObject defObj(defExport.rawCtx(), defExport.raw(), false);
            auto fetchVal = defObj.get(js, "fetch"_kj);
            KJ_REQUIRE(fetchVal.isFunction(), "Worker default export must define a fetch() method");

            // 4. Invoke defaultExport.fetch(request, env, ctx)
            JSContext* rawCtx = js.getContext();
            JSValue jsArgs[3];
            jsArgs[0] = jsg::toQuickJs(js, kj::mv(req));
            jsArgs[1] = jsg::toQuickJs(js, envVal);
            jsArgs[2] = jsg::toQuickJs(js, kj::mv(ctxObj));

            JSValue rawResult = JS_Call(rawCtx, fetchVal.raw(), defObj.raw(), 3, jsArgs);
            for (int i = 0; i < 3; ++i) {
              JS_FreeValue(rawCtx, jsArgs[i]);
            }
            if (JS_IsException(rawResult)) {
              throw jsg::quickJsExceptionToKj(rawCtx);
            }

            // 5. Unwrap Response (synchronously or via Promise<Response>)
            jsg::Ref<api::Response> resp;
            if (JS_IsPromise(rawResult)) {
              jsg::Promise<jsg::Ref<api::Response>> respPromise(
                  jsg::Value(rawCtx, rawResult, true));
              try {
                resp = respPromise.awaitSync(js);
              } catch (jsg::JsExceptionThrown&) {
                throw jsg::quickJsExceptionToKj(rawCtx);
              }
            } else {
              try {
                resp = jsg::fromQuickJs<jsg::Ref<api::Response>>(js, rawResult);
              } catch (jsg::JsExceptionThrown&) {
                JS_FreeValue(rawCtx, rawResult);
                throw jsg::quickJsExceptionToKj(rawCtx);
              }
              JS_FreeValue(rawCtx, rawResult);
            }

            // Drain any remaining microtasks before responding.
            js.drainMicrotasks();

            // 6. Send response through kj::HttpService::Response
            return resp->send(js, response, headerTable);
          } catch (kj::Exception& e) {
            auto msg = kj::str("Worker exception: ", e.getDescription());
            kj::HttpHeaders errHeaders(headerTable);
            errHeaders.setPtr(kj::HttpHeaderId::CONTENT_TYPE, "text/plain; charset=utf-8");
            auto stream = response.send(500, "Internal Server Error", errHeaders, msg.size());
            auto bytes = msg.asBytes();
            auto p = stream->write(bytes);
            return p.attach(kj::mv(msg), kj::mv(stream));
          }
        });
  }

  kj::Promise<void> connect(kj::StringPtr,
      const kj::HttpHeaders&,
      kj::AsyncIoStream&,
      ConnectResponse&,
      kj::HttpConnectSettings) override {
    KJ_UNIMPLEMENTED("CONNECT is not implemented on ESP32");
  }

 private:
  kj::Own<const Worker> worker;
  kj::Timer& timer;
  const kj::HttpHeaderTable& headerTable;
};

}  // namespace

// -----------------------------------------------------------------------------
// Worker::Api
// -----------------------------------------------------------------------------

const Worker::Api& Worker::Api::current() {
  KJ_REQUIRE(currentWorkerApi != nullptr, "No active Worker::Api on current thread");
  return *currentWorkerApi;
}

kj::Maybe<const Worker::Api&> Worker::Api::tryCurrent() {
  if (currentWorkerApi != nullptr) {
    return *currentWorkerApi;
  }
  return kj::none;
}

// -----------------------------------------------------------------------------
// Worker::Isolate
// -----------------------------------------------------------------------------

Worker::Isolate::Isolate(size_t memoryLimitBytes, size_t maxStackBytes) {
  auto flagsBuilder = flagsMessage.initRoot<CompatibilityFlags>();
  flagsBuilder.setHttpHeadersGetSetCookie(true);
  flagsBuilder.setJsgPropertyOnPrototypeTemplate(true);
  flagsBuilder.setCaptureThrowsAsRejections(true);
  featureFlags = flagsBuilder.asReader();

  api = kj::heap<Api>(featureFlags);
  jsgIsolate = kj::heap<jsg::IsolateBase>(memoryLimitBytes, maxStackBytes);

  // Register core Web APIs on the isolate's global context.
  Lock lock(*this);
  auto& js = lock.getJsgLock();
  configureJsgIsolate(js, featureFlags);
  js.installConsole();

  jsg::registerResourceType<api::Headers>(js, "Headers", featureFlags);
  jsg::registerResourceType<api::Body>(js, "Body", featureFlags);
  jsg::registerResourceType<api::Request>(js, "Request", featureFlags);
  jsg::registerResourceType<api::Response>(js, "Response", featureFlags);
  jsg::registerResourceTypeWithVisibility<ExecutionContext>(
      js, "ExecutionContext", /*exposeGlobal=*/false);
}

Worker::Isolate::~Isolate() noexcept(false) = default;

// -----------------------------------------------------------------------------
// Worker::Script
// -----------------------------------------------------------------------------

Worker::Script::Script(
    kj::Own<const Isolate> isolate, kj::StringPtr esModuleCode, kj::StringPtr moduleName)
    : isolate(kj::mv(isolate)) {
  Lock lock(*this->isolate);
  auto& js = lock.getJsgLock();
  auto ns = js.evalModule(esModuleCode, moduleName);
  moduleNamespace = jsg::Value(js.getContext(), ns.raw(), false);
}

Worker::Script::~Script() noexcept(false) {
  moduleNamespace.reset();
}

jsg::JsObject Worker::Script::getModuleNamespace(jsg::Lock& js) const {
  auto h = moduleNamespace.getHandle(js);
  return jsg::JsObject(h.rawCtx(), h.raw(), false);
}

// -----------------------------------------------------------------------------
// Worker::Lock
// -----------------------------------------------------------------------------

Worker::Lock::Lock(const Isolate& isolate)
    : jsgLock(isolate.getJsgIsolate(), isolate.getJsgIsolate().getDefaultContext()),
      prevApi(currentWorkerApi) {
  currentWorkerApi = &isolate.getApi();
}

Worker::Lock::~Lock() noexcept {
  currentWorkerApi = prevApi;
}

// -----------------------------------------------------------------------------
// Worker
// -----------------------------------------------------------------------------

Worker::Worker(kj::Own<const Script> script, kj::Maybe<kj::String> envJson)
    : script(kj::mv(script)),
      envJson(kj::mv(envJson)) {}

Worker::~Worker() noexcept(false) = default;

kj::Own<WorkerInterface> newEspWorkerEntrypoint(
    kj::Own<const Worker> worker, kj::Timer& timer, const kj::HttpHeaderTable& headerTable) {
  return kj::heap<EspWorkerEntrypoint>(kj::mv(worker), timer, headerTable);
}

}  // namespace workerd
