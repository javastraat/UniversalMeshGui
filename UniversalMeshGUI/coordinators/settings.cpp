// settings.cpp — settings page (/settings) and login
//
// Settings come from secrets.h until they are saved on the page. From then on the saved ones count, until
// "Back to firmware settings". They are stored the way UniversalMesh itself stores them (UMConfig).
// The login is stored apart from that, so choosing a password does not freeze the settings.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include "secrets.h"
#include "settings.h"
#include "web/web.h"
#include "web/styles.h"

extern void setOtaPassword(const char* password);   // eth.cpp

#ifndef HOME_CHANNEL_SALT
  #define HOME_CHANNEL_SALT ""
#endif
#ifndef WEB_USER
  #define WEB_USER "admin"
#endif
#ifndef WEB_PASS
  #define WEB_PASS ""        // no password yet: the first visitor chooses one
#endif

constexpr size_t        MIN_PASSWORD   = 8;
constexpr size_t        MIN_KEY        = 16;       // for the channel that goes to MQTT
constexpr size_t        MAX_BODY       = 4096;
constexpr uint8_t       BOOT_BUTTON    = 0;
constexpr unsigned long BOOT_HOLD_MS   = 10000;
constexpr unsigned long LOCKOUT_MS     = 30000;
constexpr uint8_t       MAX_FAILURES   = 5;

static_assert(sizeof(WEB_PASS) == 1 || sizeof(WEB_PASS) > MIN_PASSWORD, "WEB_PASS must be at least 8 characters");

static UMNodeConfig _cfg;
static bool _saved        = false;   // _cfg comes from the settings page
static bool _wifiFallback = false;

// Written by setupLogin() at start and by the web server task, read by the web server task
static struct {
  char user[33];
  char password[65];
  char session[33];    // cookie value; new one with every new password, so that logs out all browsers
  bool openView;       // the dashboard can be viewed (not used) without login
} _login;

const UMNodeConfig& settings() { return _cfg; }
void settingsWifiFallback()    { _wifiFallback = true; }

// --- STORAGE ---
static void firmwareSettings(UMNodeConfig& cfg) {
  UMConfig::loadDefaults(cfg);
  strlcpy(cfg.wifiSsid,   WIFI_SSID,   sizeof(cfg.wifiSsid));
  strlcpy(cfg.wifiPass,   WIFI_PASS,   sizeof(cfg.wifiPass));
  strlcpy(cfg.mqttBroker, MQTT_BROKER, sizeof(cfg.mqttBroker));
  strlcpy(cfg.mqttUser,   MQTT_USER,   sizeof(cfg.mqttUser));
  strlcpy(cfg.mqttPass,   MQTT_PASS,   sizeof(cfg.mqttPass));
  cfg.mqttPort = MQTT_PORT;
  cfg.standaloneCoordinator = cfg.mqttBroker[0] == '\0';   // UniversalMesh's name for "no MQTT"
#if defined(MESH_LATITUDE) && defined(MESH_LONGITUDE)
  cfg.latitude  = MESH_LATITUDE;
  cfg.longitude = MESH_LONGITUDE;
#endif
#if defined(HOME_CHANNEL_NAME) && defined(HOME_CHANNEL_KEY)
  static_assert(sizeof(HOME_CHANNEL_NAME) > 1 && sizeof(HOME_CHANNEL_NAME) <= sizeof(UMChannelSlot::channelId),
                "HOME_CHANNEL_NAME must be 1 to 23 characters");
  static_assert(sizeof(HOME_CHANNEL_SALT) <= sizeof(UMChannelSlot::salt), "HOME_CHANNEL_SALT must be at most 31 characters");
  // Without a key of its own the channel would use the key every UniversalMesh board knows
  static_assert(sizeof(HOME_CHANNEL_KEY) > MIN_KEY && sizeof(HOME_CHANNEL_KEY) <= sizeof(UMChannelSlot::key),
                "HOME_CHANNEL_KEY must be 16 to 32 characters");
  UMChannelSlot& slot = cfg.channels[UM_WIJK_CHANNEL_SLOT];
  slot.enabled = true;
  strlcpy(slot.channelId, HOME_CHANNEL_NAME, sizeof(slot.channelId));
  strlcpy(slot.salt,      HOME_CHANNEL_SALT, sizeof(slot.salt));
  strlcpy(slot.key,       HOME_CHANNEL_KEY,  sizeof(slot.key));
#endif
  UMConfig::sanitize(cfg);
}

static void newSession(char out[33]) {
  for (int i = 0; i < 4; i++) snprintf(out + i * 8, 9, "%08lx", (unsigned long)esp_random());
}

