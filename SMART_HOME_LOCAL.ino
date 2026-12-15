#include "esp_sntp.h"
#include "time.h"
#include <Arduino.h>
#include <Ticker.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <new>

#include "mbedtls/gcm.h"
#include "mbedtls/md.h"
#include <Adafruit_AHT10.h>
#include <ArduinoJson.h>
#include <Dusk2Dawn.h>
#include <ESPAsyncWebServer.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <SPI.h>
#include <SPIFFS.h>
#include <Wire.h>

// PIN DEFINITIONS
#define INPUT_SWITCH_1 36
#define INPUT_SWITCH_2 39
#define INPUT_SWITCH_3 34
#define INPUT_SWITCH_4 35

#define OUTPUT_SWITCH_1 23
#define OUTPUT_SWITCH_2 19
#define OUTPUT_SWITCH_3 18
#define OUTPUT_SWITCH_4 25

#define LED_PIN 16
#define BUILTIN_LED_PIN 2
#define BUZZER_PIN 17
#define BOOT_BUTTON 0

#define NUM_SWITCHES 4
#define AUTOMATION_SOURCE_COUNT 6

enum AutomationSourceType : uint8_t {
  AUTOMATION_TIMER = 0,
  AUTOMATION_SCHEDULE = 1,
  AUTOMATION_FUTURE_SCHEDULE = 2,
  AUTOMATION_TEMPERATURE = 3,
  AUTOMATION_HUMIDITY = 4,
  AUTOMATION_SUN = 5
};

const int outPin[NUM_SWITCHES] = {OUTPUT_SWITCH_1, OUTPUT_SWITCH_2,
                                  OUTPUT_SWITCH_3, OUTPUT_SWITCH_4};
const int inPin[NUM_SWITCHES] = {INPUT_SWITCH_1, INPUT_SWITCH_2, INPUT_SWITCH_3,
                                 INPUT_SWITCH_4};
const char *DEFAULT_NTP_SERVER = "pool.ntp.org";
const char *DEFAULT_TIME_ZONE = "+00:00";
const float DEFAULT_LATITUDE = 51.5074f;
const float DEFAULT_LONGITUDE = -0.1278f;
const char *DEFAULT_SWITCH_NAMES[NUM_SWITCHES] = {"DEVICE-1", "DEVICE-2",
                                                  "DEVICE-3", "DEVICE-4"};
const char *DEFAULT_SWITCH_ICONS[NUM_SWITCHES] = {"home", "home", "home",
                                                  "home"};

// GLOBAL OBJECTS
AsyncWebServer server(80);
Preferences prefs;
Adafruit_AHT10 aht;
volatile bool pendingWebServerRestart = false;

// STATE VARIABLES
bool swState[NUM_SWITCHES] = {false, false, false, false};
String swName[NUM_SWITCHES] = {"DEVICE-1", "DEVICE-2", "DEVICE-3", "DEVICE-4"};
String swIcon[NUM_SWITCHES] = {"home", "home", "home", "home"};

enum RelayModeType : uint8_t {
  RELAY_MODE_OFF = 0,
  RELAY_MODE_ON = 1,
  RELAY_MODE_REMEMBER = 2
};
RelayModeType relayMode[NUM_SWITCHES] = {RELAY_MODE_OFF, RELAY_MODE_OFF, RELAY_MODE_OFF, RELAY_MODE_OFF};

enum SwActionModeType : uint8_t {
  SW_ACTION_TOGGLE = 0, // Toggle on Every Flip (Default)
  SW_ACTION_SYNC = 1    // Fixed Position Sync
};
SwActionModeType swActionMode[NUM_SWITCHES] = {
    SW_ACTION_TOGGLE, SW_ACTION_TOGGLE, SW_ACTION_TOGGLE, SW_ACTION_TOGGLE};

volatile bool nvsRelayDirty[NUM_SWITCHES] = {false, false, false, false};

// Timers - volatile (RAM only, lost on power cut)
struct SwTimer {
  bool active = false;
  bool paused = false;
  unsigned long endMs = 0;
  unsigned long remainingMs = 0;
  bool targetState = false;
};
SwTimer swTimers[NUM_SWITCHES];

// WiFi
bool dhcpOn = true;
String sIp, sMask = "255.255.255.0", sGw, sDns = "8.8.8.8";
bool portalFlag = false;

SemaphoreHandle_t swStateMutex = nullptr;

bool spiffsMounted = false;
SemaphoreHandle_t fsMutex = nullptr;
SemaphoreHandle_t uploadAuthMutex = nullptr;

// /upload Security & 5s+10s Forget-BOOT Constants (ESP32 Dev Kit / SPIFFS)
static constexpr size_t MAX_SMALL_JSON_BYTES = 1024;
static constexpr uint32_t MIN_FREE_HEAP_FOR_UPLOAD = 16000;
static constexpr uint8_t UPLOAD_AUTH_MAX_ATTEMPTS = 3;
static constexpr unsigned long UPLOAD_SESSION_TTL_MS = 900000UL;       // 15 min inactivity timeout
static constexpr unsigned long UPLOAD_FORGET_PRESS_WINDOW_MS = 5000UL; // 5s window to press BOOT
static constexpr unsigned long UPLOAD_FORGET_HOLD_MS = 10000UL;        // 10s continuous hold
static constexpr unsigned long UPLOAD_FORGET_DEBOUNCE_MS = 120UL;      // Switch bounce tolerance

uint8_t uploadAuthFailedAttempts = 0;
bool uploadAuthLocked = false;         // Resets ONLY on fresh hardware restart or BOOT Forget
char uploadSessionToken[65] = "";      // 256-bit random hex token (64 chars + NUL)
IPAddress uploadSessionIp(0, 0, 0, 0); // Token bound to client IP
unsigned long uploadSessionLastSeenMs = 0;

enum UploadForgetState : uint8_t {
  UF_IDLE = 0,
  UF_WAIT_PRESS,
  UF_HOLDING,
  UF_DONE,
  UF_TIMEOUT,
  UF_RELEASED_EARLY
};
UploadForgetState ufState = UF_IDLE;
unsigned long ufWindowDeadlineMs = 0;
unsigned long ufHoldStartMs = 0;
unsigned long ufReleaseSinceMs = 0;
char ufStatusMsg[96] = "";
enum AdminResetBootState : uint8_t {
  ARB_IDLE = 0,
  ARB_WAIT_PRESS,
  ARB_HOLDING,
  ARB_READY,
  ARB_TIMEOUT,
  ARB_RELEASED_EARLY
};
AdminResetBootState arbState = ARB_IDLE;
unsigned long arbWindowDeadlineMs = 0;
unsigned long arbHoldStartMs = 0;
unsigned long arbReleaseSinceMs = 0;
char arbStatusMsg[96] = "";

struct FsFileUploadSession {
  bool active = false;
  AsyncWebServerRequest *owner = nullptr;
  File file;
  char path[36] = "";
  size_t bytesWritten = 0;
  bool fileOpened = false;
  bool ok = false;
  char errorMsg[64] = "";
};
FsFileUploadSession fsUploadSession;

struct SmallJsonBody {
  char data[MAX_SMALL_JSON_BYTES + 1];
  size_t len = 0;
  bool overflow = false;
};

