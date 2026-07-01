#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <Wire.h>
#include <Adafruit_AHTX0.h>
#include <time.h>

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

const bool RELAY_ACTIVE_LOW = true;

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

void handleRoot() {
  sendJson(200, "{\"name\":\"SunBox\",\"message\":\"Use /api/status, /api/rules, /api/config/reset, /api/power, /api/relays, /api/pins\",\"configPostFormat\":\"JSON or form fields\"}");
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
  sendJson(404, "{\"error\":\"not found\"}");
}

void setupWebServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/rules", HTTP_GET, handleGetRules);
  server.on("/api/rules", HTTP_POST, handleUpdateRules);
  server.on("/api/config/reset", HTTP_POST, handleResetConfig);
  server.on("/api/power", HTTP_POST, handlePower);
  server.on("/api/relays", HTTP_POST, handleRelays);
  server.on("/api/pins", HTTP_GET, handleGetPins);
  server.on("/api/pins", HTTP_POST, handleUpdatePins);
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

  delay(10);
}
