#include <Arduino.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <esp_wifi.h>
#include <ArduinoJson.h>
#include "secrets.h"
#include "UniversalMesh.h"
#include "web/web.h"
#include "settings.h"
#include "../home_search.h"

#ifndef MESH_HOSTNAME
  #define MESH_HOSTNAME "universalmesh"
#endif
#ifndef MESH_NETWORK
  #define MESH_NETWORK "mesh"
#endif
#ifndef UM_PLUGIN_LORA_EX
  #error "This coordinator uses the UniversalMesh LoRa link: build it with -D UM_PLUGIN_LORA_EX (see coordinators.ini)"
#endif

#include <ETH.h>
#include <Preferences.h>
#include <esp_now.h>
#include <PubSubClient.h>
extern void setupETH();
extern void loopETH();
extern bool   isEthConnected();
extern bool   isEthLinkUp();
extern bool   isOtaInProgress();
extern String getEthSubnet();
extern String getEthDNS();
extern bool   isNtpSynced();
extern String getNtpTimeStr();

// --- MQTT client ---
static WiFiClient    _mqttNetClient;
static PubSubClient  _mqtt(_mqttNetClient);
static unsigned long _mqttLastAttempt = 0;
constexpr unsigned long MQTT_RECONNECT_MS     = 5000;     // first retry; doubles up to the maximum while the broker is away
constexpr unsigned long MQTT_RECONNECT_MAX_MS = 300000;
static unsigned long _mqttRetryMs = MQTT_RECONNECT_MS;
static volatile bool _mqttUp = false;                       // copy for the web server task
static unsigned long _mqttLastCoordPub = 0;
constexpr unsigned long MQTT_COORD_PUB_MS = 60000;

// Home Assistant can publish here to send a message, see onMqttMessage()
#define MQTT_LORA_TX_TOPIC MESH_NETWORK "/" MESH_HOSTNAME "/lora/tx"

// Publish queue — enqueued from ESP-NOW callback task, drained in loop()
#define MQTT_QUEUE_SIZE 8
struct MqttPub { char topic[96]; char payload[2 * UM_MAX_PAYLOAD_SIZE + 1]; };  // room for a binary v2 payload as hex
static MqttPub _mqttQueue[MQTT_QUEUE_SIZE];
static int     _mqttQHead = 0;
static int     _mqttQTail = 0;

static Preferences _prefs;
static uint8_t _meshChannel = 1;  // default

static uint8_t loadMeshChannel() {
  _prefs.begin("mesh", true);
  uint8_t ch = _prefs.getUChar("channel", 1);
  _prefs.end();
  return (ch >= 1 && ch <= 13) ? ch : 1;
}

uint8_t getMeshChannel() { return _meshChannel; }

void setMeshChannel(uint8_t ch) {
  if (ch < 1 || ch > 13) return;
  _meshChannel = ch;
  // Persist
  _prefs.begin("mesh", false);
  _prefs.putUChar("channel", ch);
  _prefs.end();
  // Apply to radio
  esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
  // Update ESP-NOW broadcast peer
  static const uint8_t broadcast[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, broadcast, 6);
  peer.channel = ch;
  esp_now_mod_peer(&peer);
  Serial.printf("[MESH] Channel changed to %d\n", ch);
}

// --- ROUTING TABLE ---
#define MAX_NODES 20

struct KnownNode {
  uint8_t       mac[6];
  unsigned long lastSeen;
  bool          active;
  char          name[32];
  bool          v2;          // node speaks protocol v2
  bool          readingName; // name comes from a reading, the node has not announced it: only for the dashboard
};
KnownNode meshNodes[MAX_NODES];

