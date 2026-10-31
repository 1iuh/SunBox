# AGENTS.md

面向 AI 编码助手的项目指南。修改本仓库前请先阅读。

## 项目简介

SunBox 是一个基于 **ESP32 的 Arduino 单文件项目**（`SunBox.ino`），用于爬宠/动物饲养箱的昼夜温度控制。通过 AHT20 传感器读温湿度，按昼夜时间表和温度阈值用继电器控制加热灯与 UVB 灯，并暴露 HTTP API 供查询与配置。

HTTP API 的完整契约（端点、字段、校验规则、示例）见 [`API.md`](./API.md)。**修改 API 相关代码时以 `API.md` 为准，二者必须保持一致；若改了行为，请同步更新 `API.md`。**

## 构建与烧录

- 平台：ESP32（板子支持包，如 `esp32` by Espressif）。
- 用 Arduino IDE 或 `arduino-cli` 编译烧录 `SunBox.ino`。
- 依赖库：`Adafruit AHTX0`（Adafruit AHTX0 库会带入 Adafruit BusIO、Unified Sensor）。其余 `WiFi` / `WebServer` / `DNSServer` / `Preferences` / `Update` / `LittleFS` / `Wire` / `time` 均为 ESP32 内置。
- **分区表由仓库根目录的 `partitions.csv` 决定**：两个 1.75MB OTA app 分区 + 384KB LittleFS（上传的网页 + 历史记录）。Arduino 发现 sketch 目录下有 `partitions.csv` 就会使用它，IDE 的 Partition Scheme 菜单不起作用。FQBN 仍写 `PartitionScheme=min_spiffs`，只是为了让编译时的大小检查接近实际值：编译输出的上限显示为 1.9MB，实际上限是 1.75MB（`0x1C0000`）。改分区表只能 USB 烧录。
- WiFi 凭据不写在源码里：运行时经配网热点 / `POST /api/wifi` 存 NVS。`DEFAULT_WIFI_*` 保持为空，**不要提交真实凭据**。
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
- **配置存储**：用 `Preferences`，命名空间固定为 `"sunbox"`。键名见 `loadConfig()` / `saveConfig()` / `loadPins()` / `savePins()` / `loadWifiConfig()` / `saveWifiConfig()`（`wSsid`/`wPass`）。
- **时间表示**：内部一律存“自午夜起的分钟数”（`int`，0–1439），只在 API 边界用 `minuteToTimeString` / `parseTimeToMinutes` 与 `HH:MM` 互转。**不要在内部逻辑里直接处理字符串时间。**
- **温控采用角色驱动（role-based）+ 滞回（hysteresis）**：每个继电器在每个模式下有一个角色 `ROLE_OFF(0)` / `ROLE_ON(1)` / `ROLE_HEAT(2)`，由 `ModeRule` 承载。`HEAT` 角色经 `computeRelayState(role, temp, minT, maxT, current)` 计算：低于 `minTemp` 开、高于 `maxTemp` 关、区间内保持原状（滞回）。改阈值/角色逻辑时务必通过 `computeRelayState`，保留滞回与 `NAN` 安全路径，避免继电器频繁抖动。
- **控制优先级**（高→低）：总开关关（`powerEnabled=false`，全断并锁定）→ 手动覆盖期（`millis()<manualOverrideEndTime`，用 `manual*` 值）→ 按当前模式规则自动控制。逻辑集中在 `controlTemperature()`。
- **`loop()` 必须非阻塞**：用 `millis()` + `last*Time` 计时变量调度（采样 1s、状态日志 5s、历史采样 10s、WiFi 重试 3s / 热点模式 30s）。**禁止在 `loop()` 里用 `delay()` 长阻塞**（`setup()` 中的 `delay(1000)` 除外），否则会卡死 HTTP 服务与温控。`setup()` 等待 USB 串口最多 3 秒，不能无限等：设备没接电脑，或 OTA 后自动重启时，会卡死在继电器初始化之前。
- **唯一例外是上传**：`WebServer` 在 `handleClient()` 内同步接收整个上传请求，传输期间 `loop()` 暂停。所以上传回调（`handleFirmwareUploadData` / `handleWebUiUploadData`）每收到一块数据都必须调用 `readTemperatureIfNeeded()`，新增上传类接口也照此处理。
- **传感器不可用哨兵**：温度/湿度读数用 `NAN` 表示不可用，JSON 序列化用 `floatJsonValue()` 输出 `null`，判断用 `isnan()`。`HEAT` 角色在温度为 `NAN` 时保持关闭（安全默认）。
- **昼夜模式判定**：由 `determineIsDayMode()` + `isTimeInRange()` 处理跨午夜区间。NTP 未同步时**默认按白天模式**（避免加热全关）。
- **继电器引脚可配置**：`RELAY_*_PIN` 不再是 `const`，而是运行时可经 `POST /api/pins` 配置并持久化的变量；出厂默认值在 `DEFAULT_RELAY_*_PIN` 常量。引脚校验白名单见 `isValidRelayPin()`（ESP32-C3 安全 GPIO）。
- **WiFi 配网**：`handleWiFiConnection()` 状态机。STA 未配置或连续断开 `WIFI_AP_FALLBACK_MS`（60s）→ `startConfigAP()` 开 AP+STA 热点 `SunBox-XXXX` / `AP_PASSWORD`，并用 `DNSServer` 做强制门户（`captivePortalRedirect()` 把非本机 Host 重定向到 `/wifi`）。热点期间 STA 每 30s 重试；有手机连着热点时暂停重试，因为重试会让热点掉线。STA 连上后热点再保留 60s 后关闭。HTTP 服务在 STA 或 AP 任一可用时由 `ensureWebServer()` 启动，`handleWebServer()` 不再要求 STA 已连接。配网页 `WIFI_PORTAL_HTML` 内置在固件里。
- **固件 / 网页 UI 只支持手动上传（不从服务器拉取）**：上传页 `UPDATE_PAGE_HTML`（`/update`）内置在固件里，网页 UI 坏了也能用。
  - 固件：`POST /api/firmware` 用 `Update` 流式写入空闲 OTA 分区，`Update.end(true)` 会校验镜像再切换启动分区，成功后由 `handleScheduledReboot()` 延迟重启。
  - 回滚：`verifyRollbackLater()` 覆盖核心弱符号（C 链接声明在文件顶部，定义处不能写 `extern "C"`，否则 Arduino 原型生成会报错），使新固件启动后处于待确认状态。`handleOtaVerify()` 在连上 WiFi 时确认；5 分钟未连上则回滚。
  - 网页：存 LittleFS。`begin` 清空 `/www.new` → 逐个 `upload?path=` → `commit` 把暂存目录整体替换 `/www`（断电中途由 `initFileSystem()` 还原）。`reset` 回退内置。
  - 服务优先级：`/www` 中已上传的网页（存在 `index.html(.gz)` 时）> 内置 `WEB_ASSETS`（PROGMEM）。HTML 发 `no-cache`。
  - 路径映射（`web/` 为根，去掉 `.gz`，`index.html` → `/`）在三处必须一致：`gen_web_assets.ps1` 的 `Get-UrlPath`、上传页 JS、`tryServeUploadedAsset()`。