static const char UPLOAD_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Flash Uploader</title>
<style>
  :root{--bg:#0d1117;--card:#161b22;--bd:#30363d;--tx:#e6edf3;--mut:#8b949e;--acc:#2f81f7;--ok:#3fb950;--warn:#d29922;--err:#f85149}
  *{box-sizing:border-box;font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
  body{margin:0;background:var(--bg);color:var(--tx);padding:20px}
  .wrap{max-width:720px;margin:0 auto}
  .card{background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:18px;margin-bottom:16px}
  .hidden{display:none!important}
  h1{margin:0 0 6px;font-size:20px;display:flex;justify-content:space-between;align-items:center;gap:10px;flex-wrap:wrap}
  .sub{color:var(--mut);font-size:13px;margin:0 0 14px}
  .field{margin-bottom:12px}
  .field label{display:block;font-size:12px;color:var(--mut);margin-bottom:5px;font-weight:600}
  .field input{width:100%;background:#0d1117;border:1px solid var(--bd);border-radius:8px;padding:10px 12px;color:var(--tx);font-size:14px;outline:none}
  .field input:focus{border-color:var(--acc)}
  .alert{padding:10px 12px;border-radius:8px;font-size:13px;margin-bottom:12px;border:1px solid var(--bd);background:#0d1117}
  .alert.err{border-color:rgba(248,81,73,.5);background:rgba(248,81,73,.1);color:#ffa198}
  .alert.ok{border-color:rgba(63,185,80,.5);background:rgba(63,185,80,.1);color:#7ee787}
  .alert.warn{border-color:rgba(210,153,34,.5);background:rgba(210,153,34,.1);color:#f2cc60}
  .stats{display:grid;grid-template-columns:repeat(auto-fit,minmax(140px,1fr));gap:10px;margin-bottom:12px}
  .stat{background:#0d1117;border:1px solid var(--bd);border-radius:8px;padding:10px}
  .stat b{display:block;font-size:15px;margin-top:2px}
  .stat span{font-size:11px;color:var(--mut);text-transform:uppercase}
  .bar{height:8px;background:#21262d;border-radius:99px;overflow:hidden}
  .bar>div{height:100%;background:var(--acc);width:0%;transition:width .18s}
  .drop{border:2px dashed var(--bd);border-radius:10px;padding:24px 16px;text-align:center;cursor:pointer;transition:.15s}
  .drop.over{border-color:var(--acc);background:rgba(47,129,247,.08)}
  .drop.has-files{border-color:var(--ok);background:rgba(63,185,80,.04);text-align:left;padding:16px}
  .dz-head{display:flex;justify-content:space-between;align-items:center;margin-bottom:10px;gap:8px;flex-wrap:wrap}
  .dz-list{display:flex;flex-direction:column;gap:6px;max-height:220px;overflow:auto}
  .dz-item{display:flex;align-items:center;justify-content:space-between;gap:10px;background:#0d1117;border:1px solid var(--bd);border-radius:8px;padding:7px 10px;font-size:13px}
  .dz-name{font-family:ui-monospace,Consolas,monospace;word-break:break-all}
  .dz-meta{display:flex;align-items:center;gap:8px;flex-shrink:0}
  .dz-sz{font-family:ui-monospace,Consolas,monospace;font-size:12px;color:var(--mut)}
  .dz-rm{background:transparent;border:1px solid rgba(248,81,73,.4);color:var(--err);border-radius:6px;padding:2px 7px;font-size:12px;cursor:pointer}
  .row{display:flex;gap:10px;flex-wrap:wrap;margin-top:12px;align-items:center}
  button,a.btn{background:var(--acc);color:#fff;border:0;border-radius:8px;padding:9px 14px;font-size:14px;font-weight:600;cursor:pointer;text-decoration:none;display:inline-flex;align-items:center;gap:6px}
  button.sec,a.sec{background:#21262d;border:1px solid var(--bd);color:var(--tx)}
  button.warn{background:rgba(210,153,34,.18);border:1px solid rgba(210,153,34,.5);color:#f2cc60}
  button.del{background:transparent;border:1px solid rgba(248,81,73,.4);color:var(--err);padding:4px 9px;font-size:12px}
  button:disabled{opacity:.5;cursor:not-allowed}
  #log{margin-top:12px;font-family:ui-monospace,Consolas,monospace;font-size:12px;background:#0d1117;border:1px solid var(--bd);border-radius:8px;padding:10px;max-height:160px;overflow:auto;white-space:pre-wrap;display:none}
  table{width:100%;border-collapse:collapse;font-size:13px}
  th,td{text-align:left;padding:8px 6px;border-bottom:1px solid var(--bd)}
  th{color:var(--mut);font-weight:600;font-size:12px}
  td.sz{font-family:ui-monospace,Consolas,monospace;color:var(--mut);white-space:nowrap}
  td.act{text-align:right;white-space:nowrap}
</style>
</head>
<body>
<div class="wrap">
  <div class="card" id="authCard" style="max-width:440px;margin:32px auto">
    <h1><span>Protected Flash Uploader</span></h1>
    <p class="sub">Sign in with an <b>Admin</b>. Maximum 3 failed attempts before hardware restart is required.</p>
    <div id="authMsg" class="alert hidden"></div>
    <form id="loginForm" onsubmit="doLogin(event)">
      <div class="field">
        <label for="uName">Admin Username</label>
        <input id="uName" type="text" autocomplete="username" required>
      </div>
      <div class="field">
        <label for="uPass">Password</label>
        <input id="uPass" type="password" autocomplete="current-password" required>
      </div>
      <div class="row" style="justify-content:space-between">
        <button id="loginBtn" type="submit">Unlock</button>
        <button id="forgetBtn" type="button" class="warn" onclick="startForgetFlow()">Forget</button>
      </div>
    </form>

    <div id="forgetBox" class="hidden" style="margin-top:14px;padding-top:14px;border-top:1px solid var(--bd)">
      <div id="forgetText" style="font-size:13px;font-weight:600;margin-bottom:8px"></div>
      <div class="bar"><div id="forgetBar"></div></div>
    </div>
  </div>

  <div id="uploaderApp" class="hidden">
    <div class="card">
      <h1>
        <span>Flash Storage Uploader</span>
        <span style="display:flex;gap:8px;flex-wrap:wrap">
          <a class="btn sec" href="/">Open Home</a>
          <button class="sec" onclick="rebootDevice()">Reboot</button>
          <button class="del" onclick="doLogout()">Logout</button>
        </span>
      </h1>
      <p class="sub">Drop all <b>.gz</b> / web files from your <code>data/</code> folder here to upload directly into SPIFFS flash.</p>
      <div class="stats">
        <div class="stat"><span>Board / FS</span><b id="stBoard">-</b></div>
        <div class="stat"><span>Storage Used</span><b id="stUsed">-</b></div>
        <div class="stat"><span>Storage Free</span><b id="stFree">-</b></div>
        <div class="stat"><span>Free Heap</span><b id="stHeap">-</b></div>
      </div>
      <div class="bar"><div id="stBar"></div></div>
    </div>

    <div class="card">
      <div class="drop" id="dropZone" onclick="fileInput.click()">
        <div id="dzEmpty">
          <div style="font-size:15px;font-weight:600">Drag &amp; drop the files here</div>
          <div style="font-size:12px;color:var(--mut);margin-top:4px">Supports multiple files (index.html.gz, config.html.gz, index.svg.gz, settings.svg.gz)</div>
        </div>
        <div id="dzFilled" class="hidden">
          <div class="dz-head">
            <span style="font-size:13px;font-weight:600;color:var(--ok)" id="dzSummary">0 files ready to upload</span>
            <span style="font-size:12px;color:var(--mut)">Click or drop more files to add</span>
          </div>
          <div id="dropFileList" class="dz-list"></div>
        </div>
        <input id="fileInput" type="file" multiple style="display:none">
      </div>
      <div class="row">
        <button id="upBtn" onclick="uploadQueued()" disabled>Upload (0)</button>
        <button id="clrBtn" class="sec" onclick="clearQueue()" disabled>Clear Queue</button>
        <button class="sec" onclick="loadList()">Refresh List</button>
        <span id="upStatus" style="font-size:13px;color:var(--mut)"></span>
      </div>
      <div class="bar" style="margin-top:10px"><div id="upBar"></div></div>
      <div id="log"></div>
    </div>

    <div class="card">
      <h1 style="font-size:16px;margin-bottom:10px"><span>Files in Flash (<span id="fCount">0</span>)</span></h1>
      <table>
        <thead><tr><th>Path</th><th>Size</th><th style="text-align:right">Action</th></tr></thead>
        <tbody id="fBody"><tr><td colspan="3" style="color:var(--mut)">Loading...</td></tr></tbody>
      </table>
    </div>
  </div>
</div>
<script>
let authToken = '';
let queued = [];
let forgetTimer = null;

const authCard = document.getElementById('authCard');
const authMsg = document.getElementById('authMsg');
const loginBtn = document.getElementById('loginBtn');
const forgetBtn = document.getElementById('forgetBtn');
const forgetBox = document.getElementById('forgetBox');
const forgetText = document.getElementById('forgetText');
const forgetBar = document.getElementById('forgetBar');
const uploaderApp = document.getElementById('uploaderApp');

const dropZone = document.getElementById('dropZone');
const dzEmpty = document.getElementById('dzEmpty');
const dzFilled = document.getElementById('dzFilled');
const dzSummary = document.getElementById('dzSummary');
const dropFileList = document.getElementById('dropFileList');
const fileInput = document.getElementById('fileInput');
const upBtn = document.getElementById('upBtn');
const clrBtn = document.getElementById('clrBtn');
const upStatus = document.getElementById('upStatus');
const upBar = document.getElementById('upBar');
const logEl = document.getElementById('log');

function escHtml(s){
  return String(s).replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
}
function fmtBytes(b){
  if(b >= 1048576) return (b/1048576).toFixed(2)+' MB';
  if(b >= 1024) return (b/1024).toFixed(1)+' KB';
  return b+' B';
}
function showAuthAlert(type, msg){
  authMsg.className = 'alert ' + type;
  authMsg.textContent = msg;
  authMsg.classList.remove('hidden');
}
function authHeaders(){
  return authToken ? { 'X-Upload-Token': authToken } : {};
}
function lockUiToAuth(msg){
  authToken = '';
  uploaderApp.classList.add('hidden');
  authCard.classList.remove('hidden');
  if(msg) showAuthAlert('err', msg);
}
function addLog(msg){
  logEl.style.display='block';
  logEl.textContent += msg + '\n';
  logEl.scrollTop = logEl.scrollHeight;
}

function renderDropZone(){
  upBtn.textContent = 'Upload (' + queued.length + ')';
  upBtn.disabled = queued.length === 0;
  clrBtn.disabled = queued.length === 0;
  if(!queued.length){
    dropZone.classList.remove('has-files');
    dzEmpty.classList.remove('hidden');
    dzFilled.classList.add('hidden');
    dropFileList.innerHTML = '';
    return;
  }
  const totalBytes = queued.reduce((s, f) => s + f.size, 0);
  dropZone.classList.add('has-files');
  dzEmpty.classList.add('hidden');
  dzFilled.classList.remove('hidden');
  dzSummary.textContent = queued.length + ' file' + (queued.length > 1 ? 's' : '') + ' ready (' + fmtBytes(totalBytes) + ')';
  dropFileList.innerHTML = queued.map((f, idx) =>
    '<div class="dz-item" onclick="event.stopPropagation()">' +
      '<span class="dz-name">' + escHtml(f.name) + '</span>' +
      '<span class="dz-meta"><span class="dz-sz">' + fmtBytes(f.size) + '</span>' +
      '<button type="button" class="dz-rm" title="Remove" onclick="removeQueued(' + idx + ',event)">&times;</button></span>' +
    '</div>'
  ).join('');
}
function addFilesToQueue(fileList){
  const incoming = Array.from(fileList || []);
  for(const f of incoming){
    const existingIdx = queued.findIndex(x => x.name === f.name);
    if(existingIdx >= 0) queued[existingIdx] = f;
    else queued.push(f);
  }
  fileInput.value = '';
  renderDropZone();
}
function removeQueued(idx, ev){
  if(ev) ev.stopPropagation();
  queued.splice(idx, 1);
  renderDropZone();
}
function clearQueue(){
  queued = [];
  fileInput.value = '';
  renderDropZone();
}

fileInput.addEventListener('change', e => addFilesToQueue(e.target.files));
dropZone.addEventListener('dragover', e => { e.preventDefault(); dropZone.classList.add('over'); });
dropZone.addEventListener('dragleave', () => dropZone.classList.remove('over'));
dropZone.addEventListener('drop', e => {
  e.preventDefault();
  dropZone.classList.remove('over');
  addFilesToQueue(e.dataTransfer.files);
});

async function checkAuthStatus(){
  try{
    const r = await fetch('/api/upload-auth/status', { cache:'no-store' });
    const d = await r.json();
    if(d.locked){
      loginBtn.disabled = true;
      showAuthAlert('err', 'LOCKED: Maximum 3 failed attempts reached. A fresh hardware restart of the ESP32 is required (or use Forget with physical BOOT button).');
    } else {
      loginBtn.disabled = false;
      if(d.failedAttempts > 0){
        showAuthAlert('warn', 'Failed attempts: ' + d.failedAttempts + '/3. Remaining: ' + d.remainingAttempts);
      }
    }
  }catch(e){}
}

async function doLogin(ev){
  ev.preventDefault();
  const username = document.getElementById('uName').value.trim();
  const password = document.getElementById('uPass').value;
  loginBtn.disabled = true;
  try{
    const r = await fetch('/api/upload-auth/login', {
      method:'POST',
      headers:{'Content-Type':'application/json'},
      body: JSON.stringify({ username, password })
    });
    const d = await r.json();
    if(r.ok && d.ok && d.token){
      authToken = d.token;
      document.getElementById('uPass').value = '';
      authMsg.classList.add('hidden');
      authCard.classList.add('hidden');
      uploaderApp.classList.remove('hidden');
      await loadList();
      return;
    }
    if(d.locked){
      loginBtn.disabled = true;
      showAuthAlert('err', d.error || 'LOCKED after 3 failed attempts. Fresh hardware restart required.');
    } else {
      loginBtn.disabled = false;
      showAuthAlert('err', (d.error || 'Invalid credentials') + ' (' + d.remainingAttempts + ' attempt(s) left)');
    }
  }catch(e){
    loginBtn.disabled = false;
    showAuthAlert('err', 'Connection error: ' + e.message);
  }
}

async function doLogout(){
  try{ await fetch('/api/upload-auth/logout', { method:'POST', headers: authHeaders() }); }catch(e){}
  clearQueue();
  lockUiToAuth('');
  showAuthAlert('ok', 'Logged out securely.');
}

async function startForgetFlow(){
  if(forgetTimer){ clearInterval(forgetTimer); forgetTimer = null; }
  forgetBtn.disabled = true;
  forgetBox.classList.remove('hidden');
  forgetBar.style.width = '0%';
  forgetBar.style.background = 'var(--warn)';
  forgetText.textContent = 'Arming hardware reset...';
  try{
    const r = await fetch('/api/upload-auth/forget/start', { method:'POST' });
    const d = await r.json();
    if(!r.ok || !d.ok){
      forgetBtn.disabled = false;
      forgetText.textContent = d.error || 'Could not start forget process.';
      return;
    }
    forgetTimer = setInterval(pollForgetStatus, 250);
    pollForgetStatus();
  }catch(e){
    forgetBtn.disabled = false;
    forgetText.textContent = 'Request failed: ' + e.message;
  }
}

async function pollForgetStatus(){
  try{
    const r = await fetch('/api/upload-auth/forget/status', { cache:'no-store' });
    const d = await r.json();
    if(d.state === 'wait_press'){
      const rem = (d.remainingMs / 1000).toFixed(1);
      forgetBar.style.background = 'var(--warn)';
      forgetBar.style.width = Math.min(100, ((5000 - d.remainingMs) / 5000) * 100) + '%';
      forgetText.textContent = "Hold onboard BOOT button within " + rem + "s";
    } else if(d.state === 'holding'){
      const held = (d.heldMs / 1000).toFixed(1);
      forgetBar.style.background = 'var(--acc)';
      forgetBar.style.width = Math.min(100, (d.heldMs / 10000) * 100) + '%';
      forgetText.textContent = "Keep holding BOOT button " + held + "s / 10s";
    } else {
      clearInterval(forgetTimer);
      forgetTimer = null;
      forgetBtn.disabled = false;
      if(d.state === 'done'){
        forgetBar.style.background = 'var(--ok)';
        forgetBar.style.width = '100%';
        forgetText.textContent = 'Reset complete!';
        loginBtn.disabled = false;
        document.getElementById('uName').value = 'esp';
        document.getElementById('uPass').value = '';
        showAuthAlert('ok', 'All Users erased! Default Admin: esp / 456456');
      } else {
        forgetBar.style.background = 'var(--err)';
        if(d.state === 'timeout') forgetBar.style.width = '100%';
        forgetText.textContent = '';
        forgetText.style.marginBottom = '0';
        showAuthAlert('err', d.message || 'Hardware verification failed. Try again.');
      }
    }
  }catch(e){}
}

async function uploadQueued(){
  if(!queued.length || !authToken) return;
  upBtn.disabled = true;
  clrBtn.disabled = true;
  logEl.textContent = '';
  let okCount = 0;
  for(let i=0;i<queued.length;i++){
    const f = queued[i];
    upStatus.textContent = 'Uploading ' + (i+1) + '/' + queued.length + ': ' + f.name;
    upBar.style.width = Math.round((i / queued.length) * 100) + '%';
    const fd = new FormData();
    fd.append('file', f, f.name);
    try{
      const r = await fetch('/api/fs/upload', { method:'POST', headers: authHeaders(), body:fd });
      if(r.status === 401){ lockUiToAuth('Session expired. Please login again.'); return; }
      const j = await r.json();
      if(r.ok && j.ok){
        okCount++;
        addLog('[OK] ' + j.path + ' (' + fmtBytes(j.bytes) + ')');
      } else {
        addLog('[ERR] ' + f.name + ': ' + (j.error || r.status));
      }
    }catch(err){
      addLog('[ERR] ' + f.name + ': ' + err.message);
    }
  }
  upBar.style.width = '100%';
  upStatus.textContent = 'Done: ' + okCount + '/' + queued.length + ' uploaded.';
  clearQueue();
  await loadList();
}

async function delFile(path){
  if(!confirm('Delete ' + path + '?')) return;
  const r = await fetch('/api/fs/delete?path=' + encodeURIComponent(path), { method:'POST', headers: authHeaders() });
  if(r.status === 401){ lockUiToAuth('Session expired. Please login again.'); return; }
  if(r.ok) await loadList();
}

async function rebootDevice(){
  if(!confirm('Reboot device now?')) return;
  const r = await fetch('/api/fs/reboot', { method:'POST', headers: authHeaders() });
  if(r.status === 401){ lockUiToAuth('Session expired. Please login again.'); return; }
  upStatus.textContent = 'Rebooting...';
}

async function loadList(){
  try{
    const r = await fetch('/api/fs/list', { cache:'no-store', headers: authHeaders() });
    if(r.status === 401){ lockUiToAuth('Session expired. Please login again.'); return; }
    const d = await r.json();
    document.getElementById('stBoard').textContent = d.board + ' / ' + d.fsType;
    document.getElementById('stUsed').textContent = fmtBytes(d.usedBytes) + ' / ' + fmtBytes(d.totalBytes);
    document.getElementById('stFree').textContent = fmtBytes(d.freeBytes);
    document.getElementById('stHeap').textContent = fmtBytes(d.freeHeap);
    const pct = d.totalBytes ? Math.min(100, (d.usedBytes / d.totalBytes) * 100) : 0;
    document.getElementById('stBar').style.width = pct.toFixed(1) + '%';
    document.getElementById('fCount').textContent = d.files.length;
    const tb = document.getElementById('fBody');
    if(!d.files.length){
      tb.innerHTML = '<tr><td colspan="3" style="color:var(--mut)">No files in flash yet. Upload your data/ files above.</td></tr>';
      return;
    }
    d.files.sort((a,b)=>a.name.localeCompare(b.name));
    tb.innerHTML = d.files.map(f =>
      '<tr><td>' + escHtml(f.name) + '</td><td class="sz">' + fmtBytes(f.size) +
      '</td><td class="act"><button class="del" onclick="delFile(\'' + f.name.replace(/\\/g,'\\\\').replace(/'/g,"\\'") + '\')">Delete</button></td></tr>'
    ).join('');
  }catch(e){
    document.getElementById('fBody').innerHTML = '<tr><td colspan="3" style="color:var(--err)">Failed to read flash list</td></tr>';
  }
}

checkAuthStatus();
</script>
</body>
</html>)rawliteral";

const char *PRIMARY_ADMIN_ID = "esp";
const char *PRIMARY_ADMIN_PASS = "456456";
String configuredPrimaryAdminId = String(PRIMARY_ADMIN_ID);
String configuredPrimaryAdminPass = String(PRIMARY_ADMIN_PASS);

// Security: Web Session Token & External API Key
bool apiKeyEnabled = false;
String configuredApiKey = "";
String webSessionToken = "";

// Admin / Time
String ntpSrv = DEFAULT_NTP_SERVER;
String tzStr = DEFAULT_TIME_ZONE;
String timeFormat = "24h"; // "12h" or "24h"
long gmtOff = 0;
float geoLat = DEFAULT_LATITUDE, geoLon = DEFAULT_LONGITUDE;
String deviceName = "";
bool mdnsEnabled = true;
String mdnsName = "";
volatile bool timeSynced = false;
String lastSyncTimeStr = "";
volatile bool syncTimestampPending = false;

// Validation settings (Default: Enabled & Sessional)
bool loginEnabled = true;
String loginMode = "sessional"; // "sessional" or "everytime"
bool verifyEnabled = true;
int maxLoginAttempts = 3;                            // 1 to 5
String lockoutMode = "restart_or_1h";                // "restart_or_1h" or "restart_only"
int failedAttempts = 0;                              //
bool isLockedOut = false;                            //
unsigned long lockoutStartMs = 0;                    //
const unsigned long LOCKOUT_DURATION_MS = 3600000UL; // 1 Hour

bool ahtOk = false;
bool locOk = true;
bool showTemp = false;
bool showHumid = false;
int tempPrecision = 0;
int humidPrecision = 0;
float currentTemp = 0.0f;
float currentHumid = 0.0f;

uint8_t automationPriorityOrder[AUTOMATION_SOURCE_COUNT] = {
    AUTOMATION_TIMER, AUTOMATION_SCHEDULE, AUTOMATION_FUTURE_SCHEDULE,
    AUTOMATION_TEMPERATURE, AUTOMATION_HUMIDITY, AUTOMATION_SUN};

// VERIFIED AUTOMATION ENGINE STATE & SAFETY CONSTANTS
static constexpr float TEMP_HYSTERESIS_C = 0.3f;
static constexpr float HUMID_HYSTERESIS_PCT = 1.0f;
static constexpr uint8_t SENSOR_CONFIRM_SAMPLES = 2;        // 2 consecutive valid samples (~5s)
static constexpr uint8_t SENSOR_MAX_CONSECUTIVE_ERRORS = 3; // Mark sensor unverified after 3 failed reads
static constexpr unsigned long AUTO_ANTI_CHATTER_MS = 3000UL;
static constexpr unsigned long VERIFY_WARN_INTERVAL_MS = 30000UL;

struct AutomationSourceState {
  bool hasEnabledRules = false; // >= 1 enabled rule exists in NVS for this switch+source
  bool verified = false;        // Prerequisites & data verified (NTP, AHT10, Sun, valid JSON)
  bool active = false;          // Rule is currently active
  bool targetState = false;     // Desired relay state when active
  uint32_t sig = 0;             // Deterministic rule/window signature
  int8_t ruleIdx = -1;          // Active rule index for /api/automations/all
};

struct AutomationEndEvent {
  bool pending = false;
  bool targetState = false;
  uint8_t source = AUTOMATION_SCHEDULE;
};

struct AutomationTimerEvent {
  bool pending = false;
  bool targetState = false;
};

struct SensorDebounceState {
  bool initialized = false;
  bool candActive = false;
  bool candTarget = false;
  uint32_t candSig = 0;
  int8_t candRuleIdx = -1;
  uint8_t confirmCount = 0;
};

bool forcefulToggling = false;
uint32_t activeAutomationSig[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT] = {{0}};
uint32_t overrideAutomationSig[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT] = {{0}};
uint32_t timerSuppressedSig[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT] = {{0}};
int8_t activeAutomationRuleIdx[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT];

AutomationSourceState autoSourceState[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT];
AutomationEndEvent pendingEndEvents[NUM_SWITCHES][2]; // 0 = Schedule, 1 = Future Schedule
AutomationTimerEvent pendingTimerEvents[NUM_SWITCHES];
SensorDebounceState sensorDebounce[NUM_SWITCHES][2]; // 0 = Temperature, 1 = Humidity
long lastEndEventStamp[NUM_SWITCHES][2];
unsigned long lastAutoToggleMs[NUM_SWITCHES] = {0, 0, 0, 0};
uint8_t lastAutoToggleSource[NUM_SWITCHES] = {
    AUTOMATION_SOURCE_COUNT, AUTOMATION_SOURCE_COUNT,
    AUTOMATION_SOURCE_COUNT, AUTOMATION_SOURCE_COUNT};
unsigned long lastVerifyWarnMs[NUM_SWITCHES] = {0, 0, 0, 0};

uint8_t sensorConsecutiveErrors = 0;
bool sensorReadingValid = false;
volatile bool automationEvalDirty = true;
bool automationStateChanged = false;
unsigned long antiChatterRetryAt = 0;

// Sunrise / Sunset
int srMin = 0, ssMin = 0, lastCalcDay = -1;

// Input debounce
bool lastInState[NUM_SWITCHES];
bool rawInState[NUM_SWITCHES];
unsigned long lastDbMs[NUM_SWITCHES] = {0};
const unsigned long DB_DELAY = 50;
unsigned long lastWifiRetryMs = 0;
bool webServerRunning = false;

// Loop intervals
unsigned long lastSchedCheck = 0;
unsigned long lastSensorCheck = 0;
unsigned long lastHeapLog = 0;
int lastCheckedMinute = -1;

// Restart flag
bool restartFlag = false;
unsigned long restartAt = 0;
bool restartScheduleEnabled = false;
int restartScheduleMinute = -1;
uint8_t restartScheduleDayMask = 0;
long lastRestartScheduleStamp = -1;
String restartScheduleLastRunKey = "";
bool factoryResetWifiClearPending = false;
unsigned long factoryResetWifiClearAt = 0;
bool forgetWifiFlag = false;
unsigned long forgetWifiAt = 0;
bool coreRoutesOnly = false;

const uint32_t MIN_FREE_HEAP_FOR_EXTENDED_ROUTES = 15000;
const uint32_t CRITICAL_LOW_HEAP_RESTART_BYTES = 8000;
const int WIFI_CONNECT_MAX_ATTEMPTS = 5;
const unsigned long WIFI_CONNECT_RETRY_MS = 2000;
const unsigned long WIFI_PORTAL_RECOVERY_RESTART_MS = 200;
const unsigned long BOOT_HOLD_RESET_MS = 5000;
const unsigned long BOOT_HOLD_READY_WINDOW_MS = 15000;
const unsigned long RESET_CHECKPOINT_GAP_MS = 700;
const unsigned long RESET_ALL_DONE_GAP_MS = 2000;
const unsigned long RESET_RESTART_BUFFER_MS = 300;
const unsigned long FACTORY_RESET_WIFI_CLEAR_DELAY_MS = 8300;
const unsigned long FACTORY_RESET_RESTART_DELAY_MS = 9300;

unsigned long notifyStorageOffAt = 0;
unsigned long bootButtonPressedAt = 0;
unsigned long bootHoldSatisfiedAt = 0;
bool bootHoldSatisfied = false;

void setRelayState(int index, bool state, const String &source);
void setSwitch(int i, bool st);
void calcSunriseSunset();
void refreshAutomationEnabledFlags(int targetSw = -1);
void resetSensorDebounceState(int sw, int source = -1);
void invalidateAutomationEvaluation(int sw = -1, int source = -1, bool clearOverride = false);
void resolveAndApplyAutomations();
bool parseSensorRulesArray(const String &raw, JsonDocument &doc);
bool lockSwState(TickType_t waitTicks = portMAX_DELAY);
void unlockSwState();
bool readSwState(int index);
void writeSwState(int index, bool value);

String normalizeUserRole(String role);
String normalizeUserId(String id);
String normalizeUserPass(String pass);
bool consumeBootButtonHoldForReset();
bool verifyLogin(const String &u, const String &p, String &role);

// Restart cleanly on heap exhaustion instead of crashing via std::terminate()
static void oomNewHandler() {
  ets_printf("[OOM] operator new failed — restarting\n");
  esp_restart();
}

// BEEP + LED ON NVS CHANGE (49-day rollover safe)
void serviceNotifyStorage() {
  if (notifyStorageOffAt && (int32_t)(millis() - notifyStorageOffAt) >= 0) {
    notifyStorageOffAt = 0;
    digitalWrite(BUZZER_PIN, LOW);
    digitalWrite(LED_PIN, LOW);
  }
}

void notifyStorage() {
  digitalWrite(LED_PIN, HIGH);
  digitalWrite(BUZZER_PIN, HIGH);
  notifyStorageOffAt = millis() + 100;
  if (notifyStorageOffAt == 0)
    notifyStorageOffAt = 1;
}

// TIMEZONE PARSING "+00:00" -> seconds
void parseTZ() {
  int sign = 1;
  if (tzStr.startsWith("-"))
    sign = -1;
  int c = tzStr.indexOf(':');
  int h = 0, m = 0;
  if (c > 0) {
    h = tzStr.substring(1, c).toInt();
    m = tzStr.substring(c + 1).toInt();
  }
  gmtOff = sign * (h * 3600L + m * 60L);
}

void loadTimeSettingsFromAdminStorage() {
  Preferences localPrefs;
  localPrefs.begin("admin", true);
  String storedNtp = localPrefs.getString("ntp", ntpSrv);
  String storedTz = localPrefs.getString("tz", tzStr);
  localPrefs.end();

  storedNtp.trim();
  if (!storedNtp.isEmpty()) {
    ntpSrv = storedNtp;
  }

  storedTz.trim();
  if (!storedTz.isEmpty()) {
    tzStr = storedTz;
  }

  parseTZ();
}

// LOAD SWITCH SETTINGS & PRE-LATCH RELAY PINS WITHOUT FLICKER
void loadSwitchSettings() {
  Preferences localPrefs;
  localPrefs.begin("sw", true);
  for (int i = 0; i < NUM_SWITCHES; i++) {
    swName[i] = localPrefs.getString(("n" + String(i)).c_str(), swName[i]);
    swIcon[i] = localPrefs.getString(("i" + String(i)).c_str(), swIcon[i]);

    String modeStr = localPrefs.getString(("r" + String(i)).c_str(), "off");

    if (modeStr == "on") {
      relayMode[i] = RELAY_MODE_ON;
    } else if (modeStr == "remember") {
      relayMode[i] = RELAY_MODE_REMEMBER;
    } else {
      relayMode[i] = RELAY_MODE_OFF;
    }

    String actModeStr = localPrefs.getString(("m" + String(i)).c_str(), "toggle");
    if (actModeStr == "sync") {
      swActionMode[i] = SW_ACTION_SYNC;
    } else {
      swActionMode[i] = SW_ACTION_TOGGLE;
    }

    bool initialState = false;
    if (relayMode[i] == RELAY_MODE_ON) {
      initialState = true;
    } else if (relayMode[i] == RELAY_MODE_REMEMBER) {
      initialState = localPrefs.getBool(("l" + String(i)).c_str(), false);
    }

    writeSwState(i, initialState);
    pinMode(outPin[i], OUTPUT);
    digitalWrite(outPin[i], initialState ? HIGH : LOW);
  }
  localPrefs.end();
}

void loadWifiSettings() {
  prefs.begin("wfcfg", true);
  dhcpOn = prefs.getBool("dhcp", true);
  sIp = prefs.getString("sip", "");
  sMask = prefs.getString("mask", "255.255.255.0");
  sGw = prefs.getString("gw", "");
  sDns = prefs.getString("dns", "8.8.8.8");
  prefs.end();
}

bool getSavedWifiCredentials(String &ssid, String &pass) {
  Preferences localPrefs;
  localPrefs.begin("wfcfg", true);
  ssid = localPrefs.getString("ssid", "");
  pass = localPrefs.getString("pass", "");
  localPrefs.end();
  return !ssid.isEmpty();
}

bool hasValidStaticConfig(IPAddress &ip, IPAddress &gateway, IPAddress &subnet,
                          IPAddress &dns) {
  return ip.fromString(sIp) && gateway.fromString(sGw) &&
         subnet.fromString(sMask) && dns.fromString(sDns);
}

void applyStationIpConfig() {
  WiFi.mode(WIFI_STA);
  if (!deviceName.isEmpty()) {
    WiFi.setHostname(deviceName.c_str());
  }

  if (dhcpOn) {
    IPAddress zero(0, 0, 0, 0);
    WiFi.config(zero, zero, zero, zero);
    return;
  }

  IPAddress ip, gateway, subnet, dns;
  if (!hasValidStaticConfig(ip, gateway, subnet, dns)) {
    IPAddress zero(0, 0, 0, 0);
    WiFi.config(zero, zero, zero, zero);
    return;
  }

  WiFi.config(ip, gateway, subnet, dns);
}

void saveCurrentWifiCredentials(bool notifyChange = false) {
  String currentSsid = WiFi.SSID();
  if (currentSsid.isEmpty()) {
    return;
  }

  prefs.begin("wfcfg", false);
  prefs.putString("ssid", currentSsid);
  prefs.putString("pass", WiFi.psk());
  prefs.end();

  if (notifyChange) {
    notifyStorage();
  }
}

void prepareWifiForConfigPortal() {
  WiFi.disconnect(false, true);
  delay(200);
  WiFi.softAPdisconnect(true);
  delay(100);
  WiFi.mode(WIFI_AP_STA);
  delay(100);
}

Ticker apLedTicker;
volatile bool apLedState = false;

bool runWifiConfigPortal(bool notifyChange = false,
                         bool restartOnSuccess = true) {
  WiFiManager wm;
  bool success = false;

  wm.setConfigPortalTimeout(180); // 3 minutes
  wm.setAPCallback([](WiFiManager *myWiFiManager) {
    Serial.println("[WIFI] Config portal ready - connect to 'ESP HOME'");
  });

  prepareWifiForConfigPortal();
  Serial.println("[WIFI] Starting forced config portal...");

  // Start blinking built-in LED (GPIO 2) and LED_PIN (GPIO 16) every 250ms
  apLedState = false;
  apLedTicker.attach_ms(250, []() {
    apLedState = !apLedState;
    digitalWrite(BUILTIN_LED_PIN, apLedState ? HIGH : LOW);
    digitalWrite(LED_PIN, apLedState ? HIGH : LOW);
  });

  success = wm.startConfigPortal("ESP HOME");

  // Stop blinking and turn LEDs OFF when AP portal exits
  apLedTicker.detach();
  apLedState = false;
  digitalWrite(BUILTIN_LED_PIN, LOW);
  digitalWrite(LED_PIN, LOW);

  if (success) {
    Serial.println("\n[OK] WiFi Connected via Portal");
    WiFi.setSleep(false);
    saveCurrentWifiCredentials(notifyChange);
    if (restartOnSuccess) {
      delay(500);
      ESP.restart();
    }
    return true;
  }

  Serial.println("\n[ERROR] Config Portal Timeout!");
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  delay(200);
  return false;
}

String getDefaultMdnsName() {
  return "smarthome";
}

String getMacMdnsName() {
  // Read the MAC directly from hardware eFuse before WiFi even starts
  uint64_t chipId = ESP.getEfuseMac();
  char buf[13];
  snprintf(buf, sizeof(buf), "%02X%02X%02X%02X%02X%02X", (uint8_t)(chipId),
           (uint8_t)(chipId >> 8), (uint8_t)(chipId >> 16),
           (uint8_t)(chipId >> 24), (uint8_t)(chipId >> 32),
           (uint8_t)(chipId >> 40));
  String mac = String(buf);
  return "smarthome" + mac.substring(mac.length() - 4);
}

String getDefaultDeviceName() {
  uint64_t chipId = ESP.getEfuseMac();
  char buf[13];
  snprintf(buf, sizeof(buf), "%02X%02X%02X%02X%02X%02X", (uint8_t)(chipId),
           (uint8_t)(chipId >> 8), (uint8_t)(chipId >> 16),
           (uint8_t)(chipId >> 24), (uint8_t)(chipId >> 32),
           (uint8_t)(chipId >> 40));
  return String(buf);
}

String getLegacyReversedDefaultDeviceName() {
  uint64_t chipId = ESP.getEfuseMac();
  char buf[13];
  snprintf(buf, sizeof(buf), "%02X%02X%02X%02X%02X%02X",
           (uint8_t)(chipId >> 40), (uint8_t)(chipId >> 32),
           (uint8_t)(chipId >> 24), (uint8_t)(chipId >> 16),
           (uint8_t)(chipId >> 8), (uint8_t)(chipId));
  return String(buf);
}

void setDefaultAutomationPriorityOrder() {
  automationPriorityOrder[0] = AUTOMATION_TIMER;
  automationPriorityOrder[1] = AUTOMATION_SCHEDULE;
  automationPriorityOrder[2] = AUTOMATION_FUTURE_SCHEDULE;
  automationPriorityOrder[3] = AUTOMATION_TEMPERATURE;
  automationPriorityOrder[4] = AUTOMATION_HUMIDITY;
  automationPriorityOrder[5] = AUTOMATION_SUN;
}

bool validateAutomationPriorityOrder(const uint8_t *order) {
  bool seen[AUTOMATION_SOURCE_COUNT] = {false, false, false,
                                        false, false, false};
  for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
    uint8_t src = order[i];
    if (src >= AUTOMATION_SOURCE_COUNT || seen[src])
      return false;
    seen[src] = true;
  }
  return true;
}

int getAutomationPriorityRank(uint8_t source) {
  for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
    if (automationPriorityOrder[i] == source)
      return i;
  }
  return AUTOMATION_SOURCE_COUNT;
}

const char *automationSourceKey(uint8_t source) {
  switch (source) {
  case AUTOMATION_TIMER:
    return "timer";
  case AUTOMATION_SCHEDULE:
    return "schedule";
  case AUTOMATION_FUTURE_SCHEDULE:
    return "future";
  case AUTOMATION_TEMPERATURE:
    return "temperature";
  case AUTOMATION_HUMIDITY:
    return "humidity";
  case AUTOMATION_SUN:
    return "sun";
  default:
    return "timer";
  }
}

const char *automationSourceLabel(uint8_t source) {
  switch (source) {
  case AUTOMATION_TIMER:
    return "Timer";
  case AUTOMATION_SCHEDULE:
    return "Schedule";
  case AUTOMATION_FUTURE_SCHEDULE:
    return "Future Schedule";
  case AUTOMATION_TEMPERATURE:
    return "Temperature";
  case AUTOMATION_HUMIDITY:
    return "Humidity";
  case AUTOMATION_SUN:
    return "Sunrise & Sunset";
  default:
    return "Timer";
  }
}

int automationSourceFromKey(String key) {
  key.trim();
  key.toLowerCase();
  if (key == "timer")
    return AUTOMATION_TIMER;
  if (key == "schedule")
    return AUTOMATION_SCHEDULE;
  if (key == "future")
    return AUTOMATION_FUTURE_SCHEDULE;
  if (key == "temperature")
    return AUTOMATION_TEMPERATURE;
  if (key == "humidity")
    return AUTOMATION_HUMIDITY;
  if (key == "sun")
    return AUTOMATION_SUN;
  return -1;
}

uint32_t mixAutomationSig(uint32_t sig, uint32_t val) {
  if (sig == 0)
    sig = 2166136261UL;
  sig ^= val;
  sig *= 16777619UL;
  return sig == 0 ? 1UL : sig;
}

void resetSensorDebounceState(int sw, int source) {
  for (int i = 0; i < NUM_SWITCHES; i++) {
    if (sw >= 0 && i != sw)
      continue;
    if (source < 0 || source == AUTOMATION_TEMPERATURE) {
      sensorDebounce[i][0] = SensorDebounceState();
      if (lockSwState()) {
        autoSourceState[i][AUTOMATION_TEMPERATURE].verified = false;
        autoSourceState[i][AUTOMATION_TEMPERATURE].active = false;
        autoSourceState[i][AUTOMATION_TEMPERATURE].sig = 0;
        autoSourceState[i][AUTOMATION_TEMPERATURE].ruleIdx = -1;
        activeAutomationSig[i][AUTOMATION_TEMPERATURE] = 0;
        activeAutomationRuleIdx[i][AUTOMATION_TEMPERATURE] = -1;
        unlockSwState();
      }
    }
    if (source < 0 || source == AUTOMATION_HUMIDITY) {
      sensorDebounce[i][1] = SensorDebounceState();
      if (lockSwState()) {
        autoSourceState[i][AUTOMATION_HUMIDITY].verified = false;
        autoSourceState[i][AUTOMATION_HUMIDITY].active = false;
        autoSourceState[i][AUTOMATION_HUMIDITY].sig = 0;
        autoSourceState[i][AUTOMATION_HUMIDITY].ruleIdx = -1;
        activeAutomationSig[i][AUTOMATION_HUMIDITY] = 0;
        activeAutomationRuleIdx[i][AUTOMATION_HUMIDITY] = -1;
        unlockSwState();
      }
    }
  }
}

void clearAutomationOverride(int sw, int source = -1) {
  if (lockSwState()) {
    for (int i = 0; i < NUM_SWITCHES; i++) {
      if (sw >= 0 && i != sw)
        continue;
      for (int src = 0; src < AUTOMATION_SOURCE_COUNT; src++) {
        if (source >= 0 && src != source)
          continue;
        overrideAutomationSig[i][src] = 0;
        timerSuppressedSig[i][src] = 0;
      }
    }
    unlockSwState();
  }
}

void invalidateAutomationEvaluation(int sw, int source, bool clearOverride) {
  if (clearOverride) {
    clearAutomationOverride(sw, source);
  }
  if (source < 0 || source == AUTOMATION_TEMPERATURE || source == AUTOMATION_HUMIDITY) {
    resetSensorDebounceState(sw, source);
  }
  lastCheckedMinute = -1;
  lastSchedCheck = 0;
  lastSensorCheck = 0;
  automationEvalDirty = true;
}

void updateAutomationSourceState(int sw, uint8_t source, bool verified,
                                 bool active, bool targetState, uint32_t sig,
                                 int8_t ruleIdx = -1) {
  if (sw < 0 || sw >= NUM_SWITCHES || source >= AUTOMATION_SOURCE_COUNT)
    return;

  if (!verified || !active) {
    active = false;
    sig = 0;
    ruleIdx = -1;
  }

  if (lockSwState()) {
    AutomationSourceState &st = autoSourceState[sw][source];
    if (st.verified != verified || st.active != active ||
        st.targetState != targetState || st.sig != sig ||
        st.ruleIdx != ruleIdx) {
      automationStateChanged = true;
    }
    st.verified = verified;
    st.active = active;
    st.targetState = targetState;
    st.sig = sig;
    st.ruleIdx = ruleIdx;

    activeAutomationSig[sw][source] = sig;
    activeAutomationRuleIdx[sw][source] = ruleIdx;

    // Clear manual override or timer suppression as soon as rule ends or changes
    if (sig == 0 || overrideAutomationSig[sw][source] != sig) {
      overrideAutomationSig[sw][source] = 0;
    }
    if (sig == 0 || timerSuppressedSig[sw][source] != sig) {
      timerSuppressedSig[sw][source] = 0;
    }
    unlockSwState();
  }
}

void markManualAutomationOverride(int sw) {
  if (!forcefulToggling || sw < 0 || sw >= NUM_SWITCHES)
    return;
  if (lockSwState()) {
    for (int src = 0; src < AUTOMATION_SOURCE_COUNT; src++) {
      if (activeAutomationSig[sw][src] != 0) {
        overrideAutomationSig[sw][src] = activeAutomationSig[sw][src];
      }
    }
    unlockSwState();
  }
}

bool hasActiveAutomation(int sw) {
  if (sw < 0 || sw >= NUM_SWITCHES)
    return false;
  bool active = false;
  if (lockSwState()) {
    for (int src = 0; src < AUTOMATION_SOURCE_COUNT; src++) {
      if (activeAutomationSig[sw][src] != 0) {
        active = true;
        break;
      }
    }
    unlockSwState();
  }
  return active;
}

void refreshAutomationEnabledFlags(int targetSw) {
  Preferences pSched, pFuture, pSensor;
  pSched.begin("sched", true);
  pFuture.begin("fsched", true);
  pSensor.begin("sensor", true);

  auto arrayHasEnabled = [](const String &raw, bool sensorFormat) -> bool {
    if (raw.isEmpty())
      return false;
    JsonDocument doc;
    if (sensorFormat) {
      if (!parseSensorRulesArray(raw, doc))
        return true; // Fail-safe: treat corrupt stored data as potentially enabled
    } else {
      if (deserializeJson(doc, raw) || !doc.is<JsonArray>())
        return true; // Fail-safe: treat corrupt stored data as potentially enabled
    }
    for (JsonObject o : doc.as<JsonArray>()) {
      if (o["enabled"].as<bool>())
        return true;
    }
    return false;
  };

  for (int i = 0; i < NUM_SWITCHES; i++) {
    if (targetSw >= 0 && i != targetSw)
      continue;

    bool enSched = arrayHasEnabled(pSched.getString(("s" + String(i)).c_str(), "[]"), false);
    bool enFuture = arrayHasEnabled(pFuture.getString(("f" + String(i)).c_str(), "[]"), false);
    bool enTemp = arrayHasEnabled(pSensor.getString(("t" + String(i)).c_str(), ""), true);
    bool enHumid = arrayHasEnabled(pSensor.getString(("h" + String(i)).c_str(), ""), true);
    bool enSun = arrayHasEnabled(pSensor.getString(("x" + String(i)).c_str(), ""), true);

    if (lockSwState()) {
      autoSourceState[i][AUTOMATION_SCHEDULE].hasEnabledRules = enSched;
      autoSourceState[i][AUTOMATION_FUTURE_SCHEDULE].hasEnabledRules = enFuture;
      autoSourceState[i][AUTOMATION_TEMPERATURE].hasEnabledRules = enTemp;
      autoSourceState[i][AUTOMATION_HUMIDITY].hasEnabledRules = enHumid;
      autoSourceState[i][AUTOMATION_SUN].hasEnabledRules = enSun;

      // Immediately clear active state if a source no longer has any enabled rules
      if (!enSched) {
        autoSourceState[i][AUTOMATION_SCHEDULE].active = false;
        autoSourceState[i][AUTOMATION_SCHEDULE].sig = 0;
        autoSourceState[i][AUTOMATION_SCHEDULE].ruleIdx = -1;
        activeAutomationSig[i][AUTOMATION_SCHEDULE] = 0;
        activeAutomationRuleIdx[i][AUTOMATION_SCHEDULE] = -1;
      }
      if (!enFuture) {
        autoSourceState[i][AUTOMATION_FUTURE_SCHEDULE].active = false;
        autoSourceState[i][AUTOMATION_FUTURE_SCHEDULE].sig = 0;
        autoSourceState[i][AUTOMATION_FUTURE_SCHEDULE].ruleIdx = -1;
        activeAutomationSig[i][AUTOMATION_FUTURE_SCHEDULE] = 0;
        activeAutomationRuleIdx[i][AUTOMATION_FUTURE_SCHEDULE] = -1;
      }
      if (!enTemp) {
        autoSourceState[i][AUTOMATION_TEMPERATURE].active = false;
        autoSourceState[i][AUTOMATION_TEMPERATURE].sig = 0;
        autoSourceState[i][AUTOMATION_TEMPERATURE].ruleIdx = -1;
        activeAutomationSig[i][AUTOMATION_TEMPERATURE] = 0;
        activeAutomationRuleIdx[i][AUTOMATION_TEMPERATURE] = -1;
      }
      if (!enHumid) {
        autoSourceState[i][AUTOMATION_HUMIDITY].active = false;
        autoSourceState[i][AUTOMATION_HUMIDITY].sig = 0;
        autoSourceState[i][AUTOMATION_HUMIDITY].ruleIdx = -1;
        activeAutomationSig[i][AUTOMATION_HUMIDITY] = 0;
        activeAutomationRuleIdx[i][AUTOMATION_HUMIDITY] = -1;
      }
      if (!enSun) {
        autoSourceState[i][AUTOMATION_SUN].active = false;
        autoSourceState[i][AUTOMATION_SUN].sig = 0;
        autoSourceState[i][AUTOMATION_SUN].ruleIdx = -1;
        activeAutomationSig[i][AUTOMATION_SUN] = 0;
        activeAutomationRuleIdx[i][AUTOMATION_SUN] = -1;
      }
      unlockSwState();
    }
  }

  pSched.end();
  pFuture.end();
  pSensor.end();
}

void resolveAndApplyAutomations() {
  uint8_t prioOrder[AUTOMATION_SOURCE_COUNT];
  bool forceTog = false;
  AutomationSourceState snap[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT];
  uint32_t snapOverride[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT];
  uint32_t snapTimerSup[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT];
  AutomationTimerEvent snapTimer[NUM_SWITCHES];
  AutomationEndEvent snapEnd[NUM_SWITCHES][2];

  // Atomic snapshot of all 6 sources + pending one-shot events
  if (lockSwState()) {
    memcpy(prioOrder, automationPriorityOrder, sizeof(prioOrder));
    forceTog = forcefulToggling;
    memcpy(snap, autoSourceState, sizeof(snap));
    memcpy(snapOverride, overrideAutomationSig, sizeof(snapOverride));
    memcpy(snapTimerSup, timerSuppressedSig, sizeof(snapTimerSup));
    memcpy(snapTimer, pendingTimerEvents, sizeof(snapTimer));
    memcpy(snapEnd, pendingEndEvents, sizeof(snapEnd));
    for (int sw = 0; sw < NUM_SWITCHES; sw++) {
      pendingTimerEvents[sw].pending = false;
      pendingEndEvents[sw][0].pending = false;
      pendingEndEvents[sw][1].pending = false;
    }
    unlockSwState();
  } else {
    return;
  }

  unsigned long now = millis();
  auto rankOf = [&prioOrder](uint8_t src) -> int {
    for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
      if (prioOrder[i] == src)
        return i;
    }
    return AUTOMATION_SOURCE_COUNT;
  };

  for (int sw = 0; sw < NUM_SWITCHES; sw++) {
    bool hasDecision = false;
    bool desiredState = false;
    uint8_t winningSource = AUTOMATION_SOURCE_COUNT;
    int winningRank = AUTOMATION_SOURCE_COUNT;
    bool blockedByUnverified = false;
    bool ownedByOverriddenOrSuppressed = false;
    uint8_t unverifiedSource = AUTOMATION_SOURCE_COUNT;

    // Walk strictly in configured priority order
    for (int p = 0; p < AUTOMATION_SOURCE_COUNT; p++) {
      uint8_t src = prioOrder[p];

      if (src == AUTOMATION_TIMER) {
        if (snapTimer[sw].pending) {
          hasDecision = true;
          desiredState = snapTimer[sw].targetState;
          winningSource = AUTOMATION_TIMER;
          winningRank = p;

          // Suppress currently active opposing lower-priority rules so they do not
          // snap the relay back 2.5s later
          if (lockSwState()) {
            for (int lp = p + 1; lp < AUTOMATION_SOURCE_COUNT; lp++) {
              uint8_t lSrc = prioOrder[lp];
              if (lSrc == AUTOMATION_TIMER)
                continue;
              if (autoSourceState[sw][lSrc].active &&
                  autoSourceState[sw][lSrc].sig != 0 &&
                  autoSourceState[sw][lSrc].targetState != desiredState) {
                timerSuppressedSig[sw][lSrc] = autoSourceState[sw][lSrc].sig;
              }
            }
            unlockSwState();
          }
          break;
        }
        continue;
      }

      const AutomationSourceState &st = snap[sw][src];

      // CRITICAL VERIFICATION GATE:
      // If a higher-priority source has enabled rules but is NOT verified
      // (e.g. awaiting NTP sync, sun calc, or valid sensor confirmation),
      // DO NOT allow any lower-priority automation to toggle this switch.
      if (st.hasEnabledRules && !st.verified) {
        blockedByUnverified = true;
        unverifiedSource = src;
        break;
      }

      if (st.active && st.sig != 0) {
        bool manuallyOverridden = (forceTog && snapOverride[sw][src] == st.sig);
        bool timerSuppressed = (snapTimerSup[sw][src] == st.sig);
        if (manuallyOverridden || timerSuppressed) {
          // Higher-priority rule still owns this switch; do not fall through to lower rules
          ownedByOverriddenOrSuppressed = true;
          break;
        }
        hasDecision = true;
        desiredState = st.targetState;
        winningSource = src;
        winningRank = p;
        break;
      }
    }

    if (blockedByUnverified) {
      if (now - lastVerifyWarnMs[sw] >= VERIFY_WARN_INTERVAL_MS) {
        lastVerifyWarnMs[sw] = now;
        Serial.printf("[AUTO-VERIFY] SW%d holding: higher-priority %s not yet verified\n",
                      sw + 1, automationSourceLabel(unverifiedSource));
      }
      continue;
    }

    // Only apply a Schedule/Future window-end revert if NO active automation took over
    int endEventSlotUsed = -1;
    if (!hasDecision && !ownedByOverriddenOrSuppressed) {
      int bestEndRank = AUTOMATION_SOURCE_COUNT;
      int bestEndSlot = -1;
      for (int slot = 0; slot < 2; slot++) {
        if (!snapEnd[sw][slot].pending)
          continue;
        int r = rankOf(snapEnd[sw][slot].source);
        if (r < bestEndRank) {
          bestEndRank = r;
          bestEndSlot = slot;
        }
      }
      if (bestEndSlot >= 0) {
        hasDecision = true;
        desiredState = snapEnd[sw][bestEndSlot].targetState;
        winningSource = snapEnd[sw][bestEndSlot].source;
        winningRank = bestEndRank;
        endEventSlotUsed = bestEndSlot;
      }
    }

    if (!hasDecision)
      continue;

    bool currentState = readSwState(sw);
    if (currentState == desiredState)
      continue; // Already in verified target state -> zero relay wear

    // Anti-chatter guard: defer rapid relay reversal unless strictly higher priority
    if (lastAutoToggleMs[sw] != 0 && (now - lastAutoToggleMs[sw]) < AUTO_ANTI_CHATTER_MS) {
      int prevRank = rankOf(lastAutoToggleSource[sw]);
      if (winningRank >= prevRank) {
        unsigned long retryTime = lastAutoToggleMs[sw] + AUTO_ANTI_CHATTER_MS;
        if (retryTime == 0)
          retryTime = 1;
        if (antiChatterRetryAt == 0 || (int32_t)(retryTime - antiChatterRetryAt) < 0) {
          antiChatterRetryAt = retryTime;
        }
        // Preserve one-shot end event so it still fires after cooldown
        if (endEventSlotUsed >= 0 && lockSwState()) {
          pendingEndEvents[sw][endEventSlotUsed] = snapEnd[sw][endEventSlotUsed];
          unlockSwState();
        }
        if (winningSource == AUTOMATION_TIMER && lockSwState()) {
          pendingTimerEvents[sw] = snapTimer[sw];
          unlockSwState();
        }
        Serial.printf("[AUTO-GUARD] SW%d rapid toggle deferred (%s -> %s, retry in %lums)\n",
                      sw + 1, automationSourceLabel(winningSource),
                      desiredState ? "ON" : "OFF",
                      AUTO_ANTI_CHATTER_MS - (now - lastAutoToggleMs[sw]));
        continue;
      }
    }

    setRelayState(sw, desiredState, "automation");
    lastAutoToggleMs[sw] = now;
    lastAutoToggleSource[sw] = winningSource;
    Serial.printf("[AUTO] SW%d -> %s (verified winner: %s)\n",
                  sw + 1, desiredState ? "ON" : "OFF",
                  automationSourceLabel(winningSource));
  }
}

String generateRandomHexToken(size_t length) {
  const char hexChars[] = "0123456789abcdef";
  String token = "";
  token.reserve(length);
  for (size_t i = 0; i < length; i++) {
    token += hexChars[esp_random() & 0x0F];
  }
  return token;
}

String generateNewApiKey() {
  return "sh_" + generateRandomHexToken(29); // 32 characters total
}

String getMaskedApiKey(const String &key) {
  if (key.length() <= 7)
    return "********";
  return key.substring(0, 3) + "*************************" + key.substring(key.length() - 4);
}

void deriveBackupAesKey(uint8_t outKey[32]) {
  uint64_t chipId = ESP.getEfuseMac();
  char material[64];
  snprintf(material, sizeof(material), "SH_BK_V1_%012llX_iotBrainStorm",
           (unsigned long long)chipId);

  mbedtls_md_context_t ctx;
  mbedtls_md_init(&ctx);
  mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 0);
  mbedtls_md_starts(&ctx);
  mbedtls_md_update(&ctx, reinterpret_cast<const unsigned char *>(material),
                    strlen(material));
  mbedtls_md_finish(&ctx, outKey);
  mbedtls_md_free(&ctx);
}

String bytesToHex(const uint8_t *buf, size_t len) {
  static const char hex[] = "0123456789abcdef";
  String out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; i++) {
    out += hex[(buf[i] >> 4) & 0x0F];
    out += hex[buf[i] & 0x0F];
  }
  return out;
}

bool hexToBytes(const String &hexStr, uint8_t *out, size_t expectedLen) {
  if (hexStr.length() != expectedLen * 2)
    return false;
  auto hexVal = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
      return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < expectedLen; i++) {
    int hi = hexVal(hexStr[i * 2]);
    int lo = hexVal(hexStr[i * 2 + 1]);
    if (hi < 0 || lo < 0)
      return false;
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return true;
}

String encryptBackupSecret(const String &plain) {
  size_t len = plain.length();
  if (len == 0 || len > 128)
    return "";

  uint8_t key[32];
  uint8_t iv[12];
  uint8_t tag[16];
  uint8_t cipherBuf[128];

  deriveBackupAesKey(key);
  for (size_t i = 0; i < sizeof(iv); i++) {
    iv[i] = (uint8_t)(esp_random() & 0xFF);
  }

  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
  if (rc == 0) {
    rc = mbedtls_gcm_crypt_and_tag(
        &gcm, MBEDTLS_GCM_ENCRYPT, len, iv, sizeof(iv), nullptr, 0,
        reinterpret_cast<const unsigned char *>(plain.c_str()), cipherBuf,
        sizeof(tag), tag);
  }
  mbedtls_gcm_free(&gcm);
  memset(key, 0, sizeof(key));

  if (rc != 0)
    return "";

  return "enc1:" + bytesToHex(iv, sizeof(iv)) + ":" +
         bytesToHex(cipherBuf, len) + ":" + bytesToHex(tag, sizeof(tag));
}

bool decryptBackupSecret(const String &enc, String &plainOut) {
  if (!enc.startsWith("enc1:"))
    return false;

  int p1 = enc.indexOf(':', 5);
  int p2 = (p1 > 0) ? enc.indexOf(':', p1 + 1) : -1;
  if (p1 < 0 || p2 < 0)
    return false;

  String ivHex = enc.substring(5, p1);
  String cipherHex = enc.substring(p1 + 1, p2);
  String tagHex = enc.substring(p2 + 1);

  if (cipherHex.length() == 0 || (cipherHex.length() % 2) != 0)
    return false;
  size_t cipherLen = cipherHex.length() / 2;
  if (cipherLen > 128)
    return false;

  uint8_t key[32];
  uint8_t iv[12];
  uint8_t tag[16];
  uint8_t cipherBuf[128];
  uint8_t plainBuf[129];

  if (!hexToBytes(ivHex, iv, sizeof(iv)) ||
      !hexToBytes(cipherHex, cipherBuf, cipherLen) ||
      !hexToBytes(tagHex, tag, sizeof(tag))) {
    return false;
  }

  deriveBackupAesKey(key);
  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
  if (rc == 0) {
    rc = mbedtls_gcm_auth_decrypt(&gcm, cipherLen, iv, sizeof(iv), nullptr, 0,
                                  tag, sizeof(tag), cipherBuf, plainBuf);
  }
  mbedtls_gcm_free(&gcm);
  memset(key, 0, sizeof(key));

  if (rc != 0) {
    memset(plainBuf, 0, sizeof(plainBuf));
    return false;
  }

  plainBuf[cipherLen] = '\0';
  plainOut = String(reinterpret_cast<const char *>(plainBuf));
  memset(plainBuf, 0, sizeof(plainBuf));
  return true;
}

void loadAdminSettings() {
  String storedDeviceName;
  String storedPrimaryAdminId;
  String storedPrimaryAdminPass;
  String loadedRestartScheduleLastRunKey;
  bool loadedRestartScheduleEnabled = false;
  int loadedRestartScheduleMinute = -1;
  uint8_t loadedRestartScheduleDayMask = 0;
  uint8_t loadedPriority[AUTOMATION_SOURCE_COUNT];
  prefs.begin("admin", true);
  ntpSrv = prefs.getString("ntp", DEFAULT_NTP_SERVER);
  tzStr = prefs.getString("tz", DEFAULT_TIME_ZONE);
  geoLat = prefs.getFloat("lat", DEFAULT_LATITUDE);
  geoLon = prefs.getFloat("lon", DEFAULT_LONGITUDE);
  storedDeviceName = prefs.getString("devname", "");
  mdnsEnabled = prefs.getBool("mdnsEn", true);
  String storedMdns = prefs.getString("mdns", "");
  storedPrimaryAdminId = prefs.getString("puid", String(PRIMARY_ADMIN_ID));
  storedPrimaryAdminPass = prefs.getString("ppass", String(PRIMARY_ADMIN_PASS));
  loadedRestartScheduleLastRunKey = prefs.getString("rsLast", "");
  loadedRestartScheduleEnabled = prefs.getBool("rsEn", false);
  loadedRestartScheduleMinute = prefs.getInt("rsMin", -1);
  loadedRestartScheduleDayMask = (uint8_t)prefs.getUInt("rsMask", 0);
  showTemp = prefs.getBool("shwT", false);
  showHumid = prefs.getBool("shwH", false);
  tempPrecision = prefs.getInt("prcT", 0);
  humidPrecision = prefs.getInt("prcH", 0);
  for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
    loadedPriority[i] = (uint8_t)prefs.getInt(("pr" + String(i)).c_str(), i);
  }
  forcefulToggling = prefs.getBool("forceTog", false);
  loginEnabled = prefs.getBool("valLogEn", true);
  loginMode = prefs.getString("valLogMd", "sessional");
  loginMode.trim();
  loginMode.toLowerCase();
  if (loginMode != "everytime")
    loginMode = "sessional";
  verifyEnabled = prefs.getBool("valVerEn", true);
  maxLoginAttempts = prefs.getInt("valMaxAtt", 3);
  if (maxLoginAttempts < 1 || maxLoginAttempts > 5)
    maxLoginAttempts = 3;
  lockoutMode = prefs.getString("valLockMd", "restart_or_1h");
  if (lockoutMode != "restart_only")
    lockoutMode = "restart_or_1h";
  timeFormat = prefs.getString("tFmt", "24h");
  if (timeFormat != "12h" && timeFormat != "24h")
    timeFormat = "24h";
  lastSyncTimeStr = prefs.getString("lastSync", "");
  apiKeyEnabled = prefs.getBool("apiEn", false);
  configuredApiKey = prefs.getString("apiKey", "");
  webSessionToken = prefs.getString("sesTok", "");
  prefs.end();

  bool missingSecurityTokens = false;
  if (configuredApiKey.length() < 16) {
    configuredApiKey = generateNewApiKey();
    missingSecurityTokens = true;
  }
  if (webSessionToken.length() < 16) {
    webSessionToken = generateRandomHexToken(32);
    missingSecurityTokens = true;
  }

  storedDeviceName.trim();
  String defaultDeviceName = getDefaultDeviceName();
  String legacyReversedDefaultDeviceName = getLegacyReversedDefaultDeviceName();
  bool migrateLegacyReversedDeviceName = false;
  storedMdns.trim();
  if (storedMdns.isEmpty()) {
    prefs.putBool("mdnsEn", mdnsEnabled);
    prefs.putString("mdns", mdnsName);
  } else {
    mdnsName = storedMdns;
  }
  if (storedDeviceName.isEmpty()) {
    deviceName = defaultDeviceName;
  } else {
    if (storedDeviceName == legacyReversedDefaultDeviceName &&
        legacyReversedDefaultDeviceName != defaultDeviceName) {
      deviceName = defaultDeviceName;
      migrateLegacyReversedDeviceName = true;
    } else {
      deviceName = storedDeviceName;
    }
  }

  storedPrimaryAdminId = normalizeUserId(storedPrimaryAdminId);
  storedPrimaryAdminPass = normalizeUserPass(storedPrimaryAdminPass);
  bool missingPrimaryAdminProfile = false;
  if (storedPrimaryAdminId.isEmpty()) {
    storedPrimaryAdminId = normalizeUserId(String(PRIMARY_ADMIN_ID));
    missingPrimaryAdminProfile = true;
  }
  if (storedPrimaryAdminPass.isEmpty()) {
    storedPrimaryAdminPass = normalizeUserPass(String(PRIMARY_ADMIN_PASS));
    missingPrimaryAdminProfile = true;
  }
  configuredPrimaryAdminId = storedPrimaryAdminId;
  configuredPrimaryAdminPass = storedPrimaryAdminPass;

  bool orderValid = validateAutomationPriorityOrder(loadedPriority);
  if (orderValid) {
    for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
      automationPriorityOrder[i] = loadedPriority[i];
    }
  } else {
    setDefaultAutomationPriorityOrder();
  }

  if (storedDeviceName.isEmpty() || migrateLegacyReversedDeviceName ||
      !orderValid || missingPrimaryAdminProfile || missingSecurityTokens) {
    prefs.begin("admin", false);
    if (storedDeviceName.isEmpty() || migrateLegacyReversedDeviceName) {
      prefs.putString("devname", deviceName);
    }
    if (storedMdns.isEmpty()) {
      prefs.putString("mdns", mdnsName);
    }
    if (!orderValid) {
      for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
        prefs.putInt(("pr" + String(i)).c_str(), automationPriorityOrder[i]);
      }
    }
    if (missingPrimaryAdminProfile) {
      prefs.putString("puid", configuredPrimaryAdminId);
      prefs.putString("ppass", configuredPrimaryAdminPass);
    }
    if (missingSecurityTokens) {
      prefs.putBool("apiEn", apiKeyEnabled);
      prefs.putString("apiKey", configuredApiKey);
      prefs.putString("sesTok", webSessionToken);
    }
    prefs.end();
  }

  if (loadedRestartScheduleEnabled && loadedRestartScheduleMinute >= 0 &&
      loadedRestartScheduleMinute <= 1439 &&
      loadedRestartScheduleDayMask != 0) {
    restartScheduleEnabled = true;
    restartScheduleMinute = loadedRestartScheduleMinute;
    restartScheduleDayMask = loadedRestartScheduleDayMask;
  } else {
    restartScheduleEnabled = false;
    restartScheduleMinute = -1;
    restartScheduleDayMask = 0;
  }
  loadedRestartScheduleLastRunKey.trim();
  restartScheduleLastRunKey = loadedRestartScheduleLastRunKey;
  lastRestartScheduleStamp = -1;

  locOk = (geoLat >= -90.0f && geoLat <= 90.0f && geoLon >= -180.0f && geoLon <= 180.0f);
  parseTZ();
}

String normalizeUserRole(String role) {
  role.trim();
  role.toLowerCase();
  if (role == "admin")
    return "admin";
  return "user";
}

String normalizeUserId(String id) {
  id.trim();
  id.toLowerCase();
  return id;
}

String normalizeUserPass(String pass) {
  pass.trim();
  return pass;
}

void persistConfiguredPrimaryAdmin(const String &adminId, const String &adminPass) {
  String normalizedId = normalizeUserId(adminId);
  String normalizedPass = normalizeUserPass(adminPass);

  if (normalizedId.isEmpty())
    normalizedId = normalizeUserId(String(PRIMARY_ADMIN_ID));
  if (normalizedPass.isEmpty())
    normalizedPass = normalizeUserPass(String(PRIMARY_ADMIN_PASS));

  configuredPrimaryAdminId = normalizedId;
  configuredPrimaryAdminPass = normalizedPass;

  prefs.begin("admin", false);
  prefs.putString("puid", configuredPrimaryAdminId);
  prefs.putString("ppass", configuredPrimaryAdminPass);
  prefs.end();
}

void replaceUsersWithSingleAdmin(const String &adminId, const String &adminPass) {
  String targetAdminId = normalizeUserId(adminId);
  String targetAdminPass = normalizeUserPass(adminPass);

  prefs.begin("users", false);
  int count = prefs.getInt("cnt", 0);

  int preferredIndex = -1;
  int firstAdminIndex = -1;
  for (int i = 0; i < count; i++) {
    String js = prefs.getString(("u" + String(i)).c_str(), "");
    if (js.isEmpty())
      continue;

    JsonDocument d;
    if (deserializeJson(d, js))
      continue;

    String id = normalizeUserId(d["id"].as<String>());
    String role = normalizeUserRole(d["role"].as<String>());

    if (preferredIndex < 0 && id == targetAdminId)
      preferredIndex = i;
    if (firstAdminIndex < 0 && role == "admin")
      firstAdminIndex = i;
  }

  int targetAdminIndex = preferredIndex >= 0 ? preferredIndex : firstAdminIndex;
  if (targetAdminIndex < 0) {
    JsonDocument d;
    d["id"] = targetAdminId;
    d["pass"] = targetAdminPass;
    d["role"] = "admin";
    String serialized;
    serializeJson(d, serialized);
    prefs.putString(("u" + String(count)).c_str(), serialized);
    prefs.putInt("cnt", count + 1);
    prefs.end();
    return;
  }

  for (int i = 0; i < count; i++) {
    String js = prefs.getString(("u" + String(i)).c_str(), "");
    if (js.isEmpty())
      continue;

    JsonDocument d;
    if (deserializeJson(d, js))
      continue;

    bool changed = false;
    String role = normalizeUserRole(d["role"].as<String>());

    if (i == targetAdminIndex) {
      d["id"] = targetAdminId;
      d["pass"] = targetAdminPass;
      d["role"] = "admin";
      changed = true;
    } else if (role == "admin") {
      d["role"] = "user";
      changed = true;
    }

    if (changed) {
      String updated;
      serializeJson(d, updated);
      prefs.putString(("u" + String(i)).c_str(), updated);
    }
  }

  prefs.end();
}

void resetAdminToFactoryDefault() {
  persistConfiguredPrimaryAdmin(String(PRIMARY_ADMIN_ID), String(PRIMARY_ADMIN_PASS));
  replaceUsersWithSingleAdmin(configuredPrimaryAdminId, configuredPrimaryAdminPass);
  notifyStorage();
}

void resetSwitchNamesToDefault() {
  prefs.begin("sw", false);
  for (int i = 0; i < NUM_SWITCHES; i++) {
    swName[i] = DEFAULT_SWITCH_NAMES[i];
    prefs.putString(("n" + String(i)).c_str(), swName[i]);
  }
  prefs.end();
}

void resetSwitchIconsToDefault() {
  prefs.begin("sw", false);
  for (int i = 0; i < NUM_SWITCHES; i++) {
    swIcon[i] = DEFAULT_SWITCH_ICONS[i];
    prefs.putString(("i" + String(i)).c_str(), swIcon[i]);
  }
  prefs.end();
}

void clearRecurringSchedulesStorage() {
  prefs.begin("sched", false);
  prefs.clear();
  prefs.end();
  if (lockSwState()) {
    for (int i = 0; i < NUM_SWITCHES; i++) {
      swTimers[i].active = false;
      swTimers[i].paused = false;
      swTimers[i].endMs = 0;
      swTimers[i].remainingMs = 0;
      pendingTimerEvents[i].pending = false;
    }
    unlockSwState();
  }
  refreshAutomationEnabledFlags(-1);
  invalidateAutomationEvaluation(-1, -1, true);
}

void clearFutureSchedulesStorage() {
  prefs.begin("fsched", false);
  prefs.clear();
  prefs.end();
  refreshAutomationEnabledFlags(-1);
  invalidateAutomationEvaluation(-1, -1, true);
}

void clearSensorControlStorage() {
  prefs.begin("sensor", false);
  prefs.clear();
  prefs.end();
  refreshAutomationEnabledFlags(-1);
  invalidateAutomationEvaluation(-1, -1, true);
}

void clearRestartScheduleOnly(bool notifyChange = false) {
  restartScheduleEnabled = false;
  restartScheduleMinute = -1;
  restartScheduleDayMask = 0;
  lastRestartScheduleStamp = -1;
  restartScheduleLastRunKey = "";

  prefs.begin("admin", false);
  prefs.remove("rsEn");
  prefs.remove("rsMin");
  prefs.remove("rsMask");
  prefs.remove("rsLast");
  prefs.end();

  if (notifyChange)
    notifyStorage();
}

void clearStaticIpConfiguration() {
  dhcpOn = true;
  sIp = "";
  sMask = "255.255.255.0";
  sGw = "";
  sDns = "8.8.8.8";

  prefs.begin("wfcfg", false);
  prefs.putBool("dhcp", true);
  prefs.remove("sip");
  prefs.remove("mask");
  prefs.remove("gw");
  prefs.remove("dns");
  prefs.end();
}

void resetSchedulePriorityToDefault() {
  setDefaultAutomationPriorityOrder();
  forcefulToggling = false;
  clearAutomationOverride(-1, -1);
  prefs.begin("admin", false);
  for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
    prefs.putInt(("pr" + String(i)).c_str(), automationPriorityOrder[i]);
  }
  prefs.putBool("forceTog", false);
  prefs.end();
  refreshAutomationEnabledFlags(-1);
  invalidateAutomationEvaluation(-1, -1, true);
}

void resetLocationToDefault() {
  geoLat = DEFAULT_LATITUDE;
  geoLon = DEFAULT_LONGITUDE;
  locOk = true;
  lastCalcDay = -1;

  prefs.begin("admin", false);
  prefs.putFloat("lat", geoLat);
  prefs.putFloat("lon", geoLon);
  prefs.end();

  calcSunriseSunset();
}

void resetTempHumDisplayToDefault() {
  showTemp = false;
  showHumid = false;
  tempPrecision = 0;
  humidPrecision = 0;

  prefs.begin("admin", false);
  prefs.remove("shwT");
  prefs.remove("shwH");
  prefs.remove("prcT");
  prefs.remove("prcH");
  prefs.end();
}

void resetValidationToDefault() {
  loginEnabled = true;
  loginMode = "sessional";
  verifyEnabled = true;
  maxLoginAttempts = 3;
  lockoutMode = "restart_or_1h";
  failedAttempts = 0;
  isLockedOut = false;
  lockoutStartMs = 0;

  prefs.begin("admin", false);
  prefs.putBool("valLogEn", true);
  prefs.putString("valLogMd", "sessional");
  prefs.putBool("valVerEn", true);
  prefs.putInt("valMaxAtt", 3);
  prefs.putString("valLockMd", "restart_or_1h");
  prefs.end();
}

void resetApiKeyToDefault() {
  apiKeyEnabled = false;
  configuredApiKey = generateNewApiKey();
  webSessionToken = generateRandomHexToken(32);

  prefs.begin("admin", false);
  prefs.putBool("apiEn", false);
  prefs.putString("apiKey", configuredApiKey);
  prefs.putString("sesTok", webSessionToken);
  prefs.end();
}

void resetRelayStatesToDefault() {
  prefs.begin("sw", false);
  for (int i = 0; i < NUM_SWITCHES; i++) {
    relayMode[i] = RELAY_MODE_OFF;
    swActionMode[i] = SW_ACTION_TOGGLE;
    writeSwState(i, false);
    digitalWrite(outPin[i], LOW);
    prefs.putString(("r" + String(i)).c_str(), "off");
    prefs.putString(("m" + String(i)).c_str(), "toggle");
    prefs.remove(("l" + String(i)).c_str());
  }
  prefs.end();
}

void resetDeviceNameToDefault() {
  deviceName = getDefaultDeviceName();
  prefs.begin("admin", false);
  prefs.putString("devname", deviceName);
  prefs.end();
  WiFi.setHostname(deviceName.c_str());
}

void resetMdnsNameToDefault() {
  mdnsEnabled = true;
  mdnsName = getDefaultMdnsName();
  prefs.begin("admin", false);
  prefs.putBool("mdnsEn", mdnsEnabled);
  prefs.putString("mdns", mdnsName);
  prefs.end();

  MDNS.end();
  if (mdnsEnabled && WiFi.status() == WL_CONNECTED) {
    if (MDNS.begin(mdnsName.c_str())) {
      MDNS.addService("http", "tcp", 80);
    }
  }
}

void resetNtpServerToDefault() {
  ntpSrv = DEFAULT_NTP_SERVER;
  prefs.begin("admin", false);
  prefs.putString("ntp", ntpSrv);
  prefs.end();
}

void resetTimezoneToDefault() {
  tzStr = DEFAULT_TIME_ZONE;
  timeFormat = "24h";
  parseTZ();
  prefs.begin("admin", false);
  prefs.putString("tz", tzStr);
  prefs.putString("tFmt", timeFormat);
  prefs.end();
}

void clearWifiCredentialsOnly() {
  Preferences localPrefs;
  localPrefs.begin("wfcfg", false);
  localPrefs.remove("ssid");
  localPrefs.remove("pass");
  localPrefs.end();
}

void resetUsersToSingleDefaultAdmin() {
  prefs.begin("users", false);
  prefs.clear();
  prefs.end();

  persistConfiguredPrimaryAdmin(String(PRIMARY_ADMIN_ID), String(PRIMARY_ADMIN_PASS));
  replaceUsersWithSingleAdmin(configuredPrimaryAdminId, configuredPrimaryAdminPass);
}

bool requireBootHoldResetGesture(AsyncWebServerRequest *req) {
  if (consumeBootButtonHoldForReset()) {
    return true;
  }
  req->send(400, "application/json", "{\"ok\":false,\"bootRequired\":true,\"error\":\"Press and hold BOOT for 5 seconds, then retry reset.\"}");
  return false;
}

void addResetStep(JsonArray steps, const char *key, const char *label, uint16_t durationMs = 420) {
  uint16_t normalizedDuration = durationMs;
  if (normalizedDuration < 180) {
    normalizedDuration = (uint16_t)RESET_CHECKPOINT_GAP_MS;
  }
  JsonObject item = steps.createNestedObject();
  item["key"] = key;
  item["label"] = label;
  item["ok"] = true;
  item["ms"] = normalizedDuration;
}

void updateBootButtonHoldState() {
  unsigned long now = millis();

  if (digitalRead(BOOT_BUTTON) == LOW) {
    if (bootButtonPressedAt == 0) {
      bootButtonPressedAt = now;
    }
    if (!bootHoldSatisfied && (now - bootButtonPressedAt >= BOOT_HOLD_RESET_MS)) {
      bootHoldSatisfied = true;
      bootHoldSatisfiedAt = now;
      Serial.println("[BOOT] Hold detected for admin reset");
    }
    return;
  }

  bootButtonPressedAt = 0;
  if (bootHoldSatisfied && (now - bootHoldSatisfiedAt > BOOT_HOLD_READY_WINDOW_MS)) {
    bootHoldSatisfied = false;
    bootHoldSatisfiedAt = 0;
  }
}

bool consumeBootButtonHoldForReset() {
  unsigned long now = millis();
  if (!bootHoldSatisfied)
    return false;

  if (now - bootHoldSatisfiedAt > BOOT_HOLD_READY_WINDOW_MS) {
    bootHoldSatisfied = false;
    bootHoldSatisfiedAt = 0;
    arbState = ARB_IDLE;
    return false;
  }

  bootHoldSatisfied = false;
  bootHoldSatisfiedAt = 0;
  bootButtonPressedAt = now;
  arbState = ARB_IDLE;
  return true;
}

// USER MANAGEMENT HELPERS
void initDefaultUser() {
  prefs.begin("users", false);
  int count = prefs.getInt("cnt", 0);
  if (count <= 0) {
    JsonDocument d;
    d["id"] = configuredPrimaryAdminId;
    d["pass"] = configuredPrimaryAdminPass;
    d["role"] = "admin";
    String j;
    serializeJson(d, j);
    prefs.putString("u0", j);
    prefs.putInt("cnt", 1);
    prefs.end();
    return;
  }

  bool hasEspAdmin = false;
  int espIndex = -1;
  int legacyDefaultIndex = -1;
  int totalAdminCount = 0;
  for (int i = 0; i < count; i++) {
    String js = prefs.getString(("u" + String(i)).c_str(), "");
    if (js.isEmpty())
      continue;

    JsonDocument d;
    if (deserializeJson(d, js))
      continue;

    String id = normalizeUserId(d["id"].as<String>());
    String pass = normalizeUserPass(d["pass"].as<String>());
    String role = normalizeUserRole(d["role"].as<String>());

    if (role == "admin")
      totalAdminCount++;

    if (id == normalizeUserId(configuredPrimaryAdminId)) {
      if (espIndex < 0)
        espIndex = i;
      if (role == "admin") {
        hasEspAdmin = true;
      }
    }

    if (legacyDefaultIndex < 0 && id == "mrinal" && pass == "1234" && role == "admin") {
      legacyDefaultIndex = i;
    }
  }

  if (!hasEspAdmin) {
    JsonDocument d;
    d["id"] = configuredPrimaryAdminId;
    d["pass"] = configuredPrimaryAdminPass;
    d["role"] = "admin";
    String migrated;
    serializeJson(d, migrated);

    if (legacyDefaultIndex >= 0) {
      prefs.putString(("u" + String(legacyDefaultIndex)).c_str(), migrated);
    } else if (espIndex >= 0) {
      prefs.putString(("u" + String(espIndex)).c_str(), migrated);
    } else if (totalAdminCount == 0) {
      prefs.putString(("u" + String(count)).c_str(), migrated);
      prefs.putInt("cnt", count + 1);
    }
  }

  int keepAdminIndex = -1;
  for (int i = 0; i < count; i++) {
    String js = prefs.getString(("u" + String(i)).c_str(), "");
    if (js.isEmpty())
      continue;

    JsonDocument d;
    if (deserializeJson(d, js))
      continue;

    if (normalizeUserRole(d["role"].as<String>()) != "admin")
      continue;

    if (keepAdminIndex < 0) {
      keepAdminIndex = i;
      continue;
    }

    d["role"] = "user";
    String updated;
    serializeJson(d, updated);
    prefs.putString(("u" + String(i)).c_str(), updated);
  }

  prefs.end();
}

bool verifyAdmin(const String &u, const String &p) {
  String targetUser = normalizeUserId(u);
  String targetPass = normalizeUserPass(p);
  Preferences localPrefs;
  localPrefs.begin("users", true);
  int n = localPrefs.getInt("cnt", 0);
  for (int i = 0; i < n; i++) {
    String js = localPrefs.getString(("u" + String(i)).c_str(), "");
    if (js.isEmpty())
      continue;
    JsonDocument d;
    if (deserializeJson(d, js))
      continue;
    String storedPass = normalizeUserPass(d["pass"].as<String>());
    if (normalizeUserId(d["id"].as<String>()) == targetUser &&
        storedPass == targetPass &&
        normalizeUserRole(d["role"].as<String>()) == "admin") {
      localPrefs.end();
      return true;
    }
  }
  localPrefs.end();
  return false;
}

bool verifyAnyUser(const String &u, const String &p) {
  String role;
  return verifyLogin(u, p, role);
}

void updateLockoutState() {
  if (isLockedOut && lockoutMode == "restart_or_1h") {
    if ((uint32_t)(millis() - lockoutStartMs) >= LOCKOUT_DURATION_MS) {
      isLockedOut = false;
      failedAttempts = 0;
      lockoutStartMs = 0;
    }
  }
}

unsigned long getLockoutRemainingSec() {
  updateLockoutState();
  if (!isLockedOut || lockoutMode == "restart_only")
    return 0;
  uint32_t elapsed = (uint32_t)(millis() - lockoutStartMs);
  if (elapsed >= LOCKOUT_DURATION_MS)
    return 0;
  return (LOCKOUT_DURATION_MS - elapsed + 999) / 1000;
}

void registerAuthAttempt(bool success) {
  updateLockoutState();
  if (success) {
    failedAttempts = 0;
    isLockedOut = false;
    lockoutStartMs = 0;
  } else {
    failedAttempts++;
    if (failedAttempts >= maxLoginAttempts) {
      failedAttempts = maxLoginAttempts;
      isLockedOut = true;
      lockoutStartMs = millis();
    }
  }
}

void sendAuthFailureResponse(AsyncWebServerRequest *req, const String &baseError) {
  updateLockoutState();
  JsonDocument d;
  d["ok"] = false;
  d["failedAttempts"] = failedAttempts;
  d["maxAttempts"] = maxLoginAttempts;
  d["locked"] = isLockedOut;
  d["lockoutMode"] = lockoutMode;
  d["remainingSec"] = getLockoutRemainingSec();

  if (isLockedOut) {
    if (lockoutMode == "restart_only") {
      d["error"] = "Max attempts (" + String(failedAttempts) + "/" + String(maxLoginAttempts) + ") reached. Device restart required!";
    } else {
      d["error"] = "Max attempts (" + String(failedAttempts) + "/" + String(maxLoginAttempts) + ") reached. Restart device or wait 1 hour.";
    }
  } else {
    d["error"] = baseError + " (" + String(failedAttempts) + "/" + String(maxLoginAttempts) + " failed)";
  }

  AsyncResponseStream *response = req->beginResponseStream("application/json");
  response->setCode(isLockedOut ? 429 : 403);
  serializeJson(d, *response);
  req->send(response);
}

// Protects switch toggles & dashboard actions via Session Token, API Key, or User Login
bool requireSwitchControlAuth(AsyncWebServerRequest *req) {
  updateLockoutState();
  if (isLockedOut) {
    sendAuthFailureResponse(req, "Device is locked");
    return false;
  }

  // 1. Check External API Key first (Header 'X-API-Key' or param 'key')
  String providedApiKey = "";
  if (req->hasHeader("X-API-Key")) {
    providedApiKey = req->getHeader("X-API-Key")->value();
  } else if (req->hasParam("key", true)) {
    providedApiKey = req->getParam("key", true)->value();
  } else if (req->hasParam("key", false)) {
    providedApiKey = req->getParam("key", false)->value();
  }
  providedApiKey.trim();

  if (!providedApiKey.isEmpty()) {
    if (!apiKeyEnabled) {
      req->send(403, "application/json", "{\"ok\":false,\"error\":\"External API Key access is disabled by Administrator\"}");
      return false;
    }
    if (providedApiKey == configuredApiKey && !configuredApiKey.isEmpty()) {
      registerAuthAttempt(true);
      return true;
    }
    registerAuthAttempt(false);
    sendAuthFailureResponse(req, "Invalid API Key");
    return false;
  }

  // 2. If User Login is disabled in Validation settings, allow local web UI
  if (!loginEnabled) {
    return true;
  }

  // 3. Check Browser Session Token (Header 'X-Session-Token' or param 'token')
  String providedToken = "";
  if (req->hasHeader("X-Session-Token")) {
    providedToken = req->getHeader("X-Session-Token")->value();
  } else if (req->hasParam("token", true)) {
    providedToken = req->getParam("token", true)->value();
  } else if (req->hasParam("token", false)) {
    providedToken = req->getParam("token", false)->value();
  }
  providedToken.trim();

  if (!providedToken.isEmpty() && providedToken == webSessionToken) {
    return true;
  }

  // 4. Fallback: Check direct User Credentials if sent
  if (req->hasParam("adminUser", true) && req->hasParam("adminPass", true)) {
    String u = req->getParam("adminUser", true)->value();
    String p = req->getParam("adminPass", true)->value();
    if (verifyAnyUser(u, p)) {
      registerAuthAttempt(true);
      return true;
    }
    registerAuthAttempt(false);
    sendAuthFailureResponse(req, "Invalid user credentials");
    return false;
  }

  req->send(401, "application/json", "{\"ok\":false,\"authRequired\":true,\"error\":\"Unauthorized: Login or valid API key required\"}");
  return false;
}

bool requireUserVerification(AsyncWebServerRequest *req, bool forceAlways = false) {
  if (!forceAlways && !verifyEnabled) {
    return true;
  }

  updateLockoutState();
  if (isLockedOut) {
    sendAuthFailureResponse(req, "Device is locked");
    return false;
  }

  if (!req->hasParam("adminUser", true) || !req->hasParam("adminPass", true)) {
    req->send(400, "application/json", "{\"error\":\"User credentials required\"}");
    return false;
  }

  String user = req->getParam("adminUser", true)->value();
  String pass = req->getParam("adminPass", true)->value();

  if (!verifyAnyUser(user, pass)) {
    initDefaultUser();
    if (!verifyAnyUser(user, pass)) {
      registerAuthAttempt(false);
      sendAuthFailureResponse(req, "User verification failed");
      return false;
    }
  }
  registerAuthAttempt(true);
  return true;
}

bool verifyAdminCredentialsStrict(AsyncWebServerRequest *req,
                                  const String &adminUser,
                                  const String &adminPass) {
  updateLockoutState();
  if (isLockedOut) {
    sendAuthFailureResponse(req, "Device is locked");
    return false;
  }
  if (adminUser.isEmpty() || adminPass.isEmpty()) {
    req->send(400, "application/json",
              "{\"ok\":false,\"error\":\"Admin credentials required\"}");
    return false;
  }
  if (!verifyAdmin(adminUser, adminPass)) {
    initDefaultUser();
    if (!verifyAdmin(adminUser, adminPass)) {
      registerAuthAttempt(false);
      sendAuthFailureResponse(req, "Admin verification failed");
      return false;
    }
  }
  registerAuthAttempt(true);
  return true;
}

bool requireAdminVerification(AsyncWebServerRequest *req, bool forceAlways = false) {
  if (!forceAlways && !verifyEnabled) {
    return true;
  }

  updateLockoutState();
  if (isLockedOut) {
    sendAuthFailureResponse(req, "Device is locked");
    return false;
  }

  if (!req->hasParam("adminUser", true) || !req->hasParam("adminPass", true)) {
    req->send(400, "application/json", "{\"error\":\"Admin credentials required\"}");
    return false;
  }

  String adminUser = req->getParam("adminUser", true)->value();
  String adminPass = req->getParam("adminPass", true)->value();

  if (!verifyAdmin(adminUser, adminPass)) {
    initDefaultUser();
    if (!verifyAdmin(adminUser, adminPass)) {
      registerAuthAttempt(false);
      sendAuthFailureResponse(req, "Admin verification failed");
      return false;
    }
  }
  registerAuthAttempt(true);
  return true;
}

bool verifyLogin(const String &u, const String &p, String &role) {
  String targetUser = normalizeUserId(u);
  String targetPass = normalizeUserPass(p);
  Preferences localPrefs;
  localPrefs.begin("users", true);
  int n = localPrefs.getInt("cnt", 0);
  for (int i = 0; i < n; i++) {
    String js = localPrefs.getString(("u" + String(i)).c_str(), "");
    if (js.isEmpty())
      continue;
    JsonDocument d;
    if (deserializeJson(d, js))
      continue;
    String storedPass = normalizeUserPass(d["pass"].as<String>());
    if (normalizeUserId(d["id"].as<String>()) == targetUser && storedPass == targetPass) {
      role = normalizeUserRole(d["role"].as<String>());
      localPrefs.end();
      return true;
    }
  }
  localPrefs.end();
  return false;
}

bool hasAdmin() {
  prefs.begin("users", true);
  int n = prefs.getInt("cnt", 0);
  for (int i = 0; i < n; i++) {
    String js = prefs.getString(("u" + String(i)).c_str(), "");
    if (js.isEmpty())
      continue;
    JsonDocument d;
    deserializeJson(d, js);
    if (normalizeUserRole(d["role"].as<String>()) == "admin") {
      prefs.end();
      return true;
    }
  }
  prefs.end();
  return false;
}

int countAdmins() {
  prefs.begin("users", true);
  int n = prefs.getInt("cnt", 0), a = 0;
  for (int i = 0; i < n; i++) {
    String js = prefs.getString(("u" + String(i)).c_str(), "");
    if (js.isEmpty())
      continue;
    JsonDocument d;
    deserializeJson(d, js);
    if (normalizeUserRole(d["role"].as<String>()) == "admin")
      a++;
  }
  prefs.end();
  return a;
}

bool lockSwState(TickType_t waitTicks) {
  if (!swStateMutex)
    return true;
  return xSemaphoreTake(swStateMutex, waitTicks) == pdTRUE;
}

void unlockSwState() {
  if (swStateMutex)
    xSemaphoreGive(swStateMutex);
}

bool readSwState(int index) {
  if (index < 0 || index >= NUM_SWITCHES)
    return false;
  bool value = false;
  if (lockSwState()) {
    value = swState[index];
    unlockSwState();
  }
  return value;
}

void writeSwState(int index, bool value) {
  if (index < 0 || index >= NUM_SWITCHES)
    return;
  if (lockSwState()) {
    swState[index] = value;
    unlockSwState();
  }
}

void setRelayState(int index, bool state, const String &source) {
  if (index < 0 || index >= NUM_SWITCHES)
    return;

  bool changed = false;
  bool blocked = false;
  if (lockSwState()) {
    // When Forceful Toggling is disabled, ignore manual toggles while any automation is active
    if (source != "automation" && !forcefulToggling) {
      for (int src = 0; src < AUTOMATION_SOURCE_COUNT; src++) {
        if (activeAutomationSig[index][src] != 0) {
          blocked = true;
          break;
        }
      }
    }
    if (!blocked && swState[index] != state) {
      swState[index] = state;
      digitalWrite(outPin[index], state ? HIGH : LOW); // Atomic with swState
      changed = true;
    }
    unlockSwState();
  }

  if (blocked || !changed)
    return;

  if (relayMode[index] == RELAY_MODE_REMEMBER)
    nvsRelayDirty[index] = true;

  if (source != "automation") {
    markManualAutomationOverride(index);
  }
}

void setSwitch(int i, bool st) { setRelayState(i, st, "local"); }

void flushDirtyRelayStates() {
  for (int i = 0; i < NUM_SWITCHES; i++) {
    if (nvsRelayDirty[i]) {
      nvsRelayDirty[i] = false;
      Preferences localPrefs;
      localPrefs.begin("sw", false);
      localPrefs.putBool(("l" + String(i)).c_str(), readSwState(i));
      localPrefs.end();
    }
  }
}

bool readCurrentLocalTime(struct tm *ti) {
  if (!ti)
    return false;
  time_t nowEpoch = time(nullptr);
  if (nowEpoch <= 0)
    return false;
  localtime_r(&nowEpoch, ti);
  int year = ti->tm_year + 1900;
  if (year < 2020)
    return false;
  return true;
}

static char ntpServerBuf[64] = "pool.ntp.org";
volatile bool ntpResyncPending = false;
volatile bool sunCalcPending = false;
volatile uint32_t ntpSyncSeq = 0;
unsigned long lastNtpTriggerMs = 0;

String formatSyncTimestamp(const struct tm *ti) {
  if (!ti)
    return "";
  const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  int monIdx = (ti->tm_mon >= 0 && ti->tm_mon < 12) ? ti->tm_mon : 0;
  char buf[32];
  snprintf(buf, sizeof(buf), "%d %s %04d %02d:%02d:%02d",
           ti->tm_mday, months[monIdx], ti->tm_year + 1900,
           ti->tm_hour, ti->tm_min, ti->tm_sec);
  return String(buf);
}

void updateLastSyncTimestamp() {
  struct tm ti;
  if (readCurrentLocalTime(&ti)) {
    timeSynced = true;
    String syncedNow = formatSyncTimestamp(&ti);
    lastSyncTimeStr = syncedNow;
    ntpSyncSeq++; // Increment AFTER lastSyncTimeStr is updated
    Preferences localPrefs;
    localPrefs.begin("admin", false);
    localPrefs.putString("lastSync", lastSyncTimeStr);
    localPrefs.end();
    Serial.println("[NTP] Time synced: " + lastSyncTimeStr);
  }
}

void sntpTimeAvailableCallback(struct timeval *t) {
  timeSynced = true;
  sunCalcPending = true; // Handled safely inside loop()
  syncTimestampPending = true;
}

bool syncTime(bool force = false) {
  if (WiFi.status() != WL_CONNECTED)
    return false;

  unsigned long nowMs = millis();
  if (!force && lastNtpTriggerMs != 0 && (nowMs - lastNtpTriggerMs) < 3000UL) {
    return true; // Do not abort an in-flight SNTP request
  }
  lastNtpTriggerMs = nowMs;

  loadTimeSettingsFromAdminStorage();
  ntpSrv.trim();
  if (ntpSrv.isEmpty())
    ntpSrv = DEFAULT_NTP_SERVER;

  strncpy(ntpServerBuf, ntpSrv.c_str(), sizeof(ntpServerBuf) - 1);
  ntpServerBuf[sizeof(ntpServerBuf) - 1] = '\0';

  const char *fallback1 =
      (ntpSrv == "time.google.com") ? "pool.ntp.org" : "time.google.com";
  const char *fallback2 =
      (ntpSrv == "time.cloudflare.com") ? "pool.ntp.org" : "time.cloudflare.com";

  sntp_set_time_sync_notification_cb(sntpTimeAvailableCallback);
  configTime(gmtOff, 0, ntpServerBuf, fallback1, fallback2);
  Serial.printf("[NTP] Sync requested -> %s (TZ: %s)\n", ntpServerBuf,
                tzStr.c_str());
  return true;
}

void calcSunriseSunset() {
  if (!locOk || !timeSynced)
    return;
  struct tm ti;
  if (!readCurrentLocalTime(&ti))
    return;

  int day = ti.tm_mday;
  if (day == lastCalcDay && srMin >= 0 && srMin <= 1439 && ssMin >= 0 && ssMin <= 1439)
    return;

  int tzH = gmtOff / 3600;
  int tzM = (gmtOff % 3600) / 60; // Preserves sign for negative timezones
  Dusk2Dawn loc(geoLat, geoLon, tzH);

  int sunriseMinute = loc.sunrise(ti.tm_year + 1900, ti.tm_mon + 1, day, false);
  int sunsetMinute = loc.sunset(ti.tm_year + 1900, ti.tm_mon + 1, day, false);

  if (sunriseMinute < 0 || sunsetMinute < 0)
    return;

  sunriseMinute += tzM;
  sunsetMinute += tzM;

  while (sunriseMinute < 0)
    sunriseMinute += 1440;
  while (sunriseMinute > 1439)
    sunriseMinute -= 1440;
  while (sunsetMinute < 0)
    sunsetMinute += 1440;
  while (sunsetMinute > 1439)
    sunsetMinute -= 1440;

  srMin = sunriseMinute;
  ssMin = sunsetMinute;
  lastCalcDay = day;
  Serial.printf("[SUN] Rise=%02d:%02d  Set=%02d:%02d\n", srMin / 60, srMin % 60, ssMin / 60, ssMin % 60);
}

bool checkTimers() {
  unsigned long now = millis();
  bool anyFired = false;
  if (lockSwState()) {
    for (int i = 0; i < NUM_SWITCHES; i++) {
      if (swTimers[i].active && !swTimers[i].paused &&
          (int32_t)(now - swTimers[i].endMs) >= 0) {
        pendingTimerEvents[i].pending = true;
        pendingTimerEvents[i].targetState = swTimers[i].targetState;
        swTimers[i].active = false;
        swTimers[i].paused = false;
        swTimers[i].remainingMs = 0;
        anyFired = true;
      }
    }
    unlockSwState();
  }
  return anyFired;
}

int parseClockMinutes(const String &timeText) {
  if (timeText.length() < 5 || timeText.charAt(2) != ':')
    return -1;
  int hours = timeText.substring(0, 2).toInt();
  int mins = timeText.substring(3, 5).toInt();
  if (hours < 0 || hours > 23 || mins < 0 || mins > 59)
    return -1;
  return hours * 60 + mins;
}

String formatClockFromMinutes(int totalMinutes) {
  if (totalMinutes < 0 || totalMinutes > 1439)
    return "";
  char buf[6];
  sprintf(buf, "%02d:%02d", totalMinutes / 60, totalMinutes % 60);
  return String(buf);
}

int weekdayIndexFromText(String dayText) {
  dayText.trim();
  dayText.toLowerCase();
  if (dayText.length() >= 3)
    dayText = dayText.substring(0, 3);
  const char *days[] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
  for (int i = 0; i < 7; i++) {
    if (dayText == days[i])
      return i;
  }
  return -1;
}

String getScheduleActionValue(JsonObject obj, const char *defaultValue = "on") {
  String action = obj["action"].as<String>();
  if (action != "on" && action != "off")
    action = defaultValue;
  return action;
}

String getRecurringStartTime(JsonObject obj) {
  String timeText = obj["fromTime"].as<String>();
  if (timeText.isEmpty())
    timeText = obj["onTime"].as<String>();
  return timeText;
}

String getRecurringEndTime(JsonObject obj) {
  String timeText = obj["toTime"].as<String>();
  if (timeText.isEmpty())
    timeText = obj["offTime"].as<String>();
  return timeText;
}

String getFutureStartTime(JsonObject obj) {
  String timeText = obj["fromTime"].as<String>();
  if (timeText.isEmpty())
    timeText = obj["time"].as<String>();
  return timeText;
}

String getFutureEndTime(JsonObject obj) { return obj["toTime"].as<String>(); }

// ============================================================================
// UNIFIED AUTOMATION CONFLICT & INTERVAL ENGINE (NO ARTIFICIAL RULE CAP)
// ============================================================================
bool rangesOverlapMinutes(int startA, int endA, int startB, int endB) {
  return startA < endB && endA > startB;
}

bool scheduleDaysOverlap(JsonArray daysA, JsonArray daysB) {
  for (JsonVariant dayA : daysA) {
    String dayText = dayA.as<String>();
    for (JsonVariant dayB : daysB) {
      if (dayText == dayB.as<String>())
        return true;
    }
  }
  return false;
}

// Convert "YYYY-MM-DD" to a continuous day number (returns -1 if invalid)
long parseIsoDateToDay(const String &dateStr) {
  if (dateStr.length() < 10 || dateStr.charAt(4) != '-' || dateStr.charAt(7) != '-')
    return -1;
  int y = dateStr.substring(0, 4).toInt();
  int m = dateStr.substring(5, 7).toInt();
  int d = dateStr.substring(8, 10).toInt();
  if (y < 2000 || y > 2199 || m < 1 || m > 12 || d < 1 || d > 31)
    return -1;
  // Howard Hinnant civil-from-days algorithm
  y -= (m <= 2);
  long era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097L + (long)doe - 719468L;
}

// Normalizes single legacy object OR array into a JsonArray inside `doc`
bool parseSensorRulesArray(const String &raw, JsonDocument &doc) {
  doc.clear();
  if (raw.isEmpty()) {
    doc.to<JsonArray>();
    return true;
  }
  if (deserializeJson(doc, raw))
    return false;
  if (doc.is<JsonArray>())
    return true;
  if (doc.is<JsonObject>()) {
    JsonDocument wrapped;
    JsonArray arr = wrapped.to<JsonArray>();
    if (doc.as<JsonObject>().size() > 0) {
      arr.add(doc.as<JsonObject>());
    }
    doc = wrapped;
    return true;
  }
  return false;
}

// Extracts [minDay, maxDay] closed day bounds for a Future Schedule rule
bool getFutureDateBounds(JsonObject obj, long &minDay, long &maxDay, String &modeOut) {
  const long DAY_MIN = -9999999L;
  const long DAY_MAX = 9999999L;

  String mode = obj["dateMode"].as<String>();
  mode.trim();
  mode.toLowerCase();

  if (mode == "before") {
    long d = parseIsoDateToDay(obj["date"].as<String>());
    if (d < 0)
      return false;
    minDay = DAY_MIN;
    maxDay = d - 1; // strictly before `date`
    modeOut = "before";
    return true;
  }
  if (mode == "after") {
    long d = parseIsoDateToDay(obj["date"].as<String>());
    if (d < 0)
      return false;
    minDay = d + 1; // strictly after `date`
    maxDay = DAY_MAX;
    modeOut = "after";
    return true;
  }

  // "range" OR legacy single-date record
  String startStr = obj["startDate"].as<String>();
  String endStr = obj["endDate"].as<String>();
  if (startStr.isEmpty() && endStr.isEmpty()) {
    startStr = obj["date"].as<String>();
    endStr = startStr;
  }
  long s = parseIsoDateToDay(startStr);
  long e = parseIsoDateToDay(endStr);
  if (s < 0 || e < 0 || e < s)
    return false;
  minDay = s;
  maxDay = e;
  modeOut = "range";
  return true;
}

bool validateRecurringSchedulesData(const String &data, String &error) {
  JsonDocument doc;
  if (deserializeJson(doc, data)) {
    error = "Invalid schedule data";
    return false;
  }
  JsonArray arr = doc.as<JsonArray>();
  if (arr.isNull()) {
    error = "Schedule data must be an array";
    return false;
  }

  for (int i = 0; i < (int)arr.size(); i++) {
    JsonObject entry = arr[i].as<JsonObject>();
    if (!entry["enabled"].as<bool>())
      continue;

    int fromMin = parseClockMinutes(getRecurringStartTime(entry));
    int toMin = parseClockMinutes(getRecurringEndTime(entry));
    JsonArray days = entry["days"].as<JsonArray>();

    if (fromMin < 0 || toMin < 0) {
      error = "Schedule " + String(i + 1) + " needs valid From and To times";
      return false;
    }
    if (toMin <= fromMin) {
      error = "Schedule " + String(i + 1) + " needs To time after From time";
      return false;
    }
    if (days.isNull() || days.size() == 0) {
      error = "Schedule " + String(i + 1) + " needs at least one repeat day";
      return false;
    }
  }

  // Block ANY time overlap on shared repeat days (ON or OFF)
  for (int i = 0; i < (int)arr.size(); i++) {
    JsonObject entryA = arr[i].as<JsonObject>();
    if (!entryA["enabled"].as<bool>())
      continue;
    int startA = parseClockMinutes(getRecurringStartTime(entryA));
    int endA = parseClockMinutes(getRecurringEndTime(entryA));
    JsonArray daysA = entryA["days"].as<JsonArray>();

    for (int j = i + 1; j < (int)arr.size(); j++) {
      JsonObject entryB = arr[j].as<JsonObject>();
      if (!entryB["enabled"].as<bool>())
        continue;
      int startB = parseClockMinutes(getRecurringStartTime(entryB));
      int endB = parseClockMinutes(getRecurringEndTime(entryB));
      JsonArray daysB = entryB["days"].as<JsonArray>();

      if (scheduleDaysOverlap(daysA, daysB) && rangesOverlapMinutes(startA, endA, startB, endB)) {
        error = "Conflict: Schedule " + String(i + 1) + " overlaps with Schedule " + String(j + 1) + " on the same repeat day(s)";
        return false;
      }
    }
  }
  return true;
}

bool validateFutureSchedulesData(const String &data, String &error) {
  JsonDocument doc;
  if (deserializeJson(doc, data)) {
    error = "Invalid future schedule data";
    return false;
  }
  JsonArray arr = doc.as<JsonArray>();
  if (arr.isNull()) {
    error = "Future schedule data must be an array";
    return false;
  }

  for (int i = 0; i < (int)arr.size(); i++) {
    JsonObject entry = arr[i].as<JsonObject>();
    if (!entry["enabled"].as<bool>())
      continue;

    long minD, maxD;
    String mode;
    if (!getFutureDateBounds(entry, minD, maxD, mode)) {
      error = "Future Schedule " + String(i + 1) + " needs a valid date / date range (End >= Start)";
      return false;
    }

    String fromTime = getFutureStartTime(entry);
    String toTime = getFutureEndTime(entry);
    int fromMin = parseClockMinutes(fromTime);
    int toMin = parseClockMinutes(toTime);
    if (fromMin < 0 || toMin < 0 || toMin <= fromMin) {
      error = "Future Schedule " + String(i + 1) + " needs a valid Time Range where To is after From";
      return false;
    }
  }

  // Block ANY 2D (Date x Time) overlap (ON or OFF)
  for (int i = 0; i < (int)arr.size(); i++) {
    JsonObject entryA = arr[i].as<JsonObject>();
    if (!entryA["enabled"].as<bool>())
      continue;
    long minA, maxA;
    String modeA;
    getFutureDateBounds(entryA, minA, maxA, modeA);
    int startA = parseClockMinutes(getFutureStartTime(entryA));
    int endA = parseClockMinutes(getFutureEndTime(entryA));

    for (int j = i + 1; j < (int)arr.size(); j++) {
      JsonObject entryB = arr[j].as<JsonObject>();
      if (!entryB["enabled"].as<bool>())
        continue;
      long minB, maxB;
      String modeB;
      getFutureDateBounds(entryB, minB, maxB, modeB);
      int startB = parseClockMinutes(getFutureStartTime(entryB));
      int endB = parseClockMinutes(getFutureEndTime(entryB));

      bool datesOverlap = (minA <= maxB && maxA >= minB);
      if (datesOverlap && rangesOverlapMinutes(startA, endA, startB, endB)) {
        error = "Conflict: Future Schedule " + String(i + 1) + " overlaps with Future Schedule " + String(j + 1);
        return false;
      }
    }
  }
  return true;
}

// --- TEMPERATURE & HUMIDITY REAL-INTERVAL CONFLICT VALIDATOR ---
struct RealInterval {
  float lo;
  bool loInc;
  float hi;
  bool hiInc;
};

bool getNumericRuleInterval(JsonObject obj, bool isHumidity, RealInterval &out, String &error) {
  const float NEG_INF = -1e9f;
  const float POS_INF = 1e9f;
  float minLimit = isHumidity ? 0.0f : -40.0f;
  float maxLimit = isHumidity ? 100.0f : 85.0f;

  String cond = obj["condition"].as<String>();
  if (cond == "below") {
    float v = obj["value"].as<float>();
    if (v < minLimit || v > maxLimit) {
      error = "Threshold out of valid sensor range";
      return false;
    }
    out = {NEG_INF, false, v, false};
    return true;
  }
  if (cond == "above") {
    float v = obj["value"].as<float>();
    if (v < minLimit || v > maxLimit) {
      error = "Threshold out of valid sensor range";
      return false;
    }
    out = {v, false, POS_INF, false};
    return true;
  }
  if (cond == "equal") {
    float v = obj["value"].as<float>();
    if (v < minLimit || v > maxLimit) {
      error = "Threshold out of valid sensor range";
      return false;
    }
    out = {v - 0.5f, false, v + 0.5f, false};
    return true;
  }
  if (cond == "between") {
    float lo = obj["min"].as<float>();
    float hi = obj["max"].as<float>();
    if (lo < minLimit || hi > maxLimit || lo >= hi) {
      error = "Range requires Min < Max within valid sensor bounds";
      return false;
    }
    out = {lo, true, hi, true};
    return true;
  }
  error = "Invalid condition";
  return false;
}

bool realIntervalsOverlap(const RealInterval &a, const RealInterval &b) {
  const float epsilon = 1e-4f;
  bool aLeftBeforeBRight = (a.lo < b.hi - epsilon) || (fabsf(a.lo - b.hi) <= epsilon && a.loInc && b.hiInc);
  bool bLeftBeforeARight = (b.lo < a.hi - epsilon) || (fabsf(b.lo - a.hi) <= epsilon && b.loInc && a.hiInc);
  return aLeftBeforeBRight && bLeftBeforeARight;
}

bool validateNumericSensorRulesData(const String &data, bool isHumidity, String &error) {
  JsonDocument doc;
  if (!parseSensorRulesArray(data, doc)) {
    error = "Invalid sensor rules JSON";
    return false;
  }
  JsonArray arr = doc.as<JsonArray>();
  int n = (int)arr.size();

  for (int i = 0; i < n; i++) {
    JsonObject a = arr[i].as<JsonObject>();
    if (!a["enabled"].as<bool>())
      continue;
    RealInterval intA;
    if (!getNumericRuleInterval(a, isHumidity, intA, error)) {
      error = String(isHumidity ? "Humidity" : "Temperature") + " Rule " + String(i + 1) + ": " + error;
      return false;
    }
    for (int j = i + 1; j < n; j++) {
      JsonObject b = arr[j].as<JsonObject>();
      if (!b["enabled"].as<bool>())
        continue;
      RealInterval intB;
      if (!getNumericRuleInterval(b, isHumidity, intB, error))
        continue;
      if (realIntervalsOverlap(intA, intB)) {
        error = "Conflict: " + String(isHumidity ? "Humidity" : "Temperature") +
                " Rule " + String(i + 1) + " overlaps with Rule " + String(j + 1);
        return false;
      }
    }
  }
  return true;
}

// --- SUNRISE & SUNSET CIRCULAR CLOCK INTERVAL ENGINE ---
int wrapDayMin(int m) {
  return ((m % 1440) + 1440) % 1440;
}

// Returns half-open circular interval [startMin, endMin) on [0, 1440)
bool getSunRuleInterval(const String &cond, int off, int sr, int ss, int &startOut, int &endOut) {
  if (off < -180 || off > 180)
    return false;
  if (cond == "between_sunset_sunrise") {
    startOut = wrapDayMin(ss + off);
    endOut = wrapDayMin(sr + off);
    return startOut != endOut;
  }
  if (cond == "between_sunrise_sunset") {
    startOut = wrapDayMin(sr + off);
    endOut = wrapDayMin(ss + off);
    return startOut != endOut;
  }
  if (cond == "after_sunset") {
    startOut = wrapDayMin(ss + off);
    endOut = wrapDayMin(sr);
    return startOut != endOut;
  }
  if (cond == "before_sunrise") {
    startOut = wrapDayMin(ss);
    endOut = wrapDayMin(sr + off);
    return startOut != endOut;
  }
  if (cond == "after_sunrise") {
    startOut = wrapDayMin(sr + off);
    endOut = wrapDayMin(ss);
    return startOut != endOut;
  }
  if (cond == "before_sunset") {
    startOut = wrapDayMin(sr);
    endOut = wrapDayMin(ss + off);
    return startOut != endOut;
  }
  return false;
}

bool isMinuteInSunInterval(int nowMin, int startMin, int endMin) {
  if (startMin < endMin)
    return nowMin >= startMin && nowMin < endMin;
  return nowMin >= startMin || nowMin < endMin; // wraps midnight
}

bool sunIntervalsOverlap(int sA, int eA, int sB, int eB) {
  int aStarts[2], aEnds[2], aCount = 0;
  int bStarts[2], bEnds[2], bCount = 0;

  if (sA < eA) {
    aStarts[0] = sA;
    aEnds[0] = eA;
    aCount = 1;
  } else {
    aStarts[0] = sA;
    aEnds[0] = 1440;
    aStarts[1] = 0;
    aEnds[1] = eA;
    aCount = 2;
  }

  if (sB < eB) {
    bStarts[0] = sB;
    bEnds[0] = eB;
    bCount = 1;
  } else {
    bStarts[0] = sB;
    bEnds[0] = 1440;
    bStarts[1] = 0;
    bEnds[1] = eB;
    bCount = 2;
  }

  for (int i = 0; i < aCount; i++) {
    for (int j = 0; j < bCount; j++) {
      if (rangesOverlapMinutes(aStarts[i], aEnds[i], bStarts[j], bEnds[j]))
        return true;
    }
  }
  return false;
}

bool validateSunRulesData(const String &data, String &error) {
  JsonDocument doc;
  if (!parseSensorRulesArray(data, doc)) {
    error = "Invalid sunrise/sunset rules JSON";
    return false;
  }
  JsonArray arr = doc.as<JsonArray>();
  int n = (int)arr.size();

  // Check against both live solar times (if ready) and nominal 06:00/18:00
  int srLive = (lastCalcDay >= 0 && srMin > 0 && ssMin > srMin) ? srMin : 360;
  int ssLive = (lastCalcDay >= 0 && srMin > 0 && ssMin > srMin) ? ssMin : 1080;

  for (int i = 0; i < n; i++) {
    JsonObject a = arr[i].as<JsonObject>();
    if (!a["enabled"].as<bool>())
      continue;
    int offA = a["offsetMinutes"].is<int>() ? a["offsetMinutes"].as<int>() : a["offset"].as<int>();
    int sA1, eA1, sA2, eA2;
    if (!getSunRuleInterval(a["condition"].as<String>(), offA, srLive, ssLive, sA1, eA1) ||
        !getSunRuleInterval(a["condition"].as<String>(), offA, 360, 1080, sA2, eA2)) {
      error = "Sun Rule " + String(i + 1) + " has invalid condition or offset (-180 to +180 min)";
      return false;
    }

    for (int j = i + 1; j < n; j++) {
      JsonObject b = arr[j].as<JsonObject>();
      if (!b["enabled"].as<bool>())
        continue;
      int offB = b["offsetMinutes"].is<int>() ? b["offsetMinutes"].as<int>() : b["offset"].as<int>();
      int sB1, eB1, sB2, eB2;
      if (!getSunRuleInterval(b["condition"].as<String>(), offB, srLive, ssLive, sB1, eB1) ||
          !getSunRuleInterval(b["condition"].as<String>(), offB, 360, 1080, sB2, eB2))
        continue;

      if (sunIntervalsOverlap(sA1, eA1, sB1, eB1) || sunIntervalsOverlap(sA2, eA2, sB2, eB2)) {
        error = "Conflict: Sunrise/Sunset Rule " + String(i + 1) + " overlaps with Rule " + String(j + 1);
        return false;
      }
    }
  }
  return true;
}

void checkSchedules(bool forceEval = false) {
  Preferences localPrefs;
  struct tm ti;
  if (!timeSynced || !readCurrentLocalTime(&ti)) {
    // Time not verified: mark time-based schedule sources unverified so lower-priority
    // rules cannot toggle switches that have enabled Schedules or Future Schedules
    for (int sw = 0; sw < NUM_SWITCHES; sw++) {
      updateAutomationSourceState(sw, AUTOMATION_SCHEDULE, false, false, false, 0, -1);
      updateAutomationSourceState(sw, AUTOMATION_FUTURE_SCHEDULE, false, false, false, 0, -1);
    }
    return;
  }

  int curMin = ti.tm_hour * 60 + ti.tm_min;
  if (!forceEval && curMin == lastCheckedMinute)
    return;
  lastCheckedMinute = curMin;

  char ds[11];
  sprintf(ds, "%04d-%02d-%02d", ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday);
  long todayDay = parseIsoDateToDay(String(ds));
  if (todayDay < 0) {
    for (int sw = 0; sw < NUM_SWITCHES; sw++) {
      updateAutomationSourceState(sw, AUTOMATION_SCHEDULE, false, false, false, 0, -1);
      updateAutomationSourceState(sw, AUTOMATION_FUTURE_SCHEDULE, false, false, false, 0, -1);
    }
    return;
  }
  long minuteStamp = todayDay * 1440L + curMin;

  const char *dn[] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
  String today = dn[ti.tm_wday];

  for (int sw = 0; sw < NUM_SWITCHES; sw++) {
    // 1. RECURRING SCHEDULES
    {
      localPrefs.begin("sched", true);
      String sj = localPrefs.getString(("s" + String(sw)).c_str(), "[]");
      localPrefs.end();

      JsonDocument sd;
      if (deserializeJson(sd, sj) || !sd.is<JsonArray>()) {
        updateAutomationSourceState(sw, AUTOMATION_SCHEDULE, false, false, false, 0, -1);
      } else {
        bool wasActive = false;
        bool wasOverridden = false;
        if (lockSwState()) {
          uint32_t prevSig = autoSourceState[sw][AUTOMATION_SCHEDULE].sig;
          wasActive = autoSourceState[sw][AUTOMATION_SCHEDULE].active;
          wasOverridden = (forcefulToggling && prevSig != 0 &&
                           overrideAutomationSig[sw][AUTOMATION_SCHEDULE] == prevSig);
          unlockSwState();
        }

        uint32_t schedSig = 0;
        int8_t schedActiveIdx = -1;
        bool hasSchedActive = false;
        bool schedActiveTarget = false;
        bool hasSchedEnd = false;
        bool schedEndTarget = false;

        int sIdx = 0;
        for (JsonObject o : sd.as<JsonArray>()) {
          int currentIdx = sIdx++;
          if (!o["enabled"].as<bool>())
            continue;
          bool dayOk = false;
          for (JsonVariant dv : o["days"].as<JsonArray>()) {
            if (dv.as<String>() == today) {
              dayOk = true;
              break;
            }
          }
          if (!dayOk)
            continue;

          String action = getScheduleActionValue(o, "on");
          bool isOnAction = (action == "on");
          int fromMin = parseClockMinutes(getRecurringStartTime(o));
          int toMin = parseClockMinutes(getRecurringEndTime(o));
          if (fromMin < 0 || toMin <= fromMin)
            continue;

          if (curMin >= fromMin && curMin < toMin) {
            uint32_t entryKey = ((uint32_t)fromMin << 16) | ((uint32_t)toMin << 1) | (isOnAction ? 1UL : 0UL);
            schedSig = mixAutomationSig(schedSig, entryKey);
            schedActiveIdx = (int8_t)currentIdx;
            hasSchedActive = true;
            schedActiveTarget = isOnAction;
          }

          if (curMin == toMin) {
            hasSchedEnd = true;
            schedEndTarget = !isOnAction;
          }
        }

        updateAutomationSourceState(sw, AUTOMATION_SCHEDULE, true, hasSchedActive,
                                    schedActiveTarget, schedSig, schedActiveIdx);

        if (hasSchedEnd && !hasSchedActive && !wasOverridden &&
            lastEndEventStamp[sw][0] != minuteStamp) {
          lastEndEventStamp[sw][0] = minuteStamp;
          if (lockSwState()) {
            pendingEndEvents[sw][0].pending = true;
            pendingEndEvents[sw][0].targetState = schedEndTarget;
            pendingEndEvents[sw][0].source = AUTOMATION_SCHEDULE;
            unlockSwState();
          }
          automationStateChanged = true;
        }
        (void)wasActive;
      }
    }

    // 2. FUTURE SCHEDULES
    {
      localPrefs.begin("fsched", false);
      String fj = localPrefs.getString(("f" + String(sw)).c_str(), "[]");

      JsonDocument fd;
      bool mod = false;
      if (deserializeJson(fd, fj) || !fd.is<JsonArray>()) {
        localPrefs.end();
        updateAutomationSourceState(sw, AUTOMATION_FUTURE_SCHEDULE, false, false, false, 0, -1);
      } else {
        bool wasActive = false;
        bool wasOverridden = false;
        if (lockSwState()) {
          uint32_t prevSig = autoSourceState[sw][AUTOMATION_FUTURE_SCHEDULE].sig;
          wasActive = autoSourceState[sw][AUTOMATION_FUTURE_SCHEDULE].active;
          wasOverridden = (forcefulToggling && prevSig != 0 &&
                           overrideAutomationSig[sw][AUTOMATION_FUTURE_SCHEDULE] == prevSig);
          unlockSwState();
        }

        JsonArray fa = fd.as<JsonArray>();
        uint32_t fschedSig = 0;
        int8_t fschedActiveIdx = -1;
        bool hasFutureActive = false;
        bool futureActiveTarget = false;
        bool hasFutureEnd = false;
        bool futureEndTarget = false;

        for (int x = (int)fa.size() - 1; x >= 0; x--) {
          JsonObject fo = fa[x];
          if (!fo["enabled"].as<bool>())
            continue;

          long minDay, maxDay;
          String dateMode;
          if (!getFutureDateBounds(fo, minDay, maxDay, dateMode))
            continue;

          String action = getScheduleActionValue(fo, "on");
          bool isOnAction = (action == "on");
          int fromMin = parseClockMinutes(getFutureStartTime(fo));
          int toMin = parseClockMinutes(getFutureEndTime(fo));

          // Past-day expired entry: clean up silently WITHOUT toggling relay
          if (todayDay > maxDay) {
            fa.remove(x);
            if (fschedActiveIdx > x)
              fschedActiveIdx--;
            mod = true;
            continue;
          }

          if (todayDay < minDay || fromMin < 0 || toMin <= fromMin)
            continue;

          bool removeEntry = false;
          if (curMin >= fromMin && curMin < toMin) {
            uint32_t entryKey = 0;
            entryKey = mixAutomationSig(entryKey, (uint32_t)minDay);
            entryKey = mixAutomationSig(entryKey, (uint32_t)maxDay);
            entryKey = mixAutomationSig(entryKey, ((uint32_t)fromMin << 12) | ((uint32_t)toMin << 1) | (isOnAction ? 1UL : 0UL));
            fschedSig = mixAutomationSig(fschedSig, entryKey);
            hasFutureActive = true;
            futureActiveTarget = isOnAction;
            fschedActiveIdx = (int8_t)x;
          }

          if (curMin == toMin) {
            hasFutureEnd = true;
            futureEndTarget = !isOnAction;
          }

          if (dateMode != "after" && todayDay == maxDay && curMin >= toMin) {
            if (wasActive && curMin > toMin) {
              hasFutureEnd = true;
              futureEndTarget = !isOnAction;
            }
            removeEntry = true;
          }

          if (removeEntry) {
            fa.remove(x);
            if (fschedActiveIdx > x)
              fschedActiveIdx--;
            mod = true;
          }
        }

        if (mod) {
          String nj;
          serializeJson(fd, nj);
          localPrefs.putString(("f" + String(sw)).c_str(), nj);
          notifyStorage();
        }
        localPrefs.end();

        if (mod) {
          refreshAutomationEnabledFlags(sw);
        }

        updateAutomationSourceState(sw, AUTOMATION_FUTURE_SCHEDULE, true, hasFutureActive,
                                    futureActiveTarget, fschedSig, fschedActiveIdx);

        if (hasFutureEnd && !hasFutureActive && !wasOverridden &&
            lastEndEventStamp[sw][1] != minuteStamp) {
          lastEndEventStamp[sw][1] = minuteStamp;
          if (lockSwState()) {
            pendingEndEvents[sw][1].pending = true;
            pendingEndEvents[sw][1].targetState = futureEndTarget;
            pendingEndEvents[sw][1].source = AUTOMATION_FUTURE_SCHEDULE;
            unlockSwState();
          }
          automationStateChanged = true;
        }
      }
    }
  }
}

void checkRestartSchedule() {
  Preferences localPrefs;
  if (!restartScheduleEnabled || restartScheduleMinute < 0 || restartScheduleMinute > 1439 || restartScheduleDayMask == 0)
    return;
  if (!timeSynced)
    return;

  struct tm ti;
  if (!readCurrentLocalTime(&ti))
    return;
  if (ti.tm_wday < 0 || ti.tm_wday > 6)
    return;
  if ((restartScheduleDayMask & (1 << ti.tm_wday)) == 0)
    return;

  int curMin = ti.tm_hour * 60 + ti.tm_min;
  if (curMin != restartScheduleMinute)
    return;

  char slotBuf[20];
  sprintf(slotBuf, "%04d-%02d-%02d-%02d:%02d", ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday, ti.tm_hour, ti.tm_min);
  String currentSlotKey = String(slotBuf);
  if (restartScheduleLastRunKey == currentSlotKey)
    return;

  long stamp = (long)(ti.tm_year + 1900) * 1000000L + (long)ti.tm_yday * 1440L + curMin;
  if (stamp == lastRestartScheduleStamp)
    return;

  lastRestartScheduleStamp = stamp;
  restartScheduleLastRunKey = currentSlotKey;
  localPrefs.begin("admin", false);
  localPrefs.putString("rsLast", restartScheduleLastRunKey);
  localPrefs.end();
  restartFlag = true;
  restartAt = millis() + 500;
}

bool evaluateNumericRuleCondition(JsonObject rule, float val, float hyst) {
  String c = rule["condition"].as<String>();
  if (c == "below")
    return val < (rule["value"].as<float>() + hyst);
  if (c == "above")
    return val > (rule["value"].as<float>() - hyst);
  if (c == "equal")
    return fabsf(val - rule["value"].as<float>()) < (0.5f + hyst);
  if (c == "between")
    return val >= (rule["min"].as<float>() - hyst) && val <= (rule["max"].as<float>() + hyst);
  return false;
}

void evaluateVerifiedNumericSensor(int sw, uint8_t source, uint8_t debounceSlot,
                                   const String &rawJson, float value, float hyst) {
  if (!ahtOk || !sensorReadingValid) {
    updateAutomationSourceState(sw, source, false, false, false, 0, -1);
    return;
  }

  if (rawJson.isEmpty()) {
    sensorDebounce[sw][debounceSlot] = SensorDebounceState();
    updateAutomationSourceState(sw, source, true, false, false, 0, -1);
    return;
  }

  JsonDocument d;
  if (!parseSensorRulesArray(rawJson, d)) {
    updateAutomationSourceState(sw, source, false, false, false, 0, -1);
    return;
  }

  JsonArray arr = d.as<JsonArray>();

  // Read currently committed rule to apply hysteresis hold band
  bool curVerified = false;
  bool curActive = false;
  bool curTarget = false;
  uint32_t curSig = 0;
  int8_t curRuleIdx = -1;
  if (lockSwState()) {
    const AutomationSourceState &st = autoSourceState[sw][source];
    curVerified = st.verified;
    curActive = st.active;
    curTarget = st.targetState;
    curSig = st.sig;
    curRuleIdx = st.ruleIdx;
    unlockSwState();
  }

  bool candActive = false;
  bool candTarget = false;
  uint32_t candSig = 0;
  int8_t candRuleIdx = -1;

  // Step 1: If a rule is currently active, check its hysteresis hold band first
  if (curActive && curRuleIdx >= 0 && curRuleIdx < (int)arr.size()) {
    JsonObject prevRule = arr[curRuleIdx].as<JsonObject>();
    if (prevRule["enabled"].as<bool>() && evaluateNumericRuleCondition(prevRule, value, hyst)) {
      candActive = true;
      candRuleIdx = curRuleIdx;
      candTarget = (prevRule["action"].as<String>() == "on");
      candSig = mixAutomationSig(0, ((uint32_t)(curRuleIdx + 1) << 8) | (candTarget ? 1UL : 2UL));
    }
  }

  // Step 2: Otherwise scan all enabled rules with exact entry thresholds (hyst = 0)
  if (!candActive) {
    int idx = 0;
    for (JsonObject rule : arr) {
      idx++;
      if (!rule["enabled"].as<bool>())
        continue;
      if (evaluateNumericRuleCondition(rule, value, 0.0f)) {
        candActive = true;
        candRuleIdx = (int8_t)(idx - 1);
        candTarget = (rule["action"].as<String>() == "on");
        candSig = mixAutomationSig(0, ((uint32_t)idx << 8) | (candTarget ? 1UL : 2UL));
        break;
      }
    }
  }

  // Step 3: Multi-sample confirmation (2 consecutive valid readings) before committing
  SensorDebounceState &db = sensorDebounce[sw][debounceSlot];
  if (curVerified && candActive == curActive && candTarget == curTarget &&
      candSig == curSig && candRuleIdx == curRuleIdx) {
    db.confirmCount = 0;
    return; // Already committed and verified
  }

  if (db.initialized && db.candActive == candActive && db.candTarget == candTarget &&
      db.candSig == candSig && db.candRuleIdx == candRuleIdx) {
    if (db.confirmCount < SENSOR_CONFIRM_SAMPLES)
      db.confirmCount++;
  } else {
    db.initialized = true;
    db.candActive = candActive;
    db.candTarget = candTarget;
    db.candSig = candSig;
    db.candRuleIdx = candRuleIdx;
    db.confirmCount = 1;
  }

  if (db.confirmCount >= SENSOR_CONFIRM_SAMPLES) {
    db.confirmCount = 0;
    updateAutomationSourceState(sw, source, true, candActive, candTarget, candSig, candRuleIdx);
  }
}

void checkSensors(bool forceEval = false) {
  (void)forceEval;
  if (ahtOk) {
    sensors_event_t hev = {}, tev = {};
    bool readOk = aht.getEvent(&hev, &tev);
    float t = tev.temperature;
    float h = hev.relative_humidity;
    bool valid = readOk && !isnan(t) && !isnan(h) &&
                 t >= -40.0f && t <= 85.0f &&
                 h >= 0.0f && h <= 100.0f;
    if (valid) {
      currentTemp = t;
      currentHumid = h;
      sensorConsecutiveErrors = 0;
      sensorReadingValid = true;
    } else {
      if (sensorConsecutiveErrors < SENSOR_MAX_CONSECUTIVE_ERRORS)
        sensorConsecutiveErrors++;
      if (sensorConsecutiveErrors >= SENSOR_MAX_CONSECUTIVE_ERRORS) {
        sensorReadingValid = false;
        Serial.println("[SENSOR-VERIFY] AHT10 reading invalid/stale — pausing sensor automations");
      }
    }
  } else {
    sensorReadingValid = false;
  }

  struct tm ti;
  bool hasTime = timeSynced && readCurrentLocalTime(&ti);
  int nowMin = hasTime ? (ti.tm_hour * 60 + ti.tm_min) : -1;
  if (locOk && hasTime && lastCalcDay != ti.tm_mday) {
    calcSunriseSunset();
  }
  bool sunVerifiedReady = locOk && hasTime && lastCalcDay == ti.tm_mday &&
                          srMin >= 0 && srMin <= 1439 && ssMin >= 0 && ssMin <= 1439;

  for (int sw = 0; sw < NUM_SWITCHES; sw++) {
    Preferences localPrefs;
    localPrefs.begin("sensor", true);
    String tj = localPrefs.getString(("t" + String(sw)).c_str(), "");
    String hj = localPrefs.getString(("h" + String(sw)).c_str(), "");
    String sj = localPrefs.getString(("x" + String(sw)).c_str(), "");
    localPrefs.end();

    // 1. Temperature (verified with hysteresis + 2-sample confirmation)
    evaluateVerifiedNumericSensor(sw, AUTOMATION_TEMPERATURE, 0, tj, currentTemp, TEMP_HYSTERESIS_C);

    // 2. Humidity (verified with hysteresis + 2-sample confirmation)
    evaluateVerifiedNumericSensor(sw, AUTOMATION_HUMIDITY, 1, hj, currentHumid, HUMID_HYSTERESIS_PCT);

    // 3. Sunrise & Sunset
    if (sj.isEmpty()) {
      updateAutomationSourceState(sw, AUTOMATION_SUN, true, false, false, 0, -1);
    } else if (!sunVerifiedReady) {
      updateAutomationSourceState(sw, AUTOMATION_SUN, false, false, false, 0, -1);
    } else {
      JsonDocument d;
      if (!parseSensorRulesArray(sj, d)) {
        updateAutomationSourceState(sw, AUTOMATION_SUN, false, false, false, 0, -1);
      } else {
        uint32_t sunSig = 0;
        int8_t sunRuleIdx = -1;
        bool sunTarget = false;
        bool sunActive = false;
        int idx = 0;
        for (JsonObject rule : d.as<JsonArray>()) {
          idx++;
          if (!rule["enabled"].as<bool>())
            continue;
          int off = rule["offsetMinutes"].is<int>() ? rule["offsetMinutes"].as<int>() : rule["offset"].as<int>();
          int startM, endM;
          if (getSunRuleInterval(rule["condition"].as<String>(), off, srMin, ssMin, startM, endM) &&
              isMinuteInSunInterval(nowMin, startM, endM)) {
            sunActive = true;
            sunRuleIdx = (int8_t)(idx - 1);
            sunTarget = (rule["action"].as<String>() == "on");
            sunSig = mixAutomationSig(0, ((uint32_t)idx << 8) | (sunTarget ? 1UL : 2UL));
            break;
          }
        }
        updateAutomationSourceState(sw, AUTOMATION_SUN, true, sunActive, sunTarget, sunSig, sunRuleIdx);
      }
    }
  }
}

bool connectToSavedWiFi() {
  String savedSsid;
  String savedPass;
  Serial.println("\n[WIFI] Connecting...");

  // Only auto-start the blocking Config Portal if NO Wi-Fi is saved yet
  if (!getSavedWifiCredentials(savedSsid, savedPass)) {
    Serial.println("[WIFI] No saved WiFi found! Starting Config Portal.");
    return runWifiConfigPortal();
  }

  applyStationIpConfig();
  WiFi.setAutoReconnect(true);
  WiFi.disconnect(false, false);
  delay(100);
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());

  int attempts = 0;
  while (attempts < WIFI_CONNECT_MAX_ATTEMPTS) {
    if (WiFi.status() == WL_CONNECTED) {
      Serial.println("[OK] WiFi Connected");
      Serial.printf("SSID: %s\n", WiFi.SSID().c_str());
      Serial.printf("IP:   %s\n", WiFi.localIP().toString().c_str());
      WiFi.setSleep(false);
      return true;
    }
    delay(500);
    attempts++;
  }

  Serial.println("[WIFI] Router not ready yet — will auto-reconnect silently in background.");
  return false;
}

void checkPhysicalSwitches() {
  unsigned long now = millis();
  for (int i = 0; i < NUM_SWITCHES; i++) {
    bool reading = digitalRead(inPin[i]);
    if (reading != rawInState[i]) {
      rawInState[i] = reading;
      lastDbMs[i] = now;
    }
    if ((now - lastDbMs[i]) >= DB_DELAY && reading != lastInState[i]) {
      lastInState[i] = reading;
      if (swActionMode[i] == SW_ACTION_SYNC) {
        // Fixed Position Sync (10k pull-down: HIGH = Wall Switch ON, LOW = Wall Switch OFF)
        setRelayState(i, (reading == HIGH), "physical");
      } else {
        // Toggle on Every Flip (Default: both HIGH->LOW and LOW->HIGH toggle the relay)
        setRelayState(i, !readSwState(i), "physical");
      }
    }
  }
}

// ============================================================================
// /upload AUTHENTICATION, 5s+10s FORGET-BOOT & SAFE SPIFFS UPLOAD HELPERS
// ============================================================================
String sanitizeUploadPath(String raw) {
  raw.trim();
  int slash = raw.lastIndexOf('/');
  int bslash = raw.lastIndexOf('\\');
  int cut = (slash > bslash) ? slash : bslash;
  if (cut >= 0)
    raw = raw.substring(cut + 1);
  raw.trim();
  // SPIFFS max path length on ESP32 is 31 chars including leading '/'
  if (raw.isEmpty() || raw.indexOf("..") >= 0 || raw.length() > 30)
    return "";
  return String("/") + raw;
}

bool secureEquals(const char *a, const char *b) {
  if (!a || !b)
    return false;
  size_t la = strlen(a);
  size_t lb = strlen(b);
  size_t maxLen = (la > lb) ? la : lb;
  uint8_t diff = (uint8_t)(la ^ lb);
  for (size_t i = 0; i < maxLen; i++) {
    uint8_t ca = (i < la) ? (uint8_t)a[i] : 0;
    uint8_t cb = (i < lb) ? (uint8_t)b[i] : 0;
    diff |= (uint8_t)(ca ^ cb);
  }
  return diff == 0;
}

// Verifies against NVS "users" admin account (thread-safe local Preferences)
bool verifyUploadAdminCredentials(const String &user, const String &pass) {
  String cleanUser = normalizeUserId(user);
  String cleanPass = normalizeUserPass(pass);
  if (cleanUser.isEmpty() || cleanPass.isEmpty())
    return false;

  bool anyAdminFound = false;
  bool matched = false;

  Preferences localPrefs;
  localPrefs.begin("users", true);
  int count = localPrefs.getInt("cnt", 0);
  for (int i = 0; i < count; i++) {
    String js = localPrefs.getString(("u" + String(i)).c_str(), "");
    if (js.isEmpty())
      continue;
    JsonDocument d;
    if (deserializeJson(d, js))
      continue;
    if (normalizeUserRole(d["role"].as<String>()) != "admin")
      continue;

    String storedId = normalizeUserId(d["id"].as<String>());
    String storedPass = normalizeUserPass(d["pass"].as<String>());
    if (!storedId.isEmpty() && !storedPass.isEmpty()) {
      anyAdminFound = true;
      if (secureEquals(storedId.c_str(), cleanUser.c_str()) &&
          secureEquals(storedPass.c_str(), cleanPass.c_str())) {
        matched = true;
      }
    }
  }
  localPrefs.end();

  if (!anyAdminFound) {
    return secureEquals(cleanUser.c_str(), configuredPrimaryAdminId.c_str()) &&
           secureEquals(cleanPass.c_str(), configuredPrimaryAdminPass.c_str());
  }
  return matched;
}

void generateUploadSessionToken(IPAddress clientIp) {
  uint8_t raw[32];
  esp_fill_random(raw, sizeof(raw));
  static const char HEX_CHARS[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    uploadSessionToken[i * 2] = HEX_CHARS[(raw[i] >> 4) & 0x0F];
    uploadSessionToken[i * 2 + 1] = HEX_CHARS[raw[i] & 0x0F];
  }
  uploadSessionToken[64] = '\0';
  uploadSessionIp = clientIp;
  uploadSessionLastSeenMs = millis();
}

void rotateWebSessionToken() {
  webSessionToken = generateRandomHexToken(32);
  Preferences localPrefs;
  localPrefs.begin("admin", false);
  localPrefs.putString("sesTok", webSessionToken);
  localPrefs.end();
}

void invalidateUploadSession() {
  memset(uploadSessionToken, 0, sizeof(uploadSessionToken));
  uploadSessionIp = IPAddress(0, 0, 0, 0);
  uploadSessionLastSeenMs = 0;
}

void invalidateUploadSessionSafe(bool clearLockout = false) {
  if (uploadAuthMutex && xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(300)) == pdTRUE) {
    invalidateUploadSession();
    if (clearLockout) {
      uploadAuthFailedAttempts = 0;
      uploadAuthLocked = false;
    }
    xSemaphoreGive(uploadAuthMutex);
  }
}

bool isUploadRequestAuthorized(AsyncWebServerRequest *req) {
  if (!req || !uploadAuthMutex)
    return false;
  if (!req->hasHeader("X-Upload-Token"))
    return false;
  String hdr = req->getHeader("X-Upload-Token")->value();
  if (hdr.length() != 64)
    return false;

  bool ok = false;
  if (xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    if (!uploadAuthLocked && uploadSessionToken[0] != '\0') {
      bool expired = (millis() - uploadSessionLastSeenMs) > UPLOAD_SESSION_TTL_MS;
      bool ipMatch = (req->client() && req->client()->remoteIP() == uploadSessionIp);
      if (!expired && ipMatch && secureEquals(uploadSessionToken, hdr.c_str())) {
        uploadSessionLastSeenMs = millis();
        ok = true;
      } else if (expired) {
        invalidateUploadSession();
      }
    }
    xSemaphoreGive(uploadAuthMutex);
  }
  return ok;
}

// Erases ALL saved admin & normal users in NVS and creates ONLY default admin (esp / 456456)
bool resetAllUsersForUploadForget() {
  resetUsersToSingleDefaultAdmin();
  rotateWebSessionToken();           // Invalidate all active index.html & config.html sessions
  invalidateUploadSessionSafe(true); // Invalidate /upload session & unlock /upload

  // Also clear main Smart Home login lockout so user is never stuck
  failedAttempts = 0;
  isLockedOut = false;
  lockoutStartMs = 0;

  Serial.printf("[AUTH] Hardware Forget Reset OK -> default admin '%s'\n", PRIMARY_ADMIN_ID);
  return true;
}

void serviceUploadForgetButton() {
  if (ufState != UF_WAIT_PRESS && ufState != UF_HOLDING)
    return;

  unsigned long now = millis();
  bool pressed = (digitalRead(BOOT_BUTTON) == LOW);

  if (ufState == UF_WAIT_PRESS) {
    if (pressed) {
      ufState = UF_HOLDING;
      ufHoldStartMs = now;
      ufReleaseSinceMs = 0;
      digitalWrite(LED_PIN, HIGH);
      digitalWrite(BUILTIN_LED_PIN, HIGH);
      Serial.println("[AUTH] BOOT pressed in 5s window -> hold 10s to erase users");
    } else if ((int32_t)(now - ufWindowDeadlineMs) >= 0) {
      ufState = UF_TIMEOUT;
      strncpy(ufStatusMsg, "Timed out: BOOT button was not pressed within 5s.", sizeof(ufStatusMsg) - 1);
      ufStatusMsg[sizeof(ufStatusMsg) - 1] = '\0';
      digitalWrite(LED_PIN, LOW);
      digitalWrite(BUILTIN_LED_PIN, LOW);
    }
    return;
  }

  if (ufState == UF_HOLDING) {
    if (!pressed) {
      if (ufReleaseSinceMs == 0)
        ufReleaseSinceMs = now;
      if (now - ufReleaseSinceMs >= UPLOAD_FORGET_DEBOUNCE_MS) {
        ufState = UF_RELEASED_EARLY;
        strncpy(ufStatusMsg, "Cancelled: BOOT button was released before 10s.", sizeof(ufStatusMsg) - 1);
        ufStatusMsg[sizeof(ufStatusMsg) - 1] = '\0';
        digitalWrite(LED_PIN, LOW);
        digitalWrite(BUILTIN_LED_PIN, LOW);
        return;
      }
    } else {
      ufReleaseSinceMs = 0;
    }

    if (now - ufHoldStartMs >= UPLOAD_FORGET_HOLD_MS) {
      digitalWrite(LED_PIN, LOW);
      digitalWrite(BUILTIN_LED_PIN, LOW);
      resetAllUsersForUploadForget();
      ufState = UF_DONE;
      strncpy(ufStatusMsg, "All users erased. Default admin esp / 456456 created.", sizeof(ufStatusMsg) - 1);
      ufStatusMsg[sizeof(ufStatusMsg) - 1] = '\0';
      notifyStorage();
    }
  }
}

void serviceAdminResetBootButton() {
  if (arbState != ARB_WAIT_PRESS && arbState != ARB_HOLDING)
    return;

  if (uploadAuthMutex && xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(10)) != pdTRUE)
    return;

  unsigned long now = millis();
  bool pressed = (digitalRead(BOOT_BUTTON) == LOW);

  if (arbState == ARB_WAIT_PRESS) {
    if (pressed) {
      arbState = ARB_HOLDING;
      arbHoldStartMs = now;
      arbReleaseSinceMs = 0;
      digitalWrite(LED_PIN, HIGH);
      digitalWrite(BUILTIN_LED_PIN, HIGH);
      Serial.println("[RESET] BOOT pressed in 5s window -> hold 5s to confirm");
    } else if ((int32_t)(now - arbWindowDeadlineMs) >= 0) {
      arbState = ARB_TIMEOUT;
      strncpy(arbStatusMsg, "Timed out: BOOT button was not pressed within 5s.", sizeof(arbStatusMsg) - 1);
      arbStatusMsg[sizeof(arbStatusMsg) - 1] = '\0';
      digitalWrite(LED_PIN, LOW);
      digitalWrite(BUILTIN_LED_PIN, LOW);
    }
  } else if (arbState == ARB_HOLDING) {
    if (!pressed) {
      if (arbReleaseSinceMs == 0)
        arbReleaseSinceMs = now;
      if (now - arbReleaseSinceMs >= UPLOAD_FORGET_DEBOUNCE_MS) {
        arbState = ARB_RELEASED_EARLY;
        strncpy(arbStatusMsg, "Cancelled: BOOT button was released before 5s.", sizeof(arbStatusMsg) - 1);
        arbStatusMsg[sizeof(arbStatusMsg) - 1] = '\0';
        digitalWrite(LED_PIN, LOW);
        digitalWrite(BUILTIN_LED_PIN, LOW);
      }
    } else {
      arbReleaseSinceMs = 0;
      if (now - arbHoldStartMs >= BOOT_HOLD_RESET_MS) {
        digitalWrite(LED_PIN, LOW);
        digitalWrite(BUILTIN_LED_PIN, LOW);
        bootHoldSatisfied = true;
        bootHoldSatisfiedAt = now;
        arbState = ARB_READY;
        strncpy(arbStatusMsg, "BOOT hold verified!", sizeof(arbStatusMsg) - 1);
        arbStatusMsg[sizeof(arbStatusMsg) - 1] = '\0';
        Serial.println("[RESET] 5s BOOT hold verified");
      }
    }
  }

  if (uploadAuthMutex)
    xSemaphoreGive(uploadAuthMutex);
}

void handleSmallJsonBody(AsyncWebServerRequest *req, uint8_t *data, size_t len,
                         size_t index, size_t total) {
  if (index == 0) {
    SmallJsonBody *buf = new (std::nothrow) SmallJsonBody();
    req->_tempObject = buf;
    req->onDisconnect([req]() {
      if (req->_tempObject) {
        delete static_cast<SmallJsonBody *>(req->_tempObject);
        req->_tempObject = nullptr;
      }
    });
    if (buf && total > MAX_SMALL_JSON_BYTES) {
      buf->overflow = true;
    }
  }

  SmallJsonBody *buf = static_cast<SmallJsonBody *>(req->_tempObject);
  if (!buf || buf->overflow)
    return;

  if (buf->len + len > MAX_SMALL_JSON_BYTES) {
    buf->overflow = true;
    return;
  }

  memcpy(buf->data + buf->len, data, len);
  buf->len += len;
  buf->data[buf->len] = '\0';
}

void abortFsFileUploadIfOwner(AsyncWebServerRequest *req) {
  if (!fsMutex)
    return;
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    if (fsUploadSession.active && fsUploadSession.owner == req) {
      if (fsUploadSession.file)
        fsUploadSession.file.close();
      if (spiffsMounted && fsUploadSession.fileOpened && fsUploadSession.path[0] != '\0' &&
          SPIFFS.exists(fsUploadSession.path)) {
        SPIFFS.remove(fsUploadSession.path);
      }
      fsUploadSession.active = false;
      fsUploadSession.owner = nullptr;
      fsUploadSession.fileOpened = false;
    }
    xSemaphoreGive(fsMutex);
  }
}

