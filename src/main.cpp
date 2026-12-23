// ============================================================
//  Умный домик для Лимона (эублефар) — климат-контроль вольера
//  Плата:  Wemos D1 Mini (ESP8266 / NodeMCU)
//
//  Функции:
//   * чтение температуры и влажности с датчика AHT10 (I2C)
//   * управление увлажнителем через транзистор (люч)
//     с гистерезисом: ВКЛ при влажности ниже "humOn",
//     ВЫКЛ при влажности выше "humOff"
//   * Wi-Fi точка доступа + web-интерфейс (мобильная версия)
//
//  Подключение (Wemos D1 Mini):
//   AHT10   VCC -> 3V3
//           GND -> G
//           SDA -> D2 (GPIO4)
//           SCL -> D1 (GPIO5)
//
//   Увлажнитель — SI2302 (маркировка A2SHB), N-MOSFET SOT-23, 20V/~2.5A:
//           SOT-23: 1-Gate, 2-Source, 3-Drain
//           Gate  -> D5 (GPIO14) через резистор ~1 кОм
//                    (+ подтягивающий 10 кОм gate->GND)
//           Source-> GND (общий с платой)
//           Drain -> минус увлажнителя, плюс -> +5V
//           Обратный диод не нужен — помпы в схеме нет.
// ============================================================

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <LittleFS.h>
#include <Wire.h>
#include <Adafruit_AHTX0.h>
#include <Adafruit_NeoPixel.h>

// ---------------------- Пины ----------------------
#define RELAY_PIN    D5     // затвор транзистора (GPIO14)
#define RELAY_ACTIVE HIGH   //LOW — если ключевой каскад инверсный

// ------------------ Ленты WS2812B ------------------
#define LED_PIN    D6       // данные первого диода (GPIO12)
#define LED_COUNT  2        // два диода последовательно, управляются синхронно

// ------------------- Точка доступа -------------------
// Значения по умолчанию; сохранённые — в config.json,
// меняются в настройках web-интерфейса (шестерёнка)
String apSsid = "Lemon home AP";
String apPass = "lemon1234";   // минимум 8 символов; пусто — открытая сеть
// Веб-интерфейс после подключения: http://192.168.4.1

// Режим Wi-Fi: "ap" — точка доступа; "sta" — подключение к внешней сети
String wifiMode = "ap";
String staSsid = "";
String staPass = "";

const uint32_t SENSOR_INTERVAL_MS = 2000;  // период опроса датчика

// ---------------------- Состояние ----------------------
enum ControlMode { MODE_AUTO, MODE_ON, MODE_OFF };

static const char *modeStr(ControlMode m) {
    return m == MODE_AUTO ? "auto" : (m == MODE_ON ? "on" : "off");
}
static ControlMode modeFromStr(const String &s) {
    return s == "on" ? MODE_ON : (s == "off" ? MODE_OFF : MODE_AUTO);
}

Adafruit_AHTX0  aht;
Adafruit_NeoPixel leds(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);
ESP8266WebServer server(80);

float      humOn    = 55.0f;   // включить увлажнитель, если влажность НИЖЕ
float      humOff   = 65.0f;   // выключить увлажнитель, если влажность ВЫШЕ
ControlMode mode    = MODE_AUTO;
bool       relayOn  = false;

bool  ledOn = false;
uint8_t ledR = 255, ledG = 255, ledB = 255;
uint8_t ledBrightPct = 80;     // 1..100
uint8_t ledMode = 0;           // 0 — статичный цвет, 1 — спектр, 2 — дискотека
uint8_t ledSpeedPct = 50;      // 1..100 — скорость смены спектра
uint8_t ledInterval10 = 10;    // 3..30 — интервал дискотеки в 0.1 с (0.3..3.0 с)
float   hueFloat = 0;          // тон для спектр/дискотеки
uint32_t lastHueTick = 0, lastStepMs = 0;

float curTemp = NAN;
float curHum  = NAN;
uint32_t lastReadMs = 0;

// Состояние Wi-Fi
enum WifiState { WS_AP, WS_STA_CONNECTING, WS_STA_CONNECTED };
WifiState      wifiState = WS_AP;
bool           apActive  = false;
uint32_t       staStartMs = 0;
const uint32_t STA_TIMEOUT_MS = 60000;   // 1 минута до отката в точку доступа

