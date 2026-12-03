// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/jsg/quickjs/jsg-quickjs.h>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <sdkconfig.h>
#else
#include <chrono>
#endif

#include <cstdio>

namespace workerd::jsg {

namespace {

thread_local Lock* currentLock = nullptr;

void wrappableFinalizer(JSRuntime* rt, JSValue val) {
  JSClassID classId = JS_GetClassID(val);
  void* opaque = JS_GetOpaque(val, classId);
  if (opaque != nullptr) {
    JS_SetOpaque(val, nullptr);
    auto* self = static_cast<Wrappable*>(opaque);
    self->detachQuickJsWrapper();
  }
}

void wrappableGcMark(JSRuntime* rt, JSValueConst val, JS_MarkFunc* markFunc) {
  JSClassID classId = JS_GetClassID(val);
  void* opaque = JS_GetOpaque(val, classId);
  if (opaque != nullptr) {
    auto* self = static_cast<Wrappable*>(opaque);
    GcVisitor visitor(rt, markFunc);
    self->jsgVisitForGc(visitor);
  }
}

using NativeClosureFn = kj::Function<JSValue(Lock&, int, JSValueConst*)>;

void nativeClosureFinalizer(JSRuntime*, JSValue val) {
  JSClassID classId = JS_GetClassID(val);
  void* opaque = JS_GetOpaque(val, classId);
  if (opaque != nullptr) {
    JS_SetOpaque(val, nullptr);
    delete static_cast<NativeClosureFn*>(opaque);
  }
}

JSValue nativeClosureTrampoline(
    JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int, JSValue* funcData) {
  JSClassID classId = JS_GetClassID(funcData[0]);
  auto* fn = static_cast<NativeClosureFn*>(JS_GetOpaque(funcData[0], classId));
  if (fn == nullptr) return JS_UNDEFINED;
  Lock& js = Lock::from(ctx);
  try {
    return (*fn)(js, argc, argv);
  } catch (JsExceptionThrown&) {
    return JS_EXCEPTION;
  } catch (kj::Exception& e) {
    return kjExceptionToQuickJs(ctx, kj::mv(e));
  }
}

JSValue microtaskJobTrampoline(JSContext* ctx, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return JS_UNDEFINED;
  }
  JSValue res = JS_Call(ctx, argv[0], JS_UNDEFINED, 0, nullptr);
  if (JS_IsException(res)) {
    return JS_EXCEPTION;
  }
  JS_FreeValue(ctx, res);
  return JS_UNDEFINED;
}

JSValue jsConsoleLog(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int magic) {
  kj::Vector<kj::String> parts;
  for (int i = 0; i < argc; ++i) {
    const char* s = JS_ToCString(ctx, argv[i]);
    if (s != nullptr) {
      parts.add(kj::heapString(s));
      JS_FreeCString(ctx, s);
    }
  }
  auto line = kj::strArray(parts, " ");
#ifdef ESP_PLATFORM
  if (magic == 2) {
    ESP_LOGE("worker", "%s", line.cStr());
  } else if (magic == 1) {
    ESP_LOGW("worker", "%s", line.cStr());
  } else {
    ESP_LOGI("worker", "%s", line.cStr());
  }
#else
  std::fprintf(magic == 2 ? stderr : stdout, "[worker] %s\n", line.cStr());
#endif
  return JS_UNDEFINED;
}

#if defined(ESP_PLATFORM) && defined(CONFIG_SPIRAM)
void* espPsramCalloc(void*, size_t count, size_t size) {
  return heap_caps_calloc_prefer(
      count, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

void* espPsramMalloc(void*, size_t size) {
  return heap_caps_malloc_prefer(
      size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

void espPsramFree(void*, void* ptr) {
  heap_caps_free(ptr);
}

void* espPsramRealloc(void*, void* ptr, size_t size) {
  return heap_caps_realloc_prefer(
      ptr, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

size_t espPsramMallocUsableSize(const void* ptr) {
  return ptr != nullptr ? heap_caps_get_allocated_size(const_cast<void*>(ptr)) : 0;
}

const JSMallocFunctions espPsramMallocFuncs = {
    espPsramCalloc,
    espPsramMalloc,
    espPsramFree,
    espPsramRealloc,
    espPsramMallocUsableSize,
};
#endif

}  // namespace

// -----------------------------------------------------------------------------
// Exceptions
// -----------------------------------------------------------------------------

JSValue kjExceptionToQuickJsValue(JSContext* ctx, kj::Exception&& e) {
  auto makeErrorWithCtor = [&](const char* ctorName, kj::StringPtr body) -> JSValue {
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, global, ctorName);
    JS_FreeValue(ctx, global);
    JSValue msgVal = JS_NewStringLen(ctx, body.begin(), body.size());
    JSValue err = JS_UNDEFINED;
    if (JS_IsConstructor(ctx, ctor)) {
      err = JS_CallConstructor(ctx, ctor, 1, &msgVal);
    } else {
      err = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, err, "name", JS_NewString(ctx, ctorName));
      JS_SetPropertyStr(ctx, err, "message", JS_DupValue(ctx, msgVal));
    }
    JS_FreeValue(ctx, msgVal);
    JS_FreeValue(ctx, ctor);
    return err;
  };

  auto makeDomException = [&](kj::ArrayPtr<const char> name, kj::ArrayPtr<const char> body) -> JSValue {
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, global, "DOMException");
    JS_FreeValue(ctx, global);
    JSValue args[2] = {
      JS_NewStringLen(ctx, body.begin(), body.size()),
      JS_NewStringLen(ctx, name.begin(), name.size()),
    };
    JSValue err = JS_UNDEFINED;
    if (JS_IsConstructor(ctx, ctor)) {
      err = JS_CallConstructor(ctx, ctor, 2, args);
    } else {
      err = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, err, "name", JS_DupValue(ctx, args[1]));
      JS_SetPropertyStr(ctx, err, "message", JS_DupValue(ctx, args[0]));
    }
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, ctor);
    return err;
  };

  auto desc = e.getDescription();
  auto info = tunneledErrorType(desc);
  if (info.isJsgError) {
    auto msg = info.message;
    if (msg.startsWith("DOMException("_kj)) {
      auto rest = msg.slice(13);
      KJ_IF_SOME(closeIdx, rest.findFirst(')')) {
        auto name = rest.slice(0, closeIdx);
        auto after = rest.slice(closeIdx + 1);
        if (after.startsWith(": "_kj)) {
          after = after.slice(2);
        } else if (after.startsWith(":"_kj)) {
          after = after.slice(1);
        }
        return makeDomException(name, after);
      }
    } else if (msg.startsWith("TypeError: "_kj)) {
      return makeErrorWithCtor("TypeError", msg.slice(11));
    } else if (msg.startsWith("RangeError: "_kj)) {
      return makeErrorWithCtor("RangeError", msg.slice(12));
    } else if (msg.startsWith("SyntaxError: "_kj)) {
      return makeErrorWithCtor("SyntaxError", msg.slice(13));
    } else if (msg.startsWith("Error: "_kj)) {
      auto body = msg.slice(7);
      JSValue err = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, err, "message", JS_NewStringLen(ctx, body.begin(), body.size()));
      return err;
    }
    JSValue err = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, err, "message", JS_NewStringLen(ctx, msg.begin(), msg.size()));
    return err;
  }
  JSValue err = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, err, "message", JS_NewStringLen(ctx, desc.begin(), desc.size()));
  return err;
}

