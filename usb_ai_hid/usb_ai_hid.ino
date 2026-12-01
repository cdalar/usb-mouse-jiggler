// usb_ai_hid.ino
//
// Turns the XIAO ESP32-S3 into a USB keyboard plus absolute mouse that is
// driven over Wi-Fi, so an AI model (through an MCP server) can type and click
// on the computer the board is plugged into. See docs/plans/ai-keyboard.md.
//
// Milestone 1: Wi-Fi credentials and the API token come from a gitignored
// secrets.h (create it with scripts/make-secrets.sh).
//
// HTTP API (port 80, JSON bodies, every request needs
// "Authorization: Bearer <token>"):
//   GET  /status
//   POST /type          {"text": "...", "delay_ms": 10}
//   POST /keys          {"keys": ["ctrl","alt","t"]}
//   POST /mouse/move    {"x": 0.5, "y": 0.5}
//   POST /mouse/click   {"x": 0.5, "y": 0.5, "button": "left", "count": 1}
//   POST /mouse/drag    {"from": [x,y], "to": [x,y], "button": "left", "duration_ms": 300}
//   POST /mouse/scroll  {"dy": 3, "dx": 0}      (dy > 0 scrolls down)
//   POST /sequence      {"steps": [{"keys": [...]}, {"text": "..."}, {"sleep_ms": 500}, ...]}
//   POST /release
// Coordinates are fractions of the screen, 0.0-1.0. Text is US-ASCII only.

#include <Arduino.h>

#ifndef ARDUINO_USB_MODE
#error This ESP32 SoC has no native USB interface
#elif ARDUINO_USB_MODE == 1
#error USB Mode must be USB-OTG (TinyUSB), not Hardware CDC and JTAG
#endif

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "usb_ai_hid/secrets.h is missing: run scripts/make-secrets.sh"
#endif

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>
#include "USB.h"
#include "USBHIDKeyboard.h"
#include "USBHIDMouse.h"
#include "api_types.h"

static const char *FW_VERSION = "0.1.0";
static const char *HOSTNAME   = "ai-hid";  // reachable as ai-hid.local

// ---- Limits -----------------------------------------------------------------
static const size_t   MAX_BODY      = 16384;  // bytes per request
static const size_t   MAX_TEXT      = 2000;   // chars per type action
static const size_t   MAX_STEPS     = 50;     // steps per sequence
static const size_t   MAX_COMBO     = 6;      // non-modifier keys per combo (HID limit)
static const uint32_t MAX_SLEEP_MS  = 10000;  // per sleep step
static const uint32_t DEFAULT_TYPE_DELAY_MS = 10;
static const uint32_t COMBO_HOLD_MS = 40;
// -----------------------------------------------------------------------------

USBHIDKeyboard Keyboard;
USBHIDAbsoluteMouse Mouse;
WebServer server(80);

static int16_t lastX = 0, lastY = 0;  // last absolute pointer position (0..32767)

// ---- Key names --------------------------------------------------------------

struct KeyName {
  const char *name;
  uint8_t code;
};

