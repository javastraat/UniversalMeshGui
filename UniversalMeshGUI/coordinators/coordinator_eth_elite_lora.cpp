#include <Arduino.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <esp_wifi.h>
#include <ArduinoJson.h>
#include "secrets.h"
#include "UniversalMesh.h"
#include "web/web.h"

#ifndef MESH_HOSTNAME
  #define MESH_HOSTNAME "universalmesh"
#endif
#ifndef MESH_NETWORK
  #define MESH_NETWORK "mesh"
#endif
#ifndef LORA_IDENT
  #define LORA_IDENT "PD2EMC"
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
extern void   setOtaBeginCallback(void(*cb)());
extern void   setOtaEndCallback(void(*cb)());
extern String getEthSubnet();
extern String getEthDNS();
extern bool   isNtpSynced();
extern String getNtpTimeStr();

// --- LoRa bridge (lora.cpp) — compiled in only when -D HAS_LORA is set ---
#ifdef HAS_LORA
extern void setupLoRa();
extern void loopLoRa();
extern void loraStandby();
extern void loraResume();
extern bool loraSendPacket(MeshPacket* pkt, float freqMHz = 0.0f);
extern bool loraBridgePacket(MeshPacket* pkt);
extern void loraOnReceive(MeshReceiveCallback cb);
#endif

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

#ifdef HAS_LORA
// MQTT topic HA publishes to in order to trigger a LoRa TX:
//   mesh/universalmesh/lora/tx
// Payload: plain text  OR  JSON {"payload":"...","dest":"FF:FF:FF:FF:FF:FF","appId":1}
#define MQTT_LORA_TX_TOPIC MESH_NETWORK "/" MESH_HOSTNAME "/lora/tx"
static void mqttLoRaTxCallback(const char* topic, byte* payload, unsigned int length) {
  if (length == 0 || length > 190) return;

  char buf[191];
  memcpy(buf, payload, length);
  buf[length] = '\0';

  MeshPacket pkt = {};
  pkt.type   = MESH_TYPE_DATA;
  pkt.ttl    = 3;
  pkt.msgId  = (uint32_t)(millis() ^ (esp_random() & 0xFFFF));
  memset(pkt.destMac, 0xFF, 6);            // broadcast by default
  esp_wifi_get_mac(WIFI_IF_STA, pkt.srcMac);
  pkt.appId  = 0x01;

  // Try JSON first: {"payload":"...","dest":"AA:BB:CC:DD:EE:FF","appId":1}
  JsonDocument doc;
  if (deserializeJson(doc, buf) == DeserializationError::Ok && doc["payload"].is<const char*>()) {
    const char* text = doc["payload"] | "";
    pkt.payloadLen = (uint8_t)strnlen(text, 190);
    memcpy(pkt.payload, text, pkt.payloadLen);
    pkt.appId = doc["appId"] | 0x01;
    const char* destStr = doc["dest"] | "";
    if (strlen(destStr) == 17) {
      int t[6];
      if (sscanf(destStr, "%x:%x:%x:%x:%x:%x", &t[0],&t[1],&t[2],&t[3],&t[4],&t[5]) == 6)
        for (int i = 0; i < 6; i++) pkt.destMac[i] = (uint8_t)t[i];
    }
  } else {
    // Plain text payload
    pkt.payloadLen = (uint8_t)length;
    memcpy(pkt.payload, buf, pkt.payloadLen);
  }

  bool ok = loraSendPacket(&pkt);
  Serial.printf("[MQTT→LoRa] %s — payload='%.*s' queued=%s\n",
                topic, pkt.payloadLen, (char*)pkt.payload, ok ? "yes" : "queue_full");
  char logMsg[80];
  snprintf(logMsg, sizeof(logMsg), "[MQTT→LoRa] '%.*s' %s",
           pkt.payloadLen, (char*)pkt.payload, ok ? "queued" : "queue_full");
  addSerialLog(logMsg);
}
#endif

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

// --- LoRa welcome queue — ident (RIC 8) + time (RIC 224) sent 10s after a node announces via LoRa ---
#ifdef HAS_LORA
#define LORA_WELCOME_QUEUE_SIZE 4
struct LoRaWelcome {
  uint8_t       mac[6];
  char          name[32];
  unsigned long triggerAt;
  bool          pending;
  bool          ric8Sent;   // RIC 8 ident already sent; still waiting to send RIC 224
};
static LoRaWelcome _welcomeQueue[LORA_WELCOME_QUEUE_SIZE];