// Register or refresh a node seen via ESP-NOW
void updateNodeTable(uint8_t* mac) {
  for (int i = 0; i < MAX_NODES; i++) {
    if (meshNodes[i].active && memcmp(meshNodes[i].mac, mac, 6) == 0) {
      meshNodes[i].lastSeen  = millis();
      return;
    }
  }
  for (int i = 0; i < MAX_NODES; i++) {
    if (!meshNodes[i].active) {
      memcpy(meshNodes[i].mac, mac, 6);
      meshNodes[i].lastSeen  = millis();
      meshNodes[i].active    = true;
      char discMsg[80];
      snprintf(discMsg, sizeof(discMsg), "[ROUTING] New node (ESP-NOW): %02X:%02X:%02X:%02X:%02X:%02X",
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
      Serial.println(discMsg);
      addSerialLog(discMsg);
      return;
    }
  }
}

// Called from onMeshMessage (ESP-NOW task) — no network I/O, just a memcpy into the queue.
// Must be called with _dataMutex held so meshNodes[] is safe to read.
static void mqttEnqueue(MeshPacket* packet) {
  if (packet->type != MESH_TYPE_DATA) return;
  if (packet->appId != 0x01 && packet->appId != 0x05 && packet->appId != 0x06) return;

  int next = (_mqttQHead + 1) % MQTT_QUEUE_SIZE;
  if (next == _mqttQTail) return; // queue full, drop

  // Resolve node identifier: name if known, compact MAC otherwise
  char nodeId[32] = {0};
  for (int i = 0; i < MAX_NODES; i++) {
    if (meshNodes[i].active && memcmp(meshNodes[i].mac, packet->srcMac, 6) == 0) {
      // Not a name from a reading: the topic of a node would change under whoever is subscribed to it
      if (meshNodes[i].name[0] && !meshNodes[i].readingName) strncpy(nodeId, meshNodes[i].name, sizeof(nodeId) - 1);
      break;
    }
  }
  if (!nodeId[0]) {
    snprintf(nodeId, sizeof(nodeId), "%02x%02x%02x%02x%02x%02x",
             packet->srcMac[0], packet->srcMac[1], packet->srcMac[2],
             packet->srcMac[3], packet->srcMac[4], packet->srcMac[5]);
  }

  MqttPub& msg = _mqttQueue[_mqttQHead];
  snprintf(msg.topic, sizeof(msg.topic), "%s/%s/nodes/%s/%02x",
           MESH_NETWORK, MESH_HOSTNAME, nodeId, packet->appId);
  if (packet->appId == 0x05) {
    strcpy(msg.payload, "1");
  } else {
    uint8_t len = packet->payloadLen < 200 ? packet->payloadLen : 200;
    memcpy(msg.payload, packet->payload, len);
    msg.payload[len] = '\0';
  }
  _mqttQHead = next;
}

// Queue a v2 packet from the Home channel. The topic uses the MAC, not the node name: names are registered on the
// public channel by anyone, the MAC is covered by the Home channel's authentication.
// Must be called with _dataMutex held.
static void mqttEnqueueHome(const MeshPacketV2* packet, const uint8_t* payload, size_t len) {
  int next = (_mqttQHead + 1) % MQTT_QUEUE_SIZE;
  if (next == _mqttQTail) return; // queue full, drop
  MqttPub& msg = _mqttQueue[_mqttQHead];
  snprintf(msg.topic, sizeof(msg.topic), "%s/%s/nodes/%02x%02x%02x%02x%02x%02x/%02x",
           MESH_NETWORK, MESH_HOSTNAME,
           packet->srcMac[0], packet->srcMac[1], packet->srcMac[2],
           packet->srcMac[3], packet->srcMac[4], packet->srcMac[5], packet->appId);
  if (len > UM_MAX_PAYLOAD_SIZE) len = UM_MAX_PAYLOAD_SIZE;
  if (packet->payloadType == UM_PAYLOAD_SENSOR_BINARY) {
    msg.payload[0] = '\0';
    for (size_t i = 0; i < len; i++) snprintf(msg.payload + i * 2, 3, "%02X", payload[i]);
  } else {
    memcpy(msg.payload, payload, len);
    msg.payload[len] = '\0';
  }
  _mqttQHead = next;
}

// Called from loop() — safe context for network I/O.
static void mqttDrain() {
  lockMeshData();
  int head = _mqttQHead;
  unlockMeshData();
  while (_mqttQTail != head) {
    if (_mqtt.publish(_mqttQueue[_mqttQTail].topic, _mqttQueue[_mqttQTail].payload)) {
      Serial.printf("[MQTT] %s → %s\n", _mqttQueue[_mqttQTail].topic, _mqttQueue[_mqttQTail].payload);
    } else {
      if (!_mqtt.connected()) break;   // keep it for after the reconnect
      Serial.printf("[MQTT] Dropped, publish failed: %s\n", _mqttQueue[_mqttQTail].topic);  // must not block the rest
    }
    _mqttQTail = (_mqttQTail + 1) % MQTT_QUEUE_SIZE;
  }
}

// Publish coordinator runtime telemetry so MQTT consumers can monitor the bridge itself,
// not only data forwarded from mesh nodes.
static void mqttPublishCoordinatorData(bool force = false) {
  if (!_mqtt.connected()) return;
  unsigned long now = millis();
  if (!force && (now - _mqttLastCoordPub < MQTT_COORD_PUB_MS)) return;

  char topic[96];
  char payload[280];
  bool ethOk = isEthConnected();
  bool wifiOk = WiFi.status() == WL_CONNECTED;
  String ip = ethOk ? ETH.localIP().toString() : WiFi.localIP().toString();
  int rssi = wifiOk ? WiFi.RSSI() : 0;
  String ts = isNtpSynced() ? getNtpTimeStr() : String("unsynced");
  ts.replace(" ", "T");

  snprintf(topic, sizeof(topic), "%s/%s/coordinator/status", MESH_NETWORK, MESH_HOSTNAME);
  snprintf(payload, sizeof(payload),
           "{\"name\":\"%s\",\"ts\":\"%s\",\"uptime_s\":%lu,\"heap\":%u,\"mesh_ch\":%u,\"wifi_connected\":%s,\"eth_connected\":%s,\"rssi\":%d,\"ip\":\"%s\"}",
           MESH_HOSTNAME,
           ts.c_str(),
           now / 1000UL,
           ESP.getFreeHeap(),
           getMeshChannel(),
           wifiOk ? "true" : "false",
           ethOk ? "true" : "false",
           rssi,
           ip.c_str());

  if (_mqtt.publish(topic, payload, true)) {
    _mqttLastCoordPub = now;
    Serial.printf("[MQTT] %s -> %s\n", topic, payload);
  }
}

static void mqttConnect() {
  _mqttUp = _mqtt.connected();
  if (_mqttUp || settings().standaloneCoordinator) return;   // the latter: MQTT is off
  if (!isEthConnected() && WiFi.status() != WL_CONNECTED) return;
  unsigned long now = millis();
  if (now - _mqttLastAttempt < _mqttRetryMs) return;
  _mqttLastAttempt = now;
  Serial.printf("[MQTT] Connecting to %s:%u...", settings().mqttBroker, settings().mqttPort);
  // With the MAC: the broker disconnects a client when another one comes in under the same name
  String clientId = "mesh-" + String(MESH_HOSTNAME) + "-" + WiFi.macAddress();
  clientId.replace(":", "");
  char availabilityTopic[96];
  snprintf(availabilityTopic, sizeof(availabilityTopic), "%s/%s/coordinator/availability", MESH_NETWORK, MESH_HOSTNAME);
  const char* user = settings().mqttUser[0] ? settings().mqttUser : nullptr;
  const char* pass = settings().mqttPass[0] ? settings().mqttPass : nullptr;
  if (_mqtt.connect(clientId.c_str(), user, pass, availabilityTopic, 1, true, "offline")) {
    Serial.println(" OK");
    _mqttUp      = true;
    _mqttRetryMs = MQTT_RECONNECT_MS;
    _mqtt.publish(availabilityTopic, "online", true);
    mqttPublishCoordinatorData(true);
    _mqtt.subscribe(MQTT_LORA_TX_TOPIC);
    Serial.printf("[MQTT] Subscribed to %s\n", MQTT_LORA_TX_TOPIC);
  } else {
    // Each attempt holds up loop(), so try less often while the broker stays away
    _mqttLastAttempt = millis();
    _mqttRetryMs     = min(_mqttRetryMs * 2, MQTT_RECONNECT_MAX_MS);
    Serial.printf(" failed rc=%d, next try in %lus\n", _mqtt.state(), _mqttRetryMs / 1000);
  }
}

AsyncWebServer server(80);
UniversalMesh mesh;

// {"name":"ulanzi-mesh","temp":25.5}: a v1 node announces its name every 2 minutes, so after a restart of the
// coordinator its readings are often the first to tell the name. False when there is no name in it.
static bool nameFromReading(const uint8_t* payload, size_t len, char* name, size_t size) {
  JsonDocument filter, doc;
  filter["name"] = true;
  if (deserializeJson(doc, (const char*)payload, len, DeserializationOption::Filter(filter))) return false;
  const char* found = doc["name"] | "";
  if (!found[0]) return false;
  strlcpy(name, found, size);
  return true;
}

// Called by the mesh library for v1 packets. These stay on ESP-NOW: only v2 packets go over LoRa.
void onMeshMessage(MeshPacket* packet, uint8_t* senderMac) {
  lockMeshData();
  updateNodeTable(packet->srcMac);
  logPacket(packet->type, senderMac, packet->srcMac, packet->appId, packet->payload, packet->payloadLen);

  // 0x06 announce payload is the plain node name — store it in the routing table
  if (packet->appId == 0x06 && packet->payloadLen > 0) {
    for (int i = 0; i < MAX_NODES; i++) {
      if (meshNodes[i].active && memcmp(meshNodes[i].mac, packet->srcMac, 6) == 0) {
        uint8_t nlen = packet->payloadLen < 31 ? packet->payloadLen : 31;
        memcpy(meshNodes[i].name, packet->payload, nlen);
        meshNodes[i].name[nlen] = '\0';
        meshNodes[i].readingName = false;
        break;
      }
    }
  } else if (packet->type == MESH_TYPE_DATA && packet->appId == 0x01) {
    for (int i = 0; i < MAX_NODES; i++) {
      if (!meshNodes[i].active || memcmp(meshNodes[i].mac, packet->srcMac, 6) != 0) continue;
      size_t len = packet->payloadLen < sizeof(packet->payload) ? packet->payloadLen : sizeof(packet->payload);
      if (!meshNodes[i].name[0] && nameFromReading(packet->payload, len, meshNodes[i].name, sizeof(meshNodes[i].name))) {
        meshNodes[i].readingName = true;
      }
      break;
    }
  }
  unlockMeshData();

  char payloadStr[201] = {0};
  uint8_t len = packet->payloadLen < 200 ? packet->payloadLen : 200;
  memcpy(payloadStr, packet->payload, len);
  char logMsg[256];
  snprintf(logMsg, sizeof(logMsg), "[ESPNOW RX] type=0x%02X src=%02X:%02X:%02X:%02X:%02X:%02X appId=0x%02X payload=%s",
           packet->type,
           senderMac[0], senderMac[1], senderMac[2],
           senderMac[3], senderMac[4], senderMac[5],
           packet->appId, payloadStr);
  Serial.println(logMsg);
  addSerialLog(logMsg);

  lockMeshData();
  mqttEnqueue(packet);
  unlockMeshData();
}

// --- PROTOCOL V2 ---
static bool _homeChannelReady = false;
static int  _mqttSlot = -1;          // channel that goes to MQTT, -1 = none

static void setupMeshConfig() {
  mesh.configureFromConfig(settings());
  _homeChannelReady = mesh.channelAt(UM_WIJK_CHANNEL_SLOT).valid;
  // Only a channel with a key of its own: without one everybody could write to the broker
  int slot = settings().mqttChannelSlot;
  if (!settings().standaloneCoordinator && slot >= UM_WIJK_CHANNEL_SLOT && slot < UM_MAX_CHANNELS &&
      mesh.channelAt(slot).valid && settings().channels[slot].key[0]) _mqttSlot = slot;
  Serial.printf("[HOME] Home channel '%s', channel for MQTT '%s'\n",
                _homeChannelReady ? mesh.channelAt(UM_WIJK_CHANNEL_SLOT).channelName : "none",
                _mqttSlot >= 0 ? mesh.channelAt(_mqttSlot).channelName : "none");
}

// Called by the mesh library (from loop()) for v2 packets on a channel we can read: 1, 112 or one of our own.
// The library has checked the packet's authentication code by now. Only one of our own goes to MQTT, so nobody
// outside can write to the broker through channel 1 or 112. Packets from other Wijks arrive over LoRa.
static void onMeshMessageV2(const MeshPacketV2* packet, const uint8_t* payload, size_t len, bool is112,
                            const uint8_t* senderMac) {
  if (isHomeSearch(mesh, packet, len, HOME_SEARCH_ANSWER)) return;   // another coordinator with our Home key
  if (isHomeSearch(mesh, packet, len, HOME_SEARCH_ASK)) {
    const uint8_t local[6] = {0};
    bool ok = mesh.sendV2Dial(mesh.channelAt(UM_WIJK_CHANNEL_SLOT).channelName, local, packet->srcMac,
                              HOME_SEARCH_ANSWER, 0x00, payload, len);
    char line[80], mac[18];
    umMacToString(packet->srcMac, mac);
    snprintf(line, sizeof(line), "[HOME] %s searches its coordinator: %s", mac, ok ? "answered" : "answer NOT SENT");
    Serial.println(line);
    addSerialLog(line);
    return;
  }

  int slot = mesh.findChannelSlotByHash(packet->channelHash);
  const char* channel = slot >= 0 ? mesh.channelAt(slot).channelName : "?";
  bool ownWijk = umMacIsZero(packet->originWijkMac) || umMacEqual(packet->originWijkMac, mesh.localMac());
  // A Wijk's own messages have its MAC as source: those belong in the Wijk list, not in the node table
  bool isNode = ownWijk && !mesh.wijkDirectory().find(packet->srcMac);

  lockMeshData();
  if (isNode) {
    updateNodeTable(const_cast<uint8_t*>(packet->srcMac));
    for (int i = 0; i < MAX_NODES; i++) {
      if (meshNodes[i].active && umMacEqual(meshNodes[i].mac, packet->srcMac)) meshNodes[i].v2 = true;
    }
  }
  logPacketV2(packet->payloadType, senderMac ? senderMac : packet->srcMac, packet->srcMac, packet->appId,
              payload, len, channel, ownWijk ? nullptr : packet->originWijkMac, is112);
  if (_mqttSlot >= 0 && slot == _mqttSlot && !is112 &&
      !umHasFlag(packet, UM_FLAG_UNENCRYPTED_HAM) && !umHasFlag(packet, UM_FLAG_PRIORITY_EMERGENCY)) {
    mqttEnqueueHome(packet, payload, len);
  }
  unlockMeshData();

  char logMsg[256];
  snprintf(logMsg, sizeof(logMsg), "[V2 RX]%s ch=%s type=0x%02X src=%02X:%02X:%02X:%02X:%02X:%02X appId=0x%02X payload=%.*s",
           is112 ? " *112*" : "", channel, packet->payloadType,
           packet->srcMac[0], packet->srcMac[1], packet->srcMac[2],
           packet->srcMac[3], packet->srcMac[4], packet->srcMac[5],
           packet->appId, packet->payloadType == UM_PAYLOAD_SENSOR_BINARY ? 0 : (int)len, (const char*)payload);
  Serial.println(logMsg);
  addSerialLog(logMsg);
}

// The library changes its Wijk and client lists from loop(); the web server runs in another task.
// So loop() copies them once a second and the web server only reads the copy.
static UMWijkEntry   _wijkSnap[WijkDirectory::CAPACITY];
static size_t        _wijkSnapCount = 0;
static size_t        _v2ClientCount = 0;
static volatile bool _wijkDiscoverRequested = false;
static struct { uint32_t tx, rx, airtimeMs, budgetMs; int16_t rssi; } _loraSnap = {};

// Status pages: another Wijk (a repeater on a roof, for example) sends one when it is asked, over LoRa. The library
// keeps the last few; the web server reads this copy. Asking also goes through loop(), like messages.
// A repeater with our admin key also takes the commands reboot and dfu, and confirms them with such a page.
struct WijkPage {
  uint8_t       wijk[6];
  unsigned long receivedMs;
  char          text[UM_MAX_PAYLOAD_SIZE + 1];
};
static WijkPage      _pages[4];
static size_t        _pageCount = 0;
struct WijkRequest {
  uint8_t wijk[6];
  uint8_t op;                                // 0 = status page, else UM_ADMIN_OP_*
};
static QueueHandle_t _pageQueue = nullptr;   // of WijkRequest

static void copyWijkPage(const uint8_t* wijk) {
  uint32_t ageMs = 0;
  const char* text = mesh.wijkPage(wijk, &ageMs);
  if (!text || _pageCount >= sizeof(_pages) / sizeof(_pages[0])) return;
  for (size_t i = 0; i < _pageCount; i++) if (umMacEqual(_pages[i].wijk, wijk)) return;
  WijkPage& p = _pages[_pageCount++];
  umMacCopy(p.wijk, wijk);
  p.receivedMs = millis() - ageMs;
  strlcpy(p.text, text, sizeof(p.text));
}

static void loopWijkPages() {
  static uint8_t  asked[6] = {};
  static uint32_t version = 0;
  WijkRequest r;
  if (_pageQueue && xQueueReceive(_pageQueue, &r, 0) == pdTRUE) {
    umMacCopy(asked, r.wijk);
    // As with messages: only the router knows whether LoRa took it
    uint32_t before = mesh.wtwRouter().stats().forwardedToLoRa;
    bool sent = r.op ? mesh.sendWijkAdmin(r.wijk, r.op) == UniversalMesh::ADMIN_SENT : mesh.requestWijkPage(r.wijk);
    sent = sent && mesh.wtwRouter().stats().forwardedToLoRa != before;
    char mac[18], line[80];
    umMacToString(r.wijk, mac);
    if (r.op) snprintf(line, sizeof(line), "[LORA] Command %s to %s: %s", umAdminOpName(r.op), mac, sent ? "sent" : "NOT SENT");
    else      snprintf(line, sizeof(line), "[LORA] Status page of %s: %s", mac, sent ? "asked" : "request NOT SENT");
    Serial.println(line);
    addSerialLog(line);
  }
  if (mesh.pageVersion() == version) return;
  version = mesh.pageVersion();
  lockMeshData();
  _pageCount = 0;
  if (!umMacIsZero(asked)) copyWijkPage(asked);   // first, it may have left the directory
  for (size_t i = 0; i < _wijkSnapCount; i++) copyWijkPage(_wijkSnap[i].wijkMac);
  unlockMeshData();
}

static void loopWijks() {
  static unsigned long lastSync = 0;
  if (_wijkDiscoverRequested) {
    _wijkDiscoverRequested = false;
    mesh.triggerWijkDiscovery();
  }
  if (millis() - lastSync < 1000) return;
  lastSync = millis();

  lockMeshData();
  _loraSnap = { mesh.stats().loraTxPackets, mesh.stats().loraRxPackets,
                mesh.wtwRouter().dutyCycle().usedMsInWindow(millis()), mesh.wtwRouter().dutyCycle().getHourlyBudgetMs(),
                mesh.stats().lastLoRaRssi };
  _wijkSnapCount = 0;
  for (size_t i = 0; i < WijkDirectory::CAPACITY; i++) {
    const UMWijkEntry* e = mesh.wijkDirectory().at(i);
    if (e && e->valid) _wijkSnap[_wijkSnapCount++] = *e;
  }
  // Registered v2 clients: put them in the node table under the name they registered with
  _v2ClientCount = mesh.clientDirectory().count();
  for (size_t i = 0; i < ClientDirectory::CAPACITY; i++) {
    const UMClientEntry* c = mesh.clientDirectory().at(i);
    if (!c || !c->valid || c->isRoaming) continue;
    KnownNode* node = nullptr;
    for (int n = 0; n < MAX_NODES; n++) {
      if (meshNodes[n].active && umMacEqual(meshNodes[n].mac, c->clientMac)) node = &meshNodes[n];
    }
    if (!node) {
      updateNodeTable(const_cast<uint8_t*>(c->clientMac));
      for (int n = 0; n < MAX_NODES; n++) {
        if (meshNodes[n].active && umMacEqual(meshNodes[n].mac, c->clientMac)) node = &meshNodes[n];
      }
      if (!node) continue;   // table full
      node->lastSeen = c->lastSeenMs;
    }
    node->v2 = true;
    if ((int32_t)(c->lastSeenMs - node->lastSeen) > 0) node->lastSeen = c->lastSeenMs;
    if (c->nodeName[0]) snprintf(node->name, sizeof(node->name), "%.*s", (int)sizeof(c->nodeName), c->nodeName);
  }
  unlockMeshData();
}

// Messages from the dashboard or MQTT. The web server runs in another task, so loop() does the sending.
struct ChatMessage {
  char    channel[sizeof(UMChannelSlot::channelId)];
  uint8_t wijk[6];                        // zero = this Wijk, broadcast = all Wijks
  uint8_t client[6];                      // broadcast = everyone
  char    text[UM_MAX_PAYLOAD_SIZE + 1];
};
static QueueHandle_t _chatQueue = nullptr;

static void loopChat() {
  ChatMessage m;
  if (!_chatQueue || xQueueReceive(_chatQueue, &m, 0) != pdTRUE) return;
  bool    is112  = strcmp(m.channel, UM_CHANNEL_112_NAME) == 0;   // always goes to every Wijk
  bool    remote = !is112 && !umMacIsZero(m.wijk) && !umMacEqual(m.wijk, mesh.localMac());
  bool    all    = is112 || umMacIsBroadcast(m.wijk);
  uint8_t type   = is112 ? UM_PAYLOAD_EMERGENCY_TEXT : UM_PAYLOAD_CHAT_TEXT;
  // sendV2Dial() does not tell whether LoRa took the message (radio off, or this hour's airtime used up); the router does
  uint32_t loraBefore = mesh.wtwRouter().stats().forwardedToLoRa;
  bool ok     = mesh.sendV2Dial(m.channel, m.wijk, m.client, type, 0x01, (const uint8_t*)m.text, strlen(m.text));
  bool onLora = mesh.wtwRouter().stats().forwardedToLoRa != loraBefore;
  if (remote && !all && !onLora) ok = false;
  const char* note = !ok ? "[NOT SENT] " : (all && !onLora) ? "[THIS WIJK ONLY] " : "";
  String shown = String(note) + m.text;
  lockMeshData();
  logPacketV2(type, mesh.localMac(), mesh.localMac(), 0x01, (const uint8_t*)shown.c_str(), shown.length(), m.channel,
              nullptr, is112, !umMacIsBroadcast(m.client) ? m.client : remote ? m.wijk : nullptr);
  unlockMeshData();
  char line[96];
  snprintf(line, sizeof(line), "[V2 TX] ch=%s %u bytes %s%s", m.channel, (unsigned)strlen(m.text),
           ok ? "sent" : "NOT SENT", ok && onLora ? " (LoRa)" : ok && all ? " (this Wijk only)" : "");
  Serial.println(line);
  addSerialLog(line);
}

// Checks a message and queues it for loopChat(). Returns nullptr when queued, otherwise what is wrong with it.
static const char* queueChat(const char* channel, const char* text, const char* wijk, const char* client) {
  static const char* const BUSY = "busy, try again";
  ChatMessage m = {};
  if (!text[0])                           return "empty message";
  if (strlen(text) > UM_MAX_PAYLOAD_SIZE) return "message too long";
  if (!channel[0] || strlen(channel) >= sizeof(m.channel) || mesh.findChannelSlotByName(channel) < 0)
                                          return "unknown channel";
  if (wijk[0] && !umParseMacString(wijk, m.wijk))       return "invalid wijk";
  umMacSetBroadcast(m.client);
  if (client[0] && !umParseMacString(client, m.client)) return "invalid client";
  strlcpy(m.channel, channel, sizeof(m.channel));
  strlcpy(m.text,    text,    sizeof(m.text));
  return _chatQueue && xQueueSend(_chatQueue, &m, 0) == pdTRUE ? nullptr : BUSY;
}

// POST /api/send {"channel":"home","text":"...","wijk":"AA:BB:CC:DD:EE:FF","client":"AA:BB:CC:DD:EE:FF"}
// Without wijk: this Wijk (FF:FF:FF:FF:FF:FF = all Wijks). Without client: everyone there.
static void setupSendApi(AsyncWebServer& server) {
  _chatQueue = xQueueCreate(4, sizeof(ChatMessage));
  server.on("/api/send", HTTP_POST,
    [](AsyncWebServerRequest *request) {
      if (request->contentLength() == 0) request->send(400, "application/json", "{\"error\":\"empty request\"}");
    },
    nullptr,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
      auto fail = [request](int code, const char* why) {
        request->send(code, "application/json", String("{\"error\":\"") + why + "\"}");
      };
      if (index != 0) return;
      if (len != total) return fail(413, "request too large");
      JsonDocument doc;
      if (deserializeJson(doc, data, len)) return fail(400, "invalid JSON");
      const char* error = queueChat(doc["channel"] | "", doc["text"] | "", doc["wijk"] | "", doc["client"] | "");
      if (error) return fail(strncmp(error, "busy", 4) == 0 ? 429 : 400, error);
      request->send(200, "application/json", "{\"status\":\"queued\"}");
    });
}

