#include <Arduino.h>
#include <Wire.h>
#include <RTClib.h>
#if defined(ESP8266)
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <EEPROM.h>
#include <SoftwareSerial.h>
#include <umm_malloc/umm_heap_select.h>
#else
#include <WiFi.h>
#include <HTTPClient.h>
#include <Preferences.h>
#endif
#include <WiFiClientSecure.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <Adafruit_Fingerprint.h>
#include <sys/time.h>
#include <errno.h>
#include <vector>
#include <algorithm>
#include "config.h"
#include "board.h"
#include "display.h"

constexpr char FIRMWARE_VERSION[] = "0.7.2-dev";
constexpr uint32_t WIFI_ATTEMPT_MS = 20000;   // per network before trying the other one
constexpr uint32_t OFFICE_RETRY_MS = 300000;  // while on the fallback hotspot, retry office Wi-Fi
constexpr uint32_t SYNC_INTERVAL_MS = 10000;  // server check-in: Wi-Fi updates and enrollment requests
constexpr uint32_t ENROLL_WAIT_MS = 120000;   // first finger for a server-requested enrollment

#if defined(ESP8266)
// Preferences-style settings kept as JSON in the emulated EEPROM sector, separate from LittleFS.
class Settings {
  StaticJsonDocument<768> doc;
  void save() {
    String text; serializeJson(doc, text);
    if (text.length() > 1020) { Serial.println("{\"type\":\"status\",\"message\":\"Settings too large; not saved\"}"); return; }
    EEPROM.write(0, 'A'); EEPROM.write(1, 'T');
    for (size_t i = 0; i <= text.length(); ++i) EEPROM.write(2 + i, i < text.length() ? text[i] : 0);
    EEPROM.commit();
  }
  template <typename T> void put(const char *key, T value) { doc.garbageCollect(); doc[key] = value; save(); }
 public:
  void begin(const char *, bool) {
    EEPROM.begin(1024);
    if (EEPROM.read(0) != 'A' || EEPROM.read(1) != 'T') return;
    String text; for (int i = 2; i < 1024 && EEPROM.read(i); ++i) text += (char)EEPROM.read(i);
    deserializeJson(doc, text);
  }
  bool isKey(const char *key) { return doc.containsKey(key); }
  bool getBool(const char *key, bool fallback) { return doc[key] | fallback; }
  int32_t getInt(const char *key, int32_t fallback) { return doc[key] | fallback; }
  uint32_t getUInt(const char *key, uint32_t fallback) { return doc[key] | fallback; }
  String getString(const char *key, const String &fallback) { return doc.containsKey(key) ? doc[key].as<String>() : fallback; }
  void putBool(const char *key, bool value) { put(key, value); }
  void putInt(const char *key, int32_t value) { put(key, value); }
  void putUInt(const char *key, uint32_t value) { put(key, value); }
  void putString(const char *key, const String &value) { put(key, value); }
};
SoftwareSerial sensorSerial(SENSOR_RX, SENSOR_TX);
WiFiEventHandler disconnectHandler;  // must stay alive to keep receiving events
uint32_t randomWord() { return ESP.random(); }
#else
using Settings = Preferences;
HardwareSerial sensorSerial(2);
uint32_t randomWord() { return esp_random(); }
#endif
Settings settings;
Adafruit_Fingerprint finger(&sensorSerial);
// Kept for the whole run so HTTPS keep-alive avoids a TLS handshake on every request.
WiFiClientSecure tls;
HTTPClient http;
bool displayReady = false, sensorReady = false, storageReady = false;
std::vector<String> pending;
String serialLine;
uint32_t lastSend = 0, lastScan = 0, lastMatch = 0, lastSync = 0, lastResult = 0;
uint16_t lastFinger = 0;
bool requireRemoval = false;
RTC_DS3231 rtc;
bool rtcReady = false;
int touchActive = -1;  // level of the R307 touch wire while a finger is present; -1 = no wire, poll the sensor

// Office Wi-Fi comes from the server and is stored in flash; the fallback hotspot is built in.
enum NetTarget : uint8_t { NET_OFFICE, NET_FALLBACK };
NetTarget netTarget = NET_FALLBACK;
bool netUp = false, serverOk = false;
uint32_t netSince = 0, wifiVersion = 0;
String officeSsid, officePass, officeError;
volatile uint8_t disconnectReason = 0;
int resultId = 0;  // enrollment result waiting to be reported; persisted across resets

