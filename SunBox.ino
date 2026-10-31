#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <Update.h>
#include <LittleFS.h>
#include <Wire.h>
#include <Adafruit_AHTX0.h>
#include <time.h>
#include <esp_ota_ops.h>
#include <vector>

// 固件版本号:发布新固件前手动修改,经 /api/status、/api/firmware 与 /update 页面显示。
const char* FIRMWARE_VERSION = "1.1.0";

// verifyRollbackLater 是 Arduino 核心(C 文件)里的弱符号,覆盖时必须是 C 链接。
// 声明须放在所有函数定义之前:之后 Arduino 自动生成的同名原型会继承 C 链接。
extern "C" bool verifyRollbackLater();

// 预压缩的 Web 前端资源(gzip)。由 tools/gen_web_assets.ps1 从 web/*.gz 生成。
// 头文件不存在时 WEB_UI_ENABLED=0,/ 仍返回 JSON 说明,保持向后兼容。
#if __has_include("web_assets.gz.h")
  #include "web_assets.gz.h"
  #define WEB_UI_ENABLED 1
#else
  #define WEB_UI_ENABLED 0
#endif

// ====== 网页 UI 上传(LittleFS,分区见 partitions.csv) ======
// 上传的文件先写入暂存目录,提交时整体替换正式目录,避免半更新;服务时优先于内置 UI。
const char* WEB_FS_DIR = "/www";
const char* WEB_FS_STAGING_DIR = "/www.new";
const char* WEB_FS_OLD_DIR = "/www.old";
const int WEB_UPLOAD_PATH_MAX = 96;

// ====== 固件上传 OTA ======
const unsigned long FW_REBOOT_DELAY_MS = 1500;      // 写入成功后延迟重启(让 HTTP 响应发出)
const unsigned long OTA_VERIFY_TIMEOUT_MS = 300000; // 新固件 5 分钟内连不上 WiFi → 回滚

// ====== 温湿度历史记录(LittleFS) ======
// 每 10 分钟写一条(区间内各次采样的平均值)。最近 7 天全部保留;
// 每天 00/06/12/18 点各归档一条,保留 2 年。NTP 未同步或传感器无读数时不记录。
const char* HISTORY_DIR = "/hist";
const char* HISTORY_RECENT_FILE = "/hist/recent.bin";
const char* HISTORY_ARCHIVE_FILE = "/hist/archive.bin";
const char* HISTORY_TMP_FILE = "/hist/tmp.bin";
const unsigned long HISTORY_SAMPLE_INTERVAL_MS = 10000; // 区间内采样间隔(用于求平均)
const uint32_t HISTORY_INTERVAL_SEC = 600;               // 记录间隔 10 分钟
const uint32_t HISTORY_RECENT_SEC = 7UL * 86400;         // 详细记录保留 7 天
const size_t HISTORY_RECENT_MAX = 1008;                  // 7 天 × 144 条
const size_t HISTORY_ARCHIVE_MAX = 2920;                 // 2 年 × 每天 4 条
const size_t HISTORY_ARCHIVE_SLACK = 120;                // 归档超出这么多条才压缩(约 30 天一次)
const uint32_t HISTORY_ARCHIVE_HOUR_STEP = 6;            // 归档时段:00/06/12/18 点
const time_t TIME_VALID_AFTER = 1700000000;              // 早于此时间视为 NTP 未同步

// WiFi 凭据运行时存于 Preferences(键 "wSsid"/"wPass"),经配网热点或 POST /api/wifi 配置。
// 这里只是 NVS 为空时的出厂默认值;留空 → 首次开机直接进入配网热点。
const char* DEFAULT_WIFI_SSID = "";
const char* DEFAULT_WIFI_PASSWORD = "";

const unsigned long WIFI_CONNECT_TIMEOUT_MS = 15000;
const unsigned long WIFI_RETRY_INTERVAL_MS = 3000;

// 配网热点:连不上 WiFi 时自动开启,手机连上后弹出配网页(强制门户)。
const char* AP_SSID_PREFIX = "SunBox-";             // 实际 SSID = 前缀 + MAC 后 4 位
const char* AP_PASSWORD = "sunbox123";              // 固定密码(WPA2 要求 ≥ 8 位)
const unsigned long WIFI_AP_FALLBACK_MS = 60000;    // STA 连续断开多久后开启热点
const unsigned long WIFI_AP_RETRY_INTERVAL_MS = 30000; // 热点开启期间 STA 重试间隔(重试会干扰热点)
const unsigned long WIFI_AP_CLIENT_PAUSE_MAX_MS = 300000; // 有手机连热点时暂停 STA 重试的上限
const unsigned long WIFI_AP_LINGER_MS = 60000;     // STA 连上后热点再保留多久(让配网页显示新 IP)
const unsigned long WIFI_SCAN_CACHE_MS = 30000;     // 扫描结果缓存时长
const byte DNS_PORT = 53;
const unsigned long TEMPERATURE_SAMPLE_INTERVAL_MS = 1000;
const unsigned long STATUS_LOG_INTERVAL_MS = 5000;

const char* NTP_SERVER_1 = "pool.ntp.org";
const char* NTP_SERVER_2 = "ntp.aliyun.com";
const long GMT_OFFSET_SECONDS = 8 * 3600;
const int DAYLIGHT_OFFSET_SECONDS = 0;

const bool RELAY_ACTIVE_LOW = false;

// 实测生效:AHT20 SDA=GPIO1、SCL=GPIO0(板子丝印标注为 20/21,但芯片实际映射为 0/1)。
const uint8_t I2C_SDA_PIN = 1;
const uint8_t I2C_SCL_PIN = 0;

// 出厂默认继电器引脚(可作为配置重置的基准)
const uint8_t DEFAULT_RELAY_DAY_HEAT_PIN = 3;
const uint8_t DEFAULT_RELAY_NIGHT_HEAT_PIN = 4;
const uint8_t DEFAULT_RELAY_DAY_UVB_PIN = 5;
const uint8_t DEFAULT_RELAY_RESERVED_PIN = 7;

// 当前继电器引脚:运行时可经 POST /api/pins 配置并持久化。
// 保留原大写命名以兼容 buildStatusJson / applyRelayStates 等现有引用。
uint8_t RELAY_DAY_HEAT_PIN = DEFAULT_RELAY_DAY_HEAT_PIN;
uint8_t RELAY_NIGHT_HEAT_PIN = DEFAULT_RELAY_NIGHT_HEAT_PIN;
uint8_t RELAY_DAY_UVB_PIN = DEFAULT_RELAY_DAY_UVB_PIN;
uint8_t RELAY_RESERVED_PIN = DEFAULT_RELAY_RESERVED_PIN;

// 继电器在某个模式下的角色
const uint8_t ROLE_OFF = 0;   // 常闭
const uint8_t ROLE_ON = 1;    // 常亮
const uint8_t ROLE_HEAT = 2;  // 加温:低于 minTemp 开,高于 maxTemp 关,区间内保持(滞回)

struct ModeRule {
  float minTemp;
  float maxTemp;
  uint8_t heatRole;        // heat 继电器(白天加热)在此模式下的角色
  uint8_t nightHeatRole;   // nightHeat 继电器(夜间加热)在此模式下的角色
  uint8_t uvbRole;         // uvb 继电器在此模式下的角色
  uint8_t reservedRole;    // reserved 继电器在此模式下的角色
};

struct ControlConfig {
  int dayStartMinute;
  int nightStartMinute;
  ModeRule day;
  ModeRule night;
};

// 默认配置与原硬编码逻辑等价:
//   day 模式: heat=加温, nightHeat=关, uvb=常亮, reserved=关
//   night 模式: heat=关, nightHeat=加温, uvb=关, reserved=关
const ControlConfig DEFAULT_CONFIG = {
  8 * 60,
  20 * 60,
  { 30.0f, 32.0f, ROLE_HEAT, ROLE_OFF, ROLE_ON, ROLE_OFF },
  { 26.0f, 28.0f, ROLE_OFF, ROLE_HEAT, ROLE_OFF, ROLE_OFF }
};

Preferences preferences;
WebServer server(80);
DNSServer dnsServer;
Adafruit_AHTX0 aht;

ControlConfig config = DEFAULT_CONFIG;

unsigned long wifiConnectStartTime = 0;
unsigned long lastWiFiRetryTime = 0;
unsigned long lastTemperatureSampleTime = 0;
unsigned long lastStatusLogTime = 0;

const unsigned long MANUAL_OVERRIDE_DURATION_MS = 60000; // 手动覆盖保持 60 秒后自动恢复温控

bool wifiConnectionInProgress = false;
bool webServerStarted = false;
bool timeServiceStarted = false;
bool aht20Ready = false;
bool currentIsDayMode = true;
bool dayHeatingOn = false;
bool nightHeatingOn = false;
bool uvbOn = false;
bool reservedRelayOn = false;

// 总开关:false 时所有继电器强制断开并锁定,直到再次置 true
bool powerEnabled = true;

// 手动覆盖:在 manualOverrideEndTime 之前,controlTemperature 不介入,
// 使用 manualDayHeat/manualNightHeat/manualUvb/manualReserved 的值驱动继电器。
unsigned long manualOverrideEndTime = 0;
bool manualDayHeat = false;
bool manualNightHeat = false;
bool manualUvb = false;
bool manualReserved = false;

float currentTemperatureC = NAN;
float currentHumidity = NAN;

// ====== WiFi / 配网热点:运行期状态 ======
String        wifiSsid           = "";    // Preferences 键 "wSsid";空 = 未配置
String        wifiPassword       = "";    // Preferences 键 "wPass"
bool          wifiWasConnected   = false;
unsigned long wifiDownSince      = 0;     // STA 最近一次进入断开状态的时间(开机为 0)
bool          wifiReconnectRequested = false; // POST /api/wifi 后由 loop 立即重连
bool          apActive           = false;
String        apSsid             = "";
unsigned long apStopAt           = 0;     // 非 0 → 到时关闭热点
String        wifiLastError      = "";    // 最近一次连接失败原因
unsigned long wifiScanDoneTime   = 0;
String        wifiScanJson       = "[]";

// ====== 固件 / 网页上传:运行期状态 ======
bool          otaPendingVerify   = false; // 本次是 OTA 后首次启动,尚未确认健康
String        fwLastResult       = "";    // 最近一次固件上传/确认的结果
String        fwUploadError      = "";    // 当前固件上传请求的错误(空 = 成功)
bool          fwUploadStarted    = false; // 本次请求是否收到了 multipart 文件(否则不能访问 server.upload())
unsigned long fwRebootAt         = 0;     // 非 0 → 到时重启
bool          fsReady            = false; // LittleFS 是否挂载成功
File          webUploadFile;
String        webUploadPath      = "";
String        webUploadError     = "";    // 当前网页文件上传请求的错误(空 = 成功)
bool          webUploadStarted   = false;

// ---- 温湿度历史 ----
// 文件内容是 HistoryRecord 的定长数组,只追加;超出上限时保留末尾 N 条重写。
struct __attribute__((packed)) HistoryRecord {
  uint32_t ts;        // UTC 秒,区间结束时刻(10 分钟整点)
  int16_t tempCenti;  // 温度 ×100
  uint16_t humCenti;  // 湿度 ×100
  uint8_t relays;     // bit0 白天加热 bit1 夜间加热 bit2 UVB bit3 继电器4(区间内开过即置位);bit7 写入时为白天模式
  uint8_t reserved;
};
unsigned long lastHistorySampleTime = 0;
uint32_t      historySlot          = 0;   // 当前累积区间编号(UTC 秒 / 600),0 = 尚未开始
float         historyTempSum       = 0;
float         historyHumSum        = 0;
uint16_t      historySampleCount   = 0;
uint8_t       historyRelayBits     = 0;
uint32_t      historyLastArchiveKey = 0;  // 最近一次归档的时段编号,避免同一时段重复归档
size_t        historyRecentCount   = 0;   // recent.bin 中的记录条数
size_t        historyArchiveCount  = 0;   // archive.bin 中的记录条数
size_t        webUploadBytes     = 0;

