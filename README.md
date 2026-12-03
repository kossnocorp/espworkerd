# espworkerd

[workerd](https://github.com/cloudflare/workerd) fork enabling workers deployment to ESP32.

It is possible thanks to [QuickJS-NG](https://github.com/quickjs-ng/quickjs) and [ESP-IDF](https://github.com/espressif/esp-idf) replacing V8 and Tokio/hyper.

It supports a lot of workerd APIs, works surprisingly well for a fun project, and it's easy to build and deploy. If you have a compatible ESP32 board (C3, C6, S3), give it a try!

- Follow [the Usage guide](#usage) to deploy a worker to your ESP32.
- See [Parity] for more details about the compatibility.

See [README.upstream.md](README.upstream.md) for the upstream documentation.

## Usage

Run these steps to build and deploy your worker:

- [Set Up](#set-up)
- [Build](#build)
- [Flash](#flash)
- [Initialize](#initialize)
- [Deploy](#deploy)

### Set Up

Install [mise](https://mise.jdx.dev/) and run:

```bash
MISE_IGNORED_CONFIG_PATHS="${MISE_CONFIG_DIR:-${XDG_CONFIG_HOME:-$HOME/.config}/mise}" \
  mise bootstrap
```

It will install all necessary system and project dependencies.

### Build

To build espworkerd, run:

```bash
mise build
```

To build it only for a certain ESP32 series or QEMU emulator, run:

```bash
mise build --target <target>
```

Where `<target>` is one of:

- `s3` - ESP32-S3
- `c3` - ESP32-C3
- `c6` - ESP32-C6
- `qemu` - QEMU emulator
- `all` - All targets (default)

### Flash

To flash espworkerd to an ESP32, run:

```bash
mise flash <target>
```

Where `<target>` is one of:

- `s3` - ESP32-S3
- `c3` - ESP32-C3
- `c6` - ESP32-C6
- `qemu` - QEMU emulator

### Initialize

After flashing a board:

1. Connect to its Wi-Fi (`espworkerd-<series>-setup-<id>`)
2. Captive portal should open automatically. Alternatively open [http://192.168.4.1](http://192.168.4.1).
3. Enter Wi-Fi credentials you want to connect the board to.
4. Disconnect and visit the printed IP address to access the worker.

The printed IP address will serve the default worker.

### Deploy

To deploy a worker JS, use one of the options:

- Via the web UI at the printed IP address (e.g., `http://192.168.1.42`)

- Via the CLI running:

  ```bash
  mise deploy <js-path> --host <host>`
  ```

  Where:

  - `<js-path>` is the path to the worker JS file (e.g., `custom-worker.js`)
  - `<host>` is the board IP address (e.g., `192.168.1.42`) or hostname (e.g., `espworkerd-s3-cf94`)

The deployed worker will hot-reload and become available immediately.

## Parity

espworkerd is not built to

Status of upstream `workerd` (V8) features and Web APIs on espworkerd:

### JavaScript Engine (QuickJS-NG v0.18.0 vs. V8)

- [x] ES5 – ES2024 (`async`/`await`, ESM, `Proxy`, `BigInt`, private fields, `WeakRef`/`FinalizationRegistry`, `Atomics`/`SharedArrayBuffer`, `Object.groupBy`, `Promise.withResolvers`, RegExp `v` flag)
- [ ] ES2025
  - [x] `Iterator` helpers, `Set` methods, `Promise.try`, `RegExp.escape`, `Float16Array`
  - [ ] Import attributes / JSON modules (`with { type: "json" }`)
- [ ] ES2026
  - [x] `Error.isError`, `Math.sumPrecise`, `Uint8Array` base64/hex (`fromBase64`/`toBase64`/`fromHex`/`toHex`), Explicit Resource Management (`using`, `DisposableStack`, `AsyncDisposableStack`)
  - [ ] `Array.fromAsync`
  - [ ] `Temporal`
- [ ] `Intl`
- [ ] `WebAssembly`

### HTTP & Fetch

- [ ] `fetch`
  - [x] HTTP/1.1 & HTTPS (mbedTLS + Mozilla CA bundle, redirects, streaming bodies, `AbortSignal`)
  - [ ] `RequestInit.cf` / `cache` / `credentials` / `integrity` / `mode`
  - [ ] `CONNECT` / WebSocket upgrades
- [ ] `Request`
  - [x] Base implementation (incoming body buffered up to 16 KB)
  - [ ] `formData()`
  - [ ] `cf` / `cache` / `credentials` / `integrity` / `mode`
- [ ] `Response`
  - [x] Base implementation
  - [ ] `formData()`
  - [ ] `webSocket`
- [x] `Headers`
- [ ] `Body`
  - [x] Base implementation (`body`, `bodyUsed`, `text()`, `json()`, `arrayBuffer()`, `bytes()`, `blob()`)
  - [ ] `formData()`
- [ ] `FormData`
- [ ] `WebSocket` / `WebSocketPair`
- [ ] `Cache` / `CacheStorage` (`caches`)
- [ ] `HTMLRewriter`

### Streams

- [x] `ReadableStream`
- [x] `WritableStream`
- [x] `TransformStream`
- [x] `ByteLengthQueuingStrategy` / `CountQueuingStrategy`
- [x] `IdentityTransformStream` / `FixedLengthStream`
- [x] `TextEncoderStream`
- [ ] `TextDecoderStream`
  - [x] UTF-8
  - [ ] Non-UTF-8 / legacy encodings (ICU)
- [ ] `CompressionStream` / `DecompressionStream`

### Encoding, Binary & URL

- [x] `TextEncoder`
- [ ] `TextDecoder`
  - [x] UTF-8
  - [ ] Non-UTF-8 / legacy encodings (ICU)
- [x] `Blob` / `File` (512 KB max size)
- [x] `URL` / `URLSearchParams`
- [ ] `URLPattern`
- [ ] `atob` / `btoa`
- [ ] `structuredClone`

### Events, Timers & Runtime

- [x] `Event` / `EventTarget`
- [x] `AbortController` / `AbortSignal`
- [x] `DOMException`
- [x] `setTimeout` / `clearTimeout` / `setInterval` / `clearInterval` / `queueMicrotask`
- [x] `scheduler`
- [ ] `console`
  - [x] `log`, `info`, `warn`, `error`
  - [ ] `debug`, `trace