// Office-local HH:MM for the screen only; scans are stored and sent in UTC.
String clockText() {
  time_t now = time(nullptr);
  if (now < 1700000000) return "--:--";
  now += DISPLAY_UTC_OFFSET;
  struct tm local; gmtime_r(&now, &local);
  char text[6]; strftime(text, sizeof(text), "%H:%M", &local);
  return text;
}
String networkName() {
  if (!USE_WIFI) return "USB";
  if (!netUp) return "OFFLINE";
  return netTarget == NET_OFFICE ? "OFFICE" : "HOTSPOT";
}
String dateText() {
  time_t now = time(nullptr);
  if (now < 1700000000) return "";
  now += DISPLAY_UTC_OFFSET;
  struct tm local; gmtime_r(&now, &local);
  char text[16]; strftime(text, sizeof(text), "%a, %d %b", &local);
  String result = text;
  result.replace(", 0", ", ");
  return result;
}
// What the display shows now, so network, clock and queue changes can redraw it.
View currentView = View::Idle;
String currentTitle, currentLine1, currentLine2;
uint32_t viewUntil = 0;  // 0 = stay until replaced
bool enrollView = false;
int enrollStep = 1;
ScreenStatus screenStatus() {
  ScreenStatus s;
  s.clock = clockText(); s.date = dateText(); s.online = !USE_WIFI || netUp; s.serverOk = serverOk; s.pending = pending.size();
  return s;
}
// Buzzer: a pattern is alternating on/off times in ms. Blocking but short (at most 0.4 s).
// The main board's MLT-8530 is a passive transducer, so the ESP32 plays a square-wave tone.
// An active buzzer (the prototype's TMB12A05) also sounds with the tone. BUZZER_TONE_HZ 0 = plain on/off.
#ifndef BUZZER_TONE_HZ
#define BUZZER_TONE_HZ 2700
#endif
#if !defined(ESP8266)
constexpr uint8_t BUZZER_LEDC_CHANNEL = 4;
#endif
bool buzzerOn = true;
void buzzerSet(bool on) {
#if !defined(ESP8266)
  if (BUZZER_TONE_HZ > 0) { ledcWriteTone(BUZZER_LEDC_CHANNEL, on ? BUZZER_TONE_HZ : 0); return; }
#endif
  digitalWrite(BUZZER_PIN, on ? HIGH : LOW);
}
void beep(std::initializer_list<uint16_t> pattern) {
  if (BUZZER_PIN < 0 || !buzzerOn) return;
  bool on = true;
  for (uint16_t ms : pattern) { buzzerSet(on); delay(ms); on = !on; }
  buzzerSet(false);
}
void beepFor(View view) {
  switch (view) {
    case View::Ok: case View::Info: beep({90}); break;         // verified, enrolled, already scanned
    case View::Warn: beep({70, 70, 70}); break;                // try again
    case View::Error: beep({400}); break;                      // not registered, not saved, faults
    default: break;
  }
}
// Main PCB: status LEDs follow the result on screen; power and case inputs are reported in STATUS.
void statusLeds(View view) {
#if defined(BOARD_MAIN)
  digitalWrite(LED_OK_PIN, view == View::Ok || view == View::Info ? HIGH : LOW);
  digitalWrite(LED_ERR_PIN, view == View::Error || view == View::Warn ? HIGH : LOW);
#else
  (void)view;
#endif
}
String boardStatus() {
#if defined(BOARD_MAIN)
  uint32_t battery = analogReadMilliVolts(BAT_SENSE_PIN) * 320UL / 220UL;
  uint32_t mains = analogReadMilliVolts(MAINS_SENSE_PIN) * 320UL / 220UL;
  return "; battery_mv=" + String(battery) + "; ext_5v_mv=" + String(mains) + "; ext_power=" + String(mains > 4000) +
         "; charging=" + String(digitalRead(CHRG_PIN) == LOW) + "; case=" + String(digitalRead(TAMPER_PIN) == LOW ? "closed" : "open") +
         "; rtc_int=" + String(digitalRead(RTC_INT_PIN) ? "high" : "low");
#else
  return "";
#endif
}
void boardBegin() {
#if defined(BOARD_MAIN)
  pinMode(TFT_BL_PIN, OUTPUT); digitalWrite(TFT_BL_PIN, LOW);  // backlight on
  pinMode(LED_OK_PIN, OUTPUT); digitalWrite(LED_OK_PIN, LOW);
  pinMode(LED_ERR_PIN, OUTPUT); digitalWrite(LED_ERR_PIN, LOW);
  for (int pin : {TAMPER_PIN, RTC_INT_PIN, CHRG_PIN}) pinMode(pin, INPUT);  // pulled up on the board
  analogSetPinAttenuation(BAT_SENSE_PIN, ADC_11db);
  analogSetPinAttenuation(MAINS_SENSE_PIN, ADC_11db);
#endif
}
void show(View view, const String &title = "", const String &line1 = "", const String &line2 = "", uint32_t holdMs = 3000) {
  currentView = view; currentTitle = title; currentLine1 = line1; currentLine2 = line2; enrollView = false;
  viewUntil = view == View::Idle || holdMs == 0 ? 0 : millis() + holdMs;
  if (displayReady) displayShow(view, title, line1, line2, screenStatus());
  statusLeds(view);
  beepFor(view);  // after drawing, so the screen does not wait for the sound
}
void showEnroll(const String &who, const String &prompt, int step) {
  enrollView = true; currentTitle = who; currentLine1 = prompt; enrollStep = step;
  statusLeds(View::Enroll);
  if (displayReady) displayEnroll(who, prompt, step, screenStatus());
}
void redraw() {
  if (!displayReady) return;
  if (enrollView) displayEnroll(currentTitle, currentLine1, enrollStep, screenStatus());
  else displayShow(currentView, currentTitle, currentLine1, currentLine2, screenStatus());
}
void logMessage(const String &message) {
  StaticJsonDocument<512> d; d["type"] = "status"; d["message"] = message;
  serializeJson(d, Serial); Serial.println();
}
String filePath(const String &id) { return "/events/" + id + ".json"; }
void acknowledge(const String &id) {
  if (pending.empty() || pending.front() != id) return;
  if (LittleFS.remove(filePath(id))) pending.erase(pending.begin());
  else logMessage("Cannot remove queued event; retrying safely");
}
void loadQueue() {
  LittleFS.mkdir("/events");
#if defined(ESP8266)
  Dir directory = LittleFS.openDir("/events");
  while (directory.next()) {
    String name = directory.fileName();
    if (name.endsWith(".json")) pending.push_back(name.substring(0, name.length() - 5));
  }
#else
  File directory = LittleFS.open("/events");
  for (File f = directory.openNextFile(); f; f = directory.openNextFile()) {
    String name = f.name();
    int slash = name.lastIndexOf('/'); if (slash >= 0) name = name.substring(slash + 1);
    if (name.endsWith(".json")) pending.push_back(name.substring(0, name.length() - 5));
    f.close();
  }
#endif
  std::sort(pending.begin(), pending.end());
}
// Write/close a temp file first, then rename. Never auto-format a failed filesystem.
// Returns "" on success, otherwise the failing step for diagnosis.
String writeAtomic(const String &path, const String &content) {
  errno = 0;
  if (LittleFS.exists("/pending.tmp") && !LittleFS.remove("/pending.tmp")) return "cannot remove stale temp file (errno " + String(errno) + ")";
  File f = LittleFS.open("/pending.tmp", "w");
  if (!f) return "cannot create temp file (errno " + String(errno) + ")";
  size_t written = f.print(content);
  f.flush(); f.close();
  if (written != content.length()) return "short write " + String(written) + "/" + String(content.length()) + " (errno " + String(errno) + ")";
  if (!LittleFS.rename("/pending.tmp", path)) return "rename to " + path + " failed (errno " + String(errno) + ")";
  return "";
}

