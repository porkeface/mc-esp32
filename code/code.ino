// SPDX-License-Identifier: GPL-3.0-only
// Attribution and modification details are documented in ../NOTICE.

/**
 * ESP32MC - Minecraft Java Server on ESP32
 * 协议版本 26.1.2 / 775
 */

#include <Arduino.h>
#include <WiFi.h>
#include <esp_system.h>
#include "mc_server.h"
#include "wifi_config.h"
#include "packet_codec.h"

static const uint16_t MC_PORT = 25565;
static const uint8_t kWebCfgButtonPin = 0;      // IO0 / BOOT 键
static const uint8_t kLedPin = 9;               // IO9 活动灯

// ---- 简易 LED 驱动 ----
static bool s_led_enabled = false;
static uint32_t s_led_off_at_ms = 0;
static const uint32_t kLedPulseMs = 35;
static const uint32_t kLedBlinkMs = 400;
static bool s_led_blink = false;        // 配网模式：慢闪提示
static uint32_t s_led_blink_at_ms = 0;
static bool s_led_blink_state = false;
static uint32_t s_led_heartbeat_at_ms = 0;          // 已连接时的心跳提示
static const uint32_t kLedHeartbeatMs = 2000;       // 每 2s 闪一下
static const uint32_t kLedHeartbeatPulseMs = 60;

static void ledBegin() {
  pinMode(kLedPin, OUTPUT);
  digitalWrite(kLedPin, HIGH);  // 熄灭（高电平灭）
}

static void ledSetEnabled(bool en) {
  s_led_enabled = en;
  if (!en) {
    s_led_off_at_ms = 0;
    digitalWrite(kLedPin, HIGH);  // 熄灭
  }
}

// 在 loop 里调用，处理脉冲超时熄灭 / 配网慢闪
static void ledTick() {
  if (s_led_blink) {
    if ((int32_t)(millis() - s_led_blink_at_ms) >= kLedBlinkMs) {
      s_led_blink_at_ms = millis();
      s_led_blink_state = !s_led_blink_state;
      digitalWrite(kLedPin, s_led_blink_state ? LOW : HIGH);  // 低亮高灭
    }
    return;   // 配网模式不处理脉冲
  }
  if (s_led_off_at_ms && (int32_t)(millis() - s_led_off_at_ms) >= 0) {
    s_led_off_at_ms = 0;
    if (s_led_enabled) digitalWrite(kLedPin, HIGH);  // 熄灭
  }
  // 已连接时的心跳：空闲每 2s 闪一下，直观提示"WiFi 已连接"
  if (s_led_enabled && s_led_off_at_ms == 0 &&
      (int32_t)(millis() - s_led_heartbeat_at_ms) >= (int32_t)kLedHeartbeatMs) {
    s_led_heartbeat_at_ms = millis();
    digitalWrite(kLedPin, LOW);                        // 点亮一下
    s_led_off_at_ms = millis() + kLedHeartbeatPulseMs;
  }
}

// 发一次短脉冲（有数据收发时调用）
static void ledPulse() {
  if (!s_led_enabled) return;
  digitalWrite(kLedPin, LOW);  // 点亮
  s_led_off_at_ms = millis() + kLedPulseMs;
}
// ---- LED 驱动结束 ----

static MinecraftServer server(MC_PORT);
static bool server_started = false;

static const char *resetReasonString(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_UNKNOWN:   return "unknown";
    case ESP_RST_POWERON:   return "power_on";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "int_wdt";
    case ESP_RST_TASK_WDT:  return "task_wdt";
    case ESP_RST_WDT:       return "other_wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "sdio";
    default:                return "unmapped";
  }
}

void WiFiEvent(WiFiEvent_t event) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      Serial.print("WiFi connected, IP: ");
      Serial.println(WiFi.localIP());
      ledSetEnabled(true);
      // WiFi（重）连接成功时总是重建 MC 服务器：配网/切模式后旧 socket 已失效
      {
        char ssid[33] = {}, pass[65] = {};
        wifiCfgLoadBootCredentials(ssid, sizeof(ssid), pass, sizeof(pass));
        server.stop();
        server.begin(ssid, pass);
        server_started = true;
      }
      break;

    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      Serial.println("WiFi disconnected...");
      ledSetEnabled(false);
      // 不立即 reconnect，交给 network_layer.poll() 的重试逻辑处理
      break;

    default:
      break;
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);

  esp_reset_reason_t reset_reason = esp_reset_reason();
  Serial.println("\nESP32MC starting...");
  Serial.printf("Reset reason: %d (%s)\n", (int)reset_reason, resetReasonString(reset_reason));
  Serial.printf("Free heap on boot: %u bytes\n", ESP.getFreeHeap());

  ledBegin();

  // 有数据包收发时触发 LED 脉冲
  g_packet_activity_cb = []() { ledPulse(); };

  wifiCfgInit(kWebCfgButtonPin, 3000, 180000);

  // 进入/退出配网模式时：重置 MC 服务器、LED 慢闪提示
  wifiCfgRegisterModeChangeCb([](bool entering_config) {
    if (entering_config) {
      server.stop();              // 关闭监听 socket（WiFi 模式切换后旧 socket 会失效）
      server_started = false;
      s_led_blink = true;
      s_led_blink_at_ms = millis();
      s_led_blink_state = true;
    } else {
      s_led_blink = false;
      digitalWrite(kLedPin, HIGH);  // 熄灭
    }
  });

  char wifi_ssid[33] = {};
  char wifi_pass[65] = {};
  wifiCfgLoadBootCredentials(wifi_ssid, sizeof(wifi_ssid), wifi_pass, sizeof(wifi_pass));

  WiFi.onEvent(WiFiEvent);
  WiFi.mode(WIFI_STA);

  if (wifi_ssid[0]) {
    Serial.printf("Connecting to saved WiFi: %s\n", wifi_ssid);
    wifiConnectRaw(wifi_ssid, wifi_pass);
  } else {
    Serial.println("WiFi not configured. Config AP will auto-start (~15s). Hold BOOT 3s for manual entry.");
  }
}

void loop() {
  wifiCfgPoll();
  ledTick();
  if (server_started) {
    server.poll();
  }
  vTaskDelay(1);
}
