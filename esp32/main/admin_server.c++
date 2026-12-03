// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "admin_server.h"
#include "board_id.h"
#include "worker_store.h"

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <sdkconfig.h>

#include <cstring>

namespace workerd::esp32 {

namespace {

const char* TAG = "espworkerd-admin";

// Self-contained Web IDE (~7 KB in Flash .rodata, zero external assets).
constexpr const char kWebIdeHtml[] = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>espworkerd Studio</title>
<style>
:root{--bg:#0d1117;--panel:#161b22;--border:#30363d;--fg:#e6edf3;--muted:#8b949e;--accent:#f38020;--accent2:#ff9c47;--ok:#3fb950;--err:#f85149}
*{box-sizing:border-box}
html,body{height:100%;margin:0;background:var(--bg);color:var(--fg);font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif}
body{display:flex;flex-direction:column}
header{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:10px;padding:12px 16px;background:var(--panel);border-bottom:1px solid var(--border)}
.brand{display:flex;align-items:center;gap:10px;font-weight:700;font-size:15px}
.pill{font-size:11px;font-weight:600;padding:2px 8px;border-radius:999px;border:1px solid var(--border);color:var(--muted);background:#0d1117}
.pill.flash{color:#58a6ff;border-color:#1f6feb}
.pill.builtin{color:#d29922;border-color:#9e6a03}
.meta{display:flex;flex-wrap:wrap;gap:12px;font-size:12px;color:var(--muted);align-items:center}
.toolbar{display:flex;flex-wrap:wrap;align-items:center;gap:8px;padding:10px 16px;background:#11161d;border-bottom:1px solid var(--border)}
button,a.btn{appearance:none;border:1px solid var(--border);background:var(--panel);color:var(--fg);padding:7px 12px;border-radius:6px;font-size:13px;font-weight:600;cursor:pointer;text-decoration:none;display:inline-flex;align-items:center;gap:6px}
button:hover,a.btn:hover{border-color:#8b949e}
button.primary{background:var(--accent);border-color:var(--accent);color:#111}
button.primary:hover{background:var(--accent2);border-color:var(--accent2)}
button.danger{color:var(--err)}
button:disabled{opacity:.5;cursor:not-allowed}
.spacer{flex:1}
.counts{font-size:12px;color:var(--muted);font-family:ui-monospace,SFMono-Regular,Menlo,monospace}
.warn{display:none;padding:10px 16px;background:#3a2705;border-bottom:1px solid #9e6a03;color:#f2cc60;font-size:13px}
main{flex:1;display:flex;flex-direction:column;min-height:0;position:relative}
#editor{flex:1;width:100%;border:0;outline:0;resize:none;padding:14px 16px;background:var(--bg);color:var(--fg);font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-size:13.5px;line-height:1.5;tab-size:2}
#dropOverlay{display:none;position:absolute;inset:0;background:rgba(243,128,32,.14);border:2px dashed var(--accent);align-items:center;justify-content:center;font-size:18px;font-weight:700;color:var(--accent);pointer-events:none}
#output{min-height:46px;max-height:180px;overflow:auto;padding:10px 16px;background:var(--panel);border-top:1px solid var(--border);font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:12.5px;white-space:pre-wrap;word-break:break-word;color:var(--muted)}
#output.ok{color:var(--ok)}
#output.err{color:var(--err)}
</style>
</head>
<body>
<header>
  <div class="brand">
    <span id="boardId">espworkerd</span>
    <span class="pill" id="chip">ESP32</span>
    <span class="pill" id="src">...</span>
  </div>
  <div class="meta">
    <span id="stats">Loading status...</span>
    <a class="btn" id="openWorker" href="#" target="_blank" rel="noopener">Open Worker &#8599;</a>
  </div>
</header>
<div class="warn" id="fallbackWarn">
  Previous uploaded Worker failed during boot, so the device safely fell back to the built-in Worker. Fix and Deploy to resume.
</div>
<div class="toolbar">
  <button class="primary" id="deployBtn" title="Cmd/Ctrl+S">Deploy worker.js</button>
  <button id="uploadBtn">Upload .js&#8230;</button>
  <input type="file" id="fileInput" accept=".js,.mjs,text/javascript,application/javascript" hidden>
  <button id="reloadBtn">Revert Editor</button>
  <button class="danger" id="resetBtn">Reset to Built-in</button>
  <span class="spacer"></span>
  <span class="counts" id="counts">0 bytes</span>
</div>
<main id="dropZone">
  <textarea id="editor" spellcheck="false" autocomplete="off" autocorrect="off" autocapitalize="off" placeholder="// export default { async fetch(request, env, ctx) { ... } }"></textarea>
  <div id="dropOverlay">Drop .js file to load into editor</div>
</main>
<pre id="output">Ready. Press Cmd/Ctrl+S to validate, persist to SPIFFS, and hot-reload.</pre>
<script>
const $=id=>document.getElementById(id);
const ed=$('editor'), out=$('output'), deployBtn=$('deployBtn');
let maxBytes=131072, workerPort=80;

function setOut(msg,cls){out.textContent=msg;out.className=cls||'';}
function fmtKB(b){return (b/1024).toFixed(1)+' KB';}
function updateCounts(){
  const bytes=new TextEncoder().encode(ed.value).length;
  const lines=ed.value?ed.value.split('\n').length:0;
  $('counts').textContent=`${lines} lines \u00b7 ${bytes.toLocaleString()} / ${maxBytes.toLocaleString()} B`;
}

async function refreshStatus(){
  try{
    const r=await fetch('/status');
    const s=await r.json();
    maxBytes=s.maxWorkerBytes||maxBytes;
    workerPort=s.workerPort||80;
    $('chip').textContent=s.chip||'ESP32';
    $('boardId').textContent=s.boardId||'espworkerd';
    document.title=(s.boardId||'espworkerd')+' Studio';
    const src=$('src');
    src.textContent=`${s.source} \u00b7 #${s.reloadCount}`;
    src.className='pill '+(s.source==='flash'?'flash':'builtin');
    const psram=s.freePsram?` \u00b7 PSRAM ${fmtKB(s.freePsram)}`:'';
    const fs=s.spiffsTotal?` \u00b7 FS ${fmtKB(s.spiffsUsed)}/${fmtKB(s.spiffsTotal)}`:'';
    $('stats').textContent=`RAM ${fmtKB(s.freeInternal)}${psram}${fs}`;
    $('fallbackWarn').style.display=s.bootFallback?'block':'none';
    const portSuffix=workerPort===80?'':(':'+workerPort);
    $('openWorker').href=`${location.protocol}//${location.hostname}${portSuffix}/`;
    updateCounts();
  }catch(e){
    $('stats').textContent='Offline';
  }
}

async function loadCode(){
  try{
    const r=await fetch('/worker');
    if(!r.ok)throw new Error('HTTP '+r.status);
    ed.value=await r.text();
    updateCounts();
  }catch(e){
    setOut('Failed to load active worker.js: '+e.message,'err');
  }
}

async function deploy(){
  const code=ed.value;
  const bytes=new TextEncoder().encode(code).length;
  if(!bytes){setOut('Cannot deploy empty worker.js','err');return;}
  if(bytes>maxBytes){setOut(`File too large (${bytes} B > ${maxBytes} B limit)`,'err');return;}
  deployBtn.disabled=true;
  setOut(`Validating & hot-reloading (${bytes.toLocaleString()} bytes)...`);
  try{
    const r=await fetch('/worker',{method:'PUT',headers:{'Content-Type':'text/javascript; charset=utf-8'},body:code});
    const j=await r.json().catch(()=>({ok:false,error:'HTTP '+r.status}));
    if(!r.ok||!j.ok){
      setOut('Deploy rejected (previous Worker still running):\n'+(j.error||('HTTP '+r.status)),'err');
    }else{
      setOut(`Deployed ${j.bytes.toLocaleString()} bytes to SPIFFS and hot-reloaded (reload #${j.reloadCount})!`,'ok');
      await refreshStatus();
    }
  }catch(e){
    setOut('Network error: '+e.message,'err');
  }finally{
    deployBtn.disabled=false;
  }
}

async function resetBuiltin(){
  if(!confirm('Delete saved worker.js from flash and revert to built-in demo Worker?'))return;
  deployBtn.disabled=true;
  try{
    const r=await fetch('/worker',{method:'DELETE'});
    const j=await r.json();
    if(!r.ok||!j.ok){setOut('Reset failed: '+(j.error||r.status),'err');return;}
    await loadCode();
    await refreshStatus();
    setOut('Reverted to built-in default Worker.','ok');
  }catch(e){
    setOut('Reset error: '+e.message,'err');
  }finally{
    deployBtn.disabled=false;
  }
}

ed.addEventListener('input',updateCounts);
ed.addEventListener('keydown',e=>{
  if((e.metaKey||e.ctrlKey)&&e.key.toLowerCase()==='s'){e.preventDefault();deploy();return;}
  if(e.key==='Tab'){
    e.preventDefault();
    const s=ed.selectionStart,t=ed.selectionEnd;
    ed.value=ed.value.slice(0,s)+'  '+ed.value.slice(t);
    ed.selectionStart=ed.selectionEnd=s+2;
    updateCounts();
  }
});
deployBtn.onclick=deploy;
$('reloadBtn').onclick=async()=>{await loadCode();setOut('Loaded currently running worker.js into editor.');};
$('resetBtn').onclick=resetBuiltin;
$('uploadBtn').onclick=()=>$('fileInput').click();
$('fileInput').onchange=async e=>{
  const f=e.target.files[0];if(!f)return;
  ed.value=await f.text();updateCounts();
  setOut(`Loaded "${f.name}" (${f.size.toLocaleString()} bytes). Click Deploy or press Cmd/Ctrl+S.`);
  e.target.value='';
};
const dz=$('dropZone'),ov=$('dropOverlay');
dz.addEventListener('dragover',e=>{e.preventDefault();ov.style.display='flex';});
dz.addEventListener('dragleave',e=>{if(e.target===dz)ov.style.display='none';});
dz.addEventListener('drop',async e=>{
  e.preventDefault();ov.style.display='none';
  const f=e.dataTransfer.files[0];if(!f)return;
  ed.value=await f.text();updateCounts();
  setOut(`Loaded "${f.name}" (${f.size.toLocaleString()} bytes). Click Deploy or press Cmd/Ctrl+S.`);
});

refreshStatus();
loadCode();
</script>
</body>
</html>)HTML";

void setCorsHeaders(httpd_req_t* req) {
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, PUT, DELETE, OPTIONS");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
}

esp_err_t sendJsonResponse(httpd_req_t* req, const char* status, cJSON* root) {
  char* text = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (text == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON serialization failed");
    return ESP_FAIL;
  }
  setCorsHeaders(req);
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t res = httpd_resp_sendstr(req, text);
  cJSON_free(text);
  return res;
}

cJSON* buildStatusJson(const AdminServerConfig& cfg) {
  auto st = cfg.workerServer->getStatus();
  auto fs = getWorkerStoreInfo();

  cJSON* root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "ok", true);
  cJSON_AddStringToObject(root, "runtime", boardFamily());
  cJSON_AddStringToObject(root, "boardId", boardId());
  cJSON_AddStringToObject(root, "chip", chipName());
  cJSON_AddStringToObject(root, "series", boardSeries());
  cJSON_AddNumberToObject(root, "workerPort", cfg.workerServer->getPort());
  cJSON_AddNumberToObject(root, "adminPort", cfg.port);
  cJSON_AddBoolToObject(root, "running", st.running);
  cJSON_AddStringToObject(root, "source", st.source.cStr());
  cJSON_AddStringToObject(root, "moduleName", st.moduleName.cStr());
  cJSON_AddNumberToObject(root, "bytes", static_cast<double>(st.codeBytes));
  cJSON_AddNumberToObject(root, "reloadCount", static_cast<double>(st.reloadCount));
  cJSON_AddNumberToObject(root, "uptimeMs", static_cast<double>(st.uptimeMs));
  cJSON_AddBoolToObject(root, "bootFallback", st.bootFallback);
  cJSON_AddNumberToObject(root, "maxWorkerBytes", static_cast<double>(cfg.maxWorkerBytes));
  cJSON_AddNumberToObject(root, "freeInternal",
      static_cast<double>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
  cJSON_AddNumberToObject(root, "freePsram",
      static_cast<double>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
  cJSON_AddBoolToObject(root, "spiffsMounted", fs.mounted);
  cJSON_AddNumberToObject(root, "spiffsTotal", static_cast<double>(fs.totalBytes));
  cJSON_AddNumberToObject(root, "spiffsUsed", static_cast<double>(fs.usedBytes));
  return root;
}

}  // namespace

struct AdminServer::Impl {
  AdminServerConfig config;
  kj::String defaultWorkerCode;
  httpd_handle_t server = nullptr;

  static esp_err_t handleRoot(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, kWebIdeHtml, static_cast<ssize_t>(sizeof(kWebIdeHtml) - 1));
  }

  static esp_err_t handleOptions(httpd_req_t* req) {
    setCorsHeaders(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, nullptr, 0);
  }

  static esp_err_t handleStatus(httpd_req_t* req) {
    auto* self = static_cast<Impl*>(req->user_ctx);
    return sendJsonResponse(req, "200 OK", buildStatusJson(self->config));
  }

  static esp_err_t handleGetWorker(httpd_req_t* req) {
    auto* self = static_cast<Impl*>(req->user_ctx);
    auto code = self->config.workerServer->getWorkerCode();
    setCorsHeaders(req);
    httpd_resp_set_type(req, "text/javascript; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, code.begin(), static_cast<ssize_t>(code.size()));
  }

  static esp_err_t handlePutWorker(httpd_req_t* req) {
    auto* self = static_cast<Impl*>(req->user_ctx);

    if (req->content_len == 0) {
      cJSON* err = cJSON_CreateObject();
      cJSON_AddBoolToObject(err, "ok", false);
      cJSON_AddStringToObject(err, "error", "Empty request body: send ES module JS source");
      return sendJsonResponse(req, "400 Bad Request", err);
    }
    if (req->content_len > self->config.maxWorkerBytes) {
      cJSON* err = cJSON_CreateObject();
      cJSON_AddBoolToObject(err, "ok", false);
      auto msg = kj::str("Worker script too large (", req->content_len, " bytes > ",
          self->config.maxWorkerBytes, " byte limit)");
      cJSON_AddStringToObject(err, "error", msg.cStr());
      return sendJsonResponse(req, "413 Payload Too Large", err);
    }

    // Receive full body (allocations > 4 KB automatically land in PSRAM on ESP32-S3).
    auto buf = kj::heapString(req->content_len);
    size_t received = 0;
    while (received < req->content_len) {
      int r = httpd_req_recv(req, buf.begin() + received, req->content_len - received);
      if (r <= 0) {
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        ESP_LOGW(TAG, "Client disconnected mid-upload (%u / %u bytes)",
            (unsigned)received, (unsigned)req->content_len);
        return ESP_FAIL;
      }
      received += static_cast<size_t>(r);
    }

    // Validate & hot-reload in-place BEFORE persisting to SPIFFS so bad code never overwrites flash.
    kj::String reloadErr;
    esp_err_t reloadRes = self->config.workerServer->reloadWorker(buf, "flash"_kj, reloadErr);
    if (reloadRes != ESP_OK) {
      cJSON* err = cJSON_CreateObject();
      cJSON_AddBoolToObject(err, "ok", false);
      cJSON_AddStringToObject(err, "error",
          reloadErr.size() > 0 ? reloadErr.cStr() : esp_err_to_name(reloadRes));
      return sendJsonResponse(req, "400 Bad Request", err);
    }

    esp_err_t saveRes = saveWorker(buf);
    if (saveRes != ESP_OK) {
      ESP_LOGE(TAG, "Worker hot-reloaded in RAM, but saving to SPIFFS failed: %s",
          esp_err_to_name(saveRes));
      cJSON* err = cJSON_CreateObject();
      cJSON_AddBoolToObject(err, "ok", false);
      cJSON_AddStringToObject(
          err, "error", "Worker hot-reloaded in RAM, but persisting to SPIFFS flash failed");
      return sendJsonResponse(req, "500 Internal Server Error", err);
    }
    clearWorkerBootPending();

    return sendJsonResponse(req, "200 OK", buildStatusJson(self->config));
  }

  static esp_err_t handleDeleteWorker(httpd_req_t* req) {
    auto* self = static_cast<Impl*>(req->user_ctx);
    deleteSavedWorker();

    kj::String reloadErr;
    esp_err_t reloadRes =
        self->config.workerServer->reloadWorker(self->defaultWorkerCode, "builtin"_kj, reloadErr);
    if (reloadRes != ESP_OK) {
      cJSON* err = cJSON_CreateObject();
      cJSON_AddBoolToObject(err, "ok", false);
      cJSON_AddStringToObject(err, "error",
          reloadErr.size() > 0 ? reloadErr.cStr() : esp_err_to_name(reloadRes));
      return sendJsonResponse(req, "500 Internal Server Error", err);
    }

    return sendJsonResponse(req, "200 OK", buildStatusJson(self->config));
  }
};

AdminServer::AdminServer(AdminServerConfig config) {
  impl = new Impl{};
  impl->config = config;
  impl->defaultWorkerCode = kj::str(config.defaultWorkerCode);
}

AdminServer::~AdminServer() noexcept {
  stop();
  delete impl;
  impl = nullptr;
}

esp_err_t AdminServer::start() {
  if (impl == nullptr || impl->config.workerServer == nullptr) {
    return ESP_ERR_INVALID_ARG;
  }

  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = impl->config.port;
  // Use a distinct internal UDP control port so this server coexists with EspHttpServer (:80).
  cfg.ctrl_port = 32769;
  cfg.stack_size = 8192;
  cfg.max_uri_handlers = 10;
  cfg.uri_match_fn = httpd_uri_match_wildcard;

  esp_err_t err = httpd_start(&impl->server, &cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start Admin HTTP server on port %u: %s",
        (unsigned)impl->config.port, esp_err_to_name(err));
    return err;
  }

  auto reg = [&](const char* uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t*)) {
    httpd_uri_t u{};
    u.uri = uri;
    u.method = method;
    u.handler = handler;
    u.user_ctx = impl;
    httpd_register_uri_handler(impl->server, &u);
  };

  reg("/", HTTP_GET, &Impl::handleRoot);
  reg("/status", HTTP_GET, &Impl::handleStatus);
  reg("/worker", HTTP_GET, &Impl::handleGetWorker);
  reg("/worker", HTTP_PUT, &Impl::handlePutWorker);
  reg("/worker", HTTP_POST, &Impl::handlePutWorker);
  reg("/worker", HTTP_DELETE, &Impl::handleDeleteWorker);
  reg("/*", HTTP_OPTIONS, &Impl::handleOptions);

  ESP_LOGI(TAG, "Admin Studio & Upload API listening on port %u (GET /, PUT /worker, GET /status)",
      (unsigned)impl->config.port);
  return ESP_OK;
}

void AdminServer::stop() {
  if (impl != nullptr && impl->server != nullptr) {
    httpd_stop(impl->server);
    impl->server = nullptr;
  }
}

}  // namespace workerd::esp32
