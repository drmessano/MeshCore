#include <gtest/gtest.h>
#include <string.h>
#include <vector>
#include "helpers/ZeroHopTimeSync.h"

using namespace zts;

// ---------------------------------------------------------------------------------------------------
// Simulation harness: one global "true" clock, per-node millis skew and per-node RTC error.
// Crypto is faked (keyed hash) so that signatures bind pubkey+message; real Ed25519 is exercised on
// hardware via the firmware adapter.
// ---------------------------------------------------------------------------------------------------

static const uint64_t T0_MS = 1800000000000ULL;   // true epoch at sim_ms == 0
static uint32_t sim_ms = 0;                       // global true time since T0
static bool auto_tick = false;                    // every millis() call advances time 1ms (for spin loops)
static uint32_t rng_state = 1;

static void fnv_expand(const uint8_t* a, size_t an, const uint8_t* b, size_t bn, uint8_t* out, size_t outn) {
  uint64_t h = 1469598103934665603ULL;
  for (size_t i = 0; i < an; i++) { h ^= a[i]; h *= 1099511628211ULL; }
  for (size_t i = 0; i < bn; i++) { h ^= b[i]; h *= 1099511628211ULL; }
  for (size_t i = 0; i < outn; i++) { h ^= (i + 0x9E37); h *= 1099511628211ULL; out[i] = (uint8_t)(h >> 24); }
}

struct FakeHost : public Host {
  uint8_t pub[32];
  uint32_t skew;                 // added to sim_ms to get this node's millis()
  int64_t rtc_off_ms;            // rtc = (rtc_off_ms + sim_ms) / 1000
  Source src;                    // what anchorSource() reports
  std::vector<std::vector<uint8_t>> txq;
  uint8_t store[4096]; size_t store_len;
  uint32_t sign_cost_ms;         // simulated signing time
  int32_t air_ms;

  FakeHost(uint8_t id, int64_t clock_err_ms = 0) {
    memset(pub, 0, 32); pub[0] = id; for (int i = 1; i < 32; i++) pub[i] = id * 7 + i;
    skew = 1000 * id + 12345; rtc_off_ms = (int64_t)T0_MS + clock_err_ms; src = SRC_NONE;
    store_len = 0; sign_cost_ms = 0; air_ms = 100;
  }
  uint32_t millis() override { if (auto_tick) sim_ms++; return sim_ms + skew; }
  uint32_t rtcGet() override { return (uint32_t)((rtc_off_ms + (int64_t)sim_ms) / 1000); }
  void rtcSet(uint32_t s) override { rtc_off_ms = (int64_t)s * 1000 - (int64_t)sim_ms; }
  const uint8_t* selfPubKey() override { return pub; }
  void sign(uint8_t sig[64], const uint8_t* m, size_t n) override { fnv_expand(pub, 32, m, n, sig, 64); sim_ms += sign_cost_ms; }
  bool verify(const uint8_t p[32], const uint8_t sig[64], const uint8_t* m, size_t n) override {
    uint8_t e[64]; fnv_expand(p, 32, m, n, e, 64); return memcmp(e, sig, 64) == 0;
  }
  void sha256Trunc8(const uint8_t* m, size_t n, uint8_t out[8]) override { fnv_expand(m, n, NULL, 0, out, 8); }
  uint32_t airtimeMs(size_t) override { return air_ms; }
  uint32_t random(uint32_t lo, uint32_t hi) override { rng_state = rng_state * 1664525u + 1013904223u; return lo + (rng_state >> 8) % (hi - lo + 1); }
  bool queueTx(const uint8_t b[BODY_LEN]) override { txq.emplace_back(b, b + BODY_LEN); return true; }
  Source anchorSource(Source) override { return src; }
  size_t loadState(uint8_t* b, size_t cap) override { size_t n = store_len < cap ? store_len : cap; memcpy(b, store, n); return n; }
  void saveState(const uint8_t* b, size_t n) override { memcpy(store, b, n); store_len = n; }
};

struct Node {
  FakeHost host; TimeSync ts;
  Node(uint8_t id, Role r, int64_t err_ms = 0) : host(id, err_ms), ts(host) { ts.begin(); ts.setRole(r); }
  int64_t errMs() { return (int64_t)ts.nowEpochMs() - (int64_t)(T0_MS + sim_ms); }
  void trust(Node& other) { ASSERT_TRUE(ts.trustAdd(other.host.pub)); }
};

static void reset_sim() { sim_ms = 100000; auto_tick = false; rng_state = 1; }

static void run(Node& n, uint32_t ms) { for (uint32_t i = 0; i < ms; i += 50) { sim_ms += 50; n.ts.loop(); } }

// Take one queued packet from `from`, run stamp-and-hold, then deliver to receivers. Returns the body.
static std::vector<uint8_t> transmit(Node& from, std::vector<Node*> to, uint32_t extra_rx_delay = 0) {
  std::vector<uint8_t> body;
  if (from.host.txq.empty()) return body;
  body = from.host.txq.front(); from.host.txq.erase(from.host.txq.begin());
  uint32_t defer = 0;
  auto_tick = true;
  TxDecision d = from.ts.prepareTx(body.data(), body.size(), defer);
  auto_tick = false;
  if (d != TX_GO) return std::vector<uint8_t>();
  sim_ms += from.host.air_ms;                              // airtime; RxDone at this instant
  for (Node* r : to) {
    uint32_t rx = sim_ms + r->host.skew;
    r->ts.onRawReceived(body.data(), body.size(), rx, 101);
  }
  sim_ms += extra_rx_delay;
  return body;
}

// A hand-built, correctly signed packet from `sender` (bypasses stamp-and-hold) at an arbitrary stamp.
static std::vector<uint8_t> make_packet(Node& sender, uint8_t stratum, const uint8_t anchor_pfx[4], uint8_t wave_tag,
                                        uint32_t seq, int64_t stamp_epoch_ms, uint8_t flags = SRC_GPS) {
  Wire w; memset(&w, 0, sizeof(w));
  w.flags = flags; w.stratum = stratum; w.wave_seq = seq;
  memcpy(w.anchor_pfx, anchor_pfx, 4); memset(w.wave_id, wave_tag, 8);
  w.epoch_s = (uint32_t)(stamp_epoch_ms / 1000); w.frac_ms = stamp_epoch_ms % 1000;
  memcpy(w.sender_pfx, sender.host.pub, 8);
  std::vector<uint8_t> b(BODY_LEN);
  encode(w, b.data());
  uint8_t msg[SIGNED_MSG_LEN]; buildSignedMessage(b.data(), msg);
  uint8_t sig[64]; sender.host.sign(sig, msg, sizeof(msg));
  memcpy(&b[35], sig, 64);
  return b;
}
// stamp = "now" as the sender sees it, arrival after 100 ms airtime
static int64_t true_now_stamp() { return (int64_t)(T0_MS + sim_ms); }
static void deliver(Node& rx, const std::vector<uint8_t>& b, uint32_t rx_age = 0) {
  rx.ts.onRawReceived(b.data(), b.size(), sim_ms + rx.host.skew - rx_age, 101);
}

