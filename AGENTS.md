# AGENTS.md

面向 AI 编码助手的项目指南。修改本仓库前请先阅读。

## 项目简介

SunBox 是一个基于 **ESP32 的 Arduino 单文件项目**（`SunBox.ino`），用于爬宠/动物饲养箱的昼夜温度控制。通过 AHT20 传感器读温湿度，按昼夜时间表和温度阈值用继电器控制加热灯与 UVB 灯，并暴露 HTTP API 供查询与配置。

HTTP API 的完整契约（端点、字段、校验规则、示例）见 [`API.md`](./API.md)。**修改 API 相关代码时以 `API.md` 为准，二者必须保持一致；若改了行为，请同步更新 `API.md`。**

## 构建与烧录

- 平台：ESP32（板子支持包，如 `esp32` by Espressif）。
- 用 Arduino IDE 或 `arduino-cli` 编译烧录 `SunBox.ino`。
- 依赖库：`Adafruit AHTX0`（Adafruit AHTX0 库会带入 Adafruit BusIO、Unified Sensor）。其余 `WiFi` / `WebServer` / `Preferences` / `Wire` / `time` 均为 ESP32 内置。
- 烧录前必须把顶部的 `WIFI_SSID` / `WIFI_PASSWORD` 改为真实凭据。
- 串口监视器波特率：`115200`。

> 本仓库无 CI / 测试套件。验证靠硬件上电后的串口日志与 `/api/status` 返回。

## 硬件映射（改引脚要同时改这里和 API.md）

| 用途 | 宏 / 常量 | 引脚 |
| --- | --- | --- |
| AHT20 I2C SDA | `I2C_SDA_PIN` | IO1 |
| AHT20 I2C SCL | `I2C_SCL_PIN` | IO0 |
| 继电器1 白天加热 | `RELAY_DAY_HEAT_PIN` | IO3（可经 `/api/pins` 配置） |
| 继电器2 夜间加热 | `RELAY_NIGHT_HEAT_PIN` | IO4（可经 `/api/pins` 配置） |
| 继电器3 白天 UVB | `RELAY_DAY_UVB_PIN` | IO5（可经 `/api/pins` 配置） |
| 继电器4 预留 | `RELAY_RESERVED_PIN` | IO7（可经 `/api/pins` 配置） |

继电器为**低电平有效**：`RELAY_ACTIVE_LOW = true`。**一律通过 `setRelay(pin, on)` 操作继电器**，不要直接 `digitalWrite`，否则极性会反。继电器引脚不再是 `const`，运行时可经 `POST /api/pins` 配置并持久化（默认值见 `DEFAULT_RELAY_*_PIN`）。

## 架构与关键约定（务必遵守）

