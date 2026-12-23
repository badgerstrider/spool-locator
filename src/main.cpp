// Spool Locator
// Tap a spool's NFC tag on this reader and Spoolman moves that spool to this reader's location.
//
// The spool is found by tag UID through Spoolman's "card_uids" extra field, the same field the
// paxx12 SpoolLink integration uses (uppercase hex, comma separated, e.g. "048C67B1780000").
//
// Hardware (same as the Snapmaker U1 drybox reader):
//   PN532 in HSU/UART mode:  SCL -> GPIO3, SDA -> GPIO4, VCC -> 3V3, GND -> GND
//   Status LED on GPIO8, BOOT button on GPIO9.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiManager.h>

#include <esp_system.h>

#include "pn532_hsu.h"

// The Spoolman lookups use 2 KB JSON buffers on the stack, on top of HTTPClient and WiFiManager.
// The default 8 KB loop stack leaves little headroom, and an overflow looks like a random restart.
#ifdef SET_LOOP_TASK_STACK_SIZE
SET_LOOP_TASK_STACK_SIZE(16 * 1024);
#endif

// ---------------------------------------------------------------- pins & tuning

constexpr int kPn532RxPin = 4;  // ESP RX  <- PN532 TX (pin labelled SDA)
constexpr int kPn532TxPin = 3;  // ESP TX  -> PN532 RX (pin labelled SCL)
constexpr int kBootButtonPin = 9;

#ifndef LED_PIN
#define LED_PIN 8
#endif
#ifndef LED_IS_RGB
#define LED_IS_RGB 0
#endif
#ifndef LED_ACTIVE_LOW
#define LED_ACTIVE_LOW 1
#endif

#if LED_IS_RGB
#include <Adafruit_NeoPixel.h>
#endif

// Passive buzzer, driven through an NPN transistor (see README wiring).
#ifndef BUZZER_PIN
#define BUZZER_PIN 1
#endif

constexpr uint8_t kRemovedAfterMisses = 3;      // empty polls before a tag counts as removed
constexpr uint32_t kConfigButtonHoldMs = 3000;  // hold BOOT this long to open the setup portal
constexpr uint16_t kHttpTimeoutMs = 8000;

// ---------------------------------------------------------------- settings

struct Settings {
  String spoolmanUrl;  // e.g. http://10.10.10.20:7912
  String location;     // e.g. Drybox 1
  bool buzzer = true;  // play sounds on scan results
  String printerUrl;   // Snapmaker U1 Moonraker, e.g. http://10.10.10.30:7125 (empty = location only)
  uint8_t toolhead = 0;  // 1..4 = report scanned spools to this U1 toolhead; 0 = off
};


Settings settings;

bool toolheadMode() { return settings.toolhead >= 1 && settings.toolhead <= 4 && !settings.printerUrl.isEmpty(); }
Preferences prefs;
HardwareSerial pn532Serial(1);  // its own UART1 object, as the drybox reader uses
Pn532Hsu nfc(pn532Serial, kPn532RxPin, kPn532TxPin);
bool pn532Ready = false;

String lastUid;
uint8_t missCount = 0;

constexpr uint16_t kSpoolmanDefaultPort = 7912;
constexpr uint16_t kMoonrakerDefaultPort = 7125;   // the U1's Moonraker API

// The setup page asks only for Spoolman's IP address (or hostname). Add "http://" and the
// default port here. A full URL or a different port typed by hand is still accepted as-is.
String normalizeUrl(String url, uint16_t defaultPort = kSpoolmanDefaultPort) {
  url.trim();
  while (url.endsWith("/")) {
    url.remove(url.length() - 1);
  }
  if (url.length() == 0) {
    return url;
  }
  if (!url.startsWith("http://") && !url.startsWith("https://")) {
    url = "http://" + url;
  }
  const int hostStart = url.indexOf("://") + 3;
  int hostEnd = url.indexOf('/', hostStart);
  if (hostEnd < 0) {
    hostEnd = url.length();
  }
  if (url.substring(hostStart, hostEnd).indexOf(':') < 0) {  // no port given
    url = url.substring(0, hostEnd) + ":" + String(defaultPort) + url.substring(hostEnd);
  }
  return url;
}

// What the setup page shows: just the address, without "http://" or the default port.
String spoolmanAddressForDisplay(String url, uint16_t port = kSpoolmanDefaultPort) {
  if (url.startsWith("http://")) {
    url = url.substring(7);
  }
  const String defaultPort = ":" + String(port);
  if (url.endsWith(defaultPort)) {
    url = url.substring(0, url.length() - defaultPort.length());
  }
  return url;
}

void loadSettings() {
  prefs.begin("spoolloc", true);
  settings.spoolmanUrl = prefs.getString("url", "");
  settings.location = prefs.getString("loc", "");
  settings.buzzer = prefs.getBool("buzz", true);
  settings.printerUrl = prefs.getString("prn", "");
  settings.toolhead = prefs.getUChar("tool", 0);
  prefs.end();
}

void saveSettings() {
  prefs.begin("spoolloc", false);
  prefs.putString("url", settings.spoolmanUrl);
  prefs.putString("loc", settings.location);
  prefs.putBool("buzz", settings.buzzer);
  prefs.putString("prn", settings.printerUrl);
  prefs.putUChar("tool", settings.toolhead);
  prefs.end();
}

String apName() {
  const uint64_t mac = ESP.getEfuseMac();
  char name[32];
  snprintf(name, sizeof(name), "Spool-Locator-%02X%02X",
           (unsigned)((mac >> 32) & 0xFF), (unsigned)((mac >> 40) & 0xFF));
  return String(name);
}