// Message on MQTT_LORA_TX_TOPIC: plain text, or the same JSON as /api/send ("payload" and "dest" work too, as before).
// Unless the JSON says otherwise it goes to all Wijks on the Home channel. Called from loop().
static void onMqttMessage(const char* topic, byte* payload, unsigned int length) {
  char buf[400];
  if (length == 0 || length >= sizeof(buf)) return;
  memcpy(buf, payload, length);
  buf[length] = '\0';
  JsonDocument doc;
  if (deserializeJson(doc, buf) || !doc.is<JsonObject>()) {
    doc.clear();
    doc["text"] = buf;
  }
  const char* channel = doc["channel"] | (_homeChannelReady ? mesh.channelAt(UM_WIJK_CHANNEL_SLOT).channelName : "");
  const char* error = strcmp(channel, UM_CHANNEL_112_NAME) == 0 ? "no 112 from MQTT"   // a wrong automation would alarm every Wijk
    : queueChat(channel, doc["text"] | (doc["payload"] | ""), doc["wijk"] | "FF:FF:FF:FF:FF:FF", doc["client"] | (doc["dest"] | ""));
  char line[96];
  snprintf(line, sizeof(line), "[MQTT] Message for channel '%.23s': %s", channel, error ? error : "queued");
  Serial.println(line);
  addSerialLog(line);
}