// ---------------------------------------------------------------------------------------------------
// wire format
// ---------------------------------------------------------------------------------------------------

TEST(ZtsWire, RoundTripAndLayout) {
  Wire w; memset(&w, 0, sizeof(w));
  w.flags = 1; w.stratum = 3; memcpy(w.anchor_pfx, "\x01\x02\x03\x04", 4); memcpy(w.wave_id, "ABCDEFGH", 8);
  w.wave_seq = 0x11223344; w.epoch_s = 0x55667788; w.frac_ms = 999; memcpy(w.sender_pfx, "12345678", 8); memset(w.sig, 0xEE, 64);
  uint8_t b[BODY_LEN]; encode(w, b);
  EXPECT_EQ(b[0], 0x5A); EXPECT_EQ(b[1], 0x54); EXPECT_EQ(b[2], 1); EXPECT_EQ(b[3], 1); EXPECT_EQ(b[4], 3);
  EXPECT_EQ(b[17], 0x44); EXPECT_EQ(b[20], 0x11);       // little endian wave_seq at offset 17
  EXPECT_EQ(b[21], 0x88); EXPECT_EQ(b[24], 0x55);       // epoch_s at 21
  EXPECT_EQ(b[25], 999 & 0xFF); EXPECT_EQ(b[26], 999 >> 8);
  EXPECT_EQ(memcmp(&b[27], "12345678", 8), 0);
  EXPECT_EQ(b[35], 0xEE); EXPECT_EQ(b[98], 0xEE);
  Wire r; ASSERT_TRUE(decode(b, BODY_LEN, r));
  EXPECT_EQ(r.wave_seq, 0x11223344u); EXPECT_EQ(r.epoch_s, 0x55667788u); EXPECT_EQ(r.frac_ms, 999);
  EXPECT_EQ(memcmp(r.wave_id, "ABCDEFGH", 8), 0); EXPECT_EQ(r.stratum, 3);
}

TEST(ZtsWire, RejectsMalformed) {
  Wire w; memset(&w, 0, sizeof(w)); uint8_t b[BODY_LEN]; encode(w, b); Wire r;
  EXPECT_TRUE(decode(b, BODY_LEN, r));
  EXPECT_FALSE(decode(b, BODY_LEN - 1, r));
  uint8_t c[BODY_LEN]; memcpy(c, b, BODY_LEN); c[0] = 0;       EXPECT_FALSE(decode(c, BODY_LEN, r));  // magic
  memcpy(c, b, BODY_LEN); c[2] = 2;                           EXPECT_FALSE(decode(c, BODY_LEN, r));  // version
  memcpy(c, b, BODY_LEN); c[3] = 0x08;                        EXPECT_FALSE(decode(c, BODY_LEN, r));  // reserved bit
  memcpy(c, b, BODY_LEN); c[25] = 0xE8; c[26] = 0x03;         EXPECT_FALSE(decode(c, BODY_LEN, r));  // frac 1000
}

TEST(ZtsWire, SignedMessageHasContextPrefix) {
  uint8_t b[BODY_LEN]; for (size_t i = 0; i < BODY_LEN; i++) b[i] = i;
  uint8_t m[SIGNED_MSG_LEN]; buildSignedMessage(b, m);
  EXPECT_EQ(memcmp(m, "MCZTS1", 6), 0);
  EXPECT_EQ(memcmp(m + 6, b, 35), 0);
  EXPECT_EQ(sizeof(m), 41u);
}

// ---------------------------------------------------------------------------------------------------
// receive path
// ---------------------------------------------------------------------------------------------------

struct Pair {
  Node a, r;
  Pair(Role role = ROLE_LISTENER, int64_t err = 0) : a(1, ROLE_ANCHOR), r(2, role, err) { reset_sim(); a.host.src = SRC_GPS; r.trust(a); }
};

TEST(ZtsRx, FirstSyncStepsClockAccountingForAirtimeAndElapsed) {
  reset_sim();
  Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER, 45 * 1000);  // receiver is 45 s fast
  r.trust(a);
  // sender stamped T; 100 ms airtime; we only get to it 30 ms after RxDone
  int64_t stamp = true_now_stamp();
  sim_ms += 100;
  auto p = make_packet(a, 1, a.host.pub, 0xAA, 5, stamp);
  sim_ms += 30;
  deliver(r, p, 30);
  EXPECT_TRUE(r.ts.isSynced());
  EXPECT_LE(llabs(r.errMs()), 1);
  EXPECT_EQ(r.ts.currentStratum(), 1);
}

TEST(ZtsRx, DropsUntrustedSender) {
  reset_sim();
  Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER), stranger(9, ROLE_RELAY);
  r.trust(a);
  auto p = make_packet(stranger, 1, stranger.host.pub, 0xAA, 1, true_now_stamp());
  deliver(r, p);
  EXPECT_FALSE(r.ts.isSynced());
}

TEST(ZtsRx, DropsBadSignatureAndTamperedBody) {
  reset_sim();
  Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER, 10000);
  r.trust(a);
  auto p = make_packet(a, 1, a.host.pub, 0xAA, 1, true_now_stamp());
  auto bad = p; bad[40] ^= 1;                        deliver(r, bad); EXPECT_FALSE(r.ts.isSynced());   // sig
  bad = p; bad[22] ^= 1;                             deliver(r, bad); EXPECT_FALSE(r.ts.isSynced());   // epoch_s tampered
  bad = p; bad[4] = 1; bad[17] ^= 0x40;              deliver(r, bad); EXPECT_FALSE(r.ts.isSynced());   // wave_seq tampered
  deliver(r, p);                                      EXPECT_TRUE(r.ts.isSynced());                     // original is fine
}

