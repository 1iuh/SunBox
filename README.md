# 🌞 SunBox

> 基于 ESP32-C3 的智能爬宠饲养箱昼夜温控系统

SunBox 是一个为爬宠 / 动物饲养箱设计的嵌入式温控固件。它通过 AHT20 传感器实时读取温湿度,按**昼夜时间表**自动控制加热灯与 UVB 灯,并暴露一套完整的 HTTP API,让你可以在手机或电脑上查询状态、调整配置、手动操控——**无需打开箱盖**。

---

## ✨ 核心特性

| 特性 | 说明 |
| --- | --- |
| 🌗 **昼夜双模式** | 按时间段自动切换白天 / 夜间模式,各模式有独立的温度阈值 |
| 🎭 **角色驱动温控** | 每个继电器在每个模式下可配置为 `常闭` / `常亮` / `加温`,灵活适配不同物种 |
| 🌡️ **滞回控制** | 加温采用滞回区间(min/max),避免继电器频繁抖动,延长寿命 |
| 🔌 **总开关 + 手动覆盖** | 一键全断电锁定;手动切继电器进入 60 秒覆盖期,到期自动恢复温控 |
| 📡 **远程引脚映射** | 继电器引脚可经 API 在线配置并持久化,无需重新烧录固件 |
| 🛡️ **安全默认** | 传感器故障 / 温度不可用时加热自动关闭;NTP 未同步默认白天模式 |
| 📊 **完整状态查询** | 一次 `/api/status` 拿到温度、湿度、继电器状态、配置、引脚映射 |
| 📈 **温湿度历史** | 每 10 分钟记录一次，最近 7 天全保留；更早的每天保留 0/6/12/18 点四条，存 2 年 |
| 📶 **手机配网** | 连不上 WiFi 自动开热点 `SunBox-XXXX`,手机连上弹出配网页;换环境无需改源码重烧 |
| ⬆️ **网页上传升级** | 浏览器打开 `/update` 上传固件(OTA,失败自动回滚)或网页 UI(存 LittleFS),无需服务器、无需 USB |

---

## 🔧 硬件清单

| 组件 | 型号 / 规格 |
| --- | --- |
| 主控 | **ESP32-C3**(原生 USB,Arduino 兼容) |
| 温湿度传感器 | **AHT20**(I2C,3.3V) |
| 继电器模块 | 4 路低电平有效继电器板 |
| 加热灯 | 白炽 / 陶瓷加热灯(经继电器 1) |
| UVB 灯 | 爬宠专用 UVB 灯(经继电器 3) |

### 默认引脚映射

| 功能 | GPIO | 说明 |
| --- | --- | --- |
| AHT20 SDA | IO1 | I2C 数据线(固定) |
| AHT20 SCL | IO0 | I2C 时钟线(固定) |
| 继电器 1 · 白天加热 | IO3 | 可经 `/api/pins` 配置 |
| 继电器 2 · 夜间加热 | IO4 | 可经 `/api/pins` 配置 |
| 继电器 3 · UVB 灯 | IO5 | 可经 `/api/pins` 配置 |
| 继电器 4 · 预留 | IO7 | 可经 `/api/pins` 配置 |

> ⚠️ **ESP32-C3 引脚提示**:继电器引脚仅允许 `{2,3,4,5,6,7,8,9,10}`,已自动排除 I2C(0/1)、SPI flash(11-17)、USB(18/19)、UART(20/21)。

---

## 🚀 快速开始

### 1. 烧录固件

```bash
# 用 arduino-cli 编译烧录(或直接用 Arduino IDE)
arduino-cli compile --fqbn "esp32:esp32:esp32c3:PartitionScheme=min_spiffs,CDCOnBoot=cdc" SunBox.ino
arduino-cli upload -p COM3 --fqbn "esp32:esp32:esp32c3:PartitionScheme=min_spiffs,CDCOnBoot=cdc" SunBox.ino
```

**烧录前必做**(完整配置清单见 [`SETUP.md`](./SETUP.md),下方仅列最关键几项):
1. 安装依赖库:`arduino-cli lib install "Adafruit AHTX0"`
2. **分区表**由项目里的 `partitions.csv` 决定(两个 1.75MB OTA 分区 + 384KB 文件系统,存网页与历史记录),IDE 菜单不用管。首次必须用 USB 烧录。
3. **启用 USB CDC**(ESP32-C3 原生 USB 板必须):
   - Arduino IDE:`Tools → USB CDC On Boot → Enabled`
   - 否则串口监视器收不到任何输出
