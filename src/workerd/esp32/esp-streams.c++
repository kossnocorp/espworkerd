// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-streams.h>

#include <per_isolate/webstreams-bundle.h>
#include <workerd/api/basics.h>
#include <workerd/esp32/esp-io-context.h>
#include <workerd/esp32/esp-worker.h>

#include <kj/map.h>
#include <kj/vector.h>

#include <cstring>

namespace workerd::esp32 {

namespace {

// Encodes a JS string to UTF-8 bytes, replacing unpaired UTF-16 surrogates with U+FFFD
// per the WHATWG Encoding Standard (used by utils.encodeUtf8 in webstreams/encoding.ts).
JSValue encodeUtf8Uint8Array(JSContext* ctx, JSValueConst strVal) {
  size_t len16 = 0;
  const uint16_t* u16 = JS_ToCStringLenUTF16(ctx, &len16, strVal);
  if (!u16) {
    return JS_EXCEPTION;
  }

  kj::Vector<uint8_t> out(len16);
  for (size_t i = 0; i < len16; ++i) {
    uint32_t cp = u16[i];
    if (cp >= 0xD800 && cp <= 0xDBFF) {
      if (i + 1 < len16 && u16[i + 1] >= 0xDC00 && u16[i + 1] <= 0xDFFF) {
        cp = 0x10000 + (((cp - 0xD800) << 10) | (u16[i + 1] - 0xDC00));
        ++i;
      } else {
        cp = 0xFFFD;
      }
    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
      cp = 0xFFFD;
    }

    if (cp < 0x80) {
      out.add(static_cast<uint8_t>(cp));
    } else if (cp < 0x800) {
      out.add(static_cast<uint8_t>(0xC0 | (cp >> 6)));
      out.add(static_cast<uint8_t>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.add(static_cast<uint8_t>(0xE0 | (cp >> 12)));
      out.add(static_cast<uint8_t>(0x80 | ((cp >> 6) & 0x3F)));
      out.add(static_cast<uint8_t>(0x80 | (cp & 0x3F)));
    } else {
      out.add(static_cast<uint8_t>(0xF0 | (cp >> 18)));
      out.add(static_cast<uint8_t>(0x80 | ((cp >> 12) & 0x3F)));
      out.add(static_cast<uint8_t>(0x80 | ((cp >> 6) & 0x3F)));
      out.add(static_cast<uint8_t>(0x80 | (cp & 0x3F)));
    }
  }
  JS_FreeCStringUTF16(ctx, u16);

  return JS_NewUint8ArrayCopy(ctx, out.begin(), out.size());
}

const PerIsolateBytecodeModule* findBytecodeModule(kj::StringPtr spec) {
  for (size_t i = 0; i < kPerIsolateWebStreamsModuleCount; ++i) {
    if (spec == kPerIsolateWebStreamsModules[i].name) {
      return &kPerIsolateWebStreamsModules[i];
    }
  }
  return nullptr;
}

kj::StringPtr normalizeSpec(kj::StringPtr spec) {
  if (spec.startsWith("./"_kj)) {
    return spec.slice(2);
  }
  return spec;
}

// Helper struct unpacked inside awaitJs() while jsg::Lock is held.
struct StreamReadChunk {
  bool done = false;
  kj::Array<kj::byte> bytes;
};

}  // namespace

}  // namespace workerd::esp32

namespace workerd::jsg {

template <>
struct Converter<workerd::esp32::StreamReadChunk> {
  static workerd::esp32::StreamReadChunk unwrap(Lock& js, JSValueConst v) {
    JSContext* ctx = js.getContext();
    workerd::esp32::StreamReadChunk out;
    if (!JS_IsObject(v)) {
      throwJsTypeError(ctx, "Stream read result must be an object");
    }
    JSValue doneVal = JS_GetPropertyStr(ctx, v, "done");
    if (JS_IsException(doneVal)) {
      throw JsExceptionThrown();
    }
    int isDone = JS_ToBool(ctx, doneVal);
    JS_FreeValue(ctx, doneVal);
    if (isDone < 0) {
      throw JsExceptionThrown();
    }
    if (isDone) {
      out.done = true;
      return out;
    }

    JSValue chunkVal = JS_GetPropertyStr(ctx, v, "value");
    if (JS_IsException(chunkVal)) {
      throw JsExceptionThrown();
    }
    KJ_DEFER(JS_FreeValue(ctx, chunkVal));

    if (JS_IsUndefined(chunkVal) || JS_IsNull(chunkVal)) {
      out.bytes = kj::heapArray<kj::byte>(0);
      return out;
    }

    // TypedArray / DataView
    if (JS_GetTypedArrayType(chunkVal) >= 0 || JS_IsDataView(chunkVal)) {
      size_t byteOffset = 0, byteLen = 0, bytesPerElem = 0;
      JSValue ab = JS_GetTypedArrayBuffer(ctx, chunkVal, &byteOffset, &byteLen, &bytesPerElem);
      if (JS_IsException(ab)) {
        throw JsExceptionThrown();
      }
      size_t abLen = 0;
      uint8_t* ptr = JS_GetArrayBuffer(ctx, &abLen, ab);
      auto bytes = kj::heapArray<kj::byte>(byteLen);
      if (ptr != nullptr && byteLen > 0) {
        std::memcpy(bytes.begin(), ptr + byteOffset, byteLen);
      }
      JS_FreeValue(ctx, ab);
      out.bytes = kj::mv(bytes);
      return out;
    }

    // ArrayBuffer
    if (JS_IsArrayBuffer(chunkVal)) {
      size_t abLen = 0;
      uint8_t* ptr = JS_GetArrayBuffer(ctx, &abLen, chunkVal);
      auto bytes = kj::heapArray<kj::byte>(abLen);
      if (ptr != nullptr && abLen > 0) {
        std::memcpy(bytes.begin(), ptr, abLen);
      }
      out.bytes = kj::mv(bytes);
      return out;
    }

    // String chunk (convenience for JS streams)
    if (JS_IsString(chunkVal)) {
      size_t strLen = 0;
      const char* s = JS_ToCStringLen(ctx, &strLen, chunkVal);
      if (!s) {
        throw JsExceptionThrown();
      }
      auto bytes = kj::heapArray<kj::byte>(strLen);
      if (strLen > 0) {
        std::memcpy(bytes.begin(), s, strLen);
      }
      JS_FreeCString(ctx, s);
      out.bytes = kj::mv(bytes);
      return out;
    }

    throwJsTypeError(ctx, "This ReadableStream did not return bytes.");
  }
};

}  // namespace workerd::jsg

namespace workerd::esp32 {

class PerIsolateStreamsStateImpl final: public PerIsolateStreamsState {
 public:
  bool coreLoaded = false;
  bool identityLoaded = false;
  bool encodingLoaded = false;