TEST(ZtsRx, SignatureFromWrongKeyRejected) {
  reset_sim();
  Node a(1, ROLE_RELAY), evil(9, ROLE_RELAY), r(2, ROLE_LISTENER, 10000);
  r.trust(a);
  // evil signs but claims to be 'a'
  auto p = make_packet(evil, 1, a.host.pub, 0xAA, 1, true_now_stamp());
  memcpy(&p[27], a.host.pub, 8);
  deliver(r, p);
  EXPECT_FALSE(r.ts.isSynced());
}

TEST(ZtsRx, ReplayAndStaleBlocked) {
  reset_sim();
  Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER);
  r.trust(a);
  auto p5 = make_packet(a, 1, a.host.pub, 0xA5, 5, true_now_stamp());
  deliver(r, p5); ASSERT_TRUE(r.ts.isSynced());
  EXPECT_EQ(r.ts.lastSeq(a.host.pub), 5u);
  // older seq, fresh wave id: stale
  sim_ms += 40 * 60000;                                       // past HOLDOFF so that rule can't be the reason
  auto p4 = make_packet(a, 1, a.host.pub, 0xA4, 4, true_now_stamp());
  deliver(r, p4); EXPECT_EQ(r.ts.lastSeq(a.host.pub), 5u);
  // same seq again: also stale
  auto p5b = make_packet(a, 1, a.host.pub, 0xB5, 5, true_now_stamp());
  deliver(r, p5b); EXPECT_EQ(r.ts.lastSeq(a.host.pub), 5u);
  // newer is accepted
  auto p6 = make_packet(a, 1, a.host.pub, 0xA6, 6, true_now_stamp());
  deliver(r, p6); EXPECT_EQ(r.ts.lastSeq(a.host.pub), 6u);
}

TEST(ZtsRx, SameWaveViaSecondNeighbourIgnored) {
  reset_sim();
  Node a(1, ROLE_RELAY), b(3, ROLE_RELAY), r(2, ROLE_RELAY);
  r.trust(a); r.trust(b);
  uint8_t pfx[4] = {9, 9, 9, 9};
  auto pa = make_packet(a, 2, pfx, 0x77, 10, true_now_stamp());
  deliver(r, pa); ASSERT_TRUE(r.ts.isSynced());
  ASSERT_TRUE(r.ts.regenPending());
  run(r, 5000);
  EXPECT_EQ(r.host.txq.size(), 1u);                            // regenerated once
  auto pb = make_packet(b, 2, pfx, 0x77, 10, true_now_stamp());
  deliver(r, pb); run(r, 5000);
  EXPECT_EQ(r.host.txq.size(), 1u);                            // same wave_id: no second regeneration
}

TEST(ZtsRx, StratumLimit) {
  reset_sim();
  Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER);
  r.trust(a);
  auto p = make_packet(a, MAX_STRATUM, a.host.pub, 1, 1, true_now_stamp());      deliver(r, p); EXPECT_FALSE(r.ts.isSynced());
  p = make_packet(a, 0, a.host.pub, 2, 2, true_now_stamp());                      deliver(r, p); EXPECT_FALSE(r.ts.isSynced());
  p = make_packet(a, MAX_STRATUM - 1, a.host.pub, 3, 3, true_now_stamp());        deliver(r, p); EXPECT_TRUE(r.ts.isSynced());
}

TEST(ZtsRx, HoldoffBlocksWorseOrEqualSourceTooSoon) {
  reset_sim();
  Node a(1, ROLE_RELAY), b(3, ROLE_RELAY), r(2, ROLE_LISTENER);
  r.trust(a); r.trust(b);
  uint8_t p1[4] = {1, 1, 1, 1}, p2[4] = {2, 2, 2, 2};
  deliver(r, make_packet(a, 2, p1, 0x01, 1, true_now_stamp())); ASSERT_TRUE(r.ts.isSynced());
  sim_ms += 10 * 60000;
  deliver(r, make_packet(b, 2, p2, 0x02, 1, true_now_stamp()));   // equal stratum, inside holdoff: dropped
  EXPECT_EQ(r.ts.lastSeq(p2), 0u);
  deliver(r, make_packet(b, 1, p2, 0x03, 2, true_now_stamp()));   // better stratum: allowed
  EXPECT_EQ(r.ts.lastSeq(p2), 2u);
  sim_ms += 31 * 60000;
  deliver(r, make_packet(a, 5, p1, 0x04, 2, true_now_stamp()));   // worse, but holdoff expired: allowed
  EXPECT_EQ(r.ts.lastSeq(p1), 2u);
}

TEST(ZtsRx, StaleNodeAgesItsStratum) {
  reset_sim();
  Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER);
  r.trust(a);
  deliver(r, make_packet(a, 3, a.host.pub, 1, 1, true_now_stamp()));
  EXPECT_EQ(r.ts.currentStratum(), 3);
  sim_ms += AGE_MS + 1000; EXPECT_EQ(r.ts.currentStratum(), 4);
  sim_ms += AGE_MS;        EXPECT_EQ(r.ts.currentStratum(), 5);
}

TEST(ZtsRx, RoleOffIgnoresEverything) {
  reset_sim();
  Node a(1, ROLE_RELAY), r(2, ROLE_OFF);
  r.trust(a);
  deliver(r, make_packet(a, 1, a.host.pub, 1, 1, true_now_stamp()));
  EXPECT_FALSE(r.ts.isSynced());
}

TEST(ZtsRx, AnchorListensOnlyWhenSourceLost) {
  reset_sim();
  Node a(1, ROLE_RELAY), anc(2, ROLE_ANCHOR, 30000);
  anc.trust(a);
  anc.host.src = SRC_GPS;
  deliver(anc, make_packet(a, 1, a.host.pub, 1, 1, true_now_stamp()));
  EXPECT_FALSE(anc.ts.isSynced());
  anc.host.src = SRC_NONE;
  deliver(anc, make_packet(a, 1, a.host.pub, 2, 2, true_now_stamp()));
  EXPECT_TRUE(anc.ts.isSynced());
  EXPECT_FALSE(anc.ts.regenPending());                         // anchors never regenerate
}

TEST(ZtsRx, IgnoresOwnWaveEchoedBack) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR), relay(2, ROLE_RELAY, 20000);
  anc.host.src = SRC_NONE; anc.trust(relay);
  auto p = make_packet(relay, 2, anc.host.pub, 1, 1, true_now_stamp());   // wave whose anchor is us
  deliver(anc, p);
  EXPECT_FALSE(anc.ts.isSynced());
}