// ---- Slot -> staff list from the server, saved in flash so names show without internet ----
struct Person { uint16_t slot; String code, name; bool active; };
std::vector<Person> people;
String rosterVersion;  // "" = never received or changed here: the server sends its list on the next sync
const Person *findPerson(uint16_t slot) {
  for (const Person &p : people) if (p.slot == slot) return &p;
  return nullptr;
}
void readPeople(JsonArrayConst list) {
  people.clear();
  for (JsonVariantConst row : list)
    people.push_back({uint16_t(row[0] | 0), String(row[1] | ""), String(row[2] | ""), (row[3] | 1) != 0});
}
void saveRoster() {
  if (!storageReady) return;
  DynamicJsonDocument d(1024 + people.size() * 192);
  d["version"] = rosterVersion;
  JsonArray list = d.createNestedArray("people");
  for (const Person &p : people) { JsonArray row = list.createNestedArray(); row.add(p.slot); row.add(p.code); row.add(p.name); row.add(p.active ? 1 : 0); }
  String text; serializeJson(d, text);
  String problem = writeAtomic("/roster.json", text);
  if (problem.length()) { LittleFS.remove("/roster.json"); problem = writeAtomic("/roster.json", text); }
  if (problem.length()) logMessage("Cannot save staff list: " + problem);
}
void loadRoster() {
  File f = LittleFS.open("/roster.json", "r");
  if (!f) { logMessage("No saved staff list yet; it comes from the server"); return; }
  DynamicJsonDocument d(f.size() * 2 + 1024);
  DeserializationError error = deserializeJson(d, f); f.close();
  if (error) { logMessage("Saved staff list unreadable; waiting for the server"); return; }
  rosterVersion = d["version"] | ""; readPeople(d["people"].as<JsonArrayConst>());
  logMessage("Staff list loaded: " + String(people.size()) + " people");
}
void applyRoster(JsonObjectConst roster) {
  rosterVersion = roster["version"] | ""; readPeople(roster["people"].as<JsonArrayConst>()); saveRoster();
  logMessage("Staff list updated from server: " + String(people.size()) + " people");
}
// Right after a successful enrollment, before the server's list arrives.
void rememberPerson(uint16_t slot, const String &code, const String &name) {
  rosterVersion = "";
  for (Person &p : people) if (p.slot == slot) { p.code = code; p.name = name; p.active = true; saveRoster(); return; }
  people.push_back({slot, code, name, true});
  saveRoster();
}
// After the server's delete command erased a slot, before the server's updated list arrives.
void forgetPerson(uint16_t slot) {
  rosterVersion = "";
  people.erase(std::remove_if(people.begin(), people.end(), [slot](const Person &p) { return p.slot == slot; }), people.end());
  saveRoster();
}
bool enqueue(uint16_t slot, uint16_t confidence) {
  if (!storageReady) { logMessage("Scan NOT saved: storage not mounted"); return false; }
  if (pending.size() >= MAX_PENDING_EVENTS) { logMessage("Scan NOT saved: queue full"); return false; }
  time_t now = time(nullptr);
  // 96-bit random identity; collisions do not depend on uptime or the device clock. Kept to 24 characters
  // because the event file name ("<id>.json") must fit LittleFS's 31-character name limit.
  char id[25]; snprintf(id, sizeof(id), "%08lx%08lx%08lx",
      (unsigned long)randomWord(), (unsigned long)randomWord(), (unsigned long)randomWord());
  StaticJsonDocument<512> event;
  event["event_id"] = id; event["device_id"] = DEVICE_ID;
  event["template_id"] = slot; event["confidence"] = confidence;
  event["uptime_ms"] = millis();  // no action: the server decides IN/OUT from the day's scans
  if (now > 1700000000) {
    char stamp[25]; struct tm utc; gmtime_r(&now, &utc);
    strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
    event["occurred_at"] = stamp;
  } else event["occurred_at"] = nullptr;
  String body; serializeJson(event, body);
  String problem = writeAtomic(filePath(id), body);
  if (problem.length()) { logMessage("Scan NOT saved: " + problem); return false; }
  pending.push_back(id); return true;
}

// ---- Wi-Fi: office network first, fallback hotspot when the office one fails ----
bool hasOffice() { return officeSsid.length() > 0; }
bool hasFallback() { return strlen(FALLBACK_WIFI_SSID) > 0; }
String wifiReason() {
  switch (disconnectReason) {
    case 201: return "network not found";
    // 15 (4-way handshake timeout) and 204 almost always mean a wrong password; 2 and 202 mean the
    // router refused this board (MAC filter, client limit). The code is kept so the two can be told apart.
    case 15: case 204: return "wrong password (reason " + String(disconnectReason) + ")";
    case 2: case 202: return "rejected by router (reason " + String(disconnectReason) + ")";
    case 0: return "no response";
    default: return "reason " + String(disconnectReason);
  }
}
void startWifi(NetTarget target) {
  netTarget = target; netUp = false; serverOk = false; netSince = millis(); disconnectReason = 0;
  tls.stop(); WiFi.disconnect(); delay(50);
  if (target == NET_OFFICE) WiFi.begin(officeSsid.c_str(), officePass.c_str());
  else WiFi.begin(FALLBACK_WIFI_SSID, FALLBACK_WIFI_PASSWORD);
  logMessage("Wi-Fi: trying " + String(target == NET_OFFICE ? "office network " + officeSsid : "fallback hotspot " + String(FALLBACK_WIFI_SSID)));
  redraw();
}
void wifiTick() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!netUp) {
      netUp = true; netSince = millis(); lastSync = 0;
      if (netTarget == NET_OFFICE) officeError = "";
      logMessage("Wi-Fi connected: " + WiFi.SSID() + " IP " + WiFi.localIP().toString());
      redraw();
    }
    if (netTarget == NET_FALLBACK && hasOffice() && millis() - netSince > OFFICE_RETRY_MS) startWifi(NET_OFFICE);
    return;
  }
  if (netUp) { netUp = false; serverOk = false; netSince = millis(); tls.stop(); logMessage("Wi-Fi disconnected"); redraw(); }
  if (millis() - netSince < WIFI_ATTEMPT_MS) return;  // the Wi-Fi driver keeps retrying meanwhile
  if (netTarget == NET_OFFICE) { officeError = wifiReason(); logMessage("Office Wi-Fi failed: " + officeError); }
  NetTarget next = netTarget == NET_OFFICE ? NET_FALLBACK : NET_OFFICE;
  if (next == NET_OFFICE && !hasOffice()) next = NET_FALLBACK;
  if (next == NET_FALLBACK && !hasFallback()) next = NET_OFFICE;
  if (next == NET_OFFICE && !hasOffice()) { netSince = millis(); logMessage("No Wi-Fi configured"); return; }
  startWifi(next);
}
void applyWifi(JsonObject wifi) {
  uint32_t version = wifi["version"] | 0;
  String ssid = wifi["ssid"] | "", pass = wifi["password"] | "";
  if (!version || !ssid.length()) return;
  settings.putString("wifi_ssid", ssid); settings.putString("wifi_pass", pass); settings.putUInt("wifi_ver", version);
  officeSsid = ssid; officePass = pass; wifiVersion = version; officeError = "";
  logMessage("Office Wi-Fi saved from server: " + ssid + " (version " + String(version) + "); switching");
  show(View::Info, "Wi-Fi updated", ssid);
  startWifi(NET_OFFICE);
}