JSValue kjExceptionToQuickJs(JSContext* ctx, kj::Exception&& e) {
  return JS_Throw(ctx, kjExceptionToQuickJsValue(ctx, kj::mv(e)));
}

kj::Exception quickJsValueToKjException(JSContext* ctx, JSValueConst exc) {
  const char* msg = JS_ToCString(ctx, exc);
  kj::String desc = msg ? kj::heapString(msg) : kj::str("Unknown JS exception");
  if (msg) JS_FreeCString(ctx, msg);

  if (JS_IsObject(exc)) {
    JSValue stackVal = JS_GetPropertyStr(ctx, exc, "stack");
    if (!JS_IsUndefined(stackVal) && !JS_IsNull(stackVal) && !JS_IsException(stackVal)) {
      const char* stackStr = JS_ToCString(ctx, stackVal);
      if (stackStr != nullptr && stackStr[0] != '\0') {
        desc = kj::str(desc, "\n", stackStr);
      }
      if (stackStr) JS_FreeCString(ctx, stackStr);
    }
    JS_FreeValue(ctx, stackVal);
  }

  return kj::Exception(kj::Exception::Type::FAILED, __FILE__, __LINE__, kj::mv(desc));
}

kj::Exception quickJsExceptionToKj(JSContext* ctx) {
  JSValue exc = JS_GetException(ctx);
  auto out = quickJsValueToKjException(ctx, exc);
  JS_FreeValue(ctx, exc);
  return out;
}

[[noreturn]] void throwJsError(JSContext* ctx, kj::StringPtr message) {
  JSValue err = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, err, "message", JS_NewStringLen(ctx, message.begin(), message.size()));
  JS_Throw(ctx, err);
  throw JsExceptionThrown();
}

[[noreturn]] void throwJsTypeError(JSContext* ctx, kj::StringPtr message) {
  JS_ThrowTypeError(ctx, "%.*s", static_cast<int>(message.size()), message.begin());
  throw JsExceptionThrown();
}

[[noreturn]] void throwTypeError(
    JSRuntime*, TypeErrorContext context, kj::StringPtr expectedType) {
  Lock& js = Lock::from(nullptr);
  auto msg = context.name != nullptr
      ? kj::str("Invalid ", context.name, ": expected ", expectedType)
      : kj::str("Expected ", expectedType);
  throwJsTypeError(js.getContext(), msg);
}

// -----------------------------------------------------------------------------
// Wrappable
// -----------------------------------------------------------------------------

Wrappable::~Wrappable() noexcept(false) {
  KJ_IF_SOME(anchor, weakAnchor) {
    anchor->ptr = nullptr;
  }
  weakAnchor = kj::none;
  // Wrapper must already be detached before C++ destruction.
  wrapper = JS_UNDEFINED;
  wrapperRt = nullptr;
}

