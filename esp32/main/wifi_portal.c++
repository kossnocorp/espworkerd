// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "wifi_portal.h"

#if defined(CONFIG_WORKERD_NET_WIFI_PORTAL)

#include <cJSON.h>
#include <driver/gpio.h>
#include <esp_event.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lwip/sockets.h>

#include <atomic>
#include <cstdio>
#include <cstring>

namespace workerd::esp32 {

namespace {

const char* TAG = "workerd-portal";

constexpr EventBits_t kStaGotIpBit = BIT0;
constexpr EventBits_t kStaFailedBit = BIT1;

EventGroupHandle_t sWifiEvents = nullptr;
esp_ip4_addr_t sStaIp = {};
uint8_t sLastDisconnectReason = 0;
std::atomic<bool> sAutoReconnect{false};
std::atomic<bool> sTestingConnect{false};
std::atomic<bool> sDnsStop{false};
SemaphoreHandle_t sPortalDoneSem = nullptr;
int sStaRetryCount = 0;

// Self-contained mobile-friendly Captive Portal HTML (zero external dependencies).
constexpr const char kPortalHtml[] = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>workerd ESP32 Wi-Fi Setup</title>
<style>
*{box-sizing:border-box}
body{margin:0;padding:20px;font-family:-apple-system,BlinkMacSystemFont,Segoe UI,Roboto,sans-serif;background:#0f172a;color:#e2e8f0}
.card{max-width:420px;margin:0 auto;background:#1e293b;border-radius:14px;padding:22px;box-shadow:0 10px 30px rgba(0,0,0,.35)}
h1{margin:0 0 4px;font-size:20px;color:#f97316}
.sub{margin:0 0 18px;font-size:13px;color:#94a3b8}
.nets{max-height:220px;overflow-y:auto;margin-bottom:14px;border:1px solid #334155;border-radius:10px}
.net{display:flex;justify-content:space-between;align-items:center;padding:10px 12px;border-bottom:1px solid #334155;cursor:pointer;font-size:14px}
.net:last-child{border-bottom:none}
.net:hover,.net.sel{background:#334155}
.meta{font-size:12px;color:#94a3b8;white-space:nowrap;margin-left:8px}
label{display:block;font-size:12px;color:#94a3b8;margin:10px 0 4px}
input{width:100%;padding:10px 12px;border-radius:8px;border:1px solid #475569;background:#0f172a;color:#f8fafc;font-size:15px}
.row{display:flex;gap:8px;margin-top:14px}
button{flex:1;padding:11px;border:none;border-radius:8px;font-size:15px;font-weight:600;cursor:pointer}
.btn-p{background:#f97316;color:#fff}
.btn-p:disabled{opacity:.6;cursor:default}
.btn-s{background:#334155;color:#e2e8f0;flex:0 0 auto;padding:11px 14px}
.msg{margin-top:14px;padding:10px 12px;border-radius:8px;font-size:13px;display:none;word-break:break-word}
.msg.ok{display:block;background:#064e3b;color:#a7f3d0}
.msg.err{display:block;background:#7f1d1d;color:#fecaca}
.msg.info{display:block;background:#1e3a5f;color:#bae6fd}
a{color:#fdba74}
</style>
</head>
<body>
<div class="card">
  <h1>workerd on ESP32</h1>
  <p class="sub">Select a 2.4 GHz Wi-Fi network to connect your Worker.</p>
  <div id="nets" class="nets"><div class="net">Scanning networks...</div></div>
  <label for="ssid">Network Name (SSID)</label>
  <input id="ssid" type="text" placeholder="Enter or tap a network above" autocomplete="off">
  <label for="pass">Password</label>
  <input id="pass" type="password" placeholder="Leave blank for open networks">
  <div class="row">
    <button id="scanBtn" class="btn-s" type="button">Rescan</button>
    <button id="connBtn" class="btn-p" type="button">Connect</button>
  </div>
  <div id="msg" class="msg"></div>
</div>
<script>
const netsEl=document.getElementById('nets');
const ssidEl=document.getElementById('ssid');
const passEl=document.getElementById('pass');
const msgEl=document.getElementById('msg');
const connBtn=document.getElementById('connBtn');
const scanBtn=document.getElementById('scanBtn');
function showMsg(cls,html){msgEl.className='msg '+cls;msgEl.innerHTML=html;}
function esc(s){return s.replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
async function loadScan(){
  scanBtn.disabled=true;
  netsEl.innerHTML='<div class="net">Scanning 2.4 GHz networks...</div>';
  try{
    const r=await fetch('/api/scan');
    const list=await r.json();
    if(!list.length){netsEl.innerHTML='<div class="net">No networks found. Enter SSID manually.</div>';return;}
    netsEl.innerHTML='';
    for(const n of list){
      const d=document.createElement('div');
      d.className='net';
      d.innerHTML='<span>'+esc(n.ssid)+'</span><span class="meta">'+(n.auth?'&#128274; ':'')+n.rssi+' dBm</span>';
      d.onclick=()=>{ssidEl.value=n.ssid;passEl.focus();document.querySelectorAll('.net').forEach(x=>x.classList.remove('sel'));d.classList.add('sel');};
      netsEl.appendChild(d);
    }
  }catch(e){netsEl.innerHTML='<div class="net">Scan failed. Tap Rescan or enter SSID manually.</div>';}
  finally{scanBtn.disabled=false;}
}
scanBtn.onclick=loadScan;
connBtn.onclick=async()=>{
  const ssid=ssidEl.value.trim();
  if(!ssid){showMsg('err','Please enter or select a Wi-Fi SSID.');return;}
  connBtn.disabled=true;scanBtn.disabled=true;
  showMsg('info','Connecting to <b>'+esc(ssid)+'</b>... (this takes a few seconds)');
  try{
    const r=await fetch('/api/connect',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid,password:passEl.value})});
    const j=await r.json();
    if(j.ok){
      const u='http://'+j.ip+'/';
      showMsg('ok','Connected! Your workerd Worker is starting at <a href="'+u+'">'+u+'</a>.<br>This setup Wi-Fi will close in a moment — reconnect to <b>'+esc(ssid)+'</b>.');
    }else{
      showMsg('err','Connection failed: '+esc(j.error||'check password and try again.'));
      connBtn.disabled=false;scanBtn.disabled=false;
    }
  }catch(e){
    showMsg('info','Connection submitted. If this setup Wi-Fi disconnected while switching channels, reconnect to <b>'+esc(ssid)+'</b> and check your router/serial log for the ESP32 IP.');
    connBtn.disabled=false;scanBtn.disabled=false;
  }
};
loadScan();
</script>
</body>
</html>)HTML";

void onWifiAndIpEvent(void*, esp_event_base_t base, int32_t id, void* data) {
  if (base == WIFI_EVENT) {
    if (id == WIFI_EVENT_STA_START) {
      if (sAutoReconnect.load(std::memory_order_acquire)) {
        esp_wifi_connect();
      }
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
      auto* disc = static_cast<wifi_event_sta_disconnected_t*>(data);
      sLastDisconnectReason = disc != nullptr ? disc->reason : 0;
      if (sTestingConnect.load(std::memory_order_acquire)) {
        // Single-shot connection test initiated by Captive Portal POST /api/connect.
        xEventGroupSetBits(sWifiEvents, kStaFailedBit);
      } else if (sAutoReconnect.load(std::memory_order_acquire)) {
        if (sStaRetryCount < CONFIG_WORKERD_PORTAL_STA_RETRIES) {
          ++sStaRetryCount;
          ESP_LOGW(TAG, "Wi-Fi STA disconnected (reason=%u), retry %d/%d...",
              sLastDisconnectReason, sStaRetryCount, CONFIG_WORKERD_PORTAL_STA_RETRIES);
          esp_wifi_connect();
        } else {
          xEventGroupSetBits(sWifiEvents, kStaFailedBit);
        }
      }
    }
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    auto* evt = static_cast<ip_event_got_ip_t*>(data);
    sStaIp = evt->ip_info.ip;
    sStaRetryCount = 0;
    ESP_LOGI(TAG, "STA connected! IP address: " IPSTR, IP2STR(&sStaIp));
    xEventGroupSetBits(sWifiEvents, kStaGotIpBit);
  }
}

const char* disconnectReasonText(uint8_t reason) {
  switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
      return "Network not found (remember ESP32 supports 2.4 GHz only)";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_AUTH_EXPIRE:
      return "Authentication failed (incorrect password)";
    default:
      return "Could not join Wi-Fi network";
  }
}

// Minimal UDP DNS responder on port 53 answering every A query with 192.168.4.1
// so iOS/Android/macOS/Windows automatically open the Captive Portal popup.
void dnsServerTask(void*) {
  int sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) {
    ESP_LOGE(TAG, "Failed to create captive portal DNS socket");
    vTaskDelete(nullptr);
    return;
  }

  int yes = 1;
  ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  struct timeval tv = { 0, 200000 };  // 200ms poll for clean shutdown
  ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  sockaddr_in bindAddr = {};
  bindAddr.sin_family = AF_INET;
  bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
  bindAddr.sin_port = htons(53);
  if (::bind(sock, reinterpret_cast<sockaddr*>(&bindAddr), sizeof(bindAddr)) < 0) {
    ESP_LOGE(TAG, "Failed to bind captive portal DNS port 53");
    ::close(sock);
    vTaskDelete(nullptr);
    return;
  }

  uint8_t buf[512];
  while (!sDnsStop.load(std::memory_order_acquire)) {
    sockaddr_in clientAddr = {};
    socklen_t clientLen = sizeof(clientAddr);
    int len = ::recvfrom(sock, buf, sizeof(buf) - 16, 0,
        reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
    if (len < 12) continue;

    // Walk QNAME to end of question section (QNAME + QTYPE(2) + QCLASS(2)).
    int qEnd = 12;
    while (qEnd < len && buf[qEnd] != 0) {
      qEnd += buf[qEnd] + 1;
    }
    qEnd += 1 + 4;  // null label + QTYPE + QCLASS
    if (qEnd > len || qEnd + 16 > static_cast<int>(sizeof(buf))) continue;

    // Set response flags: QR=1, AA=1, RD=copied, RA=0, RCODE=0.
    buf[2] = 0x84 | (buf[2] & 0x01);
    buf[3] = 0x00;
    // ANCOUNT = 1, NSCOUNT = 0, ARCOUNT = 0
    buf[6] = 0x00;
    buf[7] = 0x01;
    buf[8] = 0x00;
    buf[9] = 0x00;
    buf[10] = 0x00;
    buf[11] = 0x00;

    // Append A record pointing to 192.168.4.1 (using name compression pointer 0xC0 0x0C).
    int p = qEnd;
    buf[p++] = 0xC0;
    buf[p++] = 0x0C;
    buf[p++] = 0x00;
    buf[p++] = 0x01;  // TYPE A
    buf[p++] = 0x00;
    buf[p++] = 0x01;  // CLASS IN
    buf[p++] = 0x00;
    buf[p++] = 0x00;
    buf[p++] = 0x00;
    buf[p++] = 0x3C;  // TTL 60s
    buf[p++] = 0x00;
    buf[p++] = 0x04;  // RDLENGTH 4
    buf[p++] = 192;
    buf[p++] = 168;
    buf[p++] = 4;
    buf[p++] = 1;

    ::sendto(sock, buf, p, 0, reinterpret_cast<sockaddr*>(&clientAddr), clientLen);
  }

  ::close(sock);
  vTaskDelete(nullptr);
}

esp_err_t handleRoot(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, kPortalHtml, HTTPD_RESP_USE_STRLEN);
}

esp_err_t handleCaptiveRedirect(httpd_req_t* req) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, nullptr, 0);
}

esp_err_t handle404Redirect(httpd_req_t* req, httpd_err_code_t) {
  return handleCaptiveRedirect(req);
}

esp_err_t handleApiScan(httpd_req_t* req) {
  wifi_scan_config_t scanCfg = {};
  scanCfg.show_hidden = false;
  esp_err_t err = esp_wifi_scan_start(&scanCfg, true);
  uint16_t apCount = 0;
  if (err == ESP_OK) {
    esp_wifi_scan_get_ap_num(&apCount);
  }
  if (apCount > 20) apCount = 20;

  wifi_ap_record_t* records = nullptr;
  if (apCount > 0) {
    records = static_cast<wifi_ap_record_t*>(std::calloc(apCount, sizeof(wifi_ap_record_t)));
    if (records != nullptr) {
      esp_wifi_scan_get_ap_records(&apCount, records);
    } else {
      apCount = 0;
    }
  }

  cJSON* arr = cJSON_CreateArray();
  for (uint16_t i = 0; i < apCount; ++i) {
    const char* ssid = reinterpret_cast<const char*>(records[i].ssid);
    if (ssid[0] == '\0') continue;

    // Deduplicate SSIDs (records are already sorted by RSSI descending).
    bool dup = false;
    for (uint16_t j = 0; j < i; ++j) {
      if (std::strcmp(ssid, reinterpret_cast<const char*>(records[j].ssid)) == 0) {
        dup = true;
        break;
      }
    }
    if (dup) continue;

    cJSON* item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "ssid", ssid);
    cJSON_AddNumberToObject(item, "rssi", records[i].rssi);
    cJSON_AddBoolToObject(item, "auth", records[i].authmode != WIFI_AUTH_OPEN);
    cJSON_AddItemToArray(arr, item);
  }
  std::free(records);

  char* json = cJSON_PrintUnformatted(arr);
  cJSON_Delete(arr);

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t res = httpd_resp_send(req, json ? json : "[]", HTTPD_RESP_USE_STRLEN);
  cJSON_free(json);
  return res;
}

esp_err_t handleApiConnect(httpd_req_t* req) {
  if (req->content_len <= 0 || req->content_len > 512) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Invalid request body\"}");
  }

  char body[513] = {};
  int received = 0;
  while (received < req->content_len) {
    int r = httpd_req_recv(req, body + received, req->content_len - received);
    if (r <= 0) {
      httpd_resp_set_status(req, "400 Bad Request");
      httpd_resp_set_type(req, "application/json");
      return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Failed to read credentials\"}");
    }
    received += r;
  }
  body[received] = '\0';

  cJSON* root = cJSON_Parse(body);
  if (root == nullptr) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Malformed JSON\"}");
  }

  const cJSON* ssidItem = cJSON_GetObjectItemCaseSensitive(root, "ssid");
  const cJSON* passItem = cJSON_GetObjectItemCaseSensitive(root, "password");
  if (!cJSON_IsString(ssidItem) || ssidItem->valuestring == nullptr || ssidItem->valuestring[0] == '\0') {
    cJSON_Delete(root);
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"SSID is required\"}");
  }

  wifi_config_t staCfg = {};
  std::strncpy(reinterpret_cast<char*>(staCfg.sta.ssid), ssidItem->valuestring,
      sizeof(staCfg.sta.ssid) - 1);
  if (cJSON_IsString(passItem) && passItem->valuestring != nullptr) {
    std::strncpy(reinterpret_cast<char*>(staCfg.sta.password), passItem->valuestring,
        sizeof(staCfg.sta.password) - 1);
  }
  staCfg.sta.threshold.authmode = (staCfg.sta.password[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  staCfg.sta.pmf_cfg.capable = true;
  staCfg.sta.pmf_cfg.required = false;
  cJSON_Delete(root);

  ESP_LOGI(TAG, "Testing STA connection to SSID '%s'...", reinterpret_cast<const char*>(staCfg.sta.ssid));

  xEventGroupClearBits(sWifiEvents, kStaGotIpBit | kStaFailedBit);
  sLastDisconnectReason = 0;
  sTestingConnect.store(true, std::memory_order_release);

  esp_wifi_disconnect();
  esp_err_t setErr = esp_wifi_set_config(WIFI_IF_STA, &staCfg);
  if (setErr != ESP_OK) {
    sTestingConnect.store(false, std::memory_order_release);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Failed to save Wi-Fi config\"}");
  }
  esp_wifi_connect();

  EventBits_t bits = xEventGroupWaitBits(
      sWifiEvents, kStaGotIpBit | kStaFailedBit, pdTRUE, pdFALSE, pdMS_TO_TICKS(15000));
  sTestingConnect.store(false, std::memory_order_release);

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  if (bits & kStaGotIpBit) {
    char ipStr[32];
    std::snprintf(ipStr, sizeof(ipStr), IPSTR, IP2STR(&sStaIp));
    char resp[128];
    std::snprintf(resp, sizeof(resp), "{\"ok\":true,\"ip\":\"%s\"}", ipStr);
    esp_err_t res = httpd_resp_sendstr(req, resp);
    xSemaphoreGive(sPortalDoneSem);
    return res;
  }

  esp_wifi_disconnect();
  // Clear bad credentials so rebooting won't get stuck retrying them.
  wifi_config_t emptyCfg = {};
  esp_wifi_set_config(WIFI_IF_STA, &emptyCfg);

  const char* errText = (bits & kStaFailedBit) ? disconnectReasonText(sLastDisconnectReason)
                                               : "Timed out waiting for DHCP IP";
  char resp[192];
  std::snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", errText);
  return httpd_resp_sendstr(req, resp);
}

void configureResetButton() {
  if (CONFIG_WORKERD_RESET_BUTTON_GPIO < 0) return;
  gpio_config_t io = {};
  io.pin_bit_mask = 1ULL << CONFIG_WORKERD_RESET_BUTTON_GPIO;
  io.mode = GPIO_MODE_INPUT;
  io.pull_up_en = GPIO_PULLUP_ENABLE;
  io.pull_down_en = GPIO_PULLDOWN_DISABLE;
  io.intr_type = GPIO_INTR_DISABLE;
  gpio_config(&io);
}

bool isResetButtonHeldAtBoot() {
  if (CONFIG_WORKERD_RESET_BUTTON_GPIO < 0) return false;
  auto pin = static_cast<gpio_num_t>(CONFIG_WORKERD_RESET_BUTTON_GPIO);
  if (gpio_get_level(pin) != 0) return false;
  ESP_LOGW(TAG, "BOOT button (GPIO%d) pressed — hold 2s to erase saved Wi-Fi...",
      CONFIG_WORKERD_RESET_BUTTON_GPIO);
  for (int i = 0; i < 20; ++i) {
    vTaskDelay(pdMS_TO_TICKS(100));
    if (gpio_get_level(pin) != 0) return false;
  }
  return true;
}

void resetButtonMonitorTask(void*) {
  auto pin = static_cast<gpio_num_t>(CONFIG_WORKERD_RESET_BUTTON_GPIO);
  int heldMs = 0;
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(200));
    if (gpio_get_level(pin) == 0) {
      heldMs += 200;
      if (heldMs >= 3000) {
        ESP_LOGW(TAG, "BOOT button held 3s — clearing Wi-Fi credentials & rebooting into setup portal!");
        esp_wifi_restore();
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
      }
    } else {
      heldMs = 0;
    }
  }
}

void startResetButtonMonitor() {
  if (CONFIG_WORKERD_RESET_BUTTON_GPIO < 0) return;
  xTaskCreate(&resetButtonMonitorTask, "wd_btn_rst", 2048, nullptr, 1, nullptr);
}

void runCaptivePortal() {
  uint8_t mac[6] = {};
  esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
  char apSsid[33] = {};
  std::snprintf(apSsid, sizeof(apSsid), "%s%02X%02X",
      CONFIG_WORKERD_PORTAL_AP_PREFIX, mac[4], mac[5]);

  wifi_config_t apCfg = {};
  std::strncpy(reinterpret_cast<char*>(apCfg.ap.ssid), apSsid, sizeof(apCfg.ap.ssid) - 1);
  apCfg.ap.ssid_len = static_cast<uint8_t>(std::strlen(apSsid));
  apCfg.ap.channel = 1;
  apCfg.ap.max_connection = 4;
  if (std::strlen(CONFIG_WORKERD_PORTAL_AP_PASSWORD) >= 8) {
    std::strncpy(reinterpret_cast<char*>(apCfg.ap.password), CONFIG_WORKERD_PORTAL_AP_PASSWORD,
        sizeof(apCfg.ap.password) - 1);
    apCfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
  } else {
    apCfg.ap.authmode = WIFI_AUTH_OPEN;
  }

  sAutoReconnect.store(false, std::memory_order_release);
  ESP_ERROR_CHECK(esp_wifi_stop());
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &apCfg));
  ESP_ERROR_CHECK(esp_wifi_start());

