// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// QuickJS-NG backend for workerd's JSG (JavaScript Glue) layer.
// Activated when WORKERD_JS_QUICKJS=1 (e.g. ESP32 builds).
// Implements the core workerd::jsg macros, types, resource wrapping, struct marshaling,
// Promise bridging, and module loading so real src/workerd/api/* and src/workerd/io/*
// classes compile directly against QuickJS-NG instead of V8.

#include <workerd/jsg/exception.h>
#include <workerd/jsg/macro-meta.h>
#include <workerd/util/features-config.h>
#include <workerd/util/strong-bool.h>

#include <kj/array.h>
#include <kj/async.h>
#include <kj/common.h>
#include <kj/debug.h>
#include <kj/exception.h>
#include <kj/function.h>
#include <kj/map.h>
#include <kj/memory.h>
#include <kj/one-of.h>
#include <kj/refcount.h>
#include <kj/string.h>
#include <kj/time.h>
#include <kj/tuple.h>
#include <kj/vector.h>

#include <quickjs.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <iterator>
#include <tuple>
#include <type_traits>
#include <typeindex>
#include <typeinfo>
#include <utility>

using kj::byte;
using kj::uint;

// Forward declarations for compatibility with upstream v8::* handle/receiver types.
namespace v8 {
class Value;
class Object;
class Function;
}