kj::Own<Wrappable::WeakAnchor> Wrappable::getOrCreateWeakAnchor() {
  KJ_IF_SOME(anchor, weakAnchor) {
    return kj::addRef(*anchor);
  }
  auto anchor = kj::refcounted<WeakAnchor>(this);
  auto copy = kj::addRef(*anchor);
  weakAnchor = kj::mv(anchor);
  return copy;
}

JSValue Wrappable::attachQuickJsWrapper(JSContext* ctx, JSClassID classId) {
  JSValue obj = JS_NewObjectClass(ctx, classId);
  if (JS_IsException(obj)) {
    throw JsExceptionThrown();
  }
  jsWrapperRef = kj::addRef(*this);
  JS_SetOpaque(obj, static_cast<Wrappable*>(this));
  wrapper = obj;  // weak (no JS_DupValue)
  wrapperRt = JS_GetRuntime(ctx);
  jsgInitReflection();
  return obj;
}

JSValue Wrappable::tryGetQuickJsWrapper(JSContext* ctx) const {
  if (!JS_IsUndefined(wrapper)) {
    return JS_DupValue(ctx, wrapper);
  }
  return JS_UNDEFINED;
}

void Wrappable::detachQuickJsWrapper() {
  wrapper = JS_UNDEFINED;
  wrapperRt = nullptr;
  auto drop = kj::mv(jsWrapperRef);
  jsWrapperRef = kj::none;
}

// -----------------------------------------------------------------------------
// JsValue / JsObject / Value
// -----------------------------------------------------------------------------

kj::String JsValue::toString(Lock& js) const {
  return Converter<kj::String>::unwrap(js, val);
}

kj::String JsValue::typeOf(Lock&) const {
  if (ctx == nullptr || JS_IsUndefined(val)) return kj::str("undefined");
  if (JS_IsNull(val)) return kj::str("object");
  if (JS_IsBool(val)) return kj::str("boolean");
  if (JS_IsNumber(val)) return kj::str("number");
  if (JS_IsString(val)) return kj::str("string");
  if (JS_IsSymbol(val)) return kj::str("symbol");
  if (JS_IsBigInt(val)) return kj::str("bigint");
  if (JS_IsFunction(ctx, val)) return kj::str("function");
  return kj::str("object");
}

JsString JsString::create(Lock& js, kj::ArrayPtr<const char> utf8) {
  return JsString(js.getContext(), JS_NewStringLen(js.getContext(), utf8.begin(), utf8.size()), true);
}

JsString JsString::createUtf16(Lock& js, kj::ArrayPtr<const uint16_t> utf16) {
  return JsString(
      js.getContext(), JS_NewStringUTF16(js.getContext(), utf16.begin(), utf16.size()), true);
}