  sPortalDoneSem = xSemaphoreCreateBinary();
  sDnsStop.store(false, std::memory_order_release);
  xTaskCreate(&dnsServerTask, "wd_portal_dns", 3072, nullptr, 4, nullptr);

  httpd_config_t httpCfg = HTTPD_DEFAULT_CONFIG();
  httpCfg.server_port = 80;
  httpCfg.max_uri_handlers = 12;
  httpCfg.lru_purge_enable = true;
  httpCfg.stack_size = 6144;

  httpd_handle_t portalServer = nullptr;
  ESP_ERROR_CHECK(httpd_start(&portalServer, &httpCfg));

  const httpd_uri_t uris[] = {
      { "/", HTTP_GET, &handleRoot, nullptr },
      { "/api/scan", HTTP_GET, &handleApiScan, nullptr },
      { "/api/connect", HTTP_POST, &handleApiConnect, nullptr },
      { "/generate_204", HTTP_GET, &handleCaptiveRedirect, nullptr },
      { "/hotspot-detect.html", HTTP_GET, &handleCaptiveRedirect, nullptr },
      { "/connecttest.txt", HTTP_GET, &handleCaptiveRedirect, nullptr },
      { "/ncsi.txt", HTTP_GET, &handleCaptiveRedirect, nullptr },
  };
  for (const auto& u: uris) {
    httpd_register_uri_handler(portalServer, &u);
  }
  httpd_register_err_handler(portalServer, HTTPD_404_NOT_FOUND, &handle404Redirect);

