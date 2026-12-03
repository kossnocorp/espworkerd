// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Slim Fetch API (Body, Request, Response) for WORKERD_ESP32 builds.
// Uses real upstream workerd::api::Headers and kj::HttpService::Response.

#include <workerd/api/basics.h>
#include <workerd/api/blob.h>
#include <workerd/api/headers.h>
#include <workerd/api/url-standard.h>
#include <workerd/esp32/esp-streams.h>
#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/jsg/jsg.h>

#include <kj/async-io.h>
#include <kj/compat/http.h>

namespace workerd::api {

class Body: public jsg::Object {
 public:
  using Initializer = kj::OneOf<
      esp32::ReadableStreamHandle,
      jsg::Ref<Blob>,
      kj::Array<kj::byte>,
      kj::String>;

  using Storage = kj::OneOf<kj::Array<kj::byte>, esp32::ReadableStreamHandle>;

  struct ExtractedBody {
    Storage data;
    kj::Maybe<kj::String> contentType;
  };

  static ExtractedBody extractBody(jsg::Lock& js, Initializer init);

  Body(kj::Maybe<ExtractedBody> body, Headers& headers);

  bool getBodyUsed(jsg::Lock& js) const;
  kj::Maybe<jsg::JsValue> getBody(jsg::Lock& js);

  kj::Maybe<kj::ArrayPtr<const kj::byte>> tryGetBodyBytes() const {
    KJ_IF_SOME(s, bodyStorage) {
      KJ_IF_SOME(b, s.tryGet<kj::Array<kj::byte>>()) {
        return b.asPtr();
      }
    }
    return kj::none;
  }

  // Consumes and transfers the body storage (buffered bytes or ReadableStream) for outbound fetch().
  kj::Maybe<Storage> takeStorageForFetch(jsg::Lock& js);

  jsg::Promise<kj::String> text(jsg::Lock& js);
  jsg::Promise<jsg::JsValue> json(jsg::Lock& js);
  jsg::Promise<jsg::JsValue> arrayBuffer(jsg::Lock& js);
  jsg::Promise<jsg::JsValue> bytes(jsg::Lock& js);
  jsg::Promise<jsg::Ref<Blob>> blob(jsg::Lock& js);

  JSG_RESOURCE_TYPE(Body, CompatibilityFlags::Reader flags) {
    JSG_READONLY_PROTOTYPE_PROPERTY(body, getBody);
    JSG_READONLY_PROTOTYPE_PROPERTY(bodyUsed, getBodyUsed);
    JSG_METHOD(text);
    JSG_METHOD(json);
    JSG_METHOD(arrayBuffer);
    JSG_METHOD(bytes);
    JSG_METHOD(blob);
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    KJ_IF_SOME(s, bodyStorage) {
      KJ_IF_SOME(stream, s.tryGet<esp32::ReadableStreamHandle>()) {
        stream.visitForGc(visitor);
      }
    }
  }

 protected:
  kj::Maybe<ExtractedBody> cloneBody(jsg::Lock& js);
  kj::Array<kj::byte> consumeBufferedBody(jsg::Lock& js);
  kj::Maybe<esp32::ReadableStreamHandle> tryTakeStream(jsg::Lock& js);

  kj::Maybe<Storage> bodyStorage;
  kj::String bodyContentType;
  bool bodyUsed = false;
};

struct RequestInitializerDict {
  jsg::Optional<kj::String> method;
  jsg::Optional<Headers::Initializer> headers;
  jsg::Optional<kj::Maybe<Body::Initializer>> body;
  jsg::Optional<kj::Maybe<jsg::Ref<AbortSignal>>> signal;
  jsg::Optional<kj::String> redirect;

  JSG_STRUCT(method, headers, body, signal, redirect);
};

class Request final: public Body {
 public:
  enum class Redirect { FOLLOW, MANUAL, ERROR };

  Request(jsg::Lock& js,
      kj::HttpMethod method,
      kj::StringPtr url,
      jsg::Ref<Headers> headers,
      kj::Maybe<Body::ExtractedBody> body,
      kj::Maybe<jsg::Ref<AbortSignal>> signal = kj::none,
      Redirect redirect = Redirect::FOLLOW);

  using InitializerDict = RequestInitializerDict;
  using Info = kj::OneOf<jsg::Ref<Request>, jsg::Ref<url::URL>, kj::String>;
  using Initializer = kj::OneOf<InitializerDict, jsg::Ref<Request>>;

  static jsg::Ref<Request> constructor(
      jsg::Lock& js, Info input, jsg::Optional<Initializer> init);

  jsg::Ref<Request> clone(jsg::Lock& js);