void settingsLoad() {
  Preferences prefs;
  prefs.begin("umgui", false);
  // Our own mark: the board may still hold UniversalMesh settings from other firmware
  _saved = prefs.getBool("saved", false);
  _login.openView = prefs.getBool("view", false);
  if (prefs.isKey("pass")) {
    prefs.getString("user", _login.user,     sizeof(_login.user));
    prefs.getString("pass", _login.password, sizeof(_login.password));
  } else {
    strlcpy(_login.user,     WEB_USER, sizeof(_login.user));
    strlcpy(_login.password, WEB_PASS, sizeof(_login.password));
  }
  if (prefs.isKey("sess")) prefs.getString("sess", _login.session, sizeof(_login.session));
  prefs.end();

  static UMConfig stored;   // static: too large for the setup() stack
  if (_saved && stored.load() && stored.hasStoredConfig()) {
    _cfg = stored.data();
  } else {
    _saved = false;
    firmwareSettings(_cfg);
  }
  Serial.printf("[SETTINGS] From %s, login %s\n", _saved ? "the settings page" : "the firmware",
                _login.password[0] ? "set" : "not chosen yet");
  pinMode(BOOT_BUTTON, INPUT_PULLUP);
  setOtaPassword(_login.password);
}

static bool saveSettings(const UMNodeConfig& cfg) {
  static UMConfig store, check;
  if (!store.save(cfg) || !check.load() || !check.hasStoredConfig()) return false;
  // save() does not report a full or failing flash, so read back what would lock us out
  const UMNodeConfig& c = check.data();
  bool ok = !strcmp(c.wifiSsid, cfg.wifiSsid) && !strcmp(c.wifiPass, cfg.wifiPass) &&
            !strcmp(c.mqttBroker, cfg.mqttBroker) && !strcmp(c.mqttPass, cfg.mqttPass) && !strcmp(c.nodeName, cfg.nodeName) &&
            !strcmp(c.adminKey, cfg.adminKey);
  for (int i = UM_WIJK_CHANNEL_SLOT; i < UM_MAX_CHANNELS; i++) {
    ok = ok && c.channels[i].enabled == cfg.channels[i].enabled && !strcmp(c.channels[i].channelId, cfg.channels[i].channelId) &&
         !strcmp(c.channels[i].salt, cfg.channels[i].salt) && !strcmp(c.channels[i].key, cfg.channels[i].key);
  }
  Preferences prefs;
  prefs.begin("umgui", false);
  ok = ok && prefs.putBool("saved", true);
  prefs.end();
  return ok;
}

static bool saveLogin(const char* user, const char* password, bool openView) {
  bool newPassword = strcmp(password, _login.password) != 0;
  char session[33];
  strlcpy(session, _login.session, sizeof(session));
  if (newPassword || !session[0]) newSession(session);
  Preferences prefs;
  prefs.begin("umgui", false);
  bool ok = prefs.putString("user", user) && prefs.putString("sess", session) && prefs.putString("pass", password) &&
            prefs.putBool("view", openView);
  prefs.end();
  if (!ok) return false;
  strlcpy(_login.user,     user,     sizeof(_login.user));
  strlcpy(_login.password, password, sizeof(_login.password));
  strlcpy(_login.session,  session,  sizeof(_login.session));
  _login.openView = openView;
  if (newPassword) setOtaPassword(password);
  return true;
}

static void clearLogin() {
  Preferences prefs;
  prefs.begin("umgui", false);
  for (const char* key : {"user", "pass", "sess", "view"}) prefs.remove(key);
  prefs.end();
}

static void restartSoon() {   // after the answer has gone out
  xTaskCreate([](void*) { vTaskDelay(pdMS_TO_TICKS(800)); ESP.restart(); }, "restart", 2048, nullptr, 1, nullptr);
}

// Forgotten password: hold BOOT for 10 seconds. Whoever can press it could also flash the board over USB.
void loopSettings() {
  static unsigned long since = 0;
  if (digitalRead(BOOT_BUTTON) == HIGH) { since = 0; return; }
  if (!since) since = millis() | 1;
  if (millis() - since < BOOT_HOLD_MS) return;
  Serial.println("[SETTINGS] BOOT button: login cleared, restarting");
  clearLogin();
  while (digitalRead(BOOT_BUTTON) == LOW) delay(10);   // still held during the restart it would start the USB loader
  delay(100);
  ESP.restart();
}

// --- LOGIN ---
static struct Failures { uint32_t ip; uint8_t count; unsigned long at; } _failures[6];

static Failures* failuresOf(uint32_t ip) {
  for (Failures& f : _failures) if (f.count && f.ip == ip) return &f;
  return nullptr;
}

static bool lockedOut(uint32_t ip) {
  Failures* f = failuresOf(ip);
  if (f && millis() - f->at > LOCKOUT_MS) f->count = 0;
  return f && f->count >= MAX_FAILURES;
}

static void loginFailed(uint32_t ip) {
  Failures* f = failuresOf(ip);
  if (!f) {   // a free place, or else the oldest
    f = &_failures[0];
    for (Failures& g : _failures) {
      if (!g.count) { f = &g; break; }
      if (millis() - g.at > millis() - f->at) f = &g;
    }
    *f = { ip, 0, 0 };
  }
  f->count++;
  f->at = millis();
  if (f->count == MAX_FAILURES) addSerialLog(("[LOGIN] Too many wrong passwords from " + IPAddress(ip).toString()).c_str());
}