namespace workerd::jsg {

#define JSG_MAY_RUN_JS
#define JSG_NO_JS
#define JSG_HOLDS_NO_GC_HANDLES

enum class JsgKind { RESOURCE, STRUCT, EXTENSION };

class Lock;
class IsolateBase;
class Wrappable;
class Object;
class GcVisitor;
class MemoryTracker;
class Serializer;
class Deserializer;
class JsValue;
class JsObject;
class JsString;
class JsFunction;
class JsArrayBuffer;
class JsUint8Array;
class JsBufferSource;
class Value;

template <typename T>
class JsRef;

template <typename T>
class WeakRef;

template <typename T>
class TracedOwn;

template <typename T>
class HashableV8Ref;

template <typename T>
struct Identified;

class SelfRef;

template <typename T>
class PropertyReflection;

// No-op external memory adjustment tracker for QuickJS (no V8 external memory accounting).
class ExternalMemoryAdjustment {
 public:
  void adjust(int64_t) {}
};

// WebIDL USVString wrapper (replaces unpaired UTF-16 surrogates with U+FFFD on conversion).
class USVString: public kj::String {
 public:
  using kj::String::String;
  USVString(kj::String&& s): kj::String(kj::mv(s)) {}
  USVString(USVString&&) = default;
  USVString& operator=(USVString&&) = default;
  KJ_DISALLOW_COPY(USVString);
};

template <typename T>
class Ref;

template <typename T>
class Promise;

template <typename T>
class Function;

template <typename T>
class TypeHandler;

// -----------------------------------------------------------------------------
// Exceptions
// -----------------------------------------------------------------------------

class JsExceptionThrown: public std::exception {
 public:
  JsExceptionThrown() = default;
  ~JsExceptionThrown() noexcept override = default;
  const char* what() const noexcept override {
    return "JavaScript exception thrown";
  }
};

// Converts a kj::Exception into a QuickJS Error/DOMException value without throwing.
JSValue kjExceptionToQuickJsValue(JSContext* ctx, kj::Exception&& e);

// Converts a kj::Exception into a QuickJS exception on ctx and returns JS_EXCEPTION.
JSValue kjExceptionToQuickJs(JSContext* ctx, kj::Exception&& e);

// Converts a QuickJS exception value into a kj::Exception.
kj::Exception quickJsValueToKjException(JSContext* ctx, JSValueConst exc);

// Converts the current pending QuickJS exception on ctx into a kj::Exception.
kj::Exception quickJsExceptionToKj(JSContext* ctx);

// Throws a QuickJS TypeError / Error / RangeError / DOMException and throws JsExceptionThrown.
[[noreturn]] void throwJsError(JSContext* ctx, kj::StringPtr message);
[[noreturn]] void throwJsTypeError(JSContext* ctx, kj::StringPtr message);

struct TypeErrorContext {
  const std::type_info* type = nullptr;
  const char* name = nullptr;
  static TypeErrorContext setterArgument(const std::type_info& t, const char* name) {
    return TypeErrorContext{&t, name};
  }
  static TypeErrorContext methodArgument(const std::type_info& t, const char* name, uint) {
    return TypeErrorContext{&t, name};
  }
};

[[noreturn]] void throwTypeError(
    JSRuntime* rt, TypeErrorContext context, kj::StringPtr expectedType);

// -----------------------------------------------------------------------------
// No-op MemoryTracker & Serialization stubs (used by real workerd/api headers)
// -----------------------------------------------------------------------------

class MemoryTracker {
 public:
  template <typename... Args>
  void trackField(Args&&...) {}
  template <typename... Args>
  void trackFieldWithSize(Args&&...) {}
};

class Serializer {
 public:
  template <typename... Args>
  void writeValue(Args&&...) {
    KJ_UNIMPLEMENTED("Serializer is disabled in WORKERD_JS_QUICKJS builds");
  }
};

class Deserializer {
 public:
  template <typename... Args>
  void readValue(Args&&...) {
    KJ_UNIMPLEMENTED("Deserializer is disabled in WORKERD_JS_QUICKJS builds");
  }
};

#define JSG_MEMORY_INFO(Type)                                                                      \
  inline kj::StringPtr jsgGetMemoryName() const { return #Type##_kjc; }                            \
  inline size_t jsgGetMemorySelfSize() const { return sizeof(Type); }                              \
  inline void jsgGetMemoryInfo(::workerd::jsg::MemoryTracker& tracker) const

#define JSG_SERIALIZABLE(...)
#define JSG_SERIALIZABLE_ONEWAY(...)
#define JSG_TS_DEFINE(...)
#define JSG_TS_OVERRIDE(...)
#define JSG_TS_ROOT()
#define JSG_STRUCT_TS_DEFINE(...)
#define JSG_STRUCT_TS_OVERRIDE(...)
#define JSG_STRUCT_TS_ROOT()
#define JSG_WILDCARD_DISPOSE(...)

// -----------------------------------------------------------------------------
// GcVisitor (integrates with QuickJS cycle collector via JSClassDef::gc_mark)
// -----------------------------------------------------------------------------

class GcVisitor {
 public:
  GcVisitor(JSRuntime* rt, JS_MarkFunc* markFunc): rt(rt), markFunc(markFunc) {}

  void markJsValue(JSValueConst val) {
    if (markFunc != nullptr && JS_VALUE_HAS_REF_COUNT(val)) {
      JS_MarkValue(rt, val, markFunc);
    }
  }

  template <typename T>
  void visit(const Ref<T>& ref);

  void visit(const Value& val);
  void visit(const JsValue& val);

  template <typename T>
  void visit(const kj::Maybe<T>& maybe) {
    KJ_IF_SOME(v, maybe) {
      visit(v);
    }
  }

  template <typename T>
  void visit(const kj::Array<T>& arr) {
    for (auto& item: arr) {
      visit(item);
    }
  }

  template <typename T>
  void visit(const kj::Vector<T>& vec) {
    for (auto& item: vec) {
      visit(item);
    }
  }

  template <typename T>
  void visit(const JsRef<T>& ref);

  template <typename T>
  void visit(const HashableV8Ref<T>& ref);

  template <typename T>
  void visit(const TracedOwn<T>& own);

  void visit(const SelfRef& ref);

  template <typename... Ts>
  void visit(const kj::OneOf<Ts...>& oneOf) {
    visitOneOf<0>(oneOf);
  }

  template <typename T>
  void visit(const Promise<T>& p);

  template <typename Sig>
  void visit(const Function<Sig>& fn);

  template <typename First, typename Second, typename... Rest>
  void visit(const First& first, const Second& second, const Rest&... rest) {
    visit(first);
    visit(second, rest...);
  }

  void visit() {}

  template <typename T>
  void visitAll(const T& container) {
    for (auto& item: container) {
      visit(item);
    }
  }

 private:
  template <size_t I, typename... Ts>
  void visitOneOf(const kj::OneOf<Ts...>& oneOf) {
    if constexpr (I < sizeof...(Ts)) {
      using Variant = std::tuple_element_t<I, std::tuple<Ts...>>;
      if (oneOf.template is<Variant>()) {
        if constexpr (requires(const Variant& v) { visit(v); }) {
          visit(oneOf.template get<Variant>());
        }
      } else {
        visitOneOf<I + 1>(oneOf);
      }
    }
  }

  JSRuntime* rt;
  JS_MarkFunc* markFunc;
};

// -----------------------------------------------------------------------------
// Wrappable, Object, Ref<T>
// -----------------------------------------------------------------------------

class Wrappable: public kj::Refcounted {
 public:
  Wrappable() = default;
  virtual ~Wrappable() noexcept(false);

  virtual kj::StringPtr jsgGetMemoryName() const {
    return "Wrappable"_kjc;
  }
  virtual size_t jsgGetMemorySelfSize() const {
    return sizeof(Wrappable);
  }
  virtual void jsgGetMemoryInfo(MemoryTracker& tracker) const {}
  virtual void jsgVisitForGc(GcVisitor& visitor) {}
  virtual void jsgInitReflection() {}
  virtual kj::Maybe<kj::Own<Wrappable>> snapshotClone() const {
    return kj::none;
  }

  void visitForGc(GcVisitor&) {}
  void visitForMemoryInfo(MemoryTracker&) const {}

  // Attaches this C++ object to a freshly allocated QuickJS object wrapper.
  // The JS object holds a weak pointer back to `wrapper` (no extra JS_DupValue),
  // and owns one kj::Refcounted reference released in the QuickJS finalizer.
  JSValue attachQuickJsWrapper(JSContext* ctx, JSClassID classId);

  // Returns a duplicated JSValue for this object's existing wrapper, or JS_UNDEFINED.
  JSValue tryGetQuickJsWrapper(JSContext* ctx) const;

  // Called by QuickJS GC finalizer when the JS wrapper is collected.
  void detachQuickJsWrapper();

  kj::Own<Wrappable> addRef() {
    return kj::addRef(*this);
  }

  template <typename T>
  static kj::Own<Wrappable> ownAsWrappable(kj::Own<T> own) {
    return kj::Own<Wrappable>(kj::mv(own));
  }

  template <typename T>
  WeakRef<T> getWeakRefToThis(Lock& js);

  struct WeakAnchor final: public kj::Refcounted {
    Wrappable* ptr;
    explicit WeakAnchor(Wrappable* p): ptr(p) {}
    bool isAlive() const { return ptr != nullptr; }
  };

  kj::Own<WeakAnchor> getOrCreateWeakAnchor();

 protected:
  JSValue wrapper = JS_UNDEFINED;
  JSRuntime* wrapperRt = nullptr;
  kj::Maybe<kj::Own<Wrappable>> jsWrapperRef;
  kj::Maybe<kj::Own<WeakAnchor>> weakAnchor;
};

template <typename T>
class WeakRef {
 public:
  WeakRef(decltype(nullptr) = nullptr) {}
  explicit WeakRef(kj::Own<Wrappable::WeakAnchor> anchor): anchor(kj::mv(anchor)) {}

  template <typename U, typename = std::enable_if_t<std::is_convertible_v<U*, T*>>>
  WeakRef(WeakRef<U>&& other) noexcept: anchor(kj::mv(other.anchor)) {}

  WeakRef(WeakRef&&) noexcept = default;
  WeakRef& operator=(WeakRef&&) noexcept = default;
  KJ_DISALLOW_COPY(WeakRef);

  bool isAlive() const {
    KJ_IF_SOME(a, anchor) {
      return a->isAlive();
    }
    return false;
  }

  kj::Maybe<T&> tryGet() const {
    KJ_IF_SOME(a, anchor) {
      if (a->ptr != nullptr) {
        return *static_cast<T*>(a->ptr);
      }
    }
    return kj::none;
  }

  kj::Maybe<Ref<T>> tryAddRef(Lock&) const;

  T* operator->() const {
    auto& ref = KJ_ASSERT_NONNULL(tryGet(), "Attempt to access expired jsg::WeakRef");
    return &ref;
  }

 private:
  kj::Maybe<kj::Own<Wrappable::WeakAnchor>> anchor;
  template <typename U>
  friend class WeakRef;
};

template <typename T>
WeakRef<T> Wrappable::getWeakRefToThis(Lock&) {
  return WeakRef<T>(getOrCreateWeakAnchor());
}

template <typename T>
class TracedOwn {
 public:
  TracedOwn(decltype(nullptr) = nullptr) {}
  TracedOwn(kj::Own<T> inner): inner(kj::mv(inner)) {}
  TracedOwn(TracedOwn&&) noexcept = default;
  TracedOwn& operator=(TracedOwn&&) noexcept = default;
  KJ_DISALLOW_COPY(TracedOwn);

  T& operator*() { return *inner; }
  const T& operator*() const { return *inner; }
  T* operator->() { return inner.get(); }
  const T* operator->() const { return inner.get(); }
  T* get() { return inner.get(); }
  const T* get() const { return inner.get(); }
  bool operator==(decltype(nullptr)) const { return inner == nullptr; }

  void visitForGc(GcVisitor& visitor) const {
    if (inner != nullptr) {
      const_cast<T*>(inner.get())->visitForGc(visitor);
    }
  }

 private:
  kj::Own<T> inner;
};

template <typename T>
inline void GcVisitor::visit(const TracedOwn<T>& own) {
  own.visitForGc(*this);
}

class Object: public Wrappable {
 public:
  using jsgThis = Object;
  using jsgSuper = Object;
};

template <typename T>
class Ref {
 public:
  Ref(decltype(nullptr) = nullptr) {}
  explicit Ref(kj::Own<T> own): inner(kj::mv(own)) {}

  template <typename U, typename = std::enable_if_t<std::is_convertible_v<U*, T*>>>
  Ref(Ref<U>&& other) noexcept: inner(kj::mv(other.inner)) {}

  Ref(Ref&&) noexcept = default;
  Ref& operator=(Ref&&) noexcept = default;
  KJ_DISALLOW_COPY(Ref);

  T* get() const {
    return const_cast<T*>(inner.get());
  }
  T* operator->() const {
    return const_cast<T*>(inner.get());
  }
  T& operator*() const {
    return *const_cast<T*>(inner.get());
  }
  operator T&() const {
    return *const_cast<T*>(inner.get());
  }
  explicit operator bool() const {
    return inner.get() != nullptr;
  }
  bool operator==(decltype(nullptr)) const {
    return inner.get() == nullptr;
  }

  Ref<T> addRef() const {
    return Ref<T>(kj::addRef(*const_cast<T*>(inner.get())));
  }

  kj::Own<T> releaseOwn() {
    return kj::mv(inner);
  }

 private:
  kj::Own<T> inner;
  template <typename U>
  friend class Ref;
};

template <typename T>
inline kj::Maybe<Ref<T>> WeakRef<T>::tryAddRef(Lock&) const {
  KJ_IF_SOME(ref, tryGet()) {
    return Ref<T>(kj::addRef(ref));
  }
  return kj::none;
}

template <typename T, typename... Args>
Ref<T> alloc(Args&&... args) {
  return Ref<T>(kj::refcounted<T>(kj::fwd<Args>(args)...));
}

template <typename T>
void GcVisitor::visit(const Ref<T>& ref) {
  if (ref) {
    // If the referenced C++ object has a JS wrapper, mark it for QuickJS cycle collector.
    // Otherwise recursively visit its C++ fields.
    const Wrappable* w = static_cast<const Wrappable*>(ref.get());
    // Access wrapper via friend or method:
    auto* mutW = const_cast<Wrappable*>(w);
    mutW->jsgVisitForGc(*this);
  }
}

// Helper templates matching upstream resource.h
template <typename T>
consteval bool resourceNeedsGcTracing() {
  return &T::visitForGc != &Object::visitForGc;
}
template <>
consteval bool resourceNeedsGcTracing<Object>() {
  return false;
}

template <typename T>
inline void visitSubclassForGc(T* obj, GcVisitor& visitor) {
  if constexpr (&T::visitForGc != &T::jsgSuper::visitForGc) {
    obj->visitForGc(visitor);
  }
}

template <typename T>
inline void visitSubclassForMemoryInfo(const T* obj, MemoryTracker& tracker) {
  if constexpr (&T::visitForMemoryInfo != &T::jsgSuper::visitForMemoryInfo) {
    obj->visitForMemoryInfo(tracker);
  }
}

// -----------------------------------------------------------------------------
// JsValue / JsObject / JsString / Value (RAII QuickJS value handles)
// -----------------------------------------------------------------------------

class JsValue {
 public:
  JsValue() = default;
  JsValue(JSContext* ctx, JSValue val, bool takeOwnership = true)
      : ctx(ctx),
        val(takeOwnership ? val : (ctx ? JS_DupValue(ctx, val) : val)) {}

  JsValue(const JsValue& other): ctx(other.ctx) {
    if (ctx != nullptr) {
      val = JS_DupValue(ctx, other.val);
    }
  }
  JsValue& operator=(const JsValue& other) {
    if (this != &other) {
      reset();
      ctx = other.ctx;
      if (ctx != nullptr) {
        val = JS_DupValue(ctx, other.val);
      }
    }
    return *this;
  }
  JsValue(JsValue&& other) noexcept: ctx(other.ctx), val(other.val) {
    other.ctx = nullptr;
    other.val = JS_UNDEFINED;
  }
  JsValue& operator=(JsValue&& other) noexcept {
    if (this != &other) {
      reset();
      ctx = other.ctx;
      val = other.val;
      other.ctx = nullptr;
      other.val = JS_UNDEFINED;
    }
    return *this;
  }
  ~JsValue() noexcept {
    reset();
  }

  void reset() {
    if (ctx != nullptr) {
      JS_FreeValue(ctx, val);
      ctx = nullptr;
      val = JS_UNDEFINED;
    }
  }

  JSContext* rawCtx() const {
    return ctx;
  }
  JSValue raw() const {
    return val;
  }
  JSValue dup(JSContext* targetCtx) const {
    return JS_DupValue(targetCtx, val);
  }

  bool isUndefined() const {
    return ctx == nullptr || JS_IsUndefined(val);
  }
  bool isNull() const {
    return ctx != nullptr && JS_IsNull(val);
  }
  bool isNullOrUndefined() const {
    return isUndefined() || isNull();
  }
  bool isBoolean() const {
    return ctx != nullptr && JS_IsBool(val);
  }
  bool isTrue() const {
    return ctx != nullptr && JS_IsBool(val) && JS_ToBool(ctx, val) > 0;
  }
  bool isNumber() const {
    return ctx != nullptr && JS_IsNumber(val);
  }
  bool isString() const {
    return ctx != nullptr && JS_IsString(val);
  }
  bool isObject() const {
    return ctx != nullptr && JS_IsObject(val);
  }
  bool isArray() const {
    return ctx != nullptr && JS_IsArray(val);
  }
  bool isFunction() const {
    return ctx != nullptr && JS_IsFunction(ctx, val);
  }
  bool isPromise() const {
    return ctx != nullptr && JS_IsPromise(val);
  }

  kj::String toString(Lock& js) const;
  kj::String typeOf(Lock& js) const;
  JsRef<JsValue> addRef(Lock& js) const;

  template <typename T>
  kj::Maybe<T> tryCast() const;

 protected:
  JSContext* ctx = nullptr;
  JSValue val = JS_UNDEFINED;
};

class JsFunction: public JsValue {
 public:
  using JsValue::JsValue;

  template <typename... Args>
  JsValue call(Lock& js, const JsValue& receiver, Args&&... args) const;

  JsRef<JsFunction> addRef(Lock& js) const;
};

class JsString: public JsValue {
 public:
  using JsValue::JsValue;

  static JsString create(Lock& js, kj::ArrayPtr<const char> utf8);
  static JsString createUtf16(Lock& js, kj::ArrayPtr<const uint16_t> utf16);

  kj::String toString(Lock& js) const {
    return JsValue::toString(js);
  }

  JsRef<JsString> addRef(Lock& js) const;
};

class JsObject: public JsValue {
 public:
  using JsValue::JsValue;

  JsValue get(Lock& js, kj::StringPtr key) const;
  void set(Lock& js, kj::StringPtr key, const JsValue& value) const;
  bool has(Lock& js, kj::StringPtr key) const;
  JsRef<JsObject> addRef(Lock& js) const;
};

class JsArrayBuffer: public JsValue {
 public:
  using JsValue::JsValue;

  static JsArrayBuffer create(Lock& js, size_t byteLength);
  static JsArrayBuffer create(Lock& js, kj::ArrayPtr<const kj::byte> bytes);

  size_t size() const;
  kj::ArrayPtr<kj::byte> asArrayPtr();
  kj::ArrayPtr<const kj::byte> asArrayPtr() const;
  bool isResizable() const;

  JsRef<JsArrayBuffer> addRef(Lock& js) const;
};

class JsUint8Array: public JsValue {
 public:
  using JsValue::JsValue;

  static JsUint8Array create(Lock& js, size_t byteLength);
  static JsUint8Array create(Lock& js, kj::ArrayPtr<const kj::byte> bytes);

  size_t size() const;

  template <typename T = kj::byte>
  kj::ArrayPtr<T> asArrayPtr() {
    auto bytes = asBytePtr();
    return kj::arrayPtr(reinterpret_cast<T*>(bytes.begin()), bytes.size() / sizeof(T));
  }

  template <typename T = kj::byte>
  kj::ArrayPtr<const T> asArrayPtr() const {
    auto bytes = asBytePtrConst();
    return kj::arrayPtr(reinterpret_cast<const T*>(bytes.begin()), bytes.size() / sizeof(T));
  }

  JsUint8Array slice(Lock& js, size_t newLength) const;
  bool isResizable() const;

  JsRef<JsUint8Array> addRef(Lock& js) const;

 private:
  kj::ArrayPtr<kj::byte> asBytePtr();
  kj::ArrayPtr<const kj::byte> asBytePtrConst() const;
};

class JsBufferSource: public JsValue {
 public:
  using JsValue::JsValue;
  JsBufferSource(const JsUint8Array& arr): JsValue(arr.rawCtx(), arr.raw(), false) {}
  JsBufferSource(const JsArrayBuffer& ab): JsValue(ab.rawCtx(), ab.raw(), false) {}

  size_t size() const;
  kj::ArrayPtr<kj::byte> asArrayPtr();
  kj::ArrayPtr<const kj::byte> asArrayPtr() const;
  bool isResizable() const;

  JsRef<JsBufferSource> addRef(Lock& js) const;
};

// Heap-storable JS handle (upstream jsg::Value / V8Ref<v8::Value>).
class Value {
 public:
  Value() = default;
  Value(JSContext* ctx, JSValue v, bool takeOwnership = false)
      : rt(ctx ? JS_GetRuntime(ctx) : nullptr),
        val(takeOwnership ? v : (ctx ? JS_DupValue(ctx, v) : v)) {}

  Value(Value&& other) noexcept: rt(other.rt), val(other.val) {
    other.rt = nullptr;
    other.val = JS_UNDEFINED;
  }
  Value& operator=(Value&& other) noexcept {
    if (this != &other) {
      reset();
      rt = other.rt;
      val = other.val;
      other.rt = nullptr;
      other.val = JS_UNDEFINED;
    }
    return *this;
  }
  KJ_DISALLOW_COPY(Value);

  ~Value() noexcept {
    reset();
  }

  void reset() {
    if (rt != nullptr) {
      JS_FreeValueRT(rt, val);
      rt = nullptr;
      val = JS_UNDEFINED;
    }
  }

  Value addRef(Lock& js) const;
  JsValue getHandle(Lock& js) const;
  JSValue raw() const {
    return val;
  }
  bool isEmpty() const {
    return rt == nullptr;
  }

  void visitForGc(GcVisitor& visitor) const {
    visitor.markJsValue(val);
  }

 private:
  JSRuntime* rt = nullptr;
  JSValue val = JS_UNDEFINED;
};

inline void GcVisitor::visit(const Value& val) {
  val.visitForGc(*this);
}

inline void GcVisitor::visit(const JsValue& val) {
  markJsValue(val.raw());
}

template <typename T>
class JsRef {
 public:
  JsRef() = default;
  JsRef(Value v): inner(kj::mv(v)) {}
  JsRef(Lock& js, const T& handle);
  JsRef(JsRef&&) noexcept = default;
  JsRef& operator=(JsRef&&) noexcept = default;
  KJ_DISALLOW_COPY(JsRef);

  T getHandle(Lock& js) const {
    auto h = inner.getHandle(js);
    return T(h.rawCtx(), h.raw(), false);
  }
  JsRef addRef(Lock& js) const {
    return JsRef(inner.addRef(js));
  }
  JSValue raw() const {
    return inner.raw();
  }
  void visitForGc(GcVisitor& visitor) const {
    visitor.visit(inner);
  }

 private:
  Value inner;
};

template <typename T>
inline void GcVisitor::visit(const JsRef<T>& ref) {
  ref.visitForGc(*this);
}

// Identity-hashed QuickJS object reference (matching upstream HashableV8Ref<v8::Object>).
template <typename T>
class HashableV8Ref {
 public:
  HashableV8Ref() = default;
  explicit HashableV8Ref(Value v): inner(kj::mv(v)) {}
  HashableV8Ref(Lock& js, const JsValue& v);
  HashableV8Ref(Lock& js, JSValueConst v);
  HashableV8Ref(JSRuntime*, const JsValue& v);
  HashableV8Ref(HashableV8Ref&&) noexcept = default;
  HashableV8Ref& operator=(HashableV8Ref&&) noexcept = default;
  KJ_DISALLOW_COPY(HashableV8Ref);

  HashableV8Ref addRef(Lock& js) const {
    return HashableV8Ref(inner.addRef(js));
  }
  JsValue getHandle(Lock& js) const {
    return inner.getHandle(js);
  }
  JSValue raw() const {
    return inner.raw();
  }
  bool operator==(const HashableV8Ref& other) const {
    JSValue a = inner.raw();
    JSValue b = other.inner.raw();
    return JS_VALUE_GET_TAG(a) == JS_VALUE_GET_TAG(b) &&
        JS_VALUE_GET_PTR(a) == JS_VALUE_GET_PTR(b);
  }
  uint hashCode() const {
    return kj::hashCode(reinterpret_cast<uintptr_t>(JS_VALUE_GET_PTR(inner.raw())));
  }
  void visitForGc(GcVisitor& visitor) const {
    visitor.visit(inner);
  }

 private:
  Value inner;
};

template <typename T>
inline void GcVisitor::visit(const HashableV8Ref<T>& ref) {
  ref.visitForGc(*this);
}

template <typename T>
struct Identified {
  HashableV8Ref<v8::Object> identity;
  T unwrapped;
};

class SelfRef {
 public:
  SelfRef() = default;
  SelfRef(JSContext* ctx, JSValueConst v, bool takeOwnership = false)
      : inner(ctx, v, takeOwnership) {}
  SelfRef(SelfRef&&) noexcept = default;
  SelfRef& operator=(SelfRef&&) noexcept = default;
  KJ_DISALLOW_COPY(SelfRef);

  Value asValue(Lock& js) const {
    return inner.addRef(js);
  }
  void visitForGc(GcVisitor& visitor) const {
    visitor.visit(inner);
  }

 private:
  Value inner;
};

inline void GcVisitor::visit(const SelfRef& ref) {
  ref.visitForGc(*this);
}

template <typename T>
class PropertyReflection {
 public:
  PropertyReflection() = default;
  void init(Wrappable* o) { owner = o; }
  kj::Maybe<T> get(Lock& js, kj::StringPtr name) const;

 private:
  Wrappable* owner = nullptr;
};

// -----------------------------------------------------------------------------
// Optional, LenientOptional, Dict, Sequence, Unimplemented, NonCoercible
// -----------------------------------------------------------------------------

template <typename T>
class Optional: public kj::Maybe<T> {
 public:
  using kj::Maybe<T>::Maybe;
  Optional(kj::Maybe<T>&& other): kj::Maybe<T>(kj::mv(other)) {}
  Optional(const kj::Maybe<T>& other): kj::Maybe<T>(other) {}
  template <typename U>
    requires(!std::is_same_v<std::decay_t<U>, Optional> &&
        !std::is_same_v<std::decay_t<U>, kj::Maybe<T>> &&
        !std::is_same_v<std::decay_t<U>, kj::None> &&
        !std::is_same_v<std::decay_t<U>, decltype(nullptr)> &&
        std::is_convertible_v<U&&, T>)
  Optional(U&& val): kj::Maybe<T>(T(kj::fwd<U>(val))) {}
};

template <typename T>
class LenientOptional: public Optional<T> {
 public:
  using Optional<T>::Optional;
};

template <typename ValueType, typename KeyType = kj::String>
struct Dict {
  struct Field {
    KeyType name;
    ValueType value;
  };
  kj::Array<Field> fields;
};

template <typename T>
class Sequence: public kj::Array<T> {
 public:
  using kj::Array<T>::Array;
  Sequence(kj::Array<T>&& arr): kj::Array<T>(kj::mv(arr)) {}
};

struct Unimplemented {};

template <typename T>
struct NonCoercible {
  T value;
  operator T&() { return value; }
  operator const T&() const { return value; }
};

// -----------------------------------------------------------------------------
// Function<Ret(Args...)> & VisitableLambda
// -----------------------------------------------------------------------------

template <typename Fn>
class VisitableLambda {
 public:
  explicit VisitableLambda(Fn fn): fn(kj::mv(fn)) {}
  template <typename... Params>
  decltype(auto) operator()(Params&&... params) {
    return fn(kj::fwd<Params>(params)...);
  }
  void visitForGc(GcVisitor& visitor) {
    fn(visitor);
  }

 private:
  Fn fn;
};

template <typename... Params>
constexpr bool isGcVisitor() {
  return false;
}
template <>
constexpr bool isGcVisitor<GcVisitor&>() {
  return true;
}

#define JSG_VISITABLE_LAMBDA(CAPTURES, VISITS, ...)                                                \
  ::workerd::jsg::VisitableLambda([JSG_EXPAND CAPTURES](auto&&... params) mutable {                \
    if constexpr (::workerd::jsg::isGcVisitor<decltype(params)...>()) {                            \
      (params.visit VISITS, ...);                                                                  \
    } else {                                                                                       \
      return ([&] __VA_ARGS__)(kj::fwd<decltype(params)>(params)...);                              \
    }                                                                                              \
  })

template <typename Sig>
class Function;

template <typename Ret, typename... Args>
class Function<Ret(Args...)> {
 public:
  class NativeCallable: public kj::Refcounted {
   public:
    virtual ~NativeCallable() noexcept(false) = default;
    virtual Ret call(Lock& js, Args... args) = 0;
    virtual void visitForGc(GcVisitor& visitor) = 0;
  };

  template <typename Fn>
  class NativeCallableImpl final: public NativeCallable {
   public:
    explicit NativeCallableImpl(Fn fn): fn(kj::mv(fn)) {}
    Ret call(Lock& js, Args... args) override {
      return fn(js, kj::fwd<Args>(args)...);
    }
    void visitForGc(GcVisitor& visitor) override {
      if constexpr (requires(Fn& f, GcVisitor& v) { f.visitForGc(v); }) {
        fn.visitForGc(visitor);
      }
    }

   private:
    Fn fn;
  };

  Function() = default;
  explicit Function(Value fnVal): fn(kj::mv(fnVal)) {}
  explicit Function(kj::Own<NativeCallable> nativeCallable): native(kj::mv(nativeCallable)) {}

  template <typename Fn,
      typename = std::enable_if_t<
          !std::is_same_v<std::decay_t<Fn>, Function> &&
          !std::is_same_v<std::decay_t<Fn>, Value> &&
          !std::is_same_v<std::decay_t<Fn>, kj::Own<NativeCallable>> &&
          std::is_invocable_r_v<Ret, Fn&, Lock&, Args...>>>
  Function(Fn&& functor)
      : native(kj::refcounted<NativeCallableImpl<std::decay_t<Fn>>>(kj::fwd<Fn>(functor))) {}

  Function(Function&&) noexcept = default;
  Function& operator=(Function&&) noexcept = default;
  KJ_DISALLOW_COPY(Function);

  Function addRef(Lock& js) const {
    KJ_IF_SOME(n, native) {
      return Function(kj::addRef(*const_cast<NativeCallable*>(n.get())));
    }
    Function copy(fn.addRef(js));
    if (!receiver.isEmpty()) {
      copy.receiver = receiver.addRef(js);
    }
    return copy;
  }

  void setReceiver(Value r) {
    receiver = kj::mv(r);
  }

  kj::Maybe<JsValue> tryGetHandle(Lock& js) const {
    if (native != kj::none || fn.isEmpty()) return kj::none;
    return fn.getHandle(js);
  }
  kj::Maybe<JsValue> tryGetHandle(JSRuntime*) const;

  Ret operator()(Lock& js, Args... args) const;

  void visitForGc(GcVisitor& visitor) const {
    KJ_IF_SOME(n, native) {
      const_cast<NativeCallable*>(n.get())->visitForGc(visitor);
    } else {
      visitor.visit(fn);
      visitor.visit(receiver);
    }
  }

 private:
  Value fn;
  Value receiver;
  kj::Maybe<kj::Own<NativeCallable>> native;
};

template <typename Sig>
void GcVisitor::visit(const Function<Sig>& fn) {
  fn.visitForGc(*this);
}

// -----------------------------------------------------------------------------
// Promise<T> (QuickJS JS Promise <-> C++ jsg::Promise<T>)
// -----------------------------------------------------------------------------

template <typename T>
class Promise {
 public:
  class Resolver {
   public:
    Resolver() = default;
    Resolver(Value resolveFn, Value rejectFn)
        : resolveFn(kj::mv(resolveFn)),
          rejectFn(kj::mv(rejectFn)) {}
    Resolver(Resolver&&) noexcept = default;
    Resolver& operator=(Resolver&&) noexcept = default;
    KJ_DISALLOW_COPY(Resolver);

    template <typename U = T>
    void resolve(Lock& js, U value) requires(!std::is_void_v<T>);
    void resolve(Lock& js) requires(std::is_void_v<T>);
    void reject(Lock& js, JsValue reason);
    void reject(Lock& js, kj::Exception exception);

    void visitForGc(GcVisitor& visitor) const {
      visitor.visit(resolveFn, rejectFn);
    }

   private:
    Value resolveFn;
    Value rejectFn;
  };

  Promise() = default;
  explicit Promise(Value promiseVal): inner(kj::mv(promiseVal)) {}
  Promise(Promise&&) noexcept = default;
  Promise& operator=(Promise&&) noexcept = default;
  KJ_DISALLOW_COPY(Promise);

  JsValue getHandle(Lock& js) const {
    return inner.getHandle(js);
  }

  JSValue raw() const {
    return inner.raw();
  }

  void markAsHandled(Lock&) {}

  // Synchronously drains microtasks and extracts the resolved value (or throws on rejection).
  // Used for synchronous/single-turn resolution in M1; full async callback chaining below.
  T awaitSync(Lock& js);

  void visitForGc(GcVisitor& visitor) const {
    visitor.visit(inner);
  }

 private:
  Value inner;
};

template <typename T>
void GcVisitor::visit(const Promise<T>& p) {
  p.visitForGc(*this);
}

template <typename T>
struct PromiseResolverPair {
  Promise<T> promise;
  typename Promise<T>::Resolver resolver;
};

// -----------------------------------------------------------------------------
// IsolateBase, JsContext, Lock
// -----------------------------------------------------------------------------

struct RegisteredClass {
  JSClassID classId = 0;
  JSValue proto = JS_UNDEFINED;
  JSValue ctor = JS_UNDEFINED;
  kj::String name;
};

class IsolateBase {
 public:
  explicit IsolateBase(size_t memoryLimitBytes = 512 * 1024, size_t maxStackBytes = 16 * 1024);
  virtual ~IsolateBase() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(IsolateBase);

  JSRuntime* getRuntime() const {
    return rt;
  }
  JSContext* getDefaultContext() const {
    return defaultCtx;
  }

  // Class registry (maps C++ std::type_index -> QuickJS JSClassID + prototype + constructor)
  RegisteredClass& getOrCreateClass(std::type_index type, kj::StringPtr name);
  kj::Maybe<RegisteredClass&> findClass(std::type_index type);
  Wrappable* tryGetWrappable(JSValueConst val) const;
  void registerGlobalClass(JSContext* ctx, std::type_index type, kj::StringPtr name);

  // Creates a JS function backed by a C++ lambda; the lambda is freed when the JS function is GC'd.
  JSValue makeNativeCallback(
      JSContext* ctx, kj::Function<JSValue(Lock&, int, JSValueConst*)> fn);

  void drainMicrotasks();

  // Compatibility configuration hooks (matching upstream configureJsgIsolate)
  void setCaptureThrowsAsRejections(bool v) { captureThrowsAsRejections = v; }
  void setToStringTag() {}
  void setImmutablePrototype() {}
  void setSpecCompliantPropertyAttributes() {}
  void setNodeJsCompatEnabled() {}
  void setNodeJsProcessV2Enabled() {}
  void setRequireReturnsDefaultExportEnabled() {}
  void setThrowOnUnrecognizedImportAssertion() {}
  void disableTopLevelAwait() {}
  void setUsingEnhancedErrorSerialization() {}
  void setUsingFastJsgStruct() {}
  void setWasmEsmIntegrationBuiltinsEnabled() {}
  void setWasmSourceUrlSupportEnabled() {}

  void setContextFeatureFlagsPtr(const void* ptr) { featureFlagsPtr = ptr; }
  const void* getContextFeatureFlagsPtr() const { return featureFlagsPtr; }

  void setEmbedderOwner(void* ptr) { embedderOwner = ptr; }
  void* getEmbedderOwner() const { return embedderOwner; }

  using KjVoidPromiseBridge = Promise<void> (*)(Lock&, kj::Promise<void>);
  void setKjVoidPromiseBridge(KjVoidPromiseBridge fn) { kjVoidPromiseBridge = fn; }
  KjVoidPromiseBridge getKjVoidPromiseBridge() const { return kjVoidPromiseBridge; }

  // Monotonic CPU execution deadline via QuickJS JS_SetInterruptHandler.
  // Passing 0 disables the deadline.
  void setExecutionDeadlineMs(uint64_t timeoutMs);
  void clearExecutionDeadline();
  bool wasInterrupted() const { return executionInterrupted; }

  class ExecutionDeadlineScope final {
   public:
    ExecutionDeadlineScope(IsolateBase& isolate, uint64_t timeoutMs);
    ~ExecutionDeadlineScope() noexcept;
    KJ_DISALLOW_COPY_AND_MOVE(ExecutionDeadlineScope);

   private:
    IsolateBase& isolate;
    uint64_t prevDeadlineUs = 0;
  };

 protected:
  static int quickJsInterruptHandler(JSContext* ctx, void* opaque);
  static uint64_t monotonicNowUs();

  JSRuntime* rt = nullptr;
  JSContext* defaultCtx = nullptr;
  JSClassID nativeClosureClassId = 0;
  kj::HashMap<size_t, kj::Own<RegisteredClass>> classes;
  kj::HashSet<JSClassID> wrappableClassIds;
  bool captureThrowsAsRejections = true;
  const void* featureFlagsPtr = nullptr;
  void* embedderOwner = nullptr;
  KjVoidPromiseBridge kjVoidPromiseBridge = nullptr;
  uint64_t executionDeadlineUs = 0;
  bool executionInterrupted = false;
};

template <typename GlobalScope>
class JsContext {
 public:
  JsContext() = default;
  JsContext(JSContext* ctx, Ref<GlobalScope> global)
      : ctx(ctx),
        global(kj::mv(global)) {}

  JSContext* getRawContext() const {
    return ctx;
  }
  GlobalScope& getObject() const {
    return *global;
  }
  Ref<GlobalScope> getRef() const {
    return global.addRef();
  }

 private:
  JSContext* ctx = nullptr;
  Ref<GlobalScope> global;
};

class Lock {
 public:
  Lock(IsolateBase& isolate, JSContext* ctx);
  ~Lock() noexcept;
  KJ_DISALLOW_COPY_AND_MOVE(Lock);

  // Compatibility handle passed to helpers like jsg::SandboxedBytes(js.v8Isolate, ...).
  JSRuntime* const v8Isolate;

  static Lock& from(JSContext* ctx);
  static Lock& current() {
    return from(nullptr);
  }

  template <typename Fn>
  decltype(auto) withinHandleScope(Fn&& fn) {
    return fn();
  }

  void logWarning(kj::StringPtr msg);
  void reportError(const JsValue& exception);
  kj::Exception exceptionToKj(const JsValue& val);
  JsRef<JsValue> exceptionToJsValue(kj::Exception&& e);
  [[noreturn]] void throwException(const JsValue& val);
  [[noreturn]] void throwException(kj::Exception&& e);
  ExternalMemoryAdjustment getExternalMemoryAdjustment(size_t) {
    return {};
  }
  JsValue domException(kj::StringPtr message, kj::StringPtr name);
  void installDomException();

  template <typename T>
  kj::Maybe<TypeHandler<T>> tryGetTypeHandler() {
    return TypeHandler<T>{};
  }

  IsolateBase& getIsolate() const {
    return isolate;
  }
  JSContext* getContext() const {
    return ctx;
  }
  JSRuntime* getRuntime() const {
    return isolate.getRuntime();
  }

  template <typename T, typename... Args>
  Ref<T> alloc(Args&&... args) {
    return jsg::alloc<T>(kj::fwd<Args>(args)...);
  }

  JsValue undefined() {
    return JsValue(ctx, JS_UNDEFINED, true);
  }
  JsValue null() {
    return JsValue(ctx, JS_NULL, true);
  }
  JsValue boolean(bool v) {
    return JsValue(ctx, JS_NewBool(ctx, v), true);
  }
  JsValue num(double v) {
    return JsValue(ctx, JS_NewFloat64(ctx, v), true);
  }
  JsString str() {
    return JsString(ctx, JS_NewStringLen(ctx, "", 0), true);
  }
  JsString str(kj::StringPtr s) {
    return JsString(ctx, JS_NewStringLen(ctx, s.begin(), s.size()), true);
  }
  JsString str(kj::ArrayPtr<const char> s) {
    return JsString(ctx, JS_NewStringLen(ctx, s.begin(), s.size()), true);
  }
  JsString str(kj::ArrayPtr<const uint16_t> s) {
    return JsString(ctx, JS_NewStringUTF16(ctx, s.begin(), s.size()), true);
  }
  JsString strIntern(kj::StringPtr s) {
    return str(s);
  }
  JsObject obj() {
    return JsObject(ctx, JS_NewObject(ctx), true);
  }
  JsObject getGlobal() {
    return JsObject(ctx, JS_GetGlobalObject(ctx), true);
  }

  void drainMicrotasks() {
    isolate.drainMicrotasks();
  }

  JsValue makeNativeCallback(kj::Function<JSValue(Lock&, int, JSValueConst*)> fn) {
    return JsValue(ctx, isolate.makeNativeCallback(ctx, kj::mv(fn)), true);
  }

  // Enqueues a JS callable onto QuickJS's native microtask job queue (for queueMicrotask).
  void enqueueMicrotask(const JsValue& callback);

  template <typename T>
  PromiseResolverPair<T> newPromiseAndResolver();

  template <typename T>
  Promise<T> resolvedPromise(T value) requires(!std::is_void_v<T>);

  Promise<void> resolvedPromise();

  template <typename T>
  Promise<T> rejectedPromise(JsValue reason);

  // Compile and evaluate an ES module, returning its module namespace object.
  JsObject evalModule(kj::StringPtr code, kj::StringPtr filename);

  // Compile an ES module without evaluating it (syntax validation only).
  void compileModuleSyntaxCheck(kj::StringPtr code, kj::StringPtr filename);

  // Evaluate a classic script, returning its result.
  JsValue evalScript(kj::StringPtr code, kj::StringPtr filename);

  // Install a global `console.log`/`error`/`warn`/`info` bridging to printf/ESP_LOG.
  void installConsole();

  // JSON helpers
  JsValue jsonParse(kj::StringPtr json);
  kj::String jsonStringify(const JsValue& val);

  // Typed array / ArrayBuffer constructors
  JsValue arrayBuffer(kj::ArrayPtr<const kj::byte> bytes);
  JsValue uint8Array(kj::ArrayPtr<const kj::byte> bytes);

  // Compatibility helpers matching upstream js.v8Ref<v8::Value>(jsValue) and js.v8Ref(jsValue).
  template <typename T = v8::Value>
  Value v8Ref(const JsValue& v) {
    return Value(ctx, v.raw(), false);
  }

  // Compatibility configuration hooks forwarded to IsolateBase (used by configureJsgIsolate)
  void setCaptureThrowsAsRejections(bool v) { isolate.setCaptureThrowsAsRejections(v); }
  void setToStringTag() { isolate.setToStringTag(); }
  void setImmutablePrototype() { isolate.setImmutablePrototype(); }
  void setSpecCompliantPropertyAttributes() { isolate.setSpecCompliantPropertyAttributes(); }
  void setNodeJsCompatEnabled() { isolate.setNodeJsCompatEnabled(); }
  void setNodeJsProcessV2Enabled() { isolate.setNodeJsProcessV2Enabled(); }
  void setRequireReturnsDefaultExportEnabled() { isolate.setRequireReturnsDefaultExportEnabled(); }
  void setThrowOnUnrecognizedImportAssertion() { isolate.setThrowOnUnrecognizedImportAssertion(); }
  void disableTopLevelAwait() { isolate.disableTopLevelAwait(); }
  void setUsingEnhancedErrorSerialization() { isolate.setUsingEnhancedErrorSerialization(); }
  void setUsingFastJsgStruct() { isolate.setUsingFastJsgStruct(); }
  void setWasmEsmIntegrationBuiltinsEnabled() { isolate.setWasmEsmIntegrationBuiltinsEnabled(); }
  void setWasmSourceUrlSupportEnabled() { isolate.setWasmSourceUrlSupportEnabled(); }

  template <typename Func, typename ErrorHandler>
  auto tryCatch(Func&& func, ErrorHandler&& errorHandler) {
    try {
      return func();
    } catch (JsExceptionThrown&) {
      JSValue exc = JS_GetException(ctx);
      return errorHandler(Value(ctx, exc, true));
    } catch (kj::Exception& e) {
      kjExceptionToQuickJs(ctx, kj::mv(e));
      JSValue exc = JS_GetException(ctx);
      return errorHandler(Value(ctx, exc, true));
    }
  }

 private:
  IsolateBase& isolate;
  JSContext* ctx;
  Lock* prevLock = nullptr;
};

template <typename T>
inline JsRef<T>::JsRef(Lock& js, const T& handle)
    : inner(js.getContext(), handle.raw(), false) {}

inline JsRef<JsValue> JsValue::addRef(Lock& js) const {
  return JsRef<JsValue>(Value(js.getContext(), val, false));
}
inline JsRef<JsFunction> JsFunction::addRef(Lock& js) const {
  return JsRef<JsFunction>(Value(js.getContext(), val, false));
}
inline JsRef<JsString> JsString::addRef(Lock& js) const {
  return JsRef<JsString>(Value(js.getContext(), val, false));
}
inline JsRef<JsObject> JsObject::addRef(Lock& js) const {
  return JsRef<JsObject>(Value(js.getContext(), val, false));
}
inline JsRef<JsArrayBuffer> JsArrayBuffer::addRef(Lock& js) const {
  return JsRef<JsArrayBuffer>(Value(js.getContext(), val, false));
}
inline JsRef<JsUint8Array> JsUint8Array::addRef(Lock& js) const {
  return JsRef<JsUint8Array>(Value(js.getContext(), val, false));
}
inline JsRef<JsBufferSource> JsBufferSource::addRef(Lock& js) const {
  return JsRef<JsBufferSource>(Value(js.getContext(), val, false));
}

template <typename T>
inline HashableV8Ref<T>::HashableV8Ref(Lock& js, const JsValue& v)
    : inner(js.getContext(), v.raw(), false) {}

template <typename T>
inline HashableV8Ref<T>::HashableV8Ref(Lock& js, JSValueConst v)
    : inner(js.getContext(), v, false) {}

template <typename T>
inline HashableV8Ref<T>::HashableV8Ref(JSRuntime*, const JsValue& v)
    : inner(Lock::current().getContext(), v.raw(), false) {}

template <typename Ret, typename... Args>
inline kj::Maybe<JsValue> Function<Ret(Args...)>::tryGetHandle(JSRuntime*) const {
  return tryGetHandle(Lock::current());
}

template <typename T>
inline kj::Maybe<T> JsValue::tryCast() const {
  if constexpr (std::is_same_v<T, JsFunction>) {
    if (isFunction()) return JsFunction(ctx, val, false);
    return kj::none;
  } else if constexpr (std::is_same_v<T, JsObject>) {
    if (isObject()) return JsObject(ctx, val, false);
    return kj::none;
  } else if constexpr (std::is_same_v<T, JsString>) {
    if (isString()) return JsString(ctx, val, false);
    return kj::none;
  } else {
    return kj::none;
  }
}

template <typename... Args>
inline JsValue JsFunction::call(Lock& js, const JsValue& receiver, Args&&... args) const {
  JSContext* c = js.getContext();
  JSValue jsArgs[sizeof...(Args) + 1];
  size_t idx = 0;
  ((jsArgs[idx++] = args.dup(c)), ...);
  JSValue res = JS_Call(c, val, receiver.raw(), static_cast<int>(sizeof...(Args)), jsArgs);
  for (size_t i = 0; i < sizeof...(Args); ++i) {
    JS_FreeValue(c, jsArgs[i]);
  }
  if (JS_IsException(res)) {
    throw JsExceptionThrown();
  }
  return JsValue(c, res, true);
}

// -----------------------------------------------------------------------------
// Converter<T>: compile-time C++ <-> QuickJS type conversions
// -----------------------------------------------------------------------------

template <typename T, typename Enable = void>
struct Converter;

template <typename T>
JSValue toQuickJs(Lock& js, T&& val) {
  return Converter<std::decay_t<T>>::wrap(js, kj::fwd<T>(val));
}

template <typename T>
T fromQuickJs(Lock& js, JSValueConst val) {
  return Converter<std::decay_t<T>>::unwrap(js, val);
}

template <typename T>
kj::Maybe<T> tryFromQuickJs(Lock& js, JSValueConst val) {
  return Converter<std::decay_t<T>>::tryUnwrap(js, val);
}

// TypeHandler<T> for manual conversions in JSG methods
template <typename T>
class TypeHandler {
 public:
  JsValue wrap(Lock& js, T value) const {
    return JsValue(js.getContext(), toQuickJs(js, kj::mv(value)), true);
  }
  kj::Maybe<T> tryUnwrap(Lock& js, JSValueConst val) const {
    return tryFromQuickJs<T>(js, val);
  }
  kj::Maybe<T> tryUnwrap(Lock& js, const JsValue& val) const {
    return tryFromQuickJs<T>(js, val.raw());
  }
};

template <typename T>
inline kj::Maybe<T> PropertyReflection<T>::get(Lock& js, kj::StringPtr name) const {
  if (owner == nullptr) return kj::none;
  JSContext* ctx = js.getContext();
  JSValue wrapper = owner->tryGetQuickJsWrapper(ctx);
  if (JS_IsUndefined(wrapper)) return kj::none;
  auto keyZ = kj::str(name);
  JSValue prop = JS_GetPropertyStr(ctx, wrapper, keyZ.cStr());
  JS_FreeValue(ctx, wrapper);
  if (JS_IsException(prop)) {
    throw JsExceptionThrown();
  }
  if (JS_IsUndefined(prop) || JS_IsNull(prop)) {
    JS_FreeValue(ctx, prop);
    return kj::none;
  }
  auto res = tryFromQuickJs<T>(js, prop);
  JS_FreeValue(ctx, prop);
  return res;
}

// --- Primitives ---

template <>
struct Converter<bool> {
  static JSValue wrap(Lock& js, bool v) {
    return JS_NewBool(js.getContext(), v);
  }
  static kj::Maybe<bool> tryUnwrap(Lock& js, JSValueConst v) {
    int r = JS_ToBool(js.getContext(), v);
    if (r < 0) return kj::none;
    return r != 0;
  }
  static bool unwrap(Lock& js, JSValueConst v) {
    int r = JS_ToBool(js.getContext(), v);
    if (r < 0) throw JsExceptionThrown();
    return r != 0;
  }
};

template <typename Int>
struct Converter<Int, std::enable_if_t<std::is_integral_v<Int> && !std::is_same_v<Int, bool>>> {
  static JSValue wrap(Lock& js, Int v) {
    if constexpr (sizeof(Int) <= 4 && std::is_signed_v<Int>) {
      return JS_NewInt32(js.getContext(), static_cast<int32_t>(v));
    } else if constexpr (sizeof(Int) <= 4 && std::is_unsigned_v<Int>) {
      return JS_NewUint32(js.getContext(), static_cast<uint32_t>(v));
    } else {
      return JS_NewInt64(js.getContext(), static_cast<int64_t>(v));
    }
  }
  static kj::Maybe<Int> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsNumber(v)) return kj::none;
    double d = 0;
    if (JS_ToFloat64(js.getContext(), &d, v) < 0) return kj::none;
    return static_cast<Int>(d);
  }
  static Int unwrap(Lock& js, JSValueConst v) {
    double d = 0;
    if (JS_ToFloat64(js.getContext(), &d, v) < 0) throw JsExceptionThrown();
    return static_cast<Int>(d);
  }
};