static const KeyName KEY_NAMES[] = {
  {"ctrl", KEY_LEFT_CTRL},     {"control", KEY_LEFT_CTRL},  {"lctrl", KEY_LEFT_CTRL},
  {"rctrl", KEY_RIGHT_CTRL},   {"shift", KEY_LEFT_SHIFT},   {"lshift", KEY_LEFT_SHIFT},
  {"rshift", KEY_RIGHT_SHIFT}, {"alt", KEY_LEFT_ALT},       {"option", KEY_LEFT_ALT},
  {"opt", KEY_LEFT_ALT},       {"lalt", KEY_LEFT_ALT},      {"ralt", KEY_RIGHT_ALT},
  {"altgr", KEY_RIGHT_ALT},    {"gui", KEY_LEFT_GUI},       {"cmd", KEY_LEFT_GUI},
  {"command", KEY_LEFT_GUI},   {"win", KEY_LEFT_GUI},       {"super", KEY_LEFT_GUI},
  {"meta", KEY_LEFT_GUI},      {"lgui", KEY_LEFT_GUI},      {"rgui", KEY_RIGHT_GUI},
  {"rcmd", KEY_RIGHT_GUI},     {"rwin", KEY_RIGHT_GUI},
  {"enter", KEY_RETURN},       {"return", KEY_RETURN},      {"tab", KEY_TAB},
  {"esc", KEY_ESC},            {"escape", KEY_ESC},         {"backspace", KEY_BACKSPACE},
  {"delete", KEY_DELETE},      {"del", KEY_DELETE},         {"insert", KEY_INSERT},
  {"space", KEY_SPACE},        {"up", KEY_UP_ARROW},        {"down", KEY_DOWN_ARROW},
  {"left", KEY_LEFT_ARROW},    {"right", KEY_RIGHT_ARROW},  {"home", KEY_HOME},
  {"end", KEY_END},            {"pageup", KEY_PAGE_UP},     {"pagedown", KEY_PAGE_DOWN},
  {"capslock", KEY_CAPS_LOCK}, {"menu", KEY_MENU},          {"printscreen", KEY_PRINT_SCREEN},
  {"f1", KEY_F1},   {"f2", KEY_F2},   {"f3", KEY_F3},   {"f4", KEY_F4},   {"f5", KEY_F5},
  {"f6", KEY_F6},   {"f7", KEY_F7},   {"f8", KEY_F8},   {"f9", KEY_F9},   {"f10", KEY_F10},
  {"f11", KEY_F11}, {"f12", KEY_F12}, {"f13", KEY_F13}, {"f14", KEY_F14}, {"f15", KEY_F15},
  {"f16", KEY_F16}, {"f17", KEY_F17}, {"f18", KEY_F18}, {"f19", KEY_F19}, {"f20", KEY_F20},
  {"f21", KEY_F21}, {"f22", KEY_F22}, {"f23", KEY_F23}, {"f24", KEY_F24},
};

static bool isModifier(uint8_t code) {
  return code >= KEY_LEFT_CTRL && code <= KEY_RIGHT_GUI;
}

// A named key ("enter", "cmd", "f5") or one printable ASCII character ("a", "T", "/").
static bool parseKey(const char *name, uint8_t &code) {
  if (name == nullptr || name[0] == '\0') return false;
  if (name[1] == '\0') {
    char c = name[0];
    if (c >= 0x20 && c <= 0x7e) {
      code = (uint8_t)c;  // press() maps ASCII through the US layout (adds Shift for 'T')
      return true;
    }
    return false;
  }
  for (const KeyName &k : KEY_NAMES) {
    if (strcasecmp(name, k.name) == 0) {
      code = k.code;
      return true;
    }
  }
  return false;
}

static bool parseButton(JsonVariantConst v, uint8_t &button) {
  const char *name = v.isNull() ? "left" : v.as<const char *>();
  if (name == nullptr) return false;
  if (strcasecmp(name, "left") == 0) button = MOUSE_LEFT;
  else if (strcasecmp(name, "right") == 0) button = MOUSE_RIGHT;
  else if (strcasecmp(name, "middle") == 0) button = MOUSE_MIDDLE;
  else return false;
  return true;
}

// 0.0..1.0 (clamped) to the HID absolute range 0..32767.
static int16_t toAbs(float v) {
  if (!(v >= 0.0f)) v = 0.0f;  // also catches NaN
  if (v > 1.0f) v = 1.0f;
  return (int16_t)lroundf(v * 32767.0f);
}

static bool isNumber(JsonVariantConst v) {
  return v.is<float>() || v.is<int>();
}

static bool parsePoint(JsonVariantConst v, int16_t &x, int16_t &y) {
  if (!v.is<JsonArrayConst>() || v.size() != 2 || !isNumber(v[0]) || !isNumber(v[1])) return false;
  x = toAbs(v[0].as<float>());
  y = toAbs(v[1].as<float>());
  return true;
}

// ---- Actions ----------------------------------------------------------------
// Every action runs in two passes: run=false only validates (so a bad request,
// or a bad step anywhere in a sequence, sends nothing), run=true performs it.
// On failure, `status` is the HTTP status and `err` the reason.

static bool fail(Failure &f, int status, const String &err) {
  f.status = status;
  f.err = err;
  return false;
}

static void mouseMove(int16_t x, int16_t y, int8_t wheel = 0, int8_t pan = 0) {
  lastX = x;
  lastY = y;
  Mouse.move(x, y, wheel, pan);
}

