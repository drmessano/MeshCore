# Time Sync

Repeaters, room servers and sensors can keep their clocks right from each other over LoRa. A node with a good clock marks its own adverts, and nodes that trust it set their clock from them. No new packet types are used.

Companion radios do not take part.

## Roles

| Role | What it needs | Passes time on |
|---|---|---|
| **Source** | A GPS fix, an NTP server ([observer firmware](#ntp-observer-firmware) only), or `set timesync.time` | Yes, at stratum 1 |
| **Relay** | A trust list and `set timesync.relay on` | While it has heard a trusted source in the last 3 hours, at its source's stratum + 1 |
| **Listener** | A trust list (the default role) | No |

Stratum is the number of hops from the real time source. It must be below 8 for a node to accept it.

**Nobody is trusted until you say so**, so a freshly flashed node changes nothing about its clock from the mesh.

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

Check the result with `timesync`:

```
TimeSync: on, relay: off, own clock: none, trust: 1
Stratum: 1, interval: 60m
Last: a1b2c3d4 +12s, 340s ago
```

The first update arrives with the source's next zero-hop advert. Run `advert.zerohop` on the source to avoid waiting.

## When the clock changes

A trusted neighbour's advert is used when all of these hold:

- Time sync is on, and this node has no GPS, NTP or manual time of its own. Its own source always wins.
- The advert was heard zero-hop: not flooded, relayed or shared from an app.
- The sender is a repeater, room server or sensor advertising a good clock, and is on the trust list.
- While this node is synced, the sender's stratum is lower than its own.
- The time is between 2025 and 2050 and newer than the last advert from that sender.

The clock moves, forwards or backwards, when it differs by more than 2 seconds. Accuracy is whole seconds; expect a second or two of error per hop.

A node that passes time on sends a zero-hop advert a few seconds after first hearing its source, then every `timesync.interval` minutes. These adverts use airtime.

## Commands

See [Time Sync in CLI Commands](./cli_commands.md#time-sync).

## NTP (observer firmware)

The [observer firmware](https://github.com/drmessano/MeshCore/tree/observer-timesync) is a stratum 1 source while an NTP server has answered in the last 3 hours. Set up its Wi-Fi and it needs no GPS and no manual time.

## Feeding a source from a computer

A node without GPS or NTP can be fed over USB from an NTP server or a serial clock, using `tools/timesync_feed.py` from the [meshcore-timesync](https://github.com/drmessano/meshcore-timesync) library:

```sh
pip install pyserial
tools/timesync_feed.py --node /dev/cu.usbserial-0001 --ntp pool.ntp.org
tools/timesync_feed.py --node /dev/cu.usbserial-0001 --clock-port /dev/cu.usbserial-FTDI --clock-baud 9600
```

It sends the time every 15 minutes. The node stops acting as a source an hour after the last one. The serial clock format is NMEA RMC by default.

## Limits

- A compromised relay can feed any time to the nodes that trust it. There is no second-source confirmation.
- A trust entry shorter than a whole key is matched on 4-8 bytes. Give the whole key where it matters.
- If a source's clock ran ahead and was corrected back, its adverts look like replays until its time passes the remembered one, or the listener reboots.
- Replay protection is held in memory. After a reboot, an old recorded advert is accepted once.