template <typename E>
struct Converter<E, std::enable_if_t<std::is_enum_v<E>>> {
  static JSValue wrap(Lock& js, E v) {
    return Converter<std::underlying_type_t<E>>::wrap(js, static_cast<std::underlying_type_t<E>>(v));
  }
};

template <typename Flt>
struct Converter<Flt, std::enable_if_t<std::is_floating_point_v<Flt>>> {
  static JSValue wrap(Lock& js, Flt v) {
    return JS_NewFloat64(js.getContext(), static_cast<double>(v));
  }
  static kj::Maybe<Flt> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsNumber(v)) return kj::none;
    double d = 0;
    if (JS_ToFloat64(js.getContext(), &d, v) < 0) return kj::none;
    return static_cast<Flt>(d);
  }
  static Flt unwrap(Lock& js, JSValueConst v) {
    double d = 0;
    if (JS_ToFloat64(js.getContext(), &d, v) < 0) throw JsExceptionThrown();
    return static_cast<Flt>(d);
  }
};

// --- Strings ---

template <>
struct Converter<kj::String> {
  static JSValue wrap(Lock& js, kj::StringPtr s) {
    return JS_NewStringLen(js.getContext(), s.begin(), s.size());
  }
  static kj::Maybe<kj::String> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsString(v)) return kj::none;
    size_t len = 0;
    const char* p = JS_ToCStringLen(js.getContext(), &len, v);
    if (p == nullptr) return kj::none;
    auto out = kj::heapString(p, len);
    JS_FreeCString(js.getContext(), p);
    return out;
  }
  static kj::String unwrap(Lock& js, JSValueConst v) {
    size_t len = 0;
    const char* p = JS_ToCStringLen(js.getContext(), &len, v);
    if (p == nullptr) throw JsExceptionThrown();
    auto out = kj::heapString(p, len);
    JS_FreeCString(js.getContext(), p);
    return out;
  }
};

