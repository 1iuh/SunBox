#include <WiFi.h>
#include <WiFiClient.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Preferences.h>
#include <Wire.h>
#include <Adafruit_AHTX0.h>
#include <time.h>
#include <mbedtls/sha256.h>

// 预压缩的 Web 前端资源(gzip)。由 tools/gen_web_assets.ps1 从 web/*.gz 生成。
// 头文件不存在时 WEB_UI_ENABLED=0,/ 仍返回 JSON 说明,保持向后兼容。
#if __has_include("web_assets.gz.h")
  #include "web_assets.gz.h"
  #define WEB_UI_ENABLED 1
#else
  #define WEB_UI_ENABLED 0
#endif

// ====== Web UI 远程热更新(HTTP + 内存,无文件系统) ======
// 识别到远端有新版本后,按 manifest 从指定 URL 拉取 gzip 资源到 RAM,
// 替换内置 UI 提供服务。资源仅驻内存,重启后丢失,故每次开机/轮询重新检查。
const int    WEB_MAX_ASSETS        = 12;      // 单次最多拉取的资源条目
const size_t WEB_MAX_ASSET_BYTES   = 100000;  // 单个文件上限(字节)
const size_t WEB_MAX_MANIFEST_BYTES = 8000;   // manifest 体积上限
const int    WEB_MANIFEST_URL_MAX  = 200;     // manifestUrl 最大长度
const unsigned long WEB_UPDATE_TIMEOUT_MS = 60000;  // 一次更新流程总超时

// 已下载并驻留 RAM 的远端资源
typedef struct RemoteAsset {
  String   path;     // 请求路径,如 "/" 或 "/assets/index-x.css"
  uint8_t* data;     // heap 缓冲(gzip 字节,可直接发出)
  size_t   len;
  String   mime;     // 推断出的 MIME
  bool     gzip;     // 是否带 Content-Encoding: gzip
} RemoteAsset;

// manifest 中单个条目的描述(下载前)。buf 在下载校验通过后暂存缓冲,APPLY 时移交所有权。
typedef struct RemoteAssetSpec {
  String   path;
  String   url;
  size_t   size;
  String   sha256;   // 可选;为空则不校验
  bool     gzip;
  uint8_t* buf;      // 下载后暂存,APPLY 时移交所有权
} RemoteAssetSpec;

// 更新流程状态机
enum WebUpdateState {
  WU_IDLE = 0,
  WU_FETCH_MANIFEST,
  WU_DOWNLOAD,
  WU_APPLY,
  WU_DONE,
  WU_ERROR
};

const char* WIFI_SSID = "SuperWifiNo.2";
const char* WIFI_PASSWORD = "wifimimashi8ge1";

const unsigned long WIFI_CONNECT_TIMEOUT_MS = 15000;
const unsigned long WIFI_RETRY_INTERVAL_MS = 3000;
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

// ====== Web UI 远程热更新:运行期状态 ======
String         webManifestUrl      = "";    // Preferences 键 "mfUrl";空 = 禁用
int            webCheckIntervalMin = 60;    // 0 = 不定时轮询(开机检查仍执行)
String         webInstalledVersion = "";   // 已应用版本号(Preferences 键 "wuiVer")
RemoteAsset    remoteAssets[WEB_MAX_ASSETS];
int            remoteAssetCount   = 0;
bool           webBootChecked     = false;
unsigned long  lastWebCheckTime   = 0;
WebUpdateState webState           = WU_IDLE;
int            webDlIndex         = 0;
unsigned long  webStartedAt       = 0;
String         webManifestBody;
String         webRemoteVersion;
RemoteAssetSpec webSpecs[WEB_MAX_ASSETS];
int            webSpecCount       = 0;
String         webLastError       = "";
unsigned long  webLastResultTime  = 0;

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

  int endQuote = body.indexOf('"', startQuote + 1);
  if (endQuote < 0) {
    return false;
  }

  value = body.substring(startQuote + 1, endQuote);
  return true;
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

// Web UI 热更新配置(manifestUrl / 轮询间隔 / 已装版本)持久化到命名空间 "sunbox"。
void loadWebUiConfig() {
  preferences.begin("sunbox", true);
  webManifestUrl      = preferences.getString("mfUrl", "");
  webCheckIntervalMin = preferences.getInt("wuiInt", 60);
  webInstalledVersion = preferences.getString("wuiVer", "");
  preferences.end();
  if (webCheckIntervalMin < 0)     webCheckIntervalMin = 0;
  if (webCheckIntervalMin > 10080) webCheckIntervalMin = 10080;
}

