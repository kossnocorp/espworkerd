// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/esp32/esp-http-server.h>

#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_netif_sntp.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <nvs_flash.h>

#include <ctime>

#if defined(CONFIG_WORKERD_NET_OPENETH)
#include <esp_eth.h>
#include <esp_eth_mac_openeth.h>
#include <esp_eth_netif_glue.h>
#elif defined(CONFIG_WORKERD_NET_WIFI_PORTAL)
#include "wifi_portal.h"
#else
#include <esp_wifi.h>
#endif

#include <cstring>

namespace {

const char* TAG = "workerd-esp32";

constexpr const char* kWorkerModule = R"JS(
export default {
  async fetch(request, env, ctx) {
    console.log("Worker fetch:", request.method, request.url);
    const url = new URL(request.url);
    if (url.pathname === "/info") {
      return Response.json({
        runtime: "workerd-esp32",
        engine: "QuickJS-NG",
        method: request.method,
        url: url.href,
        pathname: url.pathname,
        query: Object.fromEntries(url.searchParams.entries()),
        userAgent: request.headers.get("user-agent"),
        now: new Date().toISOString(),
      });
    }
    if (url.pathname === "/fetch") {
      const target = url.searchParams.get("url") || "https://cloudflare.com/cdn-cgi/trace";
      const timeoutMs = Math.min(15000, Math.max(100, Number(url.searchParams.get("timeout") || "10000")));
      const upstream = await fetch(target, {
        signal: AbortSignal.timeout(timeoutMs),
      });
      if (url.searchParams.get("raw") === "1") {
        return new Response(upstream.body, {
          status: upstream.status,
          headers: {
            "Content-Type": upstream.headers.get("content-type") || "text/plain; charset=utf-8",
            "X-Powered-By": "workerd-esp32",
          },
        });
      }
      const text = await upstream.text();
      return Response.json({
        target,
        status: upstream.status,
        ok: upstream.ok,
        url: upstream.url,
        redirected: upstream.redirected,
        contentType: upstream.headers.get("content-type"),
        bodyLength: text.length,
        bodyPreview: text.slice(0, 256),
        now: new Date().toISOString(),
      });
    }
    if (url.pathname === "/delay") {
      const ms = Math.min(2000, Math.max(0, Number(url.searchParams.get("ms") || "25")));
      const sig = AbortSignal.timeout(ms);
      await new Promise((resolve) => sig.addEventListener("abort", resolve, { once: true }));
      const encoded = new TextEncoder().encode(`Delayed ${ms}ms (${sig.reason.name}) on ESP32!`);
      const blob = new Blob([encoded], { type: "text/plain; charset=utf-8" });
      return new Response(new TextDecoder().decode(await blob.bytes()), {
        headers: { "X-Powered-By": "workerd-esp32" },
      });
    }
    if (url.pathname === "/stream") {
      const count = Math.min(10, Math.max(1, Number(url.searchParams.get("n") || "3")));
      const delayMs = Math.min(500, Math.max(0, Number(url.searchParams.get("ms") || "20")));
      const enc = new TextEncoder();
      const stream = new ReadableStream({
        async start(controller) {
          for (let i = 1; i <= count; i++) {
            if (delayMs > 0) {
              await new Promise((resolve) => setTimeout(resolve, delayMs));
            }
            controller.enqueue(enc.encode(`chunk ${i}/${count} from ESP32\n`));
          }
          controller.close();
        },
      });
      return new Response(stream, {
        status: 200,
        headers: {
          "Content-Type": "text/plain; charset=utf-8",
          "X-Powered-By": "workerd-esp32",
        },
      });
    }
    return new Response("Hello from ESP32!", {
      status: 200,
      headers: {
        "Content-Type": "text/plain; charset=utf-8",
        "X-Powered-By": "workerd-esp32",
      },
    });
  }
};
)JS";

EventGroupHandle_t sNetEventGroup = nullptr;
constexpr EventBits_t kGotIpBit = BIT0;

void onGotIp(void*, esp_event_base_t, int32_t, void* eventData) {
  auto* event = static_cast<ip_event_got_ip_t*>(eventData);
  ESP_LOGI(TAG, "Got IP address: " IPSTR, IP2STR(&event->ip_info.ip));
  if (sNetEventGroup != nullptr) {
    xEventGroupSetBits(sNetEventGroup, kGotIpBit);
  }
}

void syncTimeWithSntp() {
  ESP_LOGI(TAG, "Syncing clock via SNTP (time.cloudflare.com)...");
  esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("time.cloudflare.com");
  esp_err_t initErr = esp_netif_sntp_init(&cfg);
  if (initErr != ESP_OK) {
    ESP_LOGW(TAG, "SNTP init skipped: %s", esp_err_to_name(initErr));
    return;
  }
  if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(3000)) == ESP_OK) {
    time_t now = 0;
    struct tm tmUtc = {};
    time(&now);
    gmtime_r(&now, &tmUtc);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tmUtc);
    ESP_LOGI(TAG, "SNTP time synced: %s", buf);
  } else {
    ESP_LOGW(TAG, "SNTP sync timed out (continuing with unsynced clock)");
  }
}

#if defined(CONFIG_WORKERD_NET_OPENETH)