template <>
struct Converter<kj::StringPtr> {
  static JSValue wrap(Lock& js, kj::StringPtr s) {
    return JS_NewStringLen(js.getContext(), s.begin(), s.size());
  }
};

template <>
struct Converter<kj::ArrayPtr<const char>> {
  static JSValue wrap(Lock& js, kj::ArrayPtr<const char> s) {
    return JS_NewStringLen(js.getContext(), s.begin(), s.size());
  }
};

template <>
struct Converter<kj::Array<const char>> {
  static JSValue wrap(Lock& js, kj::ArrayPtr<const char> s) {
    return JS_NewStringLen(js.getContext(), s.begin(), s.size());
  }
};

template <>
struct Converter<USVString> {
  static JSValue wrap(Lock& js, const USVString& s) {
    return JS_NewStringLen(js.getContext(), s.begin(), s.size());
  }
  static kj::Maybe<USVString> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsString(v)) return kj::none;
    return unwrap(js, v);
  }
  static USVString unwrap(Lock& js, JSValueConst v);
};

// --- Raw JS handles ---

template <>
struct Converter<JsValue> {
  static JSValue wrap(Lock& js, const JsValue& v) {
    return v.dup(js.getContext());
  }
  static kj::Maybe<JsValue> tryUnwrap(Lock& js, JSValueConst v) {
    return JsValue(js.getContext(), v, false);
  }
  static JsValue unwrap(Lock& js, JSValueConst v) {
    return JsValue(js.getContext(), v, false);
  }
};

template <>
struct Converter<JsString> {
  static JSValue wrap(Lock& js, const JsString& v) {
    return v.dup(js.getContext());
  }
  static kj::Maybe<JsString> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsString(v)) return kj::none;
    return JsString(js.getContext(), v, false);
  }
  static JsString unwrap(Lock& js, JSValueConst v) {
    JSValue s = JS_ToString(js.getContext(), v);
    if (JS_IsException(s)) throw JsExceptionThrown();
    return JsString(js.getContext(), s, true);
  }
};

template <>
struct Converter<JsFunction> {
  static JSValue wrap(Lock& js, const JsFunction& v) {
    return v.dup(js.getContext());
  }
  static kj::Maybe<JsFunction> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsFunction(js.getContext(), v)) return kj::none;
    return JsFunction(js.getContext(), v, false);
  }
  static JsFunction unwrap(Lock& js, JSValueConst v) {
    if (!JS_IsFunction(js.getContext(), v)) throwJsTypeError(js.getContext(), "Expected function");
    return JsFunction(js.getContext(), v, false);
  }
};

template <typename T>
struct Converter<HashableV8Ref<T>> {
  static JSValue wrap(Lock& js, const HashableV8Ref<T>& v) {
    return JS_DupValue(js.getContext(), v.raw());
  }
  static kj::Maybe<HashableV8Ref<T>> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsObject(v)) return kj::none;
    return HashableV8Ref<T>(js, v);
  }
  static HashableV8Ref<T> unwrap(Lock& js, JSValueConst v) {
    if (!JS_IsObject(v)) throwJsTypeError(js.getContext(), "Expected object");
    return HashableV8Ref<T>(js, v);
  }
};

template <typename T>
struct Converter<Identified<T>> {
  static kj::Maybe<Identified<T>> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsObject(v)) return kj::none;
    KJ_IF_SOME(unwrapped, tryFromQuickJs<T>(js, v)) {
      return Identified<T>{HashableV8Ref<v8::Object>(js, v), kj::mv(unwrapped)};
    }
    return kj::none;
  }
  static Identified<T> unwrap(Lock& js, JSValueConst v) {
    if (!JS_IsObject(v)) throwJsTypeError(js.getContext(), "Expected object");
    return Identified<T>{HashableV8Ref<v8::Object>(js, v), fromQuickJs<T>(js, v)};
  }
};

template <>
struct Converter<JsObject> {
  static JSValue wrap(Lock& js, const JsObject& v) {
    return v.dup(js.getContext());
  }
  static kj::Maybe<JsObject> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsObject(v)) return kj::none;
    return JsObject(js.getContext(), v, false);
  }
  static JsObject unwrap(Lock& js, JSValueConst v) {
    if (!JS_IsObject(v)) throwJsTypeError(js.getContext(), "Expected object");
    return JsObject(js.getContext(), v, false);
  }
};

template <>
struct Converter<JsArrayBuffer> {
  static JSValue wrap(Lock& js, const JsArrayBuffer& v) {
    return v.dup(js.getContext());
  }
  static kj::Maybe<JsArrayBuffer> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsArrayBuffer(v)) return kj::none;
    return JsArrayBuffer(js.getContext(), v, false);
  }
  static JsArrayBuffer unwrap(Lock& js, JSValueConst v) {
    if (!JS_IsArrayBuffer(v)) throwJsTypeError(js.getContext(), "Expected ArrayBuffer");
    return JsArrayBuffer(js.getContext(), v, false);
  }
};

