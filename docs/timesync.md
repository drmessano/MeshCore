# Time Sync

Repeaters, room servers and sensors can keep their clocks right from each other over LoRa. A node with a good clock marks its own adverts, and nodes that trust it set their clock from them. No new packet types are used.

Companion radios do not take part.

## Roles

| Role | What it needs | Passes time on |
|---|---|---|
| **Source** | A GPS fix, an NTP server ([ESP32 room server](#ntp-room-server) or [observer firmware](#ntp-observer-firmware)), or `set timesync.time` | Yes, at stratum 1 |
| **Relay** | A trust list and `set timesync.relay on` | While it has heard a trusted source in the last 3 hours, at its source's stratum + 1 |
| **Listener** | A trust list (the default role) | No |

Stratum is the number of hops from the real time source. It must be below 8 for a node to accept it.

**Nobody is trusted until you say so**, so a freshly flashed node changes nothing about its clock from the mesh.

A node with more than one of its own uses the best one: **GPS, then NTP, then `set timesync.time`**. While GPS has the clock, the room server leaves NTP off and `set timesync.time` is refused. While NTP has it, `set timesync.time` is refused too. GPS keeps the clock for an hour after its last good fix.

## Setup

Commands are entered over the USB serial console or as admin over the mesh.

1. On the **source**, get its public key:
   ```
   get public.key
   ```
   With GPS or NTP there is nothing else to set. Without either, set its clock:
   ```
   set timesync.time 1767225600
   ```
2. On each **relay**, trust the node one hop closer to the source, then enable relaying:
   ```
   set timesync.trust <that node's public key>
   set timesync.relay on
   ```
3. On each **listener**, set the same trust entry. Leave relaying off.

A node only takes time from a trusted node it hears **directly** (zero-hop). Relays carry it further.

Check the result with `timesync` (see [Reading the status](#reading-the-status)).

The first update arrives with the source's next zero-hop advert. Run `advert.zerohop` on the source to avoid waiting.

## Finding sources to trust

Run `timesync.heard` on a node to list the neighbours it hears directly that are advertising time, trusted or not:

```
A1B2C3D4E5F60718 s1 5m
9F8E7D6C1A2B3C4D s2 41m*
```

Each line is the first 16 characters of the node's public key, its stratum, and how long ago it was heard. `*` marks a node already on the trust list. The list holds the 6 most recently heard over the last 24 hours, and starts empty after a reboot. Nodes send their zero-hop advert every hour by default, so give it that long to fill.

To trust one, add its 16 characters (or its whole public key) to the trust list. `set timesync.trust` replaces the whole list, so include the entries from `get timesync.trust` that you want to keep:

```
set timesync.trust 9f8e7d6c1a2b3c4d,a1b2c3d4e5f60718
```

Entries of 8 to 14 characters saved by earlier versions still work, but cannot be entered again.

## Limits on a trusted source

A trusted node can be wrong, or turn against you. These limits apply on their own, with nothing to set.

| Trusted sources heard in the last 65 minutes | Mode | What happens |
|---|---|---|
| 2 or more | `quorum` | The first sync, and any step over 60 seconds, needs two of them to agree within 5 seconds |
| 1 | `single` | Once the clock has been good since boot, sources can move it at most 60 seconds net in each 24 hours |

- **After a reboot**, with two or more nodes on the trust list, the node waits for two to agree. If only one has been heard after 65 minutes, it takes that one's time.
- **The first sync is otherwise unlimited**, because an unset clock can be years out.
- **Agreement needs independent sources.** Two relays fed by the same node will agree even when it is wrong.
- A large honest correction on a node with one source needs a reboot.

Keep trusted sources at the default advert interval (60 minutes) or faster, or they can miss the 65-minute window.

## Reading the status

Run `timesync` over USB, or as admin over the mesh, to see whether a relay or listener is following a time source or freewheeling:

```
TimeSync: on, relay: on, own clock: none, trust: 2
Stratum: 2, mode: quorum (2 heard)
Last: A1B2C3D4 +12s, 340s ago
Adj: 3
```

`Stratum` is the line to read:

| Stratum | Meaning |
|---|---|
| `1` | The node has its own source (GPS, NTP or a set time) |
| `2` or higher | It heard a trusted source in the last 3 hours, this many steps from real time |
| `freewheeling` | Nothing trusted heard in 3 hours, or nothing since reboot |

The other lines:

- `mode` is `quorum` or `single` (see [Limits on a trusted source](#limits-on-a-trusted-source)).
- A `Waiting:`, `Conflict:` or `Rejected:` line appears when a trusted source was not followed, with its key and how far ahead of this node it was. `Waiting` means the node just booted and wants a second source, `Conflict` that two or more are heard and none agrees with it, and `Rejected` that it would pass the 60-second limit.
- The advert interval is shown by `get timesync.interval`.
- `own clock` is `gps`, `ntp` or `feed` (set with `set timesync.time`) on a source, otherwise `none`.
- `Last` shows which node this one last synced from (the start of its public key), how far ahead of this node's clock it was, and how long ago.
- `Adj` counts how many times the clock has been moved since reboot.

A difference of 2 seconds or less leaves the clock alone: `Last` is updated, `Adj` is not.

Companion radios do not take part in time sync, so they show nothing about it. From a companion, log in to a relay as admin and run `timesync`.

## When the clock changes

A trusted neighbour's advert is used when all of these hold:

- Time sync is on, and this node has no GPS, NTP or manual time of its own. Its own source always wins.
- The advert was heard zero-hop: not flooded, relayed or shared from an app.
- The sender is a repeater, room server or sensor advertising a good clock, and is on the trust list.
- While this node is synced, the sender's stratum is lower than its own.
- The time is between 2025 and 2050 and newer than the last advert from that sender.

The [limits above](#limits-on-a-trusted-source) also have to allow it. The clock moves, forwards or backwards, when it differs by more than 2 seconds. Accuracy is whole seconds; expect a second or two of error per hop.

A node that passes time on sends a zero-hop advert a few seconds after first hearing its source, then every `timesync.interval` minutes. These adverts use airtime.

## Commands

See [Time Sync in CLI Commands](./cli_commands.md#time-sync).

## NTP (room server)

The room server firmware on ESP32 boards can get its time from an NTP server, and is then a stratum 1 source. nRF52 and other boards without Wi-Fi can't. It needs room server firmware `v1.19.0.ts2` or later, from the [web flasher](https://drmessano.github.io/MeshCore/) or this fork's [releases](https://github.com/drmessano/MeshCore/releases). Only IPv4 is used.

```
set wifi.ssid <network name>
set wifi.pwd <password>
```

That is all it needs. Wi-Fi comes on for a few seconds once an hour and is otherwise off. Check it with `ntp`:

```
Wi-Fi: mynetwork, server: pool.ntp.org
Last reply: 340s ago
```

`timesync` then shows `own clock: ntp`. To use another server, `set ntp.server <name>`. To turn NTP off, `set wifi.ssid none`.

`start ota` takes over the Wi-Fi, so NTP stops until the next reboot.

## NTP (observer firmware)

The [observer firmware](https://github.com/drmessano/MeshCore/tree/observer-timesync) is a stratum 1 source while an NTP server has answered in the last 3 hours. Set up its Wi-Fi and it needs no GPS and no manual time.

## Feeding a source from a computer

A node without GPS or NTP can be fed over USB by a computer that reads the time from **NMEA over serial** (a GPS receiver or a clock) or from an NTP server. The computer runs `tools/timesync_feed.py` from the [meshcore-timesync](https://github.com/drmessano/meshcore-timesync) library, which sends `set timesync.time` to the node. The node is then a stratum 1 source.

```sh
git clone https://github.com/drmessano/meshcore-timesync
cd meshcore-timesync
pip install pyserial
```

It needs Python 3.8 or later.

### NMEA over serial

You need two serial ports: one for the node and one for the time device. Use a USB adapter that matches the device's signal level, RS-232 or TTL.

First check what the tool reads, without touching a node:

```sh
tools/timesync_feed.py --clock-port /dev/ttyUSB1 --clock-baud 9600 --dry-run --once
```

Then feed the node:

```sh
tools/timesync_feed.py --node /dev/ttyUSB0 --clock-port /dev/ttyUSB1 --clock-baud 9600
```

Port names depend on the computer, for example `/dev/ttyUSB0` on Linux, `/dev/cu.usbserial-0001` on macOS or `COM3` on Windows. The port is opened as 8N1, and `--clock-baud` defaults to 9600.

| `--format` | Reads |
|---|---|
| `rmc` (default) | NMEA RMC, only while its status is `A` (receiver locked) |
| `zda` | NMEA ZDA. It has no lock flag, so a device that lost its reference is still believed |
| `nmea` | Either of the two |
| `strptime` | Another text format, given with `--strptime-format`, in UTC |

Prefer RMC if the device can send it. Lines with a bad NMEA checksum are ignored.

### From an NTP server

```sh
tools/timesync_feed.py --node /dev/ttyUSB0 --ntp pool.ntp.org
```

### Fine tuning

A serial line starts some time after the second it states, often a few hundred milliseconds. To measure that delay against an NTP server:

```sh
tools/timesync_feed.py --clock-port /dev/ttyUSB1 --calibrate-ntp pool.ntp.org
```

It prints the `--line-offset-ms` value to add from then on. The node counts whole seconds, so this matters only when the delay is large.

| Option | Meaning |
|---|---|
| `--interval` | Seconds between updates: 900 by default, under 3600 |
| `--line-offset-ms` | Delay of the serial line after the time it states |
| `--mark` | Which byte of the line marks the time: `first` (default) or `last` |
| `--latency-ms` | Delay between sending the command and the node applying it |
| `--once` | Set the time once and exit |

`--help` lists them all.

### Keeping it running

The tool runs until stopped and logs each update. A failed update is logged and tried again at the next interval. If a USB adapter is unplugged, restart the tool. The node stops acting as a source an hour after the last update.

One copy feeds one node. Only one program can read a serial time device, so feed other nodes from NTP, or let them follow the first node over LoRa.

## Limits

- A node with one source takes any time from it at the first sync after boot. With two, a lone one is taken if the other is not heard for the first 65 minutes.
- A trust entry is matched on the first 8 bytes of the key.
- If a source's clock ran ahead and was corrected back, its adverts look like replays until its time passes the remembered one, or the listener reboots.
- Replay protection is held in memory. After a reboot, an old recorded advert is accepted once.