  kj::HashMap<kj::String, jsg::Value> moduleCache;
  kj::HashSet<kj::String> loadingModules;
  kj::HashMap<kj::String, jsg::Value> privateSymbols;

  jsg::Value compatFlagsObj;
  jsg::Value autogatesObj;
  jsg::Value utilsObj;
  jsg::Value requireFn;
  jsg::Value primordialsObj;

  // Cached cppExports & captured stream helpers (populated when coreLoaded == true).
  jsg::Value cppExports;
  jsg::Value readableStreamBrandSymbol;
  jsg::Value createBytesStreamHelper;
  jsg::Value createPullStreamHelper;
  jsg::Value readableGetReaderFn;
  jsg::Value readerReadFn;
  jsg::Value readerCancelFn;
  jsg::Value consumeToAbHelper;

  JSValue getOrCreatePrivateSymbol(jsg::Lock& js, kj::StringPtr name) {
    JSContext* ctx = js.getContext();
    KJ_IF_SOME(existing, privateSymbols.find(name)) {
      return JS_DupValue(ctx, existing.raw());
    }
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue symCtor = JS_GetPropertyStr(ctx, global, "Symbol");
    JS_FreeValue(ctx, global);
    JSValue nameStr = JS_NewStringLen(ctx, name.cStr(), name.size());
    JSValue sym = JS_Call(ctx, symCtor, JS_UNDEFINED, 1, &nameStr);
    JS_FreeValue(ctx, nameStr);
    JS_FreeValue(ctx, symCtor);
    if (JS_IsException(sym)) {
      return JS_EXCEPTION;
    }
    privateSymbols.insert(kj::str(name), jsg::Value(ctx, sym, false));
    return sym;
  }

  JSValue requireModule(jsg::Lock& js, kj::StringPtr rawSpec) {
    JSContext* ctx = js.getContext();
    kj::StringPtr spec = normalizeSpec(rawSpec);
    KJ_IF_SOME(cached, moduleCache.find(spec)) {
      return JS_DupValue(ctx, cached.raw());
    }
    if (loadingModules.contains(spec)) {
      return JS_ThrowInternalError(
          ctx, "Circular require() detected in per-isolate bootstrap: %.*s",
          static_cast<int>(spec.size()), spec.cStr());
    }
    const PerIsolateBytecodeModule* mod = findBytecodeModule(spec);
    if (mod == nullptr) {
      return JS_ThrowReferenceError(
          ctx, "Unknown per-isolate bootstrap module: %.*s",
          static_cast<int>(spec.size()), spec.cStr());
    }

    loadingModules.insert(kj::str(spec));
    KJ_DEFER({ loadingModules.eraseMatch(spec); });

    JSValue bcObj = JS_ReadObject(ctx, mod->data, mod->size, JS_READ_OBJ_BYTECODE);
    if (JS_IsException(bcObj)) {
      return JS_EXCEPTION;
    }
    JSValue moduleFn = JS_EvalFunction(ctx, bcObj);
    if (JS_IsException(moduleFn)) {
      return JS_EXCEPTION;
    }

    JSValue exportsObj = JS_NewObject(ctx);
    JSValue moduleObj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, moduleObj, "exports", JS_DupValue(ctx, exportsObj));

