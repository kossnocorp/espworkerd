// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Per-isolate Web Streams bootstrap loader & C++ <-> JS stream bridge for WORKERD_ESP32.
// Executes real upstream src/per_isolate/webstreams/*.ts (precompiled to QuickJS-NG bytecode
// at build time) and exposes C++ bridge helpers for Blob::stream(), Request/Response bodies,
// and chunked HTTP response streaming.

#include <workerd/jsg/jsg.h>

#include <kj/async-io.h>
#include <kj/memory.h>

namespace workerd {
class IoContext;
}

namespace workerd::esp32 {

class PerIsolateStreamsState {
 public:
  virtual ~PerIsolateStreamsState() noexcept(false) = default;
};

// Owning handle to a JS ReadableStream instance (brand-checked via kReadableStreamBrand).
class ReadableStreamHandle {
 public:
  ReadableStreamHandle() = default;
  explicit ReadableStreamHandle(jsg::Value val): inner(kj::mv(val)) {}
  ReadableStreamHandle(ReadableStreamHandle&&) noexcept = default;
  ReadableStreamHandle& operator=(ReadableStreamHandle&&) noexcept = default;
  KJ_DISALLOW_COPY(ReadableStreamHandle);

  jsg::JsValue getHandle(jsg::Lock& js) const {
    return inner.getHandle(js);
  }
  JSValue raw() const {
    return inner.raw();
  }
  bool isValid() const {
    return !inner.isEmpty();
  }
  void reset() {
    inner.reset();
  }
  void visitForGc(jsg::GcVisitor& visitor) const {
    visitor.visit(inner);
  }

 private:
  jsg::Value inner;
};

struct TeedStreams {
  ReadableStreamHandle branch1;
  ReadableStreamHandle branch2;
};

// Installs the real upstream src/per_isolate/webstreams/ globals on `js.getGlobal()`.
// If `eager` is true, loads core Web Streams synchronously during isolate setup (before user code).
// If `eager` is false (constrained non-PSRAM devices), installs lazy global properties that load
// on first access so non-streaming Workers incur zero RAM overhead.
kj::Own<PerIsolateStreamsState> installPerIsolateWebStreams(jsg::Lock& js, bool eager);

// Returns true iff `val` is a genuine ReadableStream instance (checks kReadableStreamBrand).
// Fast-paths to false without loading streams if lazy streams have not been initialized yet.
bool isReadableStream(jsg::Lock& js, JSValueConst val);

// Creates a byte-capable ReadableStream that yields `bytes` and then closes.
jsg::JsValue createBytesReadableStream(jsg::Lock& js, kj::ArrayPtr<const kj::byte> bytes);

// Creates a byte-capable pull-based ReadableStream backed by C++ callbacks:
// - `pullChunkFn` is invoked on pull() and must return a JSValue (or JS Promise) resolving to
//   either a Uint8Array chunk or null/undefined on EOF (or rejecting on error).
// - `cancelFn` is invoked on cancel(reason) and returns a JSValue (e.g. JS_UNDEFINED).
ReadableStreamHandle createPullReadableStream(
    jsg::Lock& js,
    kj::Function<JSValue(jsg::Lock&, int, JSValueConst*)> pullChunkFn,
    kj::Function<JSValue(jsg::Lock&, int, JSValueConst*)> cancelFn);

// Queries ReadableStream disturbed/locked state via cppExports.
bool isReadableStreamDisturbed(jsg::Lock& js, const ReadableStreamHandle& stream);
bool isReadableStreamLocked(jsg::Lock& js, const ReadableStreamHandle& stream);

// Tees a ReadableStream into two branches via cppExports.readableStreamTee.
TeedStreams teeReadableStream(jsg::Lock& js, const ReadableStreamHandle& stream);

// Consumes a ReadableStream into a JS Promise resolving to an ArrayBuffer.
// Uses upstream cppExports.consumeReadableStreamAsArrayBufferRecord.
jsg::JsValue consumeReadableStreamToArrayBuffer(
    jsg::Lock& js, const ReadableStreamHandle& stream, size_t maxBytes = 512 * 1024);

// Asynchronously pumps chunks from a ReadableStream into a kj::AsyncOutputStream.
kj::Promise<void> pumpReadableStreamToKj(
    jsg::Lock& js,
    ReadableStreamHandle stream,
    kj::Own<kj::AsyncOutputStream> out,
    IoContext& ioCtx);

}  // namespace workerd::esp32

namespace workerd::jsg {

template <>
struct Converter<workerd::esp32::ReadableStreamHandle> {
  static JSValue wrap(Lock& js, workerd::esp32::ReadableStreamHandle&& handle) {
    return JS_DupValue(js.getContext(), handle.raw());
  }
  static kj::Maybe<workerd::esp32::ReadableStreamHandle> tryUnwrap(Lock& js, JSValueConst v) {
    if (workerd::esp32::isReadableStream(js, v)) {
      return workerd::esp32::ReadableStreamHandle(Value(js.getContext(), v, false));
    }
    return kj::none;
  }
  static workerd::esp32::ReadableStreamHandle unwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(res, tryUnwrap(js, v)) {
      return kj::mv(res);
    }
    throwJsTypeError(js.getContext(), "Expected a ReadableStream");
  }
};

}  // namespace workerd::jsg