// ---------------------------------------------------------------------------------------------------
// clock adjustment
// ---------------------------------------------------------------------------------------------------

static void sync_once(Node& r, Node& a) {         // gets r into the "synced" state with zero offset
  uint8_t pfx[4] = {0xEE, 0xEE, 0xEE, 0xEE};
  static uint32_t seq = 1000; seq++;
  deliver(r, make_packet(a, 1, pfx, 0xEE, seq, true_now_stamp() - 100));   // minus airtime
  ASSERT_TRUE(r.ts.isSynced());
  sim_ms += 31 * 60000;
}
static void deliver_offset(Node& r, Node& a, int64_t off_ms, uint8_t tag, uint32_t seq, uint8_t stratum = 1) {
  uint8_t pfx[4] = {tag, 0, 0, 1};
  deliver(r, make_packet(a, stratum, pfx, tag, seq, true_now_stamp() + off_ms - 100));   // sender is `off` ahead of us
}

TEST(ZtsAdjust, SmallOffsetNoChange) {
  reset_sim(); Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER); r.trust(a); sync_once(r, a);
  r.host.rtc_off_ms -= 0;  // clock is exact
  int64_t before = r.errMs();
  sim_ms += 100;
  deliver_offset(r, a, 30, 1, 1);
  EXPECT_EQ(r.errMs(), before);
}

TEST(ZtsAdjust, MidOffsetSlewsGradually) {
  reset_sim(); Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER); r.trust(a); sync_once(r, a);
  int64_t e0 = r.errMs();
  ASSERT_NEAR(e0, 0, 2);
  deliver_offset(r, a, 1000, 2, 2);                    // the source is 1000 ms ahead of us
  EXPECT_NEAR(r.errMs(), e0, 2);                       // not stepped
  run(r, 10000);                                       // 10 s of slewing at 0.5 ms/s
  int64_t e1 = r.errMs();
  EXPECT_GT(e1, e0 + 3); EXPECT_LT(e1, e0 + 8);
  run(r, 3000000);                                     // plenty of time to finish
  EXPECT_NEAR(r.errMs(), e0 + 1000, 2);
}

TEST(ZtsAdjust, LargeOffsetSteps) {
  reset_sim(); Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER); r.trust(a); sync_once(r, a);
  deliver_offset(r, a, 5000, 3, 3);                    // the source is 5 s ahead of us
  EXPECT_NEAR(r.errMs(), 5000, 2);                     // stepped immediately
  EXPECT_NEAR(r.ts.lastOffsetMs(), 5000, 2);
}

TEST(ZtsAdjust, HugeOffsetHeldUntilSecondNeighbourConfirms) {
  reset_sim();
  Node a(1, ROLE_RELAY), b(3, ROLE_RELAY), r(2, ROLE_LISTENER);
  r.trust(a); r.trust(b); sync_once(r, a);
  uint8_t pfx[4] = {7, 7, 7, 7};
  int64_t jump = 4 * 3600 * 1000LL;                    // 4 h > ZTS_MAX_STEP
  auto pa = make_packet(a, 1, pfx, 0x77, 50, true_now_stamp() + jump - 100);
  deliver(r, pa);
  EXPECT_TRUE(r.ts.holdPending());
  EXPECT_LE(llabs(r.errMs()), 2);                       // clock untouched
  deliver(r, pa);                                        // same neighbour again: no confirmation
  EXPECT_LE(llabs(r.errMs()), 2);
  sim_ms += 1000;
  auto pb = make_packet(b, 1, pfx, 0x77, 50, true_now_stamp() + jump - 100);
  deliver(r, pb);                                        // second trusted neighbour, same wave, same offset
  EXPECT_FALSE(r.ts.holdPending());
  EXPECT_LE(llabs(r.errMs() - jump), 3);
}

TEST(ZtsAdjust, HugeOffsetMismatchedConfirmationRejected) {
  reset_sim();
  Node a(1, ROLE_RELAY), b(3, ROLE_RELAY), r(2, ROLE_LISTENER);
  r.trust(a); r.trust(b); sync_once(r, a);
  uint8_t pfx[4] = {7, 7, 7, 7};
  int64_t jump = 4 * 3600 * 1000LL;
  deliver(r, make_packet(a, 1, pfx, 0x77, 50, true_now_stamp() + jump - 100));
  deliver(r, make_packet(b, 1, pfx, 0x77, 50, true_now_stamp() + jump + 20000 - 100));   // disagrees by 20 s
  EXPECT_LE(llabs(r.errMs()), 2);
}

TEST(ZtsAdjust, HugeOffsetConfirmationExpires) {
  reset_sim();
  Node a(1, ROLE_RELAY), b(3, ROLE_RELAY), r(2, ROLE_LISTENER);
  r.trust(a); r.trust(b); sync_once(r, a);
  uint8_t pfx[4] = {7, 7, 7, 7};
  int64_t jump = 4 * 3600 * 1000LL;
  deliver(r, make_packet(a, 1, pfx, 0x77, 50, true_now_stamp() + jump - 100));
  run(r, CONFIRM_WIN_MS + 1000);
  EXPECT_FALSE(r.ts.holdPending());
  deliver(r, make_packet(b, 1, pfx, 0x77, 50, true_now_stamp() + jump - 100));   // late confirmation starts a new hold instead
  EXPECT_TRUE(r.ts.holdPending());
  EXPECT_LE(llabs(r.errMs()), 2);
}

TEST(ZtsAdjust, FirstSyncAfterBootStepsEvenWhenHuge) {
  reset_sim();
  Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER, -3LL * 365 * 86400 * 1000);     // RTC years behind
  r.trust(a);
  deliver(r, make_packet(a, 1, a.host.pub, 1, 1, true_now_stamp() - 100));
  EXPECT_TRUE(r.ts.isSynced());
  EXPECT_LE(llabs(r.errMs()), 2);
}

TEST(ZtsAdjust, FollowsExternalRtcSet) {
  reset_sim();
  Node r(2, ROLE_LISTENER);
  r.host.rtc_off_ms += 86400LL * 1000;                 // CLI/GPS set the RTC a day ahead
  EXPECT_LE(llabs(r.errMs() - 86400LL * 1000), 2);
}

