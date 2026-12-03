// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/util/features-config.h>

#if WORKERD_ENABLE_RUST
#include "encoding-legacy.h"
#endif
#include "encoding-shared.h"

#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/jsg/jsg.h>

#if WORKERD_ENABLE_ICU
#include <unicode/ucnv.h>
#endif

namespace workerd::api {

#if WORKERD_ENABLE_ICU
// Decoder implementation that uses ICU's built-in conversion APIs.
// ICU's decoder is fairly comprehensive, covering the full range
// of encodings required by the Encoding specification.
class IcuDecoder final: public Decoder {
 public:
  IcuDecoder(Encoding encoding, UConverter* converter, bool fatal, bool ignoreBom)
      : encoding(encoding),
        inner(converter),
        fatal(fatal),
        ignoreBom(ignoreBom),
        bomSeen(false) {}
  IcuDecoder(IcuDecoder&&) = default;
  IcuDecoder& operator=(IcuDecoder&&) = default;

  static kj::Maybe<IcuDecoder> create(Encoding encoding, bool fatal, bool ignoreBom);

  Encoding getEncoding() const override {
    return encoding;
  }

  kj::Maybe<jsg::JsString> decode(
      jsg::Lock& js, kj::ArrayPtr<const kj::byte> buffer, bool flush = false) override;

  void reset() override;

 private:
  struct ConverterDeleter {
    void operator()(UConverter* pointer) const {
      ucnv_close(pointer);
    }
  };

  Encoding encoding;
  std::unique_ptr<UConverter, ConverterDeleter> inner;

  bool fatal;
  bool ignoreBom;
  bool bomSeen;
};
#else
// Compact WHATWG streaming UTF-8 decoder used when ICU is disabled (e.g., ESP32).
class Utf8Decoder final: public Decoder {
 public:
  Utf8Decoder(bool fatal, bool ignoreBom): fatal(fatal), ignoreBom(ignoreBom) {}
  Utf8Decoder(Utf8Decoder&&) = default;
  Utf8Decoder& operator=(Utf8Decoder&&) = default;

  Encoding getEncoding() const override {
    return Encoding::Utf8;
  }

  kj::Maybe<jsg::JsString> decode(
      jsg::Lock& js, kj::ArrayPtr<const kj::byte> buffer, bool flush = false) override;

  void reset() override;

 private:
  bool fatal = false;
  bool ignoreBom = false;
  bool bomSeen = false;
  uint32_t codePoint = 0;
  uint8_t bytesNeeded = 0;
  uint8_t bytesSeen = 0;
  uint8_t lowerBoundary = 0x80;
  uint8_t upperBoundary = 0xBF;
};
#endif

// Implements the TextDecoder interface as prescribed by:
// https://encoding.spec.whatwg.org/#interface-textdecoder
class TextDecoder final: public jsg::Object {
 public:
#if WORKERD_ENABLE_ICU && WORKERD_ENABLE_RUST
  using DecoderImpl = kj::OneOf<LegacyDecoder, IcuDecoder>;
#elif WORKERD_ENABLE_ICU
  using DecoderImpl = kj::OneOf<IcuDecoder>;
#else
  using DecoderImpl = kj::OneOf<Utf8Decoder>;
#endif

  struct ConstructorOptions {
    bool fatal = false;
    bool ignoreBOM = false;

    JSG_STRUCT(fatal, ignoreBOM);
  };

  struct DecodeOptions {
    bool stream = false;

    JSG_STRUCT(stream);
  };

  static jsg::Ref<TextDecoder> constructor(
      jsg::Lock& js, jsg::Optional<kj::String> label, jsg::Optional<ConstructorOptions> options);

  // The input is read only after options are converted, so an options getter that detaches it
  // leaves nothing to decode. JsBufferSource does not take a bare SharedArrayBuffer, which the
  // byte array catches; that one cannot be detached. C++ callers pass a byte array too.
  using Input = kj::OneOf<jsg::JsBufferSource, kj::Array<kj::byte>>;