// Compares all characters, so the time taken does not tell how many were right
static bool same(const char* a, const char* b) {
  size_t la = strlen(a), lb = strlen(b);
  uint8_t diff = la != lb;
  for (size_t i = 0; i < la; i++) diff |= a[i] ^ b[lb ? i % lb : 0];
  return diff == 0;
}

static bool hasSession(AsyncWebServerRequest* request) {
  if (!_login.session[0] || !request->hasHeader("Cookie")) return false;
  String cookies = request->getHeader("Cookie")->value();
  for (int from = 0; from >= 0 && from < (int)cookies.length(); ) {
    int end = cookies.indexOf(';', from);
    String c = end < 0 ? cookies.substring(from) : cookies.substring(from, end);
    c.trim();
    if (c.startsWith("um_session=") && same(c.c_str() + 11, _login.session)) return true;
    from = end < 0 ? -1 : end + 1;
  }
  return false;
}

// Stands in front of every other route. It takes the requests that are not allowed, body and all, so that
// no other handler sees them. What is not listed here as open needs a login.
class LoginGuard : public AsyncWebHandler {
  enum Refusal : uint8_t { ALLOWED, SETUP, LOGIN, LOCKED, FOREIGN };

  static bool isOneOf(const String& url, std::initializer_list<const char*> list) {
    for (const char* u : list) if (url == u) return true;
    return false;
  }

  static Refusal check(AsyncWebServerRequest* request) {
    const String& url = request->url();
    bool get = request->method() == HTTP_GET;
    // The pages themselves hold no data
    if (get && isOneOf(url, {"/", "/settings", "/ui.js", "/manifest.json", "/favicon.ico", "/apple-touch-icon.png",
                             "/pwa-icon-192.png", "/pwa-icon-512.png"})) return ALLOWED;
    // Another website must not be able to use this browser's login
    if (!get && request->hasHeader("Origin")) {
      String origin = request->getHeader("Origin")->value();
      int host = origin.indexOf("://");
      if (host < 0 || !origin.substring(host + 3).equalsIgnoreCase(request->host())) return FOREIGN;
    }
    if (request->method() == HTTP_POST && isOneOf(url, {"/api/login", "/api/setup"})) return ALLOWED;   // they check for themselves
    if (!_login.password[0]) return SETUP;
    if (hasSession(request)) return ALLOWED;
    if (request->hasHeader("Authorization")) {   // scripts: curl -u name:password
      uint32_t ip = request->client()->remoteIP();
      if (lockedOut(ip)) return LOCKED;
      if (request->authenticate(_login.user, _login.password)) return ALLOWED;
      loginFailed(ip);
      return LOGIN;
    }
    if (get && _login.openView && isOneOf(url, {"/api/status", "/api/fast", "/api/nodes", "/api/log", "/api/serial", "/api/wijks"}))
      return ALLOWED;
    return LOGIN;
  }

 public:
  bool canHandle(AsyncWebServerRequest* request) override {
    Refusal why = check(request);
    if (why == ALLOWED) return false;
    if ((request->_tempObject = malloc(1))) *(uint8_t*)request->_tempObject = why;   // freed with the request
    return true;
  }
  void handleRequest(AsyncWebServerRequest* request) override {
    // No WWW-Authenticate header: that would make the browser open its own login popup
    switch (request->_tempObject ? *(uint8_t*)request->_tempObject : LOGIN) {
      case SETUP:   request->send(401, "application/json", "{\"error\":\"setup\"}"); break;
      case LOCKED:  request->send(429, "application/json", "{\"error\":\"Too many wrong passwords, wait 30 seconds\"}"); break;
      case FOREIGN: request->send(403, "application/json", "{\"error\":\"Request from another website\"}"); break;
      default:      request->send(401, "application/json", "{\"error\":\"login\"}");
    }
  }
};

// --- WEB ---
static void fail(AsyncWebServerRequest* request, int code, const char* why) {
  JsonDocument doc;
  doc["error"] = why;
  String out;
  serializeJson(doc, out);
  request->send(code, "application/json", out);
}

static void sendOk(AsyncWebServerRequest* request, bool cookie = false) {
  AsyncWebServerResponse* r = request->beginResponse(200, "application/json", "{\"status\":\"ok\"}");
  if (cookie) r->addHeader("Set-Cookie", String("um_session=") + _login.session + "; Path=/; Max-Age=31536000; HttpOnly; SameSite=Strict");
  request->send(r);
}

// POST route with a JSON object as body
static void onJson(AsyncWebServer& server, const char* url, void (*handler)(AsyncWebServerRequest*, JsonObjectConst)) {
  server.on(url, HTTP_POST,
    [handler](AsyncWebServerRequest* request) {   // the whole body is in
      JsonDocument doc;
      if (!request->_tempObject) return fail(request, request->contentLength() > MAX_BODY ? 413 : 400, "Empty or too large request");
      if (deserializeJson(doc, (const char*)request->_tempObject) || !doc.is<JsonObject>()) return fail(request, 400, "Invalid JSON");
      handler(request, doc.as<JsonObjectConst>());
    },
    nullptr,
    [](AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
      if (index == 0 && total <= MAX_BODY && !request->_tempObject) request->_tempObject = calloc(1, total + 1);
      if (request->_tempObject && index + len <= total) memcpy((char*)request->_tempObject + index, data, len);
    });
}