void saveWebUiConfig() {
  preferences.begin("sunbox", false);
  preferences.putString("mfUrl", webManifestUrl);
  preferences.putInt("wuiInt", webCheckIntervalMin);
  preferences.putString("wuiVer", webInstalledVersion);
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
// Web UI 远程热更新(HTTP + 内存,无文件系统)
// --------------------------------------------------------------------
// 工作流(非阻塞状态机,每次 loop 至多执行一个网络事务,避免长时间阻塞):
//   FETCH_MANIFEST -> DOWNLOAD(逐个资源下载+校验) -> APPLY(原子替换) -> DONE
// 版本相同则跳过;任一步失败 -> ERROR。资源仅驻 RAM,重启后重新检查。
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
  if (ext == ".svg")  return "image/svg+xml";
  if (ext == ".png")  return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".ico")  return "image/x-icon";
  if (ext == ".woff2") return "font/woff2";
  if (ext == ".woff") return "font/woff";
  return "application/octet-stream";
}

void freeRemoteAssets() {
  for (int i = 0; i < remoteAssetCount; i++) {
    if (remoteAssets[i].data) {
      free(remoteAssets[i].data);
      remoteAssets[i].data = nullptr;
    }
    remoteAssets[i].path = "";
    remoteAssets[i].mime = "";
    remoteAssets[i].len = 0;
    remoteAssets[i].gzip = false;
  }
  remoteAssetCount = 0;
}

// 校验 data 的 sha256(十六进制,大小写不敏感)。expectedHex 为空则跳过。
bool verifySha256Hex(const uint8_t* data, size_t len, const String& expectedHex) {
  if (expectedHex.length() == 0) {
    return true;
  }
  unsigned char hash[32];
  if (mbedtls_sha256(data, len, hash, 0) != 0) {
    return false;
  }
  String actual;
  actual.reserve(64);
  char hex[3];
  for (int i = 0; i < 32; i++) {
    snprintf(hex, sizeof(hex), "%02x", hash[i]);
    actual += hex;
  }
  return actual.equalsIgnoreCase(expectedHex);
}

// 下载 url 到新分配的 heap 缓冲。成功时 *outBuf 由调用方负责 free()。
// 优先用 Content-Length;缺失时按 sizeHint 上限读取直到连接结束。
bool downloadToBuffer(const String& url, size_t sizeHint, uint8_t*& outBuf, size_t& outLen) {
  outBuf = nullptr;
  outLen = 0;
  WiFiClient client;
  HTTPClient http;
  if (!http.begin(client, url)) {
    return false;
  }
  http.setConnectTimeout(3000);
  http.setTimeout(5000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    return false;
  }
  int reported = http.getSize();
  size_t want = (reported > 0) ? (size_t)reported : sizeHint;
  if (want == 0 || want > WEB_MAX_ASSET_BYTES) {
    http.end();
    return false;
  }
  uint8_t* buf = (uint8_t*)malloc(want);
  if (!buf) {
    http.end();
    return false;
  }
  WiFiClient* stream = http.getStreamPtr();
  size_t got = 0;
  unsigned long deadline = millis() + 6000;
  while (got < want && millis() < deadline) {
    int avail = stream->available();
    if (avail > 0) {
      size_t remain = want - got;
      int n = (avail < (int)remain) ? avail : (int)remain;
      int rd = stream->readBytes(buf + got, (size_t)n);
      if (rd <= 0) {
        break;
      }
      got += (size_t)rd;
    } else if (!stream->connected()) {
      break;
    } else {
      delay(2);
    }
  }
  http.end();
  bool ok = (reported > 0) ? (got == (size_t)reported) : (got > 0);
  if (!ok) {
    free(buf);
    return false;
  }
  outBuf = buf;
  outLen = got;
  return true;
}

// 解析 manifest 的 assets 数组到 specs[]。返回条目数;version 缺失或无资产返回 -1。
int parseManifest(const String& body, RemoteAssetSpec* specs, int maxN, String& outVersion) {
  if (!tryReadJsonString(body, "version", outVersion)) {
    return -1;
  }
  int aIdx = body.indexOf("\"assets\"");
  if (aIdx < 0) {
    return -1;
  }
  int n = 0;
  int search = aIdx;
  while (n < maxN) {
    int ob = body.indexOf('{', search);
    if (ob < 0) break;
    int cb = body.indexOf('}', ob);
    if (cb < 0) break;
    int arrClose = body.indexOf(']', search);
    if (arrClose >= 0 && ob > arrClose) break;
    String obj = body.substring(ob, cb + 1);
    search = cb + 1;
    RemoteAssetSpec s;
    if (!tryReadJsonString(obj, "path", s.path)) continue;
    if (!tryReadJsonString(obj, "url", s.url)) continue;
    int sz = 0;
    if (!tryReadJsonInt(obj, "size", sz) || sz <= 0 || sz > (int)WEB_MAX_ASSET_BYTES) continue;
    s.size = (size_t)sz;
    String enc;
    if (tryReadJsonString(obj, "encoding", enc)) {
      s.gzip = (enc == "gzip");
    } else {
      s.gzip = true;
    }
    tryReadJsonString(obj, "sha256", s.sha256);  // 可选
    specs[n++] = s;
  }
  return n;
}