// ---------------------------------------------------------------- status LED

#if LED_IS_RGB
Adafruit_NeoPixel pixel(1, LED_PIN, NEO_GRB + NEO_KHZ800);
#endif

void ledInit() {
#if LED_IS_RGB
  pixel.begin();
  pixel.clear();
  pixel.show();
#else
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LED_ACTIVE_LOW ? HIGH : LOW);
#endif
}

// For a single-colour LED any non-zero colour means "on".
void ledSet(uint8_t r, uint8_t g, uint8_t b) {
#if LED_IS_RGB
  pixel.setPixelColor(0, pixel.Color(r, g, b));
  pixel.show();
#else
  const bool on = (r | g | b) != 0;
  digitalWrite(LED_PIN, (on != (bool)LED_ACTIVE_LOW) ? HIGH : LOW);
#endif
}

void ledOff() { ledSet(0, 0, 0); }

void ledBlink(uint8_t count, uint16_t onMs, uint16_t offMs, uint8_t r, uint8_t g, uint8_t b) {
  for (uint8_t i = 0; i < count; ++i) {
    ledSet(r, g, b);
    delay(onMs);
    ledOff();
    delay(offMs);
  }
}

// Idle colour: off for a plain LED (no glow inside the drybox), dim green for RGB.
void ledIdle() {
  if (WiFi.status() != WL_CONNECTED) {
    ledSet(40, 0, 0);  // red / solid on: no Wi-Fi
    return;
  }
#if LED_IS_RGB
  ledSet(0, 12, 0);
#else
  ledOff();
#endif
}

// ---------------------------------------------------------------- buzzer

void buzzerQuiet() {
  // Hold the transistor base low between notes so the coil never sits powered.
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
}

void buzzerInit() { buzzerQuiet(); }

// One note: freq in Hz (0 = rest), ms long.
void note(uint16_t freq, uint16_t ms) {
  if (freq == 0) {
    delay(ms);
    return;
  }
  tone(BUZZER_PIN, freq);
  delay(ms);
  noTone(BUZZER_PIN);
  buzzerQuiet();
}

// Spool checked/moved: a quick rising "check-mark" chirp.
void soundChecked() {
  if (!settings.buzzer) return;
  note(1568, 55);  // G6
  note(0, 25);
  note(2093, 150);  // C7
}

// Unknown tag: crickets. Each chirp is four short ~4.2 kHz pulses, three chirps in a row.
void soundCrickets() {
  if (!settings.buzzer) return;
  for (uint8_t chirp = 0; chirp < 3; ++chirp) {
    for (uint8_t pulse = 0; pulse < 4; ++pulse) {
      note(4200, 12);
      note(0, 14);
    }
    note(0, 260);
  }
}

// Error: a low two-tone descending "bonk".
void soundError() {
  if (!settings.buzzer) return;
  note(622, 110);  // D#5
  note(0, 15);
  note(415, 320);  // G#4
}

void signalWorking() { ledSet(0, 0, 40); }  // blue / on

void signalMoved() {  // 2 blinks, green
  ledSet(0, 80, 0);
  soundChecked();
  ledOff();
  delay(150);
  ledBlink(1, 150, 150, 0, 80, 0);
}

void signalUnknownTag() {  // crickets, then 4 fast yellow blinks
  ledSet(80, 60, 0);
  soundCrickets();
  ledOff();
  delay(80);
  ledBlink(4, 80, 80, 80, 60, 0);
}

void signalError(bool withSound = true) {  // 1 long red blink
  ledSet(80, 0, 0);
  if (withSound) {
    soundError();
  }
  delay(withSound ? 550 : 1000);
  ledOff();
  delay(200);
}

// ---------------------------------------------------------------- Wi-Fi + setup portal

// Shows the setup portal when needed (or when forced) and saves the two settings.
// 15 dBm: a middle ground. Full power (19.5 dBm) made boards on USB chargers restart from power
// dips when Wi-Fi transmits; 8.5 dBm cost too much range.
void applyWifiTxPower() {
  WiFi.setTxPower(WIFI_POWER_15dBm);
}

// Logs why the router turned the reader away, so a failing reader says what's wrong.
const char* wifiReasonText(uint8_t reason) {
  switch (reason) {
    case 2: return "authentication expired";
    case 4: return "router stopped responding";
    case 8: return "left the network";
    case 15: return "wrong Wi-Fi password (4-way handshake timeout)";
    case 200: return "signal lost";
    case 201: return "network not found (name wrong, out of range, or 5 GHz only)";
    case 202: return "authentication failed (wrong password?)";
    case 203: return "router rejected the connection";
    case 204: return "handshake timeout (wrong password?)";
    case 205: return "connection failed";
    default: return "";
  }
}

void installWifiLogger() {
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    static uint8_t lastReason = 0;
    static uint32_t lastLogMs = 0;
    const uint8_t reason = info.wifi_sta_disconnected.reason;
    if (reason == lastReason && millis() - lastLogMs < 10000) {
      return;  // don't flood the log while it keeps retrying
    }
    lastReason = reason;
    lastLogMs = millis();
    Serial.printf("[wifi] router turned us away: reason %u %s\n", reason, wifiReasonText(reason));
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
}