  jsg::JsString decode(
      jsg::Lock& js, jsg::Optional<Input> input, jsg::Optional<DecodeOptions> options);

  kj::StringPtr getEncoding();

  bool getFatal() {
    return ctorOptions.fatal;
  }
  bool getIgnoreBom() {
    return ctorOptions.ignoreBOM;
  }

  JSG_RESOURCE_TYPE(TextDecoder, CompatibilityFlags::Reader flags) {
    JSG_METHOD(decode);
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(encoding, getEncoding);
      JSG_READONLY_PROTOTYPE_PROPERTY(fatal, getFatal);
      JSG_READONLY_PROTOTYPE_PROPERTY(ignoreBOM, getIgnoreBom);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(encoding, getEncoding);
      JSG_READONLY_INSTANCE_PROPERTY(fatal, getFatal);
      JSG_READONLY_INSTANCE_PROPERTY(ignoreBOM, getIgnoreBom);
    }
    // TODO(soon): Defining the constructor override here *should not* be
    // necessary but for some reason the type generation is creating an
    // invalid result without it.
    JSG_TS_OVERRIDE({
      constructor(label?: string, options?: TextDecoderConstructorOptions);
      decode(input?: ArrayBuffer | ArrayBufferView, options?: TextDecoderDecodeOptions): string;
    });
  }

  explicit TextDecoder(DecoderImpl decoder): decoder(kj::mv(decoder)) {}

  explicit TextDecoder(DecoderImpl decoder, const ConstructorOptions& options)
      : decoder(kj::mv(decoder)),
        ctorOptions(options) {}

  kj::Maybe<jsg::JsString> decodePtr(
      jsg::Lock& js, kj::ArrayPtr<const kj::byte> buffer, bool flush);

  // A decoder between inputs transfers through a startup snapshot as its encoding and options: the
  // copy is a fresh decoder of the same kind. One that a streaming decode left with part of an
  // input pending does not transfer.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override;

 private:
  Decoder& getImpl();

  DecoderImpl decoder;
  ConstructorOptions ctorOptions;

  // Whether the last decode streamed, so that the decoder may hold part of an input.
  bool midStream = false;

  static const DecodeOptions DEFAULT_OPTIONS;
};

// Implements the TextEncoder interface as prescribed by:
// https://encoding.spec.whatwg.org/#interface-textencoder
class TextEncoder final: public jsg::Object {
 public:
  struct EncodeIntoResult {
    int read;
    int written;
    // TODO(conform): Perhaps use unsigned long long.

    JSG_STRUCT(read, written);
  };

  static jsg::Ref<TextEncoder> constructor(jsg::Lock& js);

  jsg::JsUint8Array encode(jsg::Lock& js, jsg::Optional<jsg::JsString> input);

  EncodeIntoResult encodeInto(jsg::Lock& js, jsg::JsString input, jsg::JsUint8Array buffer);

  // UTF-8 is the only encoding type supported by the WHATWG spec.
  kj::StringPtr getEncoding() {
    return "utf-8";
  }

  // TextEncoder is stateless, so a fresh instance is indistinguishable from the original.
  static constexpr bool jsgSnapshotStateless = true;

  JSG_RESOURCE_TYPE(TextEncoder, CompatibilityFlags::Reader flags) {
    JSG_METHOD(encode);
    JSG_METHOD(encodeInto);
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(encoding, getEncoding);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(encoding, getEncoding);
    }

    JSG_TS_OVERRIDE({
      encodeInto(input: string, buffer: Uint8Array): TextEncoderEncodeIntoResult;
    });
  }
};

jsg::JsUint8Array encodeUtf8Chunk(jsg::Lock& js, jsg::JsString str);

#define EW_ENCODING_ISOLATE_TYPES                                                                  \
  api::TextDecoder, api::TextEncoder, api::TextDecoder::ConstructorOptions,                        \
      api::TextDecoder::DecodeOptions, api::TextEncoder::EncodeIntoResult
}  // namespace workerd::api
