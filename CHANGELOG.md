# Changelog

All important changes in UniversalMesh GUI, newest first. There are no version numbers yet, so the changes are listed
by date.

## 2026-12-28

### New

- **Status page of another Wijk** on the ETH Elite LoRa: *Status* in the Known Wijks card asks a Wijk or repeater for
  its battery, uptime, airtime and the Wijks it hears, over LoRa. Programs can use `/wijk_page`, as in the UniversalMesh
  firmware.
- **Reboot and DFU for repeaters** on the ETH Elite LoRa: with the repeater's admin key in *Settings*, the Known Wijks
  card can restart a repeater or put it into Bluetooth update mode. It asks first and shows the repeater's confirmation.

## 2026-12-27

This day brings UniversalMesh v2 to the project. "ETH Elite LoRa" below is the `coordinator_eth_elite_lora` build.

### New

- **Encrypted Home channel** for your own sensors, with name, salt and key from `secrets.h`. The ESP32, T8-S3, C6 and
  T-LoRa Pager builds send their readings over it when it is set, and use v1 when it is not.
- **Home channel to MQTT:** only the readings of your Home channel are published. Channel 1 and 112 stay on the
  dashboard.
- **LoRa link to other Wijks** on the ETH Elite: a UniversalMesh gateway on 869.556 MHz, SF7. It replaces the old v1
  LoRa link on 868.0 MHz and "Send via LoRa".
- **Send Message:** choose the channel, the Wijk (this one, all or one) and the client. The MQTT topic `lora/tx` sends
  v2 messages too, by default on the Home channel.
- **Known Wijks** card with a Discover button.
- **Settings page** on the ETH Elite LoRa: name, position, Wi-Fi, MQTT, LoRa, cluster and three channels.
- **Login** for the dashboard, the API and firmware updates on the ETH Elite LoRa. The first visitor chooses the
  password; holding the BOOT button for 10 seconds clears it.
- **Sensors and pager find the coordinator by Home key**, so a coordinator can be replaced without flashing them again.
  `HOME_WIJK_MAC` is optional and ties a sensor to one coordinator.

### Improved

- The packet log shows v2 packets with type and channel, sent messages and long texts, and marks 112. Nodes are labelled
  UM v1 or v2.
- The dashboard shows the status of the Home channel, MQTT and LoRa.
- Sensor nodes and the T-LoRa Pager show received v2 messages. The pager searches again when it loses the coordinator.
- MQTT also works over Wi-Fi.
- ETH Elite LoRa: the network cable goes first. It waits 20 seconds for the cable, and leaves Wi-Fi when the cable comes
  up later. If the saved Wi-Fi does not work, it uses the one from the firmware.
- A v1 node shows the name from its readings until it announces one.
- Browser popups are now windows inside the page.

### Fixed

- The web firmware update was cut off by the 5 second watchdog.
- Two coordinators on one MQTT broker disconnected each other.
- Names and messages are escaped in the dashboard.
- The T-LoRa Pager build works again.

### Libraries

- UniversalMesh v2.0.0-beta.5 with later fixes, pinned to one commit in all builds so a clean checkout builds.
- RadioLib 7.8.1, needed by the UniversalMesh LoRa code.

## 2026-04-24

- **ESPHome component** (`components/universalmesh`) for ESP8266, ESP32 and ESP32-S3, with examples in `esphome/`. It
  searches for the coordinator before Wi-Fi starts, and uses the UniversalMesh library directly.

## 2026-04-18

- Firmware update through the web page (`/api/ota`), because network updates over the W5500 Ethernet chip were
  unreliable. The file is received completely before it is written.
- The time message after a restart waits until the internet time is known.

## 2026-04-17

- When a node announces itself over LoRa, the coordinator sends it its name (RIC 8) and the time (RIC 224).
- `messenger.py`: improved, with options to send an identification and the time.

## 2026-04-15

- Dashboard: nodes and log come in one request (`/api/fast`), so it updates with less traffic.
- Several fixes for LoRa, Ethernet and updates.

## 2026-04-13

- LoRa: choose the frequency per message, spreading factor from SF12 to SF9 (faster), and more log output.
- Send LoRa messages over MQTT (`lora/tx`).
- Fixes for LoRa receiving, the hostname and the page layout.

## 2026-04-12

- **First LoRa support** on the ETH Elite coordinator, in its own build.
- **T-Display sensor node:** shows received messages on its screen. Press the button for screen on/off, hold it for
  dark or light.

## 2026-04-08 to 2026-04-11

- **T-LoRa Pager client.**

## 2026-04-01 to 2026-04-05

- ESP32-S3 sensor node and a coordinator for the plain ESP32.
- Coordinators and nodes each have their own files and are sorted by board.
- The heartbeat goes every 120 seconds instead of 60, to keep the mesh quieter.

## 2026-03-30

- **Firmware updates over Wi-Fi for the nodes**, started with the `update` command, with a time limit of 2 minutes.
- Filter the log by node.

## 2026-03-29

- The coordinator publishes its own status over MQTT.
- Motion sensor (PIR) option for the nodes, and support for the RGB LED on the C6 node.
- The network map shows the data flow and zooms by itself.
- Fixes for the layout on phones and for the message list reloading.

## 2026-03-28

- **First version**: coordinators with web dashboard and sensor nodes, on top of the UniversalMesh library.
- Commands to the nodes: `reboot`, `info` and `info:long`.
