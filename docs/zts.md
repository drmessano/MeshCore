# Zero-Hop Time Sync (ZTS)

ZTS lets a mesh keep its clocks correct without every node having GPS or an internet connection. One node
with a good time source (the **Anchor**) announces the time. Nodes you have chosen to trust (**Relays**) pick it
up, fix their own clocks, and pass it on to the next hop. Nodes at the edge (**Listeners**, such as sensors or
companion-style devices) just take the time and stop.

Status: draft v1, supported on **repeater**, **room server** and **sensor** firmware. Not yet on companion radios.

## Why zero-hop

Normal MeshCore traffic is flooded or routed, so a time announcement could be replayed, delayed or forged by anything
along the way. ZTS packets are sent **direct with an empty path**: only nodes in radio range of the sender hear
them, and nobody forwards them. Time therefore moves exactly one trusted link at a time, and every link is signed.

- Stock repeaters that don't know about ZTS ignore these packets, so it is safe to mix with other firmware.
- Each hop is signed with the sending node's own Ed25519 key, over a timestamp taken at the moment of transmission.
- A node only accepts packets from nodes whose public key is on its own trust list.

## Roles

| Role | Gets time from | Listens for ZTS | Originates | Passes it on |
|---|---|---|---|---|
| **Anchor** | GPS, battery RTC or an operator-set clock | only if its own source is lost | yes (stratum 1) | no |
| **Relay** | a trusted neighbour | yes | no | yes (stratum + 1) |
| **Listener** | a trusted neighbour | yes | no | no |

*Stratum* is the number of hops from the anchor (anchor = 1). Nodes prefer, and age out, by stratum; the limit is 12.

## How a wave travels

```
 Anchor (stratum 1) ──► Relay A (2) ──► Relay B (3) ──► Listener (4)
   GPS                   trusts Anchor    trusts A        trusts B
```

1. Every interval (default 60 min) the Anchor creates a **wave**: a new sequence number and a wave id, stamped and
   signed, sent zero-hop.
2. A neighbour that trusts the Anchor checks the signature, rejects replays, and corrects its clock for the
   packet's airtime and its own processing delay.