// 触发一次更新流程(若已在进行中则忽略)。返回是否已启动。
bool requestWebUpdate() {
  if (webState != WU_IDLE && webState != WU_DONE && webState != WU_ERROR) {
    return false;
  }
  if (webManifestUrl.length() == 0) {
    webLastError = "manifestUrl not set";
    webLastResultTime = millis();
    webState = WU_ERROR;
    return false;
  }
  if (WiFi.status() != WL_CONNECTED) {
    webLastError = "wifi not connected";
    webLastResultTime = millis();
    webState = WU_ERROR;
    return false;
  }
  webState = WU_FETCH_MANIFEST;
  webDlIndex = 0;
  webStartedAt = millis();
  webLastError = "";
  webSpecCount = 0;
  webRemoteVersion = "";
  return true;
}

void webUpdateFail(const String& reason) {
  // 释放本流程中已下载但未应用的缓冲
  for (int i = 0; i < webSpecCount; i++) {
    if (webSpecs[i].buf) {
      free(webSpecs[i].buf);
      webSpecs[i].buf = nullptr;
    }
    webSpecs[i].path = "";
    webSpecs[i].url = "";
    webSpecs[i].sha256 = "";
  }
  webSpecCount = 0;
  webState = WU_ERROR;
  webLastError = reason;
  webLastResultTime = millis();
}

// 非阻塞推进:每次调用至多执行一个网络事务。
void tickWebUpdate() {
  if (webState == WU_IDLE || webState == WU_DONE || webState == WU_ERROR) {
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    webUpdateFail("wifi lost during update");
    return;
  }
  if (millis() - webStartedAt > WEB_UPDATE_TIMEOUT_MS) {
    webUpdateFail("update timeout");
    return;
  }

  if (webState == WU_FETCH_MANIFEST) {
    uint8_t* buf = nullptr;
    size_t len = 0;
    if (!downloadToBuffer(webManifestUrl, WEB_MAX_MANIFEST_BYTES, buf, len)) {
      webUpdateFail("manifest download failed");
      return;
    }
    webManifestBody = String((const char*)buf, (unsigned int)len);
    free(buf);
    String version;
    int n = parseManifest(webManifestBody, webSpecs, WEB_MAX_ASSETS, version);
    if (n <= 0) {
      webUpdateFail("manifest parse failed");
      return;
    }
    webRemoteVersion = version;
    webSpecCount = n;
    webDlIndex = 0;
    // 版本相同 → 无需更新
    if (version.length() > 0 && version == webInstalledVersion) {
      webState = WU_DONE;
      webLastError = "up-to-date";
      webLastResultTime = millis();
      webSpecCount = 0;
      return;
    }
    webState = WU_DOWNLOAD;
    return;
  }

  if (webState == WU_DOWNLOAD) {
    if (webDlIndex >= webSpecCount) {
      webState = WU_APPLY;
      return;
    }
    RemoteAssetSpec& s = webSpecs[webDlIndex];
    uint8_t* buf = nullptr;
    size_t len = 0;
    if (!downloadToBuffer(s.url, s.size, buf, len)) {
      webUpdateFail("asset download failed: " + s.path);
      return;
    }
    if (len != s.size) {
      free(buf);
      webUpdateFail("asset size mismatch: " + s.path);
      return;
    }
    if (!verifySha256Hex(buf, len, s.sha256)) {
      free(buf);
      webUpdateFail("sha256 mismatch: " + s.path);
      return;
    }
    s.buf = buf;  // 校验通过,移交所有权,待 APPLY 时挂入 remoteAssets
    webDlIndex++;
    return;
  }

  if (webState == WU_APPLY) {
    // 全部下载+校验成功 → 原子替换 remoteAssets(失败时旧资源仍在,不致半空)
    freeRemoteAssets();
    for (int i = 0; i < webSpecCount; i++) {
      remoteAssets[i].path = webSpecs[i].path;
      remoteAssets[i].data = webSpecs[i].buf;
      remoteAssets[i].len  = webSpecs[i].size;
      remoteAssets[i].mime = inferAssetMime(webSpecs[i].path);
      remoteAssets[i].gzip = webSpecs[i].gzip;
      webSpecs[i].buf = nullptr;  // 所有权已转移到 remoteAssets
    }
    remoteAssetCount = webSpecCount;
    webInstalledVersion = webRemoteVersion;
    saveWebUiConfig();
    webState = WU_DONE;
    webLastError = "ok";
    webLastResultTime = millis();
    for (int i = 0; i < webSpecCount; i++) {
      webSpecs[i].path = "";
      webSpecs[i].url = "";
      webSpecs[i].sha256 = "";
    }
    webSpecCount = 0;
    return;
  }
}