// ---- HTTPS to the attendance server ----
int post(const String &path, const String &body, String &reply) {
  if (!String(SERVER_URL).startsWith("https://") || strlen_P(ROOT_CA) < 100) {
    logMessage("Configure HTTPS URL and ROOT_CA; queue retained"); return -1;
  }
#if defined(ESP8266)
  // BearSSL checks certificate dates against the clock, so HTTPS waits for NTP.
  if (time(nullptr) < 1700000000) { logMessage("Waiting for NTP clock before HTTPS"); return -1; }
#else
  http.setConnectTimeout(5000);
#endif
  if (!http.begin(tls, String(SERVER_URL) + path)) return -1;
  http.setTimeout(6000);
  http.addHeader("Content-Type", "application/json"); http.addHeader("X-API-Key", DEVICE_API_KEY);
  int code = http.POST(body);
  if (code > 0) reply = http.getString();
  http.end();
  if (code <= 0) tls.stop();  // drop a half-open connection; the next request reconnects
  serverOk = code > 0;
  return code;
}
void sendPending() {
  if (pending.empty() || millis() - lastSend < 1000) return;
  lastSend = millis();
  File f = LittleFS.open(filePath(pending.front()), "r");
  StaticJsonDocument<512> event;
  if (!f || deserializeJson(event, f)) { logMessage("Queue file unreadable: " + pending.front()); return; }
  f.close();
  if (!USE_WIFI) {
    StaticJsonDocument<768> packet; packet["type"] = "attendance";
    packet["event"].set(event.as<JsonObject>());
    serializeJson(packet, Serial); Serial.println(); lastSend += 2000; return;
  }
  String body, reply; serializeJson(event, body);
  int code = post("/api/events", body, reply);
  if (code == 200) {
    StaticJsonDocument<256> answer;
    if (!deserializeJson(answer, reply)) {
      String status = answer["status"] | "";
      if (String(answer["event_id"] | "") == pending.front() &&
          (status == "recorded" || status == "duplicate" || status == "unmapped")) { acknowledge(pending.front()); redraw(); return; }
    }
  } else logMessage("Server HTTP " + String(code) + "; queue retained");
  lastSend += 2000;  // back off after a failure
}

