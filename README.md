# ESP32MC

> 在 **ESP32-S3** 上跑 Minecraft Java 服务器，协议 26.1.2 / 775（对应 Java 1.21.4）。

[![Release](https://img.shields.io/github/v/release/porkeface/mc-esp32)](https://github.com/porkeface/mc-esp32/releases)

---

## 概述

本固件让一块 **ESP32-S3**（4MB Flash）成为一台完整的 Minecraft Java 服务器。
连上游戏后可以移动、挖掘、放置、合成——看起来就像一台普通的 MC 服务器，但这一切运行在一块内存只有 512KB 的单片机上。

## 硬件要求

| 项目 | 要求 |
|------|------|
| 开发板 | ESP32-S3（4MB Flash 及以上） |
| 烧录接口 | USB 串口（端口号以电脑实际识别为准） |
| 供电 | USB 5V / 电池 |

## 快速开始

### 方式一：下载固件刷入（推荐）

1. 去 [Releases](https://github.com/porkeface/mc-esp32/releases) 下载最新版 `esp32mc-v1.1.0-firmware.zip`
2. 解压得到 4 个 `.bin` 文件
3. 一键烧录整包（`merged.bin` 是完整 4MB 镜像，从 `0x0000` 开始刷，一条命令全搞定）：

```bash
# 方式一：arduino-cli（先编译一个草图以获得烧录上下文）
arduino-cli compile --fqbn esp32:esp32:esp32s3 code/
arduino-cli upload -p <你的串口号> --fqbn esp32:esp32:esp32s3 code/ --input-dir <解压后的固件目录>

# 方式二：esptool 直接刷 merged.bin（推荐，最简单）
esptool.py --port <你的串口号> write_flash 0x0 esp32mc_esp32s3_merged.bin

# 注：<你的串口号> 以电脑设备管理器识别为准（如 COM3 / COM5 / COM9，每台电脑都不同）
```

4. 上电后，设备创建 WiFi 热点 `ESP32MC-Config`
5. **手机**连接该热点 → 浏览器访问 `192.168.4.1`（部分手机可能自动弹出配网页）
6. 配网：点选 WiFi 名 → 输密码 → 保存
7. 设备自动连接 WiFi 并启动服务器，客户端进游戏

### 方式二：从源码构建

```bash
# 克隆仓库
git clone https://github.com/porkeface/mc-esp32.git
cd mc-esp32

# 用仓库自带的 arduino-cli 编译（仓库附带的为 Windows 版）
./arduino-cli/arduino-cli.exe compile --fqbn esp32:esp32:esp32s3 code/
```

## 功能特性

- ✅ **网页配网**——手机连热点 `ESP32MC-Config`，点选 WiFi 名、输密码，不需要连电脑
- ✅ **中文 WiFi 名修复**——ESP-IDF 底层直连，非 ASCII SSID 也能正常连接
- ✅ **开机自动重连 / 断线重连**
- ✅ **Minecraft Java 协议 26.1.2 / 775**
- ✅ **基础游戏逻辑**——移动、挖掘、放置、合成

## 仓库结构

```
mc-esp32/
├── arduino-cli/              ← arduino-cli 构建工具链
│   ├── arduino-cli.exe
│   └── LICENSE.txt
├── code/                     ← 固件源码（20 个文件）
│   ├── code.ino              主程序入口
│   ├── wifi_config.*         WiFi 配网 / 底层直连（中文 SSID 支持）
│   ├── mc_server.*           Minecraft 服务器核心
│   ├── packet_codec.*        数据包编解码
│   ├── game_state.*          游戏状态管理
│   ├── terrain.*             地形生成
│   ├── procedures.*          游戏流程逻辑
│   ├── crafting.*            合成系统
│   └── registries.*          物品/方块/生物注册表
├── LICENSE                   ← GPLv3
├── NOTICE                    ← 版权声明
└── README.md                 ← 本文件
```

## 固件版本

| Release | 代码版本 | 说明 |
|---------|----------|------|
| [v1.0.0](https://github.com/porkeface/mc-esp32/releases/tag/mc-esp32-v1.0.0) | 原始版本 | GYGKHD 发布的三份附件（原始固件 + 源码 + exe，相互独立） |
| [v1.1.0](https://github.com/porkeface/mc-esp32/releases/tag/mc-esp32-v1.1.0) | v4 网页配网版 | 当前版本：网页配网、中文 WiFi 修复、底层 ESP-IDF 直连 |

## 版权与致谢

原始项目：[bareiron](https://github.com/p2r3/bareiron)（GPLv3）。
[ESP32-MC](https://github.com/GYGKHD/ESP32-MC) 由 **GYGKHD** 基于 bareiron 修改而来。
本仓库为 ESP32-MC 的派生副本，由 **porkeface** 整理并发布。

本软件为自由软件，遵循 GNU General Public License v3.0 发布。
详见 [NOTICE](NOTICE) 和 [LICENSE](LICENSE)。