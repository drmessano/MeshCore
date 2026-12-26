#include <gtest/gtest.h>
#include <string.h>
#include <stdio.h>
#include "helpers/AdvertDataHelpers.cpp"
#include "helpers/timesync/TimeSync.cpp"
#include <helpers/timesync/TimeSync.h>
#include <helpers/AdvertDataHelpers.h>

using namespace timesync;

static const uint32_t NOW = 1767225600UL;   // 2026-01-01, the source's clock

class FakeClock : public mesh::RTCClock {
public:
  uint32_t t;
  int sets = 0;
  explicit FakeClock(uint32_t start) : t(start) { }
  uint32_t getCurrentTime() override { return t; }
  void setCurrentTime(uint32_t time) override { t = time; sets++; }
};

class SavingSync : public TimeSync {
public:
  int saves = 0;
protected:
  void savePrefs() override { saves++; }
};

struct Advert {
  mesh::Packet pkt;
  uint8_t key[PUB_KEY_SIZE];
  uint8_t data[MAX_ADVERT_DATA_SIZE];
  uint8_t len;

  Advert(uint8_t key_byte = 0xA1, uint8_t type = ADV_TYPE_REPEATER, uint16_t feat1 = FEAT1_AUTH) {
    memset(key, key_byte, sizeof(key));
    AdvertDataBuilder builder(type, "src");
    builder.setFeat1(feat1);
    len = builder.encodeTo(data);
    zeroHop();
  }
  void zeroHop() {
    pkt.header = ROUTE_TYPE_DIRECT | (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT);
    pkt.path_len = 0;
    pkt.transport_codes[0] = pkt.transport_codes[1] = 0;
  }
};

static Verdict feed(TimeSync& sync, Advert& adv, uint32_t ts, FakeClock& clock, ClockSource own = CLOCK_NONE,
                    uint32_t now_ms = 1000, bool trust = true) {
  if (trust && sync.countTrusted() == 0) {   // most tests aren't about trust: list this sender
    memcpy(sync.getPrefs().trusted[0].prefix, adv.key, TRUST_PREFIX_MAX);
    sync.getPrefs().trusted[0].len = TRUST_PREFIX_MAX;
  }
  return sync.onAdvert(&adv.pkt, adv.key, ts, adv.data, adv.len, clock, own, now_ms);
}

// ---------------------------------------------------------------- receiving

TEST(TimeSyncRecv, ZeroHopSourceSetsClockForwards) {
  TimeSync sync;
  Advert adv;
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(APPLIED, feed(sync, adv, NOW, clock));
  EXPECT_EQ(NOW, clock.t);
  EXPECT_EQ(1u, sync.applied_count);
  EXPECT_EQ(3600, sync.last_delta);
  EXPECT_EQ(0xA1, sync.last_source[0]);
}

TEST(TimeSyncRecv, ClockInTheFutureComesBack) {
  TimeSync sync;
  Advert adv;
  FakeClock clock(NOW + 86400);
  EXPECT_EQ(APPLIED, feed(sync, adv, NOW, clock));
  EXPECT_EQ(NOW, clock.t);
  EXPECT_EQ(-86400, sync.last_delta);
}

TEST(TimeSyncRecv, HugeStepKeepsItsSign) {
  TimeSync sync;
  Advert adv;
  FakeClock clock(0);                       // an RTC that was never set
  EXPECT_EQ(APPLIED, feed(sync, adv, 2400000000UL, clock));
  EXPECT_GT(sync.last_delta, 0);
}

TEST(TimeSyncRecv, FloodAdvertIsIgnored) {
  TimeSync sync;
  Advert adv;
  adv.pkt.header = ROUTE_TYPE_FLOOD | (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT);
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_NOT_ZERO_HOP, feed(sync, adv, NOW, clock));
  EXPECT_EQ(0, clock.sets);
}

TEST(TimeSyncRecv, RelayedAdvertIsIgnored) {
  TimeSync sync;
  Advert adv;
  adv.pkt.path_len = 1;   // one hop
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_NOT_ZERO_HOP, feed(sync, adv, NOW, clock));
}