// ---- Fingerprint enrollment (USB command or server request) ----
String captureError;
bool capture(uint8_t buffer, uint32_t timeout) {
  uint32_t start = millis();
  int lastError = -1;
  bool settling = true;
  while (millis() - start < timeout) {
    int result = finger.getImage();
    if (result == FINGERPRINT_OK && settling) {
      settling = false; delay(250); continue;  // the first frame is often a half-pressed finger
    }
    if (result == FINGERPRINT_OK) {
      result = finger.image2Tz(buffer);
      if (result == FINGERPRINT_OK) return true;
      if (result != lastError) {
        logMessage("Capture image2Tz error=0x" + String(result, HEX) + "; lift finger and try again");
        showEnroll(currentTitle, "Lift, then place again", enrollStep);
      }
    } else if (result == FINGERPRINT_NOFINGER) {
      settling = true; delay(75); continue;
    } else if (result != lastError) {
      logMessage("Capture getImage error=0x" + String(result, HEX) + "; retrying");
    }
    lastError = result;
    delay(100);
  }
  captureError = lastError < 0 ? "no finger placed in time" : "sensor error 0x" + String(lastError, HEX);
  logMessage(lastError < 0 ? "Capture timeout: no finger image received" :
      "Capture timeout; last error=0x" + String(lastError, HEX));
  return false;
}
bool waitRemoved(uint32_t timeout) {
  uint32_t start = millis();
  while (millis() - start < timeout) { if (finger.getImage() == FINGERPRINT_NOFINGER) return true; delay(50); }
  return false;
}
// Occupied-slot bitmap for one 256-slot page (R30x ReadIndexTable, 0x1F); retries communication errors.
bool readIndexPage(uint8_t page, uint8_t bitmap[32]) {
  for (int attempt = 0; attempt < 3; ++attempt) {
    uint8_t data[] = {0x1F, page};
    Adafruit_Fingerprint_Packet packet(FINGERPRINT_COMMANDPACKET, sizeof(data), data);
    finger.writeStructuredPacket(packet);
    if (finger.getStructuredPacket(&packet) == FINGERPRINT_OK && packet.type == FINGERPRINT_ACKPACKET &&
        packet.length >= 35 && packet.data[0] == FINGERPRINT_OK) {
      memcpy(bitmap, packet.data + 1, 32); return true;
    }
    delay(100);
  }
  return false;
}
// Empty string when the slot is confirmed empty; otherwise why enrollment must not write it.
// A communication error must never be treated as permission to overwrite a slot.
String slotProblem(uint16_t slot) {
  uint8_t bitmap[32]; int indexed = -1;
  if (readIndexPage(slot / 256, bitmap)) indexed = (bitmap[(slot % 256) / 8] >> (slot % 8)) & 1;
  if (indexed == 1) return "Slot occupied; use a fresh slot";
  int code = -1;
  for (int attempt = 0; attempt < 3; ++attempt) {
    code = finger.loadModel(slot);
    if (code == FINGERPRINT_OK) return "Slot occupied; use a fresh slot";
    if (code == FINGERPRINT_BADLOCATION || code == FINGERPRINT_DBRANGEFAIL) return "";
    delay(100);
  }
  if (indexed == 0) return "";  // the index table is authoritative when the load probe is inconclusive
  return "Could not confirm an empty slot (sensor code 0x" + String(code, HEX) + ")";
}
// Returns the outcome message; the prefixes are parsed by tools/device.py.
bool enroll(int slot, const String &who, uint32_t firstWait, String &message) {
  auto fail = [&](const String &text) {
    message = text; logMessage(text); show(View::Error, "Enroll failed", "", text, 5000); requireRemoval = true; return false;
  };
  if (!sensorReady || slot < 1 || slot >= finger.capacity) return fail("Invalid slot or sensor unavailable");
  String problem = slotProblem(slot);
  if (problem.length()) return fail(problem);
  String title = who.length() ? who : "Slot " + String(slot);
  constexpr int ATTEMPTS = 3;
  for (int attempt = 1; ; ++attempt) {
    showEnroll(title, attempt == 1 ? "Place your finger" : "Again: place finger", 1);
    uint32_t wait = attempt == 1 ? firstWait : 60000;
    logMessage("Place finger (" + String(wait / 1000) + " seconds), attempt " + String(attempt) + " of " + String(ATTEMPTS));
    if (!capture(1, wait)) return fail("First capture failed: " + captureError);
    showEnroll(title, "Lift your finger", 1); beep({40}); logMessage("Remove finger");
    if (!waitRemoved(10000)) return fail("Removal timed out");
    showEnroll(title, "Same finger again", 2); logMessage("Place the same finger again (60 seconds)");
    if (!capture(2, 60000)) return fail("Enrollment failed: second capture: " + captureError);
    int result = finger.createModel();
    if (result == FINGERPRINT_OK) break;
    if (result != FINGERPRINT_ENROLLMISMATCH || attempt == ATTEMPTS)
      return fail("Enrollment failed: fingers did not match after " + String(attempt) + " attempts (code 0x" + String(result, HEX) + ")");
    logMessage("The two scans did not match; lift and start again");
    showEnroll(title, "No match. Lift finger", 1);
    if (!waitRemoved(10000)) return fail("Removal timed out");
    delay(800);
  }
  int result = finger.storeModel(slot);
  if (result != FINGERPRINT_OK) return fail("Enrollment failed: storeModel code=0x" + String(result, HEX));
  message = "Enrolled slot " + String(slot) + (who.length() ? " for " + who : ". Assign it to a staff member in the dashboard.");
  logMessage(message); show(View::Ok, "Enrolled", who, "Slot " + String(slot), 5000);
  requireRemoval = true;
  return true;
}
// Erase one slot on the sensor for the server's delete command; succeeds only if the slot ends up empty.
bool deleteSlot(int slot, String &message) {
  if (!sensorReady) { message = "Sensor unavailable"; return false; }
  if (slot < 1 || slot >= finger.capacity) { message = "Slot " + String(slot) + " is outside the sensor's range"; return false; }
  uint8_t bitmap[32];
  auto occupied = [&]() -> int {  // 1 used, 0 empty, -1 index unreadable
    if (!readIndexPage(slot / 256, bitmap)) return -1;
    return (bitmap[(slot % 256) / 8] >> (slot % 8)) & 1;
  };
  if (occupied() == 0) { message = "Slot " + String(slot) + " was already empty"; return true; }
  int code = FINGERPRINT_PACKETRECIEVEERR;
  for (int attempt = 0; attempt < 3 && code != FINGERPRINT_OK; ++attempt) { code = finger.deleteModel(slot); if (code != FINGERPRINT_OK) delay(150); }
  int after = occupied();
  if (code == FINGERPRINT_OK && after != 1) { message = "Deleted slot " + String(slot); return true; }
  message = after == 1 ? "Slot " + String(slot) + " still holds a fingerprint (sensor code 0x" + String(code, HEX) + ")"
                       : "Delete failed (sensor code 0x" + String(code, HEX) + ")";
  return false;
}
void sendResult() {
  if (!resultId || millis() - lastResult < 3000) return;
  lastResult = millis();
  StaticJsonDocument<384> d;
  d["device_id"] = DEVICE_ID; d["success"] = settings.getBool("res_ok", false); d["message"] = settings.getString("res_msg", "");
  String body, reply; serializeJson(d, body);
  bool deletion = settings.getString("res_kind", "enroll") == "delete";
  int code = post(String(deletion ? "/api/device/slot-deletions/" : "/api/device/enrollments/") + String(resultId) + "/result", body, reply);
  // 404/409/422 will never succeed on retry; 401 (key) and 5xx are retried.
  if (code == 200 || code == 404 || code == 409 || code == 422) {
    logMessage(String(deletion ? "Slot deletion " : "Enrollment ") + String(resultId) + " reported to server (HTTP " + String(code) + ")");
    resultId = 0; settings.putInt("res_id", 0);
  }
}
void saveResult(const char *kind, int id, bool ok, const String &message) {
  // Persist before reporting so a reset or outage cannot lose the outcome of a change already made on the sensor.
  settings.putString("res_kind", kind); settings.putBool("res_ok", ok); settings.putString("res_msg", message.substring(0, 190));
  settings.putInt("res_id", id);
  resultId = id; lastResult = 0;
  sendResult();
}
void runCommand(JsonObject command) {
  String type = command["type"] | "";
  int id = command["id"] | 0, slot = command["slot"] | 0;
  if (id <= 0) return;
  if (type == "delete") {
    // Scans still queued from this slot were taken by its current owner; send them before the slot can change hands.
    if (!pending.empty()) { logMessage("Slot " + String(slot) + " delete waits until " + String(pending.size()) + " queued scans are sent"); return; }
    const Person *person = findPerson(slot);
    String who = "Slot " + String(slot);
    if (person && person->name.length()) who = person->name;
    logMessage("Server requested deleting slot " + String(slot) + " (" + who + ")");
    String message; bool ok = deleteSlot(slot, message);
    logMessage(message);
    if (ok) { forgetPerson(slot); show(View::Info, "Slot deleted", who, "Slot " + String(slot) + " is free"); }
    else show(View::Error, "Delete failed", "Slot " + String(slot), message, 5000);
    saveResult("delete", id, ok, message);
    return;
  }
  if (type != "enroll") return;
  String code = command["employee_code"] | "", who = command["employee_name"] | "";
  if (!who.length()) who = code;
  logMessage("Server requested enrollment " + String(id) + " for " + who + " in slot " + String(slot));
  tls.stop();  // the server closes idle connections during a long enrollment
  String message; bool ok = enroll(slot, who, ENROLL_WAIT_MS, message);
  if (ok && slot > 0 && code.length()) rememberPerson(slot, code, who);
  delay(2500);  // keep the outcome readable on the display
  saveResult("enroll", id, ok, message);
}

