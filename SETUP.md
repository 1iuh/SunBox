# SETUP.md — 烧录前配置清单

每次编译上传 `SunBox.ino` 前，对照本清单确认需要改的内容。
分两类：**① 必须改源码**（编译期硬编码，改了要重烧）、**② 有默认值，运行时可用 API 改**（首次烧录不必动）。

---

## ① 必须改源码（编译期硬编码）

这些写死在 `SunBox.ino` 顶部，**改了必须重新编译上传**，运行时无法修改。

| # | 配置项 | 位置(符号名) | 当前默认值 | 说明 |
|---|---|---|---|---|
| 1 | **WiFi SSID** | `WIFI_SSID`（约 L58） | `"SuperWifiNo.2"` | ⚠️ **必填**，改成你的 WiFi 名 |
| 2 | **WiFi 密码** | `WIFI_PASSWORD`（约 L59） | `"wifimimashi8ge1"` | ⚠️ **必填**，改成你的 WiFi 密码 |
| 3 | I2C SDA 引脚 | `I2C_SDA_PIN`（约 L74） | `1` | 由 AHT20 接线决定，确认接线后填 |
| 4 | I2C SCL 引脚 | `I2C_SCL_PIN`（约 L75） | `0` | 由 AHT20 接线决定，确认接线后填 |
| 5 | 继电器极性 | `RELAY_ACTIVE_LOW`（约 L71） | `false` | 低电平触发模块填 `true`，高电平填 `false` |
| 6 | NTP 服务器 1 | `NTP_SERVER_1`（约 L66） | `"pool.ntp.org"` | 一般不用改，特殊网络环境才动 |
| 7 | NTP 服务器 2 | `NTP_SERVER_2`（约 L67） | `"ntp.aliyun.com"` | 同上 |
| 8 | 时区偏移 | `GMT_OFFSET_SECONDS`（约 L68） | `8 * 3600`（UTC+8） | 改地区时算：`时区小时 * 3600` |
| 9 | 夏令时偏移 | `DAYLIGHT_OFFSET_SECONDS`（约 L69） | `0` | 中国填 `0` |

> **最关键的是第 1、2 项 WiFi 凭据**——不改的话设备连不上网，后面所有功能都跑不起来。
> 设备没有配网门户，换 WiFi 必须 改源码 → 重编译 → 重烧录。

### IDE / 工具设置（不是源码，但同样必做）

| 配置项 | 在哪设置 | 值 | 原因 |
|---|---|---|---|
| **USB CDC On Boot** | Arduino IDE: `工具` 菜单 | **Enabled** | ESP32-C3 原生 USB，不开则 `Serial.print` 完全无输出 |
| 串口波特率 | 串口监视器 | `115200` | 与代码 `Serial.begin(115200)` 一致 |
| 开发板包 | Arduino IDE 板管理器 | `esp32` by Espressif | 选对 ESP32-C3 板型 |

---

## ② 有默认值，运行时可用 API 改

这些**首次烧录不用动**，开机后通过 HTTP API 配置并持久化到 NVS（重启不丢）。
只在源码里定义了"出厂默认值"，改默认值也只是改变重置后的基准。

| 配置项 | 出厂默认值（源码符号） | 运行时配置方式 |
|---|---|---|
| 温控规则（昼夜时间/温度阈值/角色） | `DEFAULT_CONFIG`（约 L52） | `POST /api/rules`、重置 `POST /api/config/reset` |
| 继电器引脚映射（4 路 GPIO） | `DEFAULT_RELAY_*_PIN`（约 L78–81）：3/4/5/7 | `POST /api/pins` |
| **Web UI 远程热更新**（manifestUrl / 轮询间隔 / 版本） | `manifestUrl` 默认**空**（=禁用） | `POST /api/webui/config`、`POST /api/webui/check` |

### 远程热更新（Web UI Hotfix）服务器配置

这是设备唯一需要从外部填写的“服务器地址”，用于在不重烧固件的前提下热更新网页 UI。
**它不在源码里**，是运行时通过 API 配置并持久化到 NVS（键 `mfUrl`）；不配则禁用此功能，设备用内置 UI。

要启用，需提前准备三样东西：

| 准备项 | 说明 |
|---|---|
| ① 一台 **HTTP 服务器** | 托管 `web/` 目录（含所有 `*.gz` + `manifest.json`）。任何静态 HTTP 服务器均可（nginx / GitHub Pages / 对象存储 / `python -m http.server`）。**仅支持 `http://`，不支持 HTTPS**。 |
| ② **`manifest.json`** | 资源清单，描述每个 gzip 文件的 path / 下载 url / size / sha256。格式见 [`web/MANIFEST_SPEC.md`](./web/MANIFEST_SPEC.md)（可手写或用任意工具生成，不强制用 ps1）。 |
| ③ **服务器可被设备访问** | 设备与服务器同处一个可互通的网络（通常是同一局域网，或公网 IP）。设备首次开机检查时必须能连到该 URL。 |

准备好后，在设备上填写该地址（即 manifest.json 的完整 URL）：

```
POST /api/webui/config
{ "manifestUrl": "http://192.168.1.50/sunbox/manifest.json", "intervalMin": 60 }

POST /api/webui/check    # 立即拉取一次
GET  /api/webui          # 看 state / lastResult / installedVersion
```

| 字段 | 必填 | 默认 | 说明 |
|---|---|---|---|
| `manifestUrl` | 是 | 空（禁用） | manifest.json 的**绝对地址**，必须 `http://` 开头，最长 200 字符。填空字符串可随时禁用热更新。改了 URL 会清空已装版本，强制下次重拉。 |
| `intervalMin` | 否 | `60` | 自动轮询间隔（分钟），`0` = 只开机检查一次不轮询，范围 `0–10080`。 |

> **不配也能正常运行**：`manifestUrl` 默认为空 = 远程热更新关闭，设备始终用固件内置的 UI（`web_assets.gz.h` 编进 flash 的那套）。远程资源仅驻 RAM、重启丢失，断网时自动回退内置 UI。

---

## 快速检查清单（烧录前过一遍）

**必做：**
- [ ] `WIFI_SSID` / `WIFI_PASSWORD` 改成真实 WiFi 凭据
- [ ] `I2C_SDA_PIN` / `I2C_SCL_PIN` 与实际 AHT20 接线一致（实测 SDA=1, SCL=0）
- [ ] `RELAY_ACTIVE_LOW` 与继电器模块极性一致
- [ ] `GMT_OFFSET_SECONDS` 与你所在时区一致
- [ ] IDE 设置 `USB CDC On Boot: Enabled`
- [ ] 串口波特率 `115200`

**可选（运行时再配也行）：**
- [ ] 温控规则 / 引脚映射是否要改默认值（否则开机用 `DEFAULT_CONFIG`）
- [ ] 是否启用 **Web UI 远程热更新**：
  - [ ] 已备好一台 **HTTP 服务器**托管 `web/`（含 `*.gz` + `manifest.json`）
  - [ ] 已生成 [`manifest.json`](./web/MANIFEST_SPEC.md)（含正确 version / size / sha256）
  - [ ] 服务器 URL 可被设备访问（同局域网或公网）
  - [ ] 烧录后调 `POST /api/webui/config` 填入 `manifestUrl`
  - 否则设备默认用内置 UI（`manifestUrl` 为空）

---

> 详细 API 字段与校验规则见 [`API.md`](./API.md)；架构与编码约定见 [`AGENTS.md`](./AGENTS.md)。
