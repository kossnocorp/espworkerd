// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/jsg/jsg.h>
#include <workerd/jsg/setup.h>

#include <kj/debug.h>

#include <cstdio>

namespace jsg = workerd::jsg;

struct TestResponseInit {
  jsg::Optional<int> status;
  jsg::Optional<jsg::Dict<kj::String>> headers;

  JSG_STRUCT(status, headers);
};

class TestResponse final: public jsg::Object {
 public:
  TestResponse(kj::String body, int status): body(kj::mv(body)), status(status) {}

  static jsg::Ref<TestResponse> constructor(
      jsg::Lock& js, jsg::Optional<kj::String> body, jsg::Optional<TestResponseInit> init) {
    int st = 200;
    KJ_IF_SOME(i, init) {
      st = i.status.orDefault(200);
      JSG_REQUIRE(st >= 200 && st <= 599, RangeError, "Invalid HTTP status code");
    }
    return js.alloc<TestResponse>(kj::mv(body).orDefault(kj::str("")), st);
  }

  int getStatus() const {
    return status;
  }

  kj::StringPtr getBodyText() const {
    return body;
  }

  jsg::Promise<kj::String> text(jsg::Lock& js) {
    return js.resolvedPromise(kj::str(body));
  }

  static jsg::Ref<TestResponse> json(jsg::Lock& js, kj::String payload) {
    return js.alloc<TestResponse>(kj::mv(payload), 200);
  }

  JSG_RESOURCE_TYPE(TestResponse) {
    JSG_READONLY_PROTOTYPE_PROPERTY(status, getStatus);
    JSG_METHOD(text);
    JSG_STATIC_METHOD(json);
  }

 private:
  kj::String body;
  int status;
};

int main() {
  std::printf("=== workerd-esp32 Host Checkpoint 1 (JSG on QuickJS-NG) ===\n");

  jsg::IsolateBase isolate(512 * 1024, 64 * 1024);
  jsg::Lock js(isolate, isolate.getDefaultContext());
  js.installConsole();
  jsg::registerResourceType<TestResponse>(js, "Response");

  // 1. Test JSG_RESOURCE_TYPE constructor, JSG_STRUCT, JSG_REQUIRE error tunneling
  auto r1 = js.evalScript(R"JS(
    let threwRangeError = false;
    try {
      new Response("bad", { status: 999 });
    } catch (e) {
      threwRangeError = (e instanceof RangeError);
    }
    threwRangeError;
  )JS", "<test-error>");
  KJ_ASSERT(jsg::fromQuickJs<bool>(js, r1.raw()) == true);
  std::printf("JSG_REQUIRE -> JS RangeError OK!\n");

  // 2. Test ES Module Worker calling async fetch() returning real JSG_RESOURCE_TYPE
  auto modNs = js.evalModule(R"JS(
    export default {
      async fetch(req) {
        console.log("Worker handling request:", req);
        return new Response("Hello, cruel world!", { status: 200 });
      }
    };
  )JS", "worker.js");

  auto defExport = modNs.get(js, "default");
  KJ_ASSERT(defExport.isObject());
  jsg::JsObject defObj(js.getContext(), defExport.raw(), false);
  auto fetchVal = defObj.get(js, "fetch");
  KJ_ASSERT(fetchVal.isFunction());

  auto fetchFn = jsg::fromQuickJs<jsg::Function<jsg::Promise<jsg::Ref<TestResponse>>(kj::String)>>(
      js, fetchVal.raw());
  auto respPromise = fetchFn(js, kj::str("GET /"));
  auto resp = respPromise.awaitSync(js);

  KJ_ASSERT(resp->getStatus() == 200);
  KJ_ASSERT(resp->getBodyText() == "Hello, cruel world!"_kj);
  std::printf("Worker returned: HTTP %d '%s'\n", resp->getStatus(), resp->getBodyText().cStr());

  // 3. Test Promise-returning method on JSG resource
  auto textPromise = resp->text(js);
  auto textVal = textPromise.awaitSync(js);
  KJ_ASSERT(textVal == "Hello, cruel world!"_kj);
  std::printf("Response.text() Promise OK!\n");

  std::printf("=== Host Checkpoint 1 PASSED ===\n");
  return 0;
}