// Queues a request for the status page of a Wijk (op 0) or a command for a repeater (UM_ADMIN_OP_*).
// Returns nullptr when queued, otherwise why not.
static const char* queueWijkRequest(const char* wijk, uint8_t op) {
  static uint8_t       lastWijk[6] = {};   // only used by the web server's task
  static unsigned long lastMs = 0;
  WijkRequest r = {};
  r.op = op;
  if (!umParseMacString(wijk, r.wijk)) return "invalid wijk";
  if (op && !mesh.hasAdminKey())       return "no admin key set (Settings)";
  if (op && time(nullptr) < (time_t)UM_ADMIN_MIN_TIME) return "clock not set yet (no NTP)";   // it is part of the signature
  if (!mesh.isLoRaExActive())          return "LoRa is off";
  lockMeshData();
  bool known = false, repeater = false;
  for (size_t i = 0; i < _wijkSnapCount && !known; i++) {
    known    = umMacEqual(_wijkSnap[i].wijkMac, r.wijk);
    repeater = known && _wijkSnap[i].role == MESH_WTW_REPEATER;
  }
  bool noAirtime = _loraSnap.budgetMs && _loraSnap.airtimeMs >= _loraSnap.budgetMs;
  unlockMeshData();
  if (!known)    return "unknown wijk";
  if (op && !repeater) return "not a repeater";
  if (noAirtime) return "this hour's airtime is used up";
  if (!op && umMacEqual(lastWijk, r.wijk) && millis() - lastMs < 10000) return "just asked, wait 10 seconds";   // it would not answer
  if (!_pageQueue || xQueueSend(_pageQueue, &r, 0) != pdTRUE) return "busy, try again";
  if (op) return nullptr;
  umMacCopy(lastWijk, r.wijk);
  lastMs = millis();
  return nullptr;
}

