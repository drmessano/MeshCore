#pragma once

// MeshCore Zero-Hop Time Sync (ZTS), draft v1.
//
// Spreads trusted time hop by hop. Packets are PAYLOAD_TYPE_RAW_CUSTOM, ROUTE_TYPE_DIRECT with an
// empty path, so only zero-hop neighbours hear them and nothing forwards them. Each Relay verifies a
// *trusted neighbour's* signature, syncs its clock, then re-signs with its own key and re-sends with
// stratum+1, keeping the anchor's wave_id/wave_seq unchanged so no node acts on one wave twice.
//
// This file has no hardware dependencies. All platform access goes through zts::Host.

#include <stdint.h>
#include <stddef.h>

namespace zts {

// ---- wire format (99 bytes, little endian) --------------------------------------------------------
static const uint16_t MAGIC = 0x545A;         // "ZT"
static const uint8_t  VERSION = 1;
static const size_t   BODY_LEN = 99;
static const size_t   SIGNED_BODY_LEN = 35;   // body[0..34]
static const size_t   SIG_LEN = 64;
static const size_t   PUBKEY_LEN = 32;
static const size_t   CTX_LEN = 6;            // "MCZTS1", not transmitted
static const size_t   SIGNED_MSG_LEN = CTX_LEN + SIGNED_BODY_LEN;

enum Source : uint8_t { SRC_NONE = 0, SRC_GPS = 1, SRC_NTP = 2, SRC_RTC = 3, SRC_MANUAL = 4 };
enum Role : uint8_t { ROLE_OFF = 0, ROLE_ANCHOR = 1, ROLE_RELAY = 2, ROLE_LISTENER = 3 };

struct Wire {
  uint8_t  flags;          // bits 0-2: root source
  uint8_t  stratum;
  uint8_t  anchor_pfx[4];
  uint8_t  wave_id[8];
  uint32_t wave_seq;
  uint32_t epoch_s;
  uint16_t frac_ms;
  uint8_t  sender_pfx[8];
  uint8_t  sig[SIG_LEN];
};

// Parse and structurally validate (magic, version, reserved bits, frac_ms range).
bool decode(const uint8_t* buf, size_t len, Wire& out);
// Writes the full 99-byte body.
void encode(const Wire& w, uint8_t out[BODY_LEN]);
// Builds "MCZTS1" || body[0..34] into out[SIGNED_MSG_LEN].
void buildSignedMessage(const uint8_t body[BODY_LEN], uint8_t out[SIGNED_MSG_LEN]);

// ---- constants (starting values, tune on the air) -------------------------------------------------
static const uint32_t INTERVAL_MIN_DEFAULT = 60;        // ZTS_INTERVAL (minutes)
static const uint32_t HOLDOFF_MS      = 30UL * 60000UL; // ZTS_HOLDOFF
static const uint32_t AGE_MS          = 60UL * 60000UL; // ZTS_AGE
static const uint8_t  MAX_STRATUM     = 12;
static const uint32_t JITTER_MIN_MS   = 500;
static const uint32_t JITTER_MAX_MS   = 4000;
static const uint32_t TX_LEAD_MS      = 250;
static const uint32_t TX_TOL_MS       = 5;
static const uint8_t  TX_RETRIES      = 3;
static const int32_t  SLEW_MIN_MS     = 50;
static const int32_t  STEP_MIN_MS     = 2000;
static const int64_t  MAX_STEP_MS     = 3600LL * 1000;
static const uint32_t CONFIRM_WIN_MS  = 10UL * 60000UL;
static const int32_t  CONFIRM_TOL_MS  = 2000;           // two neighbours' offsets must agree within this
static const int32_t  SLEW_PPM        = 500;            // 0.5 ms of correction per second
static const uint32_t TX_RETRY_DELAY_MS = 40;
static const uint8_t  SEEN_WAVES      = 16;
static const uint8_t  MAX_TRUSTED     = 16;
static const uint8_t  MAX_ANCHORS     = 4;
static const uint32_t MIN_PLAUSIBLE_EPOCH = 1735689600;  // 2025-01-01, below this an RTC is "not set"
static const uint64_t MAX_PLAUSIBLE_EPOCH = 4102444800ULL;  // 2100-01-01
static const uint32_t MAX_AGE_LIMIT_MIN = 10080;        // longest allowed feed timeout (7 days)

// ---- platform interface ---------------------------------------------------------------------------
class Host {
public:
  virtual ~Host() { }
  virtual uint32_t millis() = 0;                       // monotonic, wraps at 2^32
  virtual uint32_t rtcGet() = 0;                       // epoch seconds
  virtual void     rtcSet(uint32_t epoch_s) = 0;
  virtual const uint8_t* selfPubKey() = 0;             // 32 bytes
  virtual void sign(uint8_t sig[SIG_LEN], const uint8_t* msg, size_t len) = 0;
  virtual bool verify(const uint8_t pub[PUBKEY_LEN], const uint8_t sig[SIG_LEN], const uint8_t* msg, size_t len) = 0;
  virtual void sha256Trunc8(const uint8_t* msg, size_t len, uint8_t out[8]) = 0;
  virtual uint32_t airtimeMs(size_t wire_len) = 0;     // estimated time on air of the raw packet
  virtual uint32_t random(uint32_t lo, uint32_t hi) = 0;   // [lo, hi]
  // Queue a RAW_CUSTOM / DIRECT / path_len=0 packet carrying `body`. The body's timestamp and signature
  // are overwritten at TX time by TimeSync::prepareTx().
  virtual bool queueTx(const uint8_t body[BODY_LEN]) = 0;
  // Source validity for the Anchor role. Return SRC_NONE if the source is currently unusable.
  virtual Source anchorSource(Source configured) = 0;
  // Persistence (opaque blob). load returns bytes read, 0 if none.
  virtual size_t loadState(uint8_t* buf, size_t cap) = 0;
  virtual void   saveState(const uint8_t* buf, size_t len) = 0;
};

enum TxDecision { TX_GO, TX_DEFER, TX_DROP };

class TimeSync {
public:
  explicit TimeSync(Host& host);