// Copies a text from the JSON; leaves dst alone when the JSON does not have it. False: too long or not a text.
static bool takeText(JsonVariantConst v, char* dst, size_t size) {
  if (v.isNull()) return true;
  if (!v.is<const char*>()) return false;
  const char* s = v.as<const char*>();
  if (strlen(s) >= size) return false;
  for (const char* p = s; *p; p++) if ((uint8_t)*p < 0x20 || *p == 0x7F) return false;
  strlcpy(dst, s, size);
  return true;
}

static void takeBool(JsonVariantConst v, bool& dst) { if (v.is<bool>()) dst = v.as<bool>(); }

static const char* checkLogin(const char* user, const char* password) {
  if (!user[0] || strchr(user, ':'))   return "Name is empty or has a colon in it";
  if (strlen(password) < MIN_PASSWORD) return "The password needs at least 8 characters";
  return nullptr;
}

static void onSetup(AsyncWebServerRequest* request, JsonObjectConst json) {
  if (_login.password[0]) return fail(request, 403, "This coordinator already has a login");
  char user[sizeof(_login.user)] = "", password[sizeof(_login.password)] = "";
  if (!takeText(json["user"], user, sizeof(user)) || !takeText(json["password"], password, sizeof(password)))
    return fail(request, 400, "Name (32) or password (64 characters) is too long");
  if (const char* bad = checkLogin(user, password)) return fail(request, 400, bad);
  if (!saveLogin(user, password, _login.openView))  return fail(request, 500, "Could not save the login");
  addSerialLog("[LOGIN] Password chosen");
  sendOk(request, true);
}

static void onLogin(AsyncWebServerRequest* request, JsonObjectConst json) {
  uint32_t ip = request->client()->remoteIP();
  if (!_login.password[0]) return fail(request, 401, "setup");
  if (lockedOut(ip))       return fail(request, 429, "Too many wrong passwords, wait 30 seconds");
  bool user = same(json["user"] | "", _login.user), password = same(json["password"] | "", _login.password);
  if (!user || !password) {
    loginFailed(ip);
    return fail(request, 403, "Wrong name or password");
  }
  if (Failures* f = failuresOf(ip)) f->count = 0;
  if (!_login.session[0]) {   // first login with WEB_PASS: keep only the session, so secrets.h still decides the password
    newSession(_login.session);
    Preferences prefs;
    prefs.begin("umgui", false);
    prefs.putString("sess", _login.session);
    prefs.end();
  }
  sendOk(request, true);
}

static void onAccount(AsyncWebServerRequest* request, JsonObjectConst json) {
  char user[sizeof(_login.user)], password[sizeof(_login.password)];
  bool openView = _login.openView;
  strlcpy(user, _login.user, sizeof(user));
  strlcpy(password, _login.password, sizeof(password));
  if (!takeText(json["user"], user, sizeof(user)) || !takeText(json["password"], password, sizeof(password)))
    return fail(request, 400, "Name (32) or password (64 characters) is too long");
  takeBool(json["openView"], openView);
  if (const char* bad = checkLogin(user, password)) return fail(request, 400, bad);
  if (!saveLogin(user, password, openView))         return fail(request, 500, "Could not save the login");
  addSerialLog("[LOGIN] Login changed");
  sendOk(request, true);
}

