# SETUP.md — 烧录与配置清单

分三类：**① 编译期配置**（改了要重新编译）、**② 运行时配置**（开机后用手机/API 配，存 NVS，重启不丢）、**③ 之后的升级方式**。

---

## ① 编译期配置

这些写死在 `SunBox.ino` 顶部，改了必须重新编译。

| # | 配置项 | 符号名 | 当前默认值 | 说明 |
|---|---|---|---|---|
| 1 | I2C SDA 引脚 | `I2C_SDA_PIN` | `1` | 由 AHT20 接线决定 |
| 2 | I2C SCL 引脚 | `I2C_SCL_PIN` | `0` | 由 AHT20 接线决定 |
| 3 | 继电器极性 | `RELAY_ACTIVE_LOW` | `false` | 低电平触发模块填 `true`，高电平填 `false` |
| 4 | NTP 服务器 | `NTP_SERVER_1` / `NTP_SERVER_2` | `pool.ntp.org` / `ntp.aliyun.com` | 一般不用改 |
| 5 | 时区偏移 | `GMT_OFFSET_SECONDS` | `8 * 3600`（UTC+8） | `时区小时 * 3600` |
| 6 | 夏令时偏移 | `DAYLIGHT_OFFSET_SECONDS` | `0` | 中国填 `0` |
| 7 | 配网热点密码 | `AP_PASSWORD` | `sunbox123` | 至少 8 位 |
| 8 | 固件版本号 | `FIRMWARE_VERSION` | `1.1.0` | 每次发布新固件前手动改，用于在 `/update` 页面确认升级是否生效 |
| 9 | 出厂 WiFi（可选） | `DEFAULT_WIFI_SSID` / `DEFAULT_WIFI_PASSWORD` | 空 | 只在 NVS 里没有凭据时使用；**留空即可，不要把真实密码提交进 git** |

### IDE / 工具设置（必做）

| 配置项 | Arduino IDE `工具` 菜单 | 值 | 原因 |
|---|---|---|---|
| 开发板 | 开发板 | ESP32C3 Dev Module（`esp32` by Espressif） | |
| Partition Scheme | Partition Scheme | 建议选 Minimal SPIFFS | 实际分区由项目里的 `partitions.csv` 决定（两个 1.75MB OTA 分区 + 384KB 文件系统，存上传的网页和温湿度历史），菜单选什么都不影响。选 Minimal SPIFFS 只是让编译时显示的大小上限接近实际值（显示 1.9MB，实际 1.75MB） |
| **USB CDC On Boot** | USB CDC On Boot | **Enabled** | ESP32-C3 原生 USB，不开则串口无输出 |
| 串口波特率 | 串口监视器 | `115200` | |

arduino-cli 等价写法：

```bash
arduino-cli compile --fqbn "esp32:esp32:esp32c3:PartitionScheme=min_spiffs,CDCOnBoot=cdc" SunBox.ino
arduino-cli upload  -p COM3 --fqbn "esp32:esp32:esp32c3:PartitionScheme=min_spiffs,CDCOnBoot=cdc" SunBox.ino
```

> **第一次必须用 USB 烧录**（OTA 不能改分区表，`partitions.csv` 只有 USB 烧录时才会写进设备）。之后就可以通过网页上传固件了。
> 分区变了以后文件系统会自动重新格式化，之前上传的网页和历史记录会清空，需要重新上传网页。
> NVS 位置不变，已有的温控规则、引脚配置不会丢。

---

## ② 运行时配置（首次烧录不必动源码）

### WiFi 配网

1. 上电。设备里没有 WiFi 凭据，或者连续 60 秒连不上已存的网络时，会开启热点：
   - 名称 `SunBox-XXXX`（MAC 后 4 位，串口日志里也会打印）
   - 密码 `sunbox123`
2. 手机连上热点后，一般会自动弹出配网页；没弹出就用浏览器打开 `http://192.168.4.1/wifi`。
3. 选择网络、输入密码，点“保存并连接”。连上后页面会显示设备在新网络里的 IP，热点约 60 秒后自动关闭。

换环境时同样操作：旧网络连不上 → 60 秒后热点自动出现。已经在局域网里时，也可以直接调 `POST /api/wifi` 改网络（见 `API.md`）。

### 其他

| 配置项 | 出厂默认值 | 运行时配置方式 |
|---|---|---|
| 温控规则（昼夜时间/温度阈值/角色） | `DEFAULT_CONFIG` | `POST /api/rules`、重置 `POST /api/config/reset` |
| 继电器引脚映射 | `DEFAULT_RELAY_*_PIN`：3/4/5/7 | `POST /api/pins` |

### 温湿度历史

不需要配置。时间同步（连上 WiFi 后 NTP 自动同步）后，设备每 10 分钟记录一次温湿度（10 分钟内的平均值）：

- 最近 7 天的记录全部保留。
- 7 天以前的，每天只保留 00:00、06:00、12:00、18:00 四条，保存 2 年。

数据在 `GET /api/history`，清空用 `POST /api/history/clear`。时区由 `GMT_OFFSET_SECONDS` 决定，改了时区之后，已归档记录的时段划分不会自动更正。

---

## ③ 之后的升级（不用插 USB）

打开 `http://<设备IP>/update`：

- **固件**：Arduino IDE `项目 → 导出已编译的二进制文件`，然后上传 `build/esp32.esp32.esp32c3/SunBox.ino.bin`。
  - 注意选 `SunBox.ino.bin`，**不是** `merged.bin` 或 `bootloader.bin`。
  - 写入并校验成功后设备会自动重启。
  - 新固件 5 分钟内连不上 WiFi，或者启动后崩溃，会自动回滚到旧固件。
- **网页 UI**：选择 `web/` 文件夹上传（只传 `*.gz`），全部成功后才替换。也可以一键“恢复固件内置网页”。

> 上传接口没有密码，同一局域网内的任何设备都能访问。

---

## 快速检查清单

**首次烧录（USB）：**
- [ ] 用 USB 烧录（让 `partitions.csv` 生效）
- [ ] USB CDC On Boot = Enabled
- [ ] `I2C_SDA_PIN` / `I2C_SCL_PIN` 与接线一致（实测 SDA=1, SCL=0）
- [ ] `RELAY_ACTIVE_LOW` 与继电器模块极性一致
- [ ] `GMT_OFFSET_SECONDS` 与时区一致
- [ ] 烧录后连热点 `SunBox-XXXX` 完成配网

**后续升级：**
- [ ] 改 `FIRMWARE_VERSION`
- [ ] 导出二进制文件 → `/update` 上传 `SunBox.ino.bin`
- [ ] 刷新 `/update`，确认版本号已变、`pendingVerify` 已变为 false

---

> 详细 API 字段与校验规则见 [`API.md`](./API.md)；架构与编码约定见 [`AGENTS.md`](./AGENTS.md)。