String minuteToTimeString(int totalMinutes) {
  int hour = (totalMinutes / 60) % 24;
  int minute = totalMinutes % 60;
  char buffer[6];
  snprintf(buffer, sizeof(buffer), "%02d:%02d", hour, minute);
  return String(buffer);
}

int parseTimeToMinutes(const String& value) {
  if (value.length() != 5 || value.charAt(2) != ':') {
    return -1;
  }

  int hour = value.substring(0, 2).toInt();
  int minute = value.substring(3, 5).toInt();
  if (hour < 0 || hour > 23 || minute < 0 || minute > 59) {
    return -1;
  }

  return hour * 60 + minute;
}

String floatJsonValue(float value, int digits = 2) {
  if (isnan(value)) {
    return "null";
  }

  return String(value, digits);
}

String jsonEscape(const String& value) {
  String result;
  result.reserve(value.length() + 4);

  for (size_t i = 0; i < value.length(); ++i) {
    char c = value.charAt(i);
    if (c == '"' || c == '\\') {
      result += '\\';
    }
    result += c;
  }

  return result;
}

bool tryReadJsonString(const String& body, const char* key, String& value) {
  String pattern = "\"" + String(key) + "\"";
  int keyIndex = body.indexOf(pattern);
  if (keyIndex < 0) {
    return false;
  }

  int colonIndex = body.indexOf(':', keyIndex + pattern.length());
  if (colonIndex < 0) {
    return false;
  }

  int startQuote = body.indexOf('"', colonIndex + 1);
  if (startQuote < 0) {
    return false;
  }

  // 逐字符读取到未转义的结束引号,处理 \" \\ \/ 转义(WiFi 密码等可能含引号)
  String result;
  for (int i = startQuote + 1; i < (int)body.length(); i++) {
    char c = body.charAt(i);
    if (c == '"') {
      value = result;
      return true;
    }
    if (c == '\\' && i + 1 < (int)body.length()) {
      char next = body.charAt(++i);
      if (next == 'n') {
        result += '\n';
      } else if (next == 't') {
        result += '\t';
      } else {
        result += next;
      }
      continue;
    }
    result += c;
  }
  return false;
}

bool tryReadJsonFloat(const String& body, const char* key, float& value) {
  String pattern = "\"" + String(key) + "\"";
  int keyIndex = body.indexOf(pattern);
  if (keyIndex < 0) {
    return false;
  }

  int colonIndex = body.indexOf(':', keyIndex + pattern.length());
  if (colonIndex < 0) {
    return false;
  }

  int startIndex = colonIndex + 1;
  while (startIndex < body.length() &&
         (body.charAt(startIndex) == ' ' || body.charAt(startIndex) == '\t')) {
    startIndex++;
  }

  int endIndex = startIndex;
  while (endIndex < body.length()) {
    char c = body.charAt(endIndex);
    bool validChar = (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.';
    if (!validChar) {
      break;
    }
    endIndex++;
  }

  if (endIndex == startIndex) {
    return false;
  }

  value = body.substring(startIndex, endIndex).toFloat();
  return true;
}

bool tryReadJsonBool(const String& body, const char* key, bool& value) {
  String pattern = "\"" + String(key) + "\"";
  int keyIndex = body.indexOf(pattern);
  if (keyIndex < 0) {
    return false;
  }

  int colonIndex = body.indexOf(':', keyIndex + pattern.length());
  if (colonIndex < 0) {
    return false;
  }

  int startIndex = colonIndex + 1;
  while (startIndex < body.length() &&
         (body.charAt(startIndex) == ' ' || body.charAt(startIndex) == '\t')) {
    startIndex++;
  }

  // true / false
  if (body.indexOf("true", startIndex) == startIndex) {
    value = true;
    return true;
  }
  if (body.indexOf("false", startIndex) == startIndex) {
    value = false;
    return true;
  }

  // 兼容 1/0
  char c = body.charAt(startIndex);
  if (c == '1') {
    value = true;
    return true;
  }
  if (c == '0') {
    value = false;
    return true;
  }

  return false;
}

bool tryReadJsonInt(const String& body, const char* key, int& value) {
  float f = 0.0f;
  if (!tryReadJsonFloat(body, key, f)) {
    return false;
  }
  value = (int)f;
  return true;
}

void setRelay(uint8_t pin, bool on) {
  digitalWrite(pin, (on ^ RELAY_ACTIVE_LOW) ? HIGH : LOW);
}

void applyRelayStates() {
  setRelay(RELAY_DAY_HEAT_PIN, dayHeatingOn);
  setRelay(RELAY_NIGHT_HEAT_PIN, nightHeatingOn);
  setRelay(RELAY_DAY_UVB_PIN, uvbOn);
  setRelay(RELAY_RESERVED_PIN, reservedRelayOn);
}

void setupRelayPins() {
  pinMode(RELAY_DAY_HEAT_PIN, OUTPUT);
  pinMode(RELAY_NIGHT_HEAT_PIN, OUTPUT);
  pinMode(RELAY_DAY_UVB_PIN, OUTPUT);
  pinMode(RELAY_RESERVED_PIN, OUTPUT);
  applyRelayStates();
}

void loadConfig() {
  preferences.begin("sunbox", true);
  config.dayStartMinute = preferences.getInt("dayStart", DEFAULT_CONFIG.dayStartMinute);
  config.nightStartMinute = preferences.getInt("nightStart", DEFAULT_CONFIG.nightStartMinute);
  config.day.minTemp = preferences.getFloat("dayMin", DEFAULT_CONFIG.day.minTemp);
  config.day.maxTemp = preferences.getFloat("dayMax", DEFAULT_CONFIG.day.maxTemp);
  config.day.heatRole = (uint8_t)preferences.getUInt("dayHeatR", DEFAULT_CONFIG.day.heatRole);
  config.day.nightHeatRole = (uint8_t)preferences.getUInt("dayNHtR", DEFAULT_CONFIG.day.nightHeatRole);
  config.day.uvbRole = (uint8_t)preferences.getUInt("dayUvbR", DEFAULT_CONFIG.day.uvbRole);
  config.day.reservedRole = (uint8_t)preferences.getUInt("dayResR", DEFAULT_CONFIG.day.reservedRole);
  config.night.minTemp = preferences.getFloat("nightMin", DEFAULT_CONFIG.night.minTemp);
  config.night.maxTemp = preferences.getFloat("nightMax", DEFAULT_CONFIG.night.maxTemp);
  config.night.heatRole = (uint8_t)preferences.getUInt("ngtHeatR", DEFAULT_CONFIG.night.heatRole);
  config.night.nightHeatRole = (uint8_t)preferences.getUInt("ngtNHtR", DEFAULT_CONFIG.night.nightHeatRole);
  config.night.uvbRole = (uint8_t)preferences.getUInt("ngtUvbR", DEFAULT_CONFIG.night.uvbRole);
  config.night.reservedRole = (uint8_t)preferences.getUInt("ngtResR", DEFAULT_CONFIG.night.reservedRole);
  preferences.end();
}

void saveConfig() {
  preferences.begin("sunbox", false);
  preferences.putInt("dayStart", config.dayStartMinute);
  preferences.putInt("nightStart", config.nightStartMinute);
  preferences.putFloat("dayMin", config.day.minTemp);
  preferences.putFloat("dayMax", config.day.maxTemp);
  preferences.putUInt("dayHeatR", config.day.heatRole);
  preferences.putUInt("dayNHtR", config.day.nightHeatRole);
  preferences.putUInt("dayUvbR", config.day.uvbRole);
  preferences.putUInt("dayResR", config.day.reservedRole);
  preferences.putFloat("nightMin", config.night.minTemp);
  preferences.putFloat("nightMax", config.night.maxTemp);
  preferences.putUInt("ngtHeatR", config.night.heatRole);
  preferences.putUInt("ngtNHtR", config.night.nightHeatRole);
  preferences.putUInt("ngtUvbR", config.night.uvbRole);
  preferences.putUInt("ngtResR", config.night.reservedRole);
  preferences.end();
}

bool isValidRelayPin(int pin) {
  // ESP32-C3 安全通用输出引脚白名单:
  // 排除 0/1(I2C 占用)、11-17(SPI flash,使用会崩溃)、18/19(USB)、20/21(UART)
  return pin == 2 || pin == 3 || pin == 4 || pin == 5 ||
         pin == 6 || pin == 7 || pin == 8 || pin == 9 || pin == 10;
}

void loadPins() {
  preferences.begin("sunbox", true);
  RELAY_DAY_HEAT_PIN = (uint8_t)preferences.getUInt("pinDayHeat", DEFAULT_RELAY_DAY_HEAT_PIN);
  RELAY_NIGHT_HEAT_PIN = (uint8_t)preferences.getUInt("pinNightHeat", DEFAULT_RELAY_NIGHT_HEAT_PIN);
  RELAY_DAY_UVB_PIN = (uint8_t)preferences.getUInt("pinDayUvb", DEFAULT_RELAY_DAY_UVB_PIN);
  RELAY_RESERVED_PIN = (uint8_t)preferences.getUInt("pinReserved", DEFAULT_RELAY_RESERVED_PIN);
  preferences.end();
}

void savePins() {
  preferences.begin("sunbox", false);
  preferences.putUInt("pinDayHeat", RELAY_DAY_HEAT_PIN);
  preferences.putUInt("pinNightHeat", RELAY_NIGHT_HEAT_PIN);
  preferences.putUInt("pinDayUvb", RELAY_DAY_UVB_PIN);
  preferences.putUInt("pinReserved", RELAY_RESERVED_PIN);
  preferences.end();
}

// WiFi 凭据持久化(键 "wSsid"/"wPass")。NVS 为空时回退到源码中的出厂默认值。
void loadWifiConfig() {
  preferences.begin("sunbox", true);
  wifiSsid     = preferences.getString("wSsid", DEFAULT_WIFI_SSID);
  wifiPassword = preferences.getString("wPass", DEFAULT_WIFI_PASSWORD);
  preferences.end();
}

void saveWifiConfig() {
  preferences.begin("sunbox", false);
  preferences.putString("wSsid", wifiSsid);
  preferences.putString("wPass", wifiPassword);
  preferences.end();
}

void applyPinConfig() {
  // 先安全断开当前所有继电器引脚,再按新引脚重新初始化输出方向
  setRelay(RELAY_DAY_HEAT_PIN, false);
  setRelay(RELAY_NIGHT_HEAT_PIN, false);
  setRelay(RELAY_DAY_UVB_PIN, false);
  setRelay(RELAY_RESERVED_PIN, false);
  pinMode(RELAY_DAY_HEAT_PIN, OUTPUT);
  pinMode(RELAY_NIGHT_HEAT_PIN, OUTPUT);
  pinMode(RELAY_DAY_UVB_PIN, OUTPUT);
  pinMode(RELAY_RESERVED_PIN, OUTPUT);
  controlTemperature();
}

void resetConfigToDefault() {
  config = DEFAULT_CONFIG;
  saveConfig();
}

bool isTimeInRange(int nowMinute, int startMinute, int endMinute) {
  if (startMinute == endMinute) {
    return true;
  }

  if (startMinute < endMinute) {
    return nowMinute >= startMinute && nowMinute < endMinute;
  }

  return nowMinute >= startMinute || nowMinute < endMinute;
}

bool determineIsDayMode() {
  struct tm timeInfo;
  if (!getLocalTime(&timeInfo, 10)) {
    return true;
  }

  int nowMinute = timeInfo.tm_hour * 60 + timeInfo.tm_min;
  return isTimeInRange(nowMinute, config.dayStartMinute, config.nightStartMinute);
}

bool isValidRole(int r) {
  return r == ROLE_OFF || r == ROLE_ON || r == ROLE_HEAT;
}

// 按角色与当前温度计算继电器状态,保留滞回行为
bool computeRelayState(uint8_t role, float temp, float minT, float maxT, bool currentOn) {
  if (role == ROLE_ON) {
    return true;
  }
  if (role == ROLE_OFF) {
    return false;
  }
  // ROLE_HEAT:温度不可用则不加温(安全默认)
  if (isnan(temp)) {
    return false;
  }
  if (temp < minT) {
    return true;
  }
  if (temp > maxT) {
    return false;
  }
  return currentOn;  // 区间内保持原状(滞回)
}

void controlTemperature() {
  currentIsDayMode = determineIsDayMode();

  // 优先级 1:总开关关闭 → 所有继电器断开并锁定
  if (!powerEnabled) {
    dayHeatingOn = false;
    nightHeatingOn = false;
    uvbOn = false;
    reservedRelayOn = false;
    applyRelayStates();
    return;
  }

  // 优先级 2:手动覆盖期内 → 使用手动设定的状态,温控不介入
  if (millis() < manualOverrideEndTime) {
    dayHeatingOn = manualDayHeat;
    nightHeatingOn = manualNightHeat;
    uvbOn = manualUvb;
    reservedRelayOn = manualReserved;
    applyRelayStates();
    return;
  }

  // 优先级 3:按当前模式规则自动控制(各继电器独立按角色 + 温度阈值)
  const ModeRule& rule = currentIsDayMode ? config.day : config.night;
  dayHeatingOn = computeRelayState(rule.heatRole, currentTemperatureC, rule.minTemp, rule.maxTemp, dayHeatingOn);
  nightHeatingOn = computeRelayState(rule.nightHeatRole, currentTemperatureC, rule.minTemp, rule.maxTemp, nightHeatingOn);
  uvbOn = computeRelayState(rule.uvbRole, currentTemperatureC, rule.minTemp, rule.maxTemp, uvbOn);
  reservedRelayOn = computeRelayState(rule.reservedRole, currentTemperatureC, rule.minTemp, rule.maxTemp, reservedRelayOn);
  applyRelayStates();
}

void readTemperatureIfNeeded() {
  unsigned long now = millis();
  if (now - lastTemperatureSampleTime < TEMPERATURE_SAMPLE_INTERVAL_MS) {
    return;
  }

  lastTemperatureSampleTime = now;

  if (!aht20Ready) {
    currentTemperatureC = NAN;
    currentHumidity = NAN;
    controlTemperature();
    return;
  }

  sensors_event_t humidityEvent;
  sensors_event_t temperatureEvent;
  aht.getEvent(&humidityEvent, &temperatureEvent);
  currentTemperatureC = temperatureEvent.temperature;
  currentHumidity = humidityEvent.relative_humidity;
  controlTemperature();
}

String buildRulesJson() {
  String json = "{";
  json += "\"dayStart\":\"" + minuteToTimeString(config.dayStartMinute) + "\",";
  json += "\"nightStart\":\"" + minuteToTimeString(config.nightStartMinute) + "\",";
  json += "\"dayMinTemp\":" + String(config.day.minTemp, 1) + ",";
  json += "\"dayMaxTemp\":" + String(config.day.maxTemp, 1) + ",";
  json += "\"dayHeatRole\":" + String(config.day.heatRole) + ",";
  json += "\"dayNightHeatRole\":" + String(config.day.nightHeatRole) + ",";
  json += "\"dayUvbRole\":" + String(config.day.uvbRole) + ",";
  json += "\"dayReservedRole\":" + String(config.day.reservedRole) + ",";
  json += "\"nightMinTemp\":" + String(config.night.minTemp, 1) + ",";
  json += "\"nightMaxTemp\":" + String(config.night.maxTemp, 1) + ",";
  json += "\"nightHeatRole\":" + String(config.night.heatRole) + ",";
  json += "\"nightNightHeatRole\":" + String(config.night.nightHeatRole) + ",";
  json += "\"nightUvbRole\":" + String(config.night.uvbRole) + ",";
  json += "\"nightReservedRole\":" + String(config.night.reservedRole);
  json += "}";
  return json;
}

String buildStatusJson() {
  String json = "{";
  json += "\"firmwareVersion\":\"" + jsonEscape(FIRMWARE_VERSION) + "\",";
  json += "\"mode\":\"" + String(currentIsDayMode ? "day" : "night") + "\",";
  json += "\"temperatureC\":" + floatJsonValue(currentTemperatureC) + ",";
  json += "\"humidity\":" + floatJsonValue(currentHumidity) + ",";
  json += "\"wifiConnected\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false") + ",";
  json += "\"timeSynced\":" + String(timeServiceStarted ? "true" : "false") + ",";
  json += "\"sensorReady\":" + String(aht20Ready ? "true" : "false") + ",";
  json += "\"powerEnabled\":" + String(powerEnabled ? "true" : "false") + ",";
  json += "\"manualOverride\":" + String(millis() < manualOverrideEndTime ? "true" : "false") + ",";
  json += "\"pins\":{";
  json += "\"i2cSda\":" + String(I2C_SDA_PIN) + ",";
  json += "\"i2cScl\":" + String(I2C_SCL_PIN) + ",";
  json += "\"relayDayHeat\":" + String(RELAY_DAY_HEAT_PIN) + ",";
  json += "\"relayNightHeat\":" + String(RELAY_NIGHT_HEAT_PIN) + ",";
  json += "\"relayDayUvb\":" + String(RELAY_DAY_UVB_PIN) + ",";
  json += "\"relay4\":" + String(RELAY_RESERVED_PIN);
  json += "},";
  json += "\"relays\":{";
  json += "\"dayHeat\":" + String(dayHeatingOn ? "true" : "false") + ",";
  json += "\"nightHeat\":" + String(nightHeatingOn ? "true" : "false") + ",";
  json += "\"uvb\":" + String(uvbOn ? "true" : "false") + ",";
  json += "\"relay4\":" + String(reservedRelayOn ? "true" : "false");
  json += "},";
  json += "\"rules\":" + buildRulesJson();
  json += ",\"webui\":" + buildWebUiJson();
  json += ",\"firmware\":" + buildFirmwareJson();
  json += ",\"wifi\":" + buildWifiJson();
  json += ",\"history\":" + buildHistoryJson();
  json += "}";
  return json;
}

