// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker_store.h"

#include <esp_log.h>
#include <esp_spiffs.h>
#include <nvs.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>

namespace workerd::esp32 {

namespace {

const char* TAG = "espworkerd-store";
constexpr const char* kSpiffsBase = "/spiffs";
constexpr const char* kPartitionLabel = "storage";
constexpr const char* kWorkerPath = "/spiffs/worker.js";
constexpr const char* kWorkerTmpPath = "/spiffs/worker.tmp";
constexpr const char* kNvsNamespace = "workerd_store";
constexpr const char* kBootPendingKey = "boot_pending";

bool sMounted = false;

}  // namespace

esp_err_t initWorkerStore() {
  if (sMounted) return ESP_OK;

  esp_vfs_spiffs_conf_t conf{};
  conf.base_path = kSpiffsBase;
  conf.partition_label = kPartitionLabel;
  conf.max_files = 4;
  conf.format_if_mount_failed = true;

  esp_err_t ret = esp_vfs_spiffs_register(&conf);
  if (ret != ESP_OK) {
    if (ret == ESP_FAIL) {
      ESP_LOGE(TAG, "Failed to mount or format SPIFFS partition '%s'", kPartitionLabel);
    } else if (ret == ESP_ERR_NOT_FOUND) {
      ESP_LOGE(TAG, "SPIFFS partition '%s' not found in partition table", kPartitionLabel);
    } else {
      ESP_LOGE(TAG, "Failed to initialize SPIFFS (%s)", esp_err_to_name(ret));
    }
    return ret;
  }

  sMounted = true;
  size_t total = 0;
  size_t used = 0;
  if (esp_spiffs_info(kPartitionLabel, &total, &used) == ESP_OK) {
    ESP_LOGI(TAG, "SPIFFS mounted at %s (%u / %u bytes used)",
        kSpiffsBase, (unsigned)used, (unsigned)total);
  }
  return ESP_OK;
}

WorkerStoreInfo getWorkerStoreInfo() {
  WorkerStoreInfo info;
  info.mounted = sMounted;
  if (sMounted) {
    esp_spiffs_info(kPartitionLabel, &info.totalBytes, &info.usedBytes);
  }
  return info;
}

kj::Maybe<kj::String> loadSavedWorker(size_t maxBytes) {
  if (!sMounted) return kj::none;

  struct stat st{};
  if (stat(kWorkerPath, &st) != 0) {
    return kj::none;
  }
  if (st.st_size <= 0) {
    ESP_LOGW(TAG, "Ignoring empty %s", kWorkerPath);
    return kj::none;
  }
  if (static_cast<size_t>(st.st_size) > maxBytes) {
    ESP_LOGW(TAG, "Saved %s (%ld bytes) exceeds max %u bytes; ignoring",
        kWorkerPath, (long)st.st_size, (unsigned)maxBytes);
    return kj::none;
  }

  FILE* f = std::fopen(kWorkerPath, "rb");
  if (f == nullptr) {
    ESP_LOGW(TAG, "Failed to open %s for reading", kWorkerPath);
    return kj::none;
  }

  auto buf = kj::heapString(static_cast<size_t>(st.st_size));
  size_t readBytes = std::fread(buf.begin(), 1, buf.size(), f);
  std::fclose(f);

  if (readBytes != buf.size()) {
    ESP_LOGW(TAG, "Short read from %s (%u / %u bytes)",
        kWorkerPath, (unsigned)readBytes, (unsigned)buf.size());
    return kj::none;
  }

  ESP_LOGI(TAG, "Loaded saved Worker from %s (%u bytes)", kWorkerPath, (unsigned)buf.size());
  return kj::mv(buf);
}

esp_err_t saveWorker(kj::StringPtr code) {
  if (!sMounted) return ESP_ERR_INVALID_STATE;

  // Write to a temporary file first so power loss never leaves a half-written worker.js.
  FILE* f = std::fopen(kWorkerTmpPath, "wb");
  if (f == nullptr) {
    ESP_LOGE(TAG, "Failed to open %s for writing", kWorkerTmpPath);
    return ESP_FAIL;
  }

  size_t written = 0;
  if (code.size() > 0) {
    written = std::fwrite(code.begin(), 1, code.size(), f);
  }
  int flushRes = std::fflush(f);
  int fd = fileno(f);
  if (fd >= 0) {
    fsync(fd);
  }
  std::fclose(f);

  if (written != code.size() || flushRes != 0) {
    ESP_LOGE(TAG, "Failed writing %s (%u / %u bytes)",
        kWorkerTmpPath, (unsigned)written, (unsigned)code.size());
    unlink(kWorkerTmpPath);
    return ESP_FAIL;
  }

  // SPIFFS rename() fails if the target already exists, so unlink old file first.
  unlink(kWorkerPath);
  if (std::rename(kWorkerTmpPath, kWorkerPath) != 0) {
    ESP_LOGE(TAG, "Failed to rename %s -> %s", kWorkerTmpPath, kWorkerPath);
    unlink(kWorkerTmpPath);
    return ESP_FAIL;
  }

  ESP_LOGI(TAG, "Saved Worker to %s (%u bytes)", kWorkerPath, (unsigned)code.size());
  return ESP_OK;
}

esp_err_t deleteSavedWorker() {
  clearWorkerBootPending();
  if (!sMounted) return ESP_OK;
  if (unlink(kWorkerPath) == 0) {
    ESP_LOGI(TAG, "Deleted %s", kWorkerPath);
  }
  unlink(kWorkerTmpPath);
  return ESP_OK;
}

bool wasPreviousWorkerBootCrash() {
  nvs_handle_t handle = 0;
  if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
    return false;
  }
  uint8_t pending = 0;
  esp_err_t err = nvs_get_u8(handle, kBootPendingKey, &pending);
  nvs_close(handle);
  return (err == ESP_OK && pending != 0);
}

void markWorkerBootPending() {
  nvs_handle_t handle = 0;
  if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) return;
  nvs_set_u8(handle, kBootPendingKey, 1);
  nvs_commit(handle);
  nvs_close(handle);
}

void clearWorkerBootPending() {
  nvs_handle_t handle = 0;
  if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) return;
  nvs_set_u8(handle, kBootPendingKey, 0);
  nvs_commit(handle);
  nvs_close(handle);
}

}  // namespace workerd::esp32