static bool actType(JsonObjectConst a, bool run, Failure &f) {
  JsonVariantConst t = a["text"];
  if (!t.is<const char *>()) return fail(f, 400, "\"text\" must be a string");
  const char *text = t.as<const char *>();
  size_t n = strlen(text);
  if (n > MAX_TEXT) return fail(f, 413, "text longer than " + String(MAX_TEXT) + " chars; split it");
  for (size_t i = 0; i < n; i++) {
    uint8_t c = (uint8_t)text[i];
    bool ok = (c >= 0x20 && c <= 0x7e) || c == '\n' || c == '\t' || c == '\r';
    if (!ok) return fail(f, 422, "char at index " + String(i) + " is not US-ASCII; only US layout text can be typed");
  }
  uint32_t d = a["delay_ms"] | DEFAULT_TYPE_DELAY_MS;
  if (d > 200) d = 200;
  if (!run) return true;
  for (size_t i = 0; i < n; i++) {
    if (text[i] == '\r') continue;  // "\r\n" types a single Enter
    Keyboard.write((uint8_t)text[i]);
    if (d) delay(d);
  }
  return true;
}

// Presses the keys in order (modifiers first is the caller's job), holds, releases all.
static bool parseCombo(JsonVariantConst keys, uint8_t *codes, size_t &count, Failure &f) {
  if (!keys.is<JsonArrayConst>() || keys.size() == 0) return fail(f, 400, "\"keys\" must be a non-empty array");
  if (keys.size() > MAX_COMBO + 8) return fail(f, 400, "too many keys");
  count = 0;
  size_t normal = 0;
  for (JsonVariantConst k : keys.as<JsonArrayConst>()) {
    uint8_t code;
    if (!parseKey(k.as<const char *>(), code)) {
      return fail(f, 400, String("unknown key \"") + (k.as<const char *>() ? k.as<const char *>() : "?") + "\"");
    }
    if (!isModifier(code) && ++normal > MAX_COMBO) return fail(f, 400, "at most 6 non-modifier keys per combo");
    codes[count++] = code;
  }
  return true;
}

static bool actKeys(JsonObjectConst a, bool run, Failure &f) {
  uint8_t codes[MAX_COMBO + 8];
  size_t count;
  if (!parseCombo(a["keys"], codes, count, f)) return false;
  if (!run) return true;
  for (size_t i = 0; i < count; i++) Keyboard.press(codes[i]);
  delay(COMBO_HOLD_MS);
  Keyboard.releaseAll();
  return true;
}

static bool actMove(JsonObjectConst a, bool run, Failure &f) {
  if (!isNumber(a["x"]) || !isNumber(a["y"])) return fail(f, 400, "\"x\" and \"y\" must be numbers 0..1");
  if (!run) return true;
  mouseMove(toAbs(a["x"].as<float>()), toAbs(a["y"].as<float>()));
  return true;
}

static bool actClick(JsonObjectConst a, bool run, Failure &f) {
  bool hasX = !a["x"].isNull(), hasY = !a["y"].isNull();
  if (hasX != hasY) return fail(f, 400, "give both \"x\" and \"y\", or neither");
  if (hasX && (!isNumber(a["x"]) || !isNumber(a["y"]))) return fail(f, 400, "\"x\" and \"y\" must be numbers 0..1");
  uint8_t button;
  if (!parseButton(a["button"], button)) return fail(f, 400, "\"button\" must be left, right or middle");
  int count = a["count"] | 1;
  if (count < 1 || count > 3) return fail(f, 400, "\"count\" must be 1..3");
  if (!run) return true;
  if (hasX) {
    mouseMove(toAbs(a["x"].as<float>()), toAbs(a["y"].as<float>()));
    delay(30);
  }
  for (int i = 0; i < count; i++) {
    Mouse.press(button);
    delay(20);
    Mouse.release(button);
    if (i + 1 < count) delay(60);
  }
  return true;
}

