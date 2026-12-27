#pragma once
// Home channel for nodes: with the Home channel set in secrets.h a node sends its readings encrypted over
// UniversalMesh v2, to one coordinator only. Without it USE_HOME_CHANNEL stays undefined and the node speaks v1.

#include <Arduino.h>
#include "UniversalMesh.h"
#if __has_include("secrets.h")
  #include "secrets.h"
#endif

#if defined(HOME_CHANNEL_NAME) && defined(HOME_CHANNEL_KEY)
#define USE_HOME_CHANNEL
#ifndef HOME_WIJK_MAC
  #error "Set HOME_WIJK_MAC in secrets.h to the MAC of your own coordinator (on its dashboard under ESP)"
#endif
#ifndef HOME_CHANNEL_SALT
  #define HOME_CHANNEL_SALT ""
#endif

constexpr unsigned long HOME_LOST_MS = 200000;   // the library registers every 60 s: three answers missed

// Call before mesh.begin(). Fills wijkMac with the MAC of our own coordinator.
static void homeSetup(UniversalMesh& mesh, const char* nodeName, uint8_t wijkMac[6]) {
  static_assert(sizeof(HOME_CHANNEL_NAME) > 1 && sizeof(HOME_CHANNEL_NAME) <= sizeof(UMChannelSlot::channelId),
                "HOME_CHANNEL_NAME must be 1 to 23 characters");
  static_assert(sizeof(HOME_CHANNEL_SALT) <= sizeof(UMChannelSlot::salt), "HOME_CHANNEL_SALT must be at most 31 characters");
  static_assert(sizeof(HOME_CHANNEL_KEY) > 16 && sizeof(HOME_CHANNEL_KEY) <= sizeof(UMChannelSlot::key),
                "HOME_CHANNEL_KEY must be 16 to 32 characters");
  static UMNodeConfig cfg;   // static: too large for the stack
  UMConfig::loadDefaults(cfg);
  strlcpy(cfg.nodeName,         nodeName,      sizeof(cfg.nodeName));
  strlcpy(cfg.preferredWijkMac, HOME_WIJK_MAC, sizeof(cfg.preferredWijkMac));   // ignore other coordinators nearby
  UMChannelSlot& slot = cfg.channels[UM_WIJK_CHANNEL_SLOT];
  slot.enabled = true;
  strlcpy(slot.channelId, HOME_CHANNEL_NAME, sizeof(slot.channelId));
  strlcpy(slot.salt,      HOME_CHANNEL_SALT, sizeof(slot.salt));
  strlcpy(slot.key,       HOME_CHANNEL_KEY,  sizeof(slot.key));
  mesh.configureFromConfig(cfg);
  if (!umParseMacString(HOME_WIJK_MAC, wijkMac)) Serial.println("[HOME] HOME_WIJK_MAC is not a valid MAC address");
}

// millis() of the last registration answer from our own coordinator, 0 = none yet
static uint32_t homeLastAnswer(UniversalMesh& mesh, const uint8_t wijkMac[6]) {
  const UMWijkEntry* e = mesh.localWijkDirectory().find(wijkMac);
  return e ? e->lastSeenMs : 0;
}

static bool homeConnected(UniversalMesh& mesh, const uint8_t wijkMac[6]) {
  uint32_t last = homeLastAnswer(mesh, wijkMac);
  return last != 0 && millis() - last < HOME_LOST_MS;
}

// Ask our own coordinator to register us on this Wi-Fi channel; returns how many of the requests it answered
static uint8_t homeAsk(UniversalMesh& mesh, const uint8_t wijkMac[6], uint8_t ch, uint8_t requests, uint32_t waitMs) {
  uint8_t answers = 0;
  mesh.transport().setChannel(ch);
  for (uint8_t i = 0; i < requests; i++) {
    uint32_t start = millis();
    bool answered = false;
    mesh.registerWithWijk(wijkMac);
    while (!answered && millis() - start < waitMs) {
      delay(5);
      mesh.update();
      uint32_t last = homeLastAnswer(mesh, wijkMac);
      answered = last != 0 && (int32_t)(last - start) >= 0;
    }
    if (answered) answers++;
  }
  return answers;
}

// Find our own coordinator on Wi-Fi channel 1 to 13 and stay there; returns the channel, 0 = not found.
// The library's own scan is no use here: it accepts any coordinator in range.
static uint8_t homeConnect(UniversalMesh& mesh, const uint8_t wijkMac[6]) {
  if (umMacIsZero(wijkMac)) return 0;
  uint8_t first = 1;
  while (first <= 13 && homeAsk(mesh, wijkMac, first, 1, 300) == 0) first++;
  if (first > 13) return 0;

  // A coordinator nearby also answers on the channels on both sides of its own, only less often. So the average
  // channel, weighted by the number of answers, is the real one.
  uint16_t sum = 0, total = 0;
  for (uint8_t ch = first > 1 ? first - 1 : 1; ch <= 13 && ch <= first + 2; ch++) {
    uint8_t answers = homeAsk(mesh, wijkMac, ch, 10, 150);
    if (answers) Serial.printf("[HOME] Channel %u: %u of 10 answered\n", ch, answers);
    sum   += ch * answers;
    total += answers;
  }
  uint8_t channel = total ? (2 * sum + total - 1) / (2 * total) : first;   // rounded
  mesh.transport().setChannel(channel);
  return channel;
}
#endif