template <>
struct Converter<JsUint8Array> {
  static JSValue wrap(Lock& js, const JsUint8Array& v) {
    return v.dup(js.getContext());
  }
  static kj::Maybe<JsUint8Array> tryUnwrap(Lock& js, JSValueConst v) {
    if (JS_GetTypedArrayType(v) != JS_TYPED_ARRAY_UINT8) return kj::none;
    return JsUint8Array(js.getContext(), v, false);
  }
  static JsUint8Array unwrap(Lock& js, JSValueConst v) {
    if (JS_GetTypedArrayType(v) != JS_TYPED_ARRAY_UINT8) {
      throwJsTypeError(js.getContext(), "Expected Uint8Array");
    }
    return JsUint8Array(js.getContext(), v, false);
  }
};

template <>
struct Converter<JsBufferSource> {
  static JSValue wrap(Lock& js, const JsBufferSource& v) {
    return v.dup(js.getContext());
  }
  static kj::Maybe<JsBufferSource> tryUnwrap(Lock& js, JSValueConst v) {
    if (JS_IsArrayBuffer(v) || JS_GetTypedArrayType(v) >= 0 || JS_IsDataView(v)) {
      return JsBufferSource(js.getContext(), v, false);
    }
    return kj::none;
  }
  static JsBufferSource unwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(res, tryUnwrap(js, v)) {
      return kj::mv(res);
    }
    throwJsTypeError(js.getContext(), "Expected ArrayBuffer or ArrayBufferView");
  }
};

template <typename T>
struct Converter<JsRef<T>> {
  static JSValue wrap(Lock& js, const JsRef<T>& v) {
    return JS_DupValue(js.getContext(), v.raw());
  }
  static kj::Maybe<JsRef<T>> tryUnwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(handle, Converter<T>::tryUnwrap(js, v)) {
      return JsRef<T>(Value(js.getContext(), handle.raw(), false));
    }
    return kj::none;
  }
  static JsRef<T> unwrap(Lock& js, JSValueConst v) {
    auto handle = Converter<T>::unwrap(js, v);
    return JsRef<T>(Value(js.getContext(), handle.raw(), false));
  }
};

template <>
struct Converter<Value> {
  static JSValue wrap(Lock& js, const Value& v) {
    return JS_DupValue(js.getContext(), v.raw());
  }
  static kj::Maybe<Value> tryUnwrap(Lock& js, JSValueConst v) {
    return Value(js.getContext(), v, false);
  }
  static Value unwrap(Lock& js, JSValueConst v) {
    return Value(js.getContext(), v, false);
  }
};

// --- Byte Arrays (ArrayBuffer / Uint8Array) ---

template <>
struct Converter<kj::Array<kj::byte>> {
  static JSValue wrap(Lock& js, kj::ArrayPtr<const kj::byte> bytes) {
    return JS_NewArrayBufferCopy(js.getContext(), bytes.begin(), bytes.size());
  }
  static kj::Maybe<kj::Array<kj::byte>> tryUnwrap(Lock& js, JSValueConst v) {
    size_t size = 0;
    uint8_t* ptr = JS_GetArrayBuffer(js.getContext(), &size, v);
    if (ptr != nullptr) {
      auto out = kj::heapArray<kj::byte>(size);
      if (size > 0) std::memcpy(out.begin(), ptr, size);
      return out;
    }
    size_t offset = 0, byteLen = 0, bpe = 0;
    JSValue ab = JS_GetTypedArrayBuffer(js.getContext(), v, &offset, &byteLen, &bpe);
    if (!JS_IsException(ab)) {
      uint8_t* abPtr = JS_GetArrayBuffer(js.getContext(), &size, ab);
      auto out = kj::heapArray<kj::byte>(byteLen);
      if (abPtr != nullptr && byteLen > 0) std::memcpy(out.begin(), abPtr + offset, byteLen);
      JS_FreeValue(js.getContext(), ab);
      return out;
    }
    JSValue ignored = JS_GetException(js.getContext());
    JS_FreeValue(js.getContext(), ignored);
    return kj::none;
  }
  static kj::Array<kj::byte> unwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(res, tryUnwrap(js, v)) {
      return kj::mv(res);
    }
    throwJsTypeError(js.getContext(), "Expected ArrayBuffer or TypedArray");
  }
};

// --- Maybe<T> & Optional<T> ---

template <typename T>
struct Converter<kj::Maybe<T>> {
  static JSValue wrap(Lock& js, kj::Maybe<T> v) {
    KJ_IF_SOME(inner, v) {
      return toQuickJs(js, kj::mv(inner));
    }
    return JS_NULL;
  }
  static kj::Maybe<kj::Maybe<T>> tryUnwrap(Lock& js, JSValueConst v) {
    if (JS_IsNull(v) || JS_IsUndefined(v)) return kj::Maybe<T>(kj::none);
    KJ_IF_SOME(inner, tryFromQuickJs<T>(js, v)) {
      return kj::Maybe<T>(kj::mv(inner));
    }
    return kj::none;
  }
  static kj::Maybe<T> unwrap(Lock& js, JSValueConst v) {
    if (JS_IsNull(v) || JS_IsUndefined(v)) return kj::none;
    return fromQuickJs<T>(js, v);
  }
};

template <typename T>
struct Converter<Optional<T>> {
  static JSValue wrap(Lock& js, Optional<T> v) {
    KJ_IF_SOME(inner, v) {
      return toQuickJs(js, kj::mv(inner));
    }
    return JS_UNDEFINED;
  }
  static kj::Maybe<Optional<T>> tryUnwrap(Lock& js, JSValueConst v) {
    if (JS_IsUndefined(v)) return Optional<T>(kj::none);
    KJ_IF_SOME(inner, tryFromQuickJs<T>(js, v)) {
      return Optional<T>(kj::mv(inner));
    }
    return kj::none;
  }
  static Optional<T> unwrap(Lock& js, JSValueConst v) {
    if (JS_IsUndefined(v)) return kj::none;
    return Optional<T>(fromQuickJs<T>(js, v));
  }
};

template <typename T>
struct Converter<LenientOptional<T>> {
  static JSValue wrap(Lock& js, LenientOptional<T> v) {
    KJ_IF_SOME(inner, v) {
      return toQuickJs(js, kj::mv(inner));
    }
    return JS_UNDEFINED;
  }
  static LenientOptional<T> unwrap(Lock& js, JSValueConst v) {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return kj::none;
    KJ_IF_SOME(inner, tryFromQuickJs<T>(js, v)) {
      return LenientOptional<T>(kj::mv(inner));
    }
    return kj::none;
  }
};

// --- kj::Array<T> & Sequence<T> ---

template <typename T>
struct Converter<kj::Array<T>, std::enable_if_t<!std::is_same_v<T, kj::byte>>> {
  static JSValue wrap(Lock& js, const kj::Array<T>& arr) {
    JSContext* ctx = js.getContext();
    JSValue jsArr = JS_NewArray(ctx);
    if (JS_IsException(jsArr)) throw JsExceptionThrown();
    for (uint32_t i = 0; i < arr.size(); ++i) {
      JSValue elem = toQuickJs(js, arr[i]);
      if (JS_IsException(elem)) {
        JS_FreeValue(ctx, jsArr);
        throw JsExceptionThrown();
      }
      JS_SetPropertyUint32(ctx, jsArr, i, elem);
    }
    return jsArr;
  }
  static kj::Maybe<kj::Array<T>> tryUnwrap(Lock& js, JSValueConst v) {
    JSContext* ctx = js.getContext();
    if (!JS_IsArray(v)) return kj::none;
    int64_t len = 0;
    if (JS_GetLength(ctx, v, &len) < 0) return kj::none;
    auto builder = kj::heapArrayBuilder<T>(static_cast<size_t>(len));
    for (int64_t i = 0; i < len; ++i) {
      JSValue elem = JS_GetPropertyInt64(ctx, v, i);
      if (JS_IsException(elem)) return kj::none;
      auto maybeItem = tryFromQuickJs<T>(js, elem);
      JS_FreeValue(ctx, elem);
      KJ_IF_SOME(item, maybeItem) {
        builder.add(kj::mv(item));
      } else {
        return kj::none;
      }
    }
    return builder.finish();
  }
  static kj::Array<T> unwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(res, tryUnwrap(js, v)) {
      return kj::mv(res);
    }
    throwJsTypeError(js.getContext(), "Expected array");
  }
};

template <typename T>
struct Converter<Sequence<T>> {
  static JSValue wrap(Lock& js, const Sequence<T>& seq) {
    return Converter<kj::Array<T>>::wrap(js, seq);
  }
  static kj::Maybe<Sequence<T>> tryUnwrap(Lock& js, JSValueConst v) {
    // Fast path for Arrays
    KJ_IF_SOME(arr, Converter<kj::Array<T>>::tryUnwrap(js, v)) {
      return Sequence<T>(kj::mv(arr));
    }
    // Generic JS Iterable (excluding strings and null/primitives)
    JSContext* ctx = js.getContext();
    if (!JS_IsObject(v) || JS_IsNull(v)) return kj::none;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue sym = JS_GetPropertyStr(ctx, global, "Symbol");
    JSValue iterSym = JS_GetPropertyStr(ctx, sym, "iterator");
    JSAtom iterAtom = JS_ValueToAtom(ctx, iterSym);
    JSValue iterFn = JS_GetProperty(ctx, v, iterAtom);
    JS_FreeAtom(ctx, iterAtom);
    JS_FreeValue(ctx, iterSym);
    JS_FreeValue(ctx, sym);
    JS_FreeValue(ctx, global);
    if (!JS_IsFunction(ctx, iterFn)) {
      JS_FreeValue(ctx, iterFn);
      return kj::none;
    }
    JSValue iter = JS_Call(ctx, iterFn, v, 0, nullptr);
    JS_FreeValue(ctx, iterFn);
    if (JS_IsException(iter)) throw JsExceptionThrown();
    JSValue nextFn = JS_GetPropertyStr(ctx, iter, "next");
    if (!JS_IsFunction(ctx, nextFn)) {
      JS_FreeValue(ctx, nextFn);
      JS_FreeValue(ctx, iter);
      return kj::none;
    }
    kj::Vector<T> items;
    for (;;) {
      JSValue step = JS_Call(ctx, nextFn, iter, 0, nullptr);
      if (JS_IsException(step)) {
        JS_FreeValue(ctx, nextFn);
        JS_FreeValue(ctx, iter);
        throw JsExceptionThrown();
      }
      JSValue doneVal = JS_GetPropertyStr(ctx, step, "done");
      bool done = JS_ToBool(ctx, doneVal) > 0;
      JS_FreeValue(ctx, doneVal);
      if (done) {
        JS_FreeValue(ctx, step);
        break;
      }
      JSValue itemVal = JS_GetPropertyStr(ctx, step, "value");
      JS_FreeValue(ctx, step);
      if (JS_IsException(itemVal)) {
        JS_FreeValue(ctx, nextFn);
        JS_FreeValue(ctx, iter);
        throw JsExceptionThrown();
      }
      auto maybeItem = tryFromQuickJs<T>(js, itemVal);
      JS_FreeValue(ctx, itemVal);
      KJ_IF_SOME(item, maybeItem) {
        items.add(kj::mv(item));
      } else {
        JS_FreeValue(ctx, nextFn);
        JS_FreeValue(ctx, iter);
        return kj::none;
      }
    }
    JS_FreeValue(ctx, nextFn);
    JS_FreeValue(ctx, iter);
    return Sequence<T>(items.releaseAsArray());
  }
  static Sequence<T> unwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(res, tryUnwrap(js, v)) {
      return kj::mv(res);
    }
    throwJsTypeError(js.getContext(), "Expected iterable sequence");
  }
};

// --- Dict<V, K> ---

template <typename V, typename K>
struct Converter<Dict<V, K>> {
  static JSValue wrap(Lock& js, const Dict<V, K>& dict) {
    JSContext* ctx = js.getContext();
    JSValue obj = JS_NewObject(ctx);
    for (auto& field: dict.fields) {
      JSValue val = toQuickJs(js, field.value);
      JS_SetPropertyStr(ctx, obj, field.name.cStr(), val);
    }
    return obj;
  }
  static kj::Maybe<Dict<V, K>> tryUnwrap(Lock& js, JSValueConst v) {
    JSContext* ctx = js.getContext();
    if (!JS_IsObject(v) || JS_IsNull(v) || JS_IsArray(v)) return kj::none;
    JSPropertyEnum* props = nullptr;
    uint32_t propCount = 0;
    if (JS_GetOwnPropertyNames(ctx, &props, &propCount, v, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
      return kj::none;
    }
    auto builder = kj::heapArrayBuilder<typename Dict<V, K>::Field>(propCount);
    for (uint32_t i = 0; i < propCount; ++i) {
      const char* keyStr = JS_AtomToCString(ctx, props[i].atom);
      JSValue propVal = JS_GetProperty(ctx, v, props[i].atom);
      if (keyStr != nullptr && !JS_IsException(propVal)) {
        builder.add(typename Dict<V, K>::Field{
            kj::heapString(keyStr),
            fromQuickJs<V>(js, propVal),
        });
      }
      if (keyStr != nullptr) JS_FreeCString(ctx, keyStr);
      JS_FreeValue(ctx, propVal);
      JS_FreeAtom(ctx, props[i].atom);
    }
    js_free(ctx, props);
    return Dict<V, K>{builder.finish()};
  }
  static Dict<V, K> unwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(res, tryUnwrap(js, v)) {
      return kj::mv(res);
    }
    throwJsTypeError(js.getContext(), "Expected dictionary object");
  }
};

// --- kj::OneOf<Ts...> ---

template <typename... Ts>
struct Converter<kj::OneOf<Ts...>> {
  static JSValue wrap(Lock& js, kj::OneOf<Ts...>&& variant) {
    JSValue out = JS_UNDEFINED;
    wrapHelper<0>(js, kj::mv(variant), out);
    return out;
  }

  template <size_t I>
  static void wrapHelper(Lock& js, kj::OneOf<Ts...>&& variant, JSValue& out) {
    if constexpr (I < sizeof...(Ts)) {
      using Alt = std::tuple_element_t<I, std::tuple<Ts...>>;
      if (variant.template is<Alt>()) {
        out = toQuickJs(js, kj::mv(variant.template get<Alt>()));
        return;
      }
      wrapHelper<I + 1>(js, kj::mv(variant), out);
    }
  }

  template <size_t I>
  static kj::Maybe<kj::OneOf<Ts...>> tryUnwrapHelper(Lock& js, JSValueConst v) {
    if constexpr (I < sizeof...(Ts)) {
      using Alt = std::tuple_element_t<I, std::tuple<Ts...>>;
      KJ_IF_SOME(res, tryFromQuickJs<Alt>(js, v)) {
        return kj::OneOf<Ts...>(kj::mv(res));
      }
      return tryUnwrapHelper<I + 1>(js, v);
    }
    return kj::none;
  }

  template <size_t I>
  static kj::Maybe<kj::OneOf<Ts...>> tryStringFallbackHelper(Lock& js, JSValueConst v) {
    if constexpr (I < sizeof...(Ts)) {
      using Alt = std::tuple_element_t<I, std::tuple<Ts...>>;
      if constexpr (std::is_same_v<Alt, kj::String> || std::is_same_v<Alt, USVString> ||
                    std::is_same_v<Alt, JsString>) {
        return kj::OneOf<Ts...>(fromQuickJs<Alt>(js, v));
      } else {
        return tryStringFallbackHelper<I + 1>(js, v);
      }
    }
    return kj::none;
  }