    JSValue argv[7];
    argv[0] = requireFn.raw();
    argv[1] = moduleObj;
    argv[2] = exportsObj;
    argv[3] = compatFlagsObj.raw();
    argv[4] = autogatesObj.raw();
    argv[5] = primordialsObj.isEmpty() ? JS_UNDEFINED : primordialsObj.raw();
    argv[6] = utilsObj.raw();

    JSValue callRes = JS_Call(ctx, moduleFn, JS_UNDEFINED, 7, argv);
    JS_FreeValue(ctx, moduleFn);
    JS_FreeValue(ctx, exportsObj);
    if (JS_IsException(callRes)) {
      JS_FreeValue(ctx, moduleObj);
      return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, callRes);

    JSValue finalExports = JS_GetPropertyStr(ctx, moduleObj, "exports");
    JS_FreeValue(ctx, moduleObj);
    if (JS_IsException(finalExports)) {
      return JS_EXCEPTION;
    }

    moduleCache.insert(kj::str(spec), jsg::Value(ctx, finalExports, false));
    return finalExports;
  }

  void initBootstrapEnvironment(jsg::Lock& js) {
    JSContext* ctx = js.getContext();

    JSValue cf = JS_NewObject(ctx);
    JS_FreezeObject(ctx, cf);
    compatFlagsObj = jsg::Value(ctx, cf, true);

    JSValue ag = JS_NewObject(ctx);
    JS_FreezeObject(ctx, ag);
    autogatesObj = jsg::Value(ctx, ag, true);

    // Build `utils` pseudo-global matching what src/per_isolate/webstreams/*.ts expects.
    JSValue u = JS_NewObject(ctx);
    auto setUtil = [&](const char* name, auto&& fn) {
      auto cb = js.makeNativeCallback(kj::fwd<decltype(fn)>(fn));
      JS_SetPropertyStr(ctx, u, name, JS_DupValue(ctx, cb.raw()));
    };

    setUtil("isArrayBuffer", [](jsg::Lock&, int argc, JSValueConst* argv) -> JSValue {
      return JS_NewBool(nullptr, argc >= 1 && JS_IsArrayBuffer(argv[0]));
    });
    setUtil("isArrayBufferView", [](jsg::Lock&, int argc, JSValueConst* argv) -> JSValue {
      return JS_NewBool(
          nullptr, argc >= 1 && (JS_GetTypedArrayType(argv[0]) >= 0 || JS_IsDataView(argv[0])));
    });
    setUtil("isSharedArrayBuffer", [](jsg::Lock&, int, JSValueConst*) -> JSValue {
      return JS_FALSE;
    });
    setUtil("isUint8Array", [](jsg::Lock&, int argc, JSValueConst* argv) -> JSValue {
      return JS_NewBool(nullptr, argc >= 1 && JS_GetTypedArrayType(argv[0]) == JS_TYPED_ARRAY_UINT8);
    });
    setUtil("isDataView", [](jsg::Lock&, int argc, JSValueConst* argv) -> JSValue {
      return JS_NewBool(nullptr, argc >= 1 && JS_IsDataView(argv[0]));
    });
    setUtil("isPromise", [](jsg::Lock&, int argc, JSValueConst* argv) -> JSValue {
      return JS_NewBool(nullptr, argc >= 1 && JS_IsPromise(argv[0]));
    });
    setUtil("markPromiseHandled", [](jsg::Lock&, int, JSValueConst*) -> JSValue {
      return JS_UNDEFINED;
    });
    setUtil("getPrivateSymbol", [this](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
      JSContext* c = cbJs.getContext();
      if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(c, "getPrivateSymbol() expects a string argument");
      }
      size_t len = 0;
      const char* s = JS_ToCStringLen(c, &len, argv[0]);
      if (!s) return JS_EXCEPTION;
      JSValue sym = getOrCreatePrivateSymbol(cbJs, kj::StringPtr(s, len));
      JS_FreeCString(c, s);
      return sym;
    });
    setUtil("utf8Length", [](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
      JSContext* c = cbJs.getContext();
      if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(c, "utf8Length() expects a string argument");
      }
      size_t len = 0;
      const char* s = JS_ToCStringLen(c, &len, argv[0]);
      if (!s) return JS_EXCEPTION;
      JS_FreeCString(c, s);
      return JS_NewInt64(c, static_cast<int64_t>(len));
    });
    setUtil("encodeUtf8", [](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
      JSContext* c = cbJs.getContext();
      if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(c, "encodeUtf8() expects a string argument");
      }
      return encodeUtf8Uint8Array(c, argv[0]);
    });
    setUtil("addAbortAlgorithm", [](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
      JSContext* c = cbJs.getContext();
      if (argc < 2) {
        return JS_ThrowTypeError(c, "addAbortAlgorithm() expects (signal, algorithm)");
      }
      auto maybeSignal = jsg::tryFromQuickJs<jsg::Ref<api::AbortSignal>>(cbJs, argv[0]);
      KJ_IF_SOME(signal, maybeSignal) {
        if (!JS_IsFunction(c, argv[1])) {
          return JS_ThrowTypeError(c, "addAbortAlgorithm() expects a function");
        }
        auto reg = signal->addAbortAlgorithm(
            cbJs, jsg::Function<void()>(jsg::Value(c, argv[1], false)));
        auto handle = cbJs.alloc<api::AbortAlgorithmHandle>(kj::mv(reg));
        return jsg::toQuickJs(cbJs, kj::mv(handle));
      } else {
        return JS_ThrowTypeError(c, "addAbortAlgorithm() expects an AbortSignal");
      }
    });

    JS_FreezeObject(ctx, u);
    utilsObj = jsg::Value(ctx, u, true);

    auto reqCb = js.makeNativeCallback(
        [this](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
          JSContext* c = cbJs.getContext();
          if (argc < 1 || !JS_IsString(argv[0])) {
            return JS_ThrowTypeError(c, "require() expects a string module specifier");
          }
          size_t len = 0;
          const char* s = JS_ToCStringLen(c, &len, argv[0]);
          if (!s) return JS_EXCEPTION;
          JSValue res = requireModule(cbJs, kj::StringPtr(s, len));
          JS_FreeCString(c, s);
          return res;
        });
    requireFn = jsg::Value(ctx, reqCb.raw(), false);
  }

  void ensurePrimordialsLoaded(jsg::Lock& js) {
    if (!primordialsObj.isEmpty()) return;
    JSContext* ctx = js.getContext();
    JSValue p = requireModule(js, "primordials"_kj);
    if (JS_IsException(p)) {
      throw jsg::quickJsExceptionToKj(ctx);
    }
    primordialsObj = jsg::Value(ctx, p, true);

    JSValue ser = requireModule(js, "serialization"_kj);
    if (JS_IsException(ser)) {
      throw jsg::quickJsExceptionToKj(ctx);
    }
    JS_FreeValue(ctx, ser);
  }

  void defineGlobalDataProperty(JSContext* ctx, JSValueConst global, const char* name, JSValue val) {
    JSAtom atom = JS_NewAtom(ctx, name);
    JS_DefinePropertyValue(
        ctx, global, atom, val, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    JS_FreeAtom(ctx, atom);
  }

  void ensureCoreLoaded(jsg::Lock& js) {
    if (coreLoaded) return;
    JSContext* ctx = js.getContext();
    ensurePrimordialsLoaded(js);

    auto reqChecked = [&](kj::StringPtr name) -> JSValue {
      JSValue v = requireModule(js, name);
      if (JS_IsException(v)) {
        throw jsg::quickJsExceptionToKj(ctx);
      }
      return v;
    };

    JSValue readable = reqChecked("webstreams/readable"_kj);
    JSValue writable = reqChecked("webstreams/writable"_kj);
    JSValue transform = reqChecked("webstreams/transform"_kj);
    JSValue strategies = reqChecked("webstreams/strategies"_kj);
    JSValue cppExp = reqChecked("webstreams/cpp_exports"_kj);

    JSValue global = JS_GetGlobalObject(ctx);
    auto installFrom = [&](JSValueConst mod, const char* exportName) {
      JSValue v = JS_GetPropertyStr(ctx, mod, exportName);
      defineGlobalDataProperty(ctx, global, exportName, v);
    };

    installFrom(readable, "ReadableStream");
    installFrom(readable, "ReadableStreamDefaultReader");
    installFrom(readable, "ReadableStreamBYOBReader");
    installFrom(readable, "ReadableStreamDefaultController");
    installFrom(readable, "ReadableByteStreamController");
    installFrom(readable, "ReadableStreamBYOBRequest");

    installFrom(writable, "WritableStream");
    installFrom(writable, "WritableStreamDefaultWriter");
    installFrom(writable, "WritableStreamDefaultController");

    installFrom(transform, "TransformStream");
    installFrom(transform, "TransformStreamDefaultController");

    installFrom(strategies, "ByteLengthQueuingStrategy");
    installFrom(strategies, "CountQueuingStrategy");

    // Capture internal bridge helpers before any user code can touch prototypes.
    JSValue rsCtor = JS_GetPropertyStr(ctx, readable, "ReadableStream");
    JSValue rsProto = JS_GetPropertyStr(ctx, rsCtor, "prototype");
    JSValue getReader = JS_GetPropertyStr(ctx, rsProto, "getReader");
    JS_FreeValue(ctx, rsProto);

    JSValue rdrCtor = JS_GetPropertyStr(ctx, readable, "ReadableStreamDefaultReader");
    JSValue rdrProto = JS_GetPropertyStr(ctx, rdrCtor, "prototype");
    JSValue rdrRead = JS_GetPropertyStr(ctx, rdrProto, "read");
    JSValue rdrCancel = JS_GetPropertyStr(ctx, rdrProto, "cancel");
    JS_FreeValue(ctx, rdrProto);
    JS_FreeValue(ctx, rdrCtor);

    // Compile tiny bridge helpers using captured constructors/exports.
    static constexpr const char kBridgeHelperSrc[] =
        "(function(RS, consumeRec) {\n"
        "  return {\n"
        "    createBytesStream(u8) {\n"
        "      return new RS({\n"
        "        type: 'bytes',\n"
        "        start(controller) {\n"
        "          if (u8 && u8.byteLength > 0) controller.enqueue(u8);\n"
        "          controller.close();\n"
        "        },\n"
        "      });\n"
        "    },\n"
        "    createPullStream(pullChunkFn, cancelFn) {\n"
        "      return new RS({\n"
        "        type: 'bytes',\n"
        "        async pull(controller) {\n"
        "          const chunk = await pullChunkFn();\n"
        "          if (chunk === null || chunk === undefined) {\n"
        "            controller.close();\n"
        "          } else if (chunk.byteLength > 0) {\n"
        "            controller.enqueue(chunk);\n"
        "          }\n"
        "        },\n"
        "        cancel(reason) {\n"
        "          return cancelFn(reason);\n"
        "        },\n"
        "      });\n"
        "    },\n"
        "    consumeToAb(stream, limit) {\n"
        "      return consumeRec(stream, limit).then((rec) => rec.buffer);\n"
        "    },\n"
        "  };\n"
        "})\n";
    JSValue helperFactory = JS_Eval(ctx, kBridgeHelperSrc, sizeof(kBridgeHelperSrc) - 1,
        "<esp-streams-bridge>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(helperFactory)) {
      JS_FreeValue(ctx, rsCtor);
      JS_FreeValue(ctx, getReader);
      JS_FreeValue(ctx, rdrRead);
      JS_FreeValue(ctx, rdrCancel);
      JS_FreeValue(ctx, global);
      JS_FreeValue(ctx, readable);
      JS_FreeValue(ctx, writable);
      JS_FreeValue(ctx, transform);
      JS_FreeValue(ctx, strategies);
      JS_FreeValue(ctx, cppExp);
      throw jsg::quickJsExceptionToKj(ctx);
    }
    JSValue consumeRec = JS_GetPropertyStr(ctx, cppExp, "consumeReadableStreamAsArrayBufferRecord");
    JSValue helperArgs[2] = { rsCtor, consumeRec };
    JSValue helpers = JS_Call(ctx, helperFactory, JS_UNDEFINED, 2, helperArgs);
    JS_FreeValue(ctx, helperFactory);
    JS_FreeValue(ctx, consumeRec);
    JS_FreeValue(ctx, rsCtor);
    if (JS_IsException(helpers)) {
      JS_FreeValue(ctx, getReader);
      JS_FreeValue(ctx, rdrRead);
      JS_FreeValue(ctx, rdrCancel);
      JS_FreeValue(ctx, global);
      JS_FreeValue(ctx, readable);
      JS_FreeValue(ctx, writable);
      JS_FreeValue(ctx, transform);
      JS_FreeValue(ctx, strategies);
      JS_FreeValue(ctx, cppExp);
      throw jsg::quickJsExceptionToKj(ctx);
    }

    createBytesStreamHelper =
        jsg::Value(ctx, JS_GetPropertyStr(ctx, helpers, "createBytesStream"), true);
    createPullStreamHelper =
        jsg::Value(ctx, JS_GetPropertyStr(ctx, helpers, "createPullStream"), true);
    consumeToAbHelper =
        jsg::Value(ctx, JS_GetPropertyStr(ctx, helpers, "consumeToAb"), true);
    JS_FreeValue(ctx, helpers);

    readableGetReaderFn = jsg::Value(ctx, getReader, true);
    readerReadFn = jsg::Value(ctx, rdrRead, true);
    readerCancelFn = jsg::Value(ctx, rdrCancel, true);
    cppExports = jsg::Value(ctx, cppExp, true);
    readableStreamBrandSymbol =
        jsg::Value(ctx, getOrCreatePrivateSymbol(js, "kReadableStreamBrand"_kj), true);

    JS_FreeValue(ctx, global);
    JS_FreeValue(ctx, readable);
    JS_FreeValue(ctx, writable);
    JS_FreeValue(ctx, transform);
    JS_FreeValue(ctx, strategies);

    coreLoaded = true;
  }

  void ensureIdentityLoaded(jsg::Lock& js) {
    if (identityLoaded) return;
    ensureCoreLoaded(js);
    JSContext* ctx = js.getContext();
    JSValue mod = requireModule(js, "webstreams/identity"_kj);
    if (JS_IsException(mod)) {
      throw jsg::quickJsExceptionToKj(ctx);
    }
    JSValue global = JS_GetGlobalObject(ctx);
    defineGlobalDataProperty(ctx, global, "IdentityTransformStream",
        JS_GetPropertyStr(ctx, mod, "IdentityTransformStream"));
    defineGlobalDataProperty(ctx, global, "FixedLengthStream",
        JS_GetPropertyStr(ctx, mod, "FixedLengthStream"));
    JS_FreeValue(ctx, global);
    JS_FreeValue(ctx, mod);
    identityLoaded = true;
  }

  void ensureEncodingLoaded(jsg::Lock& js) {
    if (encodingLoaded) return;
    ensureCoreLoaded(js);
    JSContext* ctx = js.getContext();
    JSValue mod = requireModule(js, "webstreams/encoding"_kj);
    if (JS_IsException(mod)) {
      throw jsg::quickJsExceptionToKj(ctx);
    }
    JSValue global = JS_GetGlobalObject(ctx);
    defineGlobalDataProperty(ctx, global, "TextEncoderStream",
        JS_GetPropertyStr(ctx, mod, "TextEncoderStream"));
    defineGlobalDataProperty(ctx, global, "TextDecoderStream",
        JS_GetPropertyStr(ctx, mod, "TextDecoderStream"));
    JS_FreeValue(ctx, global);
    JS_FreeValue(ctx, mod);
    encodingLoaded = true;
  }

  void installLazyGlobal(jsg::Lock& js, const char* name, int group) {
    JSContext* ctx = js.getContext();
    JSValue global = JS_GetGlobalObject(ctx);
    kj::String nameCopy = kj::str(name);
    auto getter = js.makeNativeCallback(
        [this, name = kj::mv(nameCopy), group](jsg::Lock& cbJs, int, JSValueConst*) -> JSValue {
          JSContext* c = cbJs.getContext();
          try {
            if (group == 0) {
              ensureCoreLoaded(cbJs);
            } else if (group == 1) {
              ensureIdentityLoaded(cbJs);
            } else {
              ensureEncodingLoaded(cbJs);
            }
          } catch (kj::Exception& e) {
            return JS_ThrowInternalError(c, "%s", e.getDescription().cStr());
          }
          JSValue g = JS_GetGlobalObject(c);
          JSValue v = JS_GetPropertyStr(c, g, name.cStr());
          JS_FreeValue(c, g);
          return v;
        });
    kj::String setterName = kj::str(name);
    auto setter = js.makeNativeCallback(
        [name = kj::mv(setterName)](jsg::Lock& cbJs, int argc, JSValueConst* argv) -> JSValue {
          JSContext* c = cbJs.getContext();
          JSValue g = JS_GetGlobalObject(c);
          JSAtom a = JS_NewAtom(c, name.cStr());
          JS_DefinePropertyValue(c, g, a,
              argc >= 1 ? JS_DupValue(c, argv[0]) : JS_UNDEFINED,
              JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
          JS_FreeAtom(c, a);
          JS_FreeValue(c, g);
          return JS_UNDEFINED;
        });

    JSAtom atom = JS_NewAtom(ctx, name);
    JS_DefineProperty(ctx, global, atom, JS_UNDEFINED, getter.raw(), setter.raw(),
        JS_PROP_HAS_GET | JS_PROP_HAS_SET | JS_PROP_HAS_CONFIGURABLE | JS_PROP_CONFIGURABLE);
    JS_FreeAtom(ctx, atom);
    JS_FreeValue(ctx, global);
  }
};

namespace {

PerIsolateStreamsStateImpl& getState(jsg::Lock& js) {
  return static_cast<PerIsolateStreamsStateImpl&>(Worker::Isolate::from(js).getStreamsState());
}

}  // namespace

kj::Own<PerIsolateStreamsState> installPerIsolateWebStreams(jsg::Lock& js, bool eager) {
  auto state = kj::heap<PerIsolateStreamsStateImpl>();
  state->initBootstrapEnvironment(js);

  if (eager) {
    state->ensureCoreLoaded(js);
  } else {
    static constexpr const char* kCoreGlobals[] = {
        "ReadableStream",
        "ReadableStreamDefaultReader",
        "ReadableStreamBYOBReader",
        "ReadableStreamDefaultController",
        "ReadableByteStreamController",
        "ReadableStreamBYOBRequest",
        "WritableStream",
        "WritableStreamDefaultWriter",
        "WritableStreamDefaultController",
        "TransformStream",
        "TransformStreamDefaultController",
        "ByteLengthQueuingStrategy",
        "CountQueuingStrategy",
    };
    for (const char* name: kCoreGlobals) {
      state->installLazyGlobal(js, name, /*group=*/0);
    }
  }

  // Always install optional transform extensions lazily so they cost zero RAM unless used.
  state->installLazyGlobal(js, "IdentityTransformStream", /*group=*/1);
  state->installLazyGlobal(js, "FixedLengthStream", /*group=*/1);
  state->installLazyGlobal(js, "TextEncoderStream", /*group=*/2);
  state->installLazyGlobal(js, "TextDecoderStream", /*group=*/2);

  return state;
}

bool isReadableStream(jsg::Lock& js, JSValueConst val) {
  if (!JS_IsObject(val)) return false;
  auto& state = getState(js);
  if (!state.coreLoaded || state.readableStreamBrandSymbol.isEmpty()) {
    // If core Web Streams has never been loaded, no value can be a ReadableStream.
    return false;
  }
  JSContext* ctx = js.getContext();
  JSAtom brandAtom = JS_ValueToAtom(ctx, state.readableStreamBrandSymbol.raw());
  int has = JS_HasProperty(ctx, val, brandAtom);
  JS_FreeAtom(ctx, brandAtom);
  return has > 0;
}

jsg::JsValue createBytesReadableStream(jsg::Lock& js, kj::ArrayPtr<const kj::byte> bytes) {
  auto& state = getState(js);
  state.ensureCoreLoaded(js);
  JSContext* ctx = js.getContext();

  JSValue u8 = JS_UNDEFINED;
  if (bytes.size() > 0) {
    u8 = JS_NewUint8ArrayCopy(ctx, bytes.begin(), bytes.size());
    if (JS_IsException(u8)) {
      throw jsg::JsExceptionThrown();
    }
  }
  JSValue stream = JS_Call(ctx, state.createBytesStreamHelper.raw(), JS_UNDEFINED, 1, &u8);
  JS_FreeValue(ctx, u8);
  if (JS_IsException(stream)) {
    throw jsg::JsExceptionThrown();
  }
  return jsg::JsValue(ctx, stream, true);
}

ReadableStreamHandle createPullReadableStream(
    jsg::Lock& js,
    kj::Function<JSValue(jsg::Lock&, int, JSValueConst*)> pullChunkFn,
    kj::Function<JSValue(jsg::Lock&, int, JSValueConst*)> cancelFn) {
  auto& state = getState(js);
  state.ensureCoreLoaded(js);
  JSContext* ctx = js.getContext();

  auto pullCb = js.makeNativeCallback(kj::mv(pullChunkFn));
  auto cancelCb = js.makeNativeCallback(kj::mv(cancelFn));
  JSValue args[2] = { pullCb.raw(), cancelCb.raw() };
  JSValue stream = JS_Call(ctx, state.createPullStreamHelper.raw(), JS_UNDEFINED, 2, args);
  if (JS_IsException(stream)) {
    throw jsg::JsExceptionThrown();
  }
  return ReadableStreamHandle(jsg::Value(ctx, stream, true));
}

bool isReadableStreamDisturbed(jsg::Lock& js, const ReadableStreamHandle& stream) {
  if (!stream.isValid()) return false;
  auto& state = getState(js);
  state.ensureCoreLoaded(js);
  JSContext* ctx = js.getContext();
  JSValue fn = JS_GetPropertyStr(ctx, state.cppExports.raw(), "getReadableStreamIsDisturbed");
  JSValue arg = stream.raw();
  JSValue res = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
  JS_FreeValue(ctx, fn);
  if (JS_IsException(res)) {
    JS_GetException(ctx);
    return false;
  }
  int b = JS_ToBool(ctx, res);
  JS_FreeValue(ctx, res);
  return b > 0;
}

bool isReadableStreamLocked(jsg::Lock& js, const ReadableStreamHandle& stream) {
  if (!stream.isValid()) return false;
  auto& state = getState(js);
  state.ensureCoreLoaded(js);
  JSContext* ctx = js.getContext();
  JSValue fn = JS_GetPropertyStr(ctx, state.cppExports.raw(), "isReadableStreamLocked");
  JSValue arg = stream.raw();
  JSValue res = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
  JS_FreeValue(ctx, fn);
  if (JS_IsException(res)) {
    JS_GetException(ctx);
    return false;
  }
  int b = JS_ToBool(ctx, res);
  JS_FreeValue(ctx, res);
  return b > 0;
}

TeedStreams teeReadableStream(jsg::Lock& js, const ReadableStreamHandle& stream) {
  auto& state = getState(js);
  state.ensureCoreLoaded(js);
  JSContext* ctx = js.getContext();
  JSValue fn = JS_GetPropertyStr(ctx, state.cppExports.raw(), "readableStreamTee");
  JSValue arg = stream.raw();
  JSValue arr = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
  JS_FreeValue(ctx, fn);
  if (JS_IsException(arr)) {
    throw jsg::JsExceptionThrown();
  }
  JSValue b1 = JS_GetPropertyUint32(ctx, arr, 0);
  JSValue b2 = JS_GetPropertyUint32(ctx, arr, 1);
  JS_FreeValue(ctx, arr);
  if (JS_IsException(b1) || JS_IsException(b2)) {
    JS_FreeValue(ctx, b1);
    JS_FreeValue(ctx, b2);
    throw jsg::JsExceptionThrown();
  }
  return TeedStreams{
      ReadableStreamHandle(jsg::Value(ctx, b1, true)),
      ReadableStreamHandle(jsg::Value(ctx, b2, true)),
  };
}

jsg::JsValue consumeReadableStreamToArrayBuffer(
    jsg::Lock& js, const ReadableStreamHandle& stream, size_t maxBytes) {
  auto& state = getState(js);
  state.ensureCoreLoaded(js);
  JSContext* ctx = js.getContext();
  JSValue args[2];
  args[0] = stream.raw();
  args[1] = JS_NewBigUint64(ctx, static_cast<uint64_t>(maxBytes));
  JSValue p = JS_Call(ctx, state.consumeToAbHelper.raw(), JS_UNDEFINED, 2, args);
  JS_FreeValue(ctx, args[1]);
  if (JS_IsException(p)) {
    throw jsg::JsExceptionThrown();
  }
  return jsg::JsValue(ctx, p, true);
}

kj::Promise<void> pumpReadableStreamToKj(
    jsg::Lock& js,
    ReadableStreamHandle stream,
    kj::Own<kj::AsyncOutputStream> out,
    IoContext& ioCtx) {
  auto& state = getState(js);
  state.ensureCoreLoaded(js);
  JSContext* ctx = js.getContext();

  // Acquire default reader via captured ReadableStream.prototype.getReader.
  JSValue readerVal = JS_Call(ctx, state.readableGetReaderFn.raw(), stream.raw(), 0, nullptr);
  if (JS_IsException(readerVal)) {
    return jsg::quickJsExceptionToKj(ctx);
  }

  struct Pump {
    jsg::Value reader;
    kj::Own<kj::AsyncOutputStream> out;
    IoContext& ioCtx;
    bool finished = false;

    void cancelReaderInLock(jsg::Lock& cbJs, kj::StringPtr reason) {
      if (finished || reader.isEmpty()) return;
      finished = true;
      auto& st = getState(cbJs);
      JSContext* c = cbJs.getContext();
      JSValue reasonStr = JS_NewStringLen(c, reason.cStr(), reason.size());
      JSValue res = JS_Call(c, st.readerCancelFn.raw(), reader.raw(), 1, &reasonStr);
      JS_FreeValue(c, reasonStr);
      if (JS_IsException(res)) {
        JS_GetException(c);
      } else {
        JS_FreeValue(c, res);
      }
      reader.reset();
    }

    kj::Promise<void> step(jsg::Lock& stepJs) {
      auto& st = getState(stepJs);
      JSContext* c = stepJs.getContext();
      JSValue readPromise = JS_Call(c, st.readerReadFn.raw(), reader.raw(), 0, nullptr);
      if (JS_IsException(readPromise)) {
        finished = true;
        reader.reset();
        return jsg::quickJsExceptionToKj(c);
      }
      stepJs.drainMicrotasks();
      auto kjRead = jsg::awaitJs<StreamReadChunk>(
          stepJs, jsg::Promise<StreamReadChunk>(jsg::Value(c, readPromise, true)));
      return kjRead.then([this](StreamReadChunk chunk) -> kj::Promise<void> {
        if (chunk.done) {
          finished = true;
          ioCtx.runInJsLock([this](jsg::Lock&) { reader.reset(); });
          return kj::READY_NOW;
        }
        kj::Promise<void> writePromise = chunk.bytes.size() > 0
            ? out->write(chunk.bytes.asPtr())
            : kj::Promise<void>(kj::READY_NOW);
        return writePromise.attach(kj::mv(chunk.bytes))
            .then(
                [this]() -> kj::Promise<void> {
                  kj::Maybe<kj::Promise<void>> next;
                  ioCtx.runInJsLock([this, &next](jsg::Lock& lockJs) {
                    next = step(lockJs);
                  });
                  return kj::mv(KJ_ASSERT_NONNULL(next));
                },
                [this](kj::Exception&& e) -> kj::Promise<void> {
                  ioCtx.runInJsLock([this, &e](jsg::Lock& lockJs) {
                    cancelReaderInLock(lockJs, e.getDescription());
                  });
                  return kj::mv(e);
                });
      });
    }
  };

  auto pump = kj::heap<Pump>(Pump{
      jsg::Value(ctx, readerVal, true),
      kj::mv(out),
      ioCtx,
      false,
  });
  auto promise = pump->step(js);
  return promise.attach(kj::mv(pump));
}

}  // namespace workerd::esp32