// 开机检查 + 定时轮询调度(仅在 WiFi 已连且当前空闲时触发)。
void handleWebUpdateSchedule() {
  if (webManifestUrl.length() == 0) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (!(webState == WU_IDLE || webState == WU_DONE || webState == WU_ERROR)) return;

  unsigned long now = millis();
  if (!webBootChecked) {
    webBootChecked = true;
    lastWebCheckTime = now;
    requestWebUpdate();
    return;
  }
  if (webCheckIntervalMin > 0) {
    unsigned long intervalMs = (unsigned long)webCheckIntervalMin * 60000UL;
    if (now - lastWebCheckTime >= intervalMs) {
      lastWebCheckTime = now;
      requestWebUpdate();
    }
  }
}

String buildWebUiJson() {
  String json = "{";
  json += "\"enabled\":" + String(webManifestUrl.length() > 0 ? "true" : "false") + ",";
  json += "\"manifestUrl\":\"" + jsonEscape(webManifestUrl) + "\",";
  json += "\"installedVersion\":\"" + jsonEscape(webInstalledVersion) + "\",";
  json += "\"remoteVersion\":\"" + jsonEscape(webRemoteVersion) + "\",";
  json += "\"autoCheckIntervalMin\":" + String(webCheckIntervalMin) + ",";
  json += "\"busy\":" + String((webState != WU_IDLE && webState != WU_DONE && webState != WU_ERROR) ? "true" : "false") + ",";
  const char* stateStr = "idle";
  switch (webState) {
    case WU_FETCH_MANIFEST: stateStr = "fetching-manifest"; break;
    case WU_DOWNLOAD:       stateStr = "downloading"; break;
    case WU_APPLY:          stateStr = "applying"; break;
    case WU_DONE:           stateStr = "done"; break;
    case WU_ERROR:          stateStr = "error"; break;
    default: break;
  }
  json += "\"state\":\"";
  json += stateStr;
  json += "\",";
  json += "\"lastResult\":\"" + jsonEscape(webLastError) + "\",";
  json += "\"assetCount\":" + String(remoteAssetCount) + ",";
  json += "\"bootChecked\":" + String(webBootChecked ? "true" : "false");
  json += "}";
  return json;
}

void handleGetWebUi() {
  sendJson(200, buildWebUiJson());
}

void handleUpdateWebUiConfig() {
  String url;
  int interval = webCheckIntervalMin;
  bool hasUrl = false;
  bool hasInt = false;

  bool hasJsonBody = server.hasArg("plain") && server.arg("plain").length() > 0;
  if (hasJsonBody) {
    String body = server.arg("plain");
    String tmpUrl;
    if (tryReadJsonString(body, "manifestUrl", tmpUrl)) {
      url = tmpUrl;
      hasUrl = true;
    }
    int v = interval;
    if (tryReadJsonInt(body, "intervalMin", v)) {
      interval = v;
      hasInt = true;
    }
  } else {
    if (server.hasArg("manifestUrl")) {
      url = server.arg("manifestUrl");
      hasUrl = true;
    }
    if (server.hasArg("intervalMin")) {
      interval = server.arg("intervalMin").toInt();
      hasInt = true;
    }
  }

  if (!hasUrl && !hasInt) {
    sendJson(400, "{\"error\":\"provide manifestUrl and/or intervalMin\"}");
    return;
  }

  if (hasUrl) {
    if (url.length() > WEB_MANIFEST_URL_MAX) {
      sendJson(400, "{\"error\":\"manifestUrl too long\"}");
      return;
    }
    // 仅允许 http://;空串 = 禁用远程更新(回退到内置 UI)
    if (url.length() > 0 && !url.startsWith("http://")) {
      sendJson(400, "{\"error\":\"manifestUrl must start with http:// (HTTPS not supported)\"}");
      return;
    }
    webManifestUrl = url;
    webInstalledVersion = "";  // 改了 URL,强制下次重新拉取
  }

  if (hasInt) {
    if (interval < 0 || interval > 10080) {
      sendJson(400, "{\"error\":\"intervalMin must be 0..10080\"}");
      return;
    }
    webCheckIntervalMin = interval;
  }

  saveWebUiConfig();
  sendJson(200, String("{\"ok\":true,\"webui\":") + buildWebUiJson() + "}");
}

