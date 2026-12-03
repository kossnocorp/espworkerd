// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-worker.h>

#include <workerd/api/basics.h>
#include <workerd/api/blob.h>
#include <workerd/api/encoding.h>
#include <workerd/api/headers.h>
#include <workerd/api/http.h>
#include <workerd/api/url-standard.h>
#include <workerd/esp32/esp-fetch.h>
#include <workerd/esp32/esp-streams.h>
#include <workerd/io/features.h>

#include <cmath>

namespace workerd {

namespace {

thread_local const Worker::Api* currentWorkerApi = nullptr;

// Minimal ExecutionContext passed as the 3rd arg (`ctx`) to `fetch(request, env, ctx)`.
class ExecutionContext final: public jsg::Object {
 public:
  void waitUntil(jsg::Lock& js, jsg::JsValue promise) {
    if (promise.isPromise()) {
      auto kjPromise = jsg::awaitJs<void>(
          js, jsg::Promise<void>(jsg::Value(js.getContext(), promise.raw(), false)));
      IoContext::current().addWaitUntil(kj::mv(kjPromise));
    }
  }
  void passThroughOnException() {}

  JSG_RESOURCE_TYPE(ExecutionContext) {
    JSG_METHOD(waitUntil);
    JSG_METHOD(passThroughOnException);
  }
};

void installTimerGlobals(jsg::Lock& js, TimeoutId::Generator& idGen) {
  auto makeTimerInstaller = [&idGen](bool repeat) {
    return [&idGen, repeat](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
      JSContext* ctx = cbJs.getContext();
      if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "First argument to setTimeout/setInterval must be a function");
      }

      int64_t delayMs = 0;
      if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
        double d = 0;
        if (JS_ToFloat64(ctx, &d, argv[1]) < 0) {
          return JS_EXCEPTION;
        }
        if (std::isfinite(d) && d > 0.0) {
          if (d > static_cast<double>(INT32_MAX)) {
            delayMs = INT32_MAX;
          } else {
            delayMs = static_cast<int64_t>(d);
          }
        }
      }

      jsg::Function<void()> callback;
      if (argc <= 2) {
        callback = jsg::Function<void()>(jsg::Value(ctx, argv[0], false));
      } else {
        auto fnVal = jsg::Value(ctx, argv[0], false);
        auto extraArgs = kj::heapArrayBuilder<jsg::Value>(static_cast<size_t>(argc - 2));
        for (int i = 2; i < argc; ++i) {
          extraArgs.add(jsg::Value(ctx, argv[i], false));
        }
        auto bound = cbJs.makeNativeCallback(
            [fn = kj::mv(fnVal), args = extraArgs.finish()](
                jsg::Lock& callJs, int, JSValueConst*) -> JSValue {
              JSContext* c = callJs.getContext();
              auto rawArgs = kj::heapArrayBuilder<JSValue>(args.size());
              for (const auto& a: args) {
                rawArgs.add(a.raw());
              }
              auto rawArr = rawArgs.finish();
              JSValue res = JS_Call(c, fn.raw(), JS_UNDEFINED,
                  static_cast<int>(rawArr.size()), rawArr.begin());
              if (JS_IsException(res)) {
                return JS_EXCEPTION;
              }
              JS_FreeValue(c, res);
              return JS_UNDEFINED;
            });
        callback = jsg::Function<void()>(jsg::Value(ctx, bound.raw(), false));
      }