- **单文件、分区清晰**：常量 → `ControlConfig`/`ModeRule` 结构 → 工具函数 → 配置持久化 → 温控逻辑 → JSON 构建 → HTTP handler → 网络/时间/传感器 → `setup()`/`loop()`。新增功能请沿用该顺序与命名风格。
- **无 JSON 库**：不要引入 `ArduinoJson`。JSON 通过 `String` 拼接构建（`buildStatusJson` / `buildRulesJson` / `buildPinsJson`），解析用自写的 `tryReadJsonString` / `tryReadJsonFloat` / `tryReadJsonInt` / `tryReadJsonBool`（基于子串查找的轻量实现）。新增字段请扩展这些函数，不要新增解析器。
- **配置存储**：用 `Preferences`，命名空间固定为 `"sunbox"`。键名见 `loadConfig()` / `saveConfig()` / `loadPins()` / `savePins()`。
- **时间表示**：内部一律存“自午夜起的分钟数”（`int`，0–1439），只在 API 边界用 `minuteToTimeString` / `parseTimeToMinutes` 与 `HH:MM` 互转。**不要在内部逻辑里直接处理字符串时间。**
- **温控采用角色驱动（role-based）+ 滞回（hysteresis）**：每个继电器在每个模式下有一个角色 `ROLE_OFF(0)` / `ROLE_ON(1)` / `ROLE_HEAT(2)`，由 `ModeRule` 承载。`HEAT` 角色经 `computeRelayState(role, temp, minT, maxT, current)` 计算：低于 `minTemp` 开、高于 `maxTemp` 关、区间内保持原状（滞回）。改阈值/角色逻辑时务必通过 `computeRelayState`，保留滞回与 `NAN` 安全路径，避免继电器频繁抖动。
- **控制优先级**（高→低）：总开关关（`powerEnabled=false`，全断并锁定）→ 手动覆盖期（`millis()<manualOverrideEndTime`，用 `manual*` 值）→ 按当前模式规则自动控制。逻辑集中在 `controlTemperature()`。
- **`loop()` 必须非阻塞**：用 `millis()` + `last*Time` 计时变量调度（采样 1s、状态日志 5s、WiFi 重试 3s）。**禁止在 `loop()` 里用 `delay()` 长阻塞**（`setup()` 中的 `delay(1000)` 除外），否则会卡死 HTTP 服务与温控。
- **传感器不可用哨兵**：温度/湿度读数用 `NAN` 表示不可用，JSON 序列化用 `floatJsonValue()` 输出 `null`，判断用 `isnan()`。`HEAT` 角色在温度为 `NAN` 时保持关闭（安全默认）。
- **昼夜模式判定**：由 `determineIsDayMode()` + `isTimeInRange()` 处理跨午夜区间。NTP 未同步时**默认按白天模式**（避免加热全关）。
- **继电器引脚可配置**：`RELAY_*_PIN` 不再是 `const`，而是运行时可经 `POST /api/pins` 配置并持久化的变量；出厂默认值在 `DEFAULT_RELAY_*_PIN` 常量。引脚校验白名单见 `isValidRelayPin()`（ESP32-C3 安全 GPIO）。
- **Web UI 远程热更新（无文件系统）**：识别到远端有新版本后，用 `HTTPClient` 从 `manifestUrl` 拉 manifest，按其中条目把 gzip 资源下载到 **RAM**（`remoteAssets[]`），原子替换内置 UI。资源仅驻内存、重启丢失，故开机/轮询重新检查。服务优先级：远端 `remoteAssets` > 内置 `WEB_ASSETS`（PROGMEM）。更新走**非阻塞状态机** `tickWebUpdate()`（`FETCH_MANIFEST→DOWNLOAD→APPLY→DONE`，每次 `loop()` 至多一个网络事务，失败→`ERROR` 并保留旧资源，绝不半空）。仅 HTTP（`http://`），不支持 HTTPS。相关：`loadWebUiConfig`/`saveWebUiConfig`（Preferences 键 `mfUrl`/`wuiInt`/`wuiVer`）、`downloadToBuffer`、`parseManifest`、`verifySha256Hex`、`requestWebUpdate`、`handleWebUpdateSchedule`。manifest 由 `tools/gen_web_manifest.ps1` 生成（契约见 `API.md` 的 Web UI Remote Update 节）。新增 web 资源/改路径映射时，`gen_web_assets.ps1` 与 `gen_web_manifest.ps1` 的 `Get-UrlPath` 必须保持一致。
- **常量风格**：引脚用 `uint8_t`，时间间隔用 `unsigned long` + `_MS` 后缀常量，字符串常量用 `const char*`。

## 编辑检查清单

提交改动前自检：
- [ ] 改了引脚/继电器/时间/温度/角色字段 → `API.md` 是否同步？
- [ ] 新增/修改 API 字段 → `buildStatusJson` / `buildRulesJson` / `buildPinsJson` 与 handler 是否都更新？
- [ ] 动了阈值或模式逻辑 → 是否走 `computeRelayState`？滞回行为是否保留？`NAN` 路径是否安全？
- [ ] `loop()` 里没有引入阻塞调用。
- [ ] 没有直接 `digitalWrite` 继电器引脚（应走 `setRelay`）。
- [ ] 动了 web UI 远程更新逻辑 → 是否走 `tickWebUpdate` 状态机？每个网络事务是否控制在一次 `loop()` 内？失败路径是否保留旧 `remoteAssets` 不被清空？是否在 `API.md` 的 Web UI Remote Update 节同步了 manifest 字段/契约？
- [ ] 改了 web 资源或路径映射 → `tools/gen_web_assets.ps1` 与 `tools/gen_web_manifest.ps1` 的 `Get-UrlPath` 是否一致？manifest 的 `version` 是否需要 bump？
