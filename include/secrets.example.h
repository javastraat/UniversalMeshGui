#ifndef SECRETS_H
#define SECRETS_H

#define WIFI_SSID "YOUR SSID HERE"
#define WIFI_PASS "YOUR PASSWORD HERE"

#define MQTT_BROKER "MQTT BROKER IP HERE" // Your Home Assistant or Mosquitto IP
#define MQTT_PORT   1883
#define MQTT_USER   ""             // Leave empty if no authentication
#define MQTT_PASS   ""

// Optional: login of the ETH Elite LoRa coordinator. Without it the first visitor chooses the password.
// #define WEB_USER "admin"
// #define WEB_PASS "AT LEAST 8 CHARACTERS"

// Optional: position other Wijks see (leave out to report 0,0)
// #define MESH_LATITUDE  52.00000f
// #define MESH_LONGITUDE 5.00000f

// Optional: Home channel for your own v2 sensors, the only v2 channel that goes to MQTT.
// Every sensor needs the same name, salt and key. Make a key with: openssl rand -hex 16
// #define HOME_CHANNEL_NAME "my-home"                 // 1 to 23 characters
// #define HOME_CHANNEL_SALT ""                        // up to 31 characters
// #define HOME_CHANNEL_KEY  "PUT YOUR OWN KEY HERE"   // 16 to 32 characters
// #define HOME_WIJK_MAC     "AA:BB:CC:DD:EE:FF"       // sensors: only this coordinator (default: search by Home key)
#endif