// ---- DS3231 battery clock: keeps UTC through power cuts while offline ----
void startClock() {
  if (!rtc.begin(&Wire)) { logMessage("DS3231 clock not found; time comes from the network only"); return; }
  rtcReady = true;
  if (rtc.lostPower()) { logMessage("DS3231 has no valid time (new or flat battery); waiting for network time"); return; }
  time_t saved = rtc.now().unixtime();
  if (saved > 1700000000) { struct timeval tv = {saved, 0}; settimeofday(&tv, nullptr); logMessage("Clock set from DS3231"); }
}
// The server time arrives over verified HTTPS; it corrects both the system clock and the DS3231.
void trustServerTime(time_t serverTime) {
  if (serverTime < 1700000000) return;
  time_t now = time(nullptr);
  if (now < 1700000000 || labs((long)(now - serverTime)) > 5) {
    struct timeval tv = {serverTime, 0}; settimeofday(&tv, nullptr); logMessage("Clock set from server");
  }
  if (rtcReady && (rtc.lostPower() || labs((long)rtc.now().unixtime() - (long)serverTime) > 2)) {
    rtc.adjust(DateTime((uint32_t)serverTime)); logMessage("DS3231 clock updated");
  }
}

// ---- R307 touch wire: read the sensor only while a finger touches it, so its light stays off ----
void detectTouchWire() {
#if !defined(ESP8266)
  if (FINGER_TOUCH_PIN < 0) return;
  touchActive = -1;
  if (!settings.getUInt("touch_on", 1)) {  // USB TOUCH 0: wire faulty, poll the sensor instead
    pinMode(FINGER_TOUCH_PIN, INPUT); logMessage("R307 touch wire switched off (TOUCH 1 to use it); polling the sensor"); return;
  }
  pinMode(FINGER_TOUCH_PIN, INPUT_PULLDOWN); delay(5); int pulledDown = digitalRead(FINGER_TOUCH_PIN);
  pinMode(FINGER_TOUCH_PIN, INPUT_PULLUP); delay(5); int pulledUp = digitalRead(FINGER_TOUCH_PIN);
  if (pulledDown == LOW && pulledUp == HIGH) {  // the line follows the pulls: nothing drives it
    pinMode(FINGER_TOUCH_PIN, INPUT_PULLDOWN); logMessage("R307 touch wire not detected; polling the sensor"); return;
  }
  pinMode(FINGER_TOUCH_PIN, INPUT);
  touchActive = pulledDown == HIGH ? LOW : HIGH;  // boot level means "no finger"
  logMessage(String("R307 touch wire detected; finger = ") + (touchActive == HIGH ? "HIGH" : "LOW"));
#endif
}
bool fingerTouched() { return touchActive < 0 || digitalRead(FINGER_TOUCH_PIN) == touchActive; }

void syncServer() {
  if (lastSync && millis() - lastSync < SYNC_INTERVAL_MS) return;
  lastSync = millis();
  if (sensorReady) finger.getTemplateCount();
  StaticJsonDocument<768> d;
  d["device_id"] = DEVICE_ID; d["firmware"] = FIRMWARE_VERSION;
  d["network"] = netTarget == NET_OFFICE ? "office" : "fallback"; d["ssid"] = WiFi.SSID();
  d["rssi"] = constrain(WiFi.RSSI(), -127, 0); d["wifi_version"] = wifiVersion; d["office_error"] = officeError;
  d["pending"] = pending.size(); d["sensor"] = sensorReady;
  d["templates"] = sensorReady ? finger.templateCount : 0; d["capacity"] = sensorReady ? finger.capacity : 0;
  d["clock_ok"] = time(nullptr) > 1700000000; d["rtc"] = rtcReady; d["touch"] = touchActive >= 0; d["uptime_ms"] = millis();
  d["roster_version"] = rosterVersion;
  String body, reply; serializeJson(d, body);
  bool wasOk = serverOk;
  int code = post("/api/device/sync", body, reply);
  if (code != 200) { logMessage("Server sync HTTP " + String(code)); if (wasOk) redraw(); return; }
  if (!wasOk) redraw();
  DynamicJsonDocument answer(reply.length() * 2 + 1536);  // the staff list can be several KB
  if (deserializeJson(answer, reply)) return;
  // Server time over verified HTTPS covers offices where NTP is blocked.
  trustServerTime(answer["server_time"] | 0);
  if (answer["roster"].is<JsonObject>()) applyRoster(answer["roster"].as<JsonObjectConst>());
  if (answer["wifi"].is<JsonObject>()) { applyWifi(answer["wifi"].as<JsonObject>()); return; }
  if (answer["command"].is<JsonObject>()) runCommand(answer["command"].as<JsonObject>());
}

bool probeSensor() { return finger.verifyPassword() && finger.getParameters() == FINGERPRINT_OK; }
// A sensor powered late or reconnected is picked up without a reset.
void retrySensor() {
  static uint32_t lastProbe = 0;
  if (sensorReady || millis() - lastProbe < 10000) return;
  lastProbe = millis();
  if (!probeSensor()) return;
  sensorReady = true;
  logMessage("Fingerprint sensor ready; capacity=" + String(finger.capacity));
  if (storageReady) show(View::Idle); else show(View::Error, "Storage error", "", "Scans cannot be saved", 0);
}