static bool actDrag(JsonObjectConst a, bool run, Failure &f) {
  int16_t x0, y0, x1, y1;
  if (!parsePoint(a["from"], x0, y0) || !parsePoint(a["to"], x1, y1)) {
    return fail(f, 400, "\"from\" and \"to\" must be [x, y] with numbers 0..1");
  }
  uint8_t button;
  if (!parseButton(a["button"], button)) return fail(f, 400, "\"button\" must be left, right or middle");
  uint32_t duration = a["duration_ms"] | 300;
  if (duration < 50) duration = 50;
  if (duration > 5000) duration = 5000;
  if (!run) return true;
  mouseMove(x0, y0);
  delay(40);
  Mouse.press(button);
  delay(40);
  int steps = max(5, (int)(duration / 15));
  for (int i = 1; i <= steps; i++) {
    mouseMove(x0 + (int32_t)(x1 - x0) * i / steps, y0 + (int32_t)(y1 - y0) * i / steps);
    delay(duration / steps);
  }
  delay(40);
  Mouse.release(button);
  return true;
}

static bool actScroll(JsonObjectConst a, bool run, Failure &f) {
  int dy = a["dy"] | 0, dx = a["dx"] | 0;
  if (dy == 0 && dx == 0) return fail(f, 400, "give \"dy\" and/or \"dx\" in notches");
  if (abs(dy) > 50 || abs(dx) > 50) return fail(f, 400, "at most 50 notches per scroll");
  if (!run) return true;
  // One notch per report. HID wheel > 0 scrolls up, so dy (down-positive) is negated.
  int n = max(abs(dy), abs(dx));
  for (int i = 0; i < n; i++) {
    int8_t wheel = i < abs(dy) ? (dy > 0 ? -1 : 1) : 0;
    int8_t pan = i < abs(dx) ? (dx > 0 ? 1 : -1) : 0;
    mouseMove(lastX, lastY, wheel, pan);
    delay(25);
  }
  return true;
}

// A sequence step is one action; "hold": [keys] keeps modifiers down around it
// (e.g. {"hold": ["cmd"], "click": {...}} for cmd+click).
static bool actStep(JsonObjectConst s, bool run, Failure &f) {
  uint8_t hold[MAX_COMBO + 8];
  size_t holdCount = 0;
  if (!s["hold"].isNull() && !parseCombo(s["hold"], hold, holdCount, f)) return false;

  int kinds = 0;
  for (const char *k : {"keys", "text", "move", "click", "drag", "scroll", "sleep_ms"}) {
    if (!s[k].isNull()) kinds++;
  }
  if (kinds != 1) return fail(f, 400, "each step needs exactly one of keys, text, move, click, drag, scroll, sleep_ms");

  if (run)
    for (size_t i = 0; i < holdCount; i++) Keyboard.press(hold[i]);
  bool ok;
  if (!s["keys"].isNull()) ok = actKeys(s, run, f);
  else if (!s["text"].isNull()) ok = actType(s, run, f);
  else if (!s["sleep_ms"].isNull()) {
    uint32_t ms = s["sleep_ms"] | 0;
    ok = ms <= MAX_SLEEP_MS || fail(f, 400, "sleep_ms at most " + String(MAX_SLEEP_MS));
    if (ok && run) delay(ms);
  } else {
    const char *kind = !s["move"].isNull() ? "move" : !s["click"].isNull() ? "click" : !s["drag"].isNull() ? "drag" : "scroll";
    JsonObjectConst body = s[kind];
    if (body.isNull()) return fail(f, 400, String("\"") + kind + "\" must be an object");
    if (kind[0] == 'm') ok = actMove(body, run, f);
    else if (kind[0] == 'c') ok = actClick(body, run, f);
    else if (kind[0] == 'd') ok = actDrag(body, run, f);
    else ok = actScroll(body, run, f);
  }
  if (run && holdCount) Keyboard.releaseAll();
  return ok;
}

static bool actSequence(JsonObjectConst a, bool run, Failure &f) {
  JsonArrayConst steps = a["steps"];
  if (steps.isNull() || steps.size() == 0) return fail(f, 400, "\"steps\" must be a non-empty array");
  if (steps.size() > MAX_STEPS) return fail(f, 400, "at most " + String(MAX_STEPS) + " steps");
  size_t i = 0;
  for (JsonObjectConst s : steps) {
    if (s.isNull() || !actStep(s, run, f)) {
      if (s.isNull()) f = Failure{400, ""};
      f.err = "step " + String(i) + ": " + (f.err.length() ? f.err : String("must be an object"));
      return false;
    }
    i++;
  }
  return true;
}

