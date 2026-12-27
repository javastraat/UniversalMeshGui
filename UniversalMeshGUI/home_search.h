#pragma once
// Search by Home key: a node asks on the Home channel "who is my coordinator?" and only a coordinator with the same
// Home key can read the question and answer it. Both packets carry the same random number, so a recorded answer
// is of no use later.

#include "UniversalMesh.h"

// Our own v2 payload types; the library passes types it does not know to onReceiveV2()
constexpr uint8_t HOME_SEARCH_ASK    = 0x70;   // node -> everyone: random number
constexpr uint8_t HOME_SEARCH_ANSWER = 0x71;   // coordinator -> that node: the same random number
constexpr size_t  HOME_SEARCH_LEN    = 4;

// True for a search packet that really came in encrypted with the Home key (the library has checked it by now)
static inline bool isHomeSearch(UniversalMesh& mesh, const MeshPacketV2* packet, size_t len, uint8_t type) {
  return packet->payloadType == type && len == HOME_SEARCH_LEN &&
         mesh.findChannelSlotByHash(packet->channelHash) == UM_WIJK_CHANNEL_SLOT &&
         !umHasFlag(packet, UM_FLAG_UNENCRYPTED_HAM);
}