// Puts the changes in cfg. Returns what is wrong with them, or nullptr.
static const char* applySettings(JsonObjectConst json, UMNodeConfig& cfg) {
  if (!takeText(json["name"], cfg.nodeName, sizeof(cfg.nodeName)) || !cfg.nodeName[0]) return "Name must be 1 to 23 characters";
  for (auto pos : { std::make_pair("lat", &cfg.latitude), std::make_pair("lon", &cfg.longitude) }) {
    JsonVariantConst v = json[pos.first];
    if (v.isNull()) continue;
    float limit = pos.first[1] == 'a' ? 90 : 180;
    if (!v.is<float>() || !(fabsf(v.as<float>()) <= limit)) return "Position is not valid";
    *pos.second = v.as<float>();
  }

  JsonObjectConst wifi = json["wifi"];
  if (!takeText(wifi["ssid"], cfg.wifiSsid, sizeof(cfg.wifiSsid)))         return "Wi-Fi name is too long";
  if (!takeText(wifi["password"], cfg.wifiPass, sizeof(cfg.wifiPass)))     return "Wi-Fi password is too long";
  if (cfg.wifiPass[0] && strlen(cfg.wifiPass) < 8)                         return "A Wi-Fi password has at least 8 characters";

  JsonArrayConst channels = json["channels"];
  for (JsonObjectConst c : channels) {
    int i = c["slot"] | 0;
    if (i < UM_WIJK_CHANNEL_SLOT || i >= UM_MAX_CHANNELS) return "Unknown channel";
    UMChannelSlot& s = cfg.channels[i];
    takeBool(c["on"], s.enabled);
    if (!takeText(c["name"], s.channelId, sizeof(s.channelId))) return "A channel name can have 23 characters";
    if (!takeText(c["salt"], s.salt, sizeof(s.salt)))           return "A salt can have 31 characters";
    if (!takeText(c["key"], s.key, sizeof(s.key)))              return "A channel key can have 32 characters";
  }
  for (int i = UM_WIJK_CHANNEL_SLOT; i < UM_MAX_CHANNELS; i++) {
    const UMChannelSlot& s = cfg.channels[i];
    if (!s.enabled) continue;
    if (!s.channelId[0]) return "A channel that is on needs a name";
    if (UMCrypto::isPublicChannelName(s.channelId) || UMCrypto::isEmergencyChannelName(s.channelId))
      return "Channels 1 and 112 already exist, choose another name";
    for (int j = UM_WIJK_CHANNEL_SLOT; j < i; j++)
      if (cfg.channels[j].enabled && !strcmp(cfg.channels[j].channelId, s.channelId)) return "Two channels have the same name";
  }

  JsonObjectConst mqtt = json["mqtt"];
  if (mqtt["on"].is<bool>()) cfg.standaloneCoordinator = !mqtt["on"].as<bool>();
  if (!takeText(mqtt["host"], cfg.mqttBroker, sizeof(cfg.mqttBroker)))   return "MQTT server name is too long";
  if (!takeText(mqtt["user"], cfg.mqttUser, sizeof(cfg.mqttUser)))       return "MQTT user is too long";
  if (!takeText(mqtt["password"], cfg.mqttPass, sizeof(cfg.mqttPass)))   return "MQTT password is too long";
  if (!mqtt["port"].isNull()) {
    long port = mqtt["port"] | 0L;
    if (port < 1 || port > 65535) return "MQTT port must be 1 to 65535";
    cfg.mqttPort = port;
  }
  if (!mqtt["slot"].isNull()) {
    int slot = mqtt["slot"] | 0;
    if (slot < UM_WIJK_CHANNEL_SLOT || slot >= UM_MAX_CHANNELS) return "Unknown MQTT channel";
    cfg.mqttChannelSlot = slot;
  }
  if (!cfg.standaloneCoordinator) {
    if (!cfg.mqttBroker[0]) return "MQTT needs a server";
    const UMChannelSlot& s = cfg.channels[cfg.mqttChannelSlot];
    if (s.enabled && strlen(s.key) < MIN_KEY) return "The channel that goes to MQTT needs a key of at least 16 characters";
  }

  JsonObjectConst lora = json["lora"];
  takeBool(lora["on"], cfg.loraWtwEnabled);
  takeBool(lora["roaming"], cfg.allowRoaming);
  if (!takeText(lora["adminKey"], cfg.adminKey, sizeof(cfg.adminKey)) || (cfg.adminKey[0] && strlen(cfg.adminKey) < 6))
    return "The admin key must be 6 to 32 characters";   // what a repeater accepts
  if (!lora["hops"].isNull()) {
    int hops = lora["hops"] | 0;
    if (hops < 1 || hops > 7) return "Hops must be 1 to 7";
    cfg.maxLoRaHops = hops;
  }
  takeBool(json["cluster"]["on"], cfg.clusterMode);
  if (!takeText(json["cluster"]["name"], cfg.clusterName, sizeof(cfg.clusterName)) || !cfg.clusterName[0])
    return "Cluster name must be 1 to 15 characters";
  return nullptr;
}

static void onSettings(AsyncWebServerRequest* request, JsonObjectConst json) {
  static UMNodeConfig next;   // static: large, and only this task uses it
  next = _cfg;
  if (const char* bad = applySettings(json, next)) return fail(request, 400, bad);
  if (!saveSettings(next)) return fail(request, 500, "Could not save the settings");
  addSerialLog("[SETTINGS] Saved, restarting");
  sendOk(request);
  restartSoon();
}

// Passwords and keys never go to the browser, only whether there is one
static void sendSettings(AsyncWebServerRequest* request) {
  JsonDocument doc;
  doc["saved"]          = _saved;
  doc["wifiFallback"]   = _wifiFallback;
  doc["name"]           = _cfg.nodeName;
  doc["lat"]            = serialized(String(_cfg.latitude, 6));
  doc["lon"]            = serialized(String(_cfg.longitude, 6));
  doc["wifi"]["ssid"]   = _cfg.wifiSsid;
  doc["wifi"]["hasPassword"] = _cfg.wifiPass[0] != '\0';
  JsonObject mqtt = doc["mqtt"].to<JsonObject>();
  mqtt["on"]   = !_cfg.standaloneCoordinator;
  mqtt["host"] = _cfg.mqttBroker;
  mqtt["port"] = _cfg.mqttPort;
  mqtt["user"] = _cfg.mqttUser;
  mqtt["hasPassword"] = _cfg.mqttPass[0] != '\0';
  mqtt["slot"] = _cfg.mqttChannelSlot;
  JsonObject lora = doc["lora"].to<JsonObject>();
  lora["on"]      = _cfg.loraWtwEnabled;
  lora["hops"]    = _cfg.maxLoRaHops;
  lora["roaming"] = _cfg.allowRoaming;
  lora["hasAdminKey"] = _cfg.adminKey[0] != '\0';
  doc["cluster"]["on"]   = _cfg.clusterMode;
  doc["cluster"]["name"] = _cfg.clusterName;
  JsonArray channels = doc["channels"].to<JsonArray>();
  for (int i = UM_WIJK_CHANNEL_SLOT; i < UM_MAX_CHANNELS; i++) {
    JsonObject c = channels.add<JsonObject>();
    c["slot"]   = i;
    c["on"]     = _cfg.channels[i].enabled;
    c["name"]   = _cfg.channels[i].channelId;
    c["salt"]   = _cfg.channels[i].salt;
    c["hasKey"] = _cfg.channels[i].key[0] != '\0';
  }
  doc["login"]["user"]     = _login.user;
  doc["login"]["openView"] = _login.openView;
  String out;
  serializeJson(doc, out);
  request->send(200, "application/json", out);
}

