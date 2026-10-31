# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

架构约定、硬件映射与编辑检查清单的权威来源是 `AGENTS.md`（下方导入），HTTP 契约以 `API.md` 为准。本文件只补充命令与跨文件的整体结构。

@AGENTS.md

## 常用命令

```bash
# 依赖
arduino-cli lib install "Adafruit AHTX0"

# 编译 / 烧录（分区表来自 partitions.csv；FQBN 里的 min_spiffs 只影响大小检查；端口按实际修改）
arduino-cli compile --fqbn "esp32:esp32:esp32c3:PartitionScheme=min_spiffs,CDCOnBoot=cdc" SunBox.ino
arduino-cli upload -p COM3 --fqbn "esp32:esp32:esp32c3:PartitionScheme=min_spiffs,CDCOnBoot=cdc" SunBox.ino

# 内置 Web UI：把 web/**/*.gz 编成 web_assets.gz.h（脚本不负责压缩，*.gz 需自行 gzip -9 生成）
powershell tools/gen_web_assets.ps1

# OTA 升级（首次 USB 烧录之后）
curl -F "firmware=@build/esp32.esp32.esp32c3/SunBox.ino.bin" http://<设备IP>/api/firmware
```

- `arduino-cli` 不在 PATH 时，可以用 Arduino IDE 自带的：`%LOCALAPPDATA%\Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe`。完整编译约 3 分钟。
- 无测试、无 lint。验证方式：串口日志（115200，ESP32-C3 需开启 `USB CDC On Boot`）+ `curl http://<设备IP>/api/status`。
- 编译输出的 “Maximum is 1966080 bytes” 是菜单方案的值。`partitions.csv` 里 app 分区实际是 1835008 字节（1.75MB），判断固件是否放得下要以这个为准。
- `tools/*.ps1` 必须保持纯 ASCII：Windows PowerShell 5.1 会把无 BOM 的 UTF-8 当 GBK 读，非 ASCII 字符会导致解析失败。

## 跨文件结构要点

- **`web_assets.gz.h` 是可选的生成文件（已 gitignore）**。`SunBox.ino` 用 `__has_include` 检测：存在则 `WEB_UI_ENABLED=1`，从 PROGMEM 提供内置 UI；不存在则 `/` 回退为 JSON 说明。所以全新 clone 不生成头文件也能编译。内置资源相关代码都要放在 `#if WEB_UI_ENABLED` 内。
- LittleFS 只有一个分区，同时存两类数据：`/www`（上传的网页，含 `/www.new`、`/www.old` 暂存目录）和 `/hist`（温湿度历史）。`POST /api/webui/reset` 只删网页，`POST /api/history/clear` 只删历史。
- 网页 UI 有两个来源：经 `/update` 上传到 LittleFS `/www` 的版本优先，其次是内置版本。`web/**/*.gz` 与 `build/`（IDE 导出的二进制）均不入库。
- `/wifi`（配网）和 `/update`（上传）页面都以 PROGMEM 字符串内置在固件中，不依赖 `web/` 下的前端，所以网页 UI 坏了也能救回来。
- Arduino 会为 `.ino` 自动生成函数原型：在函数定义上写 `extern "C"` 会导致编译错误。需要 C 链接时，把声明放在文件顶部，定义处不加（见 `verifyRollbackLater`）。
- 编译期配置（I2C 引脚、`RELAY_ACTIVE_LOW`、NTP/时区、`AP_PASSWORD`、`FIRMWARE_VERSION`）与运行时 NVS 配置（WiFi、规则、继电器引脚）的划分见 `SETUP.md`。

## 已知文档不一致

`AGENTS.md` 和 `API.md` 的 Notes 称继电器低电平有效（`RELAY_ACTIVE_LOW = true`），但 `SunBox.ino` 当前为 `false`，`SETUP.md` 也记为 `false`。以代码为准；改继电器极性前先向用户确认实际模块的极性。