void handleFsFileUploadChunk(AsyncWebServerRequest *req, const String &filename,
                             size_t index, uint8_t *data, size_t len, bool final) {
  if (!fsMutex)
    return;

  if (index == 0) {
    if (!isUploadRequestAuthorized(req))
      return;
    if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) != pdTRUE)
      return;

    if (fsUploadSession.active) {
      xSemaphoreGive(fsMutex);
      return;
    }

    fsUploadSession.active = true;
    fsUploadSession.owner = req;
    fsUploadSession.bytesWritten = 0;
    fsUploadSession.fileOpened = false;
    fsUploadSession.ok = false;
    fsUploadSession.path[0] = '\0';
    fsUploadSession.errorMsg[0] = '\0';

    req->onDisconnect([req]() {
      abortFsFileUploadIfOwner(req);
    });

    String cleanPath = sanitizeUploadPath(filename);
    if (!spiffsMounted) {
      strncpy(fsUploadSession.errorMsg, "SPIFFS not mounted", sizeof(fsUploadSession.errorMsg) - 1);
    } else if (ESP.getFreeHeap() < MIN_FREE_HEAP_FOR_UPLOAD) {
      strncpy(fsUploadSession.errorMsg, "Low memory - retry shortly", sizeof(fsUploadSession.errorMsg) - 1);
    } else if (cleanPath.isEmpty()) {
      strncpy(fsUploadSession.errorMsg, "Invalid or too-long filename (max 30 chars)", sizeof(fsUploadSession.errorMsg) - 1);
    } else {
      strncpy(fsUploadSession.path, cleanPath.c_str(), sizeof(fsUploadSession.path) - 1);
      if (SPIFFS.exists(fsUploadSession.path))
        SPIFFS.remove(fsUploadSession.path);
      fsUploadSession.file = SPIFFS.open(fsUploadSession.path, "w");
      if (!fsUploadSession.file) {
        strncpy(fsUploadSession.errorMsg, "Failed to create file in SPIFFS", sizeof(fsUploadSession.errorMsg) - 1);
      } else {
        fsUploadSession.fileOpened = true;
        fsUploadSession.ok = true;
      }
    }
    xSemaphoreGive(fsMutex);
  }

  if (len > 0) {
    if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      if (fsUploadSession.active && fsUploadSession.owner == req && fsUploadSession.ok && fsUploadSession.file) {
        size_t written = fsUploadSession.file.write(data, len);
        fsUploadSession.bytesWritten += written;
        if (written != len) {
          fsUploadSession.ok = false;
          strncpy(fsUploadSession.errorMsg, "Flash write failed (SPIFFS full)", sizeof(fsUploadSession.errorMsg) - 1);
        }
      }
      xSemaphoreGive(fsMutex);
    }
  }

  if (final) {
    if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      if (fsUploadSession.active && fsUploadSession.owner == req) {
        if (fsUploadSession.file) {
          fsUploadSession.file.flush();
          fsUploadSession.file.close();
        }
        if (!fsUploadSession.ok && fsUploadSession.fileOpened && fsUploadSession.path[0] != '\0' &&
            SPIFFS.exists(fsUploadSession.path)) {
          SPIFFS.remove(fsUploadSession.path);
        }
        Serial.printf("[UPLOAD] %s -> %s (%u B)\n",
                      fsUploadSession.ok ? "OK" : "FAIL",
                      fsUploadSession.path,
                      (unsigned)fsUploadSession.bytesWritten);
      }
      xSemaphoreGive(fsMutex);
    }
  }
}