void handleWebUiCheck() {
  bool started = requestWebUpdate();
  String json = "{\"ok\":" + String(started ? "true" : "false");
  json += ",\"webui\":" + buildWebUiJson() + "}";
  sendJson(started ? 202 : 409, json);
}

// 发送一条远端(RAM)资源:可 gzip 也可明文。
void serveRemoteAsset(const RemoteAsset& a) {
  applyCorsHeaders();
  if (a.gzip) {
    server.sendHeader("Content-Encoding", "gzip");
  }
  server.sendHeader("Cache-Control", "max-age=86400");
  server.send_P(200, a.mime.c_str(), (const char*)a.data, a.len);
}

#if WEB_UI_ENABLED
// 发送一条预压缩资源(存于 PROGMEM),带 gzip 头与一天缓存。
void serveAsset(const WebAsset& a) {
  applyCorsHeaders();
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "max-age=86400");
  server.send_P(200, a.mime, (const char*)a.data, a.len);
}
#endif

// 按请求路径查表:远端资源优先,其次内置 PROGMEM 资源。命中即发送并返回 true。
bool tryServeAsset(const String& uri) {
  for (int i = 0; i < remoteAssetCount; i++) {
    if (uri == remoteAssets[i].path) {
      serveRemoteAsset(remoteAssets[i]);
      return true;
    }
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
  // 远端热更新资源优先,其次内置 PROGMEM 资源
  if (tryServeAsset("/")) {
    return;
  }
#if WEB_UI_ENABLED
  sendJson(404, "{\"error\":\"index.html not bundled\"}");
#else
  sendJson(200, "{\"name\":\"SunBox\",\"message\":\"Use /api/status, /api/rules, /api/config/reset, /api/power, /api/relays, /api/pins\",\"configPostFormat\":\"JSON or form fields\"}");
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

void handleNotFound() {
  // CORS 预检请求(OPTIONS):浏览器跨域 POST/GET 前会先发 OPTIONS 探测,这里统一放行
  if (server.method() == HTTP_OPTIONS) {
    applyCorsHeaders();
    server.send(204, "text/plain", "");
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
  server.on("/api/webui", HTTP_GET, handleGetWebUi);
  server.on("/api/webui/config", HTTP_POST, handleUpdateWebUiConfig);
  server.on("/api/webui/check", HTTP_POST, handleWebUiCheck);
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

void onWiFiConnected() {
  Serial.println("WiFi connected.");
  Serial.print("IP address: ");
  Serial.println(WiFi.localIP());

  if (!timeServiceStarted) {
    startTimeService();
  }

  if (!webServerStarted) {
    setupWebServer();
  }
}

void startWiFiConnection() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  wifiConnectStartTime = millis();
  wifiConnectionInProgress = true;

  Serial.println("Starting WiFi connection...");
}

void handleWiFiConnection() {
  wl_status_t status = WiFi.status();

  if (status == WL_CONNECTED) {
    if (wifiConnectionInProgress) {
      wifiConnectionInProgress = false;
      onWiFiConnected();
    }
    return;
  }

  unsigned long now = millis();

  if (wifiConnectionInProgress) {
    if (now - wifiConnectStartTime >= WIFI_CONNECT_TIMEOUT_MS) {
      wifiConnectionInProgress = false;
      lastWiFiRetryTime = now;
      WiFi.disconnect(true, true);
      Serial.println("WiFi connect timeout, will retry...");
    }
    return;
  }

  if (now - lastWiFiRetryTime >= WIFI_RETRY_INTERVAL_MS) {
    startWiFiConnection();
  }
}

void handleWebServer() {
  if (webServerStarted && WiFi.status() == WL_CONNECTED) {
    server.handleClient();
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
  // ESP32-C3 原生 USB：等待 USB CDC 端口被主机打开后再继续，否则开机初期的日志会丢失
  while (!Serial) {
    delay(10);
  }
#endif
  delay(1000);

  loadConfig();
  loadPins();
  loadWebUiConfig();
  setupRelayPins();
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  initAHT20();
  controlTemperature();
  startWiFiConnection();
}

void loop() {
  handleWiFiConnection();
  handleWebServer();
  readTemperatureIfNeeded();
  logStatusIfNeeded();
  handleWebUpdateSchedule();
  tickWebUpdate();

  delay(10);
}