// Joins the saved Wi-Fi network and waits up to timeoutMs. We do this ourselves rather than
// through WiFiManager: on this ESP32 core its connect check reports "failed" within a second
// while the reader is still joining, then its retries collide ("sta is connecting").
bool joinSavedWifi(uint32_t timeoutMs) {
  WiFi.scanDelete();
  WiFi.mode(WIFI_STA);
  applyWifiTxPower();
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.disconnect(false, false);  // stop any half-finished attempt first
    delay(300);
    WiFi.begin();  // saved credentials
  }
  const uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(200);
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.printf("[wifi] couldn't join \"%s\" within %lu s (status %d)\n", WiFi.SSID().c_str(),
                  static_cast<unsigned long>(timeoutMs / 1000), static_cast<int>(WiFi.status()));
  }
  return WiFi.status() == WL_CONNECTED;
}

void runWifiSetup(bool forcePortal) {
  WiFiManager wm;

  WiFi.mode(WIFI_STA);
  applyWifiTxPower();
  // WiFiManager switches the radio into AP mode for the setup portal; set the power again once
  // that network is up so the setting is the same in both modes.
  wm.setAPCallback([](WiFiManager*) {
    applyWifiTxPower();
    Serial.printf("[wifi] setup network is up at %s\n", WiFi.softAPIP().toString().c_str());
  });

  char urlBuf[100];
  char locBuf[50];
  char buzzBuf[5];
  char prnBuf[64];
  char toolBuf[3];
  strlcpy(prnBuf, spoolmanAddressForDisplay(settings.printerUrl, kMoonrakerDefaultPort).c_str(), sizeof(prnBuf));
  strlcpy(toolBuf, settings.toolhead ? String(settings.toolhead).c_str() : "", sizeof(toolBuf));
  strlcpy(urlBuf, spoolmanAddressForDisplay(settings.spoolmanUrl).c_str(), sizeof(urlBuf));
  strlcpy(locBuf, settings.location.c_str(), sizeof(locBuf));
  strlcpy(buzzBuf, settings.buzzer ? "on" : "off", sizeof(buzzBuf));

  WiFiManagerParameter urlParam("spoolman_url", "Spoolman IP address (e.g. 192.168.1.50)",
                                urlBuf, sizeof(urlBuf) - 1);
  WiFiManagerParameter locParam("location", "Location for this reader (e.g. Drybox 1 or U1 Toolhead 2)",
                                locBuf, sizeof(locBuf) - 1);
  WiFiManagerParameter buzzParam("buzzer", "Buzzer sounds (on / off)", buzzBuf, sizeof(buzzBuf) - 1);
  wm.addParameter(&urlParam);
  wm.addParameter(&locParam);
  WiFiManagerParameter toolNote("<hr><b>Toolhead reader (optional)</b><br>"
                                 "Fill these in to load scanned spools onto a Snapmaker U1 toolhead. "
                                 "Leave blank for a location-only reader.");
  WiFiManagerParameter prnParam("printer_ip", "Snapmaker U1 IP address (e.g. 192.168.1.60)", prnBuf,
                                sizeof(prnBuf) - 1);
  WiFiManagerParameter toolParam("toolhead", "Toolhead number (1-4)", toolBuf, sizeof(toolBuf) - 1);
  wm.addParameter(&buzzParam);
  wm.addParameter(&toolNote);
  wm.addParameter(&prnParam);
  wm.addParameter(&toolParam);
  wm.setConfigPortalTimeout(300);

  const String ap = apName();
  const bool needPortal =
      forcePortal || settings.spoolmanUrl.isEmpty() || (settings.location.isEmpty() && !toolheadMode());
  const bool haveSavedWifi = wm.getWiFiIsSaved();
  wm.setConnectTimeout(20);
  wm.setConnectRetries(3);
  // After the setup page is saved, come back to us even if WiFiManager thinks the connection
  // failed, instead of wiping the new Wi-Fi details and staying in the setup network. On this
  // ESP32 core its connect check gives up within a second (it reads a leftover status from the
  // network scan the page just ran) while the reader is actually still joining. We check the
  // connection ourselves below.
  wm.setBreakAfterConfig(true);
  if (!needPortal && haveSavedWifi) {
    // Already set up: if the router isn't reachable right now (power cut, slow to boot, weak
    // signal), don't sit in the setup network for 5 minutes. Keep running and keep retrying.
    // Holding BOOT for 3 s still opens the setup page on purpose.
    wm.setEnableConfigPortal(false);
  }

  ledSet(40, 0, 0);
  Serial.printf("[wifi] %s (setup network: %s)\n",
                (needPortal || !haveSavedWifi) ? "opening setup portal" : "connecting", ap.c_str());

  bool connected = false;
  if (needPortal || !haveSavedWifi) {
    connected = wm.startConfigPortal(ap.c_str());
  } else {
    connected = joinSavedWifi(20000);
  }

  const String newUrl = normalizeUrl(urlParam.getValue());
  String newLoc = locParam.getValue();
  newLoc.trim();
  String buzzText = buzzParam.getValue();
  buzzText.trim();
  buzzText.toLowerCase();
  const bool newBuzzer = !(buzzText == "off" || buzzText == "0" || buzzText == "no" || buzzText == "false");
  const String newPrinter = normalizeUrl(prnParam.getValue(), kMoonrakerDefaultPort);
  String toolText = toolParam.getValue();
  toolText.trim();
  long toolNum = toolText.toInt();
  const uint8_t newTool = (toolNum >= 1 && toolNum <= 4) ? static_cast<uint8_t>(toolNum) : 0;
  if (newUrl != settings.spoolmanUrl || newLoc != settings.location || newBuzzer != settings.buzzer ||
      newPrinter != settings.printerUrl || newTool != settings.toolhead) {
    settings.spoolmanUrl = newUrl;
    settings.location = newLoc;
    settings.buzzer = newBuzzer;
    settings.printerUrl = newPrinter;
    settings.toolhead = newTool;
    saveSettings();
    Serial.println("[config] settings saved");
  }

  if (!connected && (needPortal || !haveSavedWifi) && wm.getWiFiIsSaved()) {
    // The setup page was saved but WiFiManager gave up early: check for ourselves.
    Serial.println("[wifi] checking the connection directly (up to 20 s)");
    connected = joinSavedWifi(20000);
  }

  if (!connected) {
    if (needPortal || !haveSavedWifi) {
      Serial.println("[wifi] not connected (setup timed out), restarting");
      delay(500);
      ESP.restart();
    }
    Serial.println("[wifi] couldn't join the saved network; running anyway and retrying in the background");
    WiFi.mode(WIFI_STA);
    applyWifiTxPower();
    WiFi.setAutoReconnect(true);
    WiFi.begin();  // saved credentials
    return;
  }
  WiFi.setAutoReconnect(true);
  applyWifiTxPower();
  Serial.printf("[wifi] connected, ip=%s, rssi=%d dBm\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
}

// Hold BOOT for 3 s while running to change Wi-Fi, the Spoolman address or location.
// (Don't hold it while plugging in: that puts the ESP32-C3 in flashing mode.)
void checkConfigButton() {
  static uint32_t pressedSince = 0;
  if (digitalRead(kBootButtonPin) == LOW) {
    if (pressedSince == 0) {
      pressedSince = millis();
    } else if (millis() - pressedSince >= kConfigButtonHoldMs) {
      Serial.println("[config] BOOT held, opening setup portal");
      runWifiSetup(true);
      ESP.restart();
    }
  } else {
    pressedSince = 0;
  }
}

// ---------------------------------------------------------------- Spoolman

enum class Lookup { Found, NotFound, Error };

struct SpoolMatch {
  int id = -1;
  String location;
  String extraJson;   // the spool's Spoolman "extra" fields, kept whole for safe updates
};

String uidToHex(const uint8_t* uid, uint8_t len) {
  String out;
  char part[3];
  for (uint8_t i = 0; i < len; ++i) {
    snprintf(part, sizeof(part), "%02X", uid[i]);
    out += part;
  }
  return out;
}

// card_uids is stored JSON-encoded ("\"AABB,CCDD\""); accept both encoded and raw forms.
bool uidListContains(String list, const String& uid) {
  list.replace("\\", "");
  list.replace("\"", "");
  list.toUpperCase();
  int start = 0;
  while (true) {
    const int comma = list.indexOf(',', start);
    String item = list.substring(start, comma < 0 ? list.length() : comma);
    item.replace(":", "");
    item.replace(" ", "");
    item.trim();
    if (item.length() > 0 && item == uid) {
      return true;
    }
    if (comma < 0) {
      return false;
    }
    start = comma + 1;
  }
}

// Streams the spool list one spool at a time so it fits in RAM with any inventory size.
Lookup findSpoolByUid(const String& uid, SpoolMatch& match) {
  HTTPClient http;
  http.useHTTP10(true);  // no chunked encoding, so the body can be parsed as a stream
  http.setTimeout(kHttpTimeoutMs);

  const String url = settings.spoolmanUrl + "/api/v1/spool?limit=1000";
  if (!http.begin(url)) {
    Serial.printf("[spoolman] bad URL: %s\n", url.c_str());
    return Lookup::Error;
  }
  const int code = http.GET();
  if (code != 200) {
    Serial.printf("[spoolman] GET %s failed: %d %s\n", url.c_str(), code,
                  code < 0 ? http.errorToString(code).c_str() : "");
    http.end();
    return Lookup::Error;
  }

  WiFiClient& stream = http.getStream();

  StaticJsonDocument<128> filter;
  filter["id"] = true;
  filter["location"] = true;
  filter["extra"] = true;

  Lookup result = Lookup::NotFound;
  if (!stream.find("[")) {
    Serial.println("[spoolman] unexpected response (no spool list)");
    http.end();
    return Lookup::Error;
  }

  // Skip whitespace and handle an empty list.
  while (stream.available() && isspace(stream.peek())) {
    stream.read();
  }
  if (stream.peek() == ']') {
    http.end();
    return Lookup::NotFound;
  }

  StaticJsonDocument<2048> doc;
  do {
    const DeserializationError err =
        deserializeJson(doc, stream, DeserializationOption::Filter(filter));
    if (err) {
      Serial.printf("[spoolman] JSON parse error: %s\n", err.c_str());
      result = Lookup::Error;
      break;
    }
    const char* uids = doc["extra"]["card_uids"] | "";
    if (uids[0] != '\0' && uidListContains(String(uids), uid)) {
      match.id = doc["id"] | -1;
      match.location = String(doc["location"] | "");
      serializeJson(doc["extra"], match.extraJson);
      result = match.id >= 0 ? Lookup::Found : Lookup::Error;
      break;
    }
  } while (stream.findUntil(",", "]"));

  http.end();
  return result;
}

Lookup getSpoolById(long spoolId, SpoolMatch& match) {
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(kHttpTimeoutMs);
  const String url = settings.spoolmanUrl + "/api/v1/spool/" + String(spoolId);
  if (!http.begin(url)) {
    return Lookup::Error;
  }
  const int code = http.GET();
  if (code == 404) {
    http.end();
    return Lookup::NotFound;
  }
  if (code != 200) {
    Serial.printf("[spoolman] GET %s failed: %d %s\n", url.c_str(), code,
                  code < 0 ? http.errorToString(code).c_str() : "");
    http.end();
    return Lookup::Error;
  }

  StaticJsonDocument<96> filter;
  filter["id"] = true;
  filter["location"] = true;
  filter["extra"] = true;
  StaticJsonDocument<2048> doc;
  const DeserializationError err =
      deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  if (err) {
    Serial.printf("[spoolman] JSON parse error: %s\n", err.c_str());
    return Lookup::Error;
  }
  match.id = doc["id"] | -1;
  match.location = String(doc["location"] | "");
  serializeJson(doc["extra"], match.extraJson);
  return match.id >= 0 ? Lookup::Found : Lookup::Error;
}

// ---------------------------------------------------------------- spool ID written on the tag

String bytesToText(const uint8_t* data, size_t len) {
  String out;
  out.reserve(len);
  for (size_t i = 0; i < len; ++i) {
    const char c = static_cast<char>(data[i]);
    out += (c >= 32 && c < 127) ? c : ' ';
  }
  return out;
}

long digitsAt(const String& s, int i) {
  long value = 0;
  int count = 0;
  while (i < static_cast<int>(s.length()) && isdigit(static_cast<unsigned char>(s[i])) && count < 9) {
    value = value * 10 + (s[i] - '0');
    ++i;
    ++count;
  }
  return count > 0 ? value : -1;
}

// Accepts: "web+spoolman:s-4" (Spoolman label format), ".../spool/show/4", "spool_id": 4 in JSON,
// or text that is just the number ("4", "spool:4", "spool 4", "#4").
long extractSpoolId(String text) {
  text.trim();
  String lower = text;
  lower.toLowerCase();
  int i;
  if ((i = lower.indexOf("spoolman:s-")) >= 0) {
    return digitsAt(text, i + 11);
  }
  if ((i = lower.indexOf("/spool/show/")) >= 0) {
    return digitsAt(text, i + 12);
  }
  if ((i = lower.indexOf("\"spool_id\"")) >= 0) {
    i += 10;
    while (i < static_cast<int>(text.length()) &&
           (text[i] == ' ' || text[i] == ':' || text[i] == '"')) {
      ++i;
    }
    return digitsAt(text, i);
  }

  static const char* prefixes[] = {"spoolman:", "spool:", "spool #", "spool", "#"};
  for (const char* prefix : prefixes) {
    if (lower.startsWith(prefix)) {
      text = text.substring(strlen(prefix));
      text.trim();
      break;
    }
  }
  if (text.length() == 0 || text.length() > 9) {
    return -1;
  }
  for (size_t k = 0; k < text.length(); ++k) {
    if (!isdigit(static_cast<unsigned char>(text[k]))) {
      return -1;
    }
  }
  return digitsAt(text, 0);
}

// Walks the NDEF records and returns the first spool ID found, or -1.
long spoolIdFromNdef(const uint8_t* msg, int len) {
  int p = 0;
  while (p < len) {
    const uint8_t header = msg[p++];
    const bool messageEnd = header & 0x40;
    const bool shortRecord = header & 0x10;
    const bool hasIdLength = header & 0x08;
    const uint8_t tnf = header & 0x07;

    if (p >= len) break;
    const uint8_t typeLen = msg[p++];
    uint32_t payloadLen = 0;
    if (shortRecord) {
      if (p >= len) break;
      payloadLen = msg[p++];
    } else {
      if (p + 4 > len) break;
      payloadLen = (static_cast<uint32_t>(msg[p]) << 24) | (static_cast<uint32_t>(msg[p + 1]) << 16) |
                   (static_cast<uint32_t>(msg[p + 2]) << 8) | msg[p + 3];
      p += 4;
    }
    uint8_t idLen = 0;
    if (hasIdLength) {
      if (p >= len) break;
      idLen = msg[p++];
    }
    if (static_cast<uint32_t>(p) + typeLen + idLen + payloadLen > static_cast<uint32_t>(len)) break;

    const String type = bytesToText(msg + p, typeLen);
    p += typeLen + idLen;
    const uint8_t* payload = msg + p;
    p += payloadLen;

    String text;
    if (tnf == 0x01 && type == "T" && payloadLen > 0) {  // Text record: skip status + language code
      const uint8_t langLen = payload[0] & 0x3F;
      if (1u + langLen <= payloadLen) {
        text = bytesToText(payload + 1 + langLen, payloadLen - 1 - langLen);
      }
    } else if (tnf == 0x01 && type == "U" && payloadLen > 0) {  // URI record: skip prefix code
      text = bytesToText(payload + 1, payloadLen - 1);
    } else {
      text = bytesToText(payload, payloadLen);
    }

    long id = extractSpoolId(text);
    if (id <= 0 && tnf == 0x03) {  // absolute-URI record keeps the URI in the type field
      id = extractSpoolId(type);
    }
    if (id > 0) {
      return id;
    }
    if (messageEnd) break;
  }
  return -1;
}

bool setSpoolLocation(int spoolId) {
  HTTPClient http;
  http.setTimeout(kHttpTimeoutMs);
  const String url = settings.spoolmanUrl + "/api/v1/spool/" + String(spoolId);
  if (!http.begin(url)) {
    return false;
  }
  http.addHeader("Content-Type", "application/json");

  StaticJsonDocument<128> body;
  body["location"] = settings.location;
  String payload;
  serializeJson(body, payload);

  const int code = http.sendRequest("PATCH", payload);
  if (code != 200) {
    Serial.printf("[spoolman] PATCH %s failed: %d %s\n", url.c_str(), code,
                  code > 0 ? http.getString().c_str() : http.errorToString(code).c_str());
  }
  http.end();
  return code == 200;
}

// ---------------------------------------------------------------- Snapmaker U1 toolhead

// paxx12's SpoolLink finds a toolhead's spool by the card UID it receives, looked up in Spoolman's
// card_uids field. Tags from the same batch can share a real UID, so each spool gets its own
// stand-in UID instead: "SL" + 0x00 + the spool ID as 4 bytes (7 bytes, the length of an NTAG UID).
void spoolUidBytes(long spoolId, uint8_t out[7]) {
  out[0] = 0x53;  // 'S'
  out[1] = 0x4C;  // 'L'
  out[2] = 0x00;
  out[3] = (spoolId >> 24) & 0xFF;
  out[4] = (spoolId >> 16) & 0xFF;
  out[5] = (spoolId >> 8) & 0xFF;
  out[6] = spoolId & 0xFF;
}

// Make sure the spool's card_uids lists its stand-in UID, keeping every other extra field as-is.
bool ensureSpoolUid(const SpoolMatch& match, const String& spoolUid) {
  DynamicJsonDocument extra(2048);
  if (match.extraJson.length() > 0 && deserializeJson(extra, match.extraJson)) {
    Serial.println("[spoolman] couldn't read the spool's extra fields");
    return false;
  }
  if (extra.isNull()) {
    extra.to<JsonObject>();
  }
  String list = String(extra["card_uids"] | "");
  list.replace("\\", "");
  list.replace("\"", "");
  list.trim();
  if (uidListContains(list, spoolUid)) {
    return true;  // already linked
  }
  list = list.length() > 0 ? list + "," + spoolUid : spoolUid;
  extra["card_uids"] = "\"" + list + "\"";  // Spoolman stores extra values JSON-encoded

  DynamicJsonDocument body(2304);
  body["extra"] = extra.as<JsonObject>();
  String payload;
  serializeJson(body, payload);

  HTTPClient http;
  http.setTimeout(kHttpTimeoutMs);
  const String url = settings.spoolmanUrl + "/api/v1/spool/" + String(match.id);
  if (!http.begin(url)) {
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  const int code = http.sendRequest("PATCH", payload);
  if (code != 200) {
    Serial.printf("[spoolman] linking UID %s to spool #%d failed: %d %s\n", spoolUid.c_str(), match.id, code,
                  code > 0 ? http.getString().c_str() : http.errorToString(code).c_str());
  } else {
    Serial.printf("[spoolman] linked UID %s to spool #%d for SpoolLink\n", spoolUid.c_str(), match.id);
  }
  http.end();
  return code == 200;
}

// Tell the U1 that this toolhead now holds the spool (same call the drybox reader makes).
bool sendToToolhead(const uint8_t uidBytes[7]) {
  StaticJsonDocument<256> body;
  body["channel"] = settings.toolhead - 1;  // the printer counts toolheads from 0
  JsonObject info = body.createNestedObject("info");
  JsonArray uidArray = info.createNestedArray("CARD_UID");
  for (int i = 0; i < 7; ++i) {
    uidArray.add(uidBytes[i]);
  }
  info["CARD_TYPE"] = "NTAG";
  String payload;
  serializeJson(body, payload);

  HTTPClient http;
  http.setTimeout(kHttpTimeoutMs);
  const String url = settings.printerUrl + "/printer/filament_detect/set";
  if (!http.begin(url)) {
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  const int code = http.POST(payload);
  if (code != 200) {
    Serial.printf("[printer] POST %s failed: %d %s\n", url.c_str(), code,
                  code > 0 ? http.getString().c_str() : http.errorToString(code).c_str());
  } else {
    Serial.printf("[printer] toolhead %u updated: %s\n", settings.toolhead, payload.c_str());
  }
  http.end();
  return code == 200;
}

// Does the work for one spool: location move and/or toolhead load. Returns false if any step
// failed (Spoolman or the printer didn't answer).
bool applySpool(const SpoolMatch& match) {
  bool ok = true;

  if (settings.location.length() > 0) {
    if (match.location == settings.location) {
      Serial.printf("[spoolman] spool #%d is already in \"%s\"\n", match.id, settings.location.c_str());
    } else if (setSpoolLocation(match.id)) {
      Serial.printf("[spoolman] spool #%d moved: \"%s\" -> \"%s\"\n", match.id,
                    match.location.c_str(), settings.location.c_str());
    } else {
      ok = false;
    }
  }

  if (toolheadMode()) {
    uint8_t uidBytes[7];
    spoolUidBytes(match.id, uidBytes);
    const String spoolUid = uidToHex(uidBytes, sizeof(uidBytes));
    // Link first so SpoolLink can resolve the UID the moment the printer receives it.
    if (!ensureSpoolUid(match, spoolUid) || !sendToToolhead(uidBytes)) {
      ok = false;
    }
  }
  return ok;
}

// ---------------------------------------------------------------- retry queue
// If Spoolman or the printer doesn't answer, the last tap is kept and retried every 10 s for up
// to 60 s. Only the newest tap is kept: a new tap replaces it.

constexpr uint32_t kRetryWindowMs = 60000;
constexpr uint32_t kRetryEveryMs = 10000;

long pendingSpoolId = 0;
uint32_t pendingSince = 0;
uint32_t pendingLastTry = 0;

void queueRetry(long spoolId) {
  if (pendingSpoolId != 0 && pendingSpoolId != spoolId) {
    Serial.printf("[retry] replacing queued spool #%ld with #%ld\n", pendingSpoolId, spoolId);
  }
  pendingSpoolId = spoolId;
  pendingSince = millis();
  pendingLastTry = millis();
  Serial.printf("[retry] spool #%ld queued, will retry for %lu s\n", spoolId,
                static_cast<unsigned long>(kRetryWindowMs / 1000));
}

void serviceRetry() {
  if (pendingSpoolId == 0) {
    return;
  }
  const uint32_t now = millis();
  if (now - pendingSince > kRetryWindowMs) {
    Serial.printf("[retry] gave up on spool #%ld after %lu s - tap it again\n", pendingSpoolId,
                  static_cast<unsigned long>(kRetryWindowMs / 1000));
    pendingSpoolId = 0;
    return;
  }
  if (now - pendingLastTry < kRetryEveryMs || WiFi.status() != WL_CONNECTED) {
    return;
  }
  pendingLastTry = now;
  Serial.printf("[retry] trying spool #%ld again\n", pendingSpoolId);

  SpoolMatch match;
  const Lookup result = getSpoolById(pendingSpoolId, match);
  if (result == Lookup::Error) {
    return;  // still can't reach Spoolman, try again later
  }
  if (result == Lookup::NotFound) {
    Serial.printf("[retry] spool #%ld no longer exists, dropping it\n", pendingSpoolId);
    pendingSpoolId = 0;
    return;
  }
  if (applySpool(match)) {
    Serial.printf("[retry] spool #%ld went through\n", pendingSpoolId);
    pendingSpoolId = 0;
    signalMoved();  // the tap failed earlier, so confirm it now with the success sound
  }
}

void handleTag(const String& uid, long taggedSpoolId) {
  if (taggedSpoolId > 0) {
    Serial.printf("[tag] UID=%s spool ID on tag=%ld\n", uid.c_str(), taggedSpoolId);
  } else {
    Serial.printf("[tag] UID=%s (no spool ID on tag, matching by UID)\n", uid.c_str());
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[tag] no Wi-Fi right now");
    signalError();
    if (taggedSpoolId > 0) {
      queueRetry(taggedSpoolId);
    }
    return;
  }

  signalWorking();
  SpoolMatch match;
  const Lookup result =
      taggedSpoolId > 0 ? getSpoolById(taggedSpoolId, match) : findSpoolByUid(uid, match);

  if (result == Lookup::Error) {
    signalError();
    if (taggedSpoolId > 0) {
      queueRetry(taggedSpoolId);
    }
    return;
  }
  if (result == Lookup::NotFound) {
    if (taggedSpoolId > 0) {
      Serial.printf("[tag] tag says spool #%ld but Spoolman has no such spool\n", taggedSpoolId);
    } else {
      Serial.printf("[tag] no spool ID on the tag and no spool has card UID %s\n", uid.c_str());
    }
    signalUnknownTag();
    return;
  }

  if (applySpool(match)) {
    // A newer tap went through, so drop any older one still waiting: retrying it later would
    // put the wrong spool back on the toolhead.
    if (pendingSpoolId != 0 && pendingSpoolId != match.id) {
      Serial.printf("[retry] dropping queued spool #%ld, newer tap went through\n", pendingSpoolId);
    }
    pendingSpoolId = 0;
    signalMoved();
  } else {
    signalError();
    queueRetry(match.id);
  }
}

// ---------------------------------------------------------------- connection heartbeat
// Every 60 s the reader checks it can reach what it talks to: Spoolman always, and the U1 too
// in toolhead mode. If everything answers, the LED blinks 3 times quickly. No blink means
// something is unreachable (the log says which).

constexpr uint32_t kHeartbeatEveryMs = 60000;
constexpr uint32_t kFirstHeartbeatMs = 5000;
constexpr uint16_t kHeartbeatTimeoutMs = 2500;

bool urlAnswers(const String& url) {
  HTTPClient http;
  http.setTimeout(kHeartbeatTimeoutMs);
  http.setConnectTimeout(kHeartbeatTimeoutMs);
  if (!http.begin(url)) {
    return false;
  }
  const int code = http.GET();
  http.end();
  if (code != 200) {
    Serial.printf("[heartbeat] %s did not answer: %d %s\n", url.c_str(), code,
                  code < 0 ? HTTPClient::errorToString(code).c_str() : "");
  }
  return code == 200;
}

void serviceHeartbeat() {
  static uint32_t nextCheck = kFirstHeartbeatMs;
  static int lastState = -1;  // -1 unknown, 0 something offline, 1 all online
  if (static_cast<int32_t>(millis() - nextCheck) < 0) {
    return;
  }
  nextCheck = millis() + kHeartbeatEveryMs;
  if (WiFi.status() != WL_CONNECTED) {
    return;  // the LED is already solid on for "no Wi-Fi"
  }

  bool online = urlAnswers(settings.spoolmanUrl + "/api/v1/info");
  if (online && toolheadMode()) {
    online = urlAnswers(settings.printerUrl + "/server/info");
  }

  if (online != (lastState == 1)) {
    Serial.printf("[heartbeat] %s\n", online ? (toolheadMode() ? "Spoolman and U1 online" : "Spoolman online")
                                             : "connection problem - no heartbeat blink until it's back");
  }
  lastState = online ? 1 : 0;
  if (online) {
    ledBlink(3, 60, 90, 0, 0, 60);
    ledIdle();
  }
}

// ---------------------------------------------------------------- restart diagnostics

const char* resetReasonName(int reason) {
  switch (reason) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_SW: return "restart by firmware";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog (froze)";
    case ESP_RST_BROWNOUT: return "power dip (brownout)";
    case ESP_RST_DEEPSLEEP: return "wake from sleep";
    case ESP_RST_EXT: return "reset button";
    default: return "unknown";
  }
}

// Remembers why the reader restarted, so a reader that misbehaves on a charger can be plugged
// into a computer afterwards and still show what happened while it was on the charger.
void logResetReason() {
  const int now = static_cast<int>(esp_reset_reason());
  prefs.begin("spoolloc", false);
  const int previous = prefs.getUChar("rst", 0);
  uint16_t brownouts = prefs.getUShort("bo", 0);
  uint16_t crashes = prefs.getUShort("crash", 0);
  if (now == ESP_RST_BROWNOUT) ++brownouts;
  if (now == ESP_RST_PANIC || now == ESP_RST_INT_WDT || now == ESP_RST_TASK_WDT || now == ESP_RST_WDT) ++crashes;
  prefs.putUChar("rst", static_cast<uint8_t>(now));
  prefs.putUShort("bo", brownouts);
  prefs.putUShort("crash", crashes);
  prefs.end();
  Serial.printf("[boot] started by: %s | previous start: %s | power dips so far: %u | crashes so far: %u\n",
                resetReasonName(now), resetReasonName(previous), brownouts, crashes);
}

// ---------------------------------------------------------------- main

void setup() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT && ARDUINO_USB_MODE
  // The log goes out over the USB-C port. With no computer reading it (a phone charger or USB
  // power brick), each print would otherwise wait for a host that never comes and stall the
  // reader. Drop log output immediately instead when nobody is listening.
  Serial.setTxTimeoutMs(0);
#endif
  delay(500);
  Serial.println("\n[boot] Spool Locator");
  logResetReason();

  ledInit();
  buzzerInit();
  pinMode(kBootButtonPin, INPUT_PULLUP);

  loadSettings();
  installWifiLogger();

  // Start the PN532 right after power-up, before Wi-Fi, the same order as the drybox reader
  // firmware that works on this hardware. Waiting until after the Wi-Fi setup left it silent.
  pn532Ready = nfc.begin();
  if (!pn532Ready) {
    Serial.println("[pn532] not found - check wiring and that the switches are set to HSU/UART");
  }

  runWifiSetup(false);
  Serial.printf("[config] spoolman=%s location=\"%s\" buzzer=%s\n", settings.spoolmanUrl.c_str(),
                settings.location.c_str(), settings.buzzer ? "on" : "off");
  if (toolheadMode()) {
    Serial.printf("[config] toolhead reader: U1 %s, toolhead %u\n", settings.printerUrl.c_str(), settings.toolhead);
  }

  ledIdle();
}

// If Wi-Fi has been down for 30 s, nudge it to reconnect (the radio's own auto-reconnect
// sometimes gives up after a router restart).
void checkWifi() {
  static uint32_t downSince = 0;
  static bool wasConnected = true;
  if (WiFi.status() == WL_CONNECTED) {
    if (!wasConnected) {
      applyWifiTxPower();
      Serial.printf("[wifi] reconnected, ip=%s, rssi=%d dBm\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    }
    wasConnected = true;
    downSince = 0;
    return;
  }
  if (wasConnected) {
    Serial.println("[wifi] connection lost");
    wasConnected = false;
  }
  if (downSince == 0) {
    downSince = millis();
  } else if (millis() - downSince > 30000) {
    Serial.println("[wifi] still offline, reconnecting");
    WiFi.reconnect();
    downSince = millis();
  }
}

void loop() {
  checkConfigButton();
  checkWifi();
  serviceHeartbeat();
  serviceRetry();

  if (!pn532Ready) {
    static uint32_t lastTry = 0;
    if (millis() - lastTry > 5000) {
      lastTry = millis();
      pn532Ready = nfc.begin(3);  // short retry so the button and Wi-Fi stay responsive
    }
    signalError(false);  // LED only: don't beep every second while the reader is missing
    return;
  }

  uint8_t uid[10];
  uint8_t uidLen = 0;
  const bool gotTag = nfc.readPassiveTargetId(uid, uidLen);

  // If the PN532 stops answering (for example after a power dip resets it), start it again.
  static uint8_t silentPolls = 0;
  if (nfc.lastPollFailed()) {
    if (++silentPolls >= 10) {
      Serial.println("[pn532] stopped answering, restarting it");
      silentPolls = 0;
      pn532Ready = nfc.begin(3);
      return;
    }
  } else {
    silentPolls = 0;
  }

  if (gotTag) {
    missCount = 0;
    const String hex = uidToHex(uid, uidLen);
    // A tag is handled once per tap. One left sitting on the reader isn't sent again until it's
    // lifted off (missed for a few polls) and tapped again.
    const bool sameTagStillThere = hex == lastUid;
    if (!sameTagStillThere) {
      static uint8_t ndef[512];
      const int ndefLen = nfc.readNdefMessage(ndef, sizeof(ndef));
      if (ndefLen == Pn532Hsu::kNdefReadError) {
        // Tag moved away mid-read: try again on the next poll instead of guessing by UID.
        Serial.println("[tag] couldn't read tag contents, hold it still");
      } else {
        const long spoolId = ndefLen > 0 ? spoolIdFromNdef(ndef, ndefLen) : -1;
        handleTag(hex, spoolId);
        lastUid = hex;
      }
    }
  } else if (missCount < kRemovedAfterMisses) {
    if (++missCount >= kRemovedAfterMisses) {
      lastUid = "";  // tag removed; tapping it again will act again
    }
  }

  ledIdle();
  delay(100);
}
