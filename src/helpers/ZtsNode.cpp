#include "ZtsNode.h"
#include <SHA256.h>
#include <helpers/sensors/LocationProvider.h>
#include <Utils.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZTS_STATE_FILE "/zts.bin"

bool ZtsNode::verify(const uint8_t pub[zts::PUBKEY_LEN], const uint8_t sig[zts::SIG_LEN], const uint8_t* msg, size_t len) {
  mesh::Identity id(pub);
  return id.verify(sig, msg, (int)len);
}

void ZtsNode::sha256Trunc8(const uint8_t* msg, size_t len, uint8_t out[8]) {
  SHA256 sha;
  sha.update(msg, len);
  sha.finalize(out, 8);
}

uint32_t ZtsNode::random(uint32_t lo, uint32_t hi) {
  if (hi <= lo) return lo;
  return lo + _mesh.getRNG()->nextInt(0, hi - lo + 1);
}

// RAW_CUSTOM, DIRECT, path_len = 0: heard only by zero-hop neighbours and never forwarded.
bool ZtsNode::queueTx(const uint8_t body[zts::BODY_LEN]) {
  mesh::Packet* pkt = _mesh.createRawData(body, zts::BODY_LEN);
  if (!pkt) return false;
  _mesh.sendDirect(pkt, NULL, 0, 0);
  return true;
}

mesh::PreSendAction ZtsNode::onPreSend(mesh::Packet* pkt, uint32_t& defer_ms) {
  if (pkt->getPayloadType() != PAYLOAD_TYPE_RAW_CUSTOM || pkt->payload_len != zts::BODY_LEN) return mesh::PRESEND_GO;
  switch (_ts.prepareTx(pkt->payload, pkt->payload_len, defer_ms)) {
    case zts::TX_DEFER: return mesh::PRESEND_DEFER;
    case zts::TX_DROP:  return mesh::PRESEND_DROP;
    default:            break;
  }
  // A foreign RAW_CUSTOM packet of the same length is returned untouched by prepareTx(); treat it as normal.
  zts::Wire w;
  return zts::decode(pkt->payload, pkt->payload_len, w) ? mesh::PRESEND_GO_HELD : mesh::PRESEND_GO;
}

zts::Source ZtsNode::anchorSource(zts::Source configured) {
  switch (configured) {
    case zts::SRC_GPS: {
      LocationProvider* gps = _sensors.getLocationProvider();
      // GPS time has been written into the RTC and the fix is currently good
      return (gps && gps->isValid() && !gps->waitingTimeSync()) ? zts::SRC_GPS : zts::SRC_NONE;
    }
    case zts::SRC_RTC:
    case zts::SRC_NTP:      // fed over the CLI by tools/zts_feed.py; freshness is enforced inside TimeSync
    case zts::SRC_MANUAL:
      return rtcGet() >= zts::MIN_PLAUSIBLE_EPOCH ? configured : zts::SRC_NONE;   // refuse to anchor on an unset clock
    default:
      return zts::SRC_NONE;
  }
}

size_t ZtsNode::loadState(uint8_t* buf, size_t cap) {
  if (!_fs) return 0;
#if defined(RP2040_PLATFORM)
  File f = _fs->open(ZTS_STATE_FILE, "r");
#else
  File f = _fs->open(ZTS_STATE_FILE);
#endif
  if (!f) return 0;
  size_t n = f.read(buf, cap);
  f.close();
  return n;
}

void ZtsNode::saveState(const uint8_t* buf, size_t len) {
  if (!_fs) return;
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  _fs->remove(ZTS_STATE_FILE);
  File f = _fs->open(ZTS_STATE_FILE, FILE_O_WRITE);
#elif defined(RP2040_PLATFORM)
  File f = _fs->open(ZTS_STATE_FILE, "w");
#else
  File f = _fs->open(ZTS_STATE_FILE, "w", true);
#endif
  if (f) { f.write(buf, len); f.close(); }
}

// ---- CLI -------------------------------------------------------------------------------------------
//   zts | zts status
//   zts role anchor|relay|listener|off
//   zts source gps|ntp|rtc|manual     (anchor only: where the time comes from)
//   zts time <epoch_ms>               (anchor only: set the clock, ms precision, forward or back)
//   zts maxage <minutes>              (anchor only: 0 = off. ntp/manual anchors go quiet if not fed this recently)
//   zts interval <minutes>            (anchor only)
//   zts trust add <64-hex pubkey> | del <hex prefix, >=4 chars> | list