extern const char SETTINGS_HTML[];

void setupSettingsWeb(AsyncWebServer& server) {
  server.addHandler(new LoginGuard());
  server.on("/settings", HTTP_GET, [](AsyncWebServerRequest* request) { request->send(200, "text/html", SETTINGS_HTML); });
  onJson(server, "/api/login",   onLogin);
  onJson(server, "/api/setup",   onSetup);
  server.on("/api/account/remove", HTTP_POST, [](AsyncWebServerRequest* request) {
    clearLogin();
    addSerialLog("[LOGIN] Login removed, restarting");
    sendOk(request);
    restartSoon();
  });
  onJson(server, "/api/account", onAccount);
  server.on("/api/session", HTTP_GET, [](AsyncWebServerRequest* request) { sendOk(request); });   // the guard did the check
  server.on("/api/logout", HTTP_POST, [](AsyncWebServerRequest* request) {
    AsyncWebServerResponse* r = request->beginResponse(200, "application/json", "{\"status\":\"ok\"}");
    r->addHeader("Set-Cookie", "um_session=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
    request->send(r);
  });
  // Before /api/settings: that route also matches everything below its own path
  server.on("/api/settings/reset", HTTP_POST, [](AsyncWebServerRequest* request) {
    Preferences prefs;
    prefs.begin("umgui", false);
    prefs.remove("saved");
    prefs.end();
    static UMConfig store;
    store.reset();   // also removes the stored keys and passwords
    addSerialLog("[SETTINGS] Back to the firmware settings, restarting");
    sendOk(request);
    restartSoon();
  });
  onJson(server, "/api/settings", onSettings);
  server.on("/api/settings", HTTP_GET, sendSettings);
}

const char SETTINGS_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html data-theme="dark">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width,initial-scale=1">
  <title>UniversalMesh settings</title>
  <link rel="icon" href="/favicon.ico">
)rawliteral"
WEB_CSS
R"rawliteral(
  <script src="/ui.js"></script>