TEST(TimeSyncRecv, SharedAdvertIsIgnored) {
  TimeSync sync;
  Advert adv;
  adv.pkt.header = ROUTE_TYPE_TRANSPORT_DIRECT | (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT);   // codes { 0, 0 }
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_NOT_ZERO_HOP, feed(sync, adv, NOW, clock));
}

TEST(TimeSyncRecv, ScopedZeroHopIsAccepted) {
  TimeSync sync;
  Advert adv;
  adv.pkt.header = ROUTE_TYPE_TRANSPORT_DIRECT | (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT);
  adv.pkt.transport_codes[0] = 0x1234;
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(APPLIED, feed(sync, adv, NOW, clock));
}

TEST(TimeSyncRecv, NoFlagIsIgnored) {
  TimeSync sync;
  Advert adv(0xA1, ADV_TYPE_REPEATER, 0);
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_NOT_SOURCE, feed(sync, adv, NOW, clock));
}

TEST(TimeSyncRecv, OtherFeat1BitsAreNotTheFlag) {
  TimeSync sync;
  Advert adv(0xA1, ADV_TYPE_REPEATER, 0x0002);
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_NOT_SOURCE, feed(sync, adv, NOW, clock));
}

TEST(TimeSyncRecv, CompanionWithTheFlagIsIgnored) {
  TimeSync sync;
  Advert adv(0xA1, ADV_TYPE_CHAT, FEAT1_AUTH);
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_NOT_SOURCE, feed(sync, adv, NOW, clock));
}

TEST(TimeSyncRecv, TimeOutsideSaneRangeIsIgnored) {
  TimeSync sync;
  Advert adv;
  FakeClock clock(NOW);
  EXPECT_EQ(SKIP_BAD_TIME, feed(sync, adv, MIN_EPOCH - 1, clock));
  EXPECT_EQ(SKIP_BAD_TIME, feed(sync, adv, MAX_EPOCH, clock));
  EXPECT_EQ(0, clock.sets);
}

TEST(TimeSyncRecv, SmallDifferenceLeavesClockAlone) {
  TimeSync sync;
  Advert adv;
  FakeClock clock(NOW - MIN_STEP_SECS);
  EXPECT_EQ(SKIP_CLOSE, feed(sync, adv, NOW, clock));
  EXPECT_EQ(0, clock.sets);
  clock.t = NOW - MIN_STEP_SECS - 1;
  EXPECT_EQ(APPLIED, feed(sync, adv, NOW + 1, clock));
}

TEST(TimeSyncRecv, OffIgnoresEverything) {
  TimeSync sync;
  sync.getPrefs().enabled = 0;
  Advert adv;
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_OFF, feed(sync, adv, NOW, clock));
}

TEST(TimeSyncRecv, OwnNtpOrGpsWins) {
  TimeSync sync;
  Advert adv;
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_OWN_CLOCK, feed(sync, adv, NOW, clock, CLOCK_NTP));
  EXPECT_EQ(SKIP_OWN_CLOCK, feed(sync, adv, NOW, clock, CLOCK_GPS));
  EXPECT_EQ(0, clock.sets);
}

TEST(TimeSyncRecv, ReplayedAdvertIsIgnored) {
  TimeSync sync;
  Advert adv;
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(APPLIED, feed(sync, adv, NOW, clock));
  clock.t = NOW + 3600;
  EXPECT_EQ(SKIP_REPLAY, feed(sync, adv, NOW, clock));         // same advert again
  EXPECT_EQ(SKIP_REPLAY, feed(sync, adv, NOW - 600, clock));   // an older one
  EXPECT_EQ(APPLIED, feed(sync, adv, NOW + 120, clock));       // the next real one
}

TEST(TimeSyncRecv, ReplayCheckIsPerSource) {
  TimeSync sync;
  ASSERT_TRUE(sync.setTrustList("A1A1A1A1,B2B2B2B2"));
  Advert a(0xA1), b(0xB2);
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(APPLIED, feed(sync, a, NOW, clock));
  clock.t = NOW - 3600;
  EXPECT_EQ(APPLIED, feed(sync, b, NOW - 60, clock));   // older than a's, but b's first
}

