# Observer + room server + timesync

This branch is [agessaman's observer firmware](https://github.com/agessaman/MeshCore/tree/observer-firmware)
plus [meshcore-timesync](https://github.com/drmessano/meshcore-timesync), built for the
Heltec Wireless Tracker.

## Install

1. First time: flash the `-merged.bin` from the [`ota` branch](https://github.com/drmessano/MeshCore/tree/ota) over USB.
2. Set up WiFi and MQTT as in [MQTT_IMPLEMENTATION.md](MQTT_IMPLEMENTATION.md). Change the default passwords.
3. Turn on timesync relaying or trust as described in the meshcore-timesync README.

## Updates

Turn on GitHub Pages for this repository (Settings > Pages, branch `ota`, folder `/`).
Then run `ota update` on the device. It reboots only if a newer build is published;
check with `ver`. `ota check` needs an HTTPS connection beside the running MQTT bridge and may
fail for lack of memory on this board.

## Time sources

A GPS fix or an NTP server reply in the last 3 hours makes this node a stratum 1 source.

## Picking up upstream changes

    git fetch https://github.com/agessaman/MeshCore.git observer-firmware
    git merge FETCH_HEAD
