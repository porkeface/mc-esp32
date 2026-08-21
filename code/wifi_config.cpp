// SPDX-License-Identifier: GPL-3.0-only
// Attribution and modification details are documented in ../NOTICE.

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <string.h>

#include "wifi_config.h"

// 公开函数的前向声明（定义在文件末尾的匿名 namespace 之外）。
// 放在这里是为了让下面的匿名 namespace 内各调用点也能解析到外部符号。
void wifiConnectRaw(const char *ssid, const char *pass);

namespace {

static const char *kEntryCommand = "#WIFI_UART_CFG#";
static const char *kPrefsNamespace = "wifi_cfg";
static const char *kPrefsSsidKey = "ssid";
static const char *kPrefsPassKey = "pass";

static const size_t kMaxSsidLen = 32;
static const size_t kMaxPassLen = 64;
static const size_t kMaxLineLen = 256;

// ---- Web 配网模式 ----
static const char *kApSsid = "ESP32MC-Config";        // 手机要连的配网热点名
static const uint16_t kHttpPort = 80;
static const uint16_t kDnsPort = 53;
static const unsigned long kWebModeTimeoutMs = 300000;   // 网页配网给 5 分钟
static const uint32_t kAutoApDelayMs = 25000;            // 有已存 WiFi：25s 连不上自动开配网 AP
static const uint32_t kAutoApDelayNoCredsMs = 15000;     // 无已存 WiFi：15s 自动开配网 AP
static const uint32_t kPostSaveApHoldMs = 10000;         // 保存成功连上后，AP 再保持 10s 让手机看到 IP
static const uint32_t kPostSaveTimeoutMs = 60000;        // 保存后 60s 连不上则关闭配网，交给自动兜底重试

enum class ConfigMode : uint8_t {
  None = 0,
  Uart = 1,
  Web = 2
};

Preferences g_prefs;
bool g_prefs_open = false;

ConfigMode g_mode = ConfigMode::None;
unsigned long g_mode_timeout_ms = 180000;
unsigned long g_last_activity_ms = 0;

uint8_t g_io0_pin = 0;
unsigned long g_hold_ms = 3000;
bool g_button_down = false;
bool g_long_press_handled = false;
unsigned long g_button_down_ms = 0;

char g_saved_ssid[kMaxSsidLen + 1] = {0};
char g_saved_pass[kMaxPassLen + 1] = {0};
char g_pending_ssid[kMaxSsidLen + 1] = {0};
char g_pending_pass[kMaxPassLen + 1] = {0};
bool g_has_pending = false;

// 模式切换回调：进入/退出任意配置模式时通知主程序（重置 MC 服务器、LED 提示等）
void (*g_mode_change_cb)(bool entering_config) = nullptr;

// ---- Web 配网服务 ----
WiFiServer g_http_server(kHttpPort);
bool g_http_started = false;
WiFiUDP g_dns;
bool g_dns_started = false;
unsigned long g_default_timeout_ms = 180000;

// ---- 自动兜底配网 ----
bool g_auto_ap_enabled = true;
bool g_auto_ap_armed = false;
uint32_t g_auto_ap_armed_at_ms = 0;

// ---- 保存后等待连接 ----
uint32_t g_save_connect_started_ms = 0;   // 保存成功后开始等待 STA 连接的时刻（0=未在等待）
uint32_t g_save_connected_at_ms = 0;      // STA 连上的时刻

// ---- DNS 诊断 ----
uint32_t g_dns_query_count = 0;

String g_line_buffer;

void armAutoAp();
void checkAutoAp();

void setString(char *dest, size_t dest_len, const String &value) {
  if (dest_len == 0) return;
  value.toCharArray(dest, dest_len);
  dest[dest_len - 1] = '\0';
}

void setCString(char *dest, size_t dest_len, const char *value) {
  if (dest_len == 0) return;
  strlcpy(dest, value, dest_len);
}

// wifiConnectRaw 的前向声明在文件顶部（匿名 namespace 之外），
// 这里不再重复声明，namespace 内调用点直接使用外部符号。

void touchActivity() {
  g_last_activity_ms = millis();
}

bool openPrefs() {
  if (g_prefs_open) return true;
  g_prefs_open = g_prefs.begin(kPrefsNamespace, false);
  return g_prefs_open;
}

void closePrefs() {
  if (!g_prefs_open) return;
  g_prefs.end();
  g_prefs_open = false;
}

void printOk() {
  Serial.println("OK");
}

void printError(int code, const char *msg) {
  Serial.printf("ERROR,%d,%s\r\n", code, msg);
}

String escapeField(const String &src) {
  String out;
  out.reserve(src.length() + 8);
  for (size_t i = 0; i < src.length(); i++) {
    char c = src.charAt(i);
    if (c == '\\' || c == '"') out += '\\';
    out += c;
  }
  return out;
}

const char *authToText(wifi_auth_mode_t auth) {
  switch (auth) {
    case WIFI_AUTH_OPEN: return "OPEN";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA_PSK";
    case WIFI_AUTH_WPA2_PSK: return "WPA2_PSK";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA_WPA2_PSK";
#if defined(WIFI_AUTH_WPA2_ENTERPRISE)
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2_ENTERPRISE";
#endif
#if defined(WIFI_AUTH_WPA3_PSK)
    case WIFI_AUTH_WPA3_PSK: return "WPA3_PSK";
#endif
#if defined(WIFI_AUTH_WPA2_WPA3_PSK)
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2_WPA3_PSK";
#endif
    default: return "UNKNOWN";
  }
}

const char *statusToText(wl_status_t status) {
  switch (status) {
    case WL_CONNECTED: return "CONNECTED";
    case WL_NO_SSID_AVAIL: return "NO_SSID";
    case WL_CONNECT_FAILED: return "CONNECT_FAIL";
    case WL_CONNECTION_LOST: return "CONN_LOST";
    case WL_DISCONNECTED: return "DISCONNECTED";
    case WL_IDLE_STATUS: return "IDLE";
    default: return "UNKNOWN";
  }
}

bool parseQuoted(const String &line, size_t *pos, String *value) {
  if (*pos >= line.length() || line.charAt(*pos) != '"') return false;
  (*pos)++;

  String out;
  bool escaped = false;

  for (; *pos < line.length(); (*pos)++) {
    char c = line.charAt(*pos);
    if (escaped) {
      out += c;
      escaped = false;
      continue;
    }
    if (c == '\\') {
      escaped = true;
      continue;
    }
    if (c == '"') {
      (*pos)++;
      *value = out;
      return true;
    }
    out += c;
  }
  return false;
}

void loadSavedCredentialsInternal() {
  if (!openPrefs()) return;

  String ssid = g_prefs.getString(kPrefsSsidKey, "");
  String pass = g_prefs.getString(kPrefsPassKey, "");

  if (ssid.length() > 0 && ssid.length() <= kMaxSsidLen) {
    setString(g_saved_ssid, sizeof(g_saved_ssid), ssid);
    if (pass.length() <= kMaxPassLen) {
      setString(g_saved_pass, sizeof(g_saved_pass), pass);
    }
  }

  closePrefs();
}

bool savePendingCredentialsInternal() {
  if (!g_has_pending) return false;
  if (!openPrefs()) return false;

  g_prefs.putString(kPrefsSsidKey, g_pending_ssid);
  g_prefs.putString(kPrefsPassKey, g_pending_pass);

  String verify_ssid = g_prefs.getString(kPrefsSsidKey, "");
  String verify_pass = g_prefs.getString(kPrefsPassKey, "");
  bool ok = (verify_ssid == String(g_pending_ssid)) && (verify_pass == String(g_pending_pass));

  closePrefs();
  if (!ok) return false;

  setCString(g_saved_ssid, sizeof(g_saved_ssid), g_pending_ssid);
  setCString(g_saved_pass, sizeof(g_saved_pass), g_pending_pass);
  return true;
}

void exitCurrentMode(bool announce) {
  if (g_mode == ConfigMode::Uart && announce) {
    Serial.println("+UARTCFG:EXIT");
  } else if (g_mode == ConfigMode::Web && announce) {
    Serial.println("+WEBCFG:EXIT");
  }

  if (g_mode == ConfigMode::Web) {
    // 关闭配网服务，释放 WiFi AP / DNS / HTTP 占用的资源
    if (g_dns_started) {
      g_dns.stop();
      g_dns_started = false;
    }
    if (g_http_started) {
      g_http_server.stop();
      g_http_started = false;
    }
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    g_mode_timeout_ms = g_default_timeout_ms;
    Serial.println("+WEBCFG:SERVICE_STOPPED");
  }

  g_mode = ConfigMode::None;
  g_save_connect_started_ms = 0;
  g_save_connected_at_ms = 0;

  // 恢复 WiFi 连接（已连上则不动），并重新监控连接状态
  if (g_saved_ssid[0] && WiFi.status() != WL_CONNECTED) {
    wifiConnectRaw(g_saved_ssid, g_saved_pass);
  }
  armAutoAp();
  if (g_mode_change_cb) g_mode_change_cb(false);
}

void enterUartMode() {
  if (g_mode == ConfigMode::Web) {
    printError(3, "BUSY_WEBCFG");
    return;
  }

  // 停止当前 WiFi 连接，释放射频给扫描用
  WiFi.disconnect(false);

  g_mode = ConfigMode::Uart;
  touchActivity();
  Serial.printf("+UARTCFG:ENTER,VER=1.1,TIMEOUT=%lu\r\n", g_mode_timeout_ms / 1000UL);
  printOk();
}

void enterWebMode() {
  if (g_mode == ConfigMode::Uart) {
    printError(3, "BUSY_UARTCFG");
    return;
  }
  if (g_mode == ConfigMode::Web) return;   // 已在配网模式

  // 通知主程序：进入配网模式（重置 MC 服务器、LED 慢闪提示）
  if (g_mode_change_cb) g_mode_change_cb(true);

  // 断开 STA，切到 AP+STA（保留 STA 接口用于扫描附近网络）
  WiFi.disconnect(false);
  WiFi.mode(WIFI_AP_STA);
  delay(50);
  if (!WiFi.softAP(kApSsid)) {
    Serial.println("+WEBCFG:AP_FAIL");
  }
  delay(150);

  if (!g_http_started) {
    g_http_server.begin();
    g_http_started = true;
  }
  if (!g_dns_started) {
    g_dns.begin(kDnsPort);   // 兜底：手机自动弹出"登录配网"页
    g_dns_started = true;
  }

  g_mode = ConfigMode::Web;
  g_mode_timeout_ms = kWebModeTimeoutMs;
  touchActivity();
  Serial.printf("+WEBCFG:ENTER,SSID=%s,IP=192.168.4.1,TIMEOUT=%lu\r\n",
                kApSsid, (unsigned long)(kWebModeTimeoutMs / 1000UL));
}

// ===================== 网页配网（简易 HTTP 服务） =====================

static const char kIndexPage[] = R"HTML(<!DOCTYPE html><html lang="zh"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><link rel="icon" href="data:,"><title>ESP32MC 配网</title>
<style>
*{box-sizing:border-box}body{font-family:-apple-system,"Segoe UI",system-ui,sans-serif;margin:0;background:#141a23;color:#e8eef6;display:flex;min-height:100vh;align-items:center;justify-content:center}
.card{background:#202b3a;border-radius:16px;padding:26px 22px;width:min(420px,92vw);box-shadow:0 12px 40px rgba(0,0,0,.4)}
h1{font-size:19px;margin:0 0 6px}h1 span{color:#5aa2ff}p.sub{color:#9fb0c6;margin:0 0 4px;font-size:13px}
label{display:block;font-size:12px;color:#9fb0c6;margin:14px 0 5px}
input{width:100%;padding:12px;border-radius:10px;border:1px solid #3a4a61;background:#141a23;color:#e8eef6;font-size:15px}
input:focus{outline:none;border-color:#5aa2ff}
button{width:100%;padding:13px;border:0;border-radius:10px;background:#22c55e;color:#06210f;font-size:16px;font-weight:700;margin-top:20px}
button:active{opacity:.85}button:disabled{opacity:.6}
.msg{font-size:13px;margin-top:14px;min-height:18px}
.msg.ok{color:#22c55e}.msg.err{color:#ff6b6b}
#netlist{display:none;max-height:200px;overflow-y:auto;margin-top:8px;border:1px solid #3a4a61;border-radius:10px;background:#141a23}
.net{display:flex;justify-content:space-between;align-items:center;padding:10px 12px;cursor:pointer;border-bottom:1px solid #2a3648;font-size:14px}
.net:last-child{border-bottom:0}.net:active{background:#1f3a5f}.net.sel{background:#1f3a5f}
.sig{color:#5aa2ff}.sig.sig0{color:#ef4444}.sig.sig1{color:#f59e0b}.sig.sig2{color:#eab308}.sig.sig3{color:#22c55e}
</style></head><body><div class="card">
<h1>📶 <span>ESP32MC</span> 配网</h1>
<p class="sub">点下面列表选中你家 WiFi，填密码，点保存。</p>
<form method="POST" action="/save" onsubmit="return onSubmit(event)">
<label for="ssid">WiFi 名称</label>
<input id="ssid" name="ssid" required maxlength="32" placeholder="点击下面列表自动填入" autocomplete="off" oninput="document.getElementById('ssidhex').value=''">
<input type="hidden" id="ssidhex" name="ssidhex">
<div id="netlist"></div>
<label for="pass">WiFi 密码</label>
<input id="pass" name="pass" type="password" maxlength="64" placeholder="无密码可留空" autocomplete="off">
<button type="submit" id="savebtn">保存并连接</button>
</form>
<div class="msg" id="msg">正在扫描附近 WiFi…</div>
</div>
<script>
function $(id){return document.getElementById(id)}
function bars(r){if(r>=-50)return'▂▄▆█';if(r>=-65)return'▂▄▆';if(r>=-80)return'▂▄';return'▂'}
function sigCls(r){if(r>=-50)return'sig3';if(r>=-65)return'sig2';if(r>=-80)return'sig1';return'sig0'}
function render(a){var el=$('netlist'),m=$('msg');
 if(!a.length){el.style.display='none';m.textContent='没扫到 WiFi，可手动输入名称再点保存';m.className='msg err';return}
 el.innerHTML='';
 a.forEach(function(n){
  var d=document.createElement('div');d.className='net';
  var s=document.createElement('span');s.textContent=n.ssid;
  var b=document.createElement('span');b.className='sig '+sigCls(n.rssi);b.textContent=bars(n.rssi);
  d.appendChild(s);d.appendChild(b);
  d.onclick=function(){
   var l=el.querySelectorAll('.net');for(var i=0;i<l.length;i++)l[i].classList.remove('sel');
   d.classList.add('sel');$('ssid').value=n.ssid;$('ssidhex').value=(n.hex||'');m.textContent='已选中：'+n.ssid;m.className='msg ok';
  };
  el.appendChild(d);
 });
 el.style.display='block';m.textContent='找到 '+a.length+' 个 WiFi，点一下自动填入名称';m.className='msg ok'}
function doScan(){var m=$('msg');m.textContent='正在扫描附近 WiFi…';m.className='msg';
 fetch('/scan').then(function(r){return r.json()}).then(render)
 .catch(function(){m.textContent='扫描失败，可手动输入名称再点保存';m.className='msg err'})}
function onSubmit(e){var v=$('ssid').value.trim();
 if(!v){e.preventDefault();var m=$('msg');m.textContent='请先点列表选中 WiFi 名称';m.className='msg err';return false}
 var m=$('msg');m.textContent='正在保存并连接…';m.className='msg ok';
 $('savebtn').disabled=true;$('savebtn').textContent='保存中…';
 return true}
doScan();
</script></body></html>)HTML";

static const char kConnectingPage[] = R"HTML(<!DOCTYPE html><html lang="zh"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><link rel="icon" href="data:,"><title>正在连接</title>
<style>body{font-family:system-ui,sans-serif;background:#141a23;color:#e8eef6;display:flex;min-height:100vh;align-items:center;justify-content:center;margin:0}
.card{background:#202b3a;border-radius:16px;padding:26px;width:min(420px,92vw);text-align:center}
h1{font-size:20px;margin:0 0 12px}
div{font-size:14px;color:#9fb0c6;margin-top:8px;word-break:break-all}
.ip{font-size:18px;color:#22c55e;font-weight:700}
.err{color:#ff6b6b}</style></head>
<body><div class="card">
<h1 id="t">⏳ 正在连接</h1>
<div id="st">已保存，正在连接你家的 WiFi…</div>
<div id="ip"></div>
</div>
<script>
function poll(){fetch('/status').then(function(r){return r.json()}).then(function(d){
 if(d.connected){
  document.getElementById('t').textContent='✅ 已连接';
  document.getElementById('st').innerHTML='硬件已连上你家 WiFi<br>本机地址：<span class="ip">'+d.ip+'</span>';
  document.getElementById('ip').innerHTML='Minecraft 地址：<span class="ip">'+d.ip+':25565</span><br><div>页面即将自动断开，请记下地址</div>';
 } else {
  document.getElementById('t').textContent='⏳ 正在连接';
  document.getElementById('st').textContent='已保存，正在连接你家的 WiFi…（连不上时，配网热点会自动重新开启，可再试）';
 }})
 .catch(function(){document.getElementById('t').textContent='配网服务已关闭';
  document.getElementById('st').innerHTML='配网热点已自动关闭。<br>若刚才没看到地址，设备会自动重新开启配网热点，连上后重新配置即可。';})}
poll();setInterval(poll,1000);
</script></body></html>)HTML";

static const char kNotFoundPage[] = "404 Not Found";

void sendHttp(WiFiClient &c, int status, const char *status_text, const char *ctype,
              const char *body, size_t body_len) {
  c.printf("HTTP/1.1 %d %s\r\n", status, status_text);
  c.printf("Content-Type: %s\r\n", ctype);
  c.printf("Content-Length: %u\r\n", (unsigned)body_len);
  c.printf("Connection: close\r\n");
  c.printf("Cache-Control: no-store\r\n");
  c.printf("\r\n");
  c.write((const uint8_t *)body, body_len);
  c.flush();
}

int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

void urlDecode(char *out, size_t out_cap, const char *in) {
  size_t o = 0;
  for (size_t i = 0; in[i] != '\0' && o + 1 < out_cap; i++) {
    char c = in[i];
    if (c == '+') {
      out[o++] = ' ';
    } else if (c == '%' && in[i + 1] != '\0' && in[i + 2] != '\0') {
      int hi = hexVal(in[i + 1]);
      int lo = hexVal(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out[o++] = (char)((hi << 4) | lo);
        i += 2;
      } else {
        out[o++] = c;
      }
    } else {
      out[o++] = c;
    }
  }
  out[o] = '\0';
}

// 从表单 body 中提取字段值（URL 编码），返回是否找到且长度合法
bool extractFormValue(const String &body, const char *name, char *out, size_t out_cap) {
  out[0] = '\0';
  String needle = String(name) + "=";
  int pos = body.indexOf(needle);
  if (pos < 0) return false;
  int val_start = pos + needle.length();
  int val_end = body.indexOf('&', val_start);
  if (val_end < 0) val_end = body.length();
  if (val_end - val_start >= (int)out_cap) return false;
  String raw = body.substring(val_start, val_end);
  urlDecode(out, out_cap, raw.c_str());
  return true;
}

// 在截止时间内读取一行（\n 结束），返回是否读到换行
bool readHttpLine(WiFiClient &c, String &out, uint32_t deadline_ms) {
  out = "";
  while ((int32_t)(deadline_ms - millis()) >= 0) {
    if (c.available()) {
      char ch = (char)c.read();
      if (ch == '\n') return true;
      if (ch == '\r') continue;
      if (out.length() < 256) out += ch;
    } else if (!c.connected()) {
      return false;
    } else {
      yield();
    }
  }
  return false;
}

bool readHttpBody(WiFiClient &c, char *buf, size_t cap, unsigned long cl, uint32_t deadline_ms) {
  if (cl == 0) { buf[0] = '\0'; return true; }
  if (cl >= cap) return false;
  size_t got = 0;
  while (got < cl && (int32_t)(deadline_ms - millis()) >= 0) {
    if (c.available()) {
      buf[got++] = (char)c.read();
    } else if (!c.connected()) {
      return false;
    } else {
      yield();
    }
  }
  buf[got] = '\0';
  return got == cl;
}

void handleScan(WiFiClient &c) {
  // AP+STA 模式下在 STA 接口扫描，AP 不受影响
  int n = WiFi.scanNetworks(false, true);
  String self_ap = WiFi.softAPSSID();   // 设备自己的配网热点，过滤掉避免误选
  String json = "[";
  bool first = true;
  if (n > 0) {
    for (int i = 0; i < n; i++) {
      String ssid = WiFi.SSID(i);
      if (ssid.length() == 0) continue;   // 隐藏网络
      if (ssid == self_ap) continue;      // 过滤设备自己的配网热点
      bool dup = false;
      for (int j = 0; j < i && !dup; j++) {
        if (WiFi.SSID(j) == ssid) dup = true;
      }
      if (dup) continue;
      if (!first) json += ',';
      first = false;
      json += "{\"ssid\":\"";
      for (size_t k = 0; k < ssid.length(); k++) {
        char ch = ssid.charAt(k);
        if (ch == '"' || ch == '\\') json += '\\';
        json += ch;
      }
      json += "\",\"hex\":\"";
      for (size_t k = 0; k < ssid.length(); k++) {
        char hx[3];
        snprintf(hx, sizeof(hx), "%02X", (unsigned char)ssid.charAt(k));
        json += hx;
      }
      json += "\",\"rssi\":";
      json += String((long)WiFi.RSSI(i));
      json += '}';
    }
  }
  if (n >= 0) WiFi.scanDelete();
  json += ']';
  sendHttp(c, 200, "OK", "application/json; charset=utf-8", json.c_str(), json.length());
}

void handleSave(WiFiClient &c, const String &body) {
  char new_ssid[kMaxSsidLen + 1] = {0};
  char new_pass[kMaxPassLen + 1] = {0};
  bool has_ssid = extractFormValue(body, "ssid", new_ssid, sizeof(new_ssid));
  extractFormValue(body, "pass", new_pass, sizeof(new_pass));

  // 中文 SSID 保护：点列表时，浏览器把 UTF-8 文本再编码可能出错。
  // 这里优先用扫描到的原始字节（hex 形式）覆盖，保证连的字节与路由器广播完全一致。
  char hex_buf[67] = {0};
  if (extractFormValue(body, "ssidhex", hex_buf, sizeof(hex_buf)) && hex_buf[0]) {
    size_t hl = strlen(hex_buf);
    if (hl % 2 == 0 && hl / 2 <= kMaxSsidLen) {
      size_t bl = hl / 2;
      uint8_t raw[33];
      bool ok = true;
      for (size_t i = 0; i < bl; i++) {
        int hi = hexVal(hex_buf[i * 2]);
        int lo = hexVal(hex_buf[i * 2 + 1]);
        if (hi < 0 || lo < 0) { ok = false; break; }
        raw[i] = (uint8_t)((hi << 4) | lo);
      }
      if (ok) {
        memcpy(new_ssid, raw, bl);
        new_ssid[bl] = '\0';
        has_ssid = true;
      }
    }
  }

  if (!has_ssid || new_ssid[0] == '\0') {
    sendHttp(c, 400, "Bad Request", "text/plain; charset=utf-8", "missing ssid", 12);
    return;
  }

  setCString(g_pending_ssid, sizeof(g_pending_ssid), new_ssid);
  setCString(g_pending_pass, sizeof(g_pending_pass), new_pass);
  g_has_pending = true;

  if (!savePendingCredentialsInternal()) {
    g_has_pending = false;
    sendHttp(c, 500, "Internal Server Error", "text/plain; charset=utf-8",
             "flash save failed", 17);
    return;
  }

  g_has_pending = false;
  Serial.printf("+WIFI:SAVED,\"%s\"\r\n", escapeField(String(g_saved_ssid)).c_str());

  // 先让手机看到"连接中"页面（轮询 /status 显示连接结果与 IP），再开始连接
  sendHttp(c, 200, "OK", "text/html; charset=utf-8", kConnectingPage, strlen(kConnectingPage));

  // 保留 AP 接口用于显示连接状态；仅断开并重连 STA 接口
  g_save_connect_started_ms = millis();
  g_save_connected_at_ms = 0;
  WiFi.disconnect();   // 仅断开 STA 当前连接，AP 保持在线
  wifiConnectRaw(g_saved_ssid, g_saved_pass);
}

// /status：返回 STA 是否已连上 + 当前 IP，供连接中页面轮询
void handleStatus(WiFiClient &c) {
  bool connected = (WiFi.status() == WL_CONNECTED);
  String ip = connected ? WiFi.localIP().toString() : String("");
  String json = "{\"connected\":" + String(connected ? "true" : "false") +
                ",\"ip\":\"" + ip + "\"}";
  sendHttp(c, 200, "OK", "application/json; charset=utf-8", json.c_str(), json.length());
}

// 保存成功后等待 STA 连上新 WiFi；连上后 AP 再保持一会儿让手机看到 IP，然后关闭配网服务
void checkSaveConnect() {
  if (g_save_connect_started_ms == 0) return;
  wl_status_t st = WiFi.status();
  if (st == WL_CONNECTED) {
    if (g_save_connected_at_ms == 0) {
      g_save_connected_at_ms = millis();
      Serial.printf("+WEBCFG:CONNECTED,IP=%s\r\n", WiFi.localIP().toString().c_str());
    }
    if ((int32_t)(millis() - g_save_connected_at_ms) >= (int32_t)kPostSaveApHoldMs) {
      g_save_connect_started_ms = 0;
      exitCurrentMode(true);
    }
    return;
  }
  // 连不上则超时关闭配网，交给自动兜底重试
  if ((int32_t)(millis() - g_save_connect_started_ms) >= (int32_t)kPostSaveTimeoutMs) {
    g_save_connect_started_ms = 0;
    Serial.println("+WEBCFG:CONNECT_FAILED");
    exitCurrentMode(true);
  }
}

void processWebClient() {
  if (!g_http_started) return;
  WiFiClient client = g_http_server.available();
  if (!client) return;

  uint32_t deadline = millis() + 4000;
  String req_line;
  if (!readHttpLine(client, req_line, deadline) || req_line.length() == 0) {
    client.stop();
    return;
  }

  // 读取剩余请求头，直到空行；只关心 Content-Length
  unsigned long content_length = 0;
  for (int i = 0; i < 24; i++) {
    String line;
    if (!readHttpLine(client, line, deadline)) break;
    if (line.length() == 0) break;
    if (line.length() >= 15 && line.substring(0, 15).equalsIgnoreCase("Content-Length:")) {
      String cl_str = line.substring(15);
      cl_str.trim();
      content_length = (unsigned long)cl_str.toInt();
    }
  }

  int sp = req_line.indexOf(' ');
  String method = (sp < 0) ? String("") : req_line.substring(0, sp);
  int sp2 = req_line.indexOf(' ', sp + 1);
  String path = (sp < 0) ? String("") : req_line.substring(sp + 1, (sp2 < 0) ? req_line.length() : sp2);
  int q = path.indexOf('?');
  if (q >= 0) path = path.substring(0, q);

  touchActivity();

  if (method == "GET" && path == "/scan") {
    handleScan(client);
  } else if (method == "GET" && path == "/status") {
    handleStatus(client);
  } else if (method == "GET") {
    // 任意 GET 路径都返回配网页：手机连上热点后的门户检测会请求各种路径，
    // 这样会自动弹出配网页，无需手动输入 IP
    sendHttp(client, 200, "OK", "text/html; charset=utf-8", kIndexPage, strlen(kIndexPage));
  } else if (method == "POST" && path == "/save") {
    char body[512];
    uint32_t body_deadline = millis() + 5000;   // body 单独计时，避免手机慢速上行超时
    readHttpBody(client, body, sizeof(body), content_length, body_deadline);
    handleSave(client, String(body));
    return;   // handleSave 内部已进入"连接中"状态
  } else {
    sendHttp(client, 404, "Not Found", "text/plain; charset=utf-8",
             kNotFoundPage, strlen(kNotFoundPage));
  }
  client.stop();
}

// 兜底 DNS：把所有域名解析到 192.168.4.1，让手机自动弹出配网页
void processDns() {
  if (!g_dns_started) return;
  size_t len = g_dns.parsePacket();
  if (len == 0) return;
  uint8_t pkt[512];
  size_t read_len = g_dns.read(pkt, sizeof(pkt));
  if (read_len < 12) return;

  // 诊断：打印前几个查询的域名，确认手机是否在用我们的 DNS（判断自动弹出失效原因）
  if (g_dns_query_count < 5) {
    char name[64];
    size_t p = 12;
    size_t o = 0;
    while (p < read_len && o < sizeof(name) - 1) {
      uint8_t l = pkt[p];
      if (l == 0) break;
      if (l > 63 || p + 1 + l > read_len) break;
      if (o) name[o++] = '.';
      for (uint8_t i = 0; i < l && o < sizeof(name) - 1; i++) name[o++] = (char)pkt[p + 1 + i];
      p += 1 + l;
    }
    name[o] = '\0';
    Serial.printf("+DNS:QUERY,%lu,%s\r\n", (unsigned long)(g_dns_query_count + 1), name);
  }
  g_dns_query_count++;

  pkt[2] = 0x81; pkt[3] = 0x80;   // 标准应答
  pkt[6] = 0; pkt[7] = 1;         // 回答计数 = 1

  size_t qpos = 12;
  while (qpos < read_len) {
    uint8_t l = pkt[qpos];
    if (l == 0) { qpos++; break; }
    qpos += 1 + l;
  }
  qpos += 4;   // 跳过 QTYPE + QCLASS
  if (qpos + 16 > (size_t)sizeof(pkt)) return;

  pkt[qpos++] = 0xC0; pkt[qpos++] = 0x0C;   // 指针指向 QNAME
  pkt[qpos++] = 0x00; pkt[qpos++] = 0x01;   // TYPE A
  pkt[qpos++] = 0x00; pkt[qpos++] = 0x01;   // CLASS IN
  pkt[qpos++] = 0x00; pkt[qpos++] = 0x00;   // TTL
  pkt[qpos++] = 0x00; pkt[qpos++] = 0x3C;   // 60s
  pkt[qpos++] = 0x00; pkt[qpos++] = 0x04;   // RDLEN = 4
  pkt[qpos++] = 192; pkt[qpos++] = 168; pkt[qpos++] = 4; pkt[qpos++] = 1;

  g_dns.beginPacket(g_dns.remoteIP(), g_dns.remotePort());
  g_dns.write(pkt, qpos);
  g_dns.endPacket();
}

void commandHelp() {
  Serial.println("+HELP:#WIFI_UART_CFG#");
  Serial.println("+HELP:AT");
  Serial.println("+HELP:AT+HELP");
  Serial.println("+HELP:AT+WSCAN");
  Serial.println("+HELP:AT+WSET=\"<ssid>\",\"<password>\"");
  Serial.println("+HELP:AT+WSAVE");
  Serial.println("+HELP:AT+WINFO?");
  Serial.println("+HELP:AT+WEXIT");
  printOk();
}

// 异步扫描状态
bool g_scan_pending = false;

void commandScan() {
  Serial.println("+WSCAN:START");

  // 停止连接但保持 STA 模式，让射频空闲用于扫描
  WiFi.disconnect(false);
  WiFi.mode(WIFI_STA);
  delay(300);  // 等待射频稳定

  int count = WiFi.scanNetworks(false, true);
  if (count < 0) {
    printError(4, "SCAN_FAILED");
    return;
  }

  for (int i = 0; i < count; i++) {
    String ssid = escapeField(WiFi.SSID(i));
    int32_t rssi = WiFi.RSSI(i);
    const char *auth = authToText((wifi_auth_mode_t)WiFi.encryptionType(i));
    int32_t channel = WiFi.channel(i);
    Serial.printf("+WSCAN:ITEM,%d,\"%s\",%ld,%s,%ld\r\n", i, ssid.c_str(), (long)rssi, auth, (long)channel);
  }
  WiFi.scanDelete();
  Serial.printf("+WSCAN:END,%d\r\n", count);
  printOk();
}

void processScanResult() {
  // 同步扫描，无需轮询
}

void commandSet(const String &line) {
  const String prefix = "AT+WSET=";
  if (!line.startsWith(prefix)) {
    printError(2, "BAD_PARAMS");
    return;
  }

  size_t pos = prefix.length();
  String ssid;
  String pass;

  if (!parseQuoted(line, &pos, &ssid)) {
    printError(2, "BAD_PARAMS");
    return;
  }
  if (pos >= line.length() || line.charAt(pos) != ',') {
    printError(2, "BAD_PARAMS");
    return;
  }
  pos++;
  if (!parseQuoted(line, &pos, &pass)) {
    printError(2, "BAD_PARAMS");
    return;
  }
  if (pos != line.length()) {
    printError(2, "BAD_PARAMS");
    return;
  }

  if (ssid.length() == 0 || ssid.length() > kMaxSsidLen || pass.length() > kMaxPassLen) {
    printError(2, "BAD_PARAMS");
    return;
  }

  setString(g_pending_ssid, sizeof(g_pending_ssid), ssid);
  setString(g_pending_pass, sizeof(g_pending_pass), pass);
  g_has_pending = true;

  String escaped = escapeField(ssid);
  Serial.printf("+WSET:OK,SSID=\"%s\",PWD_LEN=%u\r\n", escaped.c_str(), (unsigned)pass.length());
  printOk();
}

void commandSave() {
  if (!g_has_pending) {
    printError(2, "NO_PENDING_CREDENTIALS");
    return;
  }

  if (!savePendingCredentialsInternal()) {
    printError(5, "FLASH_SAVE_FAIL");
    return;
  }

  Serial.println("+WSAVE:OK");
  printOk();
  String escaped = escapeField(String(g_saved_ssid));
  Serial.printf("+WIFI:CONNECTING,\"%s\"\r\n", escaped.c_str());

  WiFi.disconnect(false, true);
  wifiConnectRaw(g_saved_ssid, g_saved_pass);
}

void commandInfo() {
  wl_status_t status = WiFi.status();
  Serial.printf(
    "+WINFO:MODE=%s,CONNECTED=%d,SAVED=%d,PENDING=%d\r\n",
    (g_mode == ConfigMode::Uart) ? "UART" : (g_mode == ConfigMode::Web ? "WEB" : "NONE"),
    status == WL_CONNECTED ? 1 : 0,
    g_saved_ssid[0] ? 1 : 0,
    g_has_pending ? 1 : 0
  );

  if (g_saved_ssid[0]) {
    Serial.printf("+WINFO:SAVED_SSID=\"%s\"\r\n", escapeField(String(g_saved_ssid)).c_str());
  }

  if (status == WL_CONNECTED) {
    IPAddress ip = WiFi.localIP();
    Serial.printf("+WINFO:IP=\"%s\",STATE=%s\r\n", ip.toString().c_str(), statusToText(status));
  } else {
    Serial.printf("+WINFO:STATE=%s\r\n", statusToText(status));
  }
  printOk();
}

void handleUartCommand(const String &line) {
  if (line == "AT") { printOk(); return; }
  if (line == "AT+HELP") { commandHelp(); return; }
  if (line == "AT+WSCAN") { commandScan(); return; }
  if (line.startsWith("AT+WSET=")) { commandSet(line); return; }
  if (line == "AT+WSAVE") { commandSave(); return; }
  if (line == "AT+WINFO?") { commandInfo(); return; }
  if (line == "AT+WEXIT") { exitCurrentMode(true); printOk(); return; }
  printError(1, "UNKNOWN_CMD");
}

void processLine(const String &line) {
  if (line.length() == 0) return;
  if (line == kEntryCommand) { enterUartMode(); return; }

  if (g_mode == ConfigMode::Web) {
    if (line == "AT" || line.startsWith("AT+")) printError(3, "BUSY_WEBCFG");
    return;
  }

  if (g_mode != ConfigMode::Uart) {
    if (line == "AT" || line.startsWith("AT+")) printError(3, "NOT_IN_UARTCFG");
    return;
  }

  touchActivity();
  handleUartCommand(line);
}

void processSerial() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      String line = g_line_buffer;
      g_line_buffer = "";
      line.trim();
      processLine(line);
      continue;
    }
    if (g_line_buffer.length() < kMaxLineLen) g_line_buffer += c;
  }
}

void processButton() {
  bool is_down = digitalRead(g_io0_pin) == LOW;

  if (is_down && !g_button_down) {
    g_button_down = true;
    g_long_press_handled = false;
    g_button_down_ms = millis();
    return;
  }

  if (!is_down && g_button_down) {
    g_button_down = false;
    g_long_press_handled = false;
    return;
  }

  if (!is_down || !g_button_down || g_long_press_handled) return;

  if ((millis() - g_button_down_ms) >= g_hold_ms) {
    g_long_press_handled = true;
    enterWebMode();
  }
}

void processTimeout() {
  if (g_mode == ConfigMode::None || g_mode_timeout_ms == 0) return;
  if ((millis() - g_last_activity_ms) < g_mode_timeout_ms) return;

  if (g_mode == ConfigMode::Uart) {
    Serial.println("+UARTCFG:TIMEOUT");
  } else if (g_mode == ConfigMode::Web) {
    Serial.println("+WEBCFG:TIMEOUT");
  }
  exitCurrentMode(false);
}

// ---- 自动兜底配网：上电/退出配网后一段时间连不上 WiFi，自动打开配网 AP ----
void armAutoAp() {
  if (!g_auto_ap_enabled) return;
  g_auto_ap_armed = true;
  g_auto_ap_armed_at_ms = millis();
}

void checkAutoAp() {
  if (!g_auto_ap_enabled || !g_auto_ap_armed) return;
  if (g_mode != ConfigMode::None) return;
  if (WiFi.status() == WL_CONNECTED) {
    g_auto_ap_armed = false;   // 已连上，取消兜底
    return;
  }
  uint32_t delay_ms = g_saved_ssid[0] ? kAutoApDelayMs : kAutoApDelayNoCredsMs;
  if ((int32_t)(millis() - g_auto_ap_armed_at_ms) < (int32_t)delay_ms) return;
  g_auto_ap_armed = false;
  Serial.println("+WEBCFG:AUTO_FALLBACK");
  enterWebMode();
}

} // namespace

// 用底层 ESP-IDF 接口直接连接：绕过 Arduino WiFi.begin() 对非 ASCII/UTF-8 SSID 的处理，
// 确保 SSID 字节与路由器广播完全一致（中文 WiFi 名也能连上）。
// 主程序开机重连 / network_layer 断线重连也复用此函数。
void wifiConnectRaw(const char *ssid, const char *pass) {
  if (ssid == nullptr || ssid[0] == '\0') return;
  wifi_config_t conf;
  memset(&conf, 0, sizeof(conf));
  size_t sl = strlen(ssid);
  if (sl > 32) sl = 32;
  memcpy(conf.sta.ssid, ssid, sl);
  if (pass != nullptr) {
    size_t pl = strlen(pass);
    if (pl > 64) pl = 64;
    memcpy(conf.sta.password, pass, pl);
  }
  if (esp_wifi_set_config(WIFI_IF_STA, &conf) != ESP_OK) {
    Serial.println("+WIFI:SETCFG_FAILED");
    return;
  }
  if (esp_wifi_connect() != ESP_OK) {
    Serial.println("+WIFI:CONNECT_FAILED");
  }
}

void wifiCfgInit(uint8_t io0_pin, unsigned long hold_ms, unsigned long mode_timeout_ms) {
  g_io0_pin = io0_pin;
  g_hold_ms = hold_ms;
  g_mode_timeout_ms = mode_timeout_ms;
  g_default_timeout_ms = mode_timeout_ms;
  g_mode = ConfigMode::None;
  g_has_pending = false;
  g_line_buffer = "";

  pinMode(g_io0_pin, INPUT_PULLUP);
  loadSavedCredentialsInternal();
  armAutoAp();   // 上电即开始监控：连不上 WiFi 就自动开配网 AP
}

void wifiCfgPoll(void) {
  processButton();
  processSerial();
  processScanResult();
  if (g_mode == ConfigMode::Web) {
    processDns();
    processWebClient();
  }
  checkSaveConnect();
  processTimeout();
  checkAutoAp();
}

void wifiCfgLoadBootCredentials(char *ssid_out, size_t ssid_len, char *pass_out, size_t pass_len) {
  if (ssid_out && ssid_len > 0) ssid_out[0] = '\0';
  if (pass_out && pass_len > 0) pass_out[0] = '\0';

  if (g_saved_ssid[0]) {
    if (ssid_out) setCString(ssid_out, ssid_len, g_saved_ssid);
    if (pass_out) setCString(pass_out, pass_len, g_saved_pass);
  }
}

bool wifiCfgIsWebModeActive(void) {
  return g_mode == ConfigMode::Web;
}

void wifiCfgRegisterModeChangeCb(void (*cb)(bool entering_config)) {
  g_mode_change_cb = cb;
}