// The same as in the UniversalMesh firmware, so that programs for one work with the other:
// POST /wijk_page, form field wijkMac: ask for the page -> {"ok":true}. The answer takes some seconds.
// GET /wijk_page?wijkMac=...: the last page received -> {"ok":true,"ageSec":4,"text":"..."}
// POST /wijk_admin, form fields wijkMac and op (reboot or dfu): command for a repeater; it confirms with a page.
static void setupWijkPageApi(AsyncWebServer& server) {
  _pageQueue = xQueueCreate(1, sizeof(WijkRequest));
  static auto answer = [](AsyncWebServerRequest *request, const char* error) {
    request->send(200, "application/json", error ? String("{\"ok\":false,\"error\":\"") + error + "\"}" : String("{\"ok\":true}"));
  };
  server.on("/wijk_page", HTTP_POST, [](AsyncWebServerRequest *request) {
    answer(request, queueWijkRequest(request->arg("wijkMac").c_str(), 0));
  });
  server.on("/wijk_admin", HTTP_POST, [](AsyncWebServerRequest *request) {
    String op = request->arg("op");
    uint8_t code = op == "reboot" ? UM_ADMIN_OP_REBOOT : op == "dfu" ? UM_ADMIN_OP_DFU_BLE : 0;
    answer(request, code ? queueWijkRequest(request->arg("wijkMac").c_str(), code) : "unknown command");
  });
  server.on("/wijk_page", HTTP_GET, [](AsyncWebServerRequest *request) {
    JsonDocument doc;
    doc["ok"] = false;
    uint8_t mac[6];
    if (umParseMacString(request->arg("wijkMac").c_str(), mac)) {
      lockMeshData();
      for (size_t i = 0; i < _pageCount; i++) {
        if (!umMacEqual(_pages[i].wijk, mac)) continue;
        doc["ok"]     = true;
        doc["ageSec"] = (millis() - _pages[i].receivedMs) / 1000;
        doc["text"]   = String(_pages[i].text);   // a copy: the page can be replaced after the unlock
      }
      unlockMeshData();
    }
    String out;
    serializeJson(doc, out);
    request->send(200, "application/json", out);
  });
}