TEST(ZtsAdjust, StepWritesRtc) {
  reset_sim(); Node a(1, ROLE_RELAY), r(2, ROLE_LISTENER, 20000); r.trust(a);
  deliver(r, make_packet(a, 1, a.host.pub, 1, 1, true_now_stamp() - 100));
  EXPECT_EQ(r.host.rtcGet(), (uint32_t)((T0_MS + sim_ms) / 1000));
}

// ---------------------------------------------------------------------------------------------------
// relay regeneration
// ---------------------------------------------------------------------------------------------------

TEST(ZtsRelay, RegeneratesWithRootFieldsUnchangedAndOwnSignature) {
  reset_sim();
  Node a(1, ROLE_RELAY), relay(2, ROLE_RELAY, 8000), listener(3, ROLE_LISTENER, 15000);
  relay.trust(a); listener.trust(relay);
  uint8_t pfx[4] = {0xA1, 0xA2, 0xA3, 0xA4};
  auto root = make_packet(a, 1, pfx, 0x5C, 42, true_now_stamp() - 100, SRC_NTP);
  deliver(relay, root);
  ASSERT_TRUE(relay.ts.regenPending());
  EXPECT_TRUE(relay.host.txq.empty());                  // jitter first
  run(relay, JITTER_MAX_MS + 100);
  ASSERT_EQ(relay.host.txq.size(), 1u);
  auto out = transmit(relay, { &listener });
  ASSERT_EQ(out.size(), BODY_LEN);
  Wire w; ASSERT_TRUE(decode(out.data(), out.size(), w));
  EXPECT_EQ(w.stratum, 2);
  EXPECT_EQ(memcmp(w.anchor_pfx, pfx, 4), 0);
  for (int i = 0; i < 8; i++) EXPECT_EQ(w.wave_id[i], 0x5C);
  EXPECT_EQ(w.wave_seq, 42u);
  EXPECT_EQ(w.flags, SRC_NTP);
  EXPECT_EQ(memcmp(w.sender_pfx, relay.host.pub, 8), 0);
  EXPECT_NE(memcmp(w.sig, &root[35], 64), 0);           // new signature, not the anchor's
  EXPECT_TRUE(listener.ts.isSynced());                   // and the next hop accepts it
  EXPECT_LE(llabs(listener.errMs()), 2);
  EXPECT_EQ(listener.ts.currentStratum(), 2);
}

TEST(ZtsRelay, RegeneratesEvenWhenClockAlreadyCorrect) {
  reset_sim();
  Node a(1, ROLE_RELAY), relay(2, ROLE_RELAY);
  relay.trust(a);
  deliver(relay, make_packet(a, 1, a.host.pub, 1, 1, true_now_stamp() - 100));
  run(relay, JITTER_MAX_MS + 100);
  EXPECT_EQ(relay.host.txq.size(), 1u);
}

TEST(ZtsRelay, ListenerNeverRegenerates) {
  reset_sim();
  Node a(1, ROLE_RELAY), l(2, ROLE_LISTENER);
  l.trust(a);
  deliver(l, make_packet(a, 1, a.host.pub, 1, 1, true_now_stamp() - 100));
  run(l, 10000);
  EXPECT_TRUE(l.host.txq.empty());
}

TEST(ZtsRelay, DoesNotTransmitAWaveNobodyWouldAccept) {
  reset_sim();
  Node a(1, ROLE_RELAY), relay(2, ROLE_RELAY);
  relay.trust(a);
  deliver(relay, make_packet(a, MAX_STRATUM - 1, a.host.pub, 1, 1, true_now_stamp() - 100));
  EXPECT_FALSE(relay.ts.regenPending());
}

TEST(ZtsRelay, HeldWaveIsNotRegeneratedUntilConfirmed) {
  reset_sim();
  Node a(1, ROLE_RELAY), b(3, ROLE_RELAY), relay(2, ROLE_RELAY);
  relay.trust(a); relay.trust(b);
  uint8_t pfx[4] = {1, 2, 3, 4};
  deliver(relay, make_packet(a, 1, pfx, 0x10, 1, true_now_stamp() - 100)); sim_ms += 31 * 60000; run(relay, 5000);
  relay.host.txq.clear();
  int64_t jump = 5 * 3600 * 1000LL;
  deliver(relay, make_packet(a, 1, pfx, 0x11, 2, true_now_stamp() + jump - 100));
  run(relay, 6000);
  EXPECT_TRUE(relay.host.txq.empty());
  deliver(relay, make_packet(b, 1, pfx, 0x11, 2, true_now_stamp() + jump - 100));
  run(relay, 6000);
  EXPECT_EQ(relay.host.txq.size(), 1u);
}

// ---------------------------------------------------------------------------------------------------
// anchor
// ---------------------------------------------------------------------------------------------------

TEST(ZtsAnchor, OriginatesOnIntervalWithMonotonicPersistedSeq) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR); anc.host.src = SRC_GPS; anc.ts.setIntervalMinutes(10);
  run(anc, 6000);
  ASSERT_EQ(anc.host.txq.size(), 1u);
  Wire w1; ASSERT_TRUE(decode(anc.host.txq[0].data(), BODY_LEN, w1));
  EXPECT_EQ(w1.stratum, 1); EXPECT_EQ(w1.flags, SRC_GPS);
  EXPECT_EQ(memcmp(w1.anchor_pfx, anc.host.pub, 4), 0);
  run(anc, 9 * 60000);   EXPECT_EQ(anc.host.txq.size(), 1u);   // not yet
  run(anc, 70000);       ASSERT_EQ(anc.host.txq.size(), 2u);
  Wire w2; ASSERT_TRUE(decode(anc.host.txq[1].data(), BODY_LEN, w2));
  EXPECT_GT(w2.wave_seq, w1.wave_seq);
  EXPECT_NE(memcmp(w1.wave_id, w2.wave_id, 8), 0);

  // "reboot": new TimeSync object over the same flash must never reuse a sequence number
  Node reborn(1, ROLE_OFF);
  memcpy(reborn.host.store, anc.host.store, anc.host.store_len); reborn.host.store_len = anc.host.store_len;
  TimeSync ts2(reborn.host); ts2.begin();
  EXPECT_EQ(ts2.getRole(), ROLE_ANCHOR);
  reborn.host.src = SRC_GPS; reborn.host.txq.clear();
  for (uint32_t i = 0; i < 8000; i += 50) { sim_ms += 50; ts2.loop(); }
  ASSERT_EQ(reborn.host.txq.size(), 1u);
  Wire w3; ASSERT_TRUE(decode(reborn.host.txq[0].data(), BODY_LEN, w3));
  EXPECT_GT(w3.wave_seq, w2.wave_seq);
}