static bool word(const char*& p, const char* w) {
  size_t n = strlen(w);
  if (strncmp(p, w, n) != 0 || (p[n] != 0 && p[n] != ' ')) return false;
  p += n; while (*p == ' ') p++;
  return true;
}

bool ZtsNode::handleCommand(const char* a, char* reply) {
  while (*a == ' ') a++;
  if (*a == 0 || word(a, "status")) {
    _ts.formatStatus(reply, 150);
  } else if (word(a, "role")) {
    zts::Role r;
    if (word(a, "anchor")) r = zts::ROLE_ANCHOR;
    else if (word(a, "relay")) r = zts::ROLE_RELAY;
    else if (word(a, "listener")) r = zts::ROLE_LISTENER;
    else if (word(a, "off")) r = zts::ROLE_OFF;
    else { strcpy(reply, "Usage: zts role anchor|relay|listener|off"); return true; }
    _ts.setRole(r);
    strcpy(reply, "OK");
  } else if (word(a, "source")) {
    zts::Source s;
    if (word(a, "gps")) s = zts::SRC_GPS;
    else if (word(a, "ntp")) s = zts::SRC_NTP;
    else if (word(a, "rtc")) s = zts::SRC_RTC;
    else if (word(a, "manual")) s = zts::SRC_MANUAL;
    else { strcpy(reply, "Usage: zts source gps|ntp|rtc|manual"); return true; }
    _ts.setSource(s);
    strcpy(reply, "OK");
  } else if (word(a, "time")) {
    char* end = NULL;
    unsigned long long ms = strtoull(a, &end, 10);
    int64_t off = 0;
    if (end == a || *end != 0) { strcpy(reply, "Usage: zts time <epoch_ms>"); return true; }
    if (!_ts.setTimeMs((uint64_t)ms, off)) { strcpy(reply, "ERR: anchor/off role only, and time must be 2025-2099"); return true; }
    snprintf(reply, 150, "OK offset=%+ldms", (long)off);
  } else if (word(a, "maxage")) {
    int m = atoi(a);
    if (m < 0 || m > (int)zts::MAX_AGE_LIMIT_MIN) { strcpy(reply, "ERR: maxage is 0-10080 minutes"); return true; }
    _ts.setMaxAgeMinutes(m);
    strcpy(reply, "OK");
  } else if (word(a, "interval")) {
    int m = atoi(a);
    if (m < 1 || m > 1440) { strcpy(reply, "ERR: interval is 1-1440 minutes"); return true; }
    _ts.setIntervalMinutes(m);
    strcpy(reply, "OK");
  } else if (word(a, "trust")) {
    if (word(a, "list")) {
      int n = 0;
      n += snprintf(reply, 150, "%u trusted:", (unsigned)_ts.trustCount());
      for (uint8_t i = 0; i < _ts.trustCount() && n < 140; i++) {
        char hex[9]; mesh::Utils::toHex(hex, _ts.trustKey(i), 4);
        n += snprintf(reply + n, 150 - n, " %s", hex);
      }
    } else if (word(a, "add")) {
      uint8_t key[zts::PUBKEY_LEN];
      if (strlen(a) < zts::PUBKEY_LEN * 2 || !mesh::Utils::fromHex(key, zts::PUBKEY_LEN, a)) { strcpy(reply, "ERR: need 64 hex chars"); return true; }
      if (memcmp(key, selfPubKey(), zts::PUBKEY_LEN) == 0) { strcpy(reply, "ERR: that is this node"); return true; }
      strcpy(reply, _ts.trustAdd(key) ? "OK" : "ERR: list full or 8-byte prefix collision");
    } else if (word(a, "del")) {
      size_t hl = strlen(a);
      uint8_t pfx[zts::PUBKEY_LEN];
      if (hl < 4 || (hl & 1) || hl > zts::PUBKEY_LEN * 2 || !mesh::Utils::fromHex(pfx, hl / 2, a)) { strcpy(reply, "ERR: need an even number (>=4) of hex chars"); return true; }
      strcpy(reply, _ts.trustDel(pfx, hl / 2) ? "OK" : "ERR: no unique match");
    } else {
      strcpy(reply, "Usage: zts trust add <pubkey>|del <prefix>|list");
    }
  } else {
    strcpy(reply, "Usage: zts [status|role|source|time|maxage|interval|trust]");
  }
  return true;
}