namespace {

// Resolves the byte range of an ArrayBuffer, TypedArray, or DataView.
kj::ArrayPtr<kj::byte> getBufferSourceBytes(JSContext* ctx, JSValueConst val) {
  if (ctx == nullptr) return nullptr;
  if (JS_IsArrayBuffer(val)) {
    size_t size = 0;
    uint8_t* ptr = JS_GetArrayBuffer(ctx, &size, val);
    return ptr != nullptr ? kj::arrayPtr(reinterpret_cast<kj::byte*>(ptr), size) : nullptr;
  }
  if (JS_GetTypedArrayType(val) >= 0) {
    size_t offset = 0, byteLen = 0, bpe = 0;
    JSValue ab = JS_GetTypedArrayBuffer(ctx, val, &offset, &byteLen, &bpe);
    if (JS_IsException(ab)) {
      JS_FreeValue(ctx, JS_GetException(ctx));
      return nullptr;
    }
    size_t abSize = 0;
    uint8_t* ptr = JS_GetArrayBuffer(ctx, &abSize, ab);
    JS_FreeValue(ctx, ab);
    if (ptr == nullptr || offset + byteLen > abSize) return nullptr;
    return kj::arrayPtr(reinterpret_cast<kj::byte*>(ptr + offset), byteLen);
  }
  if (JS_IsDataView(val)) {
    JSValue ab = JS_GetPropertyStr(ctx, val, "buffer");
    JSValue offVal = JS_GetPropertyStr(ctx, val, "byteOffset");
    JSValue lenVal = JS_GetPropertyStr(ctx, val, "byteLength");
    uint32_t off = 0, len = 0;
    JS_ToUint32(ctx, &off, offVal);
    JS_ToUint32(ctx, &len, lenVal);
    JS_FreeValue(ctx, offVal);
    JS_FreeValue(ctx, lenVal);
    size_t abSize = 0;
    uint8_t* ptr = JS_IsArrayBuffer(ab) ? JS_GetArrayBuffer(ctx, &abSize, ab) : nullptr;
    JS_FreeValue(ctx, ab);
    if (ptr == nullptr || static_cast<size_t>(off) + static_cast<size_t>(len) > abSize) {
      return nullptr;
    }
    return kj::arrayPtr(reinterpret_cast<kj::byte*>(ptr + off), len);
  }
  return nullptr;
}

bool isBufferResizable(JSContext* ctx, JSValueConst val) {
  if (ctx == nullptr) return false;
  JSValue ab = JS_UNDEFINED;
  if (JS_IsArrayBuffer(val)) {
    ab = JS_DupValue(ctx, val);
  } else if (JS_GetTypedArrayType(val) >= 0) {
    ab = JS_GetTypedArrayBuffer(ctx, val, nullptr, nullptr, nullptr);
    if (JS_IsException(ab)) {
      JS_FreeValue(ctx, JS_GetException(ctx));
      return false;
    }
  } else if (JS_IsDataView(val)) {
    ab = JS_GetPropertyStr(ctx, val, "buffer");
  } else {
    return false;
  }
  JSValue resizableVal = JS_GetPropertyStr(ctx, ab, "resizable");
  bool resizable = JS_ToBool(ctx, resizableVal) > 0;
  JS_FreeValue(ctx, resizableVal);
  JS_FreeValue(ctx, ab);
  return resizable;
}

void appendUtf8CodePoint(kj::Vector<char>& out, uint32_t cp) {
  if (cp <= 0x7F) {
    out.add(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out.add(static_cast<char>(0xC0 | (cp >> 6)));
    out.add(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.add(static_cast<char>(0xE0 | (cp >> 12)));
    out.add(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.add(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.add(static_cast<char>(0xF0 | (cp >> 18)));
    out.add(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.add(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.add(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

}  // namespace

USVString Converter<USVString>::unwrap(Lock& js, JSValueConst v) {
  JSContext* ctx = js.getContext();
  size_t len = 0;
  const uint16_t* u16 = JS_ToCStringLenUTF16(ctx, &len, v);
  if (u16 == nullptr) {
    throw JsExceptionThrown();
  }
  kj::Vector<char> utf8(len);
  for (size_t i = 0; i < len; ++i) {
    uint32_t unit = u16[i];
    if (unit >= 0xD800 && unit <= 0xDBFF) {
      if (i + 1 < len && u16[i + 1] >= 0xDC00 && u16[i + 1] <= 0xDFFF) {
        uint32_t cp = 0x10000 + (((unit - 0xD800) << 10) | (u16[i + 1] - 0xDC00));
        appendUtf8CodePoint(utf8, cp);
        ++i;
      } else {
        appendUtf8CodePoint(utf8, 0xFFFD);
      }
    } else if (unit >= 0xDC00 && unit <= 0xDFFF) {
      appendUtf8CodePoint(utf8, 0xFFFD);
    } else {
      appendUtf8CodePoint(utf8, unit);
    }
  }
  JS_FreeCStringUTF16(ctx, u16);
  return USVString(kj::heapString(utf8.begin(), utf8.size()));
}

JsArrayBuffer JsArrayBuffer::create(Lock& js, size_t byteLength) {
  JSContext* c = js.getContext();
  auto zeros = kj::heapArray<uint8_t>(byteLength);
  if (byteLength > 0) std::memset(zeros.begin(), 0, byteLength);
  JSValue ab = JS_NewArrayBufferCopy(c, zeros.begin(), byteLength);
  if (JS_IsException(ab)) throw JsExceptionThrown();
  return JsArrayBuffer(c, ab, true);
}

JsArrayBuffer JsArrayBuffer::create(Lock& js, kj::ArrayPtr<const kj::byte> bytes) {
  JSContext* c = js.getContext();
  JSValue ab = JS_NewArrayBufferCopy(
      c, reinterpret_cast<const uint8_t*>(bytes.begin()), bytes.size());
  if (JS_IsException(ab)) throw JsExceptionThrown();
  return JsArrayBuffer(c, ab, true);
}

size_t JsArrayBuffer::size() const {
  return getBufferSourceBytes(ctx, val).size();
}

kj::ArrayPtr<kj::byte> JsArrayBuffer::asArrayPtr() {
  return getBufferSourceBytes(ctx, val);
}

kj::ArrayPtr<const kj::byte> JsArrayBuffer::asArrayPtr() const {
  return getBufferSourceBytes(ctx, val);
}

bool JsArrayBuffer::isResizable() const {
  return isBufferResizable(ctx, val);
}

JsUint8Array JsUint8Array::create(Lock& js, size_t byteLength) {
  JSContext* c = js.getContext();
  JSValue lenVal = JS_NewInt64(c, static_cast<int64_t>(byteLength));
  JSValue ta = JS_NewTypedArray(c, 1, &lenVal, JS_TYPED_ARRAY_UINT8);
  JS_FreeValue(c, lenVal);
  if (JS_IsException(ta)) throw JsExceptionThrown();
  return JsUint8Array(c, ta, true);
}

JsUint8Array JsUint8Array::create(Lock& js, kj::ArrayPtr<const kj::byte> bytes) {
  JSContext* c = js.getContext();
  JSValue ta = JS_NewUint8ArrayCopy(
      c, reinterpret_cast<const uint8_t*>(bytes.begin()), bytes.size());
  if (JS_IsException(ta)) throw JsExceptionThrown();
  return JsUint8Array(c, ta, true);
}

size_t JsUint8Array::size() const {
  return getBufferSourceBytes(ctx, val).size();
}

kj::ArrayPtr<kj::byte> JsUint8Array::asBytePtr() {
  return getBufferSourceBytes(ctx, val);
}

kj::ArrayPtr<const kj::byte> JsUint8Array::asBytePtrConst() const {
  return getBufferSourceBytes(ctx, val);
}

JsUint8Array JsUint8Array::slice(Lock& js, size_t newLength) const {
  auto bytes = asBytePtrConst();
  size_t len = kj::min(bytes.size(), newLength);
  return JsUint8Array::create(js, bytes.first(len));
}

bool JsUint8Array::isResizable() const {
  return isBufferResizable(ctx, val);
}

size_t JsBufferSource::size() const {
  return getBufferSourceBytes(ctx, val).size();
}

kj::ArrayPtr<kj::byte> JsBufferSource::asArrayPtr() {
  return getBufferSourceBytes(ctx, val);
}

kj::ArrayPtr<const kj::byte> JsBufferSource::asArrayPtr() const {
  return getBufferSourceBytes(ctx, val);
}

bool JsBufferSource::isResizable() const {
  return isBufferResizable(ctx, val);
}

JsValue JsObject::get(Lock& js, kj::StringPtr key) const {
  JSContext* c = js.getContext();
  auto keyZ = kj::str(key);
  JSValue prop = JS_GetPropertyStr(c, val, keyZ.cStr());
  if (JS_IsException(prop)) {
    throw JsExceptionThrown();
  }
  return JsValue(c, prop, true);
}

void JsObject::set(Lock& js, kj::StringPtr key, const JsValue& value) const {
  JSContext* c = js.getContext();
  auto keyZ = kj::str(key);
  if (JS_SetPropertyStr(c, val, keyZ.cStr(), value.dup(c)) < 0) {
    throw JsExceptionThrown();
  }
}

bool JsObject::has(Lock& js, kj::StringPtr key) const {
  JSContext* c = js.getContext();
  JSAtom atom = JS_NewAtomLen(c, key.begin(), key.size());
  int r = JS_HasProperty(c, val, atom);
  JS_FreeAtom(c, atom);
  if (r < 0) throw JsExceptionThrown();
  return r != 0;
}

Value Value::addRef(Lock& js) const {
  return Value(js.getContext(), val, false);
}

JsValue Value::getHandle(Lock& js) const {
  return JsValue(js.getContext(), val, false);
}

// -----------------------------------------------------------------------------
// IsolateBase & Lock
// -----------------------------------------------------------------------------

IsolateBase::IsolateBase(size_t memoryLimitBytes, size_t maxStackBytes) {
#if defined(ESP_PLATFORM) && defined(CONFIG_SPIRAM)
  if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0) {
    rt = JS_NewRuntime2(&espPsramMallocFuncs, nullptr);
  } else {
    rt = JS_NewRuntime();
  }
#else
  rt = JS_NewRuntime();
#endif
  KJ_ASSERT(rt != nullptr, "Failed to create QuickJS runtime");
  if (memoryLimitBytes > 0) {
    JS_SetMemoryLimit(rt, memoryLimitBytes);
  }
  if (maxStackBytes > 0) {
    JS_SetMaxStackSize(rt, maxStackBytes);
  }
  defaultCtx = JS_NewContext(rt);
  KJ_ASSERT(defaultCtx != nullptr, "Failed to create QuickJS context");

  JS_NewClassID(rt, &nativeClosureClassId);
  JSClassDef closureDef{};
  closureDef.class_name = "JsgNativeClosure";
  closureDef.finalizer = nativeClosureFinalizer;
  KJ_ASSERT(JS_NewClass(rt, nativeClosureClassId, &closureDef) == 0,
      "Failed to register JsgNativeClosure class");

  JS_SetInterruptHandler(rt, &IsolateBase::quickJsInterruptHandler, this);
}

uint64_t IsolateBase::monotonicNowUs() {
#ifdef ESP_PLATFORM
  return static_cast<uint64_t>(esp_timer_get_time());
#else
  auto now = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(now).count());
#endif
}

int IsolateBase::quickJsInterruptHandler(JSContext*, void* opaque) {
  auto* self = static_cast<IsolateBase*>(opaque);
  if (self->executionDeadlineUs != 0 && monotonicNowUs() >= self->executionDeadlineUs) {
    self->executionInterrupted = true;
    return 1;
  }
  return 0;
}

void IsolateBase::setExecutionDeadlineMs(uint64_t timeoutMs) {
  executionInterrupted = false;
  if (timeoutMs == 0) {
    executionDeadlineUs = 0;
  } else {
    executionDeadlineUs = monotonicNowUs() + timeoutMs * 1000ULL;
  }
}

void IsolateBase::clearExecutionDeadline() {
  executionDeadlineUs = 0;
}

IsolateBase::ExecutionDeadlineScope::ExecutionDeadlineScope(
    IsolateBase& isolate, uint64_t timeoutMs)
    : isolate(isolate),
      prevDeadlineUs(isolate.executionDeadlineUs) {
  if (timeoutMs > 0) {
    uint64_t newDeadline = IsolateBase::monotonicNowUs() + timeoutMs * 1000ULL;
    // If an outer deadline is already stricter, keep the tighter deadline.
    if (prevDeadlineUs == 0 || newDeadline < prevDeadlineUs) {
      isolate.executionDeadlineUs = newDeadline;
    }
    isolate.executionInterrupted = false;
  }
}

IsolateBase::ExecutionDeadlineScope::~ExecutionDeadlineScope() noexcept {
  isolate.executionDeadlineUs = prevDeadlineUs;
}

IsolateBase::~IsolateBase() noexcept(false) {
  if (defaultCtx != nullptr) {
    for (auto& entry: classes) {
      if (!JS_IsUndefined(entry.value->ctor)) {
        JS_FreeValue(defaultCtx, entry.value->ctor);
      }
      if (!JS_IsUndefined(entry.value->proto)) {
        JS_FreeValue(defaultCtx, entry.value->proto);
      }
    }
    classes.clear();
    JS_FreeContext(defaultCtx);
    defaultCtx = nullptr;
  }
  if (rt != nullptr) {
    JS_RunGC(rt);
    JS_FreeRuntime(rt);
    rt = nullptr;
  }
}

RegisteredClass& IsolateBase::getOrCreateClass(std::type_index type, kj::StringPtr name) {
  size_t key = type.hash_code();
  KJ_IF_SOME(existing, classes.find(key)) {
    return *existing;
  }

  auto cls = kj::heap<RegisteredClass>();
  cls->name = kj::heapString(name);
  JS_NewClassID(rt, &cls->classId);

  JSClassDef def{};
  def.class_name = cls->name.cStr();
  def.finalizer = wrappableFinalizer;
  def.gc_mark = wrappableGcMark;
  KJ_ASSERT(JS_NewClass(rt, cls->classId, &def) == 0, "Failed to register QuickJS class", name);

  cls->proto = JS_NewObject(defaultCtx);
  JS_SetClassProto(defaultCtx, cls->classId, JS_DupValue(defaultCtx, cls->proto));
  wrappableClassIds.insert(cls->classId);

  auto& inserted = classes.insert(key, kj::mv(cls));
  return *inserted.value;
}

kj::Maybe<RegisteredClass&> IsolateBase::findClass(std::type_index type) {
  KJ_IF_SOME(found, classes.find(type.hash_code())) {
    return *found;
  }
  return kj::none;
}

Wrappable* IsolateBase::tryGetWrappable(JSValueConst val) const {
  if (!JS_IsObject(val)) return nullptr;
  JSClassID id = JS_GetClassID(val);
  if (!wrappableClassIds.contains(id)) return nullptr;
  return static_cast<Wrappable*>(JS_GetOpaque(val, id));
}

void IsolateBase::registerGlobalClass(
    JSContext* ctx, std::type_index type, kj::StringPtr name) {
  KJ_IF_SOME(cls, findClass(type)) {
    if (!JS_IsUndefined(cls.ctor)) {
      JSValue global = JS_GetGlobalObject(ctx);
      auto nameZ = kj::str(name);
      JS_SetPropertyStr(ctx, global, nameZ.cStr(), JS_DupValue(ctx, cls.ctor));
      JS_FreeValue(ctx, global);
    }
  }
}

JSValue IsolateBase::makeNativeCallback(
    JSContext* ctx, kj::Function<JSValue(Lock&, int, JSValueConst*)> fn) {
  JSValue holder = JS_NewObjectClass(ctx, nativeClosureClassId);
  if (JS_IsException(holder)) {
    throw JsExceptionThrown();
  }
  auto* boxed = new NativeClosureFn(kj::mv(fn));
  JS_SetOpaque(holder, boxed);
  JSValue func = JS_NewCFunctionData(ctx, nativeClosureTrampoline, 0, 0, 1, &holder);
  JS_FreeValue(ctx, holder);
  if (JS_IsException(func)) {
    throw JsExceptionThrown();
  }
  return func;
}

void IsolateBase::drainMicrotasks() {
  JSContext* jobCtx = nullptr;
  for (;;) {
    int err = JS_ExecutePendingJob(rt, &jobCtx);
    if (err == 0) break;
    if (err < 0) {
      auto exc = quickJsExceptionToKj(jobCtx ? jobCtx : defaultCtx);
      KJ_LOG(ERROR, "Unhandled microtask exception", exc);
      break;
    }
  }
}

Lock::Lock(IsolateBase& isolate, JSContext* ctx)
    : v8Isolate(isolate.getRuntime()),
      isolate(isolate),
      ctx(ctx),
      prevLock(currentLock) {
  currentLock = this;
}

Lock::~Lock() noexcept {
  currentLock = prevLock;
}

Lock& Lock::from(JSContext* ctx) {
  KJ_ASSERT(currentLock != nullptr, "No active jsg::Lock on current thread");
  return *currentLock;
}

void Lock::logWarning(kj::StringPtr msg) {
#ifdef ESP_PLATFORM
  ESP_LOGW("workerd", "%.*s", static_cast<int>(msg.size()), msg.begin());
#else
  std::fprintf(stderr, "[workerd warn] %.*s\n", static_cast<int>(msg.size()), msg.begin());
#endif
}

void Lock::reportError(const JsValue& exception) {
  auto exc = quickJsValueToKjException(ctx, exception.raw());
  auto desc = exc.getDescription();
#ifdef ESP_PLATFORM
  ESP_LOGE("workerd", "Uncaught error: %.*s", static_cast<int>(desc.size()), desc.begin());
#else
  std::fprintf(stderr, "[workerd error] %.*s\n", static_cast<int>(desc.size()), desc.begin());
#endif
}

kj::Exception Lock::exceptionToKj(const JsValue& val) {
  return quickJsValueToKjException(ctx, val.raw());
}

JsRef<JsValue> Lock::exceptionToJsValue(kj::Exception&& e) {
  JSValue v = kjExceptionToQuickJsValue(ctx, kj::mv(e));
  return JsRef<JsValue>(Value(ctx, v, true));
}

[[noreturn]] void Lock::throwException(const JsValue& val) {
  JS_Throw(ctx, val.dup(ctx));
  throw JsExceptionThrown();
}

[[noreturn]] void Lock::throwException(kj::Exception&& e) {
  kjExceptionToQuickJs(ctx, kj::mv(e));
  throw JsExceptionThrown();
}

JsValue Lock::domException(kj::StringPtr message, kj::StringPtr name) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue ctor = JS_GetPropertyStr(ctx, global, "DOMException");
  JS_FreeValue(ctx, global);
  JSValue args[2] = {
    JS_NewStringLen(ctx, message.begin(), message.size()),
    JS_NewStringLen(ctx, name.begin(), name.size()),
  };
  JSValue err = JS_UNDEFINED;
  if (JS_IsConstructor(ctx, ctor)) {
    err = JS_CallConstructor(ctx, ctor, 2, args);
  } else {
    err = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, err, "name", JS_DupValue(ctx, args[1]));
    JS_SetPropertyStr(ctx, err, "message", JS_DupValue(ctx, args[0]));
  }
  JS_FreeValue(ctx, args[0]);
  JS_FreeValue(ctx, args[1]);
  JS_FreeValue(ctx, ctor);
  if (JS_IsException(err)) throw JsExceptionThrown();
  return JsValue(ctx, err, true);
}

void Lock::installDomException() {
  static constexpr kj::StringPtr kDomExceptionJs = R"JS(
    (() => {
      if (typeof globalThis.DOMException === "function") return;
      const CODES = {
        IndexSizeError: 1, HierarchyRequestError: 3, WrongDocumentError: 4,
        InvalidCharacterError: 5, NoModificationAllowedError: 7, NotFoundError: 8,
        NotSupportedError: 9, InUseAttributeError: 10, InvalidStateError: 11,
        SyntaxError: 12, InvalidModificationError: 13, NamespaceError: 14,
        InvalidAccessError: 15, TypeMismatchError: 17, SecurityError: 18,
        NetworkError: 19, AbortError: 20, URLMismatchError: 21,
        QuotaExceededError: 22, TimeoutError: 23, InvalidNodeTypeError: 24,
        DataCloneError: 25,
      };
      class DOMException extends Error {
        constructor(message = "", name = "Error") {
          super(String(message));
          this.name = String(name);
          this.code = CODES[this.name] || 0;
        }
      }
      for (const [k, v] of Object.entries({
        INDEX_SIZE_ERR: 1, DOMSTRING_SIZE_ERR: 2, HIERARCHY_REQUEST_ERR: 3,
        WRONG_DOCUMENT_ERR: 4, INVALID_CHARACTER_ERR: 5, NO_DATA_ALLOWED_ERR: 6,
        NO_MODIFICATION_ALLOWED_ERR: 7, NOT_FOUND_ERR: 8, NOT_SUPPORTED_ERR: 9,
        INUSE_ATTRIBUTE_ERR: 10, INVALID_STATE_ERR: 11, SYNTAX_ERR: 12,
        INVALID_MODIFICATION_ERR: 13, NAMESPACE_ERR: 14, INVALID_ACCESS_ERR: 15,
        VALIDATION_ERR: 16, TYPE_MISMATCH_ERR: 17, SECURITY_ERR: 18,
        NETWORK_ERR: 19, ABORT_ERR: 20, URL_MISMATCH_ERR: 21,
        QUOTA_EXCEEDED_ERR: 22, TIMEOUT_ERR: 23, INVALID_NODE_TYPE_ERR: 24,
        DATA_CLONE_ERR: 25,
      })) {
        Object.defineProperty(DOMException, k, { value: v, enumerable: true });
        Object.defineProperty(DOMException.prototype, k, { value: v, enumerable: true });
      }
      globalThis.DOMException = DOMException;
    })();
  )JS"_kj;
  evalScript(kDomExceptionJs, "<dom-exception>"_kj);
}

void Lock::enqueueMicrotask(const JsValue& callback) {
  if (!JS_IsFunction(ctx, callback.raw())) {
    throwJsTypeError(ctx, "queueMicrotask requires a function argument");
  }
  JSValueConst fnVal = callback.raw();
  if (JS_EnqueueJob(ctx, microtaskJobTrampoline, 1, &fnVal) < 0) {
    throw JsExceptionThrown();
  }
}

JsObject Lock::evalModule(kj::StringPtr code, kj::StringPtr filename) {
  auto filenameZ = kj::str(filename);
  JSValue funcVal = JS_Eval(ctx, code.begin(), code.size(), filenameZ.cStr(),
      JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
  if (JS_IsException(funcVal)) {
    throw quickJsExceptionToKj(ctx);
  }
  auto* mod = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(funcVal));
  JSValue evalRes = JS_EvalFunction(ctx, funcVal);
  if (JS_IsException(evalRes)) {
    throw quickJsExceptionToKj(ctx);
  }
  // If evaluation returns a promise (top-level async module), drain microtasks and check state.
  if (JS_IsPromise(evalRes)) {
    drainMicrotasks();
    if (JS_PromiseState(ctx, evalRes) == JS_PROMISE_REJECTED) {
      JSValue rej = JS_PromiseResult(ctx, evalRes);
      JS_FreeValue(ctx, evalRes);
      JS_Throw(ctx, rej);
      throw quickJsExceptionToKj(ctx);
    }
  }
  JS_FreeValue(ctx, evalRes);

  JSValue ns = JS_GetModuleNamespace(ctx, mod);
  if (JS_IsException(ns)) {
    throw quickJsExceptionToKj(ctx);
  }
  return JsObject(ctx, ns, true);
}

void Lock::compileModuleSyntaxCheck(kj::StringPtr code, kj::StringPtr filename) {
  auto filenameZ = kj::str(filename);
  JSValue funcVal = JS_Eval(ctx, code.begin(), code.size(), filenameZ.cStr(),
      JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
  if (JS_IsException(funcVal)) {
    throw quickJsExceptionToKj(ctx);
  }
  JS_FreeValue(ctx, funcVal);
}

JsValue Lock::evalScript(kj::StringPtr code, kj::StringPtr filename) {
  auto filenameZ = kj::str(filename);
  JSValue res = JS_Eval(ctx, code.begin(), code.size(), filenameZ.cStr(), JS_EVAL_TYPE_GLOBAL);
  if (JS_IsException(res)) {
    throw quickJsExceptionToKj(ctx);
  }
  drainMicrotasks();
  return JsValue(ctx, res, true);
}

void Lock::installConsole() {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue console = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, console, "log", JS_NewCFunctionMagic(ctx, jsConsoleLog, "log", 1, JS_CFUNC_generic_magic, 0));
  JS_SetPropertyStr(ctx, console, "info", JS_NewCFunctionMagic(ctx, jsConsoleLog, "info", 1, JS_CFUNC_generic_magic, 0));
  JS_SetPropertyStr(ctx, console, "warn", JS_NewCFunctionMagic(ctx, jsConsoleLog, "warn", 1, JS_CFUNC_generic_magic, 1));
  JS_SetPropertyStr(ctx, console, "error", JS_NewCFunctionMagic(ctx, jsConsoleLog, "error", 1, JS_CFUNC_generic_magic, 2));
  JS_SetPropertyStr(ctx, global, "console", console);
  JS_FreeValue(ctx, global);
}

JsValue Lock::jsonParse(kj::StringPtr json) {
  JSValue v = JS_ParseJSON(ctx, json.begin(), json.size(), "<json>");
  if (JS_IsException(v)) {
    throw JsExceptionThrown();
  }
  return JsValue(ctx, v, true);
}

kj::String Lock::jsonStringify(const JsValue& val) {
  JSValue str = JS_JSONStringify(ctx, val.raw(), JS_UNDEFINED, JS_UNDEFINED);
  if (JS_IsException(str)) {
    throw JsExceptionThrown();
  }
  if (JS_IsUndefined(str)) {
    JS_FreeValue(ctx, str);
    throwJsTypeError(ctx, "Value is not JSON serializable");
  }
  size_t len = 0;
  const char* p = JS_ToCStringLen(ctx, &len, str);
  if (p == nullptr) {
    JS_FreeValue(ctx, str);
    throw JsExceptionThrown();
  }
  auto out = kj::heapString(p, len);
  JS_FreeCString(ctx, p);
  JS_FreeValue(ctx, str);
  return out;
}

JsValue Lock::arrayBuffer(kj::ArrayPtr<const kj::byte> bytes) {
  JSValue ab = JS_NewArrayBufferCopy(ctx, bytes.begin(), bytes.size());
  if (JS_IsException(ab)) {
    throw JsExceptionThrown();
  }
  return JsValue(ctx, ab, true);
}

JsValue Lock::uint8Array(kj::ArrayPtr<const kj::byte> bytes) {
  JSValue ab = JS_NewArrayBufferCopy(ctx, bytes.begin(), bytes.size());
  if (JS_IsException(ab)) {
    throw JsExceptionThrown();
  }
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue u8 = JS_CallConstructor(ctx, ctor, 1, &ab);
  JS_FreeValue(ctx, ctor);
  JS_FreeValue(ctx, global);
  JS_FreeValue(ctx, ab);
  if (JS_IsException(u8)) {
    throw JsExceptionThrown();
  }
  return JsValue(ctx, u8, true);
}

}  // namespace workerd::jsg