  static kj::Maybe<kj::OneOf<Ts...>> tryUnwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(exact, tryUnwrapHelper<0>(js, v)) {
      return kj::mv(exact);
    }
    return tryStringFallbackHelper<0>(js, v);
  }

  static kj::OneOf<Ts...> unwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(res, tryUnwrap(js, v)) {
      return kj::mv(res);
    }
    throwJsTypeError(js.getContext(), "Value did not match any expected union variant");
  }
};

// --- Ref<T> (Resource Types) ---

template <typename T>
class ResourceRegistry;

template <typename T, typename... Config>
void registerResourceType(Lock& js, const char* name, Config&&... config);

template <typename T>
void registerResourceTypeInternal(Lock& js, const char* name, bool exposeGlobal);

template <typename T>
concept HasZeroConfigRegisterMembers = requires(ResourceRegistry<T>& r) {
  T::template registerMembers<ResourceRegistry<T>, T>(r);
};

template <typename T>
struct Converter<Ref<T>> {
  static JSValue wrap(Lock& js, const Ref<T>& ref) {
    if (!ref) return JS_NULL;
    JSContext* ctx = js.getContext();
    JSValue existing = ref->tryGetQuickJsWrapper(ctx);
    if (!JS_IsUndefined(existing)) {
      return existing;
    }
    if (js.getIsolate().findClass(typeid(T)) == kj::none) {
      if constexpr (HasZeroConfigRegisterMembers<T>) {
        registerResourceTypeInternal<T>(js, ref->jsgGetMemoryName().cStr(), /*exposeGlobal=*/false);
      }
    }
    auto& cls = js.getIsolate().getOrCreateClass(typeid(T), ref->jsgGetMemoryName());
    return ref->attachQuickJsWrapper(ctx, cls.classId);
  }

  static kj::Maybe<Ref<T>> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsObject(v)) return kj::none;
    if (auto* wrappable = js.getIsolate().tryGetWrappable(v)) {
      if (auto* typed = dynamic_cast<T*>(wrappable)) {
        return Ref<T>(kj::addRef(*typed));
      }
    }
    return kj::none;
  }

  static Ref<T> unwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(res, tryUnwrap(js, v)) {
      return kj::mv(res);
    }
    throwJsTypeError(js.getContext(), "Expected resource object of different type");
  }
};

// --- Function<Ret(Args...)> ---

template <typename Ret, typename... Args>
struct Converter<Function<Ret(Args...)>> {
  static kj::Maybe<Function<Ret(Args...)>> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsFunction(js.getContext(), v)) return kj::none;
    return Function<Ret(Args...)>(Value(js.getContext(), v, false));
  }
  static Function<Ret(Args...)> unwrap(Lock& js, JSValueConst v) {
    KJ_IF_SOME(res, tryUnwrap(js, v)) {
      return kj::mv(res);
    }
    throwJsTypeError(js.getContext(), "Expected function");
  }
};

template <typename Ret, typename... Args>
Ret Function<Ret(Args...)>::operator()(Lock& js, Args... args) const {
  KJ_IF_SOME(n, native) {
    return const_cast<NativeCallable*>(n.get())->call(js, kj::fwd<Args>(args)...);
  }
  JSContext* ctx = js.getContext();
  JSValue jsArgs[sizeof...(Args) + 1];
  size_t idx = 0;
  ((jsArgs[idx++] = toQuickJs(js, kj::fwd<Args>(args))), ...);
  JSValue thisVal = receiver.isEmpty() ? JS_UNDEFINED : receiver.raw();
  JSValue res = JS_Call(ctx, fn.raw(), thisVal, static_cast<int>(sizeof...(Args)), jsArgs);
  for (size_t i = 0; i < sizeof...(Args); ++i) {
    JS_FreeValue(ctx, jsArgs[i]);
  }
  if (JS_IsException(res)) {
    throw JsExceptionThrown();
  }
  if constexpr (std::is_void_v<Ret>) {
    JS_FreeValue(ctx, res);
    return;
  } else {
    Ret out = fromQuickJs<Ret>(js, res);
    JS_FreeValue(ctx, res);
    return out;
  }
}

template <>
struct Converter<kj::Promise<void>> {
  static JSValue wrap(Lock& js, kj::Promise<void> p) {
    auto bridge = js.getIsolate().getKjVoidPromiseBridge();
    KJ_REQUIRE(bridge != nullptr, "No KJ-to-JS Promise bridge configured on IsolateBase");
    return JS_DupValue(js.getContext(), bridge(js, kj::mv(p)).raw());
  }
};

// --- Promise<T> ---

template <typename T>
struct Converter<Promise<T>> {
  static JSValue wrap(Lock& js, Promise<T> p) {
    return JS_DupValue(js.getContext(), p.raw());
  }
  static kj::Maybe<Promise<T>> tryUnwrap(Lock& js, JSValueConst v) {
    if (!JS_IsPromise(v)) return kj::none;
    return Promise<T>(Value(js.getContext(), v, false));
  }
  static Promise<T> unwrap(Lock& js, JSValueConst v) {
    if (JS_IsPromise(v)) {
      return Promise<T>(Value(js.getContext(), v, false));
    }
    // Wrap non-promise values as resolved promises (matches Promise.resolve)
    if constexpr (std::is_void_v<T>) {
      return js.resolvedPromise();
    } else {
      return js.resolvedPromise<T>(fromQuickJs<T>(js, v));
    }
  }
};

template <typename T>
template <typename U>
void Promise<T>::Resolver::resolve(Lock& js, U value) requires(!std::is_void_v<T>) {
  JSContext* ctx = js.getContext();
  JSValue arg = toQuickJs(js, kj::mv(value));
  JSValue r = JS_Call(ctx, resolveFn.raw(), JS_UNDEFINED, 1, &arg);
  JS_FreeValue(ctx, arg);
  JS_FreeValue(ctx, r);
}

template <typename T>
void Promise<T>::Resolver::resolve(Lock& js) requires(std::is_void_v<T>) {
  JSContext* ctx = js.getContext();
  JSValue arg = JS_UNDEFINED;
  JSValue r = JS_Call(ctx, resolveFn.raw(), JS_UNDEFINED, 1, &arg);
  JS_FreeValue(ctx, r);
}

template <typename T>
void Promise<T>::Resolver::reject(Lock& js, JsValue reason) {
  JSContext* ctx = js.getContext();
  JSValue arg = reason.raw();
  JSValue r = JS_Call(ctx, rejectFn.raw(), JS_UNDEFINED, 1, &arg);
  JS_FreeValue(ctx, r);
}

template <typename T>
void Promise<T>::Resolver::reject(Lock& js, kj::Exception exception) {
  JSContext* ctx = js.getContext();
  kjExceptionToQuickJs(ctx, kj::mv(exception));
  JSValue exc = JS_GetException(ctx);
  JSValue r = JS_Call(ctx, rejectFn.raw(), JS_UNDEFINED, 1, &exc);
  JS_FreeValue(ctx, exc);
  JS_FreeValue(ctx, r);
}

template <typename T>
PromiseResolverPair<T> Lock::newPromiseAndResolver() {
  JSValue resolvingFuncs[2];
  JSValue p = JS_NewPromiseCapability(ctx, resolvingFuncs);
  if (JS_IsException(p)) throw JsExceptionThrown();
  return PromiseResolverPair<T>{
      Promise<T>(Value(ctx, p, true)),
      typename Promise<T>::Resolver(
          Value(ctx, resolvingFuncs[0], true), Value(ctx, resolvingFuncs[1], true)),
  };
}

template <typename T>
Promise<T> Lock::resolvedPromise(T value) requires(!std::is_void_v<T>) {
  auto pair = newPromiseAndResolver<T>();
  pair.resolver.resolve(*this, kj::mv(value));
  return kj::mv(pair.promise);
}

inline Promise<void> Lock::resolvedPromise() {
  auto pair = newPromiseAndResolver<void>();
  pair.resolver.resolve(*this);
  return kj::mv(pair.promise);
}

template <typename T>
Promise<T> Lock::rejectedPromise(JsValue reason) {
  auto pair = newPromiseAndResolver<T>();
  pair.resolver.reject(*this, kj::mv(reason));
  return kj::mv(pair.promise);
}

template <typename T>
T Promise<T>::awaitSync(Lock& js) {
  js.drainMicrotasks();
  JSContext* ctx = js.getContext();
  JSPromiseStateEnum state = JS_PromiseState(ctx, inner.raw());
  if (state == JS_PROMISE_REJECTED) {
    JSValue res = JS_PromiseResult(ctx, inner.raw());
    JS_Throw(ctx, res);
    throw JsExceptionThrown();
  }
  KJ_REQUIRE(state == JS_PROMISE_FULFILLED, "Promise did not settle synchronously");
  JSValue res = JS_PromiseResult(ctx, inner.raw());
  if constexpr (std::is_void_v<T>) {
    JS_FreeValue(ctx, res);
    return;
  } else {
    T out = fromQuickJs<T>(js, res);
    JS_FreeValue(ctx, res);
    return out;
  }
}

// Bridges a QuickJS Promise<T> to a true async kj::Promise<T>.
// Safe to suspend the KJ event loop and release jsg::Lock while waiting; when the JS promise
// settles (e.g., from a timer or I/O callback), the KJ fulfiller is settled under that lock.
template <typename T>
kj::Promise<T> awaitJs(Lock& js, Promise<T> jsPromise) {
  JSContext* ctx = js.getContext();
  JSValue raw = jsPromise.raw();
  if (!JS_IsPromise(raw)) {
    if constexpr (std::is_void_v<T>) {
      return kj::READY_NOW;
    } else {
      try {
        return fromQuickJs<T>(js, raw);
      } catch (JsExceptionThrown&) {
        return quickJsExceptionToKj(ctx);
      } catch (kj::Exception& e) {
        return kj::mv(e);
      }
    }
  }

  JSPromiseStateEnum state = JS_PromiseState(ctx, raw);
  if (state == JS_PROMISE_FULFILLED) {
    JSValue res = JS_PromiseResult(ctx, raw);
    if constexpr (std::is_void_v<T>) {
      JS_FreeValue(ctx, res);
      return kj::READY_NOW;
    } else {
      try {
        T val = fromQuickJs<T>(js, res);
        JS_FreeValue(ctx, res);
        return kj::mv(val);
      } catch (JsExceptionThrown&) {
        JS_FreeValue(ctx, res);
        return quickJsExceptionToKj(ctx);
      } catch (kj::Exception& e) {
        JS_FreeValue(ctx, res);
        return kj::mv(e);
      }
    }
  } else if (state == JS_PROMISE_REJECTED) {
    JSValue err = JS_PromiseResult(ctx, raw);
    auto exc = quickJsValueToKjException(ctx, err);
    JS_FreeValue(ctx, err);
    return kj::mv(exc);
  }

  struct SharedState final: public kj::Refcounted {
    kj::Maybe<kj::Own<kj::PromiseFulfiller<T>>> fulfiller;
    explicit SharedState(kj::Own<kj::PromiseFulfiller<T>> f): fulfiller(kj::mv(f)) {}
  };
  struct DisarmOnCancel {
    kj::Own<SharedState> state;
    explicit DisarmOnCancel(kj::Own<SharedState> s): state(kj::mv(s)) {}
    ~DisarmOnCancel() noexcept {
      state->fulfiller = kj::none;
    }
  };

  auto paf = kj::newPromiseAndFulfiller<T>();
  auto shared = kj::refcounted<SharedState>(kj::mv(paf.fulfiller));

  auto onFulfill = js.makeNativeCallback(
      [shared = kj::addRef(*shared)](Lock& cbJs, int argc, JSValueConst* argv) mutable -> JSValue {
        KJ_IF_SOME(f, shared->fulfiller) {
          auto owned = kj::mv(f);
          shared->fulfiller = kj::none;
          try {
            if constexpr (std::is_void_v<T>) {
              owned->fulfill();
            } else {
              JSValueConst arg = argc > 0 ? argv[0] : JS_UNDEFINED;
              owned->fulfill(fromQuickJs<T>(cbJs, arg));
            }
          } catch (JsExceptionThrown&) {
            owned->reject(quickJsExceptionToKj(cbJs.getContext()));
          } catch (kj::Exception& e) {
            owned->reject(kj::mv(e));
          }
        }
        return JS_UNDEFINED;
      });

  auto onReject = js.makeNativeCallback(
      [shared = kj::addRef(*shared)](Lock& cbJs, int argc, JSValueConst* argv) mutable -> JSValue {
        KJ_IF_SOME(f, shared->fulfiller) {
          auto owned = kj::mv(f);
          shared->fulfiller = kj::none;
          JSValueConst arg = argc > 0 ? argv[0] : JS_UNDEFINED;
          owned->reject(quickJsValueToKjException(cbJs.getContext(), arg));
        }
        return JS_UNDEFINED;
      });

  JSValue thenProp = JS_GetPropertyStr(ctx, raw, "then");
  if (JS_IsException(thenProp)) {
    return quickJsExceptionToKj(ctx);
  }
  JSValue args[2] = {onFulfill.raw(), onReject.raw()};
  JSValue thenRes = JS_Call(ctx, thenProp, raw, 2, args);
  JS_FreeValue(ctx, thenProp);
  if (JS_IsException(thenRes)) {
    return quickJsExceptionToKj(ctx);
  }
  JS_FreeValue(ctx, thenRes);

  return paf.promise.attach(kj::heap<DisarmOnCancel>(kj::mv(shared)));
}

// --- JSG_STRUCT support ---

template <typename T>
concept IsJsgStruct = requires {
  { T::JSG_KIND } -> std::convertible_to<JsgKind>;
  requires T::JSG_KIND == JsgKind::STRUCT;
};

template <typename T>
struct Converter<T, std::enable_if_t<IsJsgStruct<T>>> {
  static JSValue wrap(Lock& js, T&& s) {
    JSContext* ctx = js.getContext();
    JSValue obj = JS_NewObject(ctx);
    s.jsgForEachField([&](const char* name, auto& field) {
      using FieldT = std::decay_t<decltype(field)>;
      if constexpr (!std::is_same_v<FieldT, SelfRef>) {
        JSValue fv = toQuickJs(js, kj::mv(field));
        JS_SetPropertyStr(ctx, obj, name, fv);
      }
    });
    return obj;
  }

  static JSValue wrap(Lock& js, const T& s) {
    JSContext* ctx = js.getContext();
    JSValue obj = JS_NewObject(ctx);
    s.jsgForEachField([&](const char* name, const auto& field) {
      using FieldT = std::decay_t<decltype(field)>;
      if constexpr (!std::is_same_v<FieldT, SelfRef>) {
        JSValue fv = toQuickJs(js, field);
        JS_SetPropertyStr(ctx, obj, name, fv);
      }
    });
    return obj;
  }

