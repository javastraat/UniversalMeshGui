#pragma once
#include <ESPAsyncWebServer.h>

void initWebDashboard(AsyncWebServer& server);
void logPacket(uint8_t type, uint8_t* senderMac, uint8_t* origSrcMac, uint8_t appId, const uint8_t* payload, uint8_t payloadLen);
// v2 packets: channel is "1", "112" or a custom channel name; wijkMac is the Wijk the packet came from (may be nullptr);
// destMac is the client a message we sent was meant for
void logPacketV2(uint8_t payloadType, const uint8_t* senderMac, const uint8_t* origSrcMac, uint8_t appId,
                 const uint8_t* payload, size_t payloadLen, const char* channel, const uint8_t* wijkMac, bool emergency,
                 const uint8_t* destMac = nullptr);
void addSerialLog(const char* msg);
void lockMeshData();
void unlockMeshData();
String getLogJson();   // returns the /api/log JSON string (for /api/fast)
