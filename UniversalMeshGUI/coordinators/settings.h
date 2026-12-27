// settings.h — settings and login of a coordinator with the UniversalMesh LoRa link, see settings.cpp
#pragma once
#include <ESPAsyncWebServer.h>
#include "UniversalMesh.h"

void settingsLoad();                          // first thing in setup()
const UMNodeConfig& settings();               // fixed after settingsLoad(): changes take effect after a restart
void settingsWifiFallback();                  // the saved Wi-Fi did not work, the one in the firmware did
void setupSettingsWeb(AsyncWebServer& server); // before any other route: it puts the login in front of them
void loopSettings();                          // BOOT button: forget the login