static void setupWijkApi(AsyncWebServer& server) {
  // Registered before /api/wijks: that handler also matches everything below its own path
  server.on("/api/wijks/discover", HTTP_POST, [](AsyncWebServerRequest *request) {
    static unsigned long last = 0;
    if (last && millis() - last < 5000) {   // every Wijk in range answers: do not let a busy page flood the air
      request->send(429, "application/json", "{\"status\":\"too_soon\"}");
      return;
    }
    last = millis();
    _wijkDiscoverRequested = true;
    request->send(200, "application/json", "{\"status\":\"discovery_initiated\"}");
  });

  server.on("/api/wijks", HTTP_GET, [](AsyncWebServerRequest *request) {
    JsonDocument doc;
    char mac[18];
    umMacToString(mesh.localMac(), mac);
    doc["mac"]     = mac;
    doc["name"]    = mesh.nodeName();
    doc["cluster"] = mesh.isClusterModeEnabled();
    doc["home"]    = _homeChannelReady ? mesh.channelAt(UM_WIJK_CHANNEL_SLOT).channelName : "";
    JsonArray own = doc["channels"].to<JsonArray>();   // our own extra channels, besides Home
    for (int i = UM_WIJK_CHANNEL_SLOT + 1; i < UM_MAX_CHANNELS; i++) {
      if (mesh.channelAt(i).valid) own.add(mesh.channelAt(i).channelName);
    }
    doc["mqtt"]    = (bool)_mqttUp;
    doc["mqtt_on"] = !settings().standaloneCoordinator;
    doc["send"]    = true;   // this coordinator has /api/send
    doc["pages"]   = true;   // and /wijk_page
    doc["admin"]   = mesh.hasAdminKey();   // /wijk_admin can be used
    JsonObject lora = doc["lora"].to<JsonObject>();
    lora["on"]     = settings().loraWtwEnabled;
    lora["active"] = mesh.isLoRaExActive();
    lora["mhz"]    = serialized(String(UM_LORA_FREQ_MHZ, 3));
    JsonArray arr = doc["wijks"].to<JsonArray>();
    lockMeshData();
    lora["tx"]        = _loraSnap.tx;
    lora["rx"]        = _loraSnap.rx;
    lora["rssi"]      = _loraSnap.rssi;        // of the last packet heard, 0 = none yet
    lora["airtime_s"] = _loraSnap.airtimeMs / 1000;   // sent in the past hour
    lora["budget_s"]  = _loraSnap.budgetMs / 1000;    // allowed per hour
    doc["clients"] = _v2ClientCount;
    unsigned long now = millis();
    for (size_t i = 0; i < _wijkSnapCount; i++) {
      const UMWijkEntry& e = _wijkSnap[i];
      JsonObject o = arr.add<JsonObject>();
      char name[sizeof(e.wijkName) + 1];
      snprintf(name, sizeof(name), "%.*s", (int)sizeof(e.wijkName), e.wijkName);
      umMacToString(e.wijkMac, mac);
      o["mac"]     = mac;
      o["name"]    = name;
      umMacToString(e.nextHopMac, mac);
      o["via"]     = mac;
      o["role"]    = e.role;
      o["band"]    = e.loraBand;
      o["hops"]    = e.hops;
      o["clients"] = e.clientCount;
      o["rssi"]    = e.rssi;
      o["lat"]     = serialized(String(e.latE7 / 1e7, 5));
      o["lon"]     = serialized(String(e.lonE7 / 1e7, 5));
      o["age_s"]   = (now - e.lastSeenMs) / 1000;
    }
    unlockMeshData();
    String out;
    serializeJson(doc, out);
    request->send(200, "application/json", out);
  });
}