void sendWebFile(AsyncWebServerRequest *request, const char *path, const char *contentType) {
  // MEMORY GUARD
  if (ESP.getFreeHeap() < 12000) {
    request->send(503, "text/plain", "Low memory");
    return;
  }

  String gzPath = String(path) + ".gz";
  bool noStore = String(contentType) == "text/html";

  if (SPIFFS.exists(gzPath)) {
    AsyncWebServerResponse *response = request->beginResponse(SPIFFS, gzPath, contentType);
    response->addHeader("Content-Encoding", "gzip");
    if (noStore)
      response->addHeader("Cache-Control", "no-store");
    request->send(response);
    return;
  }

  if (SPIFFS.exists(path)) {
    AsyncWebServerResponse *response = request->beginResponse(SPIFFS, path, contentType);
    if (noStore)
      response->addHeader("Cache-Control", "no-store");
    request->send(response);
    return;
  }

  if (strcmp(path, "/index.html") == 0) {
    Serial.println("[HTTP] /index.html missing -> redirecting to /upload");
    request->redirect("/upload");
    return;
  }

  request->send(404, "text/plain", "File not found (open /upload to add files)");
}

// WEB SERVER: ALL API ENDPOINTS
void setupWebServer() {
  static bool routesRegistered = false;
  if (routesRegistered) {
    if (!webServerRunning) {
      server.begin();
      webServerRunning = true;
      Serial.println("[SERVER] Web server restarted");
    }
    return;
  }
  routesRegistered = true;

  // CORS AND MEMORY CLOSE HEADERS
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Headers", "Content-Type, X-API-Key, X-Session-Token, X-Upload-Token");
  DefaultHeaders::Instance().addHeader("Connection", "close"); // FORCES BROWSERS TO RELEASE RAM INSTANTLY

  server.on("/ping", HTTP_GET, [](AsyncWebServerRequest *req) { req->send(200, "text/plain", "pong"); });
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) { sendWebFile(req, "/index.html", "text/html"); });
  server.on("/index.html", HTTP_GET, [](AsyncWebServerRequest *req) { sendWebFile(req, "/index.html", "text/html"); });
  server.on("/config.html", HTTP_GET, [](AsyncWebServerRequest *req) { sendWebFile(req, "/config.html", "text/html"); });
  server.on("/testAPI.html", HTTP_GET, [](AsyncWebServerRequest *req) { sendWebFile(req, "/testAPI.html", "text/html"); });
  server.on("/index.svg", HTTP_GET, [](AsyncWebServerRequest *req) { sendWebFile(req, "/index.svg", "image/svg+xml"); });
  server.on("/settings.svg", HTTP_GET, [](AsyncWebServerRequest *req) { sendWebFile(req, "/settings.svg", "image/svg+xml"); });
  server.on("/testAPI.svg", HTTP_GET, [](AsyncWebServerRequest *req) { sendWebFile(req, "/testAPI.svg", "image/svg+xml"); });

  // --- Built-in Flash Uploader Page (/upload) ---
  server.on("/upload", HTTP_GET, [](AsyncWebServerRequest *req) {
    size_t totalLen = sizeof(UPLOAD_HTML) - 1;
    AsyncWebServerResponse *res = req->beginChunkedResponse(
        "text/html",
        [totalLen](uint8_t *buffer, size_t maxLen, size_t index) -> size_t {
          if (index >= totalLen)
            return 0;
          size_t toCopy = totalLen - index;
          if (toCopy > maxLen)
            toCopy = maxLen;
          memcpy_P(buffer, UPLOAD_HTML + index, toCopy);
          return toCopy;
        });
    res->addHeader("Cache-Control", "no-store");
    req->send(res);
  });

  // --- GET /api/upload-auth/status ---
  server.on("/api/upload-auth/status", HTTP_GET, [](AsyncWebServerRequest *req) {
    JsonDocument d;
    if (uploadAuthMutex && xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      d["locked"] = uploadAuthLocked;
      d["failedAttempts"] = uploadAuthFailedAttempts;
      d["remainingAttempts"] = (uploadAuthFailedAttempts >= UPLOAD_AUTH_MAX_ATTEMPTS)
                                   ? 0
                                   : (UPLOAD_AUTH_MAX_ATTEMPTS - uploadAuthFailedAttempts);
      xSemaphoreGive(uploadAuthMutex);
    }
    AsyncResponseStream *res = req->beginResponseStream("application/json");
    res->addHeader("Cache-Control", "no-store");
    serializeJson(d, *res);
    req->send(res);
  });

  // --- POST /api/upload-auth/login (Max 3 failed attempts -> locked until hardware restart) ---
  server.on(
      "/api/upload-auth/login", HTTP_POST,
      [](AsyncWebServerRequest *req) {
        SmallJsonBody *buf = static_cast<SmallJsonBody *>(req->_tempObject);
        String user, pass;
        if (buf && !buf->overflow && buf->len > 0) {
          JsonDocument in;
          if (!deserializeJson(in, buf->data)) {
            user = String(in["username"] | "");
            pass = String(in["password"] | "");
            user.trim();
          }
        }
        if (buf) {
          delete buf;
          req->_tempObject = nullptr;
        }

        bool alreadyLocked = false;
        if (uploadAuthMutex && xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
          alreadyLocked = uploadAuthLocked;
          xSemaphoreGive(uploadAuthMutex);
        }
        if (alreadyLocked) {
          req->send(423, "application/json",
                    "{\"ok\":false,\"locked\":true,\"remainingAttempts\":0,"
                    "\"error\":\"Locked after 3 failed attempts. Fresh hardware restart required.\"}");
          return;
        }

        bool valid = verifyUploadAdminCredentials(user, pass);

        JsonDocument out;
        int httpCode = 401;
        if (uploadAuthMutex && xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(300)) == pdTRUE) {
          if (valid) {
            uploadAuthFailedAttempts = 0;
            IPAddress ip = req->client() ? req->client()->remoteIP() : IPAddress(0, 0, 0, 0);
            generateUploadSessionToken(ip);
            out["ok"] = true;
            out["token"] = (const char *)uploadSessionToken;
            httpCode = 200;
          } else {
            if (uploadAuthFailedAttempts < UPLOAD_AUTH_MAX_ATTEMPTS)
              uploadAuthFailedAttempts++;
            if (uploadAuthFailedAttempts >= UPLOAD_AUTH_MAX_ATTEMPTS) {
              uploadAuthLocked = true;
              invalidateUploadSession();
            }
            uint8_t rem = (uploadAuthFailedAttempts >= UPLOAD_AUTH_MAX_ATTEMPTS)
                              ? 0
                              : (UPLOAD_AUTH_MAX_ATTEMPTS - uploadAuthFailedAttempts);
            out["ok"] = false;
            out["locked"] = uploadAuthLocked;
            out["remainingAttempts"] = rem;
            out["error"] = uploadAuthLocked
                               ? "Maximum attempts reached. Restart required."
                               : "Invalid admin username or password";
            httpCode = uploadAuthLocked ? 423 : 401;
          }
          xSemaphoreGive(uploadAuthMutex);
        }

        AsyncResponseStream *res = req->beginResponseStream("application/json");
        res->setCode(httpCode);
        res->addHeader("Cache-Control", "no-store");
        serializeJson(out, *res);
        req->send(res);
      },
      nullptr, handleSmallJsonBody);

  // --- POST /api/upload-auth/logout ---
  server.on("/api/upload-auth/logout", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (isUploadRequestAuthorized(req) && uploadAuthMutex &&
        xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      invalidateUploadSession();
      xSemaphoreGive(uploadAuthMutex);
    }
    req->send(200, "application/json", "{\"ok\":true}");
  });

  // --- POST /api/upload-auth/forget/start (5s press window + 10s hold) ---
  server.on("/api/upload-auth/forget/start", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (!uploadAuthMutex || xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(200)) != pdTRUE) {
      req->send(503, "application/json", "{\"ok\":false,\"error\":\"Busy\"}");
      return;
    }
    ufState = UF_WAIT_PRESS;
    ufWindowDeadlineMs = millis() + UPLOAD_FORGET_PRESS_WINDOW_MS;
    ufHoldStartMs = 0;
    ufReleaseSinceMs = 0;
    ufStatusMsg[0] = '\0';
    xSemaphoreGive(uploadAuthMutex);
    req->send(200, "application/json", "{\"ok\":true,\"pressWindowMs\":5000,\"holdMs\":10000}");
  });

  // --- GET /api/upload-auth/forget/status ---
  server.on("/api/upload-auth/forget/status", HTTP_GET, [](AsyncWebServerRequest *req) {
    JsonDocument d;
    unsigned long now = millis();
    if (uploadAuthMutex && xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      switch (ufState) {
      case UF_WAIT_PRESS:
        d["state"] = "wait_press";
        d["remainingMs"] = ((int32_t)(ufWindowDeadlineMs - now) > 0) ? (uint32_t)(ufWindowDeadlineMs - now) : 0;
        break;
      case UF_HOLDING:
        d["state"] = "holding";
        d["heldMs"] = (uint32_t)(now - ufHoldStartMs);
        break;
      case UF_DONE:
        d["state"] = "done";
        d["message"] = (const char *)ufStatusMsg;
        break;
      case UF_TIMEOUT:
        d["state"] = "timeout";
        d["message"] = (const char *)ufStatusMsg;
        break;
      case UF_RELEASED_EARLY:
        d["state"] = "released_early";
        d["message"] = (const char *)ufStatusMsg;
        break;
      default:
        d["state"] = "idle";
        break;
      }
      xSemaphoreGive(uploadAuthMutex);
    }
    AsyncResponseStream *res = req->beginResponseStream("application/json");
    res->addHeader("Cache-Control", "no-store");
    serializeJson(d, *res);
    req->send(res);
  });

  // --- POST /api/upload-auth/forget/cancel (Stops active 5s+10s forget flow) ---
  server.on("/api/upload-auth/forget/cancel", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (uploadAuthMutex && xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      ufState = UF_IDLE;
      ufWindowDeadlineMs = 0;
      ufHoldStartMs = 0;
      ufReleaseSinceMs = 0;
      ufStatusMsg[0] = '\0';
      xSemaphoreGive(uploadAuthMutex);
    }
    digitalWrite(LED_PIN, LOW);
    digitalWrite(BUILTIN_LED_PIN, LOW);
    req->send(200, "application/json", "{\"ok\":true}");
  });

  // --- POST /api/fs/reboot (Authenticated reboot from /upload) ---
  server.on("/api/fs/reboot", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (!isUploadRequestAuthorized(req)) {
      req->send(401, "application/json", "{\"ok\":false,\"error\":\"Unauthorized\"}");
      return;
    }
    req->send(200, "application/json", "{\"ok\":true,\"msg\":\"Restarting...\"}");
    restartFlag = true;
    restartAt = millis() + 600;
  });

  // --- GET /api/fs/list (Lists SPIFFS storage & files for /upload) ---
  server.on("/api/fs/list", HTTP_GET, [](AsyncWebServerRequest *req) {
    if (!isUploadRequestAuthorized(req)) {
      req->send(401, "application/json", "{\"ok\":false,\"error\":\"Unauthorized\"}");
      return;
    }
    JsonDocument doc;
    uint64_t totalB = spiffsMounted ? (uint64_t)SPIFFS.totalBytes() : 0;
    uint64_t usedB = spiffsMounted ? (uint64_t)SPIFFS.usedBytes() : 0;
    doc["board"] = "ESP32-Dev";
    doc["fsType"] = spiffsMounted ? "SPIFFS" : "UNMOUNTED";
    doc["usedBytes"] = usedB;
    doc["totalBytes"] = totalB;
    doc["freeBytes"] = (totalB > usedB) ? (totalB - usedB) : 0;
    doc["freeHeap"] = ESP.getFreeHeap();

    JsonArray arr = doc["files"].to<JsonArray>();
    if (spiffsMounted && fsMutex && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      File root = SPIFFS.open("/");
      if (root) {
        for (File f = root.openNextFile(); f; f = root.openNextFile()) {
          if (f.isDirectory())
            continue;
          String name = String(f.name());
          if (!name.startsWith("/"))
            name = String("/") + name;
          JsonObject item = arr.add<JsonObject>();
          item["name"] = name;
          item["size"] = (uint32_t)f.size();
        }
        root.close();
      }
      xSemaphoreGive(fsMutex);
    }

    AsyncResponseStream *res = req->beginResponseStream("application/json");
    res->addHeader("Cache-Control", "no-store");
    serializeJson(doc, *res);
    req->send(res);
  });

  // --- POST /api/fs/upload (Streams uploaded files straight into SPIFFS) ---
  server.on(
      "/api/fs/upload", HTTP_POST,
      [](AsyncWebServerRequest *req) {
        if (!isUploadRequestAuthorized(req)) {
          req->send(401, "application/json", "{\"ok\":false,\"error\":\"Unauthorized\"}");
          return;
        }
        bool ok = false;
        size_t bytes = 0;
        String path;
        String err;

        if (fsMutex && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
          if (fsUploadSession.active && fsUploadSession.owner == req) {
            if (fsUploadSession.file) {
              fsUploadSession.file.flush();
              fsUploadSession.file.close();
            }
            ok = fsUploadSession.ok;
            bytes = fsUploadSession.bytesWritten;
            path = fsUploadSession.path;
            err = fsUploadSession.errorMsg;
            fsUploadSession.active = false;
            fsUploadSession.owner = nullptr;
            fsUploadSession.fileOpened = false;
          } else {
            err = "No file received or uploader busy";
          }
          xSemaphoreGive(fsMutex);
        } else {
          err = "Storage busy";
        }

        JsonDocument out;
        out["ok"] = ok;
        if (ok) {
          out["path"] = path;
          out["bytes"] = (uint32_t)bytes;
          notifyStorage();
        } else {
          out["error"] = err.isEmpty() ? "Upload failed" : err;
        }

        AsyncResponseStream *res = req->beginResponseStream("application/json");
        res->setCode(ok ? 200 : 500);
        res->addHeader("Cache-Control", "no-store");
        serializeJson(out, *res);
        req->send(res);
      },
      handleFsFileUploadChunk);

  // --- POST /api/fs/delete?path=/filename ---
  server.on("/api/fs/delete", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (!isUploadRequestAuthorized(req)) {
      req->send(401, "application/json", "{\"ok\":false,\"error\":\"Unauthorized\"}");
      return;
    }
    if (!spiffsMounted || !req->hasParam("path")) {
      req->send(400, "application/json", "{\"ok\":false,\"error\":\"Missing path\"}");
      return;
    }
    String p = sanitizeUploadPath(req->getParam("path")->value());
    if (p.isEmpty()) {
      req->send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid path\"}");
      return;
    }

    bool removed = false;
    if (fsMutex && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      if (SPIFFS.exists(p.c_str())) {
        removed = SPIFFS.remove(p.c_str());
      }
      xSemaphoreGive(fsMutex);
    }

    if (removed) {
      notifyStorage();
      req->send(200, "application/json", "{\"ok\":true}");
    } else {
      req->send(404, "application/json", "{\"ok\":false,\"error\":\"File not found\"}");
    }
  });

  server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest *req) {
    JsonDocument d;

    d["timeSynced"] = timeSynced;
    d["ahtOk"] = ahtOk;
    d["locOk"] = locOk;
    d["wifiOk"] = (WiFi.status() == WL_CONNECTED);
    d["mac"] = WiFi.macAddress();
    d["showTemp"] = showTemp;
    d["showHumid"] = showHumid;
    d["tempPrec"] = tempPrecision;
    d["humidPrec"] = humidPrecision;

    if (ahtOk) {
      d["temp"] = currentTemp;
      d["humid"] = currentHumid;
    }

    if (locOk && timeSynced) {
      calcSunriseSunset();
    }
    bool hasSunValues = lastCalcDay >= 0 && srMin >= 0 && srMin <= 1439 && ssMin >= 0 && ssMin <= 1439;
    d["sunReady"] = hasSunValues;
    d["sunrise"] = hasSunValues ? formatClockFromMinutes(srMin) : "";
    d["sunset"] = hasSunValues ? formatClockFromMinutes(ssMin) : "";

    AsyncResponseStream *response = req->beginResponseStream("application/json");
    serializeJson(d, *response);
    req->send(response);
  });

  server.on("/api/dashboard", HTTP_GET, [](AsyncWebServerRequest *req) {
    JsonDocument d;
    d["timeSynced"] = timeSynced;
    d["timeFormat"] = timeFormat;
    d["loginEnabled"] = loginEnabled;
    d["loginMode"] = loginMode;
    d["verifyEnabled"] = verifyEnabled;
    d["ahtOk"] = ahtOk;
    d["showTemp"] = showTemp;
    d["showHumid"] = showHumid;
    d["tempPrec"] = tempPrecision;
    d["humidPrec"] = humidPrecision;
    if (ahtOk) {
      d["temp"] = currentTemp;
      d["humid"] = currentHumid;
    }

    JsonArray na = d["names"].to<JsonArray>();
    JsonArray ic = d["icons"].to<JsonArray>();
    JsonArray st = d["states"].to<JsonArray>();
    JsonArray fTimer = d["hasTimer"].to<JsonArray>();
    JsonArray fSched = d["hasSched"].to<JsonArray>();
    JsonArray fFuture = d["hasFuture"].to<JsonArray>();
    JsonArray fSensor = d["hasSensor"].to<JsonArray>();

    Preferences pSched, pFuture, pSensor;
    pSched.begin("sched", true);
    pFuture.begin("fsched", true);
    pSensor.begin("sensor", true);

    auto hasEnabledEntry = [](const String &raw) {
      JsonDocument doc;
      if (deserializeJson(doc, raw) || !doc.is<JsonArray>())
        return false;
      for (JsonObject o : doc.as<JsonArray>()) {
        if (o["enabled"].as<bool>())
          return true;
      }
      return false;
    };
    auto isSensorOn = [](const String &raw) {
      if (raw.isEmpty())
        return false;
      JsonDocument doc;
      if (!parseSensorRulesArray(raw, doc))
        return false;
      for (JsonObject o : doc.as<JsonArray>()) {
        if (o["enabled"].as<bool>())
          return true;
      }
      return false;
    };

    for (int i = 0; i < NUM_SWITCHES; i++) {
      na.add(swName[i]);
      ic.add(swIcon[i]);
      st.add(readSwState(i));
      fTimer.add(swTimers[i].active);
      fSched.add(hasEnabledEntry(pSched.getString(("s" + String(i)).c_str(), "[]")));
      fFuture.add(hasEnabledEntry(pFuture.getString(("f" + String(i)).c_str(), "[]")));
      bool sens = isSensorOn(pSensor.getString(("t" + String(i)).c_str(), "")) ||
                  isSensorOn(pSensor.getString(("h" + String(i)).c_str(), "")) ||
                  isSensorOn(pSensor.getString(("x" + String(i)).c_str(), ""));
      fSensor.add(sens);
    }
    pSched.end();
    pFuture.end();
    pSensor.end();

    AsyncResponseStream *response = req->beginResponseStream("application/json");
    serializeJson(d, *response);
    req->send(response);
  });

  server.on("/api/login", HTTP_POST, [](AsyncWebServerRequest *req) {
    updateLockoutState();
    if (isLockedOut) {
      sendAuthFailureResponse(req, "Device is locked");
      return;
    }

    if (!req->hasParam("user", true) || !req->hasParam("pass", true)) {
      req->send(400, "application/json", "{\"error\":\"Missing credentials\"}");
      return;
    }
    String u = req->getParam("user", true)->value();
    String p = req->getParam("pass", true)->value();
    bool reqAdmin = req->hasParam("requireAdmin", true) && req->getParam("requireAdmin", true)->value() == "true";
    String role;
    bool valid = verifyLogin(u, p, role);
    if (!valid) {
      initDefaultUser();
      valid = verifyLogin(u, p, role);
    }

    if (valid && (!reqAdmin || role == "admin")) {
      registerAuthAttempt(true);
      req->send(200, "application/json",
                "{\"ok\":true,\"role\":\"" + role + "\",\"token\":\"" + webSessionToken + "\",\"failedAttempts\":0,\"maxAttempts\":" + String(maxLoginAttempts) + ",\"locked\":false}");
    } else {
      registerAuthAttempt(false);
      sendAuthFailureResponse(req, reqAdmin ? "Admin verification failed" : "Invalid credentials");
    }
  });

  server.on("/api/switches", HTTP_GET, [](AsyncWebServerRequest *req) {
    JsonDocument d;
    JsonArray na = d["names"].to<JsonArray>();
    JsonArray ic = d["icons"].to<JsonArray>();
    JsonArray st = d["states"].to<JsonArray>();
    JsonArray rl = d["relays"].to<JsonArray>();
    JsonArray md = d["modes"].to<JsonArray>();
    for (int i = 0; i < NUM_SWITCHES; i++) {
      na.add(swName[i]);
      ic.add(swIcon[i]);
      st.add(readSwState(i));
      if (relayMode[i] == RELAY_MODE_ON)
        rl.add("on");
      else if (relayMode[i] == RELAY_MODE_REMEMBER)
        rl.add("remember");
      else
        rl.add("off");

      md.add(swActionMode[i] == SW_ACTION_SYNC ? "sync" : "toggle");
    }
    // DIRECT ASYNC STREAM
    AsyncResponseStream *response = req->beginResponseStream("application/json");
    serializeJson(d, *response);
    req->send(response);
  });

  server.on("/api/switch/toggle", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (!requireSwitchControlAuth(req))
      return;
    if (!req->hasParam("index", true)) {
      req->send(400, "application/json", "{\"error\":\"Missing index\"}");
      return;
    }
    int idx = req->getParam("index", true)->value().toInt();
    if (idx < 0 || idx >= NUM_SWITCHES) {
      req->send(400, "application/json", "{\"error\":\"Invalid switch index\"}");
      return;
    }

    bool st = false;
    bool statusOnly = false;
    if (req->hasParam("state", true)) {
      String stVal = req->getParam("state", true)->value();
      stVal.trim();
      stVal.toLowerCase();
      if (stVal == "status") {
        st = readSwState(idx);
        statusOnly = true;
      } else if (stVal == "toggle") {
        st = !readSwState(idx);
      } else {
        st = (stVal == "true" || stVal == "1" || stVal == "on");
      }
    } else {
      st = !readSwState(idx); // Default to toggle if state is omitted
    }

    if (!statusOnly) {
      setRelayState(idx, st, "api");
    }
    bool actualState = readSwState(idx);
    bool blocked = (!statusOnly && !forcefulToggling && hasActiveAutomation(idx) && actualState != st);
    req->send(200, "application/json",
              "{\"ok\":true,\"blocked\":" + String(blocked ? "true" : "false") +
                  ",\"index\":" + String(idx) +
                  ",\"state\":" + String(actualState ? "true" : "false") + "}");
  });

  server.on("/api/switches/names", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (!requireSwitchControlAuth(req))
      return;
    prefs.begin("sw", false);
    for (int i = 0; i < NUM_SWITCHES; i++) {
      String k = "name" + String(i);
      if (req->hasParam(k, true)) {
        swName[i] = req->getParam(k, true)->value();
        prefs.putString(("n" + String(i)).c_str(), swName[i]);
      }
    }
    prefs.end();
    notifyStorage();
    req->send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/switches/icons", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (!requireSwitchControlAuth(req))
      return;
    prefs.begin("sw", false);
    for (int i = 0; i < NUM_SWITCHES; i++) {
      String k = "icon" + String(i);
      if (req->hasParam(k, true)) {
        swIcon[i] = req->getParam(k, true)->value();
        prefs.putString(("i" + String(i)).c_str(), swIcon[i]);
      }
    }
    prefs.end();
    notifyStorage();
    req->send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/switches/relay", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (!requireUserVerification(req))
      return;
    Preferences localPrefs;
    localPrefs.begin("sw", false);
    for (int i = 0; i < NUM_SWITCHES; i++) {
      String k = "relay" + String(i);
      if (req->hasParam(k, true)) {
        String modeStr = req->getParam(k, true)->value();
        localPrefs.putString(("r" + String(i)).c_str(), modeStr);
        if (modeStr == "on") {
          relayMode[i] = RELAY_MODE_ON;
        } else if (modeStr == "remember") {
          relayMode[i] = RELAY_MODE_REMEMBER;
          // Immediately persist the current ON/OFF state so power loss remembers it
          localPrefs.putBool(("l" + String(i)).c_str(), readSwState(i));
          nvsRelayDirty[i] = false;
        } else {
          relayMode[i] = RELAY_MODE_OFF;
        }
      }

      String mk = "mode" + String(i);
      if (req->hasParam(mk, true)) {
        String actStr = req->getParam(mk, true)->value();
        actStr.trim();
        actStr.toLowerCase();
        if (actStr == "sync") {
          swActionMode[i] = SW_ACTION_SYNC;
          localPrefs.putString(("m" + String(i)).c_str(), "sync");
        } else {
          swActionMode[i] = SW_ACTION_TOGGLE;
          localPrefs.putString(("m" + String(i)).c_str(), "toggle");
        }
      }
    }
    localPrefs.end();
    notifyStorage();
    req->send(200, "application/json", "{\"ok\":true}");
  });

  uint32_t heapAfterCoreRoutes = ESP.getFreeHeap();
  if (heapAfterCoreRoutes < MIN_FREE_HEAP_FOR_EXTENDED_ROUTES) {
    coreRoutesOnly = true;
  } else {
    coreRoutesOnly = false;

    server.on("/api/timer/set", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireUserVerification(req))
        return;
      if (!req->hasParam("sw", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing sw\"}");
        return;
      }
      int sw = req->getParam("sw", true)->value().toInt();
      int h = req->hasParam("h", true) ? req->getParam("h", true)->value().toInt() : 0;
      int m = req->hasParam("m", true) ? req->getParam("m", true)->value().toInt() : 0;
      int s = req->hasParam("s", true) ? req->getParam("s", true)->value().toInt() : 0;
      String act = req->hasParam("action", true) ? req->getParam("action", true)->value() : "off";
      unsigned long dur = (h * 3600UL + m * 60UL + s) * 1000UL;
      if (dur == 0 || sw < 0 || sw >= NUM_SWITCHES) {
        req->send(400, "application/json", "{\"error\":\"Invalid\"}");
        return;
      }
      if (lockSwState()) {
        swTimers[sw].active = true;
        swTimers[sw].paused = false;
        swTimers[sw].remainingMs = dur;
        swTimers[sw].endMs = millis() + dur;
        swTimers[sw].targetState = (act == "on");
        pendingTimerEvents[sw].pending = false;
        unlockSwState();
      }
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/timers", HTTP_GET, [](AsyncWebServerRequest *req) {
      int filterSw = -1;
      if (req->hasParam("sw")) {
        filterSw = req->getParam("sw")->value().toInt();
        if (filterSw < 0 || filterSw >= NUM_SWITCHES) {
          req->send(400, "application/json", "{\"error\":\"Invalid switch\"}");
          return;
        }
      }

      SwTimer timersSnap[NUM_SWITCHES];
      if (lockSwState()) {
        memcpy(timersSnap, swTimers, sizeof(timersSnap));
        unlockSwState();
      }

      JsonDocument d;
      JsonArray timers = d.to<JsonArray>();
      unsigned long nowMs = millis();

      for (int i = 0; i < NUM_SWITCHES; i++) {
        if (filterSw >= 0 && i != filterSw)
          continue;
        if (!timersSnap[i].active)
          continue;

        unsigned long remainingMs = 0;
        if (timersSnap[i].paused) {
          remainingMs = timersSnap[i].remainingMs;
        } else {
          int32_t diff = (int32_t)(timersSnap[i].endMs - nowMs);
          remainingMs = diff > 0 ? (unsigned long)diff : 0;
        }

        if (remainingMs == 0)
          continue;

        JsonObject timer = timers.createNestedObject();
        timer["sw"] = i;
        timer["action"] = timersSnap[i].targetState ? "on" : "off";
        timer["remainingMs"] = remainingMs;
        timer["remainingSec"] = (remainingMs + 999) / 1000;
        timer["paused"] = timersSnap[i].paused;
      }

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/timer/pause", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireUserVerification(req))
        return;
      if (!req->hasParam("sw", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing sw\"}");
        return;
      }
      int sw = req->getParam("sw", true)->value().toInt();
      if (sw < 0 || sw >= NUM_SWITCHES) {
        req->send(400, "application/json", "{\"error\":\"Invalid switch\"}");
        return;
      }

      bool isActive = false;
      bool isPaused = false;
      unsigned long remMs = 0;
      bool expiredNow = false;

      if (lockSwState()) {
        isActive = swTimers[sw].active;
        if (isActive) {
          if (!swTimers[sw].paused) {
            int32_t diff = (int32_t)(swTimers[sw].endMs - millis());
            if (diff <= 0) {
              expiredNow = true;
            } else {
              swTimers[sw].remainingMs = (unsigned long)diff;
              swTimers[sw].paused = true;
            }
          }
          isPaused = swTimers[sw].paused;
          remMs = swTimers[sw].remainingMs;
        }
        unlockSwState();
      }

      if (!isActive) {
        req->send(404, "application/json", "{\"error\":\"Timer not found\"}");
        return;
      }
      if (expiredNow) {
        req->send(200, "application/json", "{\"ok\":true,\"active\":false,\"paused\":false,\"remainingSec\":0}");
        return;
      }

      JsonDocument d;
      d["ok"] = true;
      d["active"] = isActive;
      d["paused"] = isPaused;
      d["remainingSec"] = (remMs + 999) / 1000;

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/timer/resume", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireUserVerification(req))
        return;
      if (!req->hasParam("sw", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing sw\"}");
        return;
      }
      int sw = req->getParam("sw", true)->value().toInt();
      if (sw < 0 || sw >= NUM_SWITCHES) {
        req->send(400, "application/json", "{\"error\":\"Invalid switch\"}");
        return;
      }

      bool isActive = false;
      bool isPaused = false;
      unsigned long remMs = 0;

      if (lockSwState()) {
        isActive = swTimers[sw].active;
        if (isActive && swTimers[sw].paused) {
          if (swTimers[sw].remainingMs == 0) {
            swTimers[sw].active = false;
            swTimers[sw].paused = false;
            swTimers[sw].endMs = 0;
            isActive = false;
          } else {
            swTimers[sw].endMs = millis() + swTimers[sw].remainingMs;
            swTimers[sw].paused = false;
          }
        }
        if (isActive) {
          isPaused = swTimers[sw].paused;
          remMs = swTimers[sw].remainingMs;
        }
        unlockSwState();
      }

      if (!isActive) {
        req->send(404, "application/json", "{\"error\":\"Timer not found\"}");
        return;
      }

      JsonDocument d;
      d["ok"] = true;
      d["active"] = isActive;
      d["paused"] = isPaused;
      d["remainingSec"] = (remMs + 999) / 1000;

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/timer/clear", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireUserVerification(req))
        return;
      if (req->hasParam("sw", true)) {
        int sw = req->getParam("sw", true)->value().toInt();
        if (sw >= 0 && sw < NUM_SWITCHES && lockSwState()) {
          swTimers[sw].active = false;
          swTimers[sw].paused = false;
          swTimers[sw].endMs = 0;
          swTimers[sw].remainingMs = 0;
          pendingTimerEvents[sw].pending = false;
          unlockSwState();
        }
      }
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/schedules", HTTP_GET, [](AsyncWebServerRequest *req) {
      int sw = req->hasParam("sw") ? req->getParam("sw")->value().toInt() : 0;
      prefs.begin("sched", true);
      String j = prefs.getString(("s" + String(sw)).c_str(), "[]");
      prefs.end();
      req->send(200, "application/json", j);
    });

    server.on("/api/schedules", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireUserVerification(req))
        return;
      if (!req->hasParam("sw", true) || !req->hasParam("data", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing params\"}");
        return;
      }
      if (!timeSynced) {
        req->send(400, "application/json", "{\"error\":\"Update time first\"}");
        return;
      }
      int sw = req->getParam("sw", true)->value().toInt();
      String data = req->getParam("data", true)->value();
      String error;
      if (sw < 0 || sw >= NUM_SWITCHES) {
        req->send(400, "application/json", "{\"error\":\"Invalid switch\"}");
        return;
      }
      if (!validateRecurringSchedulesData(data, error)) {
        req->send(400, "application/json", String("{\"error\":\"") + error + "\"}");
        return;
      }
      prefs.begin("sched", false);
      prefs.putString(("s" + String(sw)).c_str(), data);
      prefs.end();
      notifyStorage();
      refreshAutomationEnabledFlags(sw);
      invalidateAutomationEvaluation(sw, AUTOMATION_SCHEDULE, true);
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/fschedules", HTTP_GET, [](AsyncWebServerRequest *req) {
      int sw = req->hasParam("sw") ? req->getParam("sw")->value().toInt() : 0;
      prefs.begin("fsched", true);
      String j = prefs.getString(("f" + String(sw)).c_str(), "[]");
      prefs.end();
      req->send(200, "application/json", j);
    });

    server.on("/api/fschedules", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireUserVerification(req))
        return;
      if (!req->hasParam("sw", true) || !req->hasParam("data", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing params\"}");
        return;
      }
      if (!timeSynced) {
        req->send(400, "application/json", "{\"error\":\"Update time first\"}");
        return;
      }
      int sw = req->getParam("sw", true)->value().toInt();
      String data = req->getParam("data", true)->value();
      String error;
      if (sw < 0 || sw >= NUM_SWITCHES) {
        req->send(400, "application/json", "{\"error\":\"Invalid switch\"}");
        return;
      }
      if (!validateFutureSchedulesData(data, error)) {
        req->send(400, "application/json", String("{\"error\":\"") + error + "\"}");
        return;
      }
      prefs.begin("fsched", false);
      prefs.putString(("f" + String(sw)).c_str(), data);
      prefs.end();
      notifyStorage();
      refreshAutomationEnabledFlags(sw);
      invalidateAutomationEvaluation(sw, AUTOMATION_FUTURE_SCHEDULE, true);
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/sensor/temp", HTTP_GET, [](AsyncWebServerRequest *req) {
      int sw = req->hasParam("sw") ? req->getParam("sw")->value().toInt() : 0;
      prefs.begin("sensor", true);
      String raw = prefs.getString(("t" + String(sw)).c_str(), "[]");
      prefs.end();
      JsonDocument doc;
      parseSensorRulesArray(raw, doc);
      AsyncResponseStream *res = req->beginResponseStream("application/json");
      serializeJson(doc, *res);
      req->send(res);
    });

    server.on("/api/sensor/temp", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireUserVerification(req))
        return;
      if (!req->hasParam("sw", true) || !req->hasParam("data", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing sw or data\"}");
        return;
      }
      if (!ahtOk) {
        req->send(400, "application/json", "{\"error\":\"AHT10 sensor not initialized\"}");
        return;
      }
      int sw = req->getParam("sw", true)->value().toInt();
      if (sw < 0 || sw >= NUM_SWITCHES) {
        req->send(400, "application/json", "{\"error\":\"Invalid switch\"}");
        return;
      }
      String data = req->getParam("data", true)->value();
      String err;
      if (!validateNumericSensorRulesData(data, false, err)) {
        req->send(400, "application/json", "{\"error\":\"" + err + "\"}");
        return;
      }
      prefs.begin("sensor", false);
      size_t written = prefs.putString(("t" + String(sw)).c_str(), data);
      prefs.end();
      if (written == 0 && data.length() > 0) {
        req->send(507, "application/json", "{\"error\":\"NVS storage limit reached for this switch\"}");
        return;
      }
      notifyStorage();
      refreshAutomationEnabledFlags(sw);
      invalidateAutomationEvaluation(sw, AUTOMATION_TEMPERATURE, true);
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/sensor/humid", HTTP_GET, [](AsyncWebServerRequest *req) {
      int sw = req->hasParam("sw") ? req->getParam("sw")->value().toInt() : 0;
      prefs.begin("sensor", true);
      String raw = prefs.getString(("h" + String(sw)).c_str(), "[]");
      prefs.end();
      JsonDocument doc;
      parseSensorRulesArray(raw, doc);
      AsyncResponseStream *res = req->beginResponseStream("application/json");
      serializeJson(doc, *res);
      req->send(res);
    });

    server.on("/api/sensor/humid", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireUserVerification(req))
        return;
      if (!req->hasParam("sw", true) || !req->hasParam("data", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing sw or data\"}");
        return;
      }
      if (!ahtOk) {
        req->send(400, "application/json", "{\"error\":\"AHT10 sensor not initialized\"}");
        return;
      }
      int sw = req->getParam("sw", true)->value().toInt();
      if (sw < 0 || sw >= NUM_SWITCHES) {
        req->send(400, "application/json", "{\"error\":\"Invalid switch\"}");
        return;
      }
      String data = req->getParam("data", true)->value();
      String err;
      if (!validateNumericSensorRulesData(data, true, err)) {
        req->send(400, "application/json", "{\"error\":\"" + err + "\"}");
        return;
      }
      prefs.begin("sensor", false);
      size_t written = prefs.putString(("h" + String(sw)).c_str(), data);
      prefs.end();
      if (written == 0 && data.length() > 0) {
        req->send(507, "application/json", "{\"error\":\"NVS storage limit reached for this switch\"}");
        return;
      }
      notifyStorage();
      refreshAutomationEnabledFlags(sw);
      invalidateAutomationEvaluation(sw, AUTOMATION_HUMIDITY, true);
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/sensor/sun", HTTP_GET, [](AsyncWebServerRequest *req) {
      int sw = req->hasParam("sw") ? req->getParam("sw")->value().toInt() : 0;
      prefs.begin("sensor", true);
      String raw = prefs.getString(("x" + String(sw)).c_str(), "[]");
      prefs.end();
      JsonDocument doc;
      parseSensorRulesArray(raw, doc);
      AsyncResponseStream *res = req->beginResponseStream("application/json");
      serializeJson(doc, *res);
      req->send(res);
    });

    server.on("/api/sensor/sun", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireUserVerification(req))
        return;
      if (!req->hasParam("sw", true) || !req->hasParam("data", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing sw or data\"}");
        return;
      }
      if (!locOk) {
        req->send(400, "application/json", "{\"error\":\"Latitude/Longitude not configured\"}");
        return;
      }
      if (!timeSynced) {
        req->send(400, "application/json", "{\"error\":\"Update time first\"}");
        return;
      }
      int sw = req->getParam("sw", true)->value().toInt();
      if (sw < 0 || sw >= NUM_SWITCHES) {
        req->send(400, "application/json", "{\"error\":\"Invalid switch\"}");
        return;
      }
      String data = req->getParam("data", true)->value();
      String err;
      if (!validateSunRulesData(data, err)) {
        req->send(400, "application/json", "{\"error\":\"" + err + "\"}");
        return;
      }
      prefs.begin("sensor", false);
      size_t written = prefs.putString(("x" + String(sw)).c_str(), data);
      prefs.end();
      if (written == 0 && data.length() > 0) {
        req->send(507, "application/json", "{\"error\":\"NVS storage limit reached for this switch\"}");
        return;
      }
      notifyStorage();
      refreshAutomationEnabledFlags(sw);
      invalidateAutomationEvaluation(sw, AUTOMATION_SUN, true);
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/sensor/clear", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireUserVerification(req))
        return;
      if (!req->hasParam("sw", true) || !req->hasParam("type", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing params\"}");
        return;
      }
      int sw = req->getParam("sw", true)->value().toInt();
      if (sw < 0 || sw >= NUM_SWITCHES) {
        req->send(400, "application/json", "{\"error\":\"Invalid switch\"}");
        return;
      }

      String type = req->getParam("type", true)->value();
      type.trim();
      type.toLowerCase();

      char prefix = 0;
      if (type == "temp")
        prefix = 't';
      else if (type == "humid")
        prefix = 'h';
      else if (type == "sun")
        prefix = 'x';
      else {
        req->send(400, "application/json", "{\"error\":\"Invalid sensor type\"}");
        return;
      }

      prefs.begin("sensor", false);
      prefs.remove((String(prefix) + String(sw)).c_str());
      prefs.end();
      notifyStorage();
      int clearSrc = (prefix == 't') ? AUTOMATION_TEMPERATURE : (prefix == 'h' ? AUTOMATION_HUMIDITY : AUTOMATION_SUN);
      refreshAutomationEnabledFlags(sw);
      invalidateAutomationEvaluation(sw, clearSrc, true);
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/automations/all", HTTP_GET, [](AsyncWebServerRequest *req) {
      if (ESP.getFreeHeap() < 16000) {
        req->send(503, "application/json", "{\"ok\":false,\"error\":\"Low memory\"}");
        return;
      }

      JsonDocument doc;
      doc["ok"] = true;

      // Atomic snapshot of priority, timers, and live active automation states
      uint8_t prioSnap[AUTOMATION_SOURCE_COUNT];
      SwTimer timersSnap[NUM_SWITCHES];
      bool forceTogSnap = false;
      bool swActive[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT] = {{false}};
      bool swOverridden[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT] = {{false}};
      int8_t swRuleIdx[NUM_SWITCHES][AUTOMATION_SOURCE_COUNT];
      memset(swRuleIdx, -1, sizeof(swRuleIdx));

      if (lockSwState()) {
        memcpy(prioSnap, automationPriorityOrder, sizeof(prioSnap));
        memcpy(timersSnap, swTimers, sizeof(timersSnap));
        forceTogSnap = forcefulToggling;
        for (int i = 0; i < NUM_SWITCHES; i++) {
          for (int src = 0; src < AUTOMATION_SOURCE_COUNT; src++) {
            uint32_t sig = activeAutomationSig[i][src];
            swActive[i][src] = (sig != 0);
            swOverridden[i][src] =
                (forceTogSnap && sig != 0 && overrideAutomationSig[i][src] == sig);
            swRuleIdx[i][src] = activeAutomationRuleIdx[i][src];
          }
        }
        unlockSwState();
      } else {
        memcpy(prioSnap, automationPriorityOrder, sizeof(prioSnap));
        memcpy(timersSnap, swTimers, sizeof(timersSnap));
        forceTogSnap = forcefulToggling;
      }

      doc["forcefulToggling"] = forceTogSnap;

      // 1. Configured Priority Order
      JsonArray prioArr = doc["priority"].to<JsonArray>();
      for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
        prioArr.add(automationSourceKey(prioSnap[i]));
      }

      // 2. Active Timers
      JsonArray timersArr = doc["timers"].to<JsonArray>();
      unsigned long nowMs = millis();
      for (int i = 0; i < NUM_SWITCHES; i++) {
        if (!timersSnap[i].active)
          continue;
        unsigned long remMs = 0;
        if (timersSnap[i].paused) {
          remMs = timersSnap[i].remainingMs;
        } else {
          int32_t diff = (int32_t)(timersSnap[i].endMs - nowMs);
          remMs = diff > 0 ? (unsigned long)diff : 0;
        }
        if (remMs == 0)
          continue;
        JsonObject t = timersArr.add<JsonObject>();
        t["sw"] = i;
        t["action"] = timersSnap[i].targetState ? "on" : "off";
        t["remainingMs"] = remMs;
        t["remainingSec"] = (remMs + 999) / 1000;
        t["paused"] = timersSnap[i].paused;
      }

      // 3. Single Highest-Priority Live Active (or Overridden) Rule per Switch
      JsonArray liveArr = doc["live"].to<JsonArray>();
      for (int i = 0; i < NUM_SWITCHES; i++) {
        JsonObject liveObj = liveArr.add<JsonObject>();
        int winSrc = -1;
        bool winOverridden = false;

        // Pick the single highest-priority active rule owning this switch
        for (int p = 0; p < AUTOMATION_SOURCE_COUNT; p++) {
          uint8_t src = prioSnap[p];
          if (src == AUTOMATION_TIMER)
            continue; // Countdown timers display Running / Paused separately
          if (swActive[i][src] && swRuleIdx[i][src] >= 0) {
            winSrc = src;
            winOverridden = swOverridden[i][src];
            break;
          }
        }

        if (winSrc >= 0) {
          liveObj["source"] = automationSourceKey((uint8_t)winSrc);
          liveObj["index"] = swRuleIdx[i][winSrc];
          liveObj["state"] = winOverridden ? "overridden" : "active";
        }
      }

      // 4. Schedules, Future Schedules & Sensors (single fast NVS pass)
      Preferences pSched, pFuture, pSensor;
      pSched.begin("sched", true);
      pFuture.begin("fsched", true);
      pSensor.begin("sensor", true);

      JsonArray schedArr = doc["schedules"].to<JsonArray>();
      JsonArray fschedArr = doc["futureSchedules"].to<JsonArray>();
      JsonArray sensArr = doc["sensors"].to<JsonArray>();

      const char *sKeys[3] = {"temp", "humid", "sun"};
      const char sPrefixes[3] = {'t', 'h', 'x'};

      for (int i = 0; i < NUM_SWITCHES; i++) {
        JsonDocument tmp;

        String sj = pSched.getString(("s" + String(i)).c_str(), "[]");
        if (!deserializeJson(tmp, sj) && tmp.is<JsonArray>()) {
          schedArr.add(tmp.as<JsonArray>());
        } else {
          schedArr.add<JsonArray>();
        }

        tmp.clear();
        String fj = pFuture.getString(("f" + String(i)).c_str(), "[]");
        if (!deserializeJson(tmp, fj) && tmp.is<JsonArray>()) {
          fschedArr.add(tmp.as<JsonArray>());
        } else {
          fschedArr.add<JsonArray>();
        }

        JsonObject sObj = sensArr.add<JsonObject>();
        for (int k = 0; k < 3; k++) {
          String raw = pSensor.getString((String(sPrefixes[k]) + String(i)).c_str(), "");
          tmp.clear();
          if (!raw.isEmpty() && parseSensorRulesArray(raw, tmp) && tmp.as<JsonArray>().size() > 0) {
            sObj[sKeys[k]] = tmp.as<JsonArray>();
          } else {
            sObj[sKeys[k]].to<JsonArray>();
          }
        }
      }

      pSched.end();
      pFuture.end();
      pSensor.end();

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      response->addHeader("Cache-Control", "no-store");
      serializeJson(doc, *response);
      req->send(response);
    });

    server.on("/api/wifi/status", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      bool connected = (WiFi.status() == WL_CONNECTED);
      String savedSsid;
      String savedPass;
      getSavedWifiCredentials(savedSsid, savedPass);
      d["connected"] = connected;
      d["ssid"] = connected ? WiFi.SSID() : savedSsid;
      d["savedSsid"] = savedSsid;
      d["ip"] = WiFi.localIP().toString();
      d["subnet"] = WiFi.subnetMask().toString();
      d["gateway"] = WiFi.gatewayIP().toString();
      d["dns"] = WiFi.dnsIP().toString();
      d["mac"] = WiFi.macAddress();
      d["rssi"] = connected ? WiFi.RSSI() : 0;
      d["dhcp"] = dhcpOn;
      d["staticIp"] = sIp;
      d["staticMask"] = sMask;
      d["staticGw"] = sGw;
      d["staticDns"] = sDns;

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/wifi/connect", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!req->hasParam("ssid", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing SSID\"}");
        return;
      }
      if (!req->hasParam("adminUser", true) || !req->hasParam("adminPass", true)) {
        req->send(400, "application/json", "{\"error\":\"Admin credentials required\"}");
        return;
      }
      if (!requireAdminVerification(req, true))
        return;

      String ssid = req->getParam("ssid", true)->value();
      String pass = req->hasParam("pass", true) ? req->getParam("pass", true)->value() : "";
      if (ssid.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"SSID is required\"}");
        return;
      }
      prefs.begin("wfcfg", false);
      prefs.putString("ssid", ssid);
      prefs.putString("pass", pass);
      prefs.end();
      notifyStorage();
      req->send(200, "application/json", "{\"ok\":true,\"msg\":\"WiFi credentials saved. Restarting...\"}");
      restartFlag = true;
      restartAt = millis() + 1200;
    });

    server.on("/api/wifi/disconnect", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireAdminVerification(req, true))
        return;
      WiFi.disconnect();
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/wifi/scan", HTTP_POST, [](AsyncWebServerRequest *req) {
      req->send(200, "application/json", "{\"ok\":true,\"msg\":\"WiFi portal starting. Connect to ESP HOME at 192.168.4.1.\"}");
      portalFlag = true;
    });

    server.on("/api/wifi/saved", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      String savedSsid;
      String savedPass;
      bool connected = (WiFi.status() == WL_CONNECTED);
      getSavedWifiCredentials(savedSsid, savedPass);
      d["connected"] = connected;
      d["ssid"] = connected ? WiFi.SSID() : savedSsid;
      d["savedSsid"] = savedSsid;
      d["ip"] = connected ? WiFi.localIP().toString() : "";

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/wifi/forget", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!req->hasParam("adminUser", true) || !req->hasParam("adminPass", true)) {
        req->send(400, "application/json", "{\"error\":\"Admin credentials required\"}");
        return;
      }
      if (!requireAdminVerification(req, true))
        return;
      prefs.begin("wfcfg", false);
      prefs.remove("ssid");
      prefs.remove("pass");
      prefs.end();
      notifyStorage();
      req->send(200, "application/json", "{\"ok\":true,\"msg\":\"WiFi credentials forgotten. Restarting.\"}");
      forgetWifiFlag = true;
      forgetWifiAt = millis() + 1000;
    });

    server.on("/api/wifi/ip", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!req->hasParam("dhcp", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing\"}");
        return;
      }
      if (!requireAdminVerification(req))
        return;
      dhcpOn = req->getParam("dhcp", true)->value() == "true";
      prefs.begin("wfcfg", false);
      prefs.putBool("dhcp", dhcpOn);
      if (!dhcpOn) {
        if (!req->hasParam("ip", true) || !req->hasParam("mask", true) || !req->hasParam("gw", true) || !req->hasParam("dns", true)) {
          prefs.end();
          req->send(400, "application/json", "{\"error\":\"Static fields required\"}");
          return;
        }
        sIp = req->getParam("ip", true)->value();
        sMask = req->getParam("mask", true)->value();
        sGw = req->getParam("gw", true)->value();
        sDns = req->getParam("dns", true)->value();
        IPAddress ip, gw, sn, dns;
        if (!ip.fromString(sIp) || !gw.fromString(sGw) || !sn.fromString(sMask) || !dns.fromString(sDns)) {
          prefs.end();
          req->send(400, "application/json", "{\"error\":\"Invalid static IP\"}");
          return;
        }
        prefs.putString("sip", sIp);
        prefs.putString("mask", sMask);
        prefs.putString("gw", sGw);
        prefs.putString("dns", sDns);
      }
      prefs.end();
      notifyStorage();
      if (dhcpOn)
        req->send(200, "application/json", "{\"ok\":true,\"msg\":\"DHCP enabled. Restarting.\"}");
      else
        req->send(200, "application/json", "{\"ok\":true,\"msg\":\"Static IP saved. Restarting.\",\"ip\":\"" + sIp + "\"}");
      restartFlag = true;
      restartAt = millis() + 1200;
    });

    server.on("/api/users", HTTP_GET, [](AsyncWebServerRequest *req) {
      prefs.begin("users", true);
      int n = prefs.getInt("cnt", 0);
      JsonDocument d;
      JsonArray a = d.to<JsonArray>();
      for (int i = 0; i < n; i++) {
        String js = prefs.getString(("u" + String(i)).c_str(), "");
        if (js.isEmpty())
          continue;
        JsonDocument ud;
        deserializeJson(ud, js);
        JsonObject o = a.createNestedObject();
        o["id"] = normalizeUserId(ud["id"].as<String>());
        o["role"] = normalizeUserRole(ud["role"].as<String>());
      }
      prefs.end();
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/users/add", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!req->hasParam("id", true) || !req->hasParam("pass", true) || !req->hasParam("adminUser", true) || !req->hasParam("adminPass", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing params\"}");
        return;
      }
      if (!hasAdmin()) {
        initDefaultUser();
        if (!hasAdmin()) {
          req->send(403, "application/json", "{\"error\":\"No admin user exists\"}");
          return;
        }
      }
      if (!requireAdminVerification(req, true))
        return;
      String newId = normalizeUserId(req->getParam("id", true)->value());
      String newPass = normalizeUserPass(req->getParam("pass", true)->value());
      if (newId.isEmpty() || newPass.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"User ID and password are required\"}");
        return;
      }
      JsonDocument nd;
      nd["id"] = newId;
      nd["pass"] = newPass;
      nd["role"] = "user";
      String nj;
      serializeJson(nd, nj);
      prefs.begin("users", false);
      int cnt = prefs.getInt("cnt", 0);
      for (int i = 0; i < cnt; i++) {
        String js = prefs.getString(("u" + String(i)).c_str(), "");
        if (js.isEmpty())
          continue;
        JsonDocument existing;
        if (deserializeJson(existing, js))
          continue;
        if (normalizeUserId(existing["id"].as<String>()) == newId) {
          prefs.end();
          req->send(409, "application/json", "{\"error\":\"User already exists\"}");
          return;
        }
      }
      prefs.putString(("u" + String(cnt)).c_str(), nj);
      prefs.putInt("cnt", cnt + 1);
      prefs.end();
      notifyStorage();
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/users/remove", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!req->hasParam("id", true) || !req->hasParam("adminUser", true) || !req->hasParam("adminPass", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing params\"}");
        return;
      }
      if (!hasAdmin()) {
        initDefaultUser();
        if (!hasAdmin()) {
          req->send(403, "application/json", "{\"error\":\"No admin user exists\"}");
          return;
        }
      }
      if (!requireAdminVerification(req, true))
        return;
      String uid = normalizeUserId(req->getParam("id", true)->value());
      if (uid.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"User ID is required\"}");
        return;
      }
      prefs.begin("users", false);
      int cnt = prefs.getInt("cnt", 0);
      int matchedUsers = 0;
      int matchedAdmins = 0;
      for (int i = 0; i < cnt; i++) {
        String js = prefs.getString(("u" + String(i)).c_str(), "");
        if (js.isEmpty())
          continue;
        JsonDocument d;
        if (deserializeJson(d, js))
          continue;
        if (normalizeUserId(d["id"].as<String>()) == uid) {
          matchedUsers++;
          if (normalizeUserRole(d["role"].as<String>()) == "admin")
            matchedAdmins++;
        }
      }
      if (matchedUsers <= 0) {
        prefs.end();
        req->send(404, "application/json", "{\"error\":\"User not found\"}");
        return;
      }
      if (matchedAdmins > 0) {
        prefs.end();
        req->send(403, "application/json", "{\"error\":\"Admin user cannot be removed\"}");
        return;
      }
      int writeIdx = 0;
      for (int i = 0; i < cnt; i++) {
        String js = prefs.getString(("u" + String(i)).c_str(), "");
        if (js.isEmpty())
          continue;
        bool shouldRemove = false;
        JsonDocument d;
        if (!deserializeJson(d, js))
          shouldRemove = (normalizeUserId(d["id"].as<String>()) == uid);
        if (shouldRemove)
          continue;
        if (writeIdx != i)
          prefs.putString(("u" + String(writeIdx)).c_str(), js);
        writeIdx++;
      }
      for (int i = writeIdx; i < cnt; i++)
        prefs.remove(("u" + String(i)).c_str());
      prefs.putInt("cnt", writeIdx);
      prefs.end();
      rotateWebSessionToken(); // Kick out the removed user's active browser sessions
      notifyStorage();
      req->send(200, "application/json",
                "{\"ok\":true,\"removed\":" + String(matchedUsers) + ",\"token\":\"" + webSessionToken + "\"}");
    });

    server.on("/api/users/admin/edit", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!req->hasParam("id", true) || !req->hasParam("pass", true) || !req->hasParam("adminUser", true) || !req->hasParam("adminPass", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing params\"}");
        return;
      }
      if (!hasAdmin()) {
        initDefaultUser();
        if (!hasAdmin()) {
          req->send(403, "application/json", "{\"error\":\"No admin user exists\"}");
          return;
        }
      }
      String adminUser = req->getParam("adminUser", true)->value();
      String adminPass = req->getParam("adminPass", true)->value();
      if (!requireAdminVerification(req, true))
        return;
      String newAdminId = normalizeUserId(req->getParam("id", true)->value());
      String newAdminPass = normalizeUserPass(req->getParam("pass", true)->value());
      if (newAdminId.isEmpty() || newAdminPass.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"Admin ID/password required\"}");
        return;
      }
      String currentAdminId = normalizeUserId(adminUser);
      String currentAdminPass = normalizeUserPass(adminPass);
      prefs.begin("users", false);
      int cnt = prefs.getInt("cnt", 0);
      int targetAdminIndex = -1;
      for (int i = 0; i < cnt; i++) {
        String js = prefs.getString(("u" + String(i)).c_str(), "");
        if (js.isEmpty())
          continue;
        JsonDocument d;
        if (deserializeJson(d, js))
          continue;
        if (normalizeUserRole(d["role"].as<String>()) == "admin" && normalizeUserId(d["id"].as<String>()) == currentAdminId && normalizeUserPass(d["pass"].as<String>()) == currentAdminPass) {
          targetAdminIndex = i;
          break;
        }
      }
      if (targetAdminIndex < 0) {
        prefs.end();
        req->send(403, "application/json", "{\"error\":\"Admin verification failed\"}");
        return;
      }
      for (int i = 0; i < cnt; i++) {
        if (i == targetAdminIndex)
          continue;
        String js = prefs.getString(("u" + String(i)).c_str(), "");
        if (js.isEmpty())
          continue;
        JsonDocument d;
        if (deserializeJson(d, js))
          continue;
        if (normalizeUserId(d["id"].as<String>()) == newAdminId) {
          prefs.end();
          req->send(409, "application/json", "{\"error\":\"User ID already exists\"}");
          return;
        }
      }
      for (int i = 0; i < cnt; i++) {
        String js = prefs.getString(("u" + String(i)).c_str(), "");
        if (js.isEmpty())
          continue;
        JsonDocument d;
        if (deserializeJson(d, js))
          continue;
        bool changed = false;
        String role = normalizeUserRole(d["role"].as<String>());
        if (i == targetAdminIndex) {
          d["id"] = newAdminId;
          d["pass"] = newAdminPass;
          d["role"] = "admin";
          changed = true;
        } else if (role == "admin") {
          d["role"] = "user";
          changed = true;
        }
        if (changed) {
          String updated;
          serializeJson(d, updated);
          prefs.putString(("u" + String(i)).c_str(), updated);
        }
      }
      prefs.end();
      persistConfiguredPrimaryAdmin(newAdminId, newAdminPass);
      rotateWebSessionToken();       // Invalidate other index.html/config.html sessions
      invalidateUploadSessionSafe(); // Force /upload to re-login with new admin credentials
      notifyStorage();
      req->send(200, "application/json", "{\"ok\":true,\"token\":\"" + webSessionToken + "\"}");
    });

    server.on("/api/admin/device-name", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      d["name"] = deviceName;
      d["defaultName"] = getDefaultDeviceName();
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/device-name", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!req->hasParam("name", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing device name\"}");
        return;
      }
      if (!requireAdminVerification(req))
        return;
      String newName = req->getParam("name", true)->value();
      newName.trim();
      if (newName.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"Device name is required\"}");
        return;
      }
      if (newName.length() > 32) {
        req->send(400, "application/json", "{\"error\":\"Device name too long\"}");
        return;
      }
      deviceName = newName;
      prefs.begin("admin", false);
      prefs.putString("devname", deviceName);
      prefs.end();
      WiFi.setHostname(deviceName.c_str());
      notifyStorage();
      JsonDocument d;
      d["ok"] = true;
      d["name"] = deviceName;
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/mdns", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      d["enabled"] = mdnsEnabled;
      d["mdns"] = mdnsName;
      d["defaultMdns"] = getDefaultMdnsName();
      d["macMdns"] = getMacMdnsName();
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/mdns", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireAdminVerification(req))
        return;

      bool newEnabled = mdnsEnabled;
      if (req->hasParam("enabled", true)) {
        newEnabled = (req->getParam("enabled", true)->value() == "true");
      }

      String newMdns = mdnsName;
      if (req->hasParam("mdns", true)) {
        newMdns = req->getParam("mdns", true)->value();
        newMdns.trim();
      }

      if (newEnabled) {
        if (newMdns.isEmpty()) {
          req->send(400, "application/json", "{\"error\":\"mDNS name is required\"}");
          return;
        }
        if (newMdns.length() > 32) {
          req->send(400, "application/json", "{\"error\":\"mDNS name too long\"}");
          return;
        }
      } else if (newMdns.isEmpty()) {
        newMdns = mdnsName.isEmpty() ? getDefaultMdnsName() : mdnsName;
      } else if (newMdns.length() > 32) {
        req->send(400, "application/json", "{\"error\":\"mDNS name too long\"}");
        return;
      }

      mdnsEnabled = newEnabled;
      mdnsName = newMdns;

      prefs.begin("admin", false);
      prefs.putBool("mdnsEn", mdnsEnabled);
      prefs.putString("mdns", mdnsName);
      prefs.end();
      notifyStorage();

      // Apply mDNS state immediately
      MDNS.end();
      if (mdnsEnabled && WiFi.status() == WL_CONNECTED) {
        if (MDNS.begin(mdnsName.c_str())) {
          MDNS.addService("http", "tcp", 80);
          Serial.println("[MDNS] Started: http://" + mdnsName + ".local");
        }
      } else {
        Serial.println("[MDNS] Stopped (disabled by settings)");
      }

      JsonDocument d;
      d["ok"] = true;
      d["enabled"] = mdnsEnabled;
      d["mdns"] = mdnsName;
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/apikey", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      d["enabled"] = apiKeyEnabled;
      d["maskedKey"] = getMaskedApiKey(configuredApiKey);
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/apikey", HTTP_POST, [](AsyncWebServerRequest *req) {
      // Strictly force Admin Verification (even if popup verification is disabled)
      if (!requireAdminVerification(req, true))
        return;

      String action = req->hasParam("action", true) ? req->getParam("action", true)->value() : "save";
      action.trim();
      action.toLowerCase();

      if (action == "reveal") {
        JsonDocument d;
        d["ok"] = true;
        d["enabled"] = apiKeyEnabled;
        d["apiKey"] = configuredApiKey;
        d["maskedKey"] = getMaskedApiKey(configuredApiKey);
        AsyncResponseStream *response = req->beginResponseStream("application/json");
        serializeJson(d, *response);
        req->send(response);
        return;
      }

      if (req->hasParam("enabled", true)) {
        apiKeyEnabled = (req->getParam("enabled", true)->value() == "true");
      }

      if (action == "regenerate") {
        configuredApiKey = generateNewApiKey();
      }

      prefs.begin("admin", false);
      prefs.putBool("apiEn", apiKeyEnabled);
      prefs.putString("apiKey", configuredApiKey);
      prefs.end();
      notifyStorage();

      JsonDocument d;
      d["ok"] = true;
      d["enabled"] = apiKeyEnabled;
      d["apiKey"] = configuredApiKey;
      d["maskedKey"] = getMaskedApiKey(configuredApiKey);
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/schedule-priority", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      JsonArray arr = d["order"].to<JsonArray>();
      JsonArray labels = d["labels"].to<JsonArray>();
      for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
        uint8_t src = automationPriorityOrder[i];
        arr.add(automationSourceKey(src));
        labels.add(automationSourceLabel(src));
      }
      d["forcefulToggling"] = forcefulToggling;
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/schedule-priority", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!req->hasParam("data", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing data\"}");
        return;
      }
      if (!requireAdminVerification(req))
        return;
      String raw = req->getParam("data", true)->value();
      JsonDocument doc;
      if (deserializeJson(doc, raw)) {
        req->send(400, "application/json", "{\"error\":\"Invalid priority data\"}");
        return;
      }
      JsonArray arr = doc.as<JsonArray>();
      if (arr.isNull() || arr.size() != AUTOMATION_SOURCE_COUNT) {
        req->send(400, "application/json", "{\"error\":\"Priority order invalid\"}");
        return;
      }
      bool seen[AUTOMATION_SOURCE_COUNT] = {false, false, false, false, false, false};
      uint8_t newOrder[AUTOMATION_SOURCE_COUNT];
      for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
        int src = automationSourceFromKey(arr[i].as<String>());
        if (src < 0 || src >= AUTOMATION_SOURCE_COUNT || seen[src]) {
          req->send(400, "application/json", "{\"error\":\"Priority order duplicates\"}");
          return;
        }
        seen[src] = true;
        newOrder[i] = (uint8_t)src;
      }
      bool prevForceful = forcefulToggling;
      if (lockSwState()) {
        for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++)
          automationPriorityOrder[i] = newOrder[i];
        if (req->hasParam("forcefulToggling", true)) {
          forcefulToggling = (req->getParam("forcefulToggling", true)->value() == "true");
        }
        unlockSwState();
      }
      prefs.begin("admin", false);
      for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++)
        prefs.putInt(("pr" + String(i)).c_str(), automationPriorityOrder[i]);
      prefs.putBool("forceTog", forcefulToggling);
      prefs.end();
      invalidateAutomationEvaluation(-1, -1, prevForceful && !forcefulToggling);
      notifyStorage();
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/admin/time", HTTP_GET, [](AsyncWebServerRequest *req) {
      if (timeSynced && lastSyncTimeStr.isEmpty()) {
        syncTimestampPending = true;
      }
      uint32_t currentSeq = ntpSyncSeq;
      JsonDocument d;
      d["ntp"] = ntpSrv;
      d["tz"] = tzStr;
      d["timeFormat"] = timeFormat;
      d["synced"] = timeSynced;
      d["lastSynced"] = lastSyncTimeStr;
      d["syncSeq"] = currentSeq;
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      response->addHeader("Cache-Control", "no-store, no-cache, must-revalidate");
      serializeJson(d, *response);
      req->send(response);
    });

    // IMPORTANT: Keep "/api/admin/time/sync" REGISTERED BEFORE "/api/admin/time" (POST)
    server.on("/api/admin/time/sync", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (req->hasParam("ntp", true))
        ntpSrv = req->getParam("ntp", true)->value();
      if (req->hasParam("tz", true)) {
        tzStr = req->getParam("tz", true)->value();
        parseTZ();
        lastCalcDay = -1;
      }
      if (req->hasParam("timeFormat", true)) {
        String tf = req->getParam("timeFormat", true)->value();
        tf.trim();
        tf.toLowerCase();
        timeFormat = (tf == "12h") ? "12h" : "24h";
      }
      prefs.begin("admin", false);
      prefs.putString("ntp", ntpSrv);
      prefs.putString("tz", tzStr);
      prefs.putString("tFmt", timeFormat);
      prefs.end();

      // Snapshot sequence & timestamp BEFORE triggering SNTP on Core 1
      uint32_t seqBefore = ntpSyncSeq;
      String prevLastSynced = lastSyncTimeStr;

      bool ok = (WiFi.status() == WL_CONNECTED);
      if (ok) {
        ntpResyncPending = true;
        lastCheckedMinute = -1;
      }
      notifyStorage();

      JsonDocument d;
      d["ok"] = ok;
      d["synced"] = timeSynced;
      d["lastSynced"] = prevLastSynced;
      d["syncSeq"] = seqBefore;
      if (!ok)
        d["error"] = "WiFi not connected";
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      response->addHeader("Cache-Control", "no-store, no-cache, must-revalidate");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/time", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (req->hasParam("ntp", true))
        ntpSrv = req->getParam("ntp", true)->value();
      if (req->hasParam("tz", true)) {
        tzStr = req->getParam("tz", true)->value();
        parseTZ();
        lastCalcDay = -1;
      }
      if (req->hasParam("timeFormat", true)) {
        String tf = req->getParam("timeFormat", true)->value();
        tf.trim();
        tf.toLowerCase();
        timeFormat = (tf == "12h") ? "12h" : "24h";
      }
      prefs.begin("admin", false);
      prefs.putString("ntp", ntpSrv);
      prefs.putString("tz", tzStr);
      prefs.putString("tFmt", timeFormat);
      prefs.end();
      notifyStorage();
      ntpResyncPending = true;
      lastCheckedMinute = -1;
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/admin/location", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      d["lat"] = geoLat;
      d["lon"] = geoLon;
      d["configured"] = locOk;
      if (!timeSynced) {
        struct tm currentTm;
        if (readCurrentLocalTime(&currentTm))
          timeSynced = true;
      }
      bool sunReady = locOk && timeSynced;
      if (sunReady)
        calcSunriseSunset();
      bool hasSunValues = lastCalcDay >= 0 && srMin >= 0 && srMin <= 1439 && ssMin >= 0 && ssMin <= 1439;
      d["sunReady"] = hasSunValues;
      d["sunrise"] = hasSunValues ? formatClockFromMinutes(srMin) : "";
      d["sunset"] = hasSunValues ? formatClockFromMinutes(ssMin) : "";
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/location", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!req->hasParam("lat", true) || !req->hasParam("lon", true)) {
        req->send(400, "application/json", "{\"error\":\"Missing params\"}");
        return;
      }
      geoLat = req->getParam("lat", true)->value().toFloat();
      geoLon = req->getParam("lon", true)->value().toFloat();
      locOk = true;
      lastCalcDay = -1;
      prefs.begin("admin", false);
      prefs.putFloat("lat", geoLat);
      prefs.putFloat("lon", geoLon);
      prefs.end();
      notifyStorage();
      if (!timeSynced) {
        struct tm currentTm;
        if (readCurrentLocalTime(&currentTm))
          timeSynced = true;
      }
      calcSunriseSunset();
      invalidateAutomationEvaluation(-1, AUTOMATION_SUN, false);
      JsonDocument d;
      d["ok"] = true;
      d["lat"] = geoLat;
      d["lon"] = geoLon;
      bool hasSunValues = lastCalcDay >= 0 && srMin >= 0 && srMin <= 1439 && ssMin >= 0 && ssMin <= 1439;
      d["sunReady"] = hasSunValues;
      d["sunrise"] = hasSunValues ? formatClockFromMinutes(srMin) : "";
      d["sunset"] = hasSunValues ? formatClockFromMinutes(ssMin) : "";
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/validation", HTTP_GET, [](AsyncWebServerRequest *req) {
      updateLockoutState();
      String reqToken = "";
      if (req->hasHeader("X-Session-Token")) {
        reqToken = req->getHeader("X-Session-Token")->value();
        reqToken.trim();
      }
      bool sesOk = (!loginEnabled) || (!reqToken.isEmpty() && reqToken == webSessionToken);

      JsonDocument d;
      d["loginEnabled"] = loginEnabled;
      d["loginMode"] = loginMode;
      d["verifyEnabled"] = verifyEnabled;
      d["maxAttempts"] = maxLoginAttempts;
      d["lockoutMode"] = lockoutMode;
      d["failedAttempts"] = failedAttempts;
      d["locked"] = isLockedOut;
      d["remainingSec"] = getLockoutRemainingSec();
      d["sessionValid"] = sesOk;

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      response->addHeader("Cache-Control", "no-store");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/validation", HTTP_POST, [](AsyncWebServerRequest *req) {
      // Always require User Verification to change Validation settings
      if (!requireUserVerification(req, true))
        return;

      if (req->hasParam("loginEnabled", true))
        loginEnabled = req->getParam("loginEnabled", true)->value() == "true";
      if (req->hasParam("loginMode", true)) {
        String mode = req->getParam("loginMode", true)->value();
        mode.trim();
        mode.toLowerCase();
        loginMode = (mode == "everytime") ? "everytime" : "sessional";
      }
      if (req->hasParam("verifyEnabled", true))
        verifyEnabled = req->getParam("verifyEnabled", true)->value() == "true";
      if (req->hasParam("maxAttempts", true)) {
        int ma = req->getParam("maxAttempts", true)->value().toInt();
        if (ma >= 1 && ma <= 5)
          maxLoginAttempts = ma;
      }
      if (req->hasParam("lockoutMode", true)) {
        String lm = req->getParam("lockoutMode", true)->value();
        lm.trim();
        lockoutMode = (lm == "restart_only") ? "restart_only" : "restart_or_1h";
      }

      failedAttempts = 0;
      isLockedOut = false;
      lockoutStartMs = 0;

      prefs.begin("admin", false);
      prefs.putBool("valLogEn", loginEnabled);
      prefs.putString("valLogMd", loginMode);
      prefs.putBool("valVerEn", verifyEnabled);
      prefs.putInt("valMaxAtt", maxLoginAttempts);
      prefs.putString("valLockMd", lockoutMode);
      prefs.end();
      notifyStorage();

      JsonDocument d;
      d["ok"] = true;
      d["loginEnabled"] = loginEnabled;
      d["loginMode"] = loginMode;
      d["verifyEnabled"] = verifyEnabled;
      d["maxAttempts"] = maxLoginAttempts;
      d["lockoutMode"] = lockoutMode;
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/temphum", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      d["showTemp"] = showTemp;
      d["showHumid"] = showHumid;
      d["tempPrec"] = tempPrecision;
      d["humidPrec"] = humidPrecision;
      d["ahtOk"] = ahtOk;
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/temphum", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireAdminVerification(req))
        return;
      if (req->hasParam("showTemp", true))
        showTemp = req->getParam("showTemp", true)->value() == "true";
      if (req->hasParam("showHumid", true))
        showHumid = req->getParam("showHumid", true)->value() == "true";
      if (req->hasParam("tempPrec", true))
        tempPrecision = req->getParam("tempPrec", true)->value().toInt();
      if (req->hasParam("humidPrec", true))
        humidPrecision = req->getParam("humidPrec", true)->value().toInt();

      prefs.begin("admin", false);
      prefs.putBool("shwT", showTemp);
      prefs.putBool("shwH", showHumid);
      prefs.putInt("prcT", tempPrecision);
      prefs.putInt("prcH", humidPrecision);
      prefs.end();
      notifyStorage();

      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/admin/restart-schedule", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      d["enabled"] = restartScheduleEnabled;
      d["time"] = restartScheduleEnabled ? formatClockFromMinutes(restartScheduleMinute) : "";
      JsonArray days = d["days"].to<JsonArray>();
      const char *dayKeys[] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
      for (int i = 0; i < 7; i++) {
        if (restartScheduleDayMask & (1 << i))
          days.add(dayKeys[i]);
      }
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    server.on("/api/admin/restart-schedule", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!req->hasParam("data", true)) {
        if (!requireAdminVerification(req))
          return;
        clearRestartScheduleOnly(true);
        req->send(200, "application/json", "{\"ok\":true,\"msg\":\"Restart schedule cancelled\"}");
        return;
      }
      if (!requireAdminVerification(req))
        return;
      String raw = req->getParam("data", true)->value();
      JsonDocument doc;
      if (deserializeJson(doc, raw)) {
        req->send(400, "application/json", "{\"error\":\"Invalid restart schedule data\"}");
        return;
      }
      JsonObject payload = doc.as<JsonObject>();
      if (payload.isNull()) {
        req->send(400, "application/json", "{\"error\":\"Restart schedule must be an object\"}");
        return;
      }
      int scheduleMinute = parseClockMinutes(payload["time"].as<String>());
      if (scheduleMinute < 0) {
        req->send(400, "application/json", "{\"error\":\"Restart schedule time must be HH:MM\"}");
        return;
      }
      JsonArray selectedDays = payload["days"].as<JsonArray>();
      if (selectedDays.isNull() || selectedDays.size() == 0) {
        req->send(400, "application/json", "{\"error\":\"Select at least one weekday\"}");
        return;
      }
      uint8_t dayMask = 0;
      for (JsonVariant day : selectedDays) {
        int idx = weekdayIndexFromText(day.as<String>());
        if (idx < 0) {
          req->send(400, "application/json", "{\"error\":\"Restart schedule has invalid weekday\"}");
          return;
        }
        dayMask |= (uint8_t)(1 << idx);
      }
      restartScheduleEnabled = true;
      restartScheduleMinute = scheduleMinute;
      restartScheduleDayMask = dayMask;
      lastRestartScheduleStamp = -1;
      restartScheduleLastRunKey = "";
      prefs.begin("admin", false);
      prefs.remove("rsLast");
      prefs.putBool("rsEn", restartScheduleEnabled);
      prefs.putInt("rsMin", restartScheduleMinute);
      prefs.putUInt("rsMask", restartScheduleDayMask);
      prefs.end();
      notifyStorage();
      JsonDocument responseDoc;
      responseDoc["ok"] = true;
      responseDoc["enabled"] = true;
      responseDoc["time"] = formatClockFromMinutes(restartScheduleMinute);
      JsonArray outDays = responseDoc["days"].to<JsonArray>();
      const char *dayKeys[] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
      for (int i = 0; i < 7; i++) {
        if (restartScheduleDayMask & (1 << i))
          outDays.add(dayKeys[i]);
      }
      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(responseDoc, *response);
      req->send(response);
    });

    server.on("/api/admin/restart-schedule/cancel", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireAdminVerification(req))
        return;
      clearRestartScheduleOnly(true);
      req->send(200, "application/json", "{\"ok\":true,\"msg\":\"Restart schedule cancelled\"}");
    });

    server.on("/api/admin/restart", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (uploadAuthLocked) {
        req->send(423, "application/json", "{\"ok\":false,\"error\":\"Locked - physical restart required\"}");
        return;
      }
      if (!req->hasParam("adminUser", true) || !req->hasParam("adminPass", true)) {
        req->send(400, "application/json", "{\"error\":\"Admin credentials required\"}");
        return;
      }
      if (!requireAdminVerification(req, true))
        return;
      req->send(200, "application/json", "{\"ok\":true,\"msg\":\"Restarting...\"}");
      restartFlag = true;
      restartAt = millis() + 500;
    });

    server.on("/api/admin/backup/export", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireAdminVerification(req, true))
        return;

      if (ESP.getFreeHeap() < 24000 || ESP.getMaxAllocHeap() < 12000) {
        req->send(503, "application/json",
                  "{\"ok\":false,\"error\":\"Low memory, retry in a moment\"}");
        return;
      }

      JsonDocument doc;
      doc["ok"] = true;
      doc["backupVersion"] = 1;
      doc["exportedAt"] = lastSyncTimeStr;

      // 1. Switches
      JsonArray swArr = doc["switches"].to<JsonArray>();
      for (int i = 0; i < NUM_SWITCHES; i++) {
        JsonObject o = swArr.add<JsonObject>();
        o["name"] = swName[i];
        o["icon"] = swIcon[i];
        o["relayMode"] = (relayMode[i] == RELAY_MODE_ON)
                             ? "on"
                             : (relayMode[i] == RELAY_MODE_REMEMBER ? "remember" : "off");
        o["actionMode"] = (swActionMode[i] == SW_ACTION_SYNC) ? "sync" : "toggle";
      }

      // 2. Admin & API Key
      JsonObject adm = doc["admin"].to<JsonObject>();
      adm["deviceName"] = deviceName;
      adm["mdnsEnabled"] = mdnsEnabled;
      adm["mdns"] = mdnsName;
      adm["ntp"] = ntpSrv;
      adm["tz"] = tzStr;
      adm["timeFormat"] = timeFormat;
      adm["lat"] = geoLat;
      adm["lon"] = geoLon;
      adm["showTemp"] = showTemp;
      adm["showHumid"] = showHumid;
      adm["tempPrec"] = tempPrecision;
      adm["humidPrec"] = humidPrecision;

      JsonArray prio = adm["schedulePriority"].to<JsonArray>();
      for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
        prio.add(automationSourceKey(automationPriorityOrder[i]));
      }

      adm["forcefulToggling"] = forcefulToggling;

      JsonObject val = adm["validation"].to<JsonObject>();
      val["loginEnabled"] = loginEnabled;
      val["loginMode"] = loginMode;
      val["verifyEnabled"] = verifyEnabled;
      val["maxAttempts"] = maxLoginAttempts;
      val["lockoutMode"] = lockoutMode;

      JsonObject rs = adm["restartSchedule"].to<JsonObject>();
      rs["enabled"] = restartScheduleEnabled;
      rs["minute"] = restartScheduleMinute;
      rs["dayMask"] = restartScheduleDayMask;

      JsonObject apiObj = doc["api"].to<JsonObject>();
      apiObj["enabled"] = apiKeyEnabled;
      apiObj["apiKeyEnc"] = encryptBackupSecret(configuredApiKey);

      // 3. Network IP settings (WiFi SSID/pass excluded for safety)
      JsonObject net = doc["network"].to<JsonObject>();
      net["dhcp"] = dhcpOn;
      net["staticIp"] = sIp;
      net["staticMask"] = sMask;
      net["staticGw"] = sGw;
      net["staticDns"] = sDns;

      // 4. Recurring Schedules, Future Schedules & Sensors
      Preferences pSched, pFuture, pSensor, pUsers;
      pSched.begin("sched", true);
      pFuture.begin("fsched", true);
      pSensor.begin("sensor", true);

      JsonArray schedArr = doc["schedules"].to<JsonArray>();
      JsonArray fschedArr = doc["futureSchedules"].to<JsonArray>();
      JsonArray sensArr = doc["sensors"].to<JsonArray>();

      for (int i = 0; i < NUM_SWITCHES; i++) {
        JsonDocument tmp;
        if (!deserializeJson(tmp, pSched.getString(("s" + String(i)).c_str(), "[]")) &&
            tmp.is<JsonArray>()) {
          schedArr.add(tmp.as<JsonArray>());
        } else {
          schedArr.add<JsonArray>();
        }

        tmp.clear();
        if (!deserializeJson(tmp, pFuture.getString(("f" + String(i)).c_str(), "[]")) &&
            tmp.is<JsonArray>()) {
          fschedArr.add(tmp.as<JsonArray>());
        } else {
          fschedArr.add<JsonArray>();
        }

        JsonObject sObj = sensArr.add<JsonObject>();
        const char *sKeys[3] = {"temp", "humid", "sun"};
        const char sPrefixes[3] = {'t', 'h', 'x'};
        for (int k = 0; k < 3; k++) {
          String raw = pSensor.getString((String(sPrefixes[k]) + String(i)).c_str(), "");
          tmp.clear();
          if (!raw.isEmpty() && parseSensorRulesArray(raw, tmp) && tmp.as<JsonArray>().size() > 0) {
            sObj[sKeys[k]] = tmp.as<JsonArray>();
          } else {
            sObj[sKeys[k]].to<JsonArray>();
          }
        }
      }
      pSched.end();
      pFuture.end();
      pSensor.end();

      // 5. Users (passwords encrypted with AES-256-GCM)
      pUsers.begin("users", true);
      int uCnt = pUsers.getInt("cnt", 0);
      JsonArray uArr = doc["users"].to<JsonArray>();
      for (int i = 0; i < uCnt; i++) {
        String raw = pUsers.getString(("u" + String(i)).c_str(), "");
        if (raw.isEmpty())
          continue;
        JsonDocument tmp;
        if (!deserializeJson(tmp, raw) && tmp.is<JsonObject>()) {
          JsonObject uOut = uArr.add<JsonObject>();
          uOut["id"] = tmp["id"].as<String>();
          uOut["role"] = tmp["role"].as<String>();
          uOut["passEnc"] = encryptBackupSecret(tmp["pass"].as<String>());
        }
      }
      pUsers.end();

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(doc, *response);
      req->send(response);
    });

    server.on(
        "/api/admin/backup/import", HTTP_POST,
        [](AsyncWebServerRequest *req) {
          char *bodyBuf = static_cast<char *>(req->_tempObject);
          req->_tempObject = nullptr;
          if (!bodyBuf || bodyBuf[0] == '\0') {
            free(bodyBuf);
            req->send(400, "application/json",
                      "{\"ok\":false,\"error\":\"Empty, oversized, or low-memory backup payload (max 16KB)\"}");
            return;
          }

          JsonDocument doc;
          DeserializationError err = deserializeJson(doc, bodyBuf);
          free(bodyBuf);
          if (err || doc.overflowed()) {
            req->send(400, "application/json",
                      "{\"ok\":false,\"error\":\"Invalid or too-large JSON backup file\"}");
            return;
          }

          String adminUser = doc["adminUser"].as<String>();
          String adminPass = doc["adminPass"].as<String>();
          if (!verifyAdminCredentialsStrict(req, adminUser, adminPass))
            return;

          if (!doc["backup"].is<JsonObject>()) {
            req->send(400, "application/json",
                      "{\"ok\":false,\"error\":\"Missing backup object\"}");
            return;
          }
          JsonObject b = doc["backup"].as<JsonObject>();
          Preferences localPrefs;

          // 1. Restore Switches
          if (b["switches"].is<JsonArray>()) {
            JsonArray swArr = b["switches"].as<JsonArray>();
            localPrefs.begin("sw", false);
            for (int i = 0; i < NUM_SWITCHES && i < (int)swArr.size(); i++) {
              if (!swArr[i].is<JsonObject>())
                continue;
              JsonObject o = swArr[i].as<JsonObject>();
              if (o["name"].is<const char *>()) {
                String nm = o["name"].as<String>();
                if (nm.length() > 32)
                  nm = nm.substring(0, 32);
                localPrefs.putString(("n" + String(i)).c_str(), nm);
              }
              if (o["icon"].is<const char *>()) {
                localPrefs.putString(("i" + String(i)).c_str(),
                                     o["icon"].as<String>());
              }
              if (o["relayMode"].is<const char *>()) {
                String rm = o["relayMode"].as<String>();
                if (rm != "on" && rm != "remember")
                  rm = "off";
                localPrefs.putString(("r" + String(i)).c_str(), rm);
              }
              if (o["actionMode"].is<const char *>()) {
                String am = o["actionMode"].as<String>();
                am = (am == "sync") ? "sync" : "toggle";
                localPrefs.putString(("m" + String(i)).c_str(), am);
              }
            }
            localPrefs.end();
          }

          // 2. Restore Admin & API Key
          localPrefs.begin("admin", false);
          if (b["admin"].is<JsonObject>()) {
            JsonObject adm = b["admin"].as<JsonObject>();
            if (adm["deviceName"].is<const char *>()) {
              String dn = adm["deviceName"].as<String>();
              dn.trim();
              if (!dn.isEmpty() && dn.length() <= 32)
                localPrefs.putString("devname", dn);
            }
            if (adm["mdnsEnabled"].is<bool>()) {
              localPrefs.putBool("mdnsEn", adm["mdnsEnabled"].as<bool>());
            }
            if (adm["mdns"].is<const char *>()) {
              String mn = adm["mdns"].as<String>();
              mn.trim();
              if (!mn.isEmpty() && mn.length() <= 32)
                localPrefs.putString("mdns", mn);
            }
            if (adm["ntp"].is<const char *>())
              localPrefs.putString("ntp", adm["ntp"].as<String>());
            if (adm["tz"].is<const char *>())
              localPrefs.putString("tz", adm["tz"].as<String>());
            if (adm["timeFormat"].is<const char *>()) {
              String tf = adm["timeFormat"].as<String>();
              localPrefs.putString("tFmt", (tf == "12h") ? "12h" : "24h");
            }
            if (adm["lat"].is<float>() && adm["lon"].is<float>()) {
              localPrefs.putFloat("lat", adm["lat"].as<float>());
              localPrefs.putFloat("lon", adm["lon"].as<float>());
            }
            if (adm["showTemp"].is<bool>())
              localPrefs.putBool("shwT", adm["showTemp"].as<bool>());
            if (adm["showHumid"].is<bool>())
              localPrefs.putBool("shwH", adm["showHumid"].as<bool>());
            if (adm["tempPrec"].is<int>())
              localPrefs.putInt("prcT", adm["tempPrec"].as<int>());
            if (adm["humidPrec"].is<int>())
              localPrefs.putInt("prcH", adm["humidPrec"].as<int>());

            if (adm["schedulePriority"].is<JsonArray>()) {
              JsonArray prio = adm["schedulePriority"].as<JsonArray>();
              if (prio.size() == AUTOMATION_SOURCE_COUNT) {
                uint8_t ord[AUTOMATION_SOURCE_COUNT];
                bool okOrd = true;
                for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
                  int src = automationSourceFromKey(prio[i].as<String>());
                  if (src < 0) {
                    okOrd = false;
                    break;
                  }
                  ord[i] = (uint8_t)src;
                }
                if (okOrd && validateAutomationPriorityOrder(ord)) {
                  for (int i = 0; i < AUTOMATION_SOURCE_COUNT; i++) {
                    localPrefs.putInt(("pr" + String(i)).c_str(), ord[i]);
                  }
                }
              }
            }

            if (adm["forcefulToggling"].is<bool>()) {
              localPrefs.putBool("forceTog", adm["forcefulToggling"].as<bool>());
            }

            if (adm["validation"].is<JsonObject>()) {
              JsonObject val = adm["validation"].as<JsonObject>();
              if (val["loginEnabled"].is<bool>())
                localPrefs.putBool("valLogEn", val["loginEnabled"].as<bool>());
              if (val["loginMode"].is<const char *>()) {
                String lm = val["loginMode"].as<String>();
                localPrefs.putString("valLogMd",
                                     (lm == "everytime") ? "everytime" : "sessional");
              }
              if (val["verifyEnabled"].is<bool>())
                localPrefs.putBool("valVerEn", val["verifyEnabled"].as<bool>());
              if (val["maxAttempts"].is<int>()) {
                int ma = val["maxAttempts"].as<int>();
                if (ma >= 1 && ma <= 5)
                  localPrefs.putInt("valMaxAtt", ma);
              }
              if (val["lockoutMode"].is<const char *>()) {
                String lkm = val["lockoutMode"].as<String>();
                localPrefs.putString("valLockMd",
                                     (lkm == "restart_only") ? "restart_only" : "restart_or_1h");
              }
            }

            if (adm["restartSchedule"].is<JsonObject>()) {
              JsonObject rs = adm["restartSchedule"].as<JsonObject>();
              bool rsEn = rs["enabled"].as<bool>();
              int rsMin = rs["minute"] | -1;
              uint8_t rsMask = (uint8_t)(rs["dayMask"] | 0);
              if (rsEn && rsMin >= 0 && rsMin <= 1439 && rsMask != 0) {
                localPrefs.putBool("rsEn", true);
                localPrefs.putInt("rsMin", rsMin);
                localPrefs.putUInt("rsMask", rsMask);
              } else {
                localPrefs.remove("rsEn");
                localPrefs.remove("rsMin");
                localPrefs.remove("rsMask");
              }
              localPrefs.remove("rsLast");
            }
          }

          if (b["api"].is<JsonObject>()) {
            JsonObject apiObj = b["api"].as<JsonObject>();
            if (apiObj["enabled"].is<bool>()) {
              apiKeyEnabled = apiObj["enabled"].as<bool>();
              localPrefs.putBool("apiEn", apiKeyEnabled);
            }
            String restoredKey = "";
            if (apiObj["apiKeyEnc"].is<const char *>()) {
              decryptBackupSecret(apiObj["apiKeyEnc"].as<String>(), restoredKey);
            } else if (apiObj["apiKey"].is<const char *>()) {
              // Backward compatibility for older backups
              restoredKey = apiObj["apiKey"].as<String>();
            }
            restoredKey.trim();
            if (restoredKey.length() >= 16) {
              configuredApiKey = restoredKey;
              localPrefs.putString("apiKey", configuredApiKey);
            }
          }
          localPrefs.end();

          // 3. Restore Network IP config (keeps existing WiFi SSID/pass)
          if (b["network"].is<JsonObject>()) {
            JsonObject net = b["network"].as<JsonObject>();
            localPrefs.begin("wfcfg", false);
            bool dOn = net["dhcp"].is<bool>() ? net["dhcp"].as<bool>() : true;
            localPrefs.putBool("dhcp", dOn);
            if (!dOn) {
              String ip = net["staticIp"].as<String>();
              String mk = net["staticMask"].as<String>();
              String gw = net["staticGw"].as<String>();
              String dn = net["staticDns"].as<String>();
              IPAddress tIp, tMk, tGw, tDn;
              if (tIp.fromString(ip) && tMk.fromString(mk) &&
                  tGw.fromString(gw) && tDn.fromString(dn)) {
                localPrefs.putString("sip", ip);
                localPrefs.putString("mask", mk);
                localPrefs.putString("gw", gw);
                localPrefs.putString("dns", dn);
              } else {
                localPrefs.putBool("dhcp", true);
              }
            }
            localPrefs.end();
          }

          // 4. Restore Schedules, Future Schedules & Sensors
          if (b["schedules"].is<JsonArray>()) {
            JsonArray arr = b["schedules"].as<JsonArray>();
            localPrefs.begin("sched", false);
            for (int i = 0; i < NUM_SWITCHES && i < (int)arr.size(); i++) {
              if (!arr[i].is<JsonArray>())
                continue;
              String out;
              serializeJson(arr[i], out);
              localPrefs.putString(("s" + String(i)).c_str(), out);
            }
            localPrefs.end();
          }
          if (b["futureSchedules"].is<JsonArray>()) {
            JsonArray arr = b["futureSchedules"].as<JsonArray>();
            localPrefs.begin("fsched", false);
            for (int i = 0; i < NUM_SWITCHES && i < (int)arr.size(); i++) {
              if (!arr[i].is<JsonArray>())
                continue;
              String out;
              serializeJson(arr[i], out);
              localPrefs.putString(("f" + String(i)).c_str(), out);
            }
            localPrefs.end();
          }
          if (b["sensors"].is<JsonArray>()) {
            JsonArray arr = b["sensors"].as<JsonArray>();
            localPrefs.begin("sensor", false);
            const char *keys[3] = {"temp", "humid", "sun"};
            const char prefixes[3] = {'t', 'h', 'x'};
            for (int i = 0; i < NUM_SWITCHES && i < (int)arr.size(); i++) {
              if (!arr[i].is<JsonObject>())
                continue;
              JsonObject sObj = arr[i].as<JsonObject>();
              for (int k = 0; k < 3; k++) {
                String nvsKey = String(prefixes[k]) + String(i);
                if (sObj[keys[k]].is<JsonArray>() || sObj[keys[k]].is<JsonObject>()) {
                  String out;
                  serializeJson(sObj[keys[k]], out);
                  localPrefs.putString(nvsKey.c_str(), out);
                } else {
                  localPrefs.remove(nvsKey.c_str());
                }
              }
            }
            localPrefs.end();
          }

          // 5. Restore Users (only if backup contains at least 1 valid admin)
          if (b["users"].is<JsonArray>()) {
            JsonArray uArr = b["users"].as<JsonArray>();
            auto extractUserPass = [](JsonObject uObj) -> String {
              String out = "";
              if (uObj["passEnc"].is<const char *>()) {
                decryptBackupSecret(uObj["passEnc"].as<String>(), out);
              } else if (uObj["pass"].is<const char *>()) {
                out = uObj["pass"].as<String>();
              }
              return normalizeUserPass(out);
            };

            String restoredAdminId = "";
            String restoredAdminPass = "";
            for (JsonVariant v : uArr) {
              if (!v.is<JsonObject>())
                continue;
              JsonObject uObj = v.as<JsonObject>();
              if (normalizeUserRole(uObj["role"].as<String>()) == "admin") {
                String uid = normalizeUserId(uObj["id"].as<String>());
                String upass = extractUserPass(uObj);
                if (!uid.isEmpty() && !upass.isEmpty()) {
                  restoredAdminId = uid;
                  restoredAdminPass = upass;
                  break;
                }
              }
            }
            if (!restoredAdminId.isEmpty()) {
              localPrefs.begin("users", false);
              localPrefs.clear();
              int idx = 0;
              for (JsonVariant v : uArr) {
                if (!v.is<JsonObject>())
                  continue;
                JsonObject uObj = v.as<JsonObject>();
                String uid = normalizeUserId(uObj["id"].as<String>());
                String upass = extractUserPass(uObj);
                if (uid.isEmpty() || upass.isEmpty())
                  continue;
                JsonDocument uDoc;
                uDoc["id"] = uid;
                uDoc["pass"] = upass;
                uDoc["role"] = normalizeUserRole(uObj["role"].as<String>());
                String uStr;
                serializeJson(uDoc, uStr);
                localPrefs.putString(("u" + String(idx)).c_str(), uStr);
                idx++;
              }
              localPrefs.putInt("cnt", idx);
              localPrefs.end();
              persistConfiguredPrimaryAdmin(restoredAdminId, restoredAdminPass);
              rotateWebSessionToken();
              invalidateUploadSessionSafe(true);
            }
          }

          notifyStorage();
          req->send(200, "application/json",
                    "{\"ok\":true,\"msg\":\"Backup imported successfully! Device restarting...\"}");
          restartFlag = true;
          restartAt = millis() + 1500;
        },
        NULL,
        [](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index, size_t total) {
          if (index == 0) {
            if (total == 0 || total > 16384 ||
                ESP.getFreeHeap() < (total * 2 + 16000) ||
                ESP.getMaxAllocHeap() < (total + 4096)) {
              req->_tempObject = nullptr;
              return;
            }
            char *buf = static_cast<char *>(malloc(total + 1));
            if (!buf) {
              req->_tempObject = nullptr;
              return;
            }
            buf[0] = '\0';
            buf[total] = '\0';
            req->_tempObject = buf;
          }
          if (req->_tempObject) {
            if (index + len <= total) {
              memcpy(static_cast<char *>(req->_tempObject) + index, data, len);
            } else {
              free(req->_tempObject);
              req->_tempObject = nullptr;
            }
          }
        });

    server.on("/api/admin/performance", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      uint32_t totalHeap = ESP.getHeapSize();
      uint32_t freeHeap = ESP.getFreeHeap();
      d["cpuFreq"] = ESP.getCpuFreqMHz();
      d["cpuTemp"] = temperatureRead();
      d["freeHeap"] = freeHeap;
      d["minHeap"] = ESP.getMinFreeHeap();
      d["maxBlock"] = ESP.getMaxAllocHeap();
      d["heapSize"] = totalHeap;
      d["ramUsed"] = (totalHeap > freeHeap) ? (totalHeap - freeHeap) : 0;
      d["ramTotal"] = totalHeap;
      d["spiffsUsed"] = SPIFFS.usedBytes();
      d["spiffsTotal"] = SPIFFS.totalBytes();
      d["uptime"] = millis() / 1000;

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(d, *response);
      req->send(response);
    });

    // --- Live 5s Press + 5s Hold BOOT Verification for Settings Resets ---
    server.on("/api/admin/reset/boot/start", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireAdminVerification(req))
        return;
      if (!uploadAuthMutex || xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        req->send(503, "application/json", "{\"ok\":false,\"error\":\"Busy\"}");
        return;
      }
      bootHoldSatisfied = false;
      bootHoldSatisfiedAt = 0;
      arbState = ARB_WAIT_PRESS;
      arbWindowDeadlineMs = millis() + UPLOAD_FORGET_PRESS_WINDOW_MS;
      arbHoldStartMs = 0;
      arbReleaseSinceMs = 0;
      arbStatusMsg[0] = '\0';
      xSemaphoreGive(uploadAuthMutex);
      req->send(200, "application/json", "{\"ok\":true,\"pressWindowMs\":5000,\"holdMs\":5000}");
    });

    server.on("/api/admin/reset/boot/status", HTTP_GET, [](AsyncWebServerRequest *req) {
      JsonDocument d;
      unsigned long now = millis();
      if (uploadAuthMutex && xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        switch (arbState) {
        case ARB_WAIT_PRESS:
          d["state"] = "wait_press";
          d["remainingMs"] = ((int32_t)(arbWindowDeadlineMs - now) > 0) ? (uint32_t)(arbWindowDeadlineMs - now) : 0;
          break;
        case ARB_HOLDING:
          d["state"] = "holding";
          d["heldMs"] = (uint32_t)(now - arbHoldStartMs);
          break;
        case ARB_READY:
          d["state"] = "ready";
          d["message"] = (const char *)arbStatusMsg;
          break;
        case ARB_TIMEOUT:
          d["state"] = "timeout";
          d["message"] = (const char *)arbStatusMsg;
          break;
        case ARB_RELEASED_EARLY:
          d["state"] = "released_early";
          d["message"] = (const char *)arbStatusMsg;
          break;
        default:
          d["state"] = "idle";
          break;
        }
        xSemaphoreGive(uploadAuthMutex);
      }
      AsyncResponseStream *res = req->beginResponseStream("application/json");
      res->addHeader("Cache-Control", "no-store");
      serializeJson(d, *res);
      req->send(res);
    });

    server.on("/api/admin/reset/boot/cancel", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (uploadAuthMutex && xSemaphoreTake(uploadAuthMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        arbState = ARB_IDLE;
        arbWindowDeadlineMs = 0;
        arbHoldStartMs = 0;
        arbReleaseSinceMs = 0;
        arbStatusMsg[0] = '\0';
        xSemaphoreGive(uploadAuthMutex);
      }
      digitalWrite(LED_PIN, LOW);
      digitalWrite(BUILTIN_LED_PIN, LOW);
      req->send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/admin/reset/storage", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireAdminVerification(req))
        return;
      if (req->hasParam("scope", true)) {
        String scope = req->getParam("scope", true)->value();
        scope.trim();
        scope.toLowerCase();
        if (scope != "storage") {
          req->send(400, "application/json", "{\"error\":\"Reset type mismatch\"}");
          return;
        }
      }
      if (!requireBootHoldResetGesture(req))
        return;

      JsonDocument responseDoc;
      responseDoc["ok"] = true;
      responseDoc["type"] = "storage";
      responseDoc["msg"] = "Reset Storage complete. Device restarting...";
      responseDoc["restartIn"] = 45;
      responseDoc["stepGapMs"] = RESET_CHECKPOINT_GAP_MS;
      responseDoc["finalGapMs"] = RESET_ALL_DONE_GAP_MS;
      JsonArray steps = responseDoc["steps"].to<JsonArray>();
      resetSwitchNamesToDefault();
      addResetStep(steps, "switch-names", "Switch names set to DEVICE-1, DEVICE-2, DEVICE-3, DEVICE-4", 420);
      resetSwitchIconsToDefault();
      addResetStep(steps, "switch-icons", "Switch icons set to home for all switches", 360);
      clearRecurringSchedulesStorage();
      addResetStep(steps, "schedules", "All recurring schedules cleared", 760);
      clearFutureSchedulesStorage();
      addResetStep(steps, "future-schedules", "All future schedules cleared", 720);
      clearSensorControlStorage();
      addResetStep(steps, "sensor-control", "All sensor control settings cleared", 680);
      resetSchedulePriorityToDefault();
      addResetStep(steps, "schedule-priority", "Schedule priority restored to default order", 540);
      notifyStorage();

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(responseDoc, *response);
      req->send(response);
      restartFlag = true;
      restartAt = millis() + (6UL * RESET_CHECKPOINT_GAP_MS) + RESET_ALL_DONE_GAP_MS + RESET_RESTART_BUFFER_MS;
    });

    server.on("/api/admin/reset/settings", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireAdminVerification(req))
        return;
      if (req->hasParam("scope", true)) {
        String scope = req->getParam("scope", true)->value();
        scope.trim();
        scope.toLowerCase();
        if (scope != "settings") {
          req->send(400, "application/json", "{\"error\":\"Reset type mismatch\"}");
          return;
        }
      }
      if (!requireBootHoldResetGesture(req))
        return;

      JsonDocument responseDoc;
      responseDoc["ok"] = true;
      responseDoc["type"] = "settings";
      responseDoc["msg"] = "Reset Settings complete. Device restarting...";
      responseDoc["restartIn"] = 45;
      responseDoc["stepGapMs"] = RESET_CHECKPOINT_GAP_MS;
      responseDoc["finalGapMs"] = RESET_ALL_DONE_GAP_MS;
      JsonArray steps = responseDoc["steps"].to<JsonArray>();
      resetRelayStatesToDefault();
      addResetStep(steps, "relay-states", "Relay startup state restored to Output OFF for all switches", 640);
      resetDeviceNameToDefault();
      addResetStep(steps, "device-name", "Device name reset to MAC-based default", 450);
      resetMdnsNameToDefault();
      addResetStep(steps, "mdns-name", "mDNS address reset to MAC-based default", 400);
      resetNtpServerToDefault();
      addResetStep(steps, "ntp", "NTP server reset to pool.ntp.org", 430);
      resetTimezoneToDefault();
      addResetStep(steps, "timezone", "Time zone reset to +00:00 (London)", 520);
      clearStaticIpConfiguration();
      addResetStep(steps, "static-ip", "Static IP configuration cleared and DHCP restored", 520);
      resetLocationToDefault();
      addResetStep(steps, "location", "Latitude and longitude reset to London defaults", 600);
      resetTempHumDisplayToDefault();
      addResetStep(steps, "temp-hum", "Temperature and humidity display settings cleared", 420);
      clearRestartScheduleOnly();
      addResetStep(steps, "restart-schedule", "Automatic restart schedule cleared", 460);
      notifyStorage();

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(responseDoc, *response);
      req->send(response);
      restartFlag = true;
      restartAt = millis() + (9UL * RESET_CHECKPOINT_GAP_MS) + RESET_ALL_DONE_GAP_MS + RESET_RESTART_BUFFER_MS;
    });

    server.on("/api/admin/reset/factory", HTTP_POST, [](AsyncWebServerRequest *req) {
      if (!requireAdminVerification(req))
        return;
      if (req->hasParam("scope", true)) {
        String scope = req->getParam("scope", true)->value();
        scope.trim();
        scope.toLowerCase();
        if (scope != "factory") {
          req->send(400, "application/json", "{\"error\":\"Reset type mismatch\"}");
          return;
        }
      }
      if (!requireBootHoldResetGesture(req))
        return;

      JsonDocument responseDoc;
      responseDoc["ok"] = true;
      responseDoc["type"] = "factory";
      responseDoc["msg"] = "Factory Reset complete. Device restarting...";
      responseDoc["restartIn"] = 45;
      responseDoc["stepGapMs"] = RESET_CHECKPOINT_GAP_MS;
      responseDoc["finalGapMs"] = RESET_ALL_DONE_GAP_MS;
      JsonArray steps = responseDoc["steps"].to<JsonArray>();
      resetSwitchNamesToDefault();
      resetSwitchIconsToDefault();
      clearRecurringSchedulesStorage();
      clearFutureSchedulesStorage();
      clearSensorControlStorage();
      clearStaticIpConfiguration();
      resetSchedulePriorityToDefault();
      resetLocationToDefault();
      resetTempHumDisplayToDefault();
      addResetStep(steps, "reset-storage", "Reset Storage applied", 980);
      resetRelayStatesToDefault();
      resetDeviceNameToDefault();
      resetMdnsNameToDefault();
      resetNtpServerToDefault();
      resetTimezoneToDefault();
      clearRestartScheduleOnly();
      addResetStep(steps, "reset-settings", "Reset Settings applied", 760);
      resetUsersToSingleDefaultAdmin();
      addResetStep(steps, "default-admin", "Default admin user restored to esp / 456456", 650);
      resetValidationToDefault();
      resetApiKeyToDefault();
      invalidateUploadSessionSafe(true);
      addResetStep(steps, "validation", "Login and verification restored to default (Enabled)", 520);
      addResetStep(steps, "normal-users", "All normal users cleared", 580);
      addResetStep(steps, "wifi-credentials", "WiFi credentials cleared", 520);
      notifyStorage();

      AsyncResponseStream *response = req->beginResponseStream("application/json");
      serializeJson(responseDoc, *response);
      req->send(response);
      factoryResetWifiClearPending = true;
      factoryResetWifiClearAt = millis() + FACTORY_RESET_WIFI_CLEAR_DELAY_MS;
      restartFlag = true;
      restartAt = millis() + FACTORY_RESET_RESTART_DELAY_MS;
    });
  }

  server.onNotFound([](AsyncWebServerRequest *req) {
    if (req->method() == HTTP_OPTIONS) {
      req->send(204);
      return;
    }
    if (req->url().startsWith("/api/")) {
      if (coreRoutesOnly)
        req->send(503, "application/json", "{\"error\":\"API disabled in low-memory mode\"}");
      else
        req->send(404, "application/json", "{\"error\":\"API route not found\"}");
      return;
    }
    req->send(404, "text/plain", "Not found");
  });

  server.begin();
  webServerRunning = true;
  Serial.println("[SERVER] Web server started");
}

