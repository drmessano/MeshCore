# Zero-Hop Time Sync (ZTS)

Spreads trusted time across a mesh one zero-hop link at a time. Each node trusts only the neighbours it has
been told to trust. A packet is heard by direct neighbours only and is never forwarded.

| Role | Clock source | Receives ZTS | Originates | Regenerates |
|---|---|---|---|---|
| Anchor | GPS / RTC / manual | only if its own source is lost | yes, stratum 1 | no |
| Relay | ZTS | yes | no | yes (stratum + 1) |
| Listener | ZTS | yes | no | no |

A Relay that accepts a wave sets its clock, then sends a new packet signed with **its own** key and stamped with
its **own** new time. The anchor's `anchor_pfx`, `wave_id` and `wave_seq` are copied unchanged, so a node acts on a
given wave once, however many neighbours repeat it.

Supported on repeater, room server and sensor firmware. Companion radios: not yet (no text CLI; needs a companion command).

## CLI

```
zts                          status: role, stratum, last sync, offset, wave id
zts role anchor|relay|listener|off
zts source gps|rtc|manual    anchor only: where its time comes from
zts interval <minutes>       anchor only, 1-1440, default 60
zts trust add <64-hex pubkey>
zts trust del <hex prefix>   >= 4 hex chars, must match exactly one key
zts trust list
```

Typical chain: on every node `zts trust add` the pubkey of the neighbour(s) it should hear from, then
`zts role relay` (or `listener`). On the node with GPS: `zts source gps`, `zts role anchor`.
Relays must trust the *previous hop*, not the anchor.

## Packet

RAW_CUSTOM (0x0F), DIRECT, `path_len = 0`, 99-byte body, little endian. See the spec for the field table.
Signed message is `"MCZTS1" || body[0..34]` (context string not transmitted). Signature is Ed25519 with the node key.

## Where things are

| File | What |
|---|---|
| `src/helpers/ZeroHopTimeSync.{h,cpp}` | protocol and state machine, no hardware dependencies |
| `src/helpers/ZtsNode.{h,cpp}` | binds it to Mesh / radio / RTC / identity / flash, and the `zts` CLI |
| `src/Dispatcher.{h,cpp}` | `getLastRxMillis()`, `onPreSend()`, `onPreSendAborted()` |
| `test/test_zts/` | host tests (`pio test -e native -f test_zts`) |

## Differences from draft v1

- `wave_seq` is `max(previous + 1, minutes since 2025-01-01)`, so wiping flash cannot make an anchor reuse old numbers
  (every receiver would otherwise ignore it forever). Still strictly increasing and persisted before TX.
- `last_seq` per anchor is persisted too, so a reboot does not reopen a replay window.
- Slew is done in software at 500 ppm (1 ms per 2 s). The RTC only has whole seconds, so sub-second time lives in
  ZTS's own clock model; the RTC is stepped to the whole second on every step. If anything else sets the RTC (CLI,
  GPS, phone) ZTS follows it.
- A Relay does not transmit a regenerated packet whose stratum would be `>= ZTS_MAX_STRATUM`; no one would accept it.
- A wave held for the `ZTS_MAX_STEP` check is not regenerated until a second neighbour confirms it.
- Packets whose `anchor_pfx` is our own key are dropped (our wave coming back).
- Two trusted keys that share their first 8 bytes are refused (receive-side lookup would be ambiguous).
- Stamp-and-hold: remaining time is measured after signing, so signing cost eats into the 250 ms lead rather than
  delaying the stamp. A busy channel after the hold counts as a retry like a late stamp does.

## Known limits

- Accuracy against UTC is bounded by the anchor's clock. Stock GPS/RTC paths only give whole seconds, so
  the network agrees with the anchor to a few ms but may be up to ~1 s from true UTC until the anchor is given a
  sub-second source (`TimeSync::alignToSource()` exists for a PPS hookup).
- RxDone is timestamped when `Dispatcher::checkRecv` sees the packet, not in the radio ISR. Polling latency is
  therefore added to every hop. Measure it on each radio before trusting the sub-10 ms numbers.
- Trust is one hop deep: a compromised trusted Relay poisons everything downstream, bounded by the 1 hour step
  limit and the second-neighbour confirmation.