3. If it is a Relay it waits a random 0.5-4 s (so neighbours don't collide) and sends its own signed packet with the
   **same wave id** and stratum + 1. The next hop trusts *this Relay*, not the Anchor.
4. Because the wave id is unchanged, a node that hears the same wave from two neighbours acts on it once.

Sub-second accuracy comes from stamping the packet at the instant the radio is keyed (the node signs first and then
waits for the stamped moment), and from compensating for time on air at the receiver.

## Quick start

You need to know each node's public key. Get it from the node's `get public.key` / advert, or the app.

**1. Pick the Anchor** (the node with GPS or a trusted clock):

```
zts source gps
zts role anchor
```

Use `zts source rtc` for a battery-backed RTC or `zts source manual` if you set the clock by hand
(`time <epoch>`). An Anchor refuses to run on a clock that has never been set.

**2. On each Relay**, trust the node *one hop closer to the anchor*, then enable the role:

```
zts trust add <64-hex pubkey of the previous hop>
zts role relay
```

**3. On each Listener**, trust the neighbour(s) it can hear, then:

```
zts trust add <64-hex pubkey of a neighbour>
zts role listener
```

**4. Check it.** After the next wave (or after setting `zts interval 5` on the anchor while testing):

```
zts
role=relay stratum=2 last_sync=41s ago offset=+12ms wave=3fa91c07bb02d4e1 trusted=1
```

Nodes with several trusted neighbours simply take whichever wave arrives first and ignore the rest.

## Commands

| Command | Meaning |
|---|---|
| `zts` or `zts status` | role, current stratum, seconds since sync, offset applied at last sync, last wave id, trust count. Shows `HOLD` if a large jump is waiting for confirmation |
| `zts role anchor\|relay\|listener\|off` | set the role. `off` ignores and sends nothing |
| `zts source gps\|rtc\|manual` | anchor only: where time comes from. `gps` needs a current fix with time applied |
| `zts interval <minutes>` | anchor only, 1-1440, default 60 |
| `zts trust add <pubkey>` | trust a neighbour (64 hex chars). Up to 16 |
| `zts trust del <prefix>` | remove by key prefix (at least 4 hex chars, must match exactly one key) |
| `zts trust list` | first 4 bytes of each trusted key |

All settings, the trust list, the anchor's sequence counter and replay state are stored in flash (`/zts.bin`) and
survive reboot.

## How the clock is corrected

| Situation | What the node does |
|---|---|
| First sync since boot | sets the clock to the received time |
| Difference under 50 ms | nothing |
| 50 ms to 2 s | **slews**: nudges the clock gradually (0.5 ms per second) so time never jumps |
| 2 s to 1 hour | steps the clock |
| Over 1 hour | **holds**. Only steps if a *second* trusted neighbour delivers the same wave with the same offset within 10 minutes |

The last rule exists so that one wrong or compromised neighbour can't throw a node's clock years off.
If something else sets the clock (the `time` command, GPS, a phone), ZTS follows it.

## Security notes

- Trust is **one hop deep**. A node verifies its neighbour's signature, not the anchor's. A compromised Relay can feed
  wrong time to everything downstream of it, limited to 1-hour steps unless a second trusted neighbour agrees.
- Replays are rejected three ways: per-anchor sequence numbers (kept across reboots), a memory of recent wave ids, and
  a fresh signed timestamp on every hop.
- The signature covers a `MCZTS1` context string so a ZTS signature can't be reused as an advert signature.
- Anyone can send RAW_CUSTOM packets, so unsigned or untrusted ones are simply dropped.

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| `not synced` forever | the sender's key isn't on this node's trust list, or it is out of direct radio range (ZTS never goes through a repeater) |
| Anchor sends nothing | `zts source gps` without a fix, or `rtc`/`manual` with the clock never set |
| Node syncs once then never again | it is hearing a worse source inside the 30 min hold-off, or the anchor's sequence counter went backwards (should not happen; the anchor protects against it) |
| `HOLD` in status | a neighbour claims a time more than 1 hour off. Fix the clock manually with `time <epoch>`, or get a second trusted neighbour to confirm |
| Offsets of tens of ms | normal until tuned: see below |

## Limits and tuning

- Accuracy against real UTC is bounded by the anchor. Stock GPS and RTC paths give whole seconds only, so all nodes agree
  with the anchor to a few ms but may be up to about a second from true UTC.
- The receive time is taken when the firmware's main loop sees the packet, not inside the radio interrupt, so loop
  latency adds to each hop. Measure offsets between neighbours on your hardware before relying on single-digit ms.
- Constants (interval, hold-offs, jitter, transmit lead, step limits) are at the top of
  `src/helpers/ZeroHopTimeSync.h` and are starting values to tune on the air.

## Packet format (for implementers)

RAW_CUSTOM (`0x0F`), ROUTE_TYPE_DIRECT, `path_len = 0`, 99-byte body, little endian:

| Offset | Size | Field |
|---|---|---|
| 0 | 2 | magic `0x545A` ("ZT") |
| 2 | 1 | version `0x01` |
| 3 | 1 | flags: bits 0-2 root source (0 none, 1 GPS, 2 NTP, 3 RTC, 4 manual), bits 3-7 must be 0 |
| 4 | 1 | stratum |
| 5 | 4 | anchor_pfx: first 4 bytes of the anchor's public key |
| 9 | 8 | wave_id (unchanged across hops) |
| 17 | 4 | wave_seq (unchanged across hops) |
| 21 | 4 | epoch_s: sender's time at start of transmit |
| 25 | 2 | frac_ms, 0-999 |
| 27 | 8 | sender_pfx: first 8 bytes of the sender's public key |
| 35 | 64 | Ed25519 signature |

Signed message: `"MCZTS1" || body[0..34]`. Wave id: first 8 bytes of
`SHA-256("MCZTS1-wave" || anchor_pubkey || wave_seq || epoch_s_root)`.

## Differences from the draft spec

- `wave_seq` is `max(previous + 1, minutes since 2025-01-01)`, so wiping an anchor's flash can't make it reuse old numbers.
- Per-anchor last sequence numbers are persisted across reboots.
- Slew is done in software; the RTC only has whole seconds and is stepped to the whole second.
- A Relay doesn't transmit a packet whose stratum would be 12 or more (nobody would accept it).
- A wave held for confirmation isn't passed on until confirmed.
- A node drops packets whose anchor is itself, and refuses two trusted keys that share their first 8 bytes.

## Where the code is

| File | What |
|---|---|
| `src/helpers/ZeroHopTimeSync.{h,cpp}` | protocol and state machine, no hardware dependencies |
| `src/helpers/ZtsNode.{h,cpp}` | binds it to Mesh, radio, RTC, identity, flash and the `zts` CLI |
| `src/Dispatcher.{h,cpp}` | `getLastRxMillis()`, `onPreSend()`, `onPreSendAborted()` hooks |
| `test/test_zts/` | host tests: `pio test -e native -f test_zts` |