void setup() {
  std::set_new_handler(oomNewHandler);
  swStateMutex = xSemaphoreCreateMutex();
  fsMutex = xSemaphoreCreateMutex();
  uploadAuthMutex = xSemaphoreCreateMutex();
  memset(activeAutomationRuleIdx, -1, sizeof(activeAutomationRuleIdx));
  memset(lastEndEventStamp, -1, sizeof(lastEndEventStamp));

  // 1. Restore relays FIRST so pins never drop out during boot delays
  loadSwitchSettings();

  for (int i = 0; i < NUM_SWITCHES; i++) {
    pinMode(inPin[i], INPUT);
    lastInState[i] = digitalRead(inPin[i]);
    rawInState[i] = lastInState[i];
  }
  pinMode(LED_PIN, OUTPUT);
  pinMode(BUILTIN_LED_PIN, OUTPUT);
  digitalWrite(BUILTIN_LED_PIN, LOW);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(BOOT_BUTTON, INPUT_PULLUP);

  Serial.begin(115200);
  Serial.println("\n==============================");
  Serial.println("  ESP32 Smart Home Starting");
  Serial.println("==============================");

  digitalWrite(BUZZER_PIN, HIGH);
  delay(100);
  digitalWrite(BUZZER_PIN, LOW);
  delay(1500);

  if (digitalRead(BOOT_BUTTON) == LOW) {
    digitalWrite(BUZZER_PIN, HIGH);
    delay(100);
    digitalWrite(BUZZER_PIN, LOW);
    delay(100);
    digitalWrite(BUZZER_PIN, HIGH);
    delay(100);
    digitalWrite(BUZZER_PIN, LOW);
    runWifiConfigPortal(true);
  }

  spiffsMounted = SPIFFS.begin(true, "/spiffs", 10);
  if (!spiffsMounted)
    Serial.println("[ERROR] SPIFFS Mount Failed!");
  else
    Serial.printf("[OK] SPIFFS Mounted (%u / %u KB used)\n",
                  (unsigned)(SPIFFS.usedBytes() / 1024),
                  (unsigned)(SPIFFS.totalBytes() / 1024));

  loadWifiSettings();
  loadAdminSettings();
  initDefaultUser();
  Serial.println("[OK] Settings loaded from NVS");

  Wire.begin();
  if (aht.begin()) {
    ahtOk = true;
    sensors_event_t hev = {}, tev = {};
    if (aht.getEvent(&hev, &tev) && !isnan(tev.temperature) &&
        !isnan(hev.relative_humidity) &&
        tev.temperature >= -40.0f && tev.temperature <= 85.0f &&
        hev.relative_humidity >= 0.0f && hev.relative_humidity <= 100.0f) {
      currentTemp = tev.temperature;
      currentHumid = hev.relative_humidity;
      sensorReadingValid = true;
      Serial.println("[OK] AHT10 sensor detected & initial reading verified");
    } else {
      sensorReadingValid = false;
      Serial.println("[WARN] AHT10 detected but initial reading invalid");
    }
  } else {
    Serial.println("[WARN] AHT10 not detected");
  }
  refreshAutomationEnabledFlags(-1);

  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
      pendingWebServerRestart = true;
    }
  });

  // Connect (or run portal) FIRST so Wi-Fi/lwIP is initialized and port 80 is free for WiFiManager
  connectToSavedWiFi();
  setupWebServer();
  lastWifiRetryMs = millis();

  if (WiFi.status() == WL_CONNECTED) {
    WiFi.setSleep(false);
    syncTime();
    if (mdnsEnabled) {
      if (MDNS.begin(mdnsName.c_str())) {
        MDNS.addService("http", "tcp", 80);
        Serial.println("[MDNS] Started: http://" + mdnsName + ".local");
      }
    } else {
      Serial.println("[MDNS] Disabled by settings");
    }
    pendingWebServerRestart = false;
  }

  calcSunriseSunset();

  Serial.println("==============================");
  Serial.println("System Ready");
  if (WiFi.status() == WL_CONNECTED)
    Serial.printf("IP: %s  (Uploader: http://%s/upload)\n",
                  WiFi.localIP().toString().c_str(),
                  WiFi.localIP().toString().c_str());
  Serial.println("==============================\n");
}

