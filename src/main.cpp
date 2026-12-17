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

float curTemp = NAN;
float curHum  = NAN;
uint32_t lastReadMs = 0;

// ---------------------- Управление ----------------------
static void applyRelay() {
    digitalWrite(RELAY_PIN, relayOn ? RELAY_ACTIVE : !RELAY_ACTIVE);
}

static void updateControl() {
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
    f.printf("{\"humOn\":%.1f,\"humOff\":%.1f,\"ssid\":\"%s\",\"pass\":\"%s\",\"mode\":\"%s\"}",
             humOn, humOff, jsonEscape(apSsid).c_str(), jsonEscape(apPass).c_str(),
             modeStr(mode));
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
        ESP.restart();
        return;
    }
    String s = "{\"ssid\":\"" + jsonEscape(apSsid) +
               "\",\"pass\":\"" + jsonEscape(apPass) + "\"}";
    server.send(200, "application/json", s);
}

// ---------------------- WS2812B ----------------------
static void applyLeds() {
    uint8_t r = 0, g = 0, b = 0;
    if (ledOn) {
        r = (uint8_t)(((uint16_t)ledR * ledBrightPct) / 100);
        g = (uint8_t)(((uint16_t)ledG * ledBrightPct) / 100);
        b = (uint8_t)(((uint16_t)ledB * ledBrightPct) / 100);
    }
    for (uint8_t i = 0; i < LED_COUNT; i++) {
        leds.setPixelColor(i, r, g, b);   // оба диода одинаковые
    }
    leds.show();
}

// GET /api/led — состояние; GET/POST /api/led?on=&r=&g=&b=&bright= — установка
static void handleLed() {
    if (server.hasArg("on") || server.hasArg("r")) {
        if (server.hasArg("on"))     ledOn = server.arg("on").toInt() != 0;
        if (server.hasArg("r"))      ledR = (uint8_t)constrain(server.arg("r").toInt(), 0, 255);
        if (server.hasArg("g"))      ledG = (uint8_t)constrain(server.arg("g").toInt(), 0, 255);
        if (server.hasArg("b"))      ledB = (uint8_t)constrain(server.arg("b").toInt(), 0, 255);
        if (server.hasArg("bright")) ledBrightPct = (uint8_t)constrain(server.arg("bright").toInt(), 1, 100);
        applyLeds();
        server.send(200, "application/json", "{\"ok\":true}");
        return;
    }
    String s = "{\"on\":"; s += ledOn ? "true" : "false";
    s += ",\"r\":" + String(ledR);
    s += ",\"g\":" + String(ledG);
    s += ",\"b\":" + String(ledB);
    s += ",\"bright\":" + String(ledBrightPct);
    s += "}";
    server.send(200, "application/json", s);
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

    Wire.begin(D2, D1);        // SDA = GPIO4, SCL = GPIO5
    Wire.setClock(100000);
    if (!aht.begin()) {
        Serial.println(F("AHT10 не найден — проверьте проводку"));
    }

    WiFi.mode(WIFI_AP);
    WiFi.softAP(apSsid.c_str(), apPass.c_str());
    Serial.printf("Wi-Fi AP: %s  адрес: http://%s\n",
                  apSsid.c_str(), WiFi.softAPIP().toString().c_str());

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
    server.on("/api/wifi",   HTTP_ANY, handleWifi);
    server.on("/api/led",    HTTP_ANY, handleLed);
    server.begin();
}

void loop() {
    server.handleClient();

    uint32_t now = millis();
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
        } else {
            Serial.println(F("Ошибка чтения AHT10"));
        }
    }
}