TEST(ZtsAnchor, LostFlashCannotRewindSequence) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR); anc.host.src = SRC_GPS;
  run(anc, 6000);
  Wire w1; ASSERT_TRUE(decode(anc.host.txq[0].data(), BODY_LEN, w1));
  // wipe flash entirely, same identity, a little later
  Node wiped(1, ROLE_ANCHOR); wiped.host.src = SRC_GPS;
  sim_ms += 3 * 60000;
  run(wiped, 6000);
  Wire w2; ASSERT_TRUE(decode(wiped.host.txq[0].data(), BODY_LEN, w2));
  EXPECT_GT(w2.wave_seq, w1.wave_seq);
}

TEST(ZtsAnchor, SilentWithoutValidSource) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR); anc.host.src = SRC_NONE;
  run(anc, 120000);
  EXPECT_TRUE(anc.host.txq.empty());
}

TEST(ZtsAnchor, WaveIsAcceptedDownstreamAndOnlyOnce) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR), n(2, ROLE_LISTENER, 12000);
  anc.host.src = SRC_GPS; n.trust(anc);
  run(anc, 6000);
  auto p = transmit(anc, { &n });
  ASSERT_FALSE(p.empty());
  EXPECT_TRUE(n.ts.isSynced());
  EXPECT_LE(llabs(n.errMs()), 2);
  uint8_t id[8]; ASSERT_TRUE(n.ts.lastWaveId(id));
  uint32_t seq = n.ts.lastSeq(anc.host.pub);
  // replay the exact same bytes later
  sim_ms += 40 * 60000;
  n.ts.onRawReceived(p.data(), p.size(), sim_ms + n.host.skew, 101);
  EXPECT_EQ(n.ts.lastSeq(anc.host.pub), seq);
}

// ---------------------------------------------------------------------------------------------------
// stamp-and-hold
// ---------------------------------------------------------------------------------------------------

TEST(ZtsTx, StampsTheInstantTheRadioIsKeyed) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR); anc.host.src = SRC_GPS;
  run(anc, 6000);
  auto b = anc.host.txq[0]; anc.host.txq.clear();
  uint32_t defer; auto_tick = true;
  TxDecision d = anc.ts.prepareTx(b.data(), b.size(), defer);
  auto_tick = false;
  ASSERT_EQ(d, TX_GO);
  Wire w; ASSERT_TRUE(decode(b.data(), b.size(), w));
  int64_t stamped = (int64_t)w.epoch_s * 1000 + w.frac_ms;
  int64_t now = (int64_t)(T0_MS + sim_ms);
  EXPECT_LE(llabs(now - stamped), (int64_t)TX_TOL_MS + 2);       // we were held until the stamped instant
  // signature covers the stamped body under the context string
  uint8_t msg[SIGNED_MSG_LEN]; buildSignedMessage(b.data(), msg);
  EXPECT_TRUE(anc.host.verify(anc.host.pub, w.sig, msg, sizeof(msg)));
}

TEST(ZtsTx, SlowSigningRetriesThenDrops) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR); anc.host.src = SRC_GPS;
  run(anc, 6000);
  auto b = anc.host.txq[0];
  anc.host.sign_cost_ms = TX_LEAD_MS + 100;                       // signing overruns the lead
  uint32_t defer = 0; int defers = 0; TxDecision d;
  do { auto_tick = true; d = anc.ts.prepareTx(b.data(), b.size(), defer); auto_tick = false; if (d == TX_DEFER) { defers++; EXPECT_GT(defer, 0u); } } while (d == TX_DEFER && defers < 20);
  EXPECT_EQ(d, TX_DROP);
  EXPECT_EQ(defers, (int)TX_RETRIES + 1);
}

TEST(ZtsTx, BusyChannelAbortCountsAgainstRetries) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR); anc.host.src = SRC_GPS;
  run(anc, 6000);
  auto b = anc.host.txq[0];
  uint32_t defer; TxDecision d = TX_GO;
  int tries = 0;
  while (tries < 20) {
    auto_tick = true; d = anc.ts.prepareTx(b.data(), b.size(), defer); auto_tick = false;
    if (d != TX_GO) break;
    anc.ts.onTxAborted(); tries++;                                // dispatcher saw channel busy
  }
  EXPECT_EQ(d, TX_DROP);
  EXPECT_EQ(tries, (int)TX_RETRIES + 1);
}

TEST(ZtsTx, ForeignRawCustomPayloadUntouched) {
  reset_sim();
  Node n(1, ROLE_RELAY);
  uint8_t other[20]; for (int i = 0; i < 20; i++) other[i] = i; uint8_t copy[20]; memcpy(copy, other, 20);
  uint32_t defer;
  EXPECT_EQ(n.ts.prepareTx(other, 20, defer), TX_GO);
  EXPECT_EQ(memcmp(other, copy, 20), 0);
  uint8_t almost[BODY_LEN]; memset(almost, 0x42, BODY_LEN); memcpy(copy, almost, 20);
  EXPECT_EQ(n.ts.prepareTx(almost, BODY_LEN, defer), TX_GO);
  EXPECT_EQ(memcmp(almost, copy, 20), 0);
}

// ---------------------------------------------------------------------------------------------------
// end to end chain
// ---------------------------------------------------------------------------------------------------

TEST(ZtsChain, WaveCrossesFourHopsAndEachNodeSyncsOnce) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR), r1(2, ROLE_RELAY, 30000), r2(3, ROLE_RELAY, -45000), r3(4, ROLE_RELAY, 90000), leaf(5, ROLE_LISTENER, 600000);
  anc.host.src = SRC_GPS;
  r1.trust(anc); r2.trust(r1); r3.trust(r2); leaf.trust(r3);
  // r3 can also hear r1 (overlap): it must still act on the wave only once
  r3.trust(r1);
  std::vector<Node*> all = { &anc, &r1, &r2, &r3, &leaf };

  run(anc, 6000);
  transmit(anc, { &r1 });
  for (int hop = 0; hop < 6; hop++) {
    for (Node* n : { &r1, &r2, &r3 }) {
      run(*n, JITTER_MAX_MS + 200);
      if (!n->host.txq.empty()) {
        std::vector<Node*> hears;
        if (n == &r1) hears = { &r2, &r3 };
        if (n == &r2) hears = { &r3 };
        if (n == &r3) hears = { &leaf };
        transmit(*n, hears);
      }
    }
  }
  for (Node* n : { &r1, &r2, &r3, &leaf }) {
    EXPECT_TRUE(n->ts.isSynced());
    EXPECT_LE(llabs(n->errMs()), 8) << "node " << (int)n->host.pub[0];
  }
  EXPECT_EQ(r1.ts.currentStratum(), 1);
  EXPECT_EQ(r2.ts.currentStratum(), 2);
  EXPECT_EQ(r3.ts.currentStratum(), 2);   // heard r1 (stratum 1) directly and ignored r2's copy of the same wave
  EXPECT_EQ(leaf.ts.currentStratum(), 3);
  EXPECT_TRUE(leaf.host.txq.empty());
  // nobody transmits a second time for the same wave
  for (Node* n : { &r1, &r2, &r3 }) { run(*n, 10000); EXPECT_TRUE(n->host.txq.empty()); }
}