static bool _usingWifi = false;   // no cable at startup, so we joined Wi-Fi

// The cable can come up after we joined Wi-Fi: a slow switch, or plugged in later. With both connected, answers to the
// cable's address leave over Wi-Fi and get lost, and Wi-Fi decides the mesh channel. So leave Wi-Fi then.
static void loopCable() {
  if (!_usingWifi || !isEthConnected()) return;
  _usingWifi = false;
  _mqtt.disconnect();                   // it runs over Wi-Fi; mqttConnect() connects again over the cable
  WiFi.disconnect(false, false, 1000);  // radio stays on for ESP-NOW
  esp_wifi_set_ps(WIFI_PS_NONE);
  _meshChannel = loadMeshChannel();
  mesh.transport().setChannel(_meshChannel);
  uint8_t channel = 0;
  wifi_second_chan_t second;
  esp_wifi_get_channel(&channel, &second);
  char line[96];
  snprintf(line, sizeof(line), "[ETH] Cable is up (%s): left Wi-Fi, mesh on channel %u",
           ETH.localIP().toString().c_str(), channel);
  Serial.println(line);
  addSerialLog(line);
}

static bool joinWifi(const char* ssid, const char* password) {
  if (!ssid[0]) return false;
  constexpr unsigned long WIFI_TIMEOUT_MS = 15000;
  Serial.printf("[WIFI] Connecting to %s\n", ssid);
  WiFi.begin(ssid, password);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && !isEthConnected() && millis() - start < WIFI_TIMEOUT_MS) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();
  return WiFi.status() == WL_CONNECTED;
}