void applyCorsHeaders() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
}

void sendJson(int code, const String& body) {
  applyCorsHeaders();
  server.send(code, "application/json", body);
}

// ====================================================================
// 固件 / 网页 UI 上传(浏览器经 /update 页面或 API 手动上传,无需服务器)
// --------------------------------------------------------------------
// 上传请求在 server.handleClient() 内同步处理,传输期间 loop() 暂停,
// 因此上传回调每收到一块数据都调用 readTemperatureIfNeeded(),保证温控不中断。
//   固件:POST /api/firmware → 流式写入空闲 OTA 分区 → 校验通过后重启
//   网页:begin(清空暂存)→ 逐个 upload → commit(整体替换)/ reset(回退内置 UI)
// ====================================================================

// 由请求路径推断 MIME(规则与 tools/gen_web_assets.ps1 保持一致)。
const char* inferAssetMime(const String& path) {
  if (path == "/") return "text/html";
  int dot = path.lastIndexOf('.');
  if (dot < 0) return "application/octet-stream";
  String ext = path.substring(dot);
  ext.toLowerCase();
  if (ext == ".html" || ext == ".htm") return "text/html";
  if (ext == ".css")  return "text/css";
  if (ext == ".js")   return "application/javascript";
  if (ext == ".json") return "application/json";
  if (ext == ".webmanifest") return "application/manifest+json";
  if (ext == ".svg")  return "image/svg+xml";
  if (ext == ".png")  return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".ico")  return "image/x-icon";
  if (ext == ".woff2") return "font/woff2";
  if (ext == ".woff") return "font/woff";
  return "application/octet-stream";
}