4. 串口监视器波特率:**115200**

### 2. 配网

设备没有 WiFi 凭据时会开热点 **`SunBox-XXXX`**(密码 `sunbox123`)。手机连上后会弹出配网页(没弹出就打开 `http://192.168.4.1/wifi`),选网络、填密码即可。连上后页面和串口都会显示设备 IP:

```
WiFi connected.
IP address: 192.168.31.125
```

换环境后连不上旧网络,60 秒后热点会自动出现,重新配一次即可。

### 3. 查询状态

```bash
curl http://192.168.31.125/api/status
```

```json
{
  "mode": "day",
  "temperatureC": 30.42,
  "humidity": 61.15,
  "wifiConnected": true,
  "sensorReady": true,
  "powerEnabled": true,
  "relays": { "dayHeat": false, "nightHeat": false, "uvb": true, "relay4": false },
  "rules": { "dayStart": "08:00", "nightStart": "20:00", "dayMinTemp": 30.0, "dayMaxTemp": 32.0, "..." : "..." }
}
```

---

## 📡 HTTP API 概览

| 方法 | 端点 | 作用 |
| --- | --- | --- |
| `GET` | `/api/status` | 查询完整运行状态(温度、继电器、配置) |
| `GET` | `/api/rules` | 查询昼夜规则(时间 / 温度阈值 / 角色) |
| `POST` | `/api/rules` | 更新昼夜规则 |
| `POST` | `/api/config/reset` | 重置规则为出厂默认 |
| `GET` | `/api/pins` | 查询继电器引脚映射 |
| `POST` | `/api/pins` | 配置继电器引脚映射(持久化) |
| `POST` | `/api/power` | 总开关(`on`/`off`,关时全断并锁定) |
| `POST` | `/api/relays` | 手动切换单个继电器(60 秒覆盖期) |
| `GET` | `/wifi` | 配网页(热点模式下自动弹出) |
| `GET` / `POST` | `/api/wifi` | 查询 WiFi 状态 / 保存新凭据并重连 |
| `GET` | `/api/wifi/scan` | 扫描附近网络 |
| `GET` | `/update` | 固件 / 网页上传页 |
| `GET` / `POST` | `/api/firmware` | 查询固件版本 / 上传固件(multipart,成功后自动重启) |
| `GET` | `/api/webui` | 查询网页来源(上传 / 内置)与已存文件 |
| `POST` | `/api/webui/begin` → `upload` → `commit` | 上传网页 UI(暂存后整体替换) |
| `POST` | `/api/webui/reset` | 删除已上传网页,回退内置 UI |
| `GET` | `/api/history` | 温湿度历史(最近 7 天每 10 分钟 + 更早每天 4 条) |
| `POST` | `/api/history/clear` | 清空历史记录 |

### 角色系统(核心概念)

每个继电器在每个模式下有三种可选角色:

| 角色 | 值 | 行为 |
| --- | --- | --- |
| `off` | `0` | 常闭 |
| `on` | `1` | 常亮 |
| `heat` | `2` | 加温:低于 `minTemp` 开,高于 `maxTemp` 关,区间内保持(滞回) |

**默认配置**(可直接用,或按物种需求自定义):

```mermaid
graph LR
    subgraph 白天模式 08:00-20:00
        DH1[白天加热 heat] --- NH1[夜间加热 OFF] --- UV1[UVB ON] --- RS1[预留 OFF]
    end
    subgraph 夜间模式 20:00-08:00
        DH2[白天加热 OFF] --- NH2[夜间加热 heat] --- UV2[UVB OFF] --- RS2[预留 OFF]
    end
```

完整 API 契约(字段、校验、示例)见 **[API.md](./API.md)**。

---

## 🎛️ 使用示例