void initNetwork() {
  ESP_LOGI(TAG, "Initializing QEMU OpenEth Ethernet...");
  sNetEventGroup = xEventGroupCreate();

  esp_netif_config_t netifCfg = ESP_NETIF_DEFAULT_ETH();
  esp_netif_t* ethNetif = esp_netif_new(&netifCfg);

  eth_mac_config_t macCfg = ETH_MAC_DEFAULT_CONFIG();
  esp_eth_mac_t* mac = esp_eth_mac_new_openeth(&macCfg);

  eth_phy_config_t phyCfg = ETH_PHY_DEFAULT_CONFIG();
  phyCfg.autonego_timeout_ms = 100;
  esp_eth_phy_t* phy = esp_eth_phy_new_dp83848(&phyCfg);

  esp_eth_config_t ethCfg = ETH_DEFAULT_CONFIG(mac, phy);
  esp_eth_handle_t ethHandle = nullptr;
  ESP_ERROR_CHECK(esp_eth_driver_install(&ethCfg, &ethHandle));
  ESP_ERROR_CHECK(esp_netif_attach(ethNetif, esp_eth_new_netif_glue(ethHandle)));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &onGotIp, nullptr));
  ESP_ERROR_CHECK(esp_eth_start(ethHandle));

  ESP_LOGI(TAG, "Waiting for DHCP IP on OpenEth...");
  EventBits_t bits = xEventGroupWaitBits(sNetEventGroup, kGotIpBit, pdFALSE, pdTRUE, pdMS_TO_TICKS(15000));
  if (bits & kGotIpBit) {
    syncTimeWithSntp();
  }
}

#elif defined(CONFIG_WORKERD_NET_WIFI_PORTAL)

void initNetwork() {
  auto res = workerd::esp32::connectWifiWithCaptivePortal();
  if (res.connected) {
    ESP_LOGI(TAG, "Wi-Fi ready! Reach workerd at http://" IPSTR "/", IP2STR(&res.ip));
    syncTimeWithSntp();
  }
}

#elif defined(CONFIG_WORKERD_NET_WIFI_STA)

void onWifiEvent(void*, esp_event_base_t, int32_t eventId, void*) {
  if (eventId == WIFI_EVENT_STA_START || eventId == WIFI_EVENT_STA_DISCONNECTED) {
    esp_wifi_connect();
  }
}

void initNetwork() {
  ESP_LOGI(TAG, "Initializing Wi-Fi STA (SSID: %s)...", CONFIG_WORKERD_WIFI_SSID);
  sNetEventGroup = xEventGroupCreate();
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &onWifiEvent, nullptr));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &onGotIp, nullptr));

  wifi_config_t wifiCfg{};
  std::strncpy(reinterpret_cast<char*>(wifiCfg.sta.ssid), CONFIG_WORKERD_WIFI_SSID,
      sizeof(wifiCfg.sta.ssid) - 1);
  std::strncpy(reinterpret_cast<char*>(wifiCfg.sta.password), CONFIG_WORKERD_WIFI_PASSWORD,
      sizeof(wifiCfg.sta.password) - 1);

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifiCfg));
  ESP_ERROR_CHECK(esp_wifi_start());

  EventBits_t bits = xEventGroupWaitBits(sNetEventGroup, kGotIpBit, pdFALSE, pdTRUE, pdMS_TO_TICKS(20000));
  if (bits & kGotIpBit) {
    syncTimeWithSntp();
  }
}

#else  // CONFIG_WORKERD_NET_WIFI_AP

void initNetwork() {
  ESP_LOGI(TAG, "Initializing Wi-Fi SoftAP (SSID: %s, IP: 192.168.4.1)...", CONFIG_WORKERD_WIFI_SSID);
  esp_netif_create_default_wifi_ap();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  wifi_config_t wifiCfg{};
  std::strncpy(reinterpret_cast<char*>(wifiCfg.ap.ssid), CONFIG_WORKERD_WIFI_SSID,
      sizeof(wifiCfg.ap.ssid) - 1);
  wifiCfg.ap.ssid_len = static_cast<uint8_t>(std::strlen(CONFIG_WORKERD_WIFI_SSID));
  wifiCfg.ap.max_connection = 4;
  if (std::strlen(CONFIG_WORKERD_WIFI_PASSWORD) >= 8) {
    std::strncpy(reinterpret_cast<char*>(wifiCfg.ap.password), CONFIG_WORKERD_WIFI_PASSWORD,
        sizeof(wifiCfg.ap.password) - 1);
    wifiCfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
  } else {
    wifiCfg.ap.authmode = WIFI_AUTH_OPEN;
  }

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifiCfg));
  ESP_ERROR_CHECK(esp_wifi_start());
}

#endif

workerd::esp32::EspHttpServer* sServer = nullptr;

}  // namespace

extern "C" void app_main(void) {
  ESP_LOGI(TAG, "=== workerd on ESP32 (QuickJS-NG + KJ + esp_http_server) ===");
  ESP_LOGI(TAG, "Free heap at boot: internal %lu bytes, PSRAM %lu bytes",
      (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
      (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());

  initNetwork();

  size_t psramFree = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

  workerd::esp32::EspHttpServerConfig serverCfg;
  serverCfg.port = static_cast<uint16_t>(CONFIG_WORKERD_HTTP_PORT);
  serverCfg.workerModuleCode = kWorkerModule;
  serverCfg.workerModuleName = "worker.js"_kj;
  serverCfg.jsMemoryLimitBytes = (psramFree >= 1024 * 1024) ? (1024 * 1024) : (256 * 1024);
  serverCfg.jsMaxStackBytes = 16 * 1024;
  serverCfg.workerTaskStackBytes = 28 * 1024;

  sServer = new workerd::esp32::EspHttpServer(serverCfg);
  ESP_ERROR_CHECK(sServer->start());

  ESP_LOGI(TAG,
      "READY! Send GET / to receive 'Hello from ESP32!' (free internal: %lu bytes, PSRAM: %lu bytes)",
      (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
      (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