// 上传页:固件与网页 UI 都从这里上传。内置于固件,网页 UI 损坏时也能用。
const char UPDATE_PAGE_HTML[] PROGMEM = R"rawliteral(<!doctype html>
<html lang="zh"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>SunBox 更新</title>
<style>body{font-family:sans-serif;max-width:480px;margin:24px auto;padding:0 16px;color:#222}
h3{margin-top:28px}input,button{width:100%;box-sizing:border-box;padding:10px;margin:6px 0;font-size:15px}
button{background:#d97706;border:0;color:#fff;border-radius:6px}button.alt{background:#6b7280}
.box{padding:10px;background:#f3f4f6;border-radius:6px;white-space:pre-line;font-size:14px}
progress{width:100%}</style></head>
<body><h2>SunBox 更新</h2>
<div class="box" id="info">读取中...</div>
<h3>固件(.bin)</h3>
<input type="file" id="fw" accept=".bin">
<button onclick="upFw()">上传固件并重启</button>
<progress id="fwp" value="0" max="100"></progress>
<div class="box" id="fws">选择编译产物 SunBox.ino.bin</div>
<h3>网页 UI(选择 web 文件夹)</h3>
<input type="file" id="web" webkitdirectory multiple>
<button onclick="upWeb()">上传网页</button>
<button class="alt" onclick="resetWeb()">恢复固件内置网页</button>
<div class="box" id="ws">只上传文件夹内的 *.gz 文件,路径规则同 gen_web_assets.ps1</div>
<script>
function $(i){return document.getElementById(i)}
function j(r){return r.json()}
function info(){Promise.all([fetch('/api/firmware').then(j),fetch('/api/webui').then(j)]).then(function(a){
var f=a[0],w=a[1];$('info').textContent='固件版本: '+f.version+'(编译于 '+f.buildTime+')'+(f.pendingVerify?'\n新固件待确认(连上 WiFi 后自动确认)':'')+(f.lastResult?'\n上次结果: '+f.lastResult:'')
+'\n网页来源: '+({uploaded:'已上传',builtin:'固件内置',none:'无'}[w.source]||w.source)+',存储 '+w.fsUsedBytes+'/'+w.fsTotalBytes+' 字节'}).catch(function(){$('info').textContent='无法读取状态'})}
function upFw(){var f=$('fw').files[0];if(!f){$('fws').textContent='请先选择 .bin 文件';return}
var fd=new FormData();fd.append('firmware',f,f.name);var x=new XMLHttpRequest();x.open('POST','/api/firmware');
x.upload.onprogress=function(e){if(e.lengthComputable)$('fwp').value=e.loaded*100/e.total};
x.onload=function(){var d={};try{d=JSON.parse(x.responseText)}catch(e){}
if(x.status==200){$('fws').textContent='写入成功,设备重启中...';setTimeout(wait,5000)}else{$('fws').textContent='失败: '+(d.error||x.status)}};
x.onerror=function(){$('fws').textContent='上传中断'};$('fws').textContent='上传中,请勿断电...';x.send(fd)}
function wait(){fetch('/api/firmware').then(j).then(function(){$('fws').textContent='设备已重启';info()}).catch(function(){setTimeout(wait,2000)})}
function post(u){return fetch(u,{method:'POST'}).then(function(r){return r.json().then(function(d){if(!r.ok)throw new Error(d.error||r.status);return d})})}
function upWeb(){var fs=[].slice.call($('web').files).filter(function(f){return /\.gz$/i.test(f.name)});
if(!fs.length){$('ws').textContent='所选文件夹里没有 .gz 文件';return}
var i=0;post('/api/webui/begin').then(function next(){
if(i>=fs.length)return post('/api/webui/commit').then(function(){$('ws').textContent='网页已更新,共 '+fs.length+' 个文件,刷新页面生效';info()});
var f=fs[i++],p=f.webkitRelativePath.split('/').slice(1).join('/');$('ws').textContent='上传 '+i+'/'+fs.length+': '+p;
var fd=new FormData();fd.append('file',f,f.name);
return fetch('/api/webui/upload?path='+encodeURIComponent('/'+p),{method:'POST',body:fd}).then(function(r){return r.json().then(function(d){if(!r.ok)throw new Error(p+': '+(d.error||r.status))})}).then(next)
}).catch(function(e){$('ws').textContent='失败: '+e.message+'(原网页保持不变)'})}
function resetWeb(){post('/api/webui/reset').then(function(){$('ws').textContent='已恢复固件内置网页';info()}).catch(function(e){$('ws').textContent='失败: '+e.message})}
info();
</script></body></html>)rawliteral";

void handleUpdatePage() {
  server.send_P(200, "text/html; charset=utf-8", UPDATE_PAGE_HTML);
}

// ---------------- 固件上传 ----------------

String buildFirmwareJson() {
  String json = "{";
  json += "\"version\":\"" + jsonEscape(FIRMWARE_VERSION) + "\",";
  json += "\"buildTime\":\"" + String(__DATE__ " " __TIME__) + "\",";
  json += "\"maxSizeBytes\":" + String((unsigned long)ESP.getFreeSketchSpace()) + ",";
  json += "\"pendingVerify\":" + String(otaPendingVerify ? "true" : "false") + ",";
  json += "\"lastResult\":\"" + jsonEscape(fwLastResult) + "\"";
  json += "}";
  return json;
}

void handleGetFirmware() {
  sendJson(200, buildFirmwareJson());
}

// multipart 数据回调:边收边写 OTA 分区。镜像格式/芯片型号由 Update 与 ESP-IDF 校验。
void handleFirmwareUploadData() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    fwUploadStarted = true;
    fwUploadError = "";
    Serial.println("Firmware upload started: " + upload.filename);
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      fwUploadError = String("ota begin failed: ") + Update.errorString();
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (fwUploadError.length() == 0 &&
        Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      fwUploadError = String("write failed: ") + Update.errorString();
      Update.abort();
    }
    readTemperatureIfNeeded();
  } else if (upload.status == UPLOAD_FILE_END) {
    if (fwUploadError.length() == 0) {
      // end(true):大小未知,以实际收到的字节为准;会校验镜像并切换启动分区
      if (upload.totalSize == 0) {
        fwUploadError = "empty file";
        Update.abort();
      } else if (!Update.end(true)) {
        fwUploadError = String("image verify failed: ") + Update.errorString();
      }
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    if (Update.isRunning()) {
      Update.abort();
    }
    fwUploadError = "upload aborted";
  }
}

void handleFirmwareUploadDone() {
  if (!fwUploadStarted) {
    fwUploadError = "missing multipart file field";
  }
  fwUploadStarted = false;
  if (fwUploadError.length() > 0) {
    fwLastResult = fwUploadError;
    Serial.println("Firmware upload failed: " + fwUploadError);
    sendJson(400, "{\"ok\":false,\"error\":\"" + jsonEscape(fwUploadError) + "\"}");
    return;
  }
  fwLastResult = "installed, rebooting";
  fwRebootAt = millis() + FW_REBOOT_DELAY_MS;
  Serial.println("Firmware written and verified, rebooting...");
  sendJson(200, "{\"ok\":true,\"message\":\"firmware installed, rebooting\"}");
}

// 固件写入成功后,由 loop 延迟重启(让 HTTP 响应先发出)。
void handleScheduledReboot() {
  if (fwRebootAt != 0 && (long)(millis() - fwRebootAt) >= 0) {
    ESP.restart();
  }
}

// ---------------- 网页 UI 上传(LittleFS) ----------------

// 递归删除目录(不存在视为成功)。先收集条目再删除,避免边遍历边修改。
bool removeDirRecursive(const String& dir) {
  File root = LittleFS.open(dir);
  if (!root) {
    return true;
  }
  if (!root.isDirectory()) {
    root.close();
    return LittleFS.remove(dir);
  }
  std::vector<String> files;
  std::vector<String> dirs;
  File entry = root.openNextFile();
  while (entry) {
    if (entry.isDirectory()) {
      dirs.push_back(String(entry.path()));
    } else {
      files.push_back(String(entry.path()));
    }
    entry.close();
    entry = root.openNextFile();
  }
  root.close();
  for (const String& f : files) {
    LittleFS.remove(f);
  }
  for (const String& d : dirs) {
    removeDirRecursive(d);
  }
  return LittleFS.rmdir(dir);
}

// 为 path 逐级创建父目录。
void ensureParentDirs(const String& path) {
  int slash = path.indexOf('/', 1);
  while (slash > 0) {
    String dir = path.substring(0, slash);
    if (!LittleFS.exists(dir)) {
      LittleFS.mkdir(dir);
    }
    slash = path.indexOf('/', slash + 1);
  }
}

// 上传路径白名单:以 / 开头,仅字母数字与 . _ - /,不含 .. 与 //。
bool isSafeUploadPath(const String& path) {
  if (path.length() < 2 || path.length() > WEB_UPLOAD_PATH_MAX || path.charAt(0) != '/') {
    return false;
  }
  if (path.indexOf("..") >= 0 || path.indexOf("//") >= 0 || path.endsWith("/")) {
    return false;
  }
  for (size_t i = 0; i < path.length(); i++) {
    char c = path.charAt(i);
    bool ok = isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-' || c == '/';
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool hasIndexHtml(const String& dir) {
  return LittleFS.exists(dir + "/index.html.gz") || LittleFS.exists(dir + "/index.html");
}

bool uploadedWebActive() {
  return fsReady && hasIndexHtml(WEB_FS_DIR);
}

// 列出目录下的文件(递归),path 相对于 baseLen 截取后输出。
void appendFileListJson(const String& dir, size_t baseLen, String& json, int& count) {
  File root = LittleFS.open(dir);
  if (!root || !root.isDirectory()) {
    return;
  }
  File entry = root.openNextFile();
  while (entry) {
    String p = String(entry.path());
    if (entry.isDirectory()) {
      entry.close();
      appendFileListJson(p, baseLen, json, count);
    } else {
      if (count++ > 0) json += ",";
      json += "{\"path\":\"" + jsonEscape(p.substring(baseLen)) + "\",\"size\":" + String((unsigned long)entry.size()) + "}";
      entry.close();
    }
    entry = root.openNextFile();
  }
  root.close();
}

String buildWebUiJson() {
  String source = uploadedWebActive() ? "uploaded" : (WEB_UI_ENABLED ? "builtin" : "none");
  String json = "{";
  json += "\"source\":\"" + source + "\",";
  json += "\"fsReady\":" + String(fsReady ? "true" : "false") + ",";
  json += "\"fsTotalBytes\":" + String(fsReady ? (unsigned long)LittleFS.totalBytes() : 0UL) + ",";
  json += "\"fsUsedBytes\":" + String(fsReady ? (unsigned long)LittleFS.usedBytes() : 0UL) + ",";
  json += "\"files\":[";
  int count = 0;
  if (fsReady) {
    appendFileListJson(WEB_FS_DIR, strlen(WEB_FS_DIR), json, count);
  }
  json += "]}";
  return json;
}

void handleGetWebUi() {
  sendJson(200, buildWebUiJson());
}

bool requireFs() {
  if (!fsReady) {
    sendJson(503, "{\"error\":\"filesystem not available (flash over USB with partitions.csv)\"}");
    return false;
  }
  return true;
}

// 开始一次网页上传:清空暂存目录。
void handleWebUiBegin() {
  if (!requireFs()) return;
  removeDirRecursive(WEB_FS_STAGING_DIR);
  LittleFS.mkdir(WEB_FS_STAGING_DIR);
  sendJson(200, "{\"ok\":true}");
}

// multipart 数据回调:把文件写入暂存目录。目标路径取查询参数 path(如 /assets/x.js.gz)。
void handleWebUiUploadData() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    webUploadStarted = true;
    webUploadError = "";
    webUploadBytes = 0;
    webUploadPath = server.hasArg("path") ? server.arg("path") : ("/" + upload.filename);
    if (!fsReady) {
      webUploadError = "filesystem not available";
    } else if (!isSafeUploadPath(webUploadPath)) {
      webUploadError = "invalid path";
    } else if (!LittleFS.exists(WEB_FS_STAGING_DIR)) {
      webUploadError = "call POST /api/webui/begin first";
    } else {
      String full = String(WEB_FS_STAGING_DIR) + webUploadPath;
      ensureParentDirs(full);
      webUploadFile = LittleFS.open(full, "w");
      if (!webUploadFile) {
        webUploadError = "open failed";
      }
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (webUploadError.length() == 0) {
      if (webUploadFile.write(upload.buf, upload.currentSize) != upload.currentSize) {
        webUploadError = "write failed (storage full?)";
      }
      webUploadBytes += upload.currentSize;
    }
    readTemperatureIfNeeded();
  } else if (upload.status == UPLOAD_FILE_END || upload.status == UPLOAD_FILE_ABORTED) {
    if (webUploadFile) {
      webUploadFile.close();
    }
    if (upload.status == UPLOAD_FILE_ABORTED) {
      webUploadError = "upload aborted";
    }
    if (webUploadError.length() > 0 && fsReady && isSafeUploadPath(webUploadPath)) {
      LittleFS.remove(String(WEB_FS_STAGING_DIR) + webUploadPath);
    }
  }
}

void handleWebUiUploadDone() {
  if (!webUploadStarted) {
    webUploadError = "missing multipart file field";
  }
  webUploadStarted = false;
  if (webUploadError.length() > 0) {
    sendJson(400, "{\"ok\":false,\"error\":\"" + jsonEscape(webUploadError) + "\"}");
    return;
  }
  sendJson(200, "{\"ok\":true,\"path\":\"" + jsonEscape(webUploadPath) + "\",\"size\":" + String((unsigned long)webUploadBytes) + "}");
}

// 提交:暂存目录整体替换正式目录。暂存必须包含 index.html(.gz)。
void handleWebUiCommit() {
  if (!requireFs()) return;
  if (!hasIndexHtml(WEB_FS_STAGING_DIR)) {
    sendJson(400, "{\"error\":\"staging has no /index.html(.gz), upload it first\"}");
    return;
  }
  removeDirRecursive(WEB_FS_OLD_DIR);
  bool hadCurrent = LittleFS.exists(WEB_FS_DIR);
  if (hadCurrent && !LittleFS.rename(WEB_FS_DIR, WEB_FS_OLD_DIR)) {
    sendJson(500, "{\"error\":\"failed to move current web ui\"}");
    return;
  }
  if (!LittleFS.rename(WEB_FS_STAGING_DIR, WEB_FS_DIR)) {
    if (hadCurrent) {
      LittleFS.rename(WEB_FS_OLD_DIR, WEB_FS_DIR);  // 还原
    }
    sendJson(500, "{\"error\":\"failed to activate uploaded web ui\"}");
    return;
  }
  removeDirRecursive(WEB_FS_OLD_DIR);
  sendJson(200, String("{\"ok\":true,\"webui\":") + buildWebUiJson() + "}");
}

// 删除已上传的网页,回退到固件内置 UI。
void handleWebUiReset() {
  if (!requireFs()) return;
  removeDirRecursive(WEB_FS_DIR);
  removeDirRecursive(WEB_FS_STAGING_DIR);
  removeDirRecursive(WEB_FS_OLD_DIR);
  sendJson(200, String("{\"ok\":true,\"webui\":") + buildWebUiJson() + "}");
}

void initFileSystem() {
  // 分区不存在(未按 partitions.csv 烧录)时挂载失败,网页上传与历史记录不可用,其余功能照常
  fsReady = LittleFS.begin(true);
  if (!fsReady) {
    Serial.println("LittleFS mount failed, web ui upload disabled.");
    return;
  }
  // 上次提交中途断电:正式目录缺失但旧目录还在 → 还原
  if (!LittleFS.exists(WEB_FS_DIR) && LittleFS.exists(WEB_FS_OLD_DIR)) {
    LittleFS.rename(WEB_FS_OLD_DIR, WEB_FS_DIR);
  }
}

// ====================================================================
// 温湿度历史记录
// --------------------------------------------------------------------
// loop 每 10 秒累加一次当前读数;跨过 10 分钟整点时把区间平均值追加到 recent.bin,
// 若该记录落在 00/06/12/18 点的那个小时内且本时段尚未归档,再追加到 archive.bin。
// 文件只追加,超出上限时保留末尾 N 条写入临时文件再原子替换(断电不丢旧数据)。
// ====================================================================

bool timeIsValid() {
  return time(nullptr) >= TIME_VALID_AFTER;
}

size_t historyFileCount(const char* path) {
  if (!LittleFS.exists(path)) {
    return 0;
  }
  File f = LittleFS.open(path, "r");
  if (!f) {
    return 0;
  }
  size_t n = f.size() / sizeof(HistoryRecord);
  f.close();
  return n;
}

bool historyReadLast(const char* path, HistoryRecord& r) {
  if (!LittleFS.exists(path)) {
    return false;
  }
  File f = LittleFS.open(path, "r");
  if (!f) {
    return false;
  }
  size_t n = f.size() / sizeof(HistoryRecord);
  bool ok = n > 0 && f.seek((n - 1) * sizeof(HistoryRecord)) &&
            f.read((uint8_t*)&r, sizeof(r)) == sizeof(r);
  f.close();
  return ok;
}

bool historyAppend(const char* path, const HistoryRecord& r) {
  File f = LittleFS.open(path, "a");
  if (!f) {
    return false;
  }
  bool ok = f.write((const uint8_t*)&r, sizeof(r)) == sizeof(r);
  f.close();
  return ok;
}

// 只保留文件末尾 keep 条完整记录(同时丢掉断电留下的半条)。
bool historyCompactFile(const char* path, size_t keep) {
  File src = LittleFS.open(path, "r");
  if (!src) {
    return false;
  }
  size_t total = src.size() / sizeof(HistoryRecord);
  size_t skip = total > keep ? total - keep : 0;
  File dst = LittleFS.open(HISTORY_TMP_FILE, "w");
  if (!dst) {
    src.close();
    return false;
  }
  bool ok = src.seek(skip * sizeof(HistoryRecord));
  size_t remaining = (total - skip) * sizeof(HistoryRecord);
  uint8_t buf[sizeof(HistoryRecord) * 32];
  while (ok && remaining > 0) {
    size_t want = remaining < sizeof(buf) ? remaining : sizeof(buf);
    size_t n = src.read(buf, want);
    ok = n == want && dst.write(buf, n) == n;
    remaining -= n;
  }
  src.close();
  dst.close();
  if (!ok) {
    LittleFS.remove(HISTORY_TMP_FILE);
    return false;
  }
  return LittleFS.rename(HISTORY_TMP_FILE, path);
}

// 归档时段编号:本地时间落在 00/06/12/18 点那个小时内时返回 (本地日 × 4 + 时段 + 1),否则 0。
// 直接用编译期时区偏移计算,开机读取旧记录时(尚未 configTime)也能得到一致结果。
uint32_t historyArchiveKey(uint32_t ts) {
  uint32_t local = ts + GMT_OFFSET_SECONDS + DAYLIGHT_OFFSET_SECONDS;
  uint32_t hour = (local % 86400) / 3600;
  if (hour % HISTORY_ARCHIVE_HOUR_STEP != 0) {
    return 0;
  }
  return (local / 86400) * (24 / HISTORY_ARCHIVE_HOUR_STEP) + hour / HISTORY_ARCHIVE_HOUR_STEP + 1;
}

void initHistory() {
  if (!fsReady) {
    return;
  }
  if (!LittleFS.exists(HISTORY_DIR)) {
    LittleFS.mkdir(HISTORY_DIR);
  }
  if (LittleFS.exists(HISTORY_TMP_FILE)) {
    LittleFS.remove(HISTORY_TMP_FILE);
  }
  // 写入中途断电可能留下半条记录:截掉,保证之后追加仍按记录对齐
  const char* files[] = {HISTORY_RECENT_FILE, HISTORY_ARCHIVE_FILE};
  for (const char* path : files) {
    if (!LittleFS.exists(path)) {
      continue;
    }
    File f = LittleFS.open(path, "r");
    bool misaligned = f && f.size() % sizeof(HistoryRecord) != 0;
    f.close();
    if (misaligned) {
      historyCompactFile(path, SIZE_MAX);
    }
  }
  historyRecentCount = historyFileCount(HISTORY_RECENT_FILE);
  historyArchiveCount = historyFileCount(HISTORY_ARCHIVE_FILE);
  HistoryRecord last;
  if (historyReadLast(HISTORY_ARCHIVE_FILE, last)) {
    historyLastArchiveKey = historyArchiveKey(last.ts);
  }
  Serial.println("History: " + String((unsigned long)historyRecentCount) + " recent, " +
                 String((unsigned long)historyArchiveCount) + " archived.");
}

void writeHistoryRecord(uint32_t ts) {
  HistoryRecord r;
  r.ts = ts;
  r.tempCenti = (int16_t)lroundf(historyTempSum / historySampleCount * 100.0f);
  r.humCenti = (uint16_t)lroundf(constrain(historyHumSum / historySampleCount, 0.0f, 100.0f) * 100.0f);
  r.relays = historyRelayBits | (currentIsDayMode ? 0x80 : 0);
  r.reserved = 0;

  if (historyAppend(HISTORY_RECENT_FILE, r)) {
    historyRecentCount++;
    if (historyRecentCount >= HISTORY_RECENT_MAX * 2 && historyCompactFile(HISTORY_RECENT_FILE, HISTORY_RECENT_MAX)) {
      historyRecentCount = HISTORY_RECENT_MAX;
    }
  }

  uint32_t key = historyArchiveKey(ts);
  if (key != 0 && key != historyLastArchiveKey && historyAppend(HISTORY_ARCHIVE_FILE, r)) {
    historyLastArchiveKey = key;
    historyArchiveCount++;
    if (historyArchiveCount >= HISTORY_ARCHIVE_MAX + HISTORY_ARCHIVE_SLACK &&
        historyCompactFile(HISTORY_ARCHIVE_FILE, HISTORY_ARCHIVE_MAX)) {
      historyArchiveCount = HISTORY_ARCHIVE_MAX;
    }
  }
}

void recordHistoryIfNeeded() {
  unsigned long nowMs = millis();
  if (nowMs - lastHistorySampleTime < HISTORY_SAMPLE_INTERVAL_MS) {
    return;
  }
  lastHistorySampleTime = nowMs;
  if (!fsReady) {
    return;
  }
  time_t now = time(nullptr);
  if (now < TIME_VALID_AFTER) {
    return;  // NTP 未同步:没有可信时间戳,不记录
  }

  uint32_t slot = (uint32_t)now / HISTORY_INTERVAL_SEC;
  if (slot != historySlot) {
    // 跨过 10 分钟整点。只在区间连续时写入;时间跳变或长时间未采样(如上传阻塞)则丢弃
    if (slot == historySlot + 1 && historySampleCount > 0) {
      writeHistoryRecord(slot * HISTORY_INTERVAL_SEC);
    }
    historySlot = slot;
    historyTempSum = 0;
    historyHumSum = 0;
    historySampleCount = 0;
    historyRelayBits = 0;
  }

  if (!isnan(currentTemperatureC) && !isnan(currentHumidity)) {
    historyTempSum += currentTemperatureC;
    historyHumSum += currentHumidity;
    historySampleCount++;
  }
  historyRelayBits |= (dayHeatingOn ? 0x01 : 0) | (nightHeatingOn ? 0x02 : 0) |
                      (uvbOn ? 0x04 : 0) | (reservedRelayOn ? 0x08 : 0);
}

String buildHistoryJson() {
  String json = "{";
  json += "\"recording\":" + String(fsReady && timeIsValid() ? "true" : "false") + ",";
  json += "\"recentCount\":" + String((unsigned long)historyRecentCount) + ",";
  json += "\"archiveCount\":" + String((unsigned long)historyArchiveCount);
  json += "}";
  return json;
}

// 逐条输出 [ts,温度,湿度,继电器位] 到 chunk,满 1KB 即发送一块。
// newer=true 输出 ts > cutoff 的记录,否则输出 ts <= cutoff 的记录。
void streamHistoryRecords(const char* path, uint32_t cutoff, bool newer, String& chunk) {
  if (!LittleFS.exists(path)) {
    return;
  }
  File f = LittleFS.open(path, "r");
  if (!f) {
    return;
  }
  bool first = true;
  HistoryRecord buf[32];
  char row[64];
  size_t n;
  while ((n = f.read((uint8_t*)buf, sizeof(buf)) / sizeof(HistoryRecord)) > 0) {
    for (size_t i = 0; i < n; i++) {
      const HistoryRecord& r = buf[i];
      if (newer ? r.ts <= cutoff : r.ts > cutoff) {
        continue;
      }
      snprintf(row, sizeof(row), "%s[%lu,%.2f,%.2f,%u]", first ? "" : ",", (unsigned long)r.ts,
               r.tempCenti / 100.0f, r.humCenti / 100.0f, (unsigned)r.relays);
      chunk += row;
      first = false;
    }
    if (chunk.length() >= 1024) {
      server.sendContent(chunk);
      chunk = "";
      readTemperatureIfNeeded();
    }
  }
  f.close();
}

// 数据最多约 3000 条(约 80KB JSON),不能整体拼成 String,改用分块传输流式输出。
void handleGetHistory() {
  if (!requireFs()) {
    return;
  }
  String part = server.hasArg("part") ? server.arg("part") : String("all");
  bool wantRecent = part == "all" || part == "recent";
  bool wantArchive = part == "all" || part == "archive";
  if (!wantRecent && !wantArchive) {
    sendJson(400, "{\"error\":\"part must be recent, archive or all\"}");
    return;
  }

  // 以当前时间为准划分“最近 7 天”;时间未同步时退而以最后一条记录的时间为准
  bool synced = timeIsValid();
  uint32_t ref = synced ? (uint32_t)time(nullptr) : 0;
  HistoryRecord last;
  if (!synced && historyReadLast(HISTORY_RECENT_FILE, last)) {
    ref = last.ts;
  }
  uint32_t cutoff = ref > HISTORY_RECENT_SEC ? ref - HISTORY_RECENT_SEC : 0;

  applyCorsHeaders();
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  String chunk = "{\"timeSynced\":" + String(synced ? "true" : "false") +
                 ",\"intervalSec\":" + String(HISTORY_INTERVAL_SEC) +
                 ",\"fields\":[\"ts\",\"temperatureC\",\"humidity\",\"relays\"]";
  if (wantRecent) {
    chunk += ",\"recent\":[";
    streamHistoryRecords(HISTORY_RECENT_FILE, cutoff, true, chunk);
    chunk += "]";
  }
  if (wantArchive) {
    chunk += ",\"archive\":[";
    streamHistoryRecords(HISTORY_ARCHIVE_FILE, cutoff, false, chunk);
    chunk += "]";
  }
  chunk += "}";
  server.sendContent(chunk);
  server.sendContent("");  // 结束分块传输
}

void handleClearHistory() {
  if (!requireFs()) {
    return;
  }
  if (LittleFS.exists(HISTORY_RECENT_FILE)) {
    LittleFS.remove(HISTORY_RECENT_FILE);
  }
  if (LittleFS.exists(HISTORY_ARCHIVE_FILE)) {
    LittleFS.remove(HISTORY_ARCHIVE_FILE);
  }
  historyRecentCount = 0;
  historyArchiveCount = 0;
  historyLastArchiveKey = 0;
  sendJson(200, "{\"ok\":true,\"history\":" + buildHistoryJson() + "}");
}

// ---------------- 静态资源服务 ----------------

// HTML 不缓存(上传/升级后立即生效),其余带 hash 的资源缓存一天。
void sendAssetCacheHeader(const char* mime) {
  server.sendHeader("Cache-Control", strcmp(mime, "text/html") == 0 ? "no-cache" : "max-age=86400");
}

// 已上传的网页:/ → /www/index.html(.gz),其余 → /www<uri>(.gz)。
bool tryServeUploadedAsset(const String& uri) {
  if (!fsReady) {
    return false;
  }
  String base = String(WEB_FS_DIR) + (uri == "/" ? String("/index.html") : uri);
  const char* mime = inferAssetMime(uri);
  bool gz = LittleFS.exists(base + ".gz");
  String filePath = gz ? base + ".gz" : base;
  if (!gz && !LittleFS.exists(filePath)) {
    return false;
  }
  File f = LittleFS.open(filePath, "r");
  if (!f || f.isDirectory()) {
    return false;
  }
  applyCorsHeaders();
  sendAssetCacheHeader(mime);
  // streamFile 会为 .gz 自动加 Content-Encoding,但 octet-stream 类型除外,这里补上
  if (gz && strcmp(mime, "application/octet-stream") == 0) {
    server.sendHeader("Content-Encoding", "gzip");
  }
  server.streamFile(f, mime);
  f.close();
  return true;
}

#if WEB_UI_ENABLED
// 发送一条预压缩资源(存于 PROGMEM)。
void serveAsset(const WebAsset& a) {
  applyCorsHeaders();
  server.sendHeader("Content-Encoding", "gzip");
  sendAssetCacheHeader(a.mime);
  server.send_P(200, a.mime, (const char*)a.data, a.len);
}
#endif

// 按请求路径查找:已上传的网页优先,其次固件内置资源。命中即发送并返回 true。
bool tryServeAsset(const String& uri) {
  if (uploadedWebActive() && tryServeUploadedAsset(uri)) {
    return true;
  }
#if WEB_UI_ENABLED
  for (size_t i = 0; i < WEB_ASSET_COUNT; i++) {
    if (uri == WEB_ASSETS[i].path) {
      serveAsset(WEB_ASSETS[i]);
      return true;
    }
  }
#endif
  return false;
}

void handleRoot() {
  if (captivePortalRedirect()) {
    return;
  }
  // 远端热更新资源优先,其次内置 PROGMEM 资源
  if (tryServeAsset("/")) {
    return;
  }
#if WEB_UI_ENABLED
  sendJson(404, "{\"error\":\"index.html not bundled\"}");
#else
  sendJson(200, "{\"name\":\"SunBox\",\"message\":\"Use /api/status, /api/rules, /api/config/reset, /api/power, /api/relays, /api/pins, /api/wifi, /api/history; upload firmware / web ui at /update\",\"configPostFormat\":\"JSON or form fields\"}");
#endif
}

void handleStatus() {
  sendJson(200, buildStatusJson());
}

void handleGetRules() {
  sendJson(200, buildRulesJson());
}

void handleUpdateRules() {
  String dayStartValue;
  String nightStartValue;
  float dayMin = 0.0f;
  float dayMax = 0.0f;
  float nightMin = 0.0f;
  float nightMax = 0.0f;
  int dayHeatR = 0, dayNHtR = 0, dayUvbR = 0, dayResR = 0;
  int nightHeatR = 0, nightNHtR = 0, nightUvbR = 0, nightResR = 0;

  bool hasJsonBody = server.hasArg("plain") && server.arg("plain").length() > 0;
  if (hasJsonBody) {
    String body = server.arg("plain");
    bool ok = tryReadJsonString(body, "dayStart", dayStartValue) &&
              tryReadJsonString(body, "nightStart", nightStartValue) &&
              tryReadJsonFloat(body, "dayMinTemp", dayMin) &&
              tryReadJsonFloat(body, "dayMaxTemp", dayMax) &&
              tryReadJsonInt(body, "dayHeatRole", dayHeatR) &&
              tryReadJsonInt(body, "dayNightHeatRole", dayNHtR) &&
              tryReadJsonInt(body, "dayUvbRole", dayUvbR) &&
              tryReadJsonInt(body, "dayReservedRole", dayResR) &&
              tryReadJsonFloat(body, "nightMinTemp", nightMin) &&
              tryReadJsonFloat(body, "nightMaxTemp", nightMax) &&
              tryReadJsonInt(body, "nightHeatRole", nightHeatR) &&
              tryReadJsonInt(body, "nightNightHeatRole", nightNHtR) &&
              tryReadJsonInt(body, "nightUvbRole", nightUvbR) &&
              tryReadJsonInt(body, "nightReservedRole", nightResR);
    if (!ok) {
      sendJson(400, "{\"error\":\"invalid json body\"}");
      return;
    }
  } else {
    if (!server.hasArg("dayStart") || !server.hasArg("nightStart") ||
        !server.hasArg("dayMinTemp") || !server.hasArg("dayMaxTemp") ||
        !server.hasArg("dayHeatRole") || !server.hasArg("dayNightHeatRole") ||
        !server.hasArg("dayUvbRole") || !server.hasArg("dayReservedRole") ||
        !server.hasArg("nightMinTemp") || !server.hasArg("nightMaxTemp") ||
        !server.hasArg("nightHeatRole") || !server.hasArg("nightNightHeatRole") ||
        !server.hasArg("nightUvbRole") || !server.hasArg("nightReservedRole")) {
      sendJson(400, "{\"error\":\"missing required fields\"}");
      return;
    }

    dayStartValue = server.arg("dayStart");
    nightStartValue = server.arg("nightStart");
    dayMin = server.arg("dayMinTemp").toFloat();
    dayMax = server.arg("dayMaxTemp").toFloat();
    dayHeatR = server.arg("dayHeatRole").toInt();
    dayNHtR = server.arg("dayNightHeatRole").toInt();
    dayUvbR = server.arg("dayUvbRole").toInt();
    dayResR = server.arg("dayReservedRole").toInt();
    nightMin = server.arg("nightMinTemp").toFloat();
    nightMax = server.arg("nightMaxTemp").toFloat();
    nightHeatR = server.arg("nightHeatRole").toInt();
    nightNHtR = server.arg("nightNightHeatRole").toInt();
    nightUvbR = server.arg("nightUvbRole").toInt();
    nightResR = server.arg("nightReservedRole").toInt();
  }

  int dayStartMinute = parseTimeToMinutes(dayStartValue);
  int nightStartMinute = parseTimeToMinutes(nightStartValue);

  if (dayStartMinute < 0 || nightStartMinute < 0 ||
      dayMin > dayMax || nightMin > nightMax ||
      !isValidRole(dayHeatR) || !isValidRole(dayNHtR) ||
      !isValidRole(dayUvbR) || !isValidRole(dayResR) ||
      !isValidRole(nightHeatR) || !isValidRole(nightNHtR) ||
      !isValidRole(nightUvbR) || !isValidRole(nightResR)) {
    sendJson(400, "{\"error\":\"invalid configuration\"}");
    return;
  }

  config.dayStartMinute = dayStartMinute;
  config.nightStartMinute = nightStartMinute;
  config.day.minTemp = dayMin;
  config.day.maxTemp = dayMax;
  config.day.heatRole = (uint8_t)dayHeatR;
  config.day.nightHeatRole = (uint8_t)dayNHtR;
  config.day.uvbRole = (uint8_t)dayUvbR;
  config.day.reservedRole = (uint8_t)dayResR;
  config.night.minTemp = nightMin;
  config.night.maxTemp = nightMax;
  config.night.heatRole = (uint8_t)nightHeatR;
  config.night.nightHeatRole = (uint8_t)nightNHtR;
  config.night.uvbRole = (uint8_t)nightUvbR;
  config.night.reservedRole = (uint8_t)nightResR;
  saveConfig();
  controlTemperature();

  sendJson(200, String("{\"ok\":true,\"rules\":") + buildRulesJson() + "}");
}

void handleResetConfig() {
  resetConfigToDefault();
  controlTemperature();
  sendJson(200, "{\"ok\":true,\"message\":\"config reset to default\"}");
}

void handlePower() {
  bool value = false;
  bool hasJsonBody = server.hasArg("plain") && server.arg("plain").length() > 0;
  if (hasJsonBody) {
    String body = server.arg("plain");
    if (!tryReadJsonBool(body, "on", value)) {
      sendJson(400, "{\"error\":\"invalid json body, expected {\\\"on\\\":true|false}\"}");
      return;
    }
  } else {
    if (!server.hasArg("on")) {
      sendJson(400, "{\"error\":\"missing required field 'on'\"}");
      return;
    }
    String arg = server.arg("on");
    if (arg == "true" || arg == "1") {
      value = true;
    } else if (arg == "false" || arg == "0") {
      value = false;
    } else {
      sendJson(400, "{\"error\":\"invalid value for 'on'\"}");
      return;
    }
  }

  powerEnabled = value;
  // 切换总开关时清除手动覆盖,从干净状态开始
  manualOverrideEndTime = 0;
  controlTemperature();

  String json = "{\"ok\":true,\"powerEnabled\":";
  json += (powerEnabled ? "true" : "false");
  json += "}";
  sendJson(200, json);
}

void handleRelays() {
  String relayName;
  bool onValue = false;

  bool hasJsonBody = server.hasArg("plain") && server.arg("plain").length() > 0;
  if (hasJsonBody) {
    String body = server.arg("plain");
    if (!tryReadJsonString(body, "relay", relayName) ||
        !tryReadJsonBool(body, "on", onValue)) {
      sendJson(400, "{\"error\":\"invalid json body, expected {\\\"relay\\\":\\\"dayHeat\\\"|\\\"nightHeat\\\"|\\\"uvb\\\"|\\\"reserved\\\",\\\"on\\\":true|false}\"}");
      return;
    }
  } else {
    if (!server.hasArg("relay") || !server.hasArg("on")) {
      sendJson(400, "{\"error\":\"missing required fields 'relay' and 'on'\"}");
      return;
    }
    relayName = server.arg("relay");
    String onArg = server.arg("on");
    if (onArg == "true" || onArg == "1") {
      onValue = true;
    } else if (onArg == "false" || onArg == "0") {
      onValue = false;
    } else {
      sendJson(400, "{\"error\":\"invalid value for 'on'\"}");
      return;
    }
  }

  // 总开关关闭时拒绝手动操作
  if (!powerEnabled) {
    sendJson(409, "{\"error\":\"power is off, turn on power first via POST /api/power\"}");
    return;
  }

  bool valid = true;
  if (relayName == "dayHeat") {
    manualDayHeat = onValue;
  } else if (relayName == "nightHeat") {
    manualNightHeat = onValue;
  } else if (relayName == "uvb") {
    manualUvb = onValue;
  } else if (relayName == "reserved") {
    manualReserved = onValue;
  } else {
    valid = false;
  }

  if (!valid) {
    sendJson(400, "{\"error\":\"invalid relay, must be dayHeat|nightHeat|uvb|reserved\"}");
    return;
  }

  // 进入手动覆盖期:60 秒内温控不介入;每次调用都会刷新时长
  manualOverrideEndTime = millis() + MANUAL_OVERRIDE_DURATION_MS;
  controlTemperature();

  String json = "{\"ok\":true,\"relay\":\"" + jsonEscape(relayName) + "\",\"on\":";
  json += (onValue ? "true" : "false");
  json += ",\"manualOverrideMs\":";
  json += String((unsigned long)MANUAL_OVERRIDE_DURATION_MS);
  json += "}";
  sendJson(200, json);
}

String buildPinsJson() {
  String json = "{";
  json += "\"i2cSda\":" + String(I2C_SDA_PIN) + ",";
  json += "\"i2cScl\":" + String(I2C_SCL_PIN) + ",";
  json += "\"relayDayHeat\":" + String(RELAY_DAY_HEAT_PIN) + ",";
  json += "\"relayNightHeat\":" + String(RELAY_NIGHT_HEAT_PIN) + ",";
  json += "\"relayDayUvb\":" + String(RELAY_DAY_UVB_PIN) + ",";
  json += "\"relay4\":" + String(RELAY_RESERVED_PIN);
  json += "}";
  return json;
}

void handleGetPins() {
  sendJson(200, buildPinsJson());
}

void handleUpdatePins() {
  int dayHeat = DEFAULT_RELAY_DAY_HEAT_PIN;
  int nightHeat = DEFAULT_RELAY_NIGHT_HEAT_PIN;
  int dayUvb = DEFAULT_RELAY_DAY_UVB_PIN;
  int reserved = DEFAULT_RELAY_RESERVED_PIN;

  bool hasJsonBody = server.hasArg("plain") && server.arg("plain").length() > 0;
  if (hasJsonBody) {
    String body = server.arg("plain");
    bool ok = tryReadJsonInt(body, "relayDayHeat", dayHeat) &&
              tryReadJsonInt(body, "relayNightHeat", nightHeat) &&
              tryReadJsonInt(body, "relayDayUvb", dayUvb) &&
              tryReadJsonInt(body, "relay4", reserved);
    if (!ok) {
      sendJson(400, "{\"error\":\"invalid json body\"}");
      return;
    }
  } else {
    if (!server.hasArg("relayDayHeat") || !server.hasArg("relayNightHeat") ||
        !server.hasArg("relayDayUvb") || !server.hasArg("relay4")) {
      sendJson(400, "{\"error\":\"missing required fields\"}");
      return;
    }
    dayHeat = server.arg("relayDayHeat").toInt();
    nightHeat = server.arg("relayNightHeat").toInt();
    dayUvb = server.arg("relayDayUvb").toInt();
    reserved = server.arg("relay4").toInt();
  }

  // 校验:每个引脚必须在白名单内
  if (!isValidRelayPin(dayHeat) || !isValidRelayPin(nightHeat) ||
      !isValidRelayPin(dayUvb) || !isValidRelayPin(reserved)) {
    sendJson(400, "{\"error\":\"invalid pin, allowed GPIO: 2,3,4,5,6,7,8,9,10\"}");
    return;
  }

  // 校验:四个继电器引脚互不相同
  if (dayHeat == nightHeat || dayHeat == dayUvb || dayHeat == reserved ||
      nightHeat == dayUvb || nightHeat == reserved || dayUvb == reserved) {
    sendJson(400, "{\"error\":\"pins must be unique\"}");
    return;
  }

  RELAY_DAY_HEAT_PIN = (uint8_t)dayHeat;
  RELAY_NIGHT_HEAT_PIN = (uint8_t)nightHeat;
  RELAY_DAY_UVB_PIN = (uint8_t)dayUvb;
  RELAY_RESERVED_PIN = (uint8_t)reserved;
  savePins();
  applyPinConfig();

  sendJson(200, String("{\"ok\":true,\"pins\":") + buildPinsJson() + "}");
}

// ====== WiFi 配网 ======

// 配网页(热点模式下强制门户弹出,也可在局域网内经 /wifi 访问)。
const char WIFI_PORTAL_HTML[] PROGMEM = R"rawliteral(<!doctype html>
<html lang="zh"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>SunBox WiFi</title>
<style>body{font-family:sans-serif;max-width:420px;margin:24px auto;padding:0 16px;color:#222}
input,select,button{width:100%;box-sizing:border-box;padding:10px;margin:6px 0 12px;font-size:16px}
button{background:#d97706;border:0;color:#fff;border-radius:6px}button.alt{background:#6b7280}
#st{padding:10px;background:#f3f4f6;border-radius:6px;white-space:pre-line;margin-bottom:12px}</style></head>
<body><h2>SunBox WiFi 配置</h2>
<div id="st">读取状态中...</div>
<label>附近网络</label><select id="list" onchange="if(this.value)$('ssid').value=this.value"><option value="">扫描中...</option></select>
<label>名称 (SSID)</label><input id="ssid" maxlength="32" autocomplete="off">
<label>密码(开放网络留空)</label><input id="pw" type="password" maxlength="63">
<button onclick="save()">保存并连接</button>
<button class="alt" onclick="scan()">重新扫描</button>
<script>
function $(i){return document.getElementById(i)}
function status(){fetch('/api/wifi').then(function(r){return r.json()}).then(function(d){
var t=d.connected?('已连接 '+d.ssid+'\nIP: '+d.ip+'\n请让手机回到该网络,访问 http://'+d.ip):(d.ssid?('正在连接 '+d.ssid+' ...'+(d.lastError?'\n上次失败: '+d.lastError:'')):'尚未配置 WiFi');
$('st').textContent=t}).catch(function(){})}
function scan(){fetch('/api/wifi/scan').then(function(r){return r.json()}).then(function(d){
if(d.scanning){setTimeout(scan,1500);return}
var s=$('list');s.innerHTML='<option value="">-- 选择网络 --</option>';
d.networks.forEach(function(n){var o=document.createElement('option');o.value=n.ssid;o.textContent=n.ssid+' ('+n.rssi+' dBm)'+(n.secure?'':' 开放');s.appendChild(o)})
}).catch(function(){setTimeout(scan,3000)})}
function save(){var b=JSON.stringify({ssid:$('ssid').value,password:$('pw').value});
fetch('/api/wifi',{method:'POST',headers:{'Content-Type':'application/json'},body:b}).then(function(r){return r.json()}).then(function(d){
$('st').textContent=d.ok?'已保存,正在连接...\n手机可能短暂断开热点,断开后请重新连接 SunBox 热点查看结果':('失败: '+d.error)}).catch(function(){})}
scan();status();setInterval(status,3000);
</script></body></html>)rawliteral";

String buildWifiJson() {
  bool connected = WiFi.status() == WL_CONNECTED;
  String json = "{";
  json += "\"configured\":" + String(wifiSsid.length() > 0 ? "true" : "false") + ",";
  json += "\"ssid\":\"" + jsonEscape(wifiSsid) + "\",";
  json += "\"connected\":" + String(connected ? "true" : "false") + ",";
  json += "\"ip\":\"" + (connected ? WiFi.localIP().toString() : String("")) + "\",";
  json += "\"rssi\":" + (connected ? String(WiFi.RSSI()) : String("null")) + ",";
  json += "\"lastError\":\"" + jsonEscape(wifiLastError) + "\",";
  json += "\"apActive\":" + String(apActive ? "true" : "false") + ",";
  json += "\"apSsid\":\"" + jsonEscape(apSsid) + "\",";
  json += "\"apIp\":\"" + (apActive ? WiFi.softAPIP().toString() : String("")) + "\"";
  json += "}";
  return json;
}

// 热点模式下,访问非本机地址的请求(手机系统的联网探测)一律重定向到配网页,触发强制门户。
bool captivePortalRedirect() {
  if (!apActive) {
    return false;
  }
  String host = server.hostHeader();
  String apIp = WiFi.softAPIP().toString();
  if (host.length() == 0 || host == apIp) {
    return false;
  }
  if (WiFi.status() == WL_CONNECTED && host == WiFi.localIP().toString()) {
    return false;
  }
  server.sendHeader("Location", "http://" + apIp + "/wifi", true);
  server.send(302, "text/plain", "");
  return true;
}

void handleWifiPortal() {
  server.send_P(200, "text/html; charset=utf-8", WIFI_PORTAL_HTML);
}

void handleGetWifi() {
  sendJson(200, buildWifiJson());
}

void handleUpdateWifi() {
  String ssid;
  String password;

  bool hasJsonBody = server.hasArg("plain") && server.arg("plain").length() > 0;
  if (hasJsonBody) {
    String body = server.arg("plain");
    if (!tryReadJsonString(body, "ssid", ssid)) {
      sendJson(400, "{\"error\":\"invalid json body, expected {\\\"ssid\\\":\\\"...\\\",\\\"password\\\":\\\"...\\\"}\"}");
      return;
    }
    tryReadJsonString(body, "password", password);  // 可选,开放网络留空
  } else {
    if (!server.hasArg("ssid")) {
      sendJson(400, "{\"error\":\"missing required field 'ssid'\"}");
      return;
    }
    ssid = server.arg("ssid");
    password = server.arg("password");
  }

  if (ssid.length() < 1 || ssid.length() > 32) {
    sendJson(400, "{\"error\":\"ssid must be 1..32 chars\"}");
    return;
  }
  if (password.length() > 0 && (password.length() < 8 || password.length() > 63)) {
    sendJson(400, "{\"error\":\"password must be empty or 8..63 chars\"}");
    return;
  }

  wifiSsid = ssid;
  wifiPassword = password;
  wifiLastError = "";
  saveWifiConfig();
  wifiReconnectRequested = true;  // 由 loop 断开当前连接并用新凭据重连

  sendJson(200, String("{\"ok\":true,\"wifi\":") + buildWifiJson() + "}");
}

// 异步扫描:首次/缓存过期时启动扫描并返回 scanning=true,调用方轮询直到拿到结果。
void handleWifiScan() {
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) {
    sendJson(200, "{\"scanning\":true,\"networks\":" + wifiScanJson + "}");
    return;
  }
  if (n >= 0) {
    String list = "[";
    int added = 0;
    for (int i = 0; i < n; i++) {
      String name = WiFi.SSID(i);
      if (name.length() == 0) continue;
      String entry = "\"ssid\":\"" + jsonEscape(name) + "\"";
      if (list.indexOf(entry) >= 0) continue;  // 同名多 AP 只列一次(扫描结果按信号强度降序)
      if (added++ > 0) list += ",";
      list += "{" + entry;
      list += ",\"rssi\":" + String(WiFi.RSSI(i));
      list += ",\"secure\":" + String(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "false" : "true");
      list += "}";
    }
    list += "]";
    WiFi.scanDelete();
    wifiScanJson = list;
    wifiScanDoneTime = millis();
  }
  bool stale = wifiScanDoneTime == 0 || millis() - wifiScanDoneTime > WIFI_SCAN_CACHE_MS;
  if (stale) {
    WiFi.scanNetworks(true);
    sendJson(200, "{\"scanning\":true,\"networks\":" + wifiScanJson + "}");
    return;
  }
  sendJson(200, "{\"scanning\":false,\"networks\":" + wifiScanJson + "}");
}

void handleNotFound() {
  // CORS 预检请求(OPTIONS):浏览器跨域 POST/GET 前会先发 OPTIONS 探测,这里统一放行
  if (server.method() == HTTP_OPTIONS) {
    applyCorsHeaders();
    server.send(204, "text/plain", "");
    return;
  }
  if (captivePortalRedirect()) {
    return;
  }
#if WEB_UI_ENABLED
  // 静态资源(/assets/* 等)统一由查表分发,无需为每个带 hash 的文件名单独注册路由。
  if (tryServeAsset(server.uri())) {
    return;
  }
#endif
  sendJson(404, "{\"error\":\"not found\"}");
}

void setupWebServer() {
  server.on("/", HTTP_GET, handleRoot);
  // 静态资源(/assets/*)由 handleNotFound 统一查表分发,无需在此单独注册。
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/rules", HTTP_GET, handleGetRules);
  server.on("/api/rules", HTTP_POST, handleUpdateRules);
  server.on("/api/config/reset", HTTP_POST, handleResetConfig);
  server.on("/api/power", HTTP_POST, handlePower);
  server.on("/api/relays", HTTP_POST, handleRelays);
  server.on("/api/pins", HTTP_GET, handleGetPins);
  server.on("/api/pins", HTTP_POST, handleUpdatePins);
  server.on("/update", HTTP_GET, handleUpdatePage);
  server.on("/api/firmware", HTTP_GET, handleGetFirmware);
  server.on("/api/firmware", HTTP_POST, handleFirmwareUploadDone, handleFirmwareUploadData);
  server.on("/api/webui", HTTP_GET, handleGetWebUi);
  server.on("/api/webui/begin", HTTP_POST, handleWebUiBegin);
  server.on("/api/webui/upload", HTTP_POST, handleWebUiUploadDone, handleWebUiUploadData);
  server.on("/api/webui/commit", HTTP_POST, handleWebUiCommit);
  server.on("/api/webui/reset", HTTP_POST, handleWebUiReset);
  server.on("/wifi", HTTP_GET, handleWifiPortal);
  server.on("/api/wifi", HTTP_GET, handleGetWifi);
  server.on("/api/wifi", HTTP_POST, handleUpdateWifi);
  server.on("/api/wifi/scan", HTTP_GET, handleWifiScan);
  server.on("/api/history", HTTP_GET, handleGetHistory);
  server.on("/api/history/clear", HTTP_POST, handleClearHistory);
  server.onNotFound(handleNotFound);
  server.begin();
  webServerStarted = true;

  Serial.println("HTTP API server started.");
  Serial.println("POST /api/config supports JSON body.");
}

void startTimeService() {
  configTime(GMT_OFFSET_SECONDS, DAYLIGHT_OFFSET_SECONDS, NTP_SERVER_1, NTP_SERVER_2);
  timeServiceStarted = true;
  Serial.println("NTP time service started.");
}

void ensureWebServer() {
  if (!webServerStarted) {
    setupWebServer();
  }
}

void onWiFiConnected() {
  Serial.println("WiFi connected.");
  Serial.print("IP address: ");
  Serial.println(WiFi.localIP());
  wifiLastError = "";

  if (!timeServiceStarted) {
    startTimeService();
  }

  ensureWebServer();
}

// 开启配网热点(AP+STA,STA 仍在后台重试)并启动 DNS 强制门户。
void startConfigAP() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apSsid.c_str(), AP_PASSWORD);
  dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
  apActive = true;
  apStopAt = 0;
  ensureWebServer();
  Serial.print("Config AP started: ");
  Serial.print(apSsid);
  Serial.print(" / ");
  Serial.print(AP_PASSWORD);
  Serial.print(", portal http://");
  Serial.print(WiFi.softAPIP());
  Serial.println("/wifi");
}