static void releaseEverything() {
  Keyboard.releaseAll();
  Mouse.release(MOUSE_LEFT | MOUSE_RIGHT | MOUSE_MIDDLE);
}

// ---- HTTP -------------------------------------------------------------------

static void sendJson(int status, JsonDocument &doc) {
  String out;
  serializeJson(doc, out);
  server.send(status, "application/json", out);
}

static void sendError(int status, const String &err) {
  JsonDocument doc;
  doc["ok"] = false;
  doc["error"] = err;
  sendJson(status, doc);
}

static bool authorized() {
  static const String expected = String("Bearer ") + AI_HID_TOKEN;
  const String got = server.header("Authorization");
  // Constant-time compare over the expected length.
  uint8_t diff = got.length() != expected.length();
  for (size_t i = 0; i < expected.length(); i++) {
    diff |= (uint8_t)(i < got.length() ? got[i] : 0) ^ (uint8_t)expected[i];
  }
  return diff == 0;
}

static void handleAction(Action action) {
  if (!authorized()) return sendError(401, "missing or wrong bearer token");
  const String &body = server.arg("plain");
  if (body.length() > MAX_BODY) return sendError(413, "request body too large");
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, body.length() ? body : String("{}"));
  if (e) return sendError(400, String("bad JSON: ") + e.c_str());
  if (!doc.is<JsonObject>()) return sendError(400, "body must be a JSON object");
  JsonObjectConst a = doc.as<JsonObjectConst>();
  Failure f;
  if (!action(a, false, f)) return sendError(f.status, f.err);
  uint32_t t0 = millis();
  action(a, true, f);
  JsonDocument res;
  res["ok"] = true;
  res["ms"] = millis() - t0;
  sendJson(200, res);
}

static void handleStatus() {
  if (!authorized()) return sendError(401, "missing or wrong bearer token");
  JsonDocument doc;
  doc["ok"] = true;
  doc["version"] = FW_VERSION;
  doc["usb_mounted"] = (bool)USB;
  doc["ip"] = WiFi.localIP().toString();
  doc["rssi"] = WiFi.RSSI();
  doc["uptime_ms"] = millis();
  sendJson(200, doc);
}

static void handleRelease() {
  if (!authorized()) return sendError(401, "missing or wrong bearer token");
  releaseEverything();
  JsonDocument doc;
  doc["ok"] = true;
  sendJson(200, doc);
}

// ---- Setup / loop -------------------------------------------------------------

static bool wifiUp = false;

void setup() {
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);  // LED on (active low) until Wi-Fi is up

  USB.productName("USB Keyboard");
  Keyboard.begin();
  Mouse.begin();
  USB.begin();

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.setAutoReconnect(true);
  WiFi.begin(AI_HID_WIFI_SSID, AI_HID_WIFI_PASSWORD);

  const char *headers[] = {"Authorization"};
  server.collectHeaders(headers, 1);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/release", HTTP_POST, handleRelease);
  server.on("/type", HTTP_POST, [] { handleAction(actType); });
  server.on("/keys", HTTP_POST, [] { handleAction(actKeys); });
  server.on("/mouse/move", HTTP_POST, [] { handleAction(actMove); });
  server.on("/mouse/click", HTTP_POST, [] { handleAction(actClick); });
  server.on("/mouse/drag", HTTP_POST, [] { handleAction(actDrag); });
  server.on("/mouse/scroll", HTTP_POST, [] { handleAction(actScroll); });
  server.on("/sequence", HTTP_POST, [] { handleAction(actSequence); });
  server.onNotFound([] { sendError(404, "no such endpoint"); });
  server.begin();
}

void loop() {
  bool up = WiFi.status() == WL_CONNECTED;
  if (up != wifiUp) {
    wifiUp = up;
    digitalWrite(LED_BUILTIN, up ? HIGH : LOW);
    if (up) {
      MDNS.end();
      if (MDNS.begin(HOSTNAME)) MDNS.addService("http", "tcp", 80);
    }
  }
  server.handleClient();
  delay(2);
}