TEST(TimeSyncRecv, OldestSourceMakesRoom) {
  TimeSync sync;
  FakeClock clock(NOW);
  for (int i = 0; i <= MAX_SOURCES; i++) {   // one more than fits: source 0 is forgotten
    Advert adv(0x10 + i);
    sync.getPrefs().trusted[0].len = 0;      // trust whoever speaks next
    feed(sync, adv, NOW + 100, clock, CLOCK_NONE, 1000 + i);
  }
  Advert first(0x10);
  sync.getPrefs().trusted[0].len = 0;
  clock.t = NOW + 3600;
  EXPECT_EQ(APPLIED, feed(sync, first, NOW + 100, clock, CLOCK_NONE, 5000));   // no longer a replay
  Advert last(0x10 + MAX_SOURCES);
  sync.getPrefs().trusted[0].len = 0;
  EXPECT_EQ(SKIP_REPLAY, feed(sync, last, NOW + 100, clock, CLOCK_NONE, 5001));
}

// ---------------------------------------------------------------- trust list

TEST(TimeSyncTrust, EmptyListTrustsNobody) {
  TimeSync sync;
  Advert adv;
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_UNTRUSTED, feed(sync, adv, NOW, clock, CLOCK_NONE, 1000, false));
  EXPECT_EQ(0, clock.sets);
}

TEST(TimeSyncTrust, ListedSourcePassesOthersDont) {
  TimeSync sync;
  ASSERT_TRUE(sync.setTrustList("A1A1A1A1A1A1A1A1,b2b2b2b2"));
  EXPECT_EQ(2, sync.countTrusted());
  Advert a(0xA1), b(0xB2), c(0xC3);
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_UNTRUSTED, feed(sync, c, NOW, clock));
  EXPECT_EQ(APPLIED, feed(sync, b, NOW, clock));
  clock.t = NOW - 3600;
  EXPECT_EQ(APPLIED, feed(sync, a, NOW + 1, clock));
}

TEST(TimeSyncTrust, WholeKeyKeepsFirstEightBytes) {
  TimeSync sync;
  char hex[PUB_KEY_SIZE * 2 + 1];
  for (int i = 0; i < PUB_KEY_SIZE * 2; i++) hex[i] = "0123456789ABCDEF"[i % 16];
  hex[PUB_KEY_SIZE * 2] = 0;
  ASSERT_TRUE(sync.setTrustList(hex));
  EXPECT_EQ(8, sync.getPrefs().trusted[0].len);
  char reply[160];
  sync.formatTrustList(reply);
  EXPECT_STREQ("> 0123456789ABCDEF", reply);
}

TEST(TimeSyncTrust, BadInputLeavesListUnchanged) {
  TimeSync sync;
  ASSERT_TRUE(sync.setTrustList("A1A1A1A1"));
  EXPECT_FALSE(sync.setTrustList("A1A1A1"));              // too short
  EXPECT_FALSE(sync.setTrustList("A1A1A1A1A"));           // odd
  EXPECT_FALSE(sync.setTrustList("A1A1A1A1A1A1A1A1A1"));  // 9 bytes, not a whole key
  EXPECT_FALSE(sync.setTrustList("ZZZZZZZZ"));            // not hex
  EXPECT_FALSE(sync.setTrustList("A1A1A1A1,"));           // empty entry
  EXPECT_FALSE(sync.setTrustList("11111111,22222222,33333333,44444444,55555555,66666666,77777777,88888888,99999999"));
  EXPECT_EQ(1, sync.countTrusted());
  EXPECT_TRUE(sync.setTrustList("none"));
  EXPECT_EQ(0, sync.countTrusted());
}

// ---------------------------------------------------------------- sending

static const uint16_t S1 = FEAT1_AUTH | (1 << FEAT1_STRATUM_SHIFT);
static uint16_t stratumFeat(int s) { return FEAT1_AUTH | (s << FEAT1_STRATUM_SHIFT); }

TEST(TimeSyncSend, FlagWithOwnClockWhileOn) {
  TimeSync sync;
  EXPECT_EQ(0, sync.advertFeat1(CLOCK_NONE, 0));
  EXPECT_EQ(S1, sync.advertFeat1(CLOCK_NTP, 0));
  EXPECT_EQ(S1, sync.advertFeat1(CLOCK_GPS, 0));
  sync.getPrefs().enabled = 0;
  EXPECT_EQ(0, sync.advertFeat1(CLOCK_NTP, 0));
}