String fsUsage() {
#if defined(ESP8266)
  FSInfo info; if (!LittleFS.info(info)) return "";
  return "; fs_used=" + String(info.usedBytes) + "/" + String(info.totalBytes);
#else
  return "; fs_used=" + String(LittleFS.usedBytes()) + "/" + String(LittleFS.totalBytes());
#endif
}
String iramHeap() {
#if defined(MMU_IRAM_HEAP)
  HeapSelectIram iram; return "; iram_heap=" + String(ESP.getFreeHeap());
#else
  return "";
#endif
}
void command(String line) {
  line.trim();
  if (line.startsWith("ACK ") && !USE_WIFI) acknowledge(line.substring(4));
  else if (line.startsWith("TIME ")) {
    time_t epoch = strtoll(line.substring(5).c_str(), nullptr, 10);
    if (epoch > 1700000000) {
      struct timeval tv = {epoch, 0}; settimeofday(&tv, nullptr);
      // Commissioning without network: also store it in the DS3231 so it survives power cuts.
      if (rtcReady && (rtc.lostPower() || labs((long)rtc.now().unixtime() - (long)epoch) > 2)) {
        rtc.adjust(DateTime((uint32_t)epoch)); logMessage("Clock set from USB; DS3231 updated");
      }
      if (!enrollView && currentView == View::Idle) redraw();
    }
  } else if (line == "STATUS") {
    if (sensorReady) finger.getTemplateCount();
    logMessage("Device " + String(DEVICE_ID) + "; firmware=" + FIRMWARE_VERSION + "; hardware=" + HARDWARE_NAME + "; sensor=" + String(sensorReady) +
      "; display=" + displayInfo() + "; buzzer=" + String(BUZZER_PIN < 0 ? "none" : buzzerOn ? "on" : "muted") +
      "; storage=" + String(storageReady) + (storageReady ? fsUsage() : String("")) + "; pending=" + String(pending.size()) + "; staff=" + String(people.size()) +
      "; time=" + clockText() + "; capacity=" + String(finger.capacity) +
      "; templates=" + String(finger.templateCount) + "; rtc=" + String(rtcReady) + "; touch=" + String(touchActive >= 0 ? (touchActive == HIGH ? "high" : "low") : "none") +
      (FINGER_TOUCH_PIN >= 0 ? "; touch_now=" + String(digitalRead(FINGER_TOUCH_PIN) ? "high" : "low") : String("")) + boardStatus() + "; heap=" + String(ESP.getFreeHeap()) + iramHeap() + "; net=" + networkName() +
      (USE_WIFI ? "; ssid=" + WiFi.SSID() + "; ip=" + WiFi.localIP().toString() + "; server=" + String(serverOk) +
       "; office_wifi=" + (hasOffice() ? officeSsid + " v" + String(wifiVersion) : String("none")) +
       (officeError.length() ? "; office_error=" + officeError : "") : ""));
  } else if (line.startsWith("TFTROT ") || line.startsWith("TFTTAB ")) {
    // Commissioning, kept across resets: orientation (0-3) and panel variant
    // (ST7735: 0 green, 1 red, 2 black tab; ILI9488: 0 normal, 1 inverted colours).
    settings.putUInt(line.startsWith("TFTROT ") ? "tft_rot" : "tft_tab", line.substring(7).toInt());
    displaySetup(settings.getUInt("tft_rot", TFT_ROTATION), settings.getUInt("tft_tab", TFT_TAB));
    redraw();
    logMessage("Display: " + displayInfo());
  } else if (line == "TOUCH 0" || line == "TOUCH 1") {
    settings.putUInt("touch_on", line.endsWith("1")); requireRemoval = false; detectTouchWire();
  } else if (line == "BEEP") {
    if (BUZZER_PIN < 0) logMessage("No buzzer in this build");
    else if (!buzzerOn) logMessage("Buzzer is muted: BUZZER 1 to unmute");
    else { beep({90}); delay(300); beep({70, 70, 70}); delay(300); beep({400}); logMessage("Beeped: verified, try again, error"); }
  } else if (line == "BUZZER 0" || line == "BUZZER 1") {
    buzzerOn = line.endsWith("1"); settings.putUInt("buzzer", buzzerOn);
    logMessage(buzzerOn ? "Buzzer on" : "Buzzer muted");
#if !defined(ESP8266)
  } else if (line == "SENSORSCAN") {
    // Wiring check: tries both UART directions and the usual R307 speeds, then restores the configured ones.
    String found;
    for (int swap = 0; swap < 2; ++swap)
      for (unsigned long baud : {57600UL, 9600UL, 19200UL, 38400UL, 115200UL}) {
        sensorSerial.end(); delay(20);
        sensorSerial.begin(baud, SERIAL_8N1, swap ? SENSOR_TX : SENSOR_RX, swap ? SENSOR_RX : SENSOR_TX); delay(50);
        while (sensorSerial.available()) sensorSerial.read();
        if (finger.verifyPassword()) found += String(found.length() ? ", " : "") + (swap ? "SWAPPED wires" : "wires as configured") + " at " + String(baud);
      }
    sensorSerial.end(); delay(20);
    sensorSerial.begin(SENSOR_BAUD, SERIAL_8N1, SENSOR_RX, SENSOR_TX); delay(50);
    logMessage("SENSORSCAN: " + (found.length() ? "answers with " + found : String("no answer on GPIO16/17 at any speed (check VCC 5 V, GND, and that TX/RX reach RX2/TX2)")));
#endif
  } else if (line == "FSCHECK") {
    // Same write/rename path and name length as a real scan, under a name the queue ignores.
    if (!storageReady) { logMessage("FSCHECK: storage not mounted"); return; }
    LittleFS.mkdir("/events");
    String path = "/events/" + String("0123456789abcdef01234567") + ".chk0";
    String problem = writeAtomic(path, "{\"check\":true}");
    bool removed = problem.length() ? true : LittleFS.remove(path);
    logMessage("FSCHECK: " + (problem.length() ? "FAILED " + problem : String(removed ? "OK" : "OK but test file not removed")) +
      "; events_dir=" + String(LittleFS.exists("/events")) + fsUsage());
  } else if (line == "SLOTS") {
    if (!sensorReady) { logMessage("Sensor unavailable"); return; }
    String list; uint8_t bitmap[32];
    for (uint16_t page = 0; page * 256 < finger.capacity; ++page) {
      if (!readIndexPage(page, bitmap)) { logMessage("Could not read sensor index page " + String(page)); return; }
      for (uint16_t i = 0; i < 256; ++i) if ((bitmap[i / 8] >> (i % 8)) & 1) list += (list.length() ? "," : "") + String(page * 256 + i);
    }
    logMessage("Occupied slots: " + (list.length() ? list : String("none")));
  } else if (line.startsWith("ENROLL ")) { String message; enroll(line.substring(7).toInt(), "", 60000, message); }
  else if (line.startsWith("DELETE ")) {
    int slot = line.substring(7).toInt();
    if (!pending.empty()) { logMessage("Drain queued events before deleting a fingerprint"); return; }
    if (sensorReady && slot > 0 && slot < finger.capacity)
      logMessage(finger.deleteModel(slot) == FINGERPRINT_OK ? "Deleted; keep historical slot assignment" : "Delete failed");
  }
}
void setup() {
  Serial.begin(115200); delay(400);
  settings.begin("attendance", false);
  if (settings.isKey("wifi_ssid")) { officeSsid = settings.getString("wifi_ssid", ""); officePass = settings.getString("wifi_pass", ""); }
  wifiVersion = settings.getUInt("wifi_ver", 0); resultId = settings.getInt("res_id", 0);
  if (BUZZER_PIN >= 0) {
    pinMode(BUZZER_PIN, OUTPUT); digitalWrite(BUZZER_PIN, LOW);
#if !defined(ESP8266)
    if (BUZZER_TONE_HZ > 0) { ledcSetup(BUZZER_LEDC_CHANNEL, BUZZER_TONE_HZ, 8); ledcAttachPin(BUZZER_PIN, BUZZER_LEDC_CHANNEL); ledcWriteTone(BUZZER_LEDC_CHANNEL, 0); }
#endif
  }
  buzzerOn = settings.getUInt("buzzer", 1) != 0;
  boardBegin();
  Wire.begin(I2C_SDA, I2C_SCL);
  startClock();
  displaySetup(settings.getUInt("tft_rot", TFT_ROTATION), settings.getUInt("tft_tab", TFT_TAB));
  displayReady = displayBegin();
#if defined(ESP8266)
  LittleFS.setConfig(LittleFSConfig(false));  // never auto-format: a mount failure must not erase queued scans
  storageReady = LittleFS.begin();
#else
  storageReady = LittleFS.begin(false);
#endif
  if (storageReady) { loadQueue(); loadRoster(); }
#if !defined(ESP8266)
  sensorSerial.begin(SENSOR_BAUD, SERIAL_8N1, SENSOR_RX, SENSOR_TX);
#endif
  finger.begin(SENSOR_BAUD); delay(300);
  sensorReady = probeSensor();
  detectTouchWire();
  if (USE_WIFI) {
    WiFi.persistent(false);  // credentials live in our own settings, not the SDK's flash copy
#if defined(ESP8266)
    tls.setTrustAnchors(new BearSSL::X509List(ROOT_CA));
    WiFi.hostname("attendance-" + String(DEVICE_ID)); WiFi.mode(WIFI_STA);
    disconnectHandler = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected &e) { disconnectReason = e.reason; });
