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

#include "pn532_hsu.h"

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

constexpr uint8_t kRemovedAfterMisses = 3;      // empty polls before a tag counts as removed
constexpr uint32_t kSameTagRetryMs = 60000;     // re-send a tag left on the reader after this long
constexpr uint32_t kConfigButtonHoldMs = 3000;  // hold BOOT this long to open the setup portal
constexpr uint16_t kHttpTimeoutMs = 8000;

// ---------------------------------------------------------------- settings

struct Settings {
  String spoolmanUrl;  // e.g. http://10.10.10.20:7912
  String location;     // e.g. Drybox 1
};

Settings settings;
Preferences prefs;
Pn532Hsu nfc(Serial1, kPn532RxPin, kPn532TxPin);
bool pn532Ready = false;

String lastUid;
uint32_t lastUidHandledMs = 0;
uint8_t missCount = 0;

String normalizeUrl(String url) {
  url.trim();
  while (url.endsWith("/")) {
    url.remove(url.length() - 1);
  }
  if (url.length() > 0 && !url.startsWith("http://") && !url.startsWith("https://")) {
    url = "http://" + url;
  }
  return url;
}

void loadSettings() {
  prefs.begin("spoolloc", true);
  settings.spoolmanUrl = prefs.getString("url", "");
  settings.location = prefs.getString("loc", "");
  prefs.end();
}

void saveSettings() {
  prefs.begin("spoolloc", false);
  prefs.putString("url", settings.spoolmanUrl);
  prefs.putString("loc", settings.location);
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

void signalWorking() { ledSet(0, 0, 40); }                          // blue / on
void signalMoved() { ledBlink(2, 150, 150, 0, 80, 0); }             // 2 blinks, green
void signalUnknownTag() { ledBlink(4, 80, 80, 80, 60, 0); }         // 4 fast blinks, yellow
void signalError() { ledBlink(1, 1000, 200, 80, 0, 0); }            // 1 long blink, red

// ---------------------------------------------------------------- Wi-Fi + setup portal

// Shows the setup portal when needed (or when forced) and saves the two settings.
void runWifiSetup(bool forcePortal) {
  WiFiManager wm;

  char urlBuf[100];
  char locBuf[50];
  strlcpy(urlBuf, settings.spoolmanUrl.c_str(), sizeof(urlBuf));
  strlcpy(locBuf, settings.location.c_str(), sizeof(locBuf));

  WiFiManagerParameter urlParam("spoolman_url", "Spoolman URL (e.g. http://10.10.10.20:7912)",
                                urlBuf, sizeof(urlBuf) - 1);
  WiFiManagerParameter locParam("location", "Location for this reader (e.g. Drybox 1)",
                                locBuf, sizeof(locBuf) - 1);
  wm.addParameter(&urlParam);
  wm.addParameter(&locParam);
  wm.setConfigPortalTimeout(300);

  const String ap = apName();
  const bool needPortal =
      forcePortal || settings.spoolmanUrl.isEmpty() || settings.location.isEmpty();

  ledSet(40, 0, 0);
  Serial.printf("[wifi] %s (setup network: %s)\n",
                needPortal ? "opening setup portal" : "connecting", ap.c_str());

  const bool connected = needPortal ? wm.startConfigPortal(ap.c_str()) : wm.autoConnect(ap.c_str());

  const String newUrl = normalizeUrl(urlParam.getValue());
  String newLoc = locParam.getValue();
  newLoc.trim();
  if (newUrl != settings.spoolmanUrl || newLoc != settings.location) {
    settings.spoolmanUrl = newUrl;
    settings.location = newLoc;
    saveSettings();
    Serial.println("[config] settings saved");
  }

  if (!connected) {
    Serial.println("[wifi] not connected (portal timed out), restarting");
    delay(500);
    ESP.restart();
  }
  Serial.printf("[wifi] connected, ip=%s\n", WiFi.localIP().toString().c_str());
}

// Hold BOOT for 3 s while running to change Wi-Fi, Spoolman URL or location.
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
  filter["extra"]["card_uids"] = true;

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

  StaticJsonDocument<768> doc;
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
      result = match.id >= 0 ? Lookup::Found : Lookup::Error;
      break;
    }
  } while (stream.findUntil(",", "]"));

  http.end();
  return result;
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

void handleTag(const String& uid) {
  Serial.printf("[tag] UID=%s\n", uid.c_str());
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[tag] no Wi-Fi, ignoring");
    signalError();
    return;
  }

  signalWorking();
  SpoolMatch match;
  const Lookup result = findSpoolByUid(uid, match);

  if (result == Lookup::Error) {
    signalError();
    return;
  }
  if (result == Lookup::NotFound) {
    Serial.printf("[tag] no spool in Spoolman has card UID %s (add it to the spool's Card UIDs field)\n",
                  uid.c_str());
    signalUnknownTag();
    return;
  }

  if (match.location == settings.location) {
    Serial.printf("[spoolman] spool #%d is already in \"%s\"\n", match.id, settings.location.c_str());
    signalMoved();
    return;
  }

  if (setSpoolLocation(match.id)) {
    Serial.printf("[spoolman] spool #%d moved: \"%s\" -> \"%s\"\n", match.id,
                  match.location.c_str(), settings.location.c_str());
    signalMoved();
  } else {
    signalError();
  }
}

// ---------------------------------------------------------------- main

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n[boot] Spool Locator");

  ledInit();
  pinMode(kBootButtonPin, INPUT_PULLUP);

  loadSettings();
  runWifiSetup(false);
  Serial.printf("[config] spoolman=%s location=\"%s\"\n", settings.spoolmanUrl.c_str(),
                settings.location.c_str());

  pn532Ready = nfc.begin();
  if (!pn532Ready) {
    Serial.println("[pn532] not found - check wiring and that the switches are set to HSU/UART");
  }
  ledIdle();
}

void loop() {
  checkConfigButton();

  if (!pn532Ready) {
    static uint32_t lastTry = 0;
    if (millis() - lastTry > 5000) {
      lastTry = millis();
      pn532Ready = nfc.begin();
    }
    signalError();
    return;
  }

  uint8_t uid[10];
  uint8_t uidLen = 0;
  if (nfc.readPassiveTargetId(uid, uidLen)) {
    missCount = 0;
    const String hex = uidToHex(uid, uidLen);
    const bool sameTagStillThere = hex == lastUid && millis() - lastUidHandledMs < kSameTagRetryMs;
    if (!sameTagStillThere) {
      handleTag(hex);
      lastUid = hex;
      lastUidHandledMs = millis();
    }
  } else if (missCount < kRemovedAfterMisses) {
    if (++missCount >= kRemovedAfterMisses) {
      lastUid = "";  // tag removed; tapping it again will act again
    }
  }

  ledIdle();
  delay(100);
}