- **温湿度历史**：`recordHistoryIfNeeded()` 每 10s 累加一次当前读数，跨过 10 分钟整点时写入区间平均值（`HistoryRecord`，10 字节定长）。
  - 存储：`/hist/recent.bin` 保存全部记录，超过 2×1008 条时压缩回 1008 条；`/hist/archive.bin` 只存 00/06/12/18 点所在小时的第一条，保留 2920 条（2 年）。
  - 两个文件都只追加。压缩经 `historyCompactFile()` 写临时文件再 `rename` 原子替换。开机时由 `initHistory()` 截掉断电留下的半条记录。
  - NTP 未同步（`timeIsValid()`）或区间内传感器无读数时不写。
  - 归档时段用编译期时区偏移计算（`historyArchiveKey()`），不依赖 `localtime`。
  - `GET /api/history` 数据量大（约 80KB），必须用分块传输（`sendContent`）流式输出，不要拼成一个 `String`。
- **常量风格**：引脚用 `uint8_t`，时间间隔用 `unsigned long` + `_MS` 后缀常量，字符串常量用 `const char*`。

## 编辑检查清单

提交改动前自检：
- [ ] 改了引脚/继电器/时间/温度/角色字段 → `API.md` 是否同步？
- [ ] 新增/修改 API 字段 → `buildStatusJson` / `buildRulesJson` / `buildPinsJson` 与 handler 是否都更新？
- [ ] 动了阈值或模式逻辑 → 是否走 `computeRelayState`？滞回行为是否保留？`NAN` 路径是否安全？
- [ ] `loop()` 里没有引入阻塞调用。
- [ ] 没有直接 `digitalWrite` 继电器引脚（应走 `setRelay`）。
- [ ] 动了上传逻辑 → 上传回调里是否仍调用 `readTemperatureIfNeeded()`？网页上传失败时正式 `/www` 是否保持不变？固件是否只在 `Update.end` 成功后才重启？
- [ ] 改了 web 资源或路径映射 → `gen_web_assets.ps1` 的 `Get-UrlPath`、上传页 JS、`tryServeUploadedAsset()` 是否一致？
- [ ] 动了 WiFi 逻辑 → 热点模式下 HTTP 服务与 DNS 是否仍在处理？`POST /api/wifi` 是否从不回显密码？
- [ ] 动了历史记录格式 → `HistoryRecord` 是定长二进制，改字段会让旧文件错位：要么保持兼容，要么换文件名。大响应是否仍用分块传输？
- [ ] 改了 `partitions.csv` → 只能 USB 烧录；app 分区是否仍放得下固件？
- [ ] 发布新固件前是否改了 `FIRMWARE_VERSION`？