static void scheduleLoRaWelcome(const uint8_t* mac, const char* name) {
  // Skip if this MAC is already queued
  for (int i = 0; i < LORA_WELCOME_QUEUE_SIZE; i++) {
    if (_welcomeQueue[i].pending && memcmp(_welcomeQueue[i].mac, mac, 6) == 0) return;
  }
  for (int i = 0; i < LORA_WELCOME_QUEUE_SIZE; i++) {
    if (!_welcomeQueue[i].pending) {
      memcpy(_welcomeQueue[i].mac, mac, 6);
      strncpy(_welcomeQueue[i].name, name ? name : "", sizeof(_welcomeQueue[i].name) - 1);
      _welcomeQueue[i].name[sizeof(_welcomeQueue[i].name) - 1] = '\0';
      _welcomeQueue[i].triggerAt = millis() + 5000UL;
      _welcomeQueue[i].pending   = true;
      _welcomeQueue[i].ric8Sent  = false;
      char schedMsg[80];
      snprintf(schedMsg, sizeof(schedMsg), "[LORA] Welcome scheduled for %02X:%02X:%02X:%02X:%02X:%02X in 5s",
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
      Serial.println(schedMsg);
      addSerialLog(schedMsg);
      return;
    }
  }
  Serial.println("[LORA] Welcome queue full — skipping");
  addSerialLog("[LORA] Welcome queue full — skipping");
}

static void drainLoRaWelcomes() {
  unsigned long now = millis();
  for (int i = 0; i < LORA_WELCOME_QUEUE_SIZE; i++) {
    if (!_welcomeQueue[i].pending || now < _welcomeQueue[i].triggerAt) continue;

    // Node name for the log line (not sent in RIC 8 — that always carries LORA_IDENT)
    char identStr[32];
    if (_welcomeQueue[i].name[0]) {
      strncpy(identStr, _welcomeQueue[i].name, sizeof(identStr) - 1);
      identStr[sizeof(identStr) - 1] = '\0';
    } else {
      snprintf(identStr, sizeof(identStr), "%02X%02X%02X%02X%02X%02X",
               _welcomeQueue[i].mac[0], _welcomeQueue[i].mac[1], _welcomeQueue[i].mac[2],
               _welcomeQueue[i].mac[3], _welcomeQueue[i].mac[4], _welcomeQueue[i].mac[5]);
    }

    char logMsg[128];

    // RIC 8 — send once on first drain
    if (!_welcomeQueue[i].ric8Sent) {
      char identJson[80];
      snprintf(identJson, sizeof(identJson), "{\"ric\":8,\"func\":3,\"msg\":\"%s\"}", LORA_IDENT);
      MeshPacket identPkt = {};
      identPkt.type       = MESH_TYPE_DATA;
      identPkt.ttl        = 3;
      identPkt.msgId      = (uint32_t)(millis() ^ (esp_random() & 0xFFFF));
      memcpy(identPkt.destMac, _welcomeQueue[i].mac, 6);
      esp_wifi_get_mac(WIFI_IF_STA, identPkt.srcMac);
      identPkt.appId      = 0x01;
      identPkt.payloadLen = (uint8_t)strlen(identJson);
      memcpy(identPkt.payload, identJson, identPkt.payloadLen);
      loraSendPacket(&identPkt);
      _welcomeQueue[i].ric8Sent  = true;
      _welcomeQueue[i].triggerAt = now + 5000UL;  // RIC 224 follows in 5s
      snprintf(logMsg, sizeof(logMsg), "[LORA] '%s': RIC8 sent, RIC224 in 5s", identStr);
      Serial.println(logMsg);
      addSerialLog(logMsg);
      continue;  // enforce the 5s gap — don't fall through to RIC 224 this iteration
    }

    // RIC 224 — retry every 30s until NTP is ready
    if (isNtpSynced()) {
      struct tm t;
      getLocalTime(&t);
      char timeSuffix[14];
      strftime(timeSuffix, sizeof(timeSuffix), "%y%m%d%H%M%S", &t);
      char timeJson[80];
      snprintf(timeJson, sizeof(timeJson), "{\"ric\":224,\"func\":3,\"msg\":\"YYYYMMDDHHMMSS%s\"}", timeSuffix);
      MeshPacket timePkt = {};
      timePkt.type        = MESH_TYPE_DATA;
      timePkt.ttl         = 3;
      timePkt.msgId       = (uint32_t)(millis() ^ (esp_random() & 0xFFFF));
      memcpy(timePkt.destMac, _welcomeQueue[i].mac, 6);
      esp_wifi_get_mac(WIFI_IF_STA, timePkt.srcMac);
      timePkt.appId       = 0x01;
      timePkt.payloadLen  = (uint8_t)strlen(timeJson);
      memcpy(timePkt.payload, timeJson, timePkt.payloadLen);
      loraSendPacket(&timePkt);
      _welcomeQueue[i].pending = false;  // done
      snprintf(logMsg, sizeof(logMsg), "[LORA] Welcomed '%s': RIC8+RIC224 sent", identStr);
    } else {
      // Keep entry alive; retry RIC 224 in 30s
      _welcomeQueue[i].triggerAt = now + 30000UL;
      snprintf(logMsg, sizeof(logMsg), "[LORA] '%s': RIC8 sent, RIC224 retry in 30s (NTP not synced)", identStr);
    }

    Serial.println(logMsg);
    addSerialLog(logMsg);
  }
}
#endif  // HAS_LORA

// --- ROUTING TABLE ---
#define MAX_NODES 20

enum Transport : uint8_t { TRANSPORT_ESPNOW, TRANSPORT_LORA_868, TRANSPORT_LORA_2400 };

struct KnownNode {
  uint8_t       mac[6];
  unsigned long lastSeen;
  bool          active;
  char          name[32];
  Transport     transport;   // which radio this node was last heard on
  float         loraRssi;    // last LoRa RSSI in dBm (0 for ESP-NOW nodes)
  float         loraSNR;     // last LoRa SNR in dB   (0 for ESP-NOW nodes)
  bool          v2;          // node speaks protocol v2
};
KnownNode meshNodes[MAX_NODES];

// Register or refresh a node seen via ESP-NOW
void updateNodeTable(uint8_t* mac) {
  for (int i = 0; i < MAX_NODES; i++) {
    if (meshNodes[i].active && memcmp(meshNodes[i].mac, mac, 6) == 0) {
      meshNodes[i].lastSeen  = millis();
      meshNodes[i].transport = TRANSPORT_ESPNOW;
      return;
    }
  }
  for (int i = 0; i < MAX_NODES; i++) {
    if (!meshNodes[i].active) {
      memcpy(meshNodes[i].mac, mac, 6);
      meshNodes[i].lastSeen  = millis();
      meshNodes[i].active    = true;
      meshNodes[i].transport = TRANSPORT_ESPNOW;
      meshNodes[i].loraRssi  = 0.0f;
      meshNodes[i].loraSNR   = 0.0f;
      char discMsg[80];
      snprintf(discMsg, sizeof(discMsg), "[ROUTING] New node (ESP-NOW): %02X:%02X:%02X:%02X:%02X:%02X",
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
      Serial.println(discMsg);
      addSerialLog(discMsg);
      return;
    }
  }
}

// Called from lora.cpp after a packet arrives — updates transport + signal stats.
// Must be called from loop() context (not ISR); lora.cpp guarantees this.
void updateNodeLoRa(uint8_t* mac, float rssi, float snr) {
  lockMeshData();
  for (int i = 0; i < MAX_NODES; i++) {
    if (meshNodes[i].active && memcmp(meshNodes[i].mac, mac, 6) == 0) {
      meshNodes[i].transport = TRANSPORT_LORA_868;
      meshNodes[i].loraRssi  = rssi;
      meshNodes[i].loraSNR   = snr;
      meshNodes[i].lastSeen  = millis();
      unlockMeshData();
      return;
    }
  }
  // Node not yet in table — add it as a LoRa node
  for (int i = 0; i < MAX_NODES; i++) {
    if (!meshNodes[i].active) {
      memcpy(meshNodes[i].mac, mac, 6);
      meshNodes[i].lastSeen  = millis();
      meshNodes[i].active    = true;
      meshNodes[i].transport = TRANSPORT_LORA_868;
      meshNodes[i].loraRssi  = rssi;
      meshNodes[i].loraSNR   = snr;
      meshNodes[i].name[0]   = '\0';
      char discMsg[80];
      snprintf(discMsg, sizeof(discMsg), "[ROUTING] New node (LoRa): %02X:%02X:%02X:%02X:%02X:%02X",
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
      Serial.println(discMsg);
      addSerialLog(discMsg);
      break;
    }
  }
  unlockMeshData();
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
      if (meshNodes[i].name[0]) strncpy(nodeId, meshNodes[i].name, sizeof(nodeId) - 1);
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
  if (_mqttUp) return;
  if (!isEthConnected() && WiFi.status() != WL_CONNECTED) return;
  unsigned long now = millis();
  if (now - _mqttLastAttempt < _mqttRetryMs) return;
  _mqttLastAttempt = now;
  Serial.printf("[MQTT] Connecting to %s:%d...", MQTT_BROKER, MQTT_PORT);
  String clientId = "mesh-" + String(MESH_HOSTNAME);
  char availabilityTopic[96];
  snprintf(availabilityTopic, sizeof(availabilityTopic), "%s/%s/coordinator/availability", MESH_NETWORK, MESH_HOSTNAME);
  const char* user = strlen(MQTT_USER) ? MQTT_USER : nullptr;
  const char* pass = strlen(MQTT_PASS) ? MQTT_PASS : nullptr;
  if (_mqtt.connect(clientId.c_str(), user, pass, availabilityTopic, 1, true, "offline")) {
    Serial.println(" OK");
    _mqttUp      = true;
    _mqttRetryMs = MQTT_RECONNECT_MS;
    _mqtt.publish(availabilityTopic, "online", true);
    mqttPublishCoordinatorData(true);
#ifdef HAS_LORA
    _mqtt.subscribe(MQTT_LORA_TX_TOPIC);
    Serial.printf("[MQTT] Subscribed to %s\n", MQTT_LORA_TX_TOPIC);
#endif
  } else {
    // Each attempt holds up loop(), so try less often while the broker stays away
    _mqttLastAttempt = millis();
    _mqttRetryMs     = min(_mqttRetryMs * 2, MQTT_RECONNECT_MAX_MS);
    Serial.printf(" failed rc=%d, next try in %lus\n", _mqtt.state(), _mqttRetryMs / 1000);
  }
}

AsyncWebServer server(80);
UniversalMesh mesh;

// --- RECEIVE CALLBACK (shared logic) ---
// fromLora=true  → packet arrived via LoRa,  do NOT re-forward to LoRa (loop prevention)
// fromLora=false → packet arrived via ESP-NOW, forward a copy to LoRa so pager sees it
static void handleIncomingPacket(MeshPacket* packet, uint8_t* senderMac, bool fromLora) {
  lockMeshData();
  if (!fromLora) updateNodeTable(packet->srcMac);
  logPacket(packet->type, senderMac, packet->srcMac, packet->appId, packet->payload, packet->payloadLen);

  // 0x06 announce payload is the plain node name — store it in the routing table
  if (packet->appId == 0x06 && packet->payloadLen > 0) {
    for (int i = 0; i < MAX_NODES; i++) {
      if (meshNodes[i].active && memcmp(meshNodes[i].mac, packet->srcMac, 6) == 0) {
        uint8_t nlen = packet->payloadLen < 31 ? packet->payloadLen : 31;
        memcpy(meshNodes[i].name, packet->payload, nlen);
        meshNodes[i].name[nlen] = '\0';
        break;
      }
    }
  }
  unlockMeshData();

  char payloadStr[201] = {0};
  uint8_t len = packet->payloadLen < 200 ? packet->payloadLen : 200;
  memcpy(payloadStr, packet->payload, len);
  char logMsg[256];
  snprintf(logMsg, sizeof(logMsg), "[%s RX] type=0x%02X src=%02X:%02X:%02X:%02X:%02X:%02X appId=0x%02X payload=%s",
           fromLora ? "LORA" : "ESPNOW",
           packet->type,
           senderMac[0], senderMac[1], senderMac[2],
           senderMac[3], senderMac[4], senderMac[5],
           packet->appId, payloadStr);
  Serial.println(logMsg);
  addSerialLog(logMsg);

  lockMeshData();
  mqttEnqueue(packet);
  unlockMeshData();

#ifdef HAS_LORA
  // Bridge: forward ESP-NOW sensor data (0x01) to LoRa.
  // loraBridgePacket filters non-0x01 packets and deduplicates by srcMac in the
  // TX queue, so chatty nodes don't fill the queue with stale readings.
  if (!fromLora) {
    loraBridgePacket(packet);
  }

  // Welcome: when a node announces itself over LoRa, schedule RIC 8 + RIC 224 reply in 10s
  if (fromLora && (packet->type == MESH_TYPE_PING || packet->appId == 0x06)) {
    char nodeName[32] = {};
    if (packet->payloadLen > 0) {
      uint8_t nlen = packet->payloadLen < 31 ? packet->payloadLen : 31;
      memcpy(nodeName, packet->payload, nlen);
      nodeName[nlen] = '\0';
    }
    scheduleLoRaWelcome(packet->srcMac, nodeName);
  }
#endif
}

// Called by the mesh library for ESP-NOW packets
void onMeshMessage(MeshPacket* packet, uint8_t* senderMac) {
  handleIncomingPacket(packet, senderMac, false);
}

// Called by lora.cpp for LoRa-received packets
static void onLoRaMessage(MeshPacket* packet, uint8_t* senderMac) {
  handleIncomingPacket(packet, senderMac, true);
}

// --- PROTOCOL V2 ---
static bool _homeChannelReady = false;

// Home channel (slot 2) from secrets.h. Sensors need the same name, salt and key.
static void setupHomeChannel() {
#if defined(HOME_CHANNEL_NAME) && defined(HOME_CHANNEL_KEY)
  #ifndef HOME_CHANNEL_SALT
    #define HOME_CHANNEL_SALT ""
  #endif
  static_assert(sizeof(HOME_CHANNEL_NAME) > 1 && sizeof(HOME_CHANNEL_NAME) <= sizeof(UMChannelSlot::channelId),
                "HOME_CHANNEL_NAME must be 1 to 23 characters");
  static_assert(sizeof(HOME_CHANNEL_SALT) <= sizeof(UMChannelSlot::salt), "HOME_CHANNEL_SALT must be at most 31 characters");
  // Without a key of its own the channel would use the key every UniversalMesh board knows
  static_assert(sizeof(HOME_CHANNEL_KEY) > 16 && sizeof(HOME_CHANNEL_KEY) <= sizeof(UMChannelSlot::key),
                "HOME_CHANNEL_KEY must be 16 to 32 characters");
  static UMNodeConfig cfg;   // static: too large for the setup() stack
  UMConfig::loadDefaults(cfg);
  #if defined(MESH_LATITUDE) && defined(MESH_LONGITUDE)
  cfg.latitude  = MESH_LATITUDE;
  cfg.longitude = MESH_LONGITUDE;
  #endif
  UMChannelSlot& slot = cfg.channels[UM_WIJK_CHANNEL_SLOT];
  slot.enabled = true;
  strlcpy(slot.channelId, HOME_CHANNEL_NAME, sizeof(slot.channelId));
  strlcpy(slot.salt,      HOME_CHANNEL_SALT, sizeof(slot.salt));
  strlcpy(slot.key,       HOME_CHANNEL_KEY,  sizeof(slot.key));
  mesh.configureFromConfig(cfg);
  _homeChannelReady = mesh.channelAt(UM_WIJK_CHANNEL_SLOT).valid;
  Serial.printf("[HOME] Home channel '%s' %s\n", HOME_CHANNEL_NAME, _homeChannelReady ? "ready" : "FAILED");
#else
  Serial.println("[HOME] No Home channel in secrets.h - v2 packets stay off MQTT");
#endif
}

// Called by the mesh library (from loop()) for v2 packets on a channel we can read: 1, 112 or the Home channel.
// The library has checked the packet's authentication code by now. Only the Home channel goes to MQTT, so nobody
// outside can write to the broker through channel 1 or 112. v2 packets are not sent on to LoRa.
static void onMeshMessageV2(const MeshPacketV2* packet, const uint8_t* payload, size_t len, bool is112,
                            const uint8_t* senderMac) {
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
  if (_homeChannelReady && slot == UM_WIJK_CHANNEL_SLOT && !is112 &&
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

static void loopWijks() {
  static unsigned long lastSync = 0;
  if (_wijkDiscoverRequested) {
    _wijkDiscoverRequested = false;
    mesh.triggerWijkDiscovery();
  }
  if (millis() - lastSync < 1000) return;
  lastSync = millis();

  lockMeshData();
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
    doc["mqtt"]    = (bool)_mqttUp;
    JsonArray arr = doc["wijks"].to<JsonArray>();
    lockMeshData();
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

void setup() {
  Serial.begin(115200);
  
  // ESP32-C6 Hardware USB CDC Wait
  uint32_t t = millis();
  while (!Serial && (millis() - t) < 5000) { delay(10); }

  Serial.println("\n=== MESH MASTER BRIDGE INITIALIZING ===");

  WiFi.setHostname(MESH_HOSTNAME);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);  // keep radio on for ESP-NOW but don't join any AP

  // --- ETH Elite: Ethernet first, WiFi fallback ---
  setupETH();

  // Phase 1: wait up to 5s for a cable (link up)
  Serial.print("[ETH] Waiting for cable");
  unsigned long ethStart = millis();
  while (!isEthLinkUp() && (millis() - ethStart) < 5000) {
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
    WiFi.begin(WIFI_SSID, WIFI_PASS);

    constexpr unsigned long WIFI_TIMEOUT_MS = 15000;
    unsigned long wifiStart = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - wifiStart) < WIFI_TIMEOUT_MS) {
      delay(300);
      Serial.print(".");
    }
    Serial.println();

    if (WiFi.status() == WL_CONNECTED) {
      esp_wifi_set_ps(WIFI_PS_NONE);
      Serial.printf("[WIFI] Connected! IP: %s\n", WiFi.localIP().toString().c_str());
    } else {
      Serial.println("[WIFI] Connection failed! Running offline.");
    }
    chan = (WiFi.status() == WL_CONNECTED) ? WiFi.channel() : 6;
  }

  // --- MQTT ---
  _mqtt.setServer(MQTT_BROKER, MQTT_PORT);
  _mqtt.setBufferSize(640);               // topic + largest payload; the default 256 is too small for both
  _mqttNetClient.setConnectionTimeout(2000);
  _mqtt.setSocketTimeout(1);  // 1s max — fast enough to recover, short enough not to stall loop()
#ifdef HAS_LORA
  _mqtt.setCallback(mqttLoRaTxCallback);
#endif
  mqttConnect();

  // 2. Initialize Universal Mesh on the Router's Channel
#if defined(MESH_LATITUDE) && defined(MESH_LONGITUDE)
  mesh.setLocation(MESH_LATITUDE, MESH_LONGITUDE);  // optional, from secrets.h
#endif
  setupHomeChannel();
  if (mesh.begin(chan, MESH_COORDINATOR)) {
    Serial.println("[SYSTEM] Universal Mesh Online.");
    mesh.onReceive(onMeshMessage);
    mesh.onReceiveV2(onMeshMessageV2);
    char meshMsg[64];
    snprintf(meshMsg, sizeof(meshMsg), "[MESH] Online on channel %d", chan);
    addSerialLog(meshMsg);
  } else {
    Serial.println("[ERROR] Mesh Initialization Failed!");
    addSerialLog("[ERROR] Mesh init failed!");
  }

#ifdef HAS_LORA
  // 2b. Initialize LoRa radio and wire its receive path into onLoRaMessage
  //     (separate from ESP-NOW callback to prevent bridging loops)
  loraOnReceive(onLoRaMessage);
  setupLoRa();
  addSerialLog("[LORA] LR1121 bridge active (868 MHz SF12)");
  // Put LoRa radio in standby when OTA starts — stops ISR storms during flash write
  setOtaBeginCallback(loraStandby);
  setOtaEndCallback(loraResume);
#endif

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
#ifdef HAS_LORA
      // Also broadcast over LoRa so LoRa-only nodes receive coordinator messages
      MeshPacket loraPkt = {};
      loraPkt.type       = MESH_TYPE_DATA;
      loraPkt.ttl        = ttl;
      loraPkt.msgId      = (uint32_t)(millis() ^ (esp_random() & 0xFFFF));
      memcpy(loraPkt.destMac, destMac, 6);
      esp_wifi_get_mac(WIFI_IF_STA, loraPkt.srcMac);
      loraPkt.appId      = appId;
      loraPkt.payloadLen = payloadLen;
      memcpy(loraPkt.payload, payloadBytes, payloadLen);
      loraSendPacket(&loraPkt);
#endif
      request->send(200, "application/json", "{\"status\":\"data_sent\"}");
    }
  );

  // 2. Discovery Endpoint
  server.on("/api/discover", HTTP_GET, [](AsyncWebServerRequest *request) {
    uint8_t broadcastMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    mesh.send(broadcastMac, MESH_TYPE_PING, 0x00, nullptr, 0, 4);
#ifdef HAS_LORA
    // Ping over LoRa too so LoRa-only nodes can announce themselves
    MeshPacket pingPkt = {};
    pingPkt.type   = MESH_TYPE_PING;
    pingPkt.ttl    = 4;
    pingPkt.msgId  = (uint32_t)(millis() ^ (esp_random() & 0xFFFF));
    memset(pingPkt.destMac, 0xFF, 6);
    esp_wifi_get_mac(WIFI_IF_STA, pingPkt.srcMac);
    pingPkt.appId      = 0x00;
    pingPkt.payloadLen = 0;
    loraSendPacket(&pingPkt);
#endif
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
      o["transport"] = snap[i].transport == TRANSPORT_LORA_868  ? "lora_868"  :
                       snap[i].transport == TRANSPORT_LORA_2400 ? "lora_2400" : "espnow";
      if (snap[i].transport == TRANSPORT_LORA_868 || snap[i].transport == TRANSPORT_LORA_2400) {
        o["rssi_dbm"] = serialized(String(snap[i].loraRssi, 1));
        o["snr_db"]   = serialized(String(snap[i].loraSNR,  1));
      }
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

#ifdef HAS_LORA
  // LoRa direct TX — broadcasts a text message over LoRa as a MeshPacket
  server.on("/api/lora/tx", HTTP_POST,
    [](AsyncWebServerRequest *request) {},
    nullptr,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
      JsonDocument doc;
      deserializeJson(doc, data, len);
      const char* text = doc["payload"] | "";
      float freqMHz    = doc["freq"]    | 0.0f;
      uint8_t textLen  = (uint8_t)strnlen(text, 190);

      MeshPacket pkt = {};
      pkt.type       = MESH_TYPE_DATA;
      pkt.ttl        = 3;
      pkt.msgId      = (uint32_t)(millis() ^ (esp_random() & 0xFFFF));
      memset(pkt.destMac, 0xFF, 6);
      esp_wifi_get_mac(WIFI_IF_STA, pkt.srcMac);
      pkt.appId      = 0x01;
      pkt.payloadLen = textLen;
      memcpy(pkt.payload, text, textLen);

      bool ok = loraSendPacket(&pkt, freqMHz);
      char resp[64];
      snprintf(resp, sizeof(resp), "{\"status\":\"%s\",\"freq\":%.3f}",
               ok ? "queued" : "queue_full", freqMHz > 0 ? freqMHz : (float)868.0);
      request->send(200, "application/json", resp);
    }
  );
#endif

  setupWijkApi(server);
  initWebDashboard(server);
  server.begin();
  Serial.println("[SYSTEM] REST API Gateway Ready.");
  addSerialLog("[SYSTEM] REST API ready - waiting for nodes...");
}

void loop() {
  loopETH();  // always — this is where ArduinoOTA.handle() lives

  // During OTA: yield entirely to the OTA handler — no SPI/MQTT/mesh competition
  if (isOtaInProgress()) return;

#ifdef HAS_LORA
  loopLoRa();
  drainLoRaWelcomes();
#endif
  mqttConnect();
  _mqtt.loop();
  mqttDrain();
  mqttPublishCoordinatorData();
  // Let the mesh library do its background work
  mesh.update();
  loopWijks();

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