// Проверка воды: увлажнитель включён, но влажность 2 минуты не растёт
bool     waterCheck = false;        // состояние проверки (в память НЕ пишется)
bool     waterCheckEnabled = true;  // отключается в настройках (сохраняется)
bool     waterWatchActive = false;
float    watchHum = 0;
uint32_t watchMs = 0;
const uint32_t WATER_CHECK_MS = 120000;  // 2 минуты
const float    WATER_RISE     = 3.0f;    // минимум роста влажности, %

// Сброс настроек по сериям выключений/включений питания
static void writeBootFile(int count, bool quick);   // forward declaration

// ---------------------- Управление ----------------------
static void applyRelay() {
    digitalWrite(RELAY_PIN, relayOn ? RELAY_ACTIVE : !RELAY_ACTIVE);
}

static void updateControl() {
    if (waterCheck) {          // состояние проверки: увлажнитель выключен
        relayOn = false;
        return;
    }
    if (mode == MODE_ON) {
        relayOn = true;
    } else if (mode == MODE_OFF) {
        relayOn = false;
    } else if (!isnan(curHum)) {
        if (curHum < humOn)       relayOn = true;   // слишком сухо — включаем
        else if (curHum > humOff) relayOn = false;  // достаточно влажно — выключаем
        // между humOn и humOff состояние не меняется (гистерезис)
    }
}

