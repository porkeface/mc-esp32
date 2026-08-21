// SPDX-License-Identifier: GPL-3.0-only
// Attribution and modification details are documented in ../NOTICE.

#ifndef WIFI_CONFIG_H
#define WIFI_CONFIG_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

void wifiCfgInit(uint8_t io0_pin, unsigned long hold_ms, unsigned long mode_timeout_ms);
void wifiCfgPoll(void);
void wifiCfgLoadBootCredentials(char *ssid_out, size_t ssid_len, char *pass_out, size_t pass_len);
bool wifiCfgIsWebModeActive(void);

// 用底层 ESP-IDF 接口直连 WiFi：绕过 Arduino WiFi.begin() 对非 ASCII/UTF-8 SSID 的处理，
// 确保 SSID 字节与路由器广播完全一致（中文 WiFi 名也能连上）。
// 所有用已存凭据发起连接的地方（网页保存、开机重连、断线重连）都应调用它。
void wifiConnectRaw(const char *ssid, const char *pass);

// 注册模式切换回调：进入(entering_config=true)/退出(false)任意配置模式时通知主程序。
// 主程序可借此重置 MC 服务器、做 LED 提示等。
void wifiCfgRegisterModeChangeCb(void (*cb)(bool entering_config));

#endif