  ESP_LOGI(TAG, "============================================================");
  ESP_LOGI(TAG, "Wi-Fi Setup Portal ACTIVE!");
  ESP_LOGI(TAG, "  1. Connect phone/laptop to Wi-Fi: %s", apSsid);
  ESP_LOGI(TAG, "  2. Captive portal opens automatically (or visit http://192.168.4.1/)");
  ESP_LOGI(TAG, "============================================================");

  // Block until user provisions valid Wi-Fi credentials via the browser.
  xSemaphoreTake(sPortalDoneSem, portMAX_DELAY);

  // Give browser time to finish receiving and rendering the success screen with the new IP.
  vTaskDelay(pdMS_TO_TICKS(2500));

  ESP_LOGI(TAG, "Provisioning complete! Shutting down Captive Portal & SoftAP...");
  sDnsStop.store(true, std::memory_order_release);
  httpd_stop(portalServer);
  vTaskDelay(pdMS_TO_TICKS(300));  // allow DNS task to exit its 200ms recvfrom timeout

  vSemaphoreDelete(sPortalDoneSem);
  sPortalDoneSem = nullptr;

  // Switch to pure STA mode and keep auto-reconnect enabled.
  sAutoReconnect.store(true, std::memory_order_release);
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
}

}  // namespace

