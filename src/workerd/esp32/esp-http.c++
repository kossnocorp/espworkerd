// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-http.h>
#include <workerd/esp32/esp-io-context.h>
#include <workerd/util/strings.h>

#include <cstring>

namespace workerd::api {

namespace {

kj::StringPtr defaultReasonPhrase(int status) {
  switch (status) {
    case 200: return "OK"_kj;
    case 201: return "Created"_kj;
    case 202: return "Accepted"_kj;
    case 204: return "No Content"_kj;
    case 206: return "Partial Content"_kj;
    case 301: return "Moved Permanently"_kj;
    case 302: return "Found"_kj;
    case 303: return "See Other"_kj;
    case 304: return "Not Modified"_kj;
    case 307: return "Temporary Redirect"_kj;
    case 308: return "Permanent Redirect"_kj;
    case 400: return "Bad Request"_kj;
    case 401: return "Unauthorized"_kj;
    case 403: return "Forbidden"_kj;
    case 404: return "Not Found"_kj;
    case 405: return "Method Not Allowed"_kj;
    case 408: return "Request Timeout"_kj;
    case 409: return "Conflict"_kj;
    case 413: return "Payload Too Large"_kj;
    case 415: return "Unsupported Media Type"_kj;
    case 429: return "Too Many Requests"_kj;
    case 500: return "Internal Server Error"_kj;
    case 501: return "Not Implemented"_kj;
    case 502: return "Bad Gateway"_kj;
    case 503: return "Service Unavailable"_kj;
    case 504: return "Gateway Timeout"_kj;
    default: return "OK"_kj;
  }
}

bool isNullBodyStatus(int status) {
  return status == 101 || status == 204 || status == 205 || status == 304;
}

kj::HttpMethod parseMethodOrThrow(kj::StringPtr methodStr) {
  auto upper = toUpper(methodStr);
  KJ_IF_SOME(parsed, kj::tryParseHttpMethod(upper)) {
    return parsed;
  }
  JSG_FAIL_REQUIRE(TypeError, "Invalid HTTP method: ", methodStr);
}

}  // namespace

// -----------------------------------------------------------------------------
// Body
// -----------------------------------------------------------------------------

namespace {

// Chains `onFulfilled` onto a JS Promise via Promise.prototype.then.
JSValue chainPromiseThen(jsg::Lock& js, jsg::JsValue promiseVal, jsg::JsValue onFulfilled) {
  JSContext* ctx = js.getContext();
  JSValue thenMethod = JS_GetPropertyStr(ctx, promiseVal.raw(), "then");
  if (JS_IsException(thenMethod)) {
    throw jsg::JsExceptionThrown();
  }
  JSValue arg = onFulfilled.raw();
  JSValue next = JS_Call(ctx, thenMethod, promiseVal.raw(), 1, &arg);
  JS_FreeValue(ctx, thenMethod);
  if (JS_IsException(next)) {
    throw jsg::JsExceptionThrown();
  }
  return next;
}

}  // namespace

Body::ExtractedBody Body::extractBody(jsg::Lock& js, Initializer init) {
  KJ_SWITCH_ONEOF(init) {
    KJ_CASE_ONEOF(stream, esp32::ReadableStreamHandle) {
      return ExtractedBody{Storage(kj::mv(stream)), kj::none};
    }
    KJ_CASE_ONEOF(blob, jsg::Ref<Blob>) {
      auto data = blob->getData(js);
      auto bytes = kj::heapArray<kj::byte>(data.size());
      if (data.size() > 0) {
        std::memcpy(bytes.begin(), data.begin(), data.size());
      }
      kj::Maybe<kj::String> ct = kj::none;
      if (blob->getType().size() > 0) {
        ct = kj::str(blob->getType());
      }
      return ExtractedBody{Storage(kj::mv(bytes)), kj::mv(ct)};
    }
    KJ_CASE_ONEOF(arr, kj::Array<kj::byte>) {
      return ExtractedBody{Storage(kj::mv(arr)), kj::none};
    }
    KJ_CASE_ONEOF(str, kj::String) {
      auto bytes = kj::heapArray<kj::byte>(str.size());
      if (str.size() > 0) {
        std::memcpy(bytes.begin(), str.begin(), str.size());
      }
      return ExtractedBody{Storage(kj::mv(bytes)), kj::str("text/plain;charset=UTF-8")};
    }
  }
  KJ_UNREACHABLE;
}

Body::Body(kj::Maybe<ExtractedBody> body, Headers& headers) {
  KJ_IF_SOME(b, body) {
    KJ_IF_SOME(ct, b.contentType) {
      if (!headers.hasCommon(capnp::CommonHeaderName::CONTENT_TYPE)) {
        headers.setCommon(capnp::CommonHeaderName::CONTENT_TYPE, kj::mv(ct));
      }
    }
    bodyStorage = kj::mv(b.data);
  }
  KJ_IF_SOME(ct, headers.getCommon(jsg::Lock::from(nullptr), capnp::CommonHeaderName::CONTENT_TYPE)) {
    bodyContentType = kj::mv(ct);
  }
}

bool Body::getBodyUsed(jsg::Lock& js) const {
  if (bodyUsed) return true;
  KJ_IF_SOME(s, bodyStorage) {
    KJ_IF_SOME(stream, s.tryGet<esp32::ReadableStreamHandle>()) {
      return esp32::isReadableStreamDisturbed(js, stream);
    }
  }
  return false;
}

kj::Maybe<jsg::JsValue> Body::getBody(jsg::Lock& js) {
  KJ_IF_SOME(s, bodyStorage) {
    KJ_SWITCH_ONEOF(s) {
      KJ_CASE_ONEOF(stream, esp32::ReadableStreamHandle) {
        return stream.getHandle(js);
      }
      KJ_CASE_ONEOF(bytes, kj::Array<kj::byte>) {
        // Lazily wrap buffered bytes into a real byte-capable ReadableStream.
        auto rsVal = esp32::createBytesReadableStream(js, bytes.asPtr());
        esp32::ReadableStreamHandle handle(jsg::Value(js.getContext(), rsVal.raw(), false));
        bodyStorage = Storage(kj::mv(handle));
        return kj::mv(rsVal);
      }
    }
  }
  return kj::none;
}

kj::Maybe<Body::ExtractedBody> Body::cloneBody(jsg::Lock& js) {
  KJ_IF_SOME(s, bodyStorage) {
    KJ_SWITCH_ONEOF(s) {
      KJ_CASE_ONEOF(bytes, kj::Array<kj::byte>) {
        auto copy = kj::heapArray<kj::byte>(bytes.size());
        if (bytes.size() > 0) {
          std::memcpy(copy.begin(), bytes.begin(), bytes.size());
        }
        return ExtractedBody{Storage(kj::mv(copy)), kj::none};
      }
      KJ_CASE_ONEOF(stream, esp32::ReadableStreamHandle) {
        JSG_REQUIRE(!esp32::isReadableStreamDisturbed(js, stream) &&
                        !esp32::isReadableStreamLocked(js, stream),
            TypeError, "Cannot clone a Request/Response whose body stream is locked or disturbed.");
        auto teed = esp32::teeReadableStream(js, stream);
        bodyStorage = Storage(kj::mv(teed.branch1));
        return ExtractedBody{Storage(kj::mv(teed.branch2)), kj::none};
      }
    }
  }
  return kj::none;
}

kj::Maybe<Body::Storage> Body::takeStorageForFetch(jsg::Lock& js) {
  KJ_IF_SOME(s, bodyStorage) {
    if (s.is<esp32::ReadableStreamHandle>()) {
      auto& stream = s.get<esp32::ReadableStreamHandle>();
      JSG_REQUIRE(!bodyUsed && !esp32::isReadableStreamDisturbed(js, stream) &&
                      !esp32::isReadableStreamLocked(js, stream),
          TypeError, "Cannot fetch a Request whose body has already been used or locked.");
    } else {
      JSG_REQUIRE(!bodyUsed, TypeError, "Cannot fetch a Request whose body has already been used.");
    }
    bodyUsed = true;
    auto out = kj::mv(s);
    bodyStorage = kj::none;
    return out;
  }
  return kj::none;
}

kj::Maybe<esp32::ReadableStreamHandle> Body::tryTakeStream(jsg::Lock& js) {
  KJ_IF_SOME(s, bodyStorage) {
    KJ_IF_SOME(stream, s.tryGet<esp32::ReadableStreamHandle>()) {
      JSG_REQUIRE(!bodyUsed && !esp32::isReadableStreamDisturbed(js, stream) &&
                      !esp32::isReadableStreamLocked(js, stream),
          TypeError, "Can't read from request/response body more than once.");
      bodyUsed = true;
      auto out = kj::mv(stream);
      bodyStorage = kj::none;
      return out;
    }
  }
  return kj::none;
}

kj::Array<kj::byte> Body::consumeBufferedBody(jsg::Lock& js) {
  JSG_REQUIRE(!bodyUsed, TypeError, "Can't read from request/response body more than once.");
  bodyUsed = true;
  KJ_IF_SOME(s, bodyStorage) {
    KJ_IF_SOME(b, s.tryGet<kj::Array<kj::byte>>()) {
      auto out = kj::mv(b);
      bodyStorage = kj::none;
      return out;
    }
  }
  return kj::heapArray<kj::byte>(0);
}

jsg::Promise<kj::String> Body::text(jsg::Lock& js) {
  KJ_IF_SOME(stream, tryTakeStream(js)) {
    auto abPromise = esp32::consumeReadableStreamToArrayBuffer(js, stream);
    auto mapper = js.makeNativeCallback([](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
      JSContext* ctx = cbJs.getContext();
      if (argc < 1 || !JS_IsArrayBuffer(argv[0])) {
        return JS_NewString(ctx, "");
      }
      size_t len = 0;
      uint8_t* ptr = JS_GetArrayBuffer(ctx, &len, argv[0]);
      return JS_NewStringLen(ctx, ptr ? reinterpret_cast<const char*>(ptr) : "", len);
    });
    JSValue next = chainPromiseThen(js, kj::mv(abPromise), kj::mv(mapper));
    return jsg::Promise<kj::String>(jsg::Value(js.getContext(), next, true));
  }
  auto data = consumeBufferedBody(js);
  auto str = kj::heapString(reinterpret_cast<const char*>(data.begin()), data.size());
  return js.resolvedPromise<kj::String>(kj::mv(str));
}

jsg::Promise<jsg::JsValue> Body::json(jsg::Lock& js) {
  KJ_IF_SOME(stream, tryTakeStream(js)) {
    auto abPromise = esp32::consumeReadableStreamToArrayBuffer(js, stream);
    auto mapper = js.makeNativeCallback([](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
      JSContext* ctx = cbJs.getContext();
      size_t len = 0;
      uint8_t* ptr = (argc >= 1 && JS_IsArrayBuffer(argv[0]))
          ? JS_GetArrayBuffer(ctx, &len, argv[0])
          : nullptr;
      auto jsonStr = kj::heapString(ptr ? reinterpret_cast<const char*>(ptr) : "", len);
      return JS_ParseJSON(ctx, jsonStr.cStr(), jsonStr.size(), "<json>");
    });
    JSValue next = chainPromiseThen(js, kj::mv(abPromise), kj::mv(mapper));
    return jsg::Promise<jsg::JsValue>(jsg::Value(js.getContext(), next, true));
  }
  auto data = consumeBufferedBody(js);
  auto jsonStr = kj::heapString(reinterpret_cast<const char*>(data.begin()), data.size());
  auto val = js.jsonParse(jsonStr);
  return js.resolvedPromise<jsg::JsValue>(kj::mv(val));
}

jsg::Promise<jsg::JsValue> Body::arrayBuffer(jsg::Lock& js) {
  KJ_IF_SOME(stream, tryTakeStream(js)) {
    auto abPromise = esp32::consumeReadableStreamToArrayBuffer(js, stream);
    return jsg::Promise<jsg::JsValue>(jsg::Value(js.getContext(), abPromise.raw(), false));
  }
  auto data = consumeBufferedBody(js);
  return js.resolvedPromise<jsg::JsValue>(js.arrayBuffer(data.asPtr()));
}

jsg::Promise<jsg::JsValue> Body::bytes(jsg::Lock& js) {
  KJ_IF_SOME(stream, tryTakeStream(js)) {
    auto abPromise = esp32::consumeReadableStreamToArrayBuffer(js, stream);
    auto mapper = js.makeNativeCallback([](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
      JSContext* ctx = cbJs.getContext();
      size_t len = 0;
      uint8_t* ptr = (argc >= 1 && JS_IsArrayBuffer(argv[0]))
          ? JS_GetArrayBuffer(ctx, &len, argv[0])
          : nullptr;
      return JS_NewUint8ArrayCopy(ctx, ptr, len);
    });
    JSValue next = chainPromiseThen(js, kj::mv(abPromise), kj::mv(mapper));
    return jsg::Promise<jsg::JsValue>(jsg::Value(js.getContext(), next, true));
  }
  auto data = consumeBufferedBody(js);
  return js.resolvedPromise<jsg::JsValue>(js.uint8Array(data.asPtr()));
}

jsg::Promise<jsg::Ref<Blob>> Body::blob(jsg::Lock& js) {
  KJ_IF_SOME(stream, tryTakeStream(js)) {
    auto abPromise = esp32::consumeReadableStreamToArrayBuffer(js, stream);
    auto ctCopy = kj::str(bodyContentType);
    auto mapper = js.makeNativeCallback(
        [ct = kj::mv(ctCopy)](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
          JSContext* ctx = cbJs.getContext();
          if (argc < 1 || !JS_IsArrayBuffer(argv[0])) {
            return jsg::toQuickJs(cbJs, cbJs.alloc<Blob>(kj::str(ct)));
          }
          size_t len = 0;
          JS_GetArrayBuffer(ctx, &len, argv[0]);
          if (len == 0) {
            return jsg::toQuickJs(cbJs, cbJs.alloc<Blob>(kj::str(ct)));
          }
          jsg::JsArrayBuffer ab(ctx, argv[0], false);
          return jsg::toQuickJs(
              cbJs, cbJs.alloc<Blob>(cbJs, jsg::JsBufferSource(ab), kj::str(ct)));
        });
    JSValue next = chainPromiseThen(js, kj::mv(abPromise), kj::mv(mapper));
    return jsg::Promise<jsg::Ref<Blob>>(jsg::Value(js.getContext(), next, true));
  }
  auto data = consumeBufferedBody(js);
  auto type = kj::str(bodyContentType);
  if (data.size() == 0) {
    return js.resolvedPromise<jsg::Ref<Blob>>(js.alloc<Blob>(kj::mv(type)));
  }
  auto ab = jsg::JsArrayBuffer::create(js, data.asPtr());
  return js.resolvedPromise<jsg::Ref<Blob>>(
      js.alloc<Blob>(js, jsg::JsBufferSource(ab), kj::mv(type)));
}

// -----------------------------------------------------------------------------
// Request
// -----------------------------------------------------------------------------

namespace {

Request::Redirect parseRedirectOrThrow(kj::StringPtr s) {
  if (s == "follow"_kj) return Request::Redirect::FOLLOW;
  if (s == "manual"_kj) return Request::Redirect::MANUAL;
  if (s == "error"_kj) return Request::Redirect::ERROR;
  JSG_FAIL_REQUIRE(TypeError, "Invalid redirect mode: ", s);
}

}  // namespace

Request::Request(jsg::Lock& js,
    kj::HttpMethod method,
    kj::StringPtr url,
    jsg::Ref<Headers> headers,
    kj::Maybe<Body::ExtractedBody> body,
    kj::Maybe<jsg::Ref<AbortSignal>> signal,
    Redirect redirect)
    : Body(kj::mv(body), *headers),
      method(method),
      url(kj::str(url)),
      headers(kj::mv(headers)),
      signal([&]() -> jsg::Ref<AbortSignal> {
        KJ_IF_SOME(s, signal) {
          return kj::mv(s);
        }
        return js.alloc<AbortSignal>();
      }()),
      redirect(redirect) {}

jsg::Ref<Request> Request::constructor(
    jsg::Lock& js, Info input, jsg::Optional<Initializer> init) {
  kj::HttpMethod method = kj::HttpMethod::GET;
  kj::String url;
  jsg::Ref<Headers> headers = js.alloc<Headers>();
  kj::Maybe<Body::ExtractedBody> body = kj::none;
  kj::Maybe<jsg::Ref<AbortSignal>> inputSignal = kj::none;
  Redirect redirect = Redirect::FOLLOW;

  KJ_SWITCH_ONEOF(input) {
    KJ_CASE_ONEOF(str, kj::String) {
      url = kj::mv(str);
    }
    KJ_CASE_ONEOF(urlObj, jsg::Ref<url::URL>) {
      url = kj::str(urlObj->getHref());
    }
    KJ_CASE_ONEOF(req, jsg::Ref<Request>) {
      method = req->method;
      url = kj::str(req->url);
      headers = req->headers->clone(js);
      body = req->cloneBody(js);
      inputSignal = req->signal.addRef();
      redirect = req->redirect;
    }
  }

  KJ_IF_SOME(i, init) {
    KJ_SWITCH_ONEOF(i) {
      KJ_CASE_ONEOF(dict, InitializerDict) {
        KJ_IF_SOME(m, dict.method) {
          method = parseMethodOrThrow(m);
        }
        KJ_IF_SOME(h, dict.headers) {
          headers = Headers::constructor(js, kj::mv(h));
        }
        KJ_IF_SOME(bOpt, dict.body) {
          KJ_IF_SOME(b, bOpt) {
            JSG_REQUIRE(method != kj::HttpMethod::GET && method != kj::HttpMethod::HEAD,
                TypeError, "Request with GET/HEAD method cannot have body.");
            body = Body::extractBody(js, kj::mv(b));
          } else {
            body = kj::none;
          }
        }
        KJ_IF_SOME(sOpt, dict.signal) {
          KJ_IF_SOME(s, sOpt) {
            inputSignal = kj::mv(s);
          } else {
            inputSignal = kj::none;
          }
        }
        KJ_IF_SOME(r, dict.redirect) {
          redirect = parseRedirectOrThrow(r);
        }
      }
      KJ_CASE_ONEOF(req, jsg::Ref<Request>) {
        method = req->method;
        headers = req->headers->clone(js);
        body = req->cloneBody(js);
        inputSignal = req->signal.addRef();
        redirect = req->redirect;
      }
    }
  }

  kj::Maybe<jsg::Ref<AbortSignal>> dependentSignal = kj::none;
  KJ_IF_SOME(sig, inputSignal) {
    dependentSignal = AbortSignal::any(js, kj::arr(kj::mv(sig)));
  }

  return js.alloc<Request>(
      js, method, url, kj::mv(headers), kj::mv(body), kj::mv(dependentSignal), redirect);
}

jsg::Ref<Request> Request::clone(jsg::Lock& js) {
  JSG_REQUIRE(!getBodyUsed(js), TypeError, "Cannot clone a Request whose body has already been used.");
  return js.alloc<Request>(js, method, url, headers->clone(js), cloneBody(js),
      AbortSignal::any(js, kj::arr(signal.addRef())), redirect);
}

kj::ArrayPtr<const char> Request::getMethod() {
  return kj::toCharSequence(method);
}

kj::StringPtr Request::getUrl() {
  return url;
}

kj::StringPtr Request::getRedirect() const {
  switch (redirect) {
    case Redirect::FOLLOW: return "follow"_kj;
    case Redirect::MANUAL: return "manual"_kj;
    case Redirect::ERROR: return "error"_kj;
  }
  return "follow"_kj;
}

jsg::Ref<Headers> Request::getHeaders(jsg::Lock& js) {
  return headers.addRef();
}

jsg::Ref<AbortSignal> Request::getSignal(jsg::Lock&) {
  return signal.addRef();
}

void Request::shallowCopyHeadersTo(kj::HttpHeaders& out) {
  headers->shallowCopyTo(out);
}

// -----------------------------------------------------------------------------
// Response
// -----------------------------------------------------------------------------

Response::Response(jsg::Lock& js,
    int statusCode,
    kj::Maybe<kj::String> statusText,
    jsg::Ref<Headers> headers,
    kj::Maybe<Body::ExtractedBody> body,
    kj::String url,
    bool redirected)
    : Body(kj::mv(body), *headers),
      statusCode(statusCode),
      statusText(kj::mv(statusText)),
      headers(kj::mv(headers)),
      url(kj::mv(url)),
      redirected(redirected) {}

jsg::Ref<Response> Response::constructor(jsg::Lock& js,
    jsg::Optional<kj::Maybe<Body::Initializer>> bodyInit,
    jsg::Optional<Initializer> maybeInit) {
  int statusCode = 200;
  kj::Maybe<kj::String> statusText = kj::none;
  jsg::Ref<Headers> headers = js.alloc<Headers>();

  KJ_IF_SOME(init, maybeInit) {
    KJ_SWITCH_ONEOF(init) {
      KJ_CASE_ONEOF(dict, InitializerDict) {
        KJ_IF_SOME(s, dict.status) {
          JSG_REQUIRE(s >= 200 && s <= 599, RangeError,
              "Response status must be in the range 200..599.");
          statusCode = s;
        }
        KJ_IF_SOME(st, dict.statusText) {
          statusText = kj::mv(st);
        }
        KJ_IF_SOME(h, dict.headers) {
          headers = Headers::constructor(js, kj::mv(h));
        }
      }
      KJ_CASE_ONEOF(resp, jsg::Ref<Response>) {
        statusCode = resp->statusCode;
        KJ_IF_SOME(st, resp->statusText) {
          statusText = kj::str(st);
        }
        headers = resp->headers->clone(js);
      }
    }
  }

  kj::Maybe<Body::ExtractedBody> body = kj::none;
  KJ_IF_SOME(bOpt, bodyInit) {
    KJ_IF_SOME(b, bOpt) {
      JSG_REQUIRE(!isNullBodyStatus(statusCode), TypeError,
          "Response with null body status cannot have body.");
      body = Body::extractBody(js, kj::mv(b));
    }
  }

  return js.alloc<Response>(js, statusCode, kj::mv(statusText), kj::mv(headers), kj::mv(body));
}

jsg::Ref<Response> Response::redirect(
    jsg::Lock& js, kj::String url, jsg::Optional<int> status) {
  int code = status.orDefault(302);
  JSG_REQUIRE(code == 301 || code == 302 || code == 303 || code == 307 || code == 308,
      RangeError, "Invalid redirect status code.");
  auto headers = js.alloc<Headers>();
  headers->setCommon(capnp::CommonHeaderName::LOCATION, kj::mv(url));
  return js.alloc<Response>(js, code, kj::none, kj::mv(headers), kj::none);
}

jsg::Ref<Response> Response::error(jsg::Lock& js) {
  auto headers = js.alloc<Headers>(Headers::Guard::IMMUTABLE);
  return js.alloc<Response>(js, 0, kj::none, kj::mv(headers), kj::none);
}

jsg::Ref<Response> Response::json_(
    jsg::Lock& js, jsg::JsValue any, jsg::Optional<Initializer> maybeInit) {
  auto jsonStr = js.jsonStringify(any);
  auto resp = constructor(js,
      kj::Maybe<Body::Initializer>(Body::Initializer(kj::mv(jsonStr))),
      kj::mv(maybeInit));
  if (!resp->headers->hasCommon(capnp::CommonHeaderName::CONTENT_TYPE)) {
    resp->headers->setCommon(capnp::CommonHeaderName::CONTENT_TYPE, kj::str("application/json"));
  } else {
    // Response.json sets content-type to application/json if not explicitly supplied by init
    // (Body::Body set text/plain;charset=UTF-8 for string init; replace if user didn't pass one).
    auto cur = resp->headers->getCommon(js, capnp::CommonHeaderName::CONTENT_TYPE);
    KJ_IF_SOME(v, cur) {
      if (v == "text/plain;charset=UTF-8"_kj) {
        resp->headers->setCommon(
            capnp::CommonHeaderName::CONTENT_TYPE, kj::str("application/json"));
      }
    }
  }
  return resp;
}

jsg::Ref<Response> Response::clone(jsg::Lock& js) {
  JSG_REQUIRE(!getBodyUsed(js), TypeError, "Cannot clone a Response whose body has already been used.");
  kj::Maybe<kj::String> st;
  KJ_IF_SOME(s, statusText) {
    st = kj::str(s);
  }
  return js.alloc<Response>(js, statusCode, kj::mv(st), headers->clone(js), cloneBody(js),
      kj::str(url), redirected);
}

kj::StringPtr Response::getStatusText() const {
  KJ_IF_SOME(st, statusText) {
    return st;
  }
  return ""_kj;
}

kj::StringPtr Response::getReasonPhrase() const {
  KJ_IF_SOME(st, statusText) {
    if (st.size() > 0) return st;
  }
  return defaultReasonPhrase(statusCode);
}

jsg::Ref<Headers> Response::getHeaders(jsg::Lock& js) {
  return headers.addRef();
}

kj::Promise<void> Response::send(
    jsg::Lock& js, kj::HttpService::Response& outer, const kj::HttpHeaderTable& headerTable) {
  kj::HttpHeaders outHeaders(headerTable);
  headers->shallowCopyTo(outHeaders);

  if (isNullBodyStatus(statusCode) || bodyStorage == kj::none) {
    auto stream = outer.send(
        static_cast<uint>(statusCode), getReasonPhrase(), outHeaders, uint64_t{0});
    return kj::READY_NOW;
  }

  // Streaming body: send headers with unknown length (chunked transfer) and pump chunks live.
  KJ_IF_SOME(rs, tryTakeStream(js)) {
    auto outStream = outer.send(
        static_cast<uint>(statusCode), getReasonPhrase(), outHeaders, kj::none);
    return esp32::pumpReadableStreamToKj(
        js, kj::mv(rs), kj::mv(outStream), IoContext::current());
  }

  auto data = consumeBufferedBody(js);
  auto stream = outer.send(
      static_cast<uint>(statusCode), getReasonPhrase(), outHeaders, static_cast<uint64_t>(data.size()));
  auto bytesPtr = data.asPtr();
  auto writePromise = bytesPtr.size() > 0 ? stream->write(bytesPtr) : kj::Promise<void>(kj::READY_NOW);
  return writePromise.attach(kj::mv(data), kj::mv(stream));
}

}  // namespace workerd::api