void loop() {
  flushDirtyRelayStates();

  // Silently refresh Wi-Fi sleep, web server, mDNS, and NTP whenever IP is obtained
  if (pendingWebServerRestart) {
    pendingWebServerRestart = false;
    WiFi.setSleep(false);
    setupWebServer(); // Safe: never duplicates routes or kills active sockets
    MDNS.end();
    bool mdnsStarted = false;
    if (mdnsEnabled) {
      mdnsStarted = MDNS.begin(mdnsName.c_str());
      if (mdnsStarted) {
        MDNS.addService("http", "tcp", 80);
      }
    }
    Serial.println("[WIFI] Reconnected! IP: " + WiFi.localIP().toString());
    Serial.println("[SERVER] Web server active after WiFi reconnect: http://" +
                   WiFi.localIP().toString());
    if (mdnsStarted) {
      Serial.println("[MDNS] Restarted: http://" + mdnsName + ".local");
    } else if (!mdnsEnabled) {
      Serial.println("[MDNS] Disabled by settings");
    }
    syncTime();
  }

  if (ntpResyncPending) {
    ntpResyncPending = false;
    syncTime(true); // Forced single SNTP request
    sunCalcPending = true;
  }

  if (sunCalcPending) {
    sunCalcPending = false;
    calcSunriseSunset();
  }

  if (syncTimestampPending) {
    syncTimestampPending = false;
    lastCalcDay = -1;
    updateLastSyncTimestamp();
    // Re-evaluate time/sun automations without wiping valid AHT10 sensor debounce
    lastCheckedMinute = -1;
    lastSchedCheck = 0;
    lastSensorCheck = 0;
    automationEvalDirty = true;
  }

  // Silent non-blocking Wi-Fi reconnect every 20s if router was off or dropped
  if (!portalFlag && !forgetWifiFlag && !factoryResetWifiClearPending &&
      WiFi.status() != WL_CONNECTED && (millis() - lastWifiRetryMs >= 20000UL)) {
    lastWifiRetryMs = millis();
    String ssid, pass;
    if (getSavedWifiCredentials(ssid, pass)) {
      applyStationIpConfig();
      WiFi.disconnect(false, false);
      WiFi.begin(ssid.c_str(), pass.c_str());
    }
  }

  serviceNotifyStorage();
  serviceUploadForgetButton();
  serviceAdminResetBootButton();
  if (ufState != UF_WAIT_PRESS && ufState != UF_HOLDING &&
      arbState != ARB_WAIT_PRESS && arbState != ARB_HOLDING) {
    updateBootButtonHoldState();
  }
  checkPhysicalSwitches();
  unsigned long now = millis();
  bool runFullEval = automationEvalDirty;
  if (runFullEval) {
    automationEvalDirty = false;
  }

  bool timerFired = checkTimers();

  if (runFullEval || (now - lastSchedCheck >= 15000UL)) {
    lastSchedCheck = now;
    calcSunriseSunset();
    checkSchedules(runFullEval);
    checkRestartSchedule();
  }

  if (runFullEval || (now - lastSensorCheck >= 2500UL)) {
    lastSensorCheck = now;
    checkSensors(runFullEval);
  }

  bool antiChatterDue = (antiChatterRetryAt != 0 &&
                         (int32_t)(now - antiChatterRetryAt) >= 0);
  if (antiChatterDue) {
    antiChatterRetryAt = 0;
  }

  if (runFullEval || timerFired || automationStateChanged || antiChatterDue) {
    automationStateChanged = false;
    resolveAndApplyAutomations();
  }

  if (portalFlag) {
    portalFlag = false;
    server.end();
    webServerRunning = false;
    if (!runWifiConfigPortal(true)) {
      restartFlag = true;
      restartAt = millis() + WIFI_PORTAL_RECOVERY_RESTART_MS;
    }
  }

  if (forgetWifiFlag && (int32_t)(millis() - forgetWifiAt) >= 0) {
    forgetWifiFlag = false;
    WiFi.disconnect(true, true);
    ESP.restart();
  }

  if (factoryResetWifiClearPending && (int32_t)(millis() - factoryResetWifiClearAt) >= 0) {
    factoryResetWifiClearPending = false;
    clearWifiCredentialsOnly();
    WiFi.disconnect(true, true);
  }

  if (!restartFlag && ESP.getFreeHeap() < CRITICAL_LOW_HEAP_RESTART_BYTES) {
    restartFlag = true;
    restartAt = millis() + 1500;
  }

  if (restartFlag && (int32_t)(millis() - restartAt) >= 0) {
    flushDirtyRelayStates();
    ESP.restart();
  }
}