</head>
<body>
  <nav class="navbar">
    <span class="nav-brand"><span class="dot"></span>&nbsp;UniversalMesh</span>
    <div class="nav-actions"><a class="btn btn-secondary" href="/">Dashboard</a></div>
  </nav>
  <div class="container">
  <h1>Settings</h1>
  <div id="note" class="card" style="display:none;margin-bottom:15px"></div>
  <form id="form" style="display:none" autocomplete="off">
  <div class="grid" style="grid-template-columns:repeat(auto-fit,minmax(min(100%,420px),1fr))">
    <div class="card">
      <h2>This Wijk</h2>
      <label class="field">Name other Wijks see<input class="sel" id="name" maxlength="23" required></label>
      <div class="two">
        <label class="field">Latitude<input class="sel" id="lat" inputmode="decimal"></label>
        <label class="field">Longitude<input class="sel" id="lon" inputmode="decimal"></label>
      </div>
      <p class="sub">Other Wijks can see the position. 0 and 0 = keep it to yourself.</p>
    </div>
    <div class="card">
      <h2>Wi-Fi</h2>
      <label class="field">Network name<input class="sel" id="wifi-ssid" maxlength="32"></label>
      <div class="secret" id="wifi-password" data-label="Password" data-max="64"></div>
      <p class="sub">Only used without a network cable. If this Wi-Fi does not work at start, the one in the firmware is tried.</p>
    </div>
    <div class="card">
      <h2>MQTT</h2>
      <label class="check"><input type="checkbox" id="mqtt-on"> Use MQTT</label>
      <div class="two">
        <label class="field">Server<input class="sel" id="mqtt-host" maxlength="63"></label>
        <label class="field">Port<input class="sel" id="mqtt-port" type="number" min="1" max="65535"></label>
      </div>
      <label class="field">User<input class="sel" id="mqtt-user" maxlength="64"></label>
      <div class="secret" id="mqtt-password" data-label="Password" data-max="64"></div>
      <label class="field">Channel that goes to MQTT<select class="sel" id="mqtt-slot"></select></label>
    </div>
    <div class="card">
      <h2>Other Wijks</h2>
      <label class="check"><input type="checkbox" id="lora-on"> LoRa link to other Wijks</label>
      <label class="field">Most hops for our messages (1 to 7)<input class="sel" id="lora-hops" type="number" min="1" max="7"></label>
      <label class="check"><input type="checkbox" id="lora-roaming"> Pass on data of visiting sensors to their own Wijk</label>
      <label class="check"><input type="checkbox" id="cluster-on"> Cluster: work together with other coordinators in this building over ESP-NOW</label>
      <label class="field">Cluster name (the same on all of them)<input class="sel" id="cluster-name" maxlength="15"></label>
      <div class="secret" id="admin-key" data-label="Repeater admin key (6 to 32 characters)" data-max="32"></div>
      <p class="sub">With the same key as on your repeater, the dashboard can restart it or start its Bluetooth update.</p>
    </div>
  </div>
  <div class="grid" id="channels"></div>
  <p class="sub" style="margin-bottom:15px">Channels 1 (public) and 112 (emergency) are always there. Boards on the same channel need the same name, salt and key. Without a key, everyone who knows the name and salt can read and send on it.</p>
  <div class="card" style="margin-bottom:15px">
    <div class="modal-buttons" style="margin-top:0">
      <button type="button" class="btn btn-secondary" id="reset">Back to firmware settings</button>
      <button type="submit" class="btn btn-primary">Save and restart</button>
    </div>
  </div>
  </form>
  <form id="login" class="card" style="display:none" autocomplete="off">
    <h2>Login</h2>
    <div class="two">
      <label class="field">Name<input class="sel" id="login-user" maxlength="32" required autocomplete="username" autocapitalize="none"></label>
      <label class="field">New password<input class="sel" id="login-password" type="password" maxlength="64" placeholder="empty = keep" autocomplete="new-password"></label>
    </div>
    <label class="field">New password again<input class="sel" id="login-again" type="password" maxlength="64" autocomplete="new-password"></label>
    <label class="check"><input type="checkbox" id="login-open"> Everyone on this network may view the dashboard, also messages on private channels. Changing or sending anything still needs the login.</label>
    <p class="sub">A new password logs out all other browsers. It also counts for firmware updates over the network (espota). Forgotten it? Hold the BOOT button on the board for 10 seconds.</p>
    <div class="modal-buttons">
      <button type="button" class="btn btn-secondary" id="login-remove">Remove login</button>
      <button type="button" class="btn btn-secondary" id="logout">Log out</button>
      <button type="submit" class="btn btn-primary">Save login</button>
    </div>
  </form>
  </div>