TEST(ZtsChain, UntrustedMiddleNodeBlocksPropagation) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR), relay(2, ROLE_RELAY, 5000), stranger(3, ROLE_RELAY), leaf(4, ROLE_LISTENER, 5000);
  anc.host.src = SRC_GPS; relay.trust(anc); leaf.trust(anc);   // leaf trusts only the anchor, not the relay
  run(anc, 6000);
  transmit(anc, { &relay });
  run(relay, 5000);
  transmit(relay, { &leaf });
  EXPECT_FALSE(leaf.ts.isSynced());
}

// ---------------------------------------------------------------------------------------------------
// trust list + persistence
// ---------------------------------------------------------------------------------------------------

TEST(ZtsConfig, TrustAddDelList) {
  reset_sim(); Node n(1, ROLE_RELAY), a(2, ROLE_RELAY), b(3, ROLE_RELAY);
  EXPECT_TRUE(n.ts.trustAdd(a.host.pub)); EXPECT_TRUE(n.ts.trustAdd(a.host.pub));   // idempotent
  EXPECT_TRUE(n.ts.trustAdd(b.host.pub));
  EXPECT_EQ(n.ts.trustCount(), 2);
  EXPECT_FALSE(n.ts.trustDel(a.host.pub, 1));                  // too-short prefix
  EXPECT_TRUE(n.ts.trustDel(a.host.pub, 4));
  EXPECT_EQ(n.ts.trustCount(), 1);
  EXPECT_EQ(memcmp(n.ts.trustKey(0), b.host.pub, 32), 0);
  EXPECT_FALSE(n.ts.trustDel(a.host.pub, 4));                  // already gone
}

TEST(ZtsConfig, TrustListFullAndPrefixCollision) {
  reset_sim(); Node n(1, ROLE_RELAY);
  uint8_t k[32];
  for (int i = 0; i < MAX_TRUSTED; i++) { for (int j = 0; j < 32; j++) k[j] = i * 9 + j + 1; k[0] = 0x80 + i; EXPECT_TRUE(n.ts.trustAdd(k)); }
  k[0] = 0xF0; EXPECT_FALSE(n.ts.trustAdd(k));
  Node m(1, ROLE_RELAY); uint8_t x[32], y[32];
  memset(x, 0x11, 32); memcpy(y, x, 32); y[20] ^= 1;           // same 8-byte prefix, different key
  EXPECT_TRUE(m.ts.trustAdd(x)); EXPECT_FALSE(m.ts.trustAdd(y));
}

TEST(ZtsConfig, StatePersistsAcrossReboot) {
  reset_sim();
  Node a(1, ROLE_RELAY), n(2, ROLE_RELAY);
  n.trust(a); n.ts.setIntervalMinutes(15); n.ts.setSource(SRC_RTC);
  deliver(n, make_packet(a, 1, a.host.pub, 1, 77, true_now_stamp() - 100));
  TimeSync t2(n.host); t2.begin();
  EXPECT_EQ(t2.getRole(), ROLE_RELAY);
  EXPECT_EQ(t2.trustCount(), 1);
  EXPECT_EQ(t2.getIntervalMinutes(), 15u);
  EXPECT_EQ(t2.getSource(), SRC_RTC);
  EXPECT_EQ(t2.lastSeq(a.host.pub), 77u);                       // replay protection survives reboot
}

TEST(ZtsConfig, CorruptStateIgnored) {
  reset_sim();
  FakeHost h(1); memset(h.store, 0xFF, 600); h.store_len = 558;
  TimeSync t(h); t.begin();
  EXPECT_EQ(t.getRole(), ROLE_OFF); EXPECT_EQ(t.trustCount(), 0);
  h.store_len = 10; TimeSync t2(h); t2.begin(); EXPECT_EQ(t2.getRole(), ROLE_OFF);
}

TEST(ZtsConfig, StatusStringMentionsKeyFacts) {
  reset_sim();
  Node a(1, ROLE_RELAY), n(2, ROLE_RELAY); n.trust(a);
  char s[200]; n.ts.formatStatus(s, sizeof(s));
  EXPECT_NE(strstr(s, "not synced"), (char*)NULL);
  deliver(n, make_packet(a, 1, a.host.pub, 0xAB, 1, true_now_stamp() - 100));
  n.ts.formatStatus(s, sizeof(s));
  EXPECT_NE(strstr(s, "stratum=1"), (char*)NULL);
  EXPECT_NE(strstr(s, "abababababababab"), (char*)NULL);
}

// ---------------------------------------------------------------------------------------------------
// external feed: `zts time`, NTP source, feed timeout
// ---------------------------------------------------------------------------------------------------

TEST(ZtsFeed, SetTimeKeepsMillisecondPhaseForwardAndBack) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR);
  int64_t off = 0;
  uint64_t target = T0_MS + sim_ms + 7123;                  // 7.123 s ahead, off a second boundary
  ASSERT_TRUE(anc.ts.setTimeMs(target, off));
  EXPECT_NEAR(off, 7123, 2);
  EXPECT_NEAR((double)anc.ts.nowEpochMs(), (double)target, 2);
  EXPECT_EQ(anc.ts.nowEpochMs() % 1000 / 100, (target % 1000) / 100);   // sub-second phase preserved
  sim_ms += 2500;
  target = T0_MS + sim_ms - 3456;                           // now go backwards
  ASSERT_TRUE(anc.ts.setTimeMs(target, off));
  EXPECT_NEAR(off, -(7123 + 3456), 2);     // clock was 7.123 s ahead of true time
  EXPECT_NEAR((double)anc.ts.nowEpochMs(), (double)target, 2);
  EXPECT_EQ(anc.host.rtcGet(), (uint32_t)(target / 1000));      // RTC stepped to the whole second
}