  static kj::Maybe<T> tryUnwrap(Lock& js, JSValueConst v) {
    JSContext* ctx = js.getContext();
    if (!JS_IsObject(v) || JS_IsNull(v)) return kj::none;
    T out{};
    bool ok = true;
    out.jsgForEachField([&](const char* name, auto& field) {
      if (!ok) return;
      using FieldT = std::decay_t<decltype(field)>;
      if constexpr (std::is_same_v<FieldT, SelfRef>) {
        field = SelfRef(ctx, v, false);
      } else {
        JSValue prop = JS_GetPropertyStr(ctx, v, name);
        if (JS_IsException(prop)) throw JsExceptionThrown();
        auto maybeVal = tryFromQuickJs<FieldT>(js, prop);
        JS_FreeValue(ctx, prop);
        KJ_IF_SOME(val, maybeVal) {
          field = kj::mv(val);
        } else {
          ok = false;
        }
      }
    });
    if (!ok) return kj::none;
    return out;
  }

  static T unwrap(Lock& js, JSValueConst v) {
    JSContext* ctx = js.getContext();
    if (!JS_IsObject(v) || JS_IsNull(v)) {
      throwJsTypeError(ctx, "Expected object for JSG_STRUCT");
    }
    T out{};
    out.jsgForEachField([&](const char* name, auto& field) {
      using FieldT = std::decay_t<decltype(field)>;
      if constexpr (std::is_same_v<FieldT, SelfRef>) {
        field = SelfRef(ctx, v, false);
      } else {
        JSValue prop = JS_GetPropertyStr(ctx, v, name);
        if (JS_IsException(prop)) throw JsExceptionThrown();
        field = fromQuickJs<FieldT>(js, prop);
        JS_FreeValue(ctx, prop);
      }
    });
    return out;
  }
};

// -----------------------------------------------------------------------------
// Method / Getter / Setter / Constructor trampolines for ResourceRegistry
// -----------------------------------------------------------------------------

namespace detail {

template <typename T>
struct IsTypeHandler: std::false_type {};
template <typename U>
struct IsTypeHandler<TypeHandler<U>>: std::true_type {};

template <typename T>
T unpackArg(Lock& js, int argc, JSValueConst* argv, int idx) {
  if constexpr (IsTypeHandler<T>::value) {
    return T{};
  } else {
    JSValueConst raw = (idx < argc) ? argv[idx] : JS_UNDEFINED;
    return fromQuickJs<T>(js, raw);
  }
}

// Invoke a member function pointer with optional leading `Lock&`
template <typename Class, typename Ret, typename... Args, size_t... Is>
JSValue invokeMethodImpl(Lock& js,
    Class* self,
    Ret (Class::*method)(Args...),
    int argc,
    JSValueConst* argv,
    std::index_sequence<Is...>) {
  if constexpr (std::is_void_v<Ret>) {
    (self->*method)(unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...);
    return JS_UNDEFINED;
  } else {
    return toQuickJs(
        js, (self->*method)(unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...));
  }
}

template <typename Class, typename Ret, typename... Args, size_t... Is>
JSValue invokeMethodWithLockImpl(Lock& js,
    Class* self,
    Ret (Class::*method)(Lock&, Args...),
    int argc,
    JSValueConst* argv,
    std::index_sequence<Is...>) {
  if constexpr (std::is_void_v<Ret>) {
    (self->*method)(js, unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...);
    return JS_UNDEFINED;
  } else {
    return toQuickJs(js,
        (self->*method)(js, unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...));
  }
}

template <typename MethodPtr>
struct MethodTraits;

template <typename Class, typename Ret, typename... Args>
struct MethodTraits<Ret (Class::*)(Args...)> {
  using ClassType = Class;
  using ReturnType = Ret;
  static constexpr bool takesLock = false;
  static constexpr int jsArgCount = static_cast<int>(sizeof...(Args));

  static JSValue invoke(Lock& js, Class* self, Ret (Class::*m)(Args...), int argc, JSValueConst* argv) {
    return invokeMethodImpl(js, self, m, argc, argv, std::index_sequence_for<Args...>{});
  }
};

template <typename Class, typename Ret, typename... Args>
struct MethodTraits<Ret (Class::*)(Lock&, Args...)> {
  using ClassType = Class;
  using ReturnType = Ret;
  static constexpr bool takesLock = true;
  static constexpr int jsArgCount = static_cast<int>(sizeof...(Args));

  static JSValue invoke(
      Lock& js, Class* self, Ret (Class::*m)(Lock&, Args...), int argc, JSValueConst* argv) {
    return invokeMethodWithLockImpl(js, self, m, argc, argv, std::index_sequence_for<Args...>{});
  }
};

template <typename Class, typename Ret, typename... Args>
struct MethodTraits<Ret (Class::*)(Args...) const> {
  using ClassType = Class;
  using ReturnType = Ret;
  static constexpr bool takesLock = false;
  static constexpr int jsArgCount = static_cast<int>(sizeof...(Args));

  static JSValue invoke(
      Lock& js, Class* self, Ret (Class::*m)(Args...) const, int argc, JSValueConst* argv) {
    if constexpr (std::is_void_v<Ret>) {
      [&]<size_t... Is>(std::index_sequence<Is...>) {
        (self->*m)(unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...);
      }(std::index_sequence_for<Args...>{});
      return JS_UNDEFINED;
    } else {
      return [&]<size_t... Is>(std::index_sequence<Is...>) {
        return toQuickJs(
            js, (self->*m)(unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...));
      }(std::index_sequence_for<Args...>{});
    }
  }
};

template <typename Class, typename Ret, typename... Args>
struct MethodTraits<Ret (Class::*)(Lock&, Args...) const> {
  using ClassType = Class;
  using ReturnType = Ret;
  static constexpr bool takesLock = true;
  static constexpr int jsArgCount = static_cast<int>(sizeof...(Args));

  static JSValue invoke(
      Lock& js, Class* self, Ret (Class::*m)(Lock&, Args...) const, int argc, JSValueConst* argv) {
    if constexpr (std::is_void_v<Ret>) {
      [&]<size_t... Is>(std::index_sequence<Is...>) {
        (self->*m)(js, unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...);
      }(std::index_sequence_for<Args...>{});
      return JS_UNDEFINED;
    } else {
      return [&]<size_t... Is>(std::index_sequence<Is...>) {
        return toQuickJs(js,
            (self->*m)(js, unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...));
      }(std::index_sequence_for<Args...>{});
    }
  }
};

// Static function traits (constructors & static methods)
template <typename FuncPtr>
struct StaticFuncTraits;

template <typename Ret, typename... Args>
struct StaticFuncTraits<Ret (*)(Args...)> {
  static constexpr int jsArgCount = static_cast<int>(sizeof...(Args));
  static JSValue invoke(Lock& js, Ret (*fn)(Args...), int argc, JSValueConst* argv) {
    return [&]<size_t... Is>(std::index_sequence<Is...>) -> JSValue {
      if constexpr (std::is_void_v<Ret>) {
        fn(unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...);
        return JS_UNDEFINED;
      } else {
        return toQuickJs(js, fn(unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...));
      }
    }(std::index_sequence_for<Args...>{});
  }
};

template <typename Ret, typename... Args>
struct StaticFuncTraits<Ret (*)(Lock&, Args...)> {
  static constexpr int jsArgCount = static_cast<int>(sizeof...(Args));
  static JSValue invoke(Lock& js, Ret (*fn)(Lock&, Args...), int argc, JSValueConst* argv) {
    return [&]<size_t... Is>(std::index_sequence<Is...>) -> JSValue {
      if constexpr (std::is_void_v<Ret>) {
        fn(js, unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...);
        return JS_UNDEFINED;
      } else {
        return toQuickJs(
            js, fn(js, unpackArg<std::decay_t<Args>>(js, argc, argv, static_cast<int>(Is))...));
      }
    }(std::index_sequence_for<Args...>{});
  }
};

template <typename T>
concept HasJsgConstructor = requires { &T::constructor; };

}  // namespace detail

template <typename Self>
class ResourceRegistry {
 public:
  ResourceRegistry(Lock& js, RegisteredClass& cls): js(js), cls(cls) {}

  template <typename MethodPtr, MethodPtr method>
  void registerMethod(const char* name) {
    using Traits = detail::MethodTraits<MethodPtr>;
    JSContext* ctx = js.getContext();
    auto callback = [](JSContext* c, JSValueConst thisVal, int argc, JSValueConst* argv) -> JSValue {
      try {
        Lock& lock = Lock::from(c);
        auto maybeSelf = tryFromQuickJs<Ref<Self>>(lock, thisVal);
        KJ_IF_SOME(selfRef, maybeSelf) {
          return Traits::invoke(lock, selfRef.get(), method, argc, argv);
        }
        return JS_ThrowTypeError(c, "Illegal invocation");
      } catch (JsExceptionThrown&) {
        return JS_EXCEPTION;
      } catch (kj::Exception& e) {
        return kjExceptionToQuickJs(c, kj::mv(e));
      }
    };
    JSValue fn = JS_NewCFunction(ctx, callback, name, Traits::jsArgCount);
    JS_SetPropertyStr(ctx, cls.proto, name, fn);
  }

  template <typename FuncPtr, FuncPtr func>
  void registerStaticMethod(const char* name) {
    using Traits = detail::StaticFuncTraits<FuncPtr>;
    JSContext* ctx = js.getContext();
    auto callback = [](JSContext* c, JSValueConst, int argc, JSValueConst* argv) -> JSValue {
      try {
        Lock& lock = Lock::from(c);
        return Traits::invoke(lock, func, argc, argv);
      } catch (JsExceptionThrown&) {
        return JS_EXCEPTION;
      } catch (kj::Exception& e) {
        return kjExceptionToQuickJs(c, kj::mv(e));
      }
    };
    JSValue fn = JS_NewCFunction(ctx, callback, name, Traits::jsArgCount);
    if (!JS_IsUndefined(cls.ctor)) {
      JS_SetPropertyStr(ctx, cls.ctor, name, fn);
    } else {
      JS_FreeValue(ctx, fn);
    }
  }

  template <typename GetterPtr, GetterPtr getter>
  void registerReadonlyProperty(const char* name) {
    using Traits = detail::MethodTraits<GetterPtr>;
    JSContext* ctx = js.getContext();
    auto getCb = [](JSContext* c, JSValueConst thisVal, int argc, JSValueConst* argv) -> JSValue {
      try {
        Lock& lock = Lock::from(c);
        auto maybeSelf = tryFromQuickJs<Ref<Self>>(lock, thisVal);
        KJ_IF_SOME(selfRef, maybeSelf) {
          return Traits::invoke(lock, selfRef.get(), getter, 0, nullptr);
        }
        return JS_ThrowTypeError(c, "Illegal invocation");
      } catch (JsExceptionThrown&) {
        return JS_EXCEPTION;
      } catch (kj::Exception& e) {
        return kjExceptionToQuickJs(c, kj::mv(e));
      }
    };
    JSAtom atom = JS_NewAtom(ctx, name);
    JSValue getFn = JS_NewCFunction(ctx, getCb, name, 0);
    JS_DefinePropertyGetSet(ctx, cls.proto, atom, getFn, JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, atom);
  }

  template <typename GetterPtr, GetterPtr getter, typename SetterPtr, SetterPtr setter>
  void registerProperty(const char* name) {
    using GetTraits = detail::MethodTraits<GetterPtr>;
    using SetTraits = detail::MethodTraits<SetterPtr>;
    JSContext* ctx = js.getContext();
    auto getCb = [](JSContext* c, JSValueConst thisVal, int, JSValueConst*) -> JSValue {
      try {
        Lock& lock = Lock::from(c);
        auto maybeSelf = tryFromQuickJs<Ref<Self>>(lock, thisVal);
        KJ_IF_SOME(selfRef, maybeSelf) {
          return GetTraits::invoke(lock, selfRef.get(), getter, 0, nullptr);
        }
        return JS_ThrowTypeError(c, "Illegal invocation");
      } catch (JsExceptionThrown&) {
        return JS_EXCEPTION;
      } catch (kj::Exception& e) {
        return kjExceptionToQuickJs(c, kj::mv(e));
      }
    };
    auto setCb = [](JSContext* c, JSValueConst thisVal, int argc, JSValueConst* argv) -> JSValue {
      try {
        Lock& lock = Lock::from(c);
        auto maybeSelf = tryFromQuickJs<Ref<Self>>(lock, thisVal);
        KJ_IF_SOME(selfRef, maybeSelf) {
          return SetTraits::invoke(lock, selfRef.get(), setter, argc, argv);
        }
        return JS_ThrowTypeError(c, "Illegal invocation");
      } catch (JsExceptionThrown&) {
        return JS_EXCEPTION;
      } catch (kj::Exception& e) {
        return kjExceptionToQuickJs(c, kj::mv(e));
      }
    };
    JSAtom atom = JS_NewAtom(ctx, name);
    JSValue getFn = JS_NewCFunction(ctx, getCb, name, 0);
    JSValue setFn = JS_NewCFunction(ctx, setCb, name, 1);
    JS_DefinePropertyGetSet(ctx, cls.proto, atom, getFn, setFn, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, atom);
  }

  template <typename NestedType>
  void registerNestedType(const char* name) {
    js.getIsolate().registerGlobalClass(js.getContext(), typeid(NestedType), name);
  }

  template <typename SuperType>
  void registerInherit() {
    KJ_IF_SOME(superCls, js.getIsolate().findClass(typeid(SuperType))) {
      JS_SetPrototype(js.getContext(), cls.proto, superCls.proto);
    }
  }