// ---------------------- Конфиг (LittleFS) ----------------------
static String jsonEscape(const String &s) {
    String out;
    for (unsigned i = 0; i < s.length(); i++) {
        char c = s[i];
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out;
}

static void saveConfig() {
    File f = LittleFS.open("/config.json", "w");
    if (!f) {
        Serial.println(F("Не удалось сохранить config.json"));
        return;
    }
    f.printf("{\"humOn\":%.1f,\"humOff\":%.1f,\"ssid\":\"%s\",\"pass\":\"%s\",\"mode\":\"%s\","
             "\"wifiMode\":\"%s\",\"staSsid\":\"%s\",\"staPass\":\"%s\",\"waterCheck\":%s}",
             humOn, humOff, jsonEscape(apSsid).c_str(), jsonEscape(apPass).c_str(),
             modeStr(mode), wifiMode.c_str(),
             jsonEscape(staSsid).c_str(), jsonEscape(staPass).c_str(),
             waterCheckEnabled ? "true" : "false");
    f.close();
}

static bool readNumber(const String &src, const char *key, float &out) {
    String pattern = String('"') + key + "\":";
    int idx = src.indexOf(pattern);
    if (idx < 0) return false;
    out = src.substring(idx + pattern.length()).toFloat();
    return true;
}

static bool readString(const String &src, const char *key, String &out) {
    String pattern = String('"') + key + "\":\"";
    int idx = src.indexOf(pattern);
    if (idx < 0) return false;
    int end = src.indexOf('"', idx + (int)pattern.length());
    if (end < 0) return false;
    out = src.substring(idx + (int)pattern.length(), end);
    return true;
}

static bool readBool(const String &src, const char *key, bool &out) {
    String pattern = String('"') + key + "\":";
    int idx = src.indexOf(pattern);
    if (idx < 0) return false;
    out = src.substring(idx + pattern.length()).startsWith("true");
    return true;
}

static void loadConfig() {
    if (!LittleFS.exists("/config.json")) return;
    File f = LittleFS.open("/config.json", "r");
    if (!f) return;
    String content = f.readString();
    f.close();

    float on, off;
    if (readNumber(content, "humOn", on)  && on > 0 && on < 100)  humOn  = on;
    if (readNumber(content, "humOff", off) && off > 0 && off < 100) humOff = off;
    String ssid, pass;
    if (readString(content, "ssid", ssid) && !ssid.isEmpty() && ssid.length() <= 32) apSsid = ssid;
    if (readString(content, "pass", pass) && pass.length() <= 63) apPass = pass;
    String mstr;
    if (readString(content, "mode", mstr)) mode = modeFromStr(mstr);
    String wm;
    if (readString(content, "wifiMode", wm)) wifiMode = (wm == "sta") ? "sta" : "ap";
    String sSsid, sPass;
    if (readString(content, "staSsid", sSsid) && sSsid.length() <= 32) staSsid = sSsid;
    if (readString(content, "staPass", sPass) && sPass.length() <= 63) staPass = sPass;
    readBool(content, "waterCheck", waterCheckEnabled);
    Serial.printf("Загружены пороги: humOn=%.0f%%, humOff=%.0f%%, режим=%s\n",
                  humOn, humOff, modeStr(mode));
}

// ---------------------- JSON / API ----------------------
static void appendFloat(String &out, float v) {
    if (isnan(v)) out += "null";
    else          out += String(v, 1);
}

static String statusJson() {
    String s = "{";
    s += "\"temp\":";  appendFloat(s, curTemp);
    s += ",\"hum\":";  appendFloat(s, curHum);
    s += ",\"relay\":"; s += relayOn ? "true" : "false";
    s += ",\"mode\":\"";
    s += (mode == MODE_AUTO) ? "auto" : (mode == MODE_ON) ? "on" : "off";
    s += "\",\"humOn\":";  appendFloat(s, humOn);
    s += ",\"humOff\":";   appendFloat(s, humOff);
    s += ",\"wifiMode\":\"" + wifiMode + "\"";
    s += ",\"wifiState\":\"";
    s += (wifiState == WS_STA_CONNECTED) ? "connected" :
         (wifiState == WS_STA_CONNECTING) ? "connecting" : "ap";
    s += "\",\"staSsid\":\"" + jsonEscape(staSsid) + "\"";
    s += ",\"ip\":\"";
    s += (wifiState == WS_STA_CONNECTED) ? WiFi.localIP().toString()
                                           : WiFi.softAPIP().toString();
    s += "\"";
    s += ",\"water\":"; s += waterCheck ? "true" : "false";
    s += ",\"waterCheck\":"; s += waterCheckEnabled ? "true" : "false";
    s += "}";
    return s;
}

static void handleStatus() {
    server.send(200, "application/json", statusJson());
}

// GET/POST /api/config?on=55&off=65
static void handleConfig() {
    if (!server.hasArg("on") || !server.hasArg("off")) {
        server.send(400, "application/json", "{\"ok\":false,\"error\":\"нет параметров\"}");
        return;
    }
    float on  = server.arg("on").toFloat();
    float off = server.arg("off").toFloat();
    if (on < 25 || on > 85 || off < 25 || off > 85 || on >= off) {
        server.send(400, "application/json", "{\"ok\":false,\"error\":\"неверный диапазон\"}");
        return;
    }
    humOn  = on;
    humOff = off;
    saveConfig();
    updateControl();
    applyRelay();
    Serial.printf("Пороги обновлены: humOn=%.0f%%, humOff=%.0f%%\n", humOn, humOff);
    server.send(200, "application/json", "{\"ok\":true}");
}

// GET/POST /api/mode?m=auto|on|off
static void handleMode() {
    String m = server.arg("m");
    if      (m == "auto") mode = MODE_AUTO;
    else if (m == "on")   mode = MODE_ON;
    else if (m == "off")  mode = MODE_OFF;
    else {
        server.send(400, "application/json", "{\"ok\":false}");
        return;
    }
    saveConfig();
    updateControl();
    applyRelay();
    server.send(200, "application/json", "{\"ok\":true}");
}

// GET /api/wifi — текущие настройки точки доступа
// GET/POST /api/wifi?ssid=..&pass=.. — сохранить и перезапустить
static void handleWifi() {
    if (server.hasArg("ssid")) {
        String ssid = server.arg("ssid");
        String pass = server.arg("pass");
        if (ssid.isEmpty() || ssid.length() > 32) {
            server.send(400, "application/json",
                        "{\"ok\":false,\"error\":\"SSID: от 1 до 32 символов\"}");
            return;
        }
        if (pass.length() > 0 && pass.length() < 8) {
            server.send(400, "application/json",
                        "{\"ok\":false,\"error\":\"пароль: минимум 8 символов\"}");
            return;
        }
        apSsid = ssid;
        apPass = pass;
        saveConfig();
        server.send(200, "application/json", "{\"ok\":true}");
        delay(1000);
        writeBootFile(0, false);   // программный перезапуск не считается выключением
        ESP.restart();
        return;
    }
    String s = "{\"ssid\":\"" + jsonEscape(apSsid) +
               "\",\"pass\":\"" + jsonEscape(apPass) + "\"}";
    server.send(200, "application/json", s);
}

// ---------------------- Режимы Wi-Fi ----------------------
static void apOn() {
    if (apActive) return;
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(apSsid.c_str(), apPass.c_str());
    apActive = true;
    Serial.printf("AP: %s  http://%s\n",
                  apSsid.c_str(), WiFi.softAPIP().toString().c_str());
}

static void apOff() {
    if (!apActive) return;
    WiFi.softAPdisconnect(true);
    apActive = false;
}

static void staBegin() {
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(staSsid.c_str(), staPass.c_str());
    wifiState = WS_STA_CONNECTING;
    staStartMs = millis();
}

// Вызывается из loop(): отслеживание подключения и откат в AP через 1 минуту
static void updateWifi() {
    if (wifiState == WS_STA_CONNECTING) {
        if (WiFi.status() == WL_CONNECTED) {
            wifiState = WS_STA_CONNECTED;
            apOff();                     // сеть найдена — точка доступа не нужна
            Serial.printf("Подключено к %s, IP %s\n",
                          staSsid.c_str(), WiFi.localIP().toString().c_str());
        } else if (millis() - staStartMs >= STA_TIMEOUT_MS) {
            // запомненную сеть за минуту не нашли — переходим в режим точки доступа
            WiFi.disconnect();
            apOn();
            wifiMode = "ap";
            wifiState = WS_AP;
            saveConfig();
            Serial.println(F("Сеть Wi-Fi не найдена — работаю точкой доступа"));
        }
    } else if (wifiState == WS_STA_CONNECTED && WiFi.status() != WL_CONNECTED) {
        // связь потеряна: пробуем снова, AP включаем, чтобы не потерять настройки
        apOn();
        staBegin();
    }
}

// GET /api/wifi/scan — список найденных сетей
static void handleWifiScan() {
    int n = WiFi.scanNetworks();
    String s = "[";
    for (int i = 0; i < n; i++) {
        if (i) s += ",";
        s += "{\"ssid\":\"" + jsonEscape(WiFi.SSID(i)) +
             "\",\"rssi\":" + String(WiFi.RSSI(i)) +
             ",\"enc\":" + (WiFi.encryptionType(i) == ENC_TYPE_NONE ? "false" : "true") + "}";
    }
    s += "]";
    WiFi.scanDelete();
    server.send(200, "application/json", s);
}

// GET/POST /api/wifi/mode?m=ap|sta
static void handleWifiMode() {
    String m = server.arg("m");
    if (m == "ap") {
        wifiMode = "ap";
        wifiState = WS_AP;
        WiFi.disconnect();
        apOn();
        saveConfig();
        server.send(200, "application/json", "{\"ok\":true}");
    } else if (m == "sta") {
        if (staSsid.isEmpty()) {
            server.send(400, "application/json",
                        "{\"ok\":false,\"error\":\"сеть не настроена\"}");
            return;
        }
        wifiMode = "sta";
        apOn();          // на время попытки подключения держим настройки доступными
        staBegin();
        saveConfig();
        server.send(200, "application/json", "{\"ok\":true}");
    } else {
        server.send(400, "application/json", "{\"ok\":false}");
    }
}

// GET/POST /api/wifi/sta?ssid=..&pass=.. — сохранить сеть и подключиться
static void handleWifiSta() {
    if (server.hasArg("ssid")) {
        String ssid = server.arg("ssid");
        String pass = server.arg("pass");
        if (ssid.isEmpty() || ssid.length() > 32) {
            server.send(400, "application/json",
                        "{\"ok\":false,\"error\":\"SSID: от 1 до 32 символов\"}");
            return;
        }
        if (pass.length() > 0 && pass.length() < 8) {
            server.send(400, "application/json",
                        "{\"ok\":false,\"error\":\"пароль: минимум 8 символов\"}");
            return;
        }
        staSsid = ssid;
        staPass = pass;
        wifiMode = "sta";
        apOn();
        staBegin();
        saveConfig();
        server.send(200, "application/json", "{\"ok\":true}");
        return;
    }
    String s = "{\"ssid\":\"" + jsonEscape(staSsid) + "\"}";
    server.send(200, "application/json", s);
}

// ---------------------- WS2812B ----------------------
static void writePixels(uint8_t r, uint8_t g, uint8_t b) {
    for (uint8_t i = 0; i < LED_COUNT; i++) {
        leds.setPixelColor(i, r, g, b);   // оба диода одинаковые
    }
    leds.show();
}

static void applyLeds() {
    uint8_t r = 0, g = 0, b = 0;
    if (ledOn) {
        r = (uint8_t)(((uint16_t)ledR * ledBrightPct) / 100);
        g = (uint8_t)(((uint16_t)ledG * ledBrightPct) / 100);
        b = (uint8_t)(((uint16_t)ledB * ledBrightPct) / 100);
    }
    writePixels(r, g, b);
}

static void hsvToRgb8(float h, float s, float v,
                      uint8_t &r, uint8_t &g, uint8_t &b) {
    float c = v * s;
    float x = c * (1 - fabs(fmod(h / 60.0f, 2.0f) - 1));
    float m = v - c;
    float rf = 0, gf = 0, bf = 0;
    if (h < 60)       { rf = c; gf = x; }
    else if (h < 120) { rf = x; gf = c; }
    else if (h < 180) { gf = c; bf = x; }
    else if (h < 240) { gf = x; bf = c; }
    else if (h < 300) { rf = x; bf = c; }
    else              { rf = c; bf = x; }
    r = (uint8_t)((rf + m) * 255);
    g = (uint8_t)((gf + m) * 255);
    b = (uint8_t)((bf + m) * 255);
}

// Анимация для режимов спектр/дискотека; вызывается из loop()
static void updateLedAnimation() {
    if (waterCheck) {
        // проверка воды: тусклая красная плавная пульсация раз в 2 сек
        static uint32_t lastPulseMs = 0;
        uint32_t now = millis();
        if (now - lastPulseMs >= 50) {
            lastPulseMs = now;
            float t = (float)(now % 2000) / 2000.0f;
            float pulse = (1.0f - cos(6.2831853f * t)) * 0.5f;  // 0..1 плавно
            float level = 0.08f + 0.30f * pulse;                // тусклый красный
            writePixels((uint8_t)(255 * level), 0, 0);
        }
        return;
    }
    if (!ledOn || ledMode == 0) return;
    uint32_t now = millis();

    if (ledMode == 1) {                    // спектр: плавный бег тона
        if (now - lastHueTick < 50) return;      // кадр 20 Гц
        lastHueTick = now;
        // скорость 1..100 -> 2..120 градусов/сек
        float degPerSec = 2.0f + (ledSpeedPct - 1) * (118.0f / 99.0f);
        hueFloat += degPerSec * 0.05f;
        if (hueFloat >= 360.0f) hueFloat -= 360.0f;
    } else {                              // дискотека: скачки через интервал
        uint32_t intervalMs = (uint32_t)ledInterval10 * 100;
        if (now - lastStepMs < intervalMs) return;
        lastStepMs = now;
        hueFloat = (float)random(0, 360);
    }

    uint8_t r, g, b;
    hsvToRgb8(hueFloat, 1.0f, 1.0f, r, g, b);
    writePixels((uint8_t)(((uint16_t)r * ledBrightPct) / 100),
                (uint8_t)(((uint16_t)g * ledBrightPct) / 100),
                (uint8_t)(((uint16_t)b * ledBrightPct) / 100));
}

// GET /api/led — состояние; GET/POST /api/led?on=&r=&g=&b=&bright=&mode=&speed=&interval= — установка
static void handleLed() {
    if (server.hasArg("on") || server.hasArg("r") || server.hasArg("mode")) {
        if (server.hasArg("on"))     ledOn = server.arg("on").toInt() != 0;
        if (server.hasArg("r"))      ledR = (uint8_t)constrain(server.arg("r").toInt(), 0, 255);
        if (server.hasArg("g"))      ledG = (uint8_t)constrain(server.arg("g").toInt(), 0, 255);
        if (server.hasArg("b"))      ledB = (uint8_t)constrain(server.arg("b").toInt(), 0, 255);
        if (server.hasArg("bright")) ledBrightPct = (uint8_t)constrain(server.arg("bright").toInt(), 1, 100);
        if (server.hasArg("mode")) {
            ledMode = (uint8_t)constrain(server.arg("mode").toInt(), 0, 2);
            lastHueTick = millis();
            lastStepMs = millis();
        }
        if (server.hasArg("speed"))    ledSpeedPct = (uint8_t)constrain(server.arg("speed").toInt(), 1, 100);
        if (server.hasArg("interval")) ledInterval10 = (uint8_t)constrain(server.arg("interval").toInt(), 3, 30);
        applyLeds();
        server.send(200, "application/json", "{\"ok\":true}");
        return;
    }
    String s = "{\"on\":"; s += ledOn ? "true" : "false";
    s += ",\"r\":" + String(ledR);
    s += ",\"g\":" + String(ledG);
    s += ",\"b\":" + String(ledB);
    s += ",\"bright\":" + String(ledBrightPct);
    s += ",\"mode\":" + String(ledMode);
    s += ",\"speed\":" + String(ledSpeedPct);
    s += ",\"interval\":" + String(ledInterval10);
    s += "}";
    server.send(200, "application/json", s);
}

// ---------------------- Проверка воды ----------------------
// Наблюдатель: если увлажнитель включён и 2 минуты влажность не растёт
// хотя бы на 3% — переводим в состояние проверки. Вызывается из loop().
static void updateWaterWatch(uint32_t now) {
    if (!waterCheckEnabled || waterCheck || isnan(curHum)) {
        waterWatchActive = false;
        return;
    }
    if (!relayOn) {
        waterWatchActive = false;
        return;
    }
    if (!waterWatchActive) {
        waterWatchActive = true;
        watchHum = curHum;
        watchMs = now;
    } else if (curHum >= watchHum + WATER_RISE) {
        watchHum = curHum;      // влажность растёт — таймер сбрасывается
        watchMs = now;
    } else if (now - watchMs >= WATER_CHECK_MS) {
        waterCheck = true;
        waterWatchActive = false;
        Serial.println(F("Влажность не растёт 2 минуты — состояние проверки"));
    }
}

// GET /api/water/reset — сбросить проверку; /api/water/check?on=0|1 — вкл/выкл проверки
static void handleWater() {
    if (server.hasArg("reset")) {
        waterCheck = false;
        waterWatchActive = false;
        applyLeds();
        updateControl();
        applyRelay();
        server.send(200, "application/json", "{\"ok\":true}");
        return;
    }
    if (server.hasArg("check")) {
        waterCheckEnabled = server.arg("check").toInt() != 0;
        if (!waterCheckEnabled) waterCheck = false;
        if (!waterCheckEnabled) waterWatchActive = false;
        applyLeds();
        updateControl();
        applyRelay();
        saveConfig();
        server.send(200, "application/json", "{\"ok\":true}");
        return;
    }
    String s = "{\"check\":"; s += waterCheckEnabled ? "true" : "false";
    s += ",\"water\":"; s += waterCheck ? "true" : "false";
    s += "}";
    server.send(200, "application/json", s);
}

// ---------------------- Сброс настроек по выключениям ----------------------
// Если устройство выключить/включить 5 раз подряд быстро (каждая сессия
// короче 30 секунд), настройки сбрасываются на значения по умолчанию.
// Счётчик живёт в /boot.json; программный перезапуск (сохранение Wi-Fi)
// серию не набирает.
static bool    stableWritten = false;
const uint32_t STABLE_MS = 30000;

static void writeBootFile(int count, bool quick) {
    File f = LittleFS.open("/boot.json", "w");
    if (!f) return;
    f.printf("{\"count\":%d,\"quick\":%s}", count, quick ? "true" : "false");
    f.close();
}

static void loadDefaults() {
    humOn  = 55.0f;
    humOff = 65.0f;
    mode   = MODE_AUTO;
    apSsid = "Lemon home AP";
    apPass = "lemon1234";
    wifiMode = "ap";
    staSsid = "";
    staPass = "";
    waterCheckEnabled = true;
}

// Вернуть число быстрых выключений подряд (включая текущий запуск)
static int bootCycleCount() {
    if (!LittleFS.exists("/boot.json")) {
        writeBootFile(1, true);
        return 1;
    }
    File f = LittleFS.open("/boot.json", "r");
    if (!f) {
        writeBootFile(1, true);
        return 1;
    }
    String c = f.readString();
    f.close();
    bool quick = true;
    readBool(c, "quick", quick);
    float nf = 0;
    readNumber(c, "count", nf);
    int prev = quick ? (int)nf : 0;   // прошлая сессия была длинной — серия прервана
    int cur = prev + 1;
    writeBootFile(cur, true);
    return cur;
}

// ---------------------- Setup / Loop ----------------------
void setup() {
    Serial.begin(112500);
    delay(100);
    Serial.println("\nУмный домик для Лимона");

    pinMode(RELAY_PIN, OUTPUT);
    relayOn = false;
    applyRelay();

    leds.begin();
    applyLeds();

    if (!LittleFS.begin()) {
        Serial.println(F("Ошибка монтирования LittleFS"));
    }
    loadConfig();

    // Заводской сброс: 5 быстрых выключений/включений подряд
    int cycles = bootCycleCount();
    if (cycles >= 5) {
        LittleFS.remove("/config.json");
        LittleFS.remove("/boot.json");
        loadDefaults();
        writeBootFile(1, true);
        Serial.println(F("5 быстрых выключений подряд — настройки сброшены"));
    }

    Wire.begin(D2, D1);        // SDA = GPIO4, SCL = GPIO5
    Wire.setClock(100000);
    if (!aht.begin()) {
        Serial.println(F("AHT10 не найден — проверьте проводку"));
    }

    if (wifiMode == "sta" && !staSsid.isEmpty()) {
        apOn();          // на время попытки (1 минута) настройки остаются доступны
        staBegin();
        Serial.printf("Пробую подключиться к Wi-Fi «%s» (1 минута до отката в AP)\n",
                      staSsid.c_str());
    } else {
        wifiMode = "ap";
        apOn();
    }

    if (MDNS.begin("lemon")) {
        MDNS.addService("http", "tcp", 80);
        Serial.println(F("mDNS: http://lemon.local"));
    }

    server.on("/", HTTP_GET, []() {
        if (LittleFS.exists("/index.html")) {
            File f = LittleFS.open("/index.html", "r");
            server.streamFile(f, "text/html; charset=utf-8");
            f.close();
        } else {
            server.send(500, "text/plain; charset=utf-8",
                        "Интерфейс не загружен. Прошейте образ файловой системы (папка data/).");
        }
    });
    server.on("/api/status", HTTP_GET, handleStatus);
    server.on("/api/config", HTTP_ANY, handleConfig);
    server.on("/api/mode",   HTTP_ANY, handleMode);
    server.on("/api/wifi",     HTTP_ANY, handleWifi);
    server.on("/api/wifi/scan", HTTP_GET, handleWifiScan);
    server.on("/api/wifi/mode", HTTP_ANY, handleWifiMode);
    server.on("/api/wifi/sta",  HTTP_ANY, handleWifiSta);
    server.on("/api/led",    HTTP_ANY, handleLed);
    server.on("/api/water",  HTTP_ANY, handleWater);
    server.begin();
}

void loop() {
    server.handleClient();
    updateWifi();
    updateLedAnimation();

    uint32_t now = millis();

    // сессия длилась 30+ секунд — следующая серия отсчёта начинается с нуля
    if (!stableWritten && now >= STABLE_MS) {
        stableWritten = true;
        writeBootFile(0, false);
    }

    if (now - lastReadMs >= SENSOR_INTERVAL_MS) {
        lastReadMs = now;

        sensors_event_t humEvent, tempEvent;
        if (aht.getEvent(&humEvent, &tempEvent)) {
            curHum  = humEvent.relative_humidity;
            curTemp = tempEvent.temperature;
            Serial.printf("T=%.1f °C  H=%.1f %%  увлажнитель=%s\n",
                          curTemp, curHum, relayOn ? "ВКЛ" : "выкл");
            updateControl();
            applyRelay();
            updateWaterWatch(now);
        } else {
            Serial.println(F("Ошибка чтения AHT10"));
        }
    }
}