TEST(ZtsFeed, SetTimeRejectsImplausibleAndWrongRole) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR), relay(2, ROLE_RELAY), lis(3, ROLE_LISTENER), off_node(4, ROLE_OFF);
  int64_t off;
  EXPECT_FALSE(anc.ts.setTimeMs(1000, off));                           // 1970
  EXPECT_FALSE(anc.ts.setTimeMs(1700000000000ULL, off));               // 2023: before the plausible floor
  EXPECT_FALSE(anc.ts.setTimeMs(4200000000000ULL, off));               // beyond 2100
  EXPECT_TRUE(anc.ts.setTimeMs(T0_MS + sim_ms, off));
  EXPECT_FALSE(relay.ts.setTimeMs(T0_MS + sim_ms, off));
  EXPECT_FALSE(lis.ts.setTimeMs(T0_MS + sim_ms, off));
  EXPECT_TRUE(off_node.ts.setTimeMs(T0_MS + sim_ms, off));
}

static size_t waves_over(Node& n, uint32_t ms) { size_t b = n.host.txq.size(); run(n, ms); return n.host.txq.size() - b; }

TEST(ZtsFeed, NtpAnchorGoesQuietWhenFeederStopsAndResumesWhenFed) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR); anc.host.src = SRC_NTP;
  anc.ts.setSource(SRC_NTP); anc.ts.setIntervalMinutes(10); anc.ts.setMaxAgeMinutes(30);
  int64_t off;
  EXPECT_EQ(waves_over(anc, 60000), 0u);                            // never fed: silent even though the clock looks plausible
  ASSERT_TRUE(anc.ts.setTimeMs(T0_MS + sim_ms, off));
  EXPECT_EQ(waves_over(anc, 8000), 1u);                             // fed: announces
  EXPECT_GE(waves_over(anc, 21 * 60000), 2u);                       // keeps going while the feed is fresh
  waves_over(anc, 5 * 60000);                                       // feed is now > 30 min old
  EXPECT_EQ(waves_over(anc, 40 * 60000), 0u);                       // stale: quiet
  ASSERT_TRUE(anc.ts.setTimeMs(T0_MS + sim_ms, off));
  EXPECT_GE(waves_over(anc, 8000), 1u);                             // refed: resumes
}

TEST(ZtsFeed, StaleAnchorListensLikeALostSource) {
  reset_sim();
  Node a(2, ROLE_RELAY), anc(1, ROLE_ANCHOR, 40000); anc.host.src = SRC_NTP;
  anc.ts.setSource(SRC_NTP); anc.ts.setMaxAgeMinutes(30); anc.trust(a);
  deliver(anc, make_packet(a, 1, a.host.pub, 1, 1, true_now_stamp() - 100));
  EXPECT_TRUE(anc.ts.isSynced());                                   // not fed => treated as source lost => accepts ZTS
}

TEST(ZtsFeed, MaxAgeAppliesToManualButNotGpsOrRtc) {
  reset_sim();
  for (Source s : { SRC_MANUAL, SRC_GPS, SRC_RTC }) {
    Node anc(1, ROLE_ANCHOR); anc.host.src = s; anc.ts.setSource(s); anc.ts.setMaxAgeMinutes(30);
    size_t n = waves_over(anc, 8000);
    if (s == SRC_MANUAL) EXPECT_EQ(n, 0u); else EXPECT_EQ(n, 1u);
  }
}

TEST(ZtsFeed, MaxAgeZeroDisablesTheRule) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR); anc.host.src = SRC_NTP; anc.ts.setSource(SRC_NTP);
  EXPECT_EQ(anc.ts.getMaxAgeMinutes(), 0u);
  EXPECT_EQ(waves_over(anc, 8000), 1u);
}

TEST(ZtsFeed, WaveCarriesNtpLabel) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR); anc.host.src = SRC_NTP; anc.ts.setSource(SRC_NTP);
  run(anc, 8000);
  Wire w; ASSERT_TRUE(decode(anc.host.txq[0].data(), BODY_LEN, w));
  EXPECT_EQ(w.flags, SRC_NTP);
}

TEST(ZtsFeed, MaxAgeAndNtpSourcePersistAndLegacyStateStillLoads) {
  reset_sim();
  Node n(1, ROLE_ANCHOR);
  n.ts.setSource(SRC_NTP); n.ts.setMaxAgeMinutes(45); n.ts.setIntervalMinutes(20);
  TimeSync t2(n.host); t2.begin();
  EXPECT_EQ(t2.getSource(), SRC_NTP); EXPECT_EQ(t2.getMaxAgeMinutes(), 45u); EXPECT_EQ(t2.getIntervalMinutes(), 20u);
  // an old "ZTS1" blob (no max_age field) from the first release must still load, with the rule off
  FakeHost old(1); memcpy(old.store, n.host.store, n.host.store_len - 2); old.store_len = n.host.store_len - 2;
  memcpy(old.store, "ZTS1", 4);
  TimeSync t3(old); t3.begin();
  EXPECT_EQ(t3.getRole(), ROLE_ANCHOR); EXPECT_EQ(t3.getSource(), SRC_NTP); EXPECT_EQ(t3.getMaxAgeMinutes(), 0u);
  // out-of-range max_age in a stored blob is ignored
  n.host.store[n.host.store_len - 2] = 0xFF; n.host.store[n.host.store_len - 1] = 0xFF;
  TimeSync t4(n.host); t4.begin(); EXPECT_EQ(t4.getMaxAgeMinutes(), 0u);
}

TEST(ZtsFeed, StatusShowsFeedAge) {
  reset_sim();
  Node anc(1, ROLE_ANCHOR); anc.ts.setSource(SRC_NTP); anc.ts.setMaxAgeMinutes(30);
  char s[200]; anc.ts.formatStatus(s, sizeof(s));
  EXPECT_NE(strstr(s, "not-fed/30m"), (char*)NULL);
  int64_t off; anc.ts.setTimeMs(T0_MS + sim_ms, off); sim_ms += 5000;
  anc.ts.formatStatus(s, sizeof(s));
  EXPECT_NE(strstr(s, "fed=5s/30m"), (char*)NULL);
}