void setup() {
  Serial.begin(115200);
  
  // ESP32-C6 Hardware USB CDC Wait
  uint32_t t = millis();
  while (!Serial && (millis() - t) < 5000) { delay(10); }

  Serial.println("\n=== MESH MASTER BRIDGE INITIALIZING ===");

  settingsLoad();

  WiFi.setHostname(MESH_HOSTNAME);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);  // keep radio on for ESP-NOW but don't join any AP

  // --- ETH Elite: Ethernet first, WiFi fallback ---
  setupETH();

  // Phase 1: wait up to 20s for a cable (link up); some switches need more than 7s
  Serial.print("[ETH] Waiting for cable");
  unsigned long ethStart = millis();
  while (!isEthLinkUp() && (millis() - ethStart) < 20000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  // Phase 2: cable detected — wait up to 60s for DHCP
  if (isEthLinkUp()) {
    Serial.print("[ETH] Cable detected, waiting for IP");
    ethStart = millis();
    while (!isEthConnected() && (millis() - ethStart) < 60000) {
      delay(500);
      Serial.print(".");
    }
    Serial.println();
  }

  uint8_t chan;
  if (isEthConnected()) {
    Serial.printf("[ETH] Online! IP: %s\n", ETH.localIP().toString().c_str());
    esp_wifi_set_ps(WIFI_PS_NONE);
    _meshChannel = loadMeshChannel();
    chan = _meshChannel;
    Serial.printf("[MESH] Using channel %d (from NVS)\n", chan);
    esp_wifi_set_channel(chan, WIFI_SECOND_CHAN_NONE);
  } else {
    Serial.println("[ETH] No link — falling back to WiFi...");
    _usingWifi = true;
    const UMNodeConfig& cfg = settings();
    if (!joinWifi(cfg.wifiSsid, cfg.wifiPass) && !isEthConnected() && (strcmp(cfg.wifiSsid, WIFI_SSID) || strcmp(cfg.wifiPass, WIFI_PASS))) {
      // A typing mistake on the settings page must not make the board unreachable
      WiFi.disconnect();
      if (joinWifi(WIFI_SSID, WIFI_PASS)) {
        settingsWifiFallback();
        addSerialLog("[WIFI] Saved Wi-Fi does not work, using the one in the firmware");
      }
    }

    if (WiFi.status() == WL_CONNECTED) {
      esp_wifi_set_ps(WIFI_PS_NONE);
      Serial.printf("[WIFI] Connected! IP: %s\n", WiFi.localIP().toString().c_str());
    } else {
      Serial.println("[WIFI] Connection failed! Running offline.");
    }
    chan = (WiFi.status() == WL_CONNECTED) ? WiFi.channel() : 6;
  }

  // --- MQTT ---
  _mqtt.setServer(settings().mqttBroker, settings().mqttPort);
  _mqtt.setBufferSize(640);               // topic + largest payload; the default 256 is too small for both
  _mqttNetClient.setConnectionTimeout(2000);
  _mqtt.setSocketTimeout(1);  // 1s max — fast enough to recover, short enough not to stall loop()
  _mqtt.setCallback(onMqttMessage);
  mqttConnect();

  // 2. Initialize Universal Mesh on the Router's Channel
  setupMeshConfig();
  if (mesh.begin(chan, MESH_WTW_GATEWAY)) {
    Serial.println("[SYSTEM] Universal Mesh Online.");
    mesh.onReceive(onMeshMessage);
    mesh.onReceiveV2(onMeshMessageV2);
    char meshMsg[64];
    snprintf(meshMsg, sizeof(meshMsg), "[MESH] Online on channel %d", chan);
    addSerialLog(meshMsg);
    // LoRa link to other Wijks. Without it the library goes on as a plain coordinator.
    bool loraOk = mesh.enableLoRaEx(settings());
    snprintf(meshMsg, sizeof(meshMsg), "[LORA] %.3f MHz SF%d BW%.1f %s", UM_LORA_FREQ_MHZ, UM_LORA_SF, UM_LORA_BW_KHZ,
             loraOk ? "ready" : settings().loraWtwEnabled ? "FAILED - this Wijk only" : "off");
    Serial.println(meshMsg);
    addSerialLog(meshMsg);
  } else {
    Serial.println("[ERROR] Mesh Initialization Failed!");
    addSerialLog("[ERROR] Mesh init failed!");
  }

  setupSettingsWeb(server);   // first: the login has to stand in front of all other routes

  // 3. Setup REST API Endpoint for Injecting Packets
  server.on("/api/tx", HTTP_POST,
    [](AsyncWebServerRequest *request) {},
    nullptr,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
      JsonDocument doc;
      deserializeJson(doc, data, len);

      uint8_t destMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
      const char* macStr = doc["dest"];
      if (macStr) {
        int temp[6];
        if (sscanf(macStr, "%x:%x:%x:%x:%x:%x", &temp[0], &temp[1], &temp[2], &temp[3], &temp[4], &temp[5]) == 6) {
          for (int i = 0; i < 6; i++) destMac[i] = (uint8_t)temp[i];
        }
      }

      uint8_t ttl = doc["ttl"] | 4;
      uint8_t appId = doc["appId"] | 0x00;
      String payloadHex = doc["payload"] | "";

      uint8_t payloadBytes[200] = {0};
      uint8_t payloadLen = payloadHex.length() / 2;
      if (payloadLen > 200) payloadLen = 200;

      for (int i = 0; i < payloadLen; i++) {
        String byteString = payloadHex.substring(i * 2, i * 2 + 2);
        payloadBytes[i] = (uint8_t) strtol(byteString.c_str(), NULL, 16);
      }

      mesh.send(destMac, MESH_TYPE_DATA, appId, payloadBytes, payloadLen, ttl);
      request->send(200, "application/json", "{\"status\":\"data_sent\"}");
    }
  );

  // 2. Discovery Endpoint
  server.on("/api/discover", HTTP_GET, [](AsyncWebServerRequest *request) {
    uint8_t broadcastMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    mesh.send(broadcastMac, MESH_TYPE_PING, 0x00, nullptr, 0, 4);
    request->send(200, "application/json", "{\"status\":\"discovery_initiated\"}");
  });

  // Helper lambda — builds the nodes JSON array (shared by /api/nodes and /api/fast)
  auto buildNodesJson = []() -> String {
    KnownNode snap[MAX_NODES];
    lockMeshData();
    memcpy(snap, meshNodes, sizeof(snap));
    unlockMeshData();
    JsonDocument doc;
    JsonArray arr = doc["nodes"].to<JsonArray>();
    unsigned long now = millis();
    for (int i = 0; i < MAX_NODES; i++) {
      if (!snap[i].active) continue;
      JsonObject o = arr.add<JsonObject>();
      char macStr[18];
      snprintf(macStr, sizeof(macStr), "%02X:%02X:%02X:%02X:%02X:%02X",
               snap[i].mac[0], snap[i].mac[1], snap[i].mac[2],
               snap[i].mac[3], snap[i].mac[4], snap[i].mac[5]);
      o["mac"] = macStr;
      o["last_seen_seconds_ago"] = (now - snap[i].lastSeen) / 1000;
      if (snap[i].name[0]) o["name"] = snap[i].name;
      if (snap[i].v2) o["proto"] = 2;
      o["transport"] = "espnow";
    }
    String out; serializeJson(doc, out); return out;
  };

  server.on("/api/nodes", HTTP_GET, [buildNodesJson](AsyncWebServerRequest *request) {
    request->send(200, "application/json", buildNodesJson());
  });

  // /api/fast — nodes + log in one round trip, halving HTTP overhead vs two parallel requests
  server.on("/api/fast", HTTP_GET, [buildNodesJson](AsyncWebServerRequest *request) {
    String nodesJson = buildNodesJson();  // {"nodes":[...]}
    String logJson   = getLogJson();      // {"packets":[...]}
    // Build {"nodes":[...],"log":[...]}
    // - strip closing '}' from nodesJson
    // - extract the array '[...]' from logJson (everything from first '[')
    nodesJson.remove(nodesJson.length() - 1);
    int logStart = logJson.indexOf('[');
    int logEnd   = logJson.lastIndexOf(']');
    String logArray = (logStart >= 0 && logEnd > logStart) ? logJson.substring(logStart, logEnd + 1) : "[]";
    String resp = nodesJson + ",\"log\":" + logArray + "}";
    request->send(200, "application/json", resp);
  });

  setupWijkApi(server);
  setupWijkPageApi(server);
  setupSendApi(server);
  initWebDashboard(server);
  server.begin();
  Serial.println("[SYSTEM] REST API Gateway Ready.");
  addSerialLog("[SYSTEM] REST API ready - waiting for nodes...");
}

void loop() {
  loopETH();  // always — this is where ArduinoOTA.handle() lives
  loopSettings();

  // During OTA: yield entirely to the OTA handler — no SPI/MQTT/mesh competition
  if (isOtaInProgress()) return;

  loopCable();
  mqttConnect();
  _mqtt.loop();
  mqttDrain();
  mqttPublishCoordinatorData();
  mesh.setMqttOnline(_mqttUp);   // cluster peers want to know
  // Let the mesh library do its background work
  mesh.update();
  loopWijks();
  loopWijkPages();
  loopChat();

  // Temporary USB Serial Bypass for testing
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd == "SEND") {
      Serial.println("[INJECT] Firing test packet into mesh via Serial...");
      uint8_t destMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
      const char* payload = "Serial Test Pkt";
      mesh.send(destMac, MESH_TYPE_DATA, 0x01, (const uint8_t*)payload, strlen(payload), 4);
    }
  }
}