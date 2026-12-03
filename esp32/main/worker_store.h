// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Persistent SPIFFS storage for uploaded worker.js + NVS boot-loop fallback guard.

#include <esp_err.h>
#include <kj/common.h>
#include <kj/string.h>

#include <cstddef>

namespace workerd::esp32 {

struct WorkerStoreInfo {
  bool mounted = false;
  size_t totalBytes = 0;
  size_t usedBytes = 0;
};

// Mounts the "storage" SPIFFS partition at /spiffs (formatting on first boot if needed).
esp_err_t initWorkerStore();

// Returns SPIFFS capacity/usage info.
WorkerStoreInfo getWorkerStoreInfo();

// Loads /spiffs/worker.js if it exists and is non-empty.
kj::Maybe<kj::String> loadSavedWorker(size_t maxBytes);

// Atomically writes /spiffs/worker.js via a temporary file + rename.
esp_err_t saveWorker(kj::StringPtr code);

// Deletes /spiffs/worker.js if present and clears boot-pending flag.
esp_err_t deleteSavedWorker();

// Boot-loop protection: NVS tracks whether the previous boot crashed while initializing
// an uploaded worker.js so the device automatically falls back to the built-in Worker.
bool wasPreviousWorkerBootCrash();
void markWorkerBootPending();
void clearWorkerBootPending();

}  // namespace workerd::esp32