  void begin();
  void loop();   // call every main-loop pass

  // Received RAW_CUSTOM payload. rx_millis is the Host::millis() value at RxDone.
  // wire_len is the on-air length of the whole packet (used for airtime).
  void onRawReceived(const uint8_t* payload, size_t len, uint32_t rx_millis, size_t wire_len);

  // Stamp-and-hold. Call immediately before the radio is keyed, with the outbound packet's payload.
  // TX_GO: payload is freshly stamped/signed and the call has waited until the stamped instant.
  // TX_DEFER: re-queue and try again after defer_ms. TX_DROP: give up on this packet.
  // Payloads that are not ZTS packets return TX_GO untouched.
  TxDecision prepareTx(uint8_t* payload, size_t len, uint32_t& defer_ms);
  void onTxAborted();           // channel went busy after prepareTx returned TX_GO

  // ---- configuration (all persisted) ----
  void setRole(Role r);
  Role getRole() const { return _role; }
  void setSource(Source s);
  Source getSource() const { return _cfg_source; }
  void setIntervalMinutes(uint32_t m);
  uint32_t getIntervalMinutes() const { return _interval_min; }
  bool trustAdd(const uint8_t pub[PUBKEY_LEN]);
  bool trustDel(const uint8_t* pfx, size_t pfx_len);   // by key prefix (>= 2 bytes)
  uint8_t trustCount() const { return _n_trust; }
  const uint8_t* trustKey(uint8_t i) const { return _trust[i]; }

  // Anchor only: tell ZTS the exact time from a precise source so sub-second phase is right.
  void alignToSource(uint64_t epoch_ms);

  // External time feed (the `zts time` command, used by tools/zts_feed.py).
  // Sets the clock to `epoch_ms` with millisecond phase, forwards or backwards, and counts as a fresh feed.
  // Only allowed while the role is Anchor or Off. `applied_offset_ms` receives (new - previous).
  bool setTimeMs(uint64_t epoch_ms, int64_t& applied_offset_ms);

  // If > 0, an Anchor whose source is NTP or MANUAL stops transmitting unless setTimeMs() was called
  // within this many minutes, so a dead feeder cannot leave a drifting clock announced as authoritative.
  void setMaxAgeMinutes(uint32_t m);
  uint32_t getMaxAgeMinutes() const { return _max_age_min; }
  bool feedFresh() const;
  uint32_t feedAgeSeconds() const;     // UINT32_MAX if never fed since boot

  // ---- state ----
  uint64_t nowEpochMs();
  bool isSynced() const { return _synced; }
  uint8_t currentStratum();
  void formatStatus(char* out, size_t cap);

  // test hooks
  uint32_t lastSeq(const uint8_t anchor_pfx[4]) const;
  bool regenPending() const { return _regen.valid; }
  bool holdPending() const { return _hold.valid; }
  int32_t lastOffsetMs() const { return _last_offset_ms; }
  uint8_t lastWaveId(uint8_t out[8]) const;

private:
  struct Regen {
    bool valid; uint32_t due; uint8_t flags, stratum, anchor_pfx[4], wave_id[8]; uint32_t wave_seq;
  };
  struct Hold {
    bool valid; uint32_t deadline; uint8_t wave_id[8], sender_pfx[8]; int64_t offset_ms;
    uint8_t flags, stratum, anchor_pfx[4]; uint32_t wave_seq;
  };
  struct Anchor { uint8_t pfx[4]; uint32_t seq; bool used; };

  Host& _h;
  Role _role; Source _cfg_source; uint32_t _interval_min; uint32_t _max_age_min;
  bool _fed; uint32_t _fed_ms;
  uint8_t _trust[MAX_TRUSTED][PUBKEY_LEN]; uint8_t _n_trust;
  Anchor _anchors[MAX_ANCHORS];
  uint8_t _anchor_rr;
  uint32_t _wave_seq;
  uint8_t _seen[SEEN_WAVES][8]; uint8_t _seen_n, _seen_idx;

  // clock model: true epoch ms = _base_epoch_ms + (millis - _base_ms) + slew applied
  uint64_t _base_epoch_ms; uint32_t _base_ms;
  int64_t _slew_remaining; uint32_t _slew_last_ms;
  uint32_t _last_rtc_set;
  bool _synced; uint8_t _cur_stratum; uint32_t _last_sync_ms; bool _has_sync_time;
  int32_t _last_offset_ms; uint8_t _last_wave[8]; bool _has_last_wave;
  uint32_t _next_originate_ms; bool _originate_armed;
  uint8_t _tx_attempts;
  Regen _regen; Hold _hold;

  void load(); void save();
  Source anchorSourceNow();
  int findTrusted(const uint8_t pfx[8]) const;
  bool seenWave(const uint8_t id[8]) const;
  void addSeen(const uint8_t id[8]);
  Anchor* findAnchor(const uint8_t pfx[4], bool create);
  void rebaseIfRtcMoved();
  void applySlew();
  void setClockMs(uint64_t epoch_ms);
  void adjust(int64_t offset_ms);
  void originate();
  void queueRegen();
  void queuePacket(uint8_t flags, uint8_t stratum, const uint8_t anchor_pfx[4], const uint8_t wave_id[8], uint32_t wave_seq);
  void accept(const Wire& w, int64_t offset_ms, uint32_t now, bool force_step);
};

}  // namespace zts
