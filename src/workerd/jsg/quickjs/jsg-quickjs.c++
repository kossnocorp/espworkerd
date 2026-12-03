// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/jsg/quickjs/jsg-quickjs.h>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <sdkconfig.h>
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

JSValue kjExceptionToQuickJs(JSContext* ctx, kj::Exception&& e) {
  auto desc = e.getDescription();
  auto info = tunneledErrorType(desc);
  if (info.isJsgError) {
    auto msg = info.message;
    if (msg.startsWith("TypeError: "_kj)) {
      auto body = msg.slice(11);
      return JS_ThrowTypeError(ctx, "%.*s", static_cast<int>(body.size()), body.begin());
    } else if (msg.startsWith("RangeError: "_kj)) {
      auto body = msg.slice(12);
      return JS_ThrowRangeError(ctx, "%.*s", static_cast<int>(body.size()), body.begin());
    } else if (msg.startsWith("SyntaxError: "_kj)) {
      auto body = msg.slice(13);
      return JS_ThrowSyntaxError(ctx, "%.*s", static_cast<int>(body.size()), body.begin());
    } else if (msg.startsWith("Error: "_kj)) {
      auto body = msg.slice(7);
      JSValue err = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, err, "message", JS_NewStringLen(ctx, body.begin(), body.size()));
      return JS_Throw(ctx, err);
    }
    JSValue err = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, err, "message", JS_NewStringLen(ctx, msg.begin(), msg.size()));
    return JS_Throw(ctx, err);
  }
  JSValue err = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, err, "message", JS_NewStringLen(ctx, desc.begin(), desc.size()));
  return JS_Throw(ctx, err);
}

kj::Exception quickJsExceptionToKj(JSContext* ctx) {
  JSValue exc = JS_GetException(ctx);
  const char* msg = JS_ToCString(ctx, exc);
  kj::String desc = msg ? kj::heapString(msg) : kj::str("Unknown JS exception");
  if (msg) JS_FreeCString(ctx, msg);

  JSValue stackVal = JS_GetPropertyStr(ctx, exc, "stack");
  if (!JS_IsUndefined(stackVal) && !JS_IsNull(stackVal) && !JS_IsException(stackVal)) {
    const char* stackStr = JS_ToCString(ctx, stackVal);
    if (stackStr != nullptr && stackStr[0] != '\0') {
      desc = kj::str(desc, "\n", stackStr);
    }
    if (stackStr) JS_FreeCString(ctx, stackStr);
  }
  JS_FreeValue(ctx, stackVal);
  JS_FreeValue(ctx, exc);

  return kj::Exception(kj::Exception::Type::FAILED, __FILE__, __LINE__, kj::mv(desc));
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

// -----------------------------------------------------------------------------
// Wrappable
// -----------------------------------------------------------------------------

Wrappable::~Wrappable() noexcept(false) {
  // Wrapper must already be detached before C++ destruction.
  wrapper = JS_UNDEFINED;
  wrapperRt = nullptr;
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
    : isolate(isolate),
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