TEST(TimeSyncRelay, ListenerNeverFlags) {
  TimeSync sync;
  Advert adv;
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(APPLIED, feed(sync, adv, NOW, clock));
  EXPECT_EQ(0, sync.advertFeat1(CLOCK_NONE, 2000));
}

TEST(TimeSyncRelay, RelayFlagsOneStratumFurtherUntilStale) {
  TimeSync sync;
  sync.getPrefs().relay = 1;
  Advert adv;                               // flag without a stratum, as meshcore-timesync 1.0 sends
  FakeClock clock(NOW);
  EXPECT_EQ(SKIP_CLOSE, feed(sync, adv, NOW, clock));   // a confirmation counts too
  EXPECT_EQ(stratumFeat(2), sync.advertFeat1(CLOCK_NONE, 1000 + SYNC_VALID_MS - 1));
  EXPECT_EQ(0, sync.advertFeat1(CLOCK_NONE, 1000 + SYNC_VALID_MS));
}

TEST(TimeSyncRelay, FollowsOnlyCloserSourcesWhileSynced) {
  TimeSync sync;
  sync.getPrefs().relay = 1;
  ASSERT_TRUE(sync.setTrustList("A1A1A1A1,B2B2B2B2"));
  Advert up(0xA1, ADV_TYPE_REPEATER, stratumFeat(2)), down(0xB2, ADV_TYPE_ROOM, stratumFeat(3));
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(APPLIED, feed(sync, up, NOW, clock));              // we are stratum 3
  EXPECT_EQ(SKIP_FARTHER, feed(sync, down, NOW + 60, clock));  // our own downstream
  clock.t = NOW + 62;
  EXPECT_EQ(SKIP_CLOSE, feed(sync, down, NOW + 61, clock, CLOCK_NONE, 1000 + SYNC_VALID_MS));
  EXPECT_EQ(stratumFeat(4), sync.advertFeat1(CLOCK_NONE, 1000 + SYNC_VALID_MS));
}

TEST(TimeSyncRelay, ChainEndsAtMaxStratum) {
  TimeSync sync;
  sync.getPrefs().relay = 1;
  Advert far(0xA1, ADV_TYPE_REPEATER, stratumFeat(MAX_STRATUM));
  FakeClock clock(NOW - 3600);
  EXPECT_EQ(SKIP_FARTHER, feed(sync, far, NOW, clock));
  Advert last(0xA1, ADV_TYPE_REPEATER, stratumFeat(MAX_STRATUM - 1));
  EXPECT_EQ(APPLIED, feed(sync, last, NOW, clock));
  EXPECT_EQ(0, sync.advertFeat1(CLOCK_NONE, 2000));
}

TEST(TimeSyncRelay, AdvertsSoonAfterHearingThenEveryInterval) {
  TimeSync sync;
  sync.getPrefs().relay = 1;
  EXPECT_FALSE(sync.advertDue(0, CLOCK_NONE, 500));
  Advert adv;
  FakeClock clock(NOW - 3600);
  feed(sync, adv, NOW, clock);
  EXPECT_FALSE(sync.advertDue(1000, CLOCK_NONE, 500));
  EXPECT_TRUE(sync.advertDue(1500, CLOCK_NONE, 500));
  EXPECT_FALSE(sync.advertDue(1500 + 3600000UL - 1, CLOCK_NONE, 500));
  EXPECT_TRUE(sync.advertDue(1500 + 3600000UL, CLOCK_NONE, 500));
}

TEST(TimeSyncSend, NoAdvertsCloserThanTheGapWhenTheClockFlaps) {
  TimeSync sync;
  EXPECT_FALSE(sync.advertDue(1000, CLOCK_GPS, 100));
  EXPECT_TRUE(sync.advertDue(1100, CLOCK_GPS, 100));
  for (uint32_t t = 2000; t < 1100 + MIN_GAP_MS; t += 2000) {
    EXPECT_FALSE(sync.advertDue(t, CLOCK_NONE, 100));
    EXPECT_FALSE(sync.advertDue(t + 1000, CLOCK_GPS, 100));
  }
}