#else
    tls.setCACert(ROOT_CA); tls.setHandshakeTimeout(15);  // seconds; the default would stall scanning for 2 minutes
    WiFi.setHostname(("attendance-" + String(DEVICE_ID)).c_str()); WiFi.mode(WIFI_STA);
    WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) { disconnectReason = info.wifi_sta_disconnected.reason; },
                 ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
#endif
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    if (hasOffice() || hasFallback()) startWifi(hasOffice() ? NET_OFFICE : NET_FALLBACK);
    else logMessage("No Wi-Fi configured: set FALLBACK_WIFI_SSID in config.h");
  }
  logMessage(storageReady ? "Storage ready" : "Storage unavailable: attendance disabled; provision filesystem once");
  logMessage(sensorReady ? "Fingerprint sensor ready" : "Fingerprint sensor missing; check wiring and power");
  logMessage(displayReady ? "Display ready: " + displayInfo() : "Display missing; check wiring and power");
  if (storageReady && sensorReady) show(View::Idle);
  else show(View::Error, sensorReady ? "Storage error" : "Sensor missing", "", "Check wiring and power", 0);
}
void loop() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') { command(serialLine); serialLine = ""; }
    else if (serialLine.length() < 200) serialLine += c;
    else serialLine = "";
  }
  // Back to the idle clock once a result has been shown long enough and the finger is lifted.
  if (!enrollView && currentView != View::Idle && viewUntil && millis() > viewUntil && !requireRemoval) show(View::Idle);
  static String drawnClock;
  if (!enrollView && currentView == View::Idle && clockText() != drawnClock) { drawnClock = clockText(); redraw(); }
  if (USE_WIFI) {
    wifiTick();
    if (netUp) {
      if (resultId) sendResult();  // report a finished enrollment before asking for more work
      else { sendPending(); syncServer(); }
    }
  } else sendPending();
  retrySensor();
  if (!sensorReady || !storageReady || millis() - lastScan < 150) { delay(5); return; }
  lastScan = millis();
  if (!fingerTouched()) {  // touch wire says no finger: leave the sensor (and its light) idle
    requireRemoval = false; return;
  }
  if (requireRemoval && touchActive >= 0) return;  // finger still resting after a scan
  int image = finger.getImage();
  if (image == FINGERPRINT_NOFINGER) { requireRemoval = false; return; }
  if (image != FINGERPRINT_OK || requireRemoval) return;
  requireRemoval = true;
  if (finger.image2Tz() != FINGERPRINT_OK) { show(View::Warn, "Try again", "", "Place the finger flat"); return; }
  int result = finger.fingerSearch();
  if (result == FINGERPRINT_NOTFOUND) { show(View::Error, "Not registered", "", "Please contact the admin"); return; }
  if (result != FINGERPRINT_OK) { show(View::Error, "Sensor error", "", "Please try again"); return; }
  // Name and code from the saved staff list, so this works without internet.
  const Person *person = findPerson(finger.fingerID);
  String who = "Slot " + String(finger.fingerID);
  if (person && person->name.length()) who = person->name;
  if (finger.fingerID == lastFinger && millis() - lastMatch < 10000) {
    show(View::Info, "Already scanned", who, "Saved a moment ago"); return;
  }
  if (enqueue(finger.fingerID, finger.confidence)) {
    lastFinger = finger.fingerID; lastMatch = millis();
    if (!person) show(View::Ok, "Verified", who, "Not assigned to staff");
    else if (!person->active) show(View::Warn, "Not active", who, "Contact the admin");
    else show(View::Ok, "Verified", who, person->code);
  } else show(View::Error, "Not saved", "", "Storage or queue full", 5000);
}