WifiPortalResult connectWifiWithCaptivePortal() {
  WifiPortalResult result;
  sWifiEvents = xEventGroupCreate();

  configureResetButton();
  bool forceReset = isResetButtonHeldAtBoot();

  esp_netif_create_default_wifi_sta();
  esp_netif_create_default_wifi_ap();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_FLASH));

  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &onWifiAndIpEvent, nullptr));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &onWifiAndIpEvent, nullptr));

  if (forceReset) {
    ESP_LOGW(TAG, "Erasing saved Wi-Fi credentials in NVS...");
    esp_wifi_restore();
  }

  wifi_config_t savedCfg = {};
  esp_err_t getErr = esp_wifi_get_config(WIFI_IF_STA, &savedCfg);
  bool hasSavedCreds = (getErr == ESP_OK && savedCfg.sta.ssid[0] != '\0');

  if (hasSavedCreds) {
    ESP_LOGI(TAG, "Found saved Wi-Fi SSID '%s' in NVS — connecting...",
        reinterpret_cast<const char*>(savedCfg.sta.ssid));
    sStaRetryCount = 0;
    sAutoReconnect.store(true, std::memory_order_release);
    xEventGroupClearBits(sWifiEvents, kStaGotIpBit | kStaFailedBit);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(
        sWifiEvents, kStaGotIpBit | kStaFailedBit, pdTRUE, pdFALSE, pdMS_TO_TICKS(20000));
    if (bits & kStaGotIpBit) {
      result.connected = true;
      result.ip = sStaIp;
      startResetButtonMonitor();
      return result;
    }

    ESP_LOGW(TAG, "Saved Wi-Fi '%s' unreachable — launching Captive Portal...",
        reinterpret_cast<const char*>(savedCfg.sta.ssid));
  } else {
    ESP_LOGI(TAG, "No saved Wi-Fi credentials in NVS — launching Captive Portal...");
    // Must start Wi-Fi once before esp_wifi_stop() inside runCaptivePortal().
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_start());
  }

  runCaptivePortal();

  result.connected = true;
  result.ip = sStaIp;
  startResetButtonMonitor();
  return result;
}

}  // namespace workerd::esp32

#endif  // CONFIG_WORKERD_NET_WIFI_PORTAL