// ---------------------------------------------------------------- external feed

TEST(TimeSyncFeed, SetTimeMakesUsASourceForAWhile) {
  TimeSync sync;
  FakeClock clock(NOW - 3600);
  char reply[160], cmd[48];
  sprintf(cmd, "set timesync.time %lu", (unsigned long)NOW);
  ASSERT_TRUE(sync.handleCommand(cmd, reply, clock, CLOCK_NONE, 1000));
  EXPECT_STREQ("OK", reply);
  EXPECT_EQ(NOW, clock.t);
  EXPECT_EQ(S1, sync.advertFeat1(CLOCK_NONE, 2000));
  Advert adv;
  EXPECT_EQ(SKIP_OWN_CLOCK, feed(sync, adv, NOW + 100, clock, CLOCK_NONE, 2000));
  EXPECT_EQ(0, sync.advertFeat1(CLOCK_NONE, 1000 + FEED_VALID_MS));   // feeder stopped
}

TEST(TimeSyncFeed, RefusedWhileGpsOrNtpHasTheClock) {
  TimeSync sync;
  FakeClock clock(NOW - 3600);
  char reply[160], cmd[48];
  sprintf(cmd, "set timesync.time %lu", (unsigned long)NOW);
  ASSERT_TRUE(sync.handleCommand(cmd, reply, clock, CLOCK_GPS, 1000));
  EXPECT_STREQ("Err - the clock is already set by gps", reply);
  ASSERT_TRUE(sync.handleCommand(cmd, reply, clock, CLOCK_NTP, 1000));
  EXPECT_STREQ("Err - the clock is already set by ntp", reply);
  EXPECT_EQ(0, clock.sets);
  EXPECT_EQ(0, sync.advertFeat1(CLOCK_NONE, 2000));   // the refused feed made no source
}

TEST(TimeSyncFeed, BadTimeIsRefused) {
  TimeSync sync;
  FakeClock clock(NOW);
  char reply[160];
  const char* bad[] = { "set timesync.time 0", "set timesync.time abc", "set timesync.time 1767225600x",
                        "set timesync.time 2600000000" };
  for (int i = 0; i < 4; i++) {
    ASSERT_TRUE(sync.handleCommand(bad[i], reply, clock, CLOCK_NONE, 0));
    EXPECT_EQ(0, strncmp(reply, "Err", 3));
  }
  EXPECT_EQ(0, clock.sets);
}

TEST(TimeSyncCli, RelayAndInterval) {
  SavingSync sync;
  FakeClock clock(NOW);
  char reply[160];
  sync.handleCommand("set timesync.relay on", reply, clock, CLOCK_NONE, 0);
  sync.handleCommand("get timesync.relay", reply, clock, CLOCK_NONE, 0);
  EXPECT_STREQ("> on", reply);
  sync.handleCommand("set timesync.interval 9", reply, clock, CLOCK_NONE, 0);
  EXPECT_EQ(0, strncmp(reply, "Err", 3));
  sync.handleCommand("set timesync.interval 120", reply, clock, CLOCK_NONE, 0);
  sync.handleCommand("get timesync.interval", reply, clock, CLOCK_NONE, 0);
  EXPECT_STREQ("> 120", reply);
  EXPECT_EQ(2, sync.saves);
  EXPECT_TRUE(TimeSync::validPrefs(sync.getPrefs()));
}

// ---------------------------------------------------------------- prefs from flash

TEST(TimeSyncPrefs, DefaultsAndListsAreValid) {
  TimeSync sync;
  EXPECT_TRUE(TimeSync::validPrefs(sync.getPrefs()));
  ASSERT_TRUE(sync.setTrustList("0102030405060708,a1b2c3d4"));
  EXPECT_TRUE(TimeSync::validPrefs(sync.getPrefs()));
}

