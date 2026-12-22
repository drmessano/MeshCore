# Observer + room server + timesync

This branch is [agessaman's observer firmware](https://github.com/agessaman/MeshCore/tree/observer-firmware)
plus [meshcore-timesync](https://github.com/drmessano/meshcore-timesync), built as a room server
for every board that can run it.

## Boards

Every board with an upstream `_room_server_observer_mqtt` build, plus these, added here and not
tested on hardware: Meshadventurer (SX1262, SX1268), ThinkNode M2, M5 and M9, Heltec V4 TFT,
Nibble Screen Connect and Nibble Zero Connect.

The observer needs WiFi, so nRF52, RP2040 and STM32 boards cannot run it. The single-core
ESP32-C3 and C6 boards (Xiao C3, LilyGo TLora C6, M5Stack Unit C6L) are not built either: the
bridge and updater use both cores. Those boards can use the standard room server with timesync.
LilyGo TLora V2.1 is left out because the firmware does not fit its flash. ThinkNode M9 has no SNMP.
On ThinkNode M2 and M5 and the Nibble and Meshadventurer boards the partition layout differs from
the standard firmware, so first install must be the `-merged.bin` over USB.

## Install

1. First time: flash your board's `-merged.bin` from the [`ota` branch](https://github.com/drmessano/MeshCore/tree/ota)
   over USB at address 0x0. This can erase settings, so note them first.
2. Set up WiFi and MQTT as in [MQTT_IMPLEMENTATION.md](MQTT_IMPLEMENTATION.md). Change the default passwords.
3. Set up trust and relaying as described in [docs/timesync.md](https://drmessano.github.io/MeshCore/docs/timesync/).

## Updates

Run `ota update` on the device. It reboots only if a newer build is published;
check with `ver`. `ota check` needs an HTTPS connection beside the running MQTT bridge and may
fail for lack of memory on boards without PSRAM.

## Time sources

A GPS fix or an NTP server reply in the last 3 hours makes this node a stratum 1 source.

## Picking up upstream changes

    git fetch https://github.com/agessaman/MeshCore.git observer-firmware
    git merge FETCH_HEAD