      auto id = IoContext::current().setTimeoutImpl(idGen, repeat, delayMs, kj::mv(callback));
      return JS_NewFloat64(ctx, id.toNumber());
    };
  };

  auto clearTimerFn = [](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
    if (argc < 1 || JS_IsUndefined(argv[0]) || JS_IsNull(argv[0])) {
      return JS_UNDEFINED;
    }
    double d = 0;
    if (JS_ToFloat64(cbJs.getContext(), &d, argv[0]) < 0) {
      JS_GetException(cbJs.getContext());
      return JS_UNDEFINED;
    }
    if (std::isfinite(d) && d > 0.0 && d <= static_cast<double>((1ull << 53) - 1)) {
      KJ_IF_SOME(ioCtx, IoContext::tryCurrent()) {
        ioCtx.clearTimeoutImpl(TimeoutId::fromNumber(d));
      }
    }
    return JS_UNDEFINED;
  };

  auto queueMicrotaskFn = [](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
    JSContext* ctx = cbJs.getContext();
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
      return JS_ThrowTypeError(ctx, "queueMicrotask requires a function argument");
    }
    cbJs.enqueueMicrotask(jsg::JsValue(ctx, argv[0], false));
    return JS_UNDEFINED;
  };

  auto global = js.getGlobal();
  global.set(js, "setTimeout"_kj, js.makeNativeCallback(makeTimerInstaller(false)));
  global.set(js, "setInterval"_kj, js.makeNativeCallback(makeTimerInstaller(true)));
  global.set(js, "clearTimeout"_kj, js.makeNativeCallback(clearTimerFn));
  global.set(js, "clearInterval"_kj, js.makeNativeCallback(clearTimerFn));
  global.set(js, "queueMicrotask"_kj, js.makeNativeCallback(queueMicrotaskFn));
}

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
          auto ioCtx = kj::heap<IoContext>(flags, timer,
              IoContext::LockRunner([isolate = kj::atomicAddRef(worker->getIsolate())](
                  kj::Function<void(jsg::Lock&)> fn) {
                jsg::IsolateBase::ExecutionDeadlineScope deadline(
                    isolate->getJsgIsolate(), isolate->getCpuLimitMs());
                Worker::Lock lock(*isolate);
                auto& js = lock.getJsgLock();
                fn(js);
                js.drainMicrotasks();
              }));
          auto* ioCtxPtr = ioCtx.get();

          auto responseSent = kj::heap<bool>(false);
          auto* responseSentPtr = responseSent.get();

          auto sendError = [this, &response, responseSentPtr](kj::Exception&& e) -> kj::Promise<void> {
            if (*responseSentPtr) {
              // Response headers were already sent (e.g. mid-stream error during chunked streaming).
              return kj::READY_NOW;
            }
            *responseSentPtr = true;
            auto msg = kj::str("Worker exception: ", e.getDescription());
            kj::HttpHeaders errHeaders(headerTable);
            errHeaders.setPtr(kj::HttpHeaderId::CONTENT_TYPE, "text/plain; charset=utf-8");
            auto stream = response.send(500, "Internal Server Error", errHeaders, msg.size());
            auto bytes = msg.asBytes();
            auto p = stream->write(bytes);
            return p.attach(kj::mv(msg), kj::mv(stream));
          };

          kj::Promise<jsg::Ref<api::Response>> respPromise = nullptr;
          try {
            IoContext::Scope ioScope(*ioCtxPtr);
            jsg::IsolateBase::ExecutionDeadlineScope deadline(
                worker->getIsolate().getJsgIsolate(), worker->getIsolate().getCpuLimitMs());
            Worker::Lock lock(worker->getIsolate());
            jsg::Lock& js = lock.getJsgLock();

            // 1. Build real workerd::api::Headers & Request
            auto reqHeaders = js.alloc<api::Headers>(js, headers, api::Headers::Guard::NONE);
            kj::Maybe<api::Body::ExtractedBody> reqBody = kj::none;
            if (bodyBytes.size() > 0) {
              reqBody = api::Body::ExtractedBody{
                  api::Body::Storage(kj::mv(bodyBytes)), kj::none};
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

            // Drain any synchronous microtasks before bridging to KJ.
            js.drainMicrotasks();

            // 5. Bridge Response (sync or true async Promise<Response> via awaitJs)
            if (JS_IsPromise(rawResult)) {
              jsg::Promise<jsg::Ref<api::Response>> jsRespPromise(
                  jsg::Value(rawCtx, rawResult, true));
              respPromise = jsg::awaitJs<jsg::Ref<api::Response>>(js, kj::mv(jsRespPromise));
            } else {
              try {
                respPromise = jsg::fromQuickJs<jsg::Ref<api::Response>>(js, rawResult);
              } catch (jsg::JsExceptionThrown&) {
                JS_FreeValue(rawCtx, rawResult);
                throw jsg::quickJsExceptionToKj(rawCtx);
              }
              JS_FreeValue(rawCtx, rawResult);
            }
          } catch (kj::Exception& e) {
            return sendError(kj::mv(e)).attach(kj::mv(ioCtx));
          }

          // Worker::Lock and IoContext::Scope are released while waiting on async KJ events.
          return respPromise
              .then([this, ioCtxPtr, &response, responseSentPtr](
                        jsg::Ref<api::Response> resp) -> kj::Promise<void> {
                kj::Promise<void> sendPromise = nullptr;
                {
                  IoContext::Scope ioScope(*ioCtxPtr);
                  jsg::IsolateBase::ExecutionDeadlineScope deadline(
                      worker->getIsolate().getJsgIsolate(), worker->getIsolate().getCpuLimitMs());
                  Worker::Lock lock(worker->getIsolate());
                  auto& js = lock.getJsgLock();
                  js.drainMicrotasks();
                  *responseSentPtr = true;
                  sendPromise = resp->send(js, response, headerTable);
                }
                return sendPromise.then([ioCtxPtr]() { return ioCtxPtr->drainWaitUntil(); });
              })
              .catch_(kj::mv(sendError))
              .attach(kj::mv(ioCtx), kj::mv(responseSent));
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

Worker::Isolate::Isolate(
    size_t memoryLimitBytes, size_t maxStackBytes, uint64_t cpuLimitMs)
    : cpuLimitMs(cpuLimitMs) {
  auto flagsBuilder = flagsMessage.initRoot<CompatibilityFlags>();
  flagsBuilder.setHttpHeadersGetSetCookie(true);
  flagsBuilder.setJsgPropertyOnPrototypeTemplate(true);
  flagsBuilder.setCaptureThrowsAsRejections(true);
  flagsBuilder.setUrlSearchParamsDeleteHasValueArg(true);
  flagsBuilder.setSetEventTargetThis(true);
  flagsBuilder.setSpecCompliantDispatchExceptions(true);
  featureFlags = flagsBuilder.asReader();

  api = kj::heap<Api>(featureFlags);
  jsgIsolate = kj::heap<jsg::IsolateBase>(memoryLimitBytes, maxStackBytes);
  jsgIsolate->setEmbedderOwner(this);
  jsgIsolate->setKjVoidPromiseBridge([](jsg::Lock& js, kj::Promise<void> p) -> jsg::Promise<void> {
    return IoContext::current().awaitIo(js, kj::mv(p));
  });

  // Register core Web APIs on the isolate's global context.
  Lock lock(*this);
  auto& js = lock.getJsgLock();
  configureJsgIsolate(js, featureFlags);
  js.installConsole();
  js.installDomException();
  installTimerGlobals(js, timeoutIdGenerator);

  jsg::registerResourceType<api::Event>(js, "Event", featureFlags);
  jsg::registerResourceType<api::EventTarget>(js, "EventTarget");
  jsg::registerResourceType<api::AbortSignal>(js, "AbortSignal", featureFlags);
  jsg::registerResourceType<api::AbortController>(js, "AbortController", featureFlags);
  jsg::registerResourceTypeWithVisibility<api::AbortAlgorithmHandle>(
      js, "AbortAlgorithmHandle", /*exposeGlobal=*/false);
  jsg::registerResourceTypeWithVisibility<api::Scheduler>(js, "Scheduler", /*exposeGlobal=*/false);
  js.getGlobal().set(js, "scheduler"_kj,
      jsg::JsValue(js.getContext(), jsg::toQuickJs(js, js.alloc<api::Scheduler>()), true));
  jsg::registerResourceType<api::Headers>(js, "Headers", featureFlags);
  jsg::registerResourceType<api::TextEncoder>(js, "TextEncoder", featureFlags);
  jsg::registerResourceType<api::TextDecoder>(js, "TextDecoder", featureFlags);
  jsg::registerResourceType<api::Blob>(js, "Blob", featureFlags);
  jsg::registerResourceType<api::File>(js, "File", featureFlags);
  jsg::registerResourceType<api::url::URL>(js, "URL");
  jsg::registerResourceType<api::url::URLSearchParams>(js, "URLSearchParams", featureFlags);
  jsg::registerResourceType<api::Body>(js, "Body", featureFlags);
  jsg::registerResourceType<api::Request>(js, "Request", featureFlags);
  jsg::registerResourceType<api::Response>(js, "Response", featureFlags);
  esp32::installFetchGlobal(js);
  jsg::registerResourceTypeWithVisibility<ExecutionContext>(
      js, "ExecutionContext", /*exposeGlobal=*/false);

  // Install real upstream src/per_isolate/webstreams/ globals.
  // On PSRAM/host builds (>= 1 MB JS limit), load eagerly before any user code runs;
  // on constrained builds, install lazy globals so non-streaming Workers pay 0 RAM.
  bool eagerStreams = (memoryLimitBytes >= 1024 * 1024);
  streamsState = esp32::installPerIsolateWebStreams(js, eagerStreams);
}

Worker::Isolate::~Isolate() noexcept(false) = default;

// -----------------------------------------------------------------------------
// Worker::Script
// -----------------------------------------------------------------------------

Worker::Script::Script(
    kj::Own<const Isolate> isolate, kj::StringPtr esModuleCode, kj::StringPtr moduleName)
    : isolate(kj::mv(isolate)) {
  jsg::IsolateBase::ExecutionDeadlineScope deadline(
      this->isolate->getJsgIsolate(), this->isolate->getCpuLimitMs());
  Lock lock(*this->isolate);
  auto& js = lock.getJsgLock();
  auto ns = js.evalModule(esModuleCode, moduleName);
  auto defExport = ns.get(js, "default"_kj);
  KJ_REQUIRE(defExport.isObject(),
      "Worker ES module must export a default object (e.g. export default { async fetch(req) {} })");
  jsg::JsObject defObj(defExport.rawCtx(), defExport.raw(), false);
  auto fetchVal = defObj.get(js, "fetch"_kj);
  KJ_REQUIRE(fetchVal.isFunction(),
      "Worker default export must define a fetch(request, env, ctx) method");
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