```bash
# 假设设备 IP 为 192.168.31.125

# 配置:白天 7:00 开始,夜间 19:00 开始,白天加热到 28-31℃
curl -X POST http://192.168.31.125/api/rules \
  -H "Content-Type: application/json" \
  -d '{"dayStart":"07:00","nightStart":"19:00","dayMinTemp":28,"dayMaxTemp":31,"dayHeatRole":2,"dayNightHeatRole":0,"dayUvbRole":1,"dayReservedRole":0,"nightMinTemp":24,"nightMaxTemp":27,"nightHeatRole":0,"nightNightHeatRole":2,"nightUvbRole":0,"nightReservedRole":0}'

# 紧急断电(所有继电器立即断开并锁定)
curl -X POST http://192.168.31.125/api/power -H "Content-Type: application/json" -d '{"on":false}'

# 手动临时打开 UVB(60 秒后自动回到温控)
curl -X POST http://192.168.31.125/api/relays -H "Content-Type: application/json" -d '{"relay":"uvb","on":true}'
```

---

## 🏗️ 架构

```mermaid
flowchart TD
    S[AHT20 传感器] -->|温湿度| R[采样调度 1s]
    N[NTP 时间] -->|昼夜判定| M[模式 day/night]
    M --> C[controlTemperature]
    R --> C

    P{powerEnabled?} -->|否| OFF[全断并锁定]
    P -->|是| O{手动覆盖期?}
    O -->|是| MAN[手动值]
    O -->|否| C

    C -->|按角色+温度| RL1[继电器1 白天加热]
    C --> RL2[继电器2 夜间加热]
    C --> RL3[继电器3 UVB]
    C --> RL4[继电器4 预留]

    API[HTTP API :80] -.读取/配置.-> C
    API -.状态.-> ST[/api/status]
```

**控制优先级**(高 → 低):
1. 🔴 总开关关 → 所有继电器断开并锁定
2. 🟡 手动覆盖期 → 使用手动设定的状态
3. 🟢 自动模式规则 → 按角色 + 温度阈值自动控制

---

## ⬆️ 网页上传升级

首次用 USB 烧录后,之后的升级都在浏览器里完成。打开 `http://<设备IP>/update`:

- **固件**:上传 Arduino IDE `导出已编译的二进制文件` 得到的 `SunBox.ino.bin`。设备写入空闲 OTA 分区、校验通过后自动重启。新固件 5 分钟内连不上 WiFi 或启动崩溃会**自动回滚**到旧固件。
- **网页 UI**:选择 `web/` 文件夹(只传 `*.gz`)。文件先写入暂存目录,全部成功才整体替换;已上传的网页优先于固件内置网页,可一键恢复内置版本。存于 LittleFS,断电不丢。

```bash
# 也可以用 curl 上传固件
curl -F "firmware=@build/esp32.esp32.esp32c3/SunBox.ino.bin" http://192.168.31.125/api/firmware
```

> 上传期间温控照常执行(每收到一块数据都会检查一次温度)。上传接口没有密码,仅在可信局域网内使用。

---

## 📁 项目结构

```
SunBox/
├── SunBox.ino          # 固件主程序(单文件,分区清晰)
├── partitions.csv      # Flash 分区表(2×1.75MB OTA + 384KB LittleFS)
├── web_assets.gz.h     # 内置 web 资源(自动生成,PROGMEM)
├── SETUP.md            # 烧录 / 配网 / 升级清单
├── API.md              # HTTP API 完整契约文档
├── AGENTS.md           # AI 编码助手指南与架构约定
├── README.md           # 本文档
├── tools/
│   └── gen_web_assets.ps1      # 由 web/*.gz 生成 web_assets.gz.h
└── web/
    ├── README.md               # web 资源打包 / 上传说明
    ├── index.html.gz           # 预压缩前端资源
    └── assets/                 # css/js 等压缩产物
```

---

## ⚙️ 技术栈

- **平台**:ESP32-C3(Arduino 框架)
- **语言**:C++(Arduino 风格)
- **传感器库**:`Adafruit AHTX0`
- **网络**:`WiFi` / `WebServer` / `DNSServer`(配网强制门户) / `Preferences`(ESP32 内置)
- **时间同步**:NTP(`pool.ntp.org` + `ntp.aliyun.com`,GMT+8)
- **JSON**:自实现轻量解析(无 ArduinoJson 依赖)
- **升级**:`Update`(OTA + 回滚,自定义 `partitions.csv`) / `LittleFS`(上传的网页 UI、温湿度历史)
- **Web UI**:gzip 预压缩(PROGMEM 内置),可经 `/update` 上传覆盖

---

## 📝 许可证

本项目仅供个人 / 学习使用。

---

<p align="center">给爬宠一个舒适的家 🦎🐍🐢</p>