TEST(TimeSyncPrefs, DamagedPrefsAreRefused) {
  TimeSync sync;
  Prefs p = sync.getPrefs();
  p.trusted[0].len = 200;                   // would overflow the CLI reply
  EXPECT_FALSE(TimeSync::validPrefs(p));
  p = sync.getPrefs();
  p.trusted[3].len = 2;
  EXPECT_FALSE(TimeSync::validPrefs(p));
  p = sync.getPrefs();
  p.enabled = 7;
  EXPECT_FALSE(TimeSync::validPrefs(p));
  p = sync.getPrefs();
  p.magic = 0;
  EXPECT_FALSE(TimeSync::validPrefs(p));
}

// ---------------------------------------------------------------- CLI

static bool cli(TimeSync& sync, const char* cmd, char* reply, ClockSource own = CLOCK_NONE, uint32_t now_ms = 0) {
  reply[0] = 0;
  static FakeClock unused(NOW);
  return sync.handleCommand(cmd, reply, unused, own, now_ms);
}

TEST(TimeSyncCli, OnOffSavesAndReads) {
  SavingSync sync;
  char reply[160];
  ASSERT_TRUE(cli(sync, "get timesync", reply));
  EXPECT_STREQ("> on", reply);
  ASSERT_TRUE(cli(sync, "set timesync off", reply));
  EXPECT_STREQ("OK", reply);
  EXPECT_EQ(0, sync.getPrefs().enabled);
  EXPECT_EQ(1, sync.saves);
  ASSERT_TRUE(cli(sync, "get timesync", reply));
  EXPECT_STREQ("> off", reply);
  ASSERT_TRUE(cli(sync, "set timesync maybe", reply));
  EXPECT_STREQ("Err - use on|off", reply);
  EXPECT_EQ(1, sync.saves);
}

TEST(TimeSyncCli, TrustListSetGetNone) {
  SavingSync sync;
  char reply[160];
  ASSERT_TRUE(cli(sync, "get timesync.trust", reply));
  EXPECT_STREQ("> none", reply);
  ASSERT_TRUE(cli(sync, "set timesync.trust a1a1a1a1a1a1a1a1,B2B2B2B2", reply));
  EXPECT_STREQ("OK", reply);
  ASSERT_TRUE(cli(sync, "get timesync.trust", reply));
  EXPECT_STREQ("> A1A1A1A1A1A1A1A1,B2B2B2B2", reply);
  ASSERT_TRUE(cli(sync, "set timesync.trust xyz", reply));
  EXPECT_EQ(0, strncmp(reply, "Err", 3));
  ASSERT_TRUE(cli(sync, "set timesync.trust none", reply));
  EXPECT_STREQ("OK", reply);
  EXPECT_EQ(2, sync.saves);
}

TEST(TimeSyncCli, StatusBeforeAndAfterAnAdjustment) {
  TimeSync sync;
  char reply[160];
  ASSERT_TRUE(cli(sync, "timesync", reply, CLOCK_NONE));
  EXPECT_STREQ("TimeSync: on, relay: off, own clock: none, trust: 0\nStratum: freewheeling, interval: 60m\nLast: -none-\nAdj: 0", reply);

  Advert adv(0xA1);
  FakeClock clock(NOW + 125);
  ASSERT_EQ(APPLIED, feed(sync, adv, NOW, clock, CLOCK_NONE, 10000));
  ASSERT_TRUE(cli(sync, "timesync", reply, CLOCK_NONE, 350000));
  EXPECT_STREQ("TimeSync: on, relay: off, own clock: none, trust: 1\nStratum: 2, interval: 60m\nLast: A1A1A1A1 -125s, 340s ago\nAdj: 1", reply);
  EXPECT_LT(strlen(reply), 160u);

  sync.setTrustList("11111111,22222222");
  ASSERT_TRUE(cli(sync, "timesync", reply, CLOCK_NTP, 350000));
  EXPECT_EQ(0, strncmp(reply, "TimeSync: on, relay: off, own clock: ntp, trust: 2\n", 51));
}

TEST(TimeSyncCli, OtherCommandsAreNotOurs) {
  TimeSync sync;
  char reply[160];
  EXPECT_FALSE(cli(sync, "get timesyncx", reply));
  EXPECT_FALSE(cli(sync, "clock", reply));
  EXPECT_FALSE(cli(sync, "timesync status", reply));
  EXPECT_STREQ("", reply);
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