<script>
const $=id=>document.getElementById(id);
const el=(tag,cls,text)=>{const e=document.createElement(tag);if(cls)e.className=cls;if(text)e.textContent=text;return e;};
// Field for a password or key: it is never shown. Untouched = keep, "Remove" = make it empty
function secret(box,has,random){
  const l=el('label','field',box.dataset.label), i=el('input','sel'), row=el('div','secret-row');
  i.maxLength=box.dataset.max; i.autocomplete='off'; i.autocapitalize='none'; i.spellcheck=false;
  const hint=()=>i.placeholder=box.remove_?'will be removed':has?'set, empty = keep':'not set';
  box.remove_=false; i.oninput=()=>{box.remove_=false;hint();};
  row.appendChild(i);
  const button=(t,f)=>{const b=el('button','btn btn-secondary',t);b.type='button';b.onclick=f;row.appendChild(b);};
  if(random) button('New',()=>{i.value=[...crypto.getRandomValues(new Uint8Array(16))].map(b=>b.toString(16).padStart(2,'0')).join('');i.oninput();});
  if(has) button('Remove',()=>{i.value='';box.remove_=true;hint();});
  l.appendChild(row); box.replaceChildren(l); hint();
  box.get=()=>i.value?i.value:box.remove_?'':undefined;   // undefined is left out of the JSON
}
function channelCard(c){
  const card=el('div','card'), title=c.slot===2?'Home channel (sensors)':'Extra channel '+(c.slot-2);
  card.appendChild(el('h2','',title));
  const on=el('label','check'), box=el('input'); box.type='checkbox'; box.checked=c.on; on.append(box,' On'); card.appendChild(on);
  const field=(t,v,max)=>{const l=el('label','field',t),i=el('input','sel');i.value=v;i.maxLength=max;i.autocapitalize='none';l.appendChild(i);card.appendChild(l);return i;};
  const name=field('Name',c.name,23), salt=field('Salt (may be empty)',c.salt,31), key=el('div','secret');
  key.dataset.label='Key (16 to 32 characters)'; key.dataset.max=32; secret(key,c.hasKey,true); card.appendChild(key);
  if(c.slot===2) card.appendChild(el('p','sub','Changed name, salt or key? Your sensors need the same ones, or they lose this coordinator.'));
  name.addEventListener('input',mqttChannels); box.addEventListener('change',mqttChannels);
  card.get=()=>({slot:c.slot,on:box.checked,name:name.value.trim(),salt:salt.value,key:key.get()}); card.title_=title;
  return card;
}
function mqttChannels(){
  const s=$('mqtt-slot'), keep=s.value;
  s.replaceChildren(...[...$('channels').children].map(c=>{const v=c.get();const o=el('option','',c.title_+': '+(v.on&&v.name?v.name:'off'));o.value=v.slot;return o;}));
  if(keep) s.value=keep;
}
function show(d){
  $('name').value=d.name; $('lat').value=d.lat; $('lon').value=d.lon;
  $('wifi-ssid').value=d.wifi.ssid; secret($('wifi-password'),d.wifi.hasPassword);
  $('mqtt-on').checked=d.mqtt.on; $('mqtt-host').value=d.mqtt.host; $('mqtt-port').value=d.mqtt.port; $('mqtt-user').value=d.mqtt.user;
  secret($('mqtt-password'),d.mqtt.hasPassword);
  $('channels').replaceChildren(...d.channels.map(channelCard)); mqttChannels(); $('mqtt-slot').value=d.mqtt.slot;
  $('lora-on').checked=d.lora.on; $('lora-hops').value=d.lora.hops; $('lora-roaming').checked=d.lora.roaming; secret($('admin-key'),d.lora.hasAdminKey);
  $('cluster-on').checked=d.cluster.on; $('cluster-name').value=d.cluster.name;
  $('login-user').value=d.login.user; $('login-open').checked=d.login.openView;
  const n=$('note'); n.style.display='';
  n.textContent=(d.saved?'These settings were saved on this page. Changes in secrets.h have no effect until you go back to the firmware settings.'
    :'These settings come from the firmware (secrets.h). Once you save here, the saved ones count.')
    +(d.wifiFallback?' The saved Wi-Fi did not work, so the board uses the Wi-Fi from the firmware.':'');
  $('reset').style.display=d.saved?'':'none';
  $('form').style.display=$('login').style.display='';
}
const post=(url,body)=>fetch(url,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body||{})});
const number=(id,what)=>{const t=$(id).value.trim().replace(',','.'),n=Number(t);if(!t||!isFinite(n))throw new Error(what+' is not a number');return n;};
async function restarted(){
  modal({title:'Restarting',text:'The board is restarting, this takes about 20 seconds. With other network settings it may get another address.',cancel:'Close'});
  await new Promise(r=>setTimeout(r,6000));
  for(;;){
    try{ if((await fetch_('/ui.js',{cache:'no-store',signal:AbortSignal.timeout(2500)})).ok) break; }catch(e){}
    await new Promise(r=>setTimeout(r,1500));
  }
  location.reload();
}
async function send(url,body){
  try{ const bad=await errorOf(await post(url,body)); if(bad){ infoModal('Not saved',bad); return false; } return true; }
  catch(e){ infoModal('Not saved','No answer from the coordinator'); return false; }
}
$('form').onsubmit=async e=>{
  e.preventDefault();
  let body;
  try{ body={name:$('name').value.trim(),lat:number('lat','Latitude'),lon:number('lon','Longitude'),
    wifi:{ssid:$('wifi-ssid').value,password:$('wifi-password').get()},
    mqtt:{on:$('mqtt-on').checked,host:$('mqtt-host').value.trim(),port:number('mqtt-port','MQTT port'),user:$('mqtt-user').value,password:$('mqtt-password').get(),slot:Number($('mqtt-slot').value)},
    lora:{on:$('lora-on').checked,hops:number('lora-hops','Most hops'),roaming:$('lora-roaming').checked,adminKey:$('admin-key').get()},
    cluster:{on:$('cluster-on').checked,name:$('cluster-name').value.trim()},
    channels:[...$('channels').children].map(c=>c.get())};
  }catch(x){ infoModal('Not saved',x.message); return; }
  if(!await confirmModal('Save and restart?','The board restarts with the new settings.','Save and restart')) return;
  if(await send('/api/settings',body)) restarted();
};
$('reset').onclick=async()=>{
  if(await confirmModal('Back to firmware settings?','Everything saved on this page is removed, except the login. The board restarts with the settings from secrets.h.','Remove and restart',true)
     &&await send('/api/settings/reset')) restarted();
};
$('login').onsubmit=async e=>{
  e.preventDefault();
  const p=$('login-password').value;
  if(p!==$('login-again').value){ infoModal('Not saved','The passwords are not the same'); return; }
  if(!await send('/api/account',{user:$('login-user').value.trim(),password:p||undefined,openView:$('login-open').checked})) return;
  $('login-password').value=$('login-again').value='';
  infoModal('Saved','The login is saved.');
};
$('login-remove').onclick=async()=>{
  if(await confirmModal('Remove the login?','The board restarts without a password. The next visitor on this network chooses a new one, so do this only when you give the board to someone or choose a new login right away.','Remove and restart',true)
     &&await send('/api/account/remove')) restarted();
};
$('logout').onclick=async()=>{ if(await send('/api/logout')) location.href='/'; };
(async()=>{ try{ const r=await fetch('/api/settings',{method:'GET'}); if(r.ok) show(await r.json()); }catch(e){ infoModal('No answer','The coordinator does not answer. Reload the page to try again.'); } })();
</script>
</body></html>
)rawliteral";
