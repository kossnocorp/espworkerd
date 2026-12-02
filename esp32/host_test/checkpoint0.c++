// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-event-port.h>

#include <kj/async.h>
#include <kj/compat/http.h>
#include <kj/debug.h>
#include <kj/string.h>
#include <quickjs.h>

#include <cstdio>
#include <cstring>

int main() {
  std::printf("=== workerd-esp32 Host Checkpoint 0 ===\n");

  // 1. Test KJ EventLoop + EspEventPort + kj::Timer + kj::HttpHeaders
  workerd::esp32::EspEventPort eventPort;
  kj::EventLoop loop(eventPort);
  kj::WaitScope waitScope(loop);

  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  headers.set(kj::HttpHeaderId::CONTENT_TYPE, "text/plain"_kj);

  auto promise = eventPort.getTimer().afterDelay(20 * kj::MILLISECONDS).then([&]() {
    auto ct = headers.get(kj::HttpHeaderId::CONTENT_TYPE);
    KJ_ASSERT(ct == "text/plain"_kj);
    return kj::str("KJ EventLoop + Timer + HttpHeaders OK!");
  });
  auto kjMsg = promise.wait(waitScope);
  std::printf("%s\n", kjMsg.cStr());

  // 2. Test QuickJS-NG with ES module + async Promise
  JSRuntime* rt = JS_NewRuntime();
  KJ_ASSERT(rt != nullptr);
  JS_SetMemoryLimit(rt, 256 * 1024);
  JS_SetMaxStackSize(rt, 16 * 1024);

  JSContext* ctx = JS_NewContext(rt);
  KJ_ASSERT(ctx != nullptr);

  const char* modCode =
      "export default {\n"
      "  async fetch() {\n"
      "    return 'Hello, cruel world!';\n"
      "  }\n"
      "};\n";

  JSValue mod = JS_Eval(ctx, modCode, std::strlen(modCode), "worker.js",
      JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
  KJ_ASSERT(!JS_IsException(mod));
  JSValue evalRes = JS_EvalFunction(ctx, mod);
  KJ_ASSERT(!JS_IsException(evalRes));
  JS_FreeValue(ctx, evalRes);

  // Drain pending jobs (module evaluation promise)
  JSContext* pctx = nullptr;
  while (JS_ExecutePendingJob(rt, &pctx) > 0) {}

  std::printf("QuickJS-NG ES module compile & eval OK!\n");

  JS_FreeContext(ctx);
  JS_FreeRuntime(rt);

  std::printf("=== Host Checkpoint 0 PASSED ===\n");
  return 0;
}