void stopConfigAP() {
  dnsServer.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  apActive = false;
  apStopAt = 0;
  Serial.println("Config AP stopped.");
}

void startWiFiConnection() {
  WiFi.mode(apActive ? WIFI_AP_STA : WIFI_STA);
  WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
  wifiConnectStartTime = millis();
  wifiConnectionInProgress = true;

  Serial.println("Starting WiFi connection to " + wifiSsid + "...");
}

const char* describeWifiFailure(wl_status_t status) {
  if (status == WL_NO_SSID_AVAIL) return "ssid not found";
  if (status == WL_CONNECT_FAILED) return "connect failed (wrong password?)";
  return "connect timeout";
}

void handleWiFiConnection() {
  unsigned long now = millis();

  // 新凭据:断开当前连接,立即用新凭据重连
  if (wifiReconnectRequested) {
    wifiReconnectRequested = false;
    WiFi.disconnect(false, false);
    wifiWasConnected = false;
    wifiDownSince = now;
    wifiConnectionInProgress = false;
    if (wifiSsid.length() > 0) {
      startWiFiConnection();
    }
    return;
  }

  wl_status_t status = WiFi.status();

  if (status == WL_CONNECTED) {
    wifiConnectionInProgress = false;
    if (!wifiWasConnected) {
      wifiWasConnected = true;
      onWiFiConnected();
    }
    // STA 已连上:热点再保留一段时间,让配网页能看到新 IP,然后关闭
    if (apActive) {
      if (apStopAt == 0) {
        apStopAt = now + WIFI_AP_LINGER_MS;
      } else if ((long)(now - apStopAt) >= 0) {
        stopConfigAP();
      }
    }
    return;
  }

  if (wifiWasConnected) {
    wifiWasConnected = false;
    wifiDownSince = now;
    Serial.println("WiFi disconnected.");
  }
  apStopAt = 0;

  // 未配置凭据,或连续断开超过阈值 → 开启配网热点
  if (!apActive && (wifiSsid.length() == 0 || now - wifiDownSince >= WIFI_AP_FALLBACK_MS)) {
    startConfigAP();
  }
  if (wifiSsid.length() == 0) {
    return;
  }

  if (wifiConnectionInProgress) {
    if (now - wifiConnectStartTime >= WIFI_CONNECT_TIMEOUT_MS) {
      wifiConnectionInProgress = false;
      lastWiFiRetryTime = now;
      wifiLastError = describeWifiFailure(status);
      WiFi.disconnect(false, false);
      Serial.println("WiFi connect timeout, will retry...");
    }
    return;
  }

  // 热点模式下 STA 重试会让热点短暂掉线:有手机连着时暂停重试(最多 5 分钟,
  // 防止手机一直挂在热点上导致永远不重连),且放慢重试频率
  if (apActive && WiFi.softAPgetStationNum() > 0 && now - lastWiFiRetryTime < WIFI_AP_CLIENT_PAUSE_MAX_MS) {
    return;
  }
  unsigned long retryInterval = apActive ? WIFI_AP_RETRY_INTERVAL_MS : WIFI_RETRY_INTERVAL_MS;
  if (now - lastWiFiRetryTime >= retryInterval) {
    startWiFiConnection();
  }
}