  kj::HttpMethod getMethodEnum() const {
    return method;
  }
  Redirect getRedirectEnum() const {
    return redirect;
  }
  kj::ArrayPtr<const char> getMethod();
  kj::StringPtr getUrl();
  kj::StringPtr getRedirect() const;
  jsg::Ref<Headers> getHeaders(jsg::Lock& js);
  jsg::Ref<AbortSignal> getSignal(jsg::Lock& js);

  void shallowCopyHeadersTo(kj::HttpHeaders& out);

  JSG_RESOURCE_TYPE(Request, CompatibilityFlags::Reader flags) {
    JSG_INHERIT(Body);
    JSG_METHOD(clone);
    JSG_READONLY_PROTOTYPE_PROPERTY(method, getMethod);
    JSG_READONLY_PROTOTYPE_PROPERTY(url, getUrl);
    JSG_READONLY_PROTOTYPE_PROPERTY(redirect, getRedirect);
    JSG_READONLY_PROTOTYPE_PROPERTY(headers, getHeaders);
    JSG_READONLY_PROTOTYPE_PROPERTY(signal, getSignal);
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    Body::visitForGc(visitor);
    visitor.visit(headers, signal);
  }

 private:
  kj::HttpMethod method;
  kj::String url;
  jsg::Ref<Headers> headers;
  jsg::Ref<AbortSignal> signal;
  Redirect redirect;
};

class Response final: public Body {
 public:
  Response(jsg::Lock& js,
      int statusCode,
      kj::Maybe<kj::String> statusText,
      jsg::Ref<Headers> headers,
      kj::Maybe<Body::ExtractedBody> body,
      kj::String url = kj::str(""),
      bool redirected = false);

  struct InitializerDict {
    jsg::Optional<int> status;
    jsg::Optional<kj::String> statusText;
    jsg::Optional<Headers::Initializer> headers;

    JSG_STRUCT(status, statusText, headers);
  };

  using Initializer = kj::OneOf<InitializerDict, jsg::Ref<Response>>;

  static jsg::Ref<Response> constructor(jsg::Lock& js,
      jsg::Optional<kj::Maybe<Body::Initializer>> bodyInit,
      jsg::Optional<Initializer> maybeInit);

  static jsg::Ref<Response> redirect(jsg::Lock& js, kj::String url, jsg::Optional<int> status);
  static jsg::Ref<Response> error(jsg::Lock& js);
  static jsg::Ref<Response> json_(
      jsg::Lock& js, jsg::JsValue any, jsg::Optional<Initializer> maybeInit);

  jsg::Ref<Response> clone(jsg::Lock& js);

  // Writes this Response to a kj::HttpService::Response (used by WorkerEntrypoint).
  kj::Promise<void> send(jsg::Lock& js,
      kj::HttpService::Response& outer,
      const kj::HttpHeaderTable& headerTable);

  int getStatus() const {
    return statusCode;
  }
  kj::StringPtr getStatusText() const;
  kj::StringPtr getReasonPhrase() const;
  jsg::Ref<Headers> getHeaders(jsg::Lock& js);
  bool getOk() const {
    return statusCode >= 200 && statusCode <= 299;
  }
  bool getRedirected() const {
    return redirected;
  }
  kj::StringPtr getUrl() const {
    return url;
  }
  kj::StringPtr getType() const {
    return statusCode == 0 ? "error"_kj : "default"_kj;
  }

  JSG_RESOURCE_TYPE(Response, CompatibilityFlags::Reader flags) {
    JSG_INHERIT(Body);
    JSG_STATIC_METHOD(error);
    JSG_STATIC_METHOD(redirect);
    JSG_STATIC_METHOD_NAMED(json, json_);
    JSG_METHOD(clone);
    JSG_READONLY_PROTOTYPE_PROPERTY(status, getStatus);
    JSG_READONLY_PROTOTYPE_PROPERTY(statusText, getStatusText);
    JSG_READONLY_PROTOTYPE_PROPERTY(headers, getHeaders);
    JSG_READONLY_PROTOTYPE_PROPERTY(ok, getOk);
    JSG_READONLY_PROTOTYPE_PROPERTY(redirected, getRedirected);
    JSG_READONLY_PROTOTYPE_PROPERTY(url, getUrl);
    JSG_READONLY_PROTOTYPE_PROPERTY(type, getType);
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    Body::visitForGc(visitor);
    visitor.visit(headers);
  }

 private:
  int statusCode;
  kj::Maybe<kj::String> statusText;
  jsg::Ref<Headers> headers;
  kj::String url;
  bool redirected = false;
};

}  // namespace workerd::api
