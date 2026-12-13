#include "ZeroHopTimeSync.h"
#include <string.h>
#include <stdio.h>

namespace zts {

// ---- wire ------------------------------------------------------------------------------------------

static inline void put32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static inline uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

bool decode(const uint8_t* b, size_t len, Wire& w) {
  if (len != BODY_LEN) return false;
  if ((uint16_t)(b[0] | (b[1] << 8)) != MAGIC) return false;
  if (b[2] != VERSION) return false;
  if (b[3] & 0xF8) return false;                       // reserved bits must be 0
  w.flags = b[3];
  w.stratum = b[4];
  memcpy(w.anchor_pfx, &b[5], 4);
  memcpy(w.wave_id, &b[9], 8);
  w.wave_seq = get32(&b[17]);
  w.epoch_s = get32(&b[21]);
  w.frac_ms = (uint16_t)(b[25] | (b[26] << 8));
  if (w.frac_ms > 999) return false;
  memcpy(w.sender_pfx, &b[27], 8);
  memcpy(w.sig, &b[35], SIG_LEN);
  return true;
}

void encode(const Wire& w, uint8_t o[BODY_LEN]) {
  o[0] = MAGIC & 0xFF; o[1] = MAGIC >> 8; o[2] = VERSION; o[3] = w.flags & 0x07; o[4] = w.stratum;
  memcpy(&o[5], w.anchor_pfx, 4);
  memcpy(&o[9], w.wave_id, 8);
  put32(&o[17], w.wave_seq);
  put32(&o[21], w.epoch_s);
  o[25] = w.frac_ms & 0xFF; o[26] = w.frac_ms >> 8;
  memcpy(&o[27], w.sender_pfx, 8);
  memcpy(&o[35], w.sig, SIG_LEN);
}

void buildSignedMessage(const uint8_t body[BODY_LEN], uint8_t out[SIGNED_MSG_LEN]) {
  memcpy(out, "MCZTS1", CTX_LEN);
  memcpy(out + CTX_LEN, body, SIGNED_BODY_LEN);
}

// ---- persistence layout ----------------------------------------------------------------------------
// "ZTS2" role source interval(u16) wave_seq(u32) n_trust n_anchors trust[16][32] anchors[4]{pfx[4], seq u32} max_age(u16)
// "ZTS1" is the same without the trailing max_age and is still accepted on load.
static const size_t STATE_LEN_V1 = 14 + MAX_TRUSTED * PUBKEY_LEN + MAX_ANCHORS * 8;
static const size_t STATE_LEN = STATE_LEN_V1 + 2;

TimeSync::TimeSync(Host& host) : _h(host) {
  _role = ROLE_OFF; _cfg_source = SRC_MANUAL; _interval_min = INTERVAL_MIN_DEFAULT; _max_age_min = 0; _fed = false; _fed_ms = 0;
  memset(_trust, 0, sizeof(_trust)); _n_trust = 0;
  memset(_anchors, 0, sizeof(_anchors)); _anchor_rr = 0;
  _wave_seq = 0;
  memset(_seen, 0, sizeof(_seen)); _seen_n = _seen_idx = 0;
  _base_epoch_ms = 0; _base_ms = 0; _slew_remaining = 0; _slew_last_ms = 0; _last_rtc_set = 0;
  _synced = false; _cur_stratum = 0; _last_sync_ms = 0; _has_sync_time = false;
  _last_offset_ms = 0; memset(_last_wave, 0, 8); _has_last_wave = false;
  _next_originate_ms = 0; _originate_armed = false; _tx_attempts = 0;
  memset(&_regen, 0, sizeof(_regen)); memset(&_hold, 0, sizeof(_hold));
}

void TimeSync::begin() {
  load();
  _base_ms = _h.millis();
  _base_epoch_ms = (uint64_t)_h.rtcGet() * 1000ULL;
  _slew_last_ms = _base_ms;
}

void TimeSync::load() {
  uint8_t b[STATE_LEN];
  size_t n = _h.loadState(b, sizeof(b));
  bool v2 = (n == STATE_LEN && memcmp(b, "ZTS2", 4) == 0);
  bool v1 = (n == STATE_LEN_V1 && memcmp(b, "ZTS1", 4) == 0);
  if (!v1 && !v2) return;
  if (b[4] > ROLE_LISTENER || b[5] > SRC_MANUAL) return;
  _role = (Role)b[4]; _cfg_source = (Source)b[5];
  uint32_t iv = b[6] | (b[7] << 8);
  _interval_min = (iv >= 1 && iv <= 1440) ? iv : INTERVAL_MIN_DEFAULT;
  _wave_seq = get32(&b[8]);
  _n_trust = b[12] > MAX_TRUSTED ? MAX_TRUSTED : b[12];
  uint8_t na = b[13] > MAX_ANCHORS ? MAX_ANCHORS : b[13];
  memcpy(_trust, &b[14], sizeof(_trust));
  const uint8_t* ap = &b[14 + MAX_TRUSTED * PUBKEY_LEN];
  for (uint8_t i = 0; i < MAX_ANCHORS; i++) {
    memcpy(_anchors[i].pfx, ap + i * 8, 4);
    _anchors[i].seq = get32(ap + i * 8 + 4);
    _anchors[i].used = i < na;
  }
  if (v2) {
    uint32_t ma = b[STATE_LEN_V1] | (b[STATE_LEN_V1 + 1] << 8);
    _max_age_min = ma <= MAX_AGE_LIMIT_MIN ? ma : 0;
  }
}

void TimeSync::save() {
  uint8_t b[STATE_LEN];
  memset(b, 0, sizeof(b));
  memcpy(b, "ZTS2", 4);
  b[4] = _role; b[5] = _cfg_source; b[6] = _interval_min & 0xFF; b[7] = _interval_min >> 8;
  put32(&b[8], _wave_seq);
  b[12] = _n_trust;
  // anchors are compacted so the stored count is a prefix
  uint8_t na = 0; Anchor packed[MAX_ANCHORS];
  for (uint8_t i = 0; i < MAX_ANCHORS; i++) if (_anchors[i].used) packed[na++] = _anchors[i];
  b[13] = na;
  memcpy(&b[14], _trust, sizeof(_trust));
  uint8_t* ap = &b[14 + MAX_TRUSTED * PUBKEY_LEN];
  for (uint8_t i = 0; i < na; i++) { memcpy(ap + i * 8, packed[i].pfx, 4); put32(ap + i * 8 + 4, packed[i].seq); }
  b[STATE_LEN_V1] = _max_age_min & 0xFF; b[STATE_LEN_V1 + 1] = _max_age_min >> 8;
  _h.saveState(b, sizeof(b));
}

// ---- configuration ---------------------------------------------------------------------------------

void TimeSync::setRole(Role r) {
  _role = r; _originate_armed = false; memset(&_regen, 0, sizeof(_regen)); save();
}
void TimeSync::setSource(Source s) { _cfg_source = s; save(); }
void TimeSync::setIntervalMinutes(uint32_t m) {
  if (m < 1) m = 1;
  if (m > 1440) m = 1440;
  _interval_min = m; _originate_armed = false; save();
}

void TimeSync::setMaxAgeMinutes(uint32_t m) {
  _max_age_min = m > MAX_AGE_LIMIT_MIN ? MAX_AGE_LIMIT_MIN : m;
  save();
}

uint32_t TimeSync::feedAgeSeconds() const { return _fed ? (uint32_t)(_h.millis() - _fed_ms) / 1000 : 0xFFFFFFFFUL; }

bool TimeSync::feedFresh() const {
  if (!_fed) return false;
  return _max_age_min == 0 || (uint32_t)(_h.millis() - _fed_ms) < _max_age_min * 60000UL;
}

bool TimeSync::setTimeMs(uint64_t epoch_ms, int64_t& applied) {
  applied = 0;
  if (_role != ROLE_ANCHOR && _role != ROLE_OFF) return false;       // relays and listeners take time from ZTS only
  if (epoch_ms < (uint64_t)MIN_PLAUSIBLE_EPOCH * 1000ULL || epoch_ms >= MAX_PLAUSIBLE_EPOCH * 1000ULL) return false;
  applied = (int64_t)epoch_ms - (int64_t)nowEpochMs();
  setClockMs(epoch_ms);
  _fed = true; _fed_ms = _h.millis();
  return true;
}

// Source as seen by the anchor logic: the platform's view, plus the feed-timeout rule for fed sources.
Source TimeSync::anchorSourceNow() {
  Source s = _h.anchorSource(_cfg_source);
  if (s == SRC_NONE) return SRC_NONE;
  if (_max_age_min > 0 && (_cfg_source == SRC_NTP || _cfg_source == SRC_MANUAL) && !feedFresh()) return SRC_NONE;
  return s;
}

bool TimeSync::trustAdd(const uint8_t pub[PUBKEY_LEN]) {
  for (uint8_t i = 0; i < _n_trust; i++) if (memcmp(_trust[i], pub, PUBKEY_LEN) == 0) return true;
  if (_n_trust >= MAX_TRUSTED) return false;
  // two trusted keys sharing an 8-byte prefix would be ambiguous on receive
  for (uint8_t i = 0; i < _n_trust; i++) if (memcmp(_trust[i], pub, 8) == 0) return false;
  memcpy(_trust[_n_trust++], pub, PUBKEY_LEN);
  save();
  return true;
}

bool TimeSync::trustDel(const uint8_t* pfx, size_t n) {
  if (n < 2) return false;
  if (n > PUBKEY_LEN) n = PUBKEY_LEN;
  int hit = -1;
  for (uint8_t i = 0; i < _n_trust; i++) {
    if (memcmp(_trust[i], pfx, n) == 0) { if (hit >= 0) return false; hit = i; }   // ambiguous
  }
  if (hit < 0) return false;
  for (uint8_t i = hit; i + 1 < _n_trust; i++) memcpy(_trust[i], _trust[i + 1], PUBKEY_LEN);
  memset(_trust[--_n_trust], 0, PUBKEY_LEN);
  save();
  return true;
}

int TimeSync::findTrusted(const uint8_t pfx[8]) const {
  for (uint8_t i = 0; i < _n_trust; i++) if (memcmp(_trust[i], pfx, 8) == 0) return i;
  return -1;
}

// ---- replay state ----------------------------------------------------------------------------------

bool TimeSync::seenWave(const uint8_t id[8]) const {
  for (uint8_t i = 0; i < _seen_n; i++) if (memcmp(_seen[i], id, 8) == 0) return true;
  return false;
}
void TimeSync::addSeen(const uint8_t id[8]) {
  memcpy(_seen[_seen_idx], id, 8);
  _seen_idx = (_seen_idx + 1) % SEEN_WAVES;
  if (_seen_n < SEEN_WAVES) _seen_n++;
}
TimeSync::Anchor* TimeSync::findAnchor(const uint8_t pfx[4], bool create) {
  for (uint8_t i = 0; i < MAX_ANCHORS; i++) if (_anchors[i].used && memcmp(_anchors[i].pfx, pfx, 4) == 0) return &_anchors[i];
  if (!create) return NULL;
  for (uint8_t i = 0; i < MAX_ANCHORS; i++) if (!_anchors[i].used) { _anchors[i].used = true; memcpy(_anchors[i].pfx, pfx, 4); _anchors[i].seq = 0; return &_anchors[i]; }
  Anchor* a = &_anchors[_anchor_rr]; _anchor_rr = (_anchor_rr + 1) % MAX_ANCHORS;
  memcpy(a->pfx, pfx, 4); a->seq = 0; a->used = true;
  return a;
}
uint32_t TimeSync::lastSeq(const uint8_t anchor_pfx[4]) const {
  for (uint8_t i = 0; i < MAX_ANCHORS; i++) if (_anchors[i].used && memcmp(_anchors[i].pfx, anchor_pfx, 4) == 0) return _anchors[i].seq;
  return 0;
}
uint8_t TimeSync::lastWaveId(uint8_t out[8]) const { if (_has_last_wave) memcpy(out, _last_wave, 8); return _has_last_wave; }

// ---- clock -----------------------------------------------------------------------------------------

void TimeSync::rebaseIfRtcMoved() {
  uint32_t r = _h.rtcGet();
  uint64_t expect = (_base_epoch_ms + (uint32_t)(_h.millis() - _base_ms)) / 1000ULL;
  int64_t d = (int64_t)r - (int64_t)expect;
  if (d > 1 || d < -1) {                // someone else (CLI, GPS, phone) set the RTC: follow it
    _base_epoch_ms = (uint64_t)r * 1000ULL; _base_ms = _h.millis();
    _slew_remaining = 0; _slew_last_ms = _base_ms;
  }
}

void TimeSync::applySlew() {
  if (_slew_remaining == 0) { _slew_last_ms = _h.millis(); return; }
  uint32_t now = _h.millis();
  uint32_t dt = now - _slew_last_ms;
  if (dt < 2000) return;                // 500 ppm == 1 ms per 2 s
  uint32_t units = dt / 2000;
  int64_t mag = _slew_remaining < 0 ? -_slew_remaining : _slew_remaining;
  int64_t step = (int64_t)units < mag ? (int64_t)units : mag;
  int64_t signed_step = _slew_remaining < 0 ? -step : step;
  _base_epoch_ms += signed_step;
  _slew_remaining -= signed_step;
  _slew_last_ms += units * 2000;
}

uint64_t TimeSync::nowEpochMs() {
  rebaseIfRtcMoved();
  applySlew();
  return _base_epoch_ms + (uint32_t)(_h.millis() - _base_ms);
}

void TimeSync::setClockMs(uint64_t epoch_ms) {
  _base_epoch_ms = epoch_ms; _base_ms = _h.millis();
  _slew_remaining = 0; _slew_last_ms = _base_ms;
  _last_rtc_set = (uint32_t)(epoch_ms / 1000ULL);
  _h.rtcSet(_last_rtc_set);
}

void TimeSync::alignToSource(uint64_t epoch_ms) { setClockMs(epoch_ms); }

void TimeSync::adjust(int64_t off) {
  int64_t a = off < 0 ? -off : off;
  if (!_synced) { setClockMs(nowEpochMs() + off); return; }          // first sync since boot: step
  if (a <= SLEW_MIN_MS) return;                                       // within tolerance
  if (a <= STEP_MIN_MS) { _slew_remaining = off; _slew_last_ms = _h.millis(); return; }
  setClockMs(nowEpochMs() + off);                                     // step (<= MAX_STEP guaranteed by caller)
}

// ---- receive ---------------------------------------------------------------------------------------

uint8_t TimeSync::currentStratum() {
  if (!_synced) return 255;
  uint32_t aged = (uint32_t)(_h.millis() - _last_sync_ms) / AGE_MS;
  uint32_t s = _cur_stratum + aged;
  return s > 255 ? 255 : (uint8_t)s;
}

void TimeSync::onRawReceived(const uint8_t* payload, size_t len, uint32_t rx_millis, size_t wire_len) {
  if (_role == ROLE_OFF) return;
  if (_role == ROLE_ANCHOR && anchorSourceNow() != SRC_NONE) return;   // anchor listens only if its source is lost

  Wire w;
  if (!decode(payload, len, w)) return;
  if (memcmp(w.sender_pfx, _h.selfPubKey(), 8) == 0) return;
  if (memcmp(w.anchor_pfx, _h.selfPubKey(), 4) == 0) return;                      // our own wave coming back

  int nb = findTrusted(w.sender_pfx);
  if (nb < 0) return;
  uint8_t msg[SIGNED_MSG_LEN];
  buildSignedMessage(payload, msg);
  if (!_h.verify(_trust[nb], w.sig, msg, sizeof(msg))) return;

  if (w.stratum == 0 || w.stratum >= MAX_STRATUM) return;
  Anchor* an = findAnchor(w.anchor_pfx, false);
  if (an && w.wave_seq <= an->seq) return;                                         // stale or replay
  if (seenWave(w.wave_id)) return;

  uint32_t now = _h.millis();
  if (_synced && w.stratum >= currentStratum() && (uint32_t)(now - _last_sync_ms) < HOLDOFF_MS) return;   // worse source, too soon

  // time at RxDone + time since RxDone
  int64_t t_true = (int64_t)w.epoch_s * 1000 + w.frac_ms + (int64_t)_h.airtimeMs(wire_len) + (int64_t)(uint32_t)(now - rx_millis);
  int64_t offset = t_true - (int64_t)nowEpochMs();
  int64_t a = offset < 0 ? -offset : offset;

  bool force_step = false;
  if (_synced && a > MAX_STEP_MS) {
    // Hold. Step only if a second trusted neighbour delivers the same wave with a matching offset.
    bool live = _hold.valid && (int32_t)(_hold.deadline - now) > 0;
    if (live && memcmp(_hold.wave_id, w.wave_id, 8) == 0) {
      if (memcmp(_hold.sender_pfx, w.sender_pfx, 8) == 0) return;                  // same neighbour again: no confirmation
      int64_t dd = offset - _hold.offset_ms; if (dd < 0) dd = -dd;
      if (dd > CONFIRM_TOL_MS) return;
      force_step = true;
    } else {
      _hold.valid = true; _hold.deadline = now + CONFIRM_WIN_MS; _hold.offset_ms = offset;
      memcpy(_hold.wave_id, w.wave_id, 8); memcpy(_hold.sender_pfx, w.sender_pfx, 8);
      return;
    }
  }
  _hold.valid = false;
  accept(w, offset, now, force_step);
}

void TimeSync::accept(const Wire& w, int64_t offset, uint32_t now, bool force_step) {
  addSeen(w.wave_id);
  findAnchor(w.anchor_pfx, true)->seq = w.wave_seq;
  memcpy(_last_wave, w.wave_id, 8); _has_last_wave = true;

  if (force_step) setClockMs(nowEpochMs() + offset); else adjust(offset);
  _last_offset_ms = offset > INT32_MAX ? INT32_MAX : (offset < INT32_MIN ? INT32_MIN : (int32_t)offset);
  _synced = true; _cur_stratum = w.stratum; _last_sync_ms = now; _has_sync_time = true;
  save();

  // A relay regenerates even if its clock needed no correction, otherwise the wave dies here.
  if (_role == ROLE_RELAY && (uint8_t)(w.stratum + 1) < MAX_STRATUM) {
    _regen.valid = true;
    _regen.due = now + _h.random(JITTER_MIN_MS, JITTER_MAX_MS);
    _regen.flags = w.flags; _regen.stratum = w.stratum + 1; _regen.wave_seq = w.wave_seq;
    memcpy(_regen.anchor_pfx, w.anchor_pfx, 4); memcpy(_regen.wave_id, w.wave_id, 8);
  }
}

// ---- transmit --------------------------------------------------------------------------------------

void TimeSync::queuePacket(uint8_t flags, uint8_t stratum, const uint8_t anchor_pfx[4], const uint8_t wave_id[8], uint32_t wave_seq) {
  Wire w; memset(&w, 0, sizeof(w));
  w.flags = flags; w.stratum = stratum; w.wave_seq = wave_seq;
  memcpy(w.anchor_pfx, anchor_pfx, 4); memcpy(w.wave_id, wave_id, 8);
  memcpy(w.sender_pfx, _h.selfPubKey(), 8);
  uint8_t body[BODY_LEN];
  encode(w, body);
  _tx_attempts = 0;
  _h.queueTx(body);
}

void TimeSync::originate() {
  Source src = anchorSourceNow();
  if (src == SRC_NONE) return;
  uint64_t now_ms = nowEpochMs();
  uint32_t epoch_s = (uint32_t)(now_ms / 1000ULL);

  // wave_seq is strictly monotonic and persisted before the wave goes out. It is also floored at
  // "minutes since 2025-01-01" so that losing the flash state can never make an anchor reuse old values.
  uint32_t floor_seq = epoch_s > MIN_PLAUSIBLE_EPOCH ? (epoch_s - MIN_PLAUSIBLE_EPOCH) / 60 : 0;
  _wave_seq = (_wave_seq + 1 > floor_seq) ? _wave_seq + 1 : floor_seq;
  save();

  uint8_t buf[11 + PUBKEY_LEN + 8];
  memcpy(buf, "MCZTS1-wave", 11);
  memcpy(buf + 11, _h.selfPubKey(), PUBKEY_LEN);
  put32(buf + 11 + PUBKEY_LEN, _wave_seq);
  put32(buf + 11 + PUBKEY_LEN + 4, epoch_s);
  uint8_t id[8];
  _h.sha256Trunc8(buf, sizeof(buf), id);

  _synced = true; _cur_stratum = 0; _last_sync_ms = _h.millis(); _has_sync_time = true;
  memcpy(_last_wave, id, 8); _has_last_wave = true;
  queuePacket((uint8_t)src, 1, _h.selfPubKey(), id, _wave_seq);
}

TxDecision TimeSync::prepareTx(uint8_t* p, size_t len, uint32_t& defer_ms) {
  defer_ms = 0;
  Wire w;
  if (!decode(p, len, w)) return TX_GO;                 // not a ZTS packet
  if (_tx_attempts > TX_RETRIES) { _tx_attempts = 0; return TX_DROP; }

  uint64_t T = nowEpochMs() + TX_LEAD_MS;               // instant at which the radio will be keyed
  w.epoch_s = (uint32_t)(T / 1000ULL);
  w.frac_ms = (uint16_t)(T % 1000ULL);
  memcpy(w.sender_pfx, _h.selfPubKey(), 8);
  encode(w, p);

  uint8_t msg[SIGNED_MSG_LEN];
  buildSignedMessage(p, msg);
  _h.sign(w.sig, msg, sizeof(msg));
  memcpy(&p[35], w.sig, SIG_LEN);

  // Hold until T. Remaining time is measured after signing, so signing cost is absorbed by the lead.
  int64_t rem = (int64_t)T - (int64_t)nowEpochMs();
  if (rem < -(int64_t)TX_TOL_MS) {                      // signing overran the lead: stamp is already in the past
    _tx_attempts++; defer_ms = TX_RETRY_DELAY_MS; return TX_DEFER;
  }
  if (rem > 0) {                                        // spin on the monotonic clock, not the RTC
    uint32_t s = _h.millis();
    while ((int32_t)(_h.millis() - s) < (int32_t)rem) { }
  }
  return TX_GO;
}

void TimeSync::onTxAborted() { if (_tx_attempts <= TX_RETRIES) _tx_attempts++; }

// ---- main loop -------------------------------------------------------------------------------------

void TimeSync::loop() {
  if (_role == ROLE_OFF) return;
  uint32_t now = _h.millis();
  nowEpochMs();   // keeps RTC-follow and slew ticking

  if (_hold.valid && (int32_t)(_hold.deadline - now) <= 0) _hold.valid = false;

  if (_regen.valid && (int32_t)(now - _regen.due) >= 0) {
    _regen.valid = false;
    if (_role == ROLE_RELAY) queuePacket(_regen.flags, _regen.stratum, _regen.anchor_pfx, _regen.wave_id, _regen.wave_seq);
  }

  if (_role == ROLE_ANCHOR) {
    if (anchorSourceNow() == SRC_NONE) { _originate_armed = false; return; }
    if (!_originate_armed) { _originate_armed = true; _next_originate_ms = now + 5000; return; }  // let the clock settle
    if ((int32_t)(now - _next_originate_ms) >= 0) {
      originate();
      _next_originate_ms = now + _interval_min * 60000UL;
    }
  }
}

// ---- status ----------------------------------------------------------------------------------------

void TimeSync::formatStatus(char* out, size_t cap) {
  static const char* roles[] = { "off", "anchor", "relay", "listener" };
  char wave[17] = "-";
  if (_has_last_wave) for (int i = 0; i < 8; i++) snprintf(&wave[i * 2], 3, "%02x", _last_wave[i]);
  char feed[40] = "";
  if (_role == ROLE_ANCHOR && (_cfg_source == SRC_NTP || _cfg_source == SRC_MANUAL)) {
    if (_fed) snprintf(feed, sizeof(feed), " fed=%lus/%um", (unsigned long)feedAgeSeconds(), (unsigned)_max_age_min);
    else snprintf(feed, sizeof(feed), " not-fed/%um", (unsigned)_max_age_min);
  }
  if (_synced) {
    uint32_t ago = (uint32_t)(_h.millis() - _last_sync_ms) / 1000;
    snprintf(out, cap, "role=%s stratum=%u last_sync=%lus ago offset=%ldms wave=%s trusted=%u%s%s",
             roles[_role], (unsigned)currentStratum(), (unsigned long)ago, (long)_last_offset_ms, wave,
             (unsigned)_n_trust, feed, _hold.valid ? " HOLD(pending confirm)" : "");
  } else {
    snprintf(out, cap, "role=%s not synced wave=%s trusted=%u%s%s", roles[_role], wave, (unsigned)_n_trust, feed,
             _hold.valid ? " HOLD(pending confirm)" : "");
  }
}

}  // namespace zts