void handleWebServer() {
  if (apActive) {
    dnsServer.processNextRequest();
  }
  if (webServerStarted) {
    server.handleClient();
  }
}

// ====== OTA 健康确认 / 回滚 ======

// 覆盖 Arduino 核心的弱符号:OTA 后首次启动不自动确认,由 handleOtaVerify 判定健康后再确认。
// C 链接由文件顶部的声明提供(这里不能写 extern "C",会扰乱 Arduino 的原型自动生成)。
bool verifyRollbackLater() {
  return true;
}

void checkOtaPendingVerify() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
    otaPendingVerify = true;
    Serial.println("New firmware pending verification (needs WiFi within 5 min).");
  }
}

// 新固件连上 WiFi 即视为健康并确认;超时未连上 → 标记无效并回滚到旧固件重启。
void handleOtaVerify() {
  if (!otaPendingVerify) {
    return;
  }
  if (WiFi.status() == WL_CONNECTED) {
    esp_ota_mark_app_valid_cancel_rollback();
    otaPendingVerify = false;
    fwLastResult = "firmware " + String(FIRMWARE_VERSION) + " verified";
    Serial.println("Firmware verified, rollback cancelled.");
    return;
  }
  if (millis() > OTA_VERIFY_TIMEOUT_MS) {
    Serial.println("Firmware verification timed out, rolling back...");
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
}

void initAHT20() {
  aht20Ready = aht.begin();
  if (aht20Ready) {
    Serial.println("AHT20 sensor initialized.");
    return;
  }

  Serial.println("AHT20 initialization failed.");
}

void logStatusIfNeeded() {
  unsigned long now = millis();
  if (now - lastStatusLogTime < STATUS_LOG_INTERVAL_MS) {
    return;
  }

  lastStatusLogTime = now;
  Serial.print("Mode: ");
  Serial.print(currentIsDayMode ? "DAY" : "NIGHT");
  Serial.print(", Temp: ");
  Serial.print(isnan(currentTemperatureC) ? -999.0f : currentTemperatureC);
  Serial.print(" C, Humidity: ");
  Serial.print(isnan(currentHumidity) ? -999.0f : currentHumidity);
  Serial.print(" %, DayHeat: ");
  Serial.print(dayHeatingOn ? "ON" : "OFF");
  Serial.print(", NightHeat: ");
  Serial.print(nightHeatingOn ? "ON" : "OFF");
  Serial.print(", UVB: ");
  Serial.println(uvbOn ? "ON" : "OFF");
}

void setup() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  // ESP32-C3 原生 USB：等待 USB CDC 端口被主机打开，以免丢失开机日志。
  // 最多等 3 秒：无电脑(USB 充电头供电、OTA 后自动重启)时不能卡在这里。
  unsigned long serialWaitStart = millis();
  while (!Serial && millis() - serialWaitStart < 3000) {
    delay(10);
  }
#endif
  delay(1000);

  Serial.print("SunBox firmware ");
  Serial.println(FIRMWARE_VERSION);

  loadConfig();
  loadPins();
  loadWifiConfig();
  checkOtaPendingVerify();
  setupRelayPins();
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  initAHT20();
  controlTemperature();
  initFileSystem();
  initHistory();

  uint64_t mac = ESP.getEfuseMac();
  char suffix[5];
  snprintf(suffix, sizeof(suffix), "%02X%02X", (uint8_t)(mac >> 32), (uint8_t)(mac >> 40));
  apSsid = String(AP_SSID_PREFIX) + suffix;

  WiFi.persistent(false);  // 凭据由本程序存 Preferences,不让 WiFi 驱动再存一份
  if (wifiSsid.length() > 0) {
    startWiFiConnection();
  }
}

void loop() {
  handleWiFiConnection();
  handleWebServer();
  handleOtaVerify();
  readTemperatureIfNeeded();
  logStatusIfNeeded();
  recordHistoryIfNeeded();
  handleScheduledReboot();

  delay(10);
}