  template <typename MethodPtr, MethodPtr method>
  void registerIterable() {
    using Traits = detail::MethodTraits<MethodPtr>;
    JSContext* ctx = js.getContext();
    auto callback = [](JSContext* c, JSValueConst thisVal, int argc, JSValueConst* argv) -> JSValue {
      try {
        Lock& lock = Lock::from(c);
        auto maybeSelf = tryFromQuickJs<Ref<Self>>(lock, thisVal);
        KJ_IF_SOME(selfRef, maybeSelf) {
          return Traits::invoke(lock, selfRef.get(), method, argc, argv);
        }
        return JS_ThrowTypeError(c, "Illegal invocation");
      } catch (JsExceptionThrown&) {
        return JS_EXCEPTION;
      } catch (kj::Exception& e) {
        return kjExceptionToQuickJs(c, kj::mv(e));
      }
    };
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue sym = JS_GetPropertyStr(ctx, global, "Symbol");
    JSValue iterSym = JS_GetPropertyStr(ctx, sym, "iterator");
    JSAtom iterAtom = JS_ValueToAtom(ctx, iterSym);
    JSValue fn = JS_NewCFunction(ctx, callback, "[Symbol.iterator]", 0);
    JS_DefinePropertyValue(ctx, cls.proto, iterAtom, fn, JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_FreeAtom(ctx, iterAtom);
    JS_FreeValue(ctx, iterSym);
    JS_FreeValue(ctx, sym);
    JS_FreeValue(ctx, global);
  }

  template <typename T>
  void registerStaticConstant(const char* name, T value) {
    JSContext* ctx = js.getContext();
    JSAtom atom = JS_NewAtom(ctx, name);
    constexpr int propFlags = JS_PROP_ENUMERABLE;
    JS_DefinePropertyValue(ctx, cls.proto, atom, toQuickJs(js, value), propFlags);
    if (!JS_IsUndefined(cls.ctor)) {
      JS_DefinePropertyValue(ctx, cls.ctor, atom, toQuickJs(js, value), propFlags);
    }
    JS_FreeAtom(ctx, atom);
  }

 private:
  Lock& js;
  RegisteredClass& cls;
};

template <typename T, typename... Config>
void registerResourceTypeWithVisibility(Lock& js, const char* name, bool exposeGlobal, Config&&... config) {
  auto& cls = js.getIsolate().getOrCreateClass(typeid(T), name);
  JSContext* ctx = js.getContext();

  if constexpr (detail::HasJsgConstructor<T>) {
    using CtorTraits = detail::StaticFuncTraits<decltype(&T::constructor)>;
    auto ctorCb = [](JSContext* c, JSValueConst newTarget, int argc, JSValueConst* argv) -> JSValue {
      if (JS_IsUndefined(newTarget)) {
        return JS_ThrowTypeError(c, "Constructor requires 'new'");
      }
      try {
        Lock& lock = Lock::from(c);
        return CtorTraits::invoke(lock, &T::constructor, argc, argv);
      } catch (JsExceptionThrown&) {
        return JS_EXCEPTION;
      } catch (kj::Exception& e) {
        return kjExceptionToQuickJs(c, kj::mv(e));
      }
    };
    cls.ctor = JS_NewCFunction2(ctx, ctorCb, name, CtorTraits::jsArgCount, JS_CFUNC_constructor, 0);
  } else {
    auto illegalCtor = [](JSContext* c, JSValueConst, int, JSValueConst*) -> JSValue {
      return JS_ThrowTypeError(c, "Illegal constructor");
    };
    cls.ctor = JS_NewCFunction2(ctx, illegalCtor, name, 0, JS_CFUNC_constructor, 0);
  }

  JS_SetConstructor(ctx, cls.ctor, cls.proto);

  ResourceRegistry<T> registry(js, cls);
  if constexpr (sizeof...(Config) > 0) {
    T::template registerMembers<ResourceRegistry<T>, T>(registry, kj::fwd<Config>(config)...);
  } else {
    T::template registerMembers<ResourceRegistry<T>, T>(registry);
  }

  if (exposeGlobal) {
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, name, JS_DupValue(ctx, cls.ctor));
    JS_FreeValue(ctx, global);
  }
}

template <typename T>
void registerResourceTypeInternal(Lock& js, const char* name, bool exposeGlobal) {
  registerResourceTypeWithVisibility<T>(js, name, exposeGlobal);
}

// Registers a JSG_RESOURCE_TYPE class T on the isolate (constructor + prototype + members).
template <typename T, typename... Config>
void registerResourceType(Lock& js, const char* name, Config&&... config) {
  registerResourceTypeWithVisibility<T>(js, name, /*exposeGlobal=*/true, kj::fwd<Config>(config)...);
}

#define JSG_THIS (::workerd::jsg::Ref<jsgThis>(kj::addRef(*this)))
#define JSG_THIS_WEAK(js) (this->template getWeakRefToThis<jsgThis>(js))

// -----------------------------------------------------------------------------
// JSG Macros (matching src/workerd/jsg/jsg.h syntax)
// -----------------------------------------------------------------------------

#define JSG_RESOURCE_TYPE(Type, ...)                                                               \
  static constexpr ::workerd::jsg::JsgKind JSG_KIND KJ_UNUSED = ::workerd::jsg::JsgKind::RESOURCE; \
  using jsgSuper = typename Type::jsgThis;                                                         \
  using jsgThis = Type;                                                                            \
  inline kj::StringPtr jsgGetMemoryName() const override { return #Type##_kjc; }                   \
  inline size_t jsgGetMemorySelfSize() const override { return sizeof(Type); }                     \
  inline void jsgGetMemoryInfo(::workerd::jsg::MemoryTracker& tracker) const override {            \
    jsgSuper::jsgGetMemoryInfo(tracker);                                                           \
    ::workerd::jsg::visitSubclassForMemoryInfo<Type>(static_cast<const Type*>(this), tracker);     \
  }                                                                                                \
  template <typename>                                                                              \
  friend consteval bool ::workerd::jsg::resourceNeedsGcTracing();                                  \
  template <typename T>                                                                            \
  friend void ::workerd::jsg::visitSubclassForGc(T* obj, ::workerd::jsg::GcVisitor& visitor);      \
  inline void jsgVisitForGc(::workerd::jsg::GcVisitor& visitor) override {                         \
    jsgSuper::jsgVisitForGc(visitor);                                                              \
    ::workerd::jsg::visitSubclassForGc<Type>(this, visitor);                                       \
  }                                                                                                \
  static void jsgConfiguration(__VA_ARGS__);                                                       \
  template <typename Registry, typename Self>                                                      \
  [[maybe_unused]] static void registerMembers(Registry& registry, ##__VA_ARGS__)

#define JSG_METHOD(name)                                                                           \
  do {                                                                                             \
    registry.template registerMethod<decltype(&Self::name), &Self::name>(#name);                   \
  } while (false)

#define JSG_METHOD_NAMED(jsName, cppName)                                                          \
  do {                                                                                             \
    registry.template registerMethod<decltype(&Self::cppName), &Self::cppName>(#jsName);           \
  } while (false)

#define JSG_STATIC_METHOD(name)                                                                    \
  do {                                                                                             \
    registry.template registerStaticMethod<decltype(&Self::name), &Self::name>(#name);             \
  } while (false)

#define JSG_STATIC_METHOD_NAMED(jsName, cppName)                                                   \
  do {                                                                                             \
    registry.template registerStaticMethod<decltype(&Self::cppName), &Self::cppName>(#jsName);     \
  } while (false)

#define JSG_READONLY_PROTOTYPE_PROPERTY(name, getter)                                              \
  do {                                                                                             \
    registry.template registerReadonlyProperty<decltype(&Self::getter), &Self::getter>(#name);     \
  } while (false)

#define JSG_PROTOTYPE_PROPERTY(name, getter, setter)                                               \
  do {                                                                                             \
    registry.template registerProperty<                                                            \
        decltype(&Self::getter), &Self::getter, decltype(&Self::setter), &Self::setter>(#name);    \
  } while (false)

#define JSG_READONLY_INSTANCE_PROPERTY(name, getter) JSG_READONLY_PROTOTYPE_PROPERTY(name, getter)
#define JSG_INSTANCE_PROPERTY(name, getter, setter) JSG_PROTOTYPE_PROPERTY(name, getter, setter)
#define JSG_LAZY_READONLY_INSTANCE_PROPERTY(name, getter) JSG_READONLY_PROTOTYPE_PROPERTY(name, getter)
#define JSG_LAZY_INSTANCE_PROPERTY(name, getter) JSG_READONLY_PROTOTYPE_PROPERTY(name, getter)
#define JSG_INSPECT_PROPERTY(name, getter)
#define JSG_NESTED_TYPE(Type)                                                                      \
  do {                                                                                             \
    registry.template registerNestedType<Type>(#Type);                                             \
  } while (false)
#define JSG_NESTED_TYPE_NAMED(Type, name)                                                          \
  do {                                                                                             \
    registry.template registerNestedType<Type>(#name);                                             \
  } while (false)
#define JSG_INHERIT(Type)                                                                          \
  do {                                                                                             \
    registry.template registerInherit<Type>();                                                     \
  } while (false)
#define JSG_ITERABLE(method)                                                                       \
  do {                                                                                             \
    registry.template registerIterable<decltype(&Self::method), &Self::method>();                  \
  } while (false)

#define JSG_STATIC_CONSTANT(name)                                                                  \
  do {                                                                                             \
    registry.registerStaticConstant(#name, Self::name);                                            \
  } while (false)

#define _JSG_REFLECTION_INIT_FIELD(unused, field) field.init(this);
#define JSG_REFLECTION(...)                                                                        \
  void jsgInitReflection() override {                                                              \
    jsgSuper::jsgInitReflection();                                                                 \
    JSG_FOR_EACH_SEMICOLON(_JSG_REFLECTION_INIT_FIELD, _, ##__VA_ARGS__)                           \
  }

// Minimal JSG_ITERATOR macro matching upstream headers.h
#define JSG_ITERATOR(Name, MethodName, ElemType, StateType, NextFunc)                              \
  class Name final: public ::workerd::jsg::Object {                                                \
   public:                                                                                         \
    explicit Name(StateType state): state(kj::mv(state)) {}                                        \
    struct Next {                                                                                  \
      bool done = false;                                                                           \
      ::workerd::jsg::Optional<ElemType> value;                                                    \
      JSG_STRUCT(done, value);                                                                     \
    };                                                                                             \
    Next next(::workerd::jsg::Lock& js) {                                                          \
      KJ_IF_SOME(val, NextFunc(js, state)) {                                                       \
        return Next{.done = false, .value = kj::mv(val)};                                          \
      }                                                                                            \
      return Next{.done = true, .value = kj::none};                                                \
    }                                                                                              \
    ::workerd::jsg::Ref<Name> self() { return ::workerd::jsg::Ref<Name>(kj::addRef(*this)); }      \
    JSG_RESOURCE_TYPE(Name) {                                                                      \
      JSG_METHOD(next);                                                                            \
      JSG_ITERABLE(self);                                                                          \
    }                                                                                              \
   private:                                                                                        \
    StateType state;                                                                               \
  };                                                                                               \
  ::workerd::jsg::Ref<Name> MethodName(::workerd::jsg::Lock& js);

// JSG_STRUCT macro generating compile-time field reflection
#define _JSG_STRUCT_FIELD_VISIT(unused, name) fn(#name, name);

#define JSG_STRUCT(...)                                                                            \
  static constexpr ::workerd::jsg::JsgKind JSG_KIND KJ_UNUSED = ::workerd::jsg::JsgKind::STRUCT;   \
  template <typename Fn>                                                                           \
  void jsgForEachField(Fn&& fn) {                                                                  \
    JSG_FOR_EACH_SEMICOLON(_JSG_STRUCT_FIELD_VISIT, _, ##__VA_ARGS__)                              \
  }                                                                                                \
  template <typename Fn>                                                                           \
  void jsgForEachField(Fn&& fn) const {                                                            \
    JSG_FOR_EACH_SEMICOLON(_JSG_STRUCT_FIELD_VISIT, _, ##__VA_ARGS__)                              \
  }

// Helper for JSG_FOR_EACH separated by semicolons (macro-meta.h's JSG_FOR_EACH uses commas)
#define _JSG_SEMI_OP(op, param, x) op(param, x)
#define _JSG_SEMI_1(op, p, a) op(p, a)
#define _JSG_SEMI_2(op, p, a, ...) op(p, a) _JSG_SEMI_1(op, p, __VA_ARGS__)
#define _JSG_SEMI_3(op, p, a, ...) op(p, a) _JSG_SEMI_2(op, p, __VA_ARGS__)
#define _JSG_SEMI_4(op, p, a, ...) op(p, a) _JSG_SEMI_3(op, p, __VA_ARGS__)
#define _JSG_SEMI_5(op, p, a, ...) op(p, a) _JSG_SEMI_4(op, p, __VA_ARGS__)
#define _JSG_SEMI_6(op, p, a, ...) op(p, a) _JSG_SEMI_5(op, p, __VA_ARGS__)
#define _JSG_SEMI_7(op, p, a, ...) op(p, a) _JSG_SEMI_6(op, p, __VA_ARGS__)
#define _JSG_SEMI_8(op, p, a, ...) op(p, a) _JSG_SEMI_7(op, p, __VA_ARGS__)
#define _JSG_SEMI_9(op, p, a, ...) op(p, a) _JSG_SEMI_8(op, p, __VA_ARGS__)
#define _JSG_SEMI_10(op, p, a, ...) op(p, a) _JSG_SEMI_9(op, p, __VA_ARGS__)
#define _JSG_SEMI_11(op, p, a, ...) op(p, a) _JSG_SEMI_10(op, p, __VA_ARGS__)
#define _JSG_SEMI_12(op, p, a, ...) op(p, a) _JSG_SEMI_11(op, p, __VA_ARGS__)
#define _JSG_SEMI_13(op, p, a, ...) op(p, a) _JSG_SEMI_12(op, p, __VA_ARGS__)
#define _JSG_SEMI_14(op, p, a, ...) op(p, a) _JSG_SEMI_13(op, p, __VA_ARGS__)
#define _JSG_SEMI_15(op, p, a, ...) op(p, a) _JSG_SEMI_14(op, p, __VA_ARGS__)
#define _JSG_SEMI_16(op, p, a, ...) op(p, a) _JSG_SEMI_15(op, p, __VA_ARGS__)
#define _JSG_SEMI_17(op, p, a, ...) op(p, a) _JSG_SEMI_16(op, p, __VA_ARGS__)
#define _JSG_SEMI_18(op, p, a, ...) op(p, a) _JSG_SEMI_17(op, p, __VA_ARGS__)
#define _JSG_SEMI_19(op, p, a, ...) op(p, a) _JSG_SEMI_18(op, p, __VA_ARGS__)
#define _JSG_SEMI_20(op, p, a, ...) op(p, a) _JSG_SEMI_19(op, p, __VA_ARGS__)
#define _JSG_SEMI_NARG_(_1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12, _13, _14, _15, _16, _17, \
    _18, _19, _20, N, ...)                                                                         \
  N
#define _JSG_SEMI_NARG(...)                                                                        \
  _JSG_SEMI_NARG_(__VA_ARGS__, 20, 19, 18, 17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, \
      1, 0)
#define _JSG_SEMI_DISPATCH2(N, op, p, ...) _JSG_SEMI_##N(op, p, __VA_ARGS__)
#define _JSG_SEMI_DISPATCH(N, op, p, ...) _JSG_SEMI_DISPATCH2(N, op, p, __VA_ARGS__)
#define JSG_FOR_EACH_SEMICOLON(op, p, ...)                                                         \
  _JSG_SEMI_DISPATCH(_JSG_SEMI_NARG(__VA_ARGS__), op, p, __VA_ARGS__)

// JSG_TRY / JSG_CATCH (matches upstream jsg.h semantics)
namespace _ {
class JsgCatchScope {
 public:
  explicit JsgCatchScope(Lock& js): js(js) {}
  void catchException() {
    JSContext* ctx = js.getContext();
    try {
      throw;
    } catch (JsExceptionThrown&) {
      caught = Value(ctx, JS_GetException(ctx), true);
    } catch (kj::Exception& e) {
      caught = Value(ctx, kjExceptionToQuickJsValue(ctx, kj::mv(e)), true);
    }
  }
  Value& getCaughtException() {
    return caught;
  }

 private:
  Lock& js;
  Value caught;
};
}  // namespace _

#define JSG_TRY(js)                                                                                \
  KJ_SILENCE_SHADOWING_BEGIN                                                                       \
  if (::workerd::jsg::_::JsgCatchScope _jsgTryCatch(js); true) try KJ_SILENCE_SHADOWING_END

#define JSG_CATCH(exception, ...)                                                                  \
  catch (...) {                                                                                    \
    _jsgTryCatch.catchException();                                                                 \
    goto KJ_UNIQUE_NAME(_jsgTryCatchHandler);                                                      \
  }                                                                                                \
  else KJ_UNIQUE_NAME(_jsgTryCatchHandler)                                                         \
      : if (auto& exception = _jsgTryCatch.getCaughtException(); false) {}                         \
  else

}  // namespace workerd::jsg
