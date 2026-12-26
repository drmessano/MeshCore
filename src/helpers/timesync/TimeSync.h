#pragma once

#include <Packet.h>
#include <MeshCore.h>

namespace timesync {

// feat1 of a node's advert: "my clock can be followed", and how many hops it is from GPS/NTP
constexpr uint16_t FEAT1_AUTH = 0x0001;
constexpr int FEAT1_STRATUM_SHIFT = 8;         // bits 8..11; 0 (meshcore-timesync 1.0) means 1
constexpr uint16_t FEAT1_STRATUM_MASK = 0x0F00;
constexpr uint8_t MAX_STRATUM = 8;             // a node this far from the source passes nothing on

constexpr uint32_t MIN_EPOCH = 1735689600UL;   // 2025-01-01
constexpr uint32_t MAX_EPOCH = 2524608000UL;   // 2050-01-01
constexpr uint32_t MIN_STEP_SECS = 2;          // closer than this, the clock is left alone
constexpr uint16_t DEFAULT_INTERVAL_MIN = 60;  // between the adverts of a node passing time on
constexpr uint16_t MIN_INTERVAL_MIN = 10;
constexpr uint16_t MAX_INTERVAL_MIN = 120;
constexpr uint32_t MIN_GAP_MS = 10UL * 60 * 1000;         // never two of our adverts closer than this
constexpr uint32_t SYNC_VALID_MS = 3UL * 60 * 60 * 1000;  // a relay passes time on this long after hearing it
constexpr uint32_t FEED_VALID_MS = 60UL * 60 * 1000;      // 'set timesync.time' counts as own source this long

constexpr int MAX_TRUSTED = 8;
constexpr int TRUST_PREFIX_MIN = 4;            // bytes of a public key prefix in the trust list
constexpr int TRUST_PREFIX_MAX = 8;
constexpr int MAX_SOURCES = 8;                 // sources remembered against replayed adverts

#define TIMESYNC_PREFS_MAGIC  0x31595354   // "TSY1"

struct TrustEntry {
  uint8_t len;                       // 0 = empty slot
  uint8_t prefix[TRUST_PREFIX_MAX];
};

// persisted in /timesync_prefs
struct Prefs {
  uint32_t magic;
  uint8_t enabled;                   // receive the time, and flag our own adverts
  uint8_t relay;                     // pass a received time on to our neighbours
  uint8_t interval_min[2];           // little-endian, 0 = DEFAULT_INTERVAL_MIN
  TrustEntry trusted[MAX_TRUSTED];   // empty = trust nobody
};

// where this node's own clock comes from
enum ClockSource : uint8_t { CLOCK_NONE, CLOCK_NTP, CLOCK_GPS, CLOCK_FEED };

enum Verdict : uint8_t {
  APPLIED,
  SKIP_OFF,          // timesync off
  SKIP_OWN_CLOCK,    // this node has NTP/GPS itself
  SKIP_NOT_ZERO_HOP, // flood, relayed or shared ('Share' in the app) advert
  SKIP_NOT_SOURCE,   // a companion, or no FEAT1_AUTH
  SKIP_UNTRUSTED,    // not on the trust list
  SKIP_FARTHER,      // no closer to GPS/NTP than we are, or too far from it
  SKIP_BAD_TIME,     // outside 2025..2050
  SKIP_REPLAY,       // not newer than this source's last advert
  SKIP_CLOSE         // within MIN_STEP_SECS of our clock
};

/**
 * \brief  Clock sync from zero-hop adverts of trusted neighbours: a node with GPS, NTP or a fed
 *         clock flags its adverts, and relays flag theirs while they follow such a node.
 *         The advert timestamp is signed by the sender, so a relay can't change it. No file system
 *         here: a subclass stores the settings (see FSTimeSync).
 */
class TimeSync {
public:
  TimeSync();
  virtual ~TimeSync() { }

  /** clears the settings (back to defaults: on, no relay, trust nobody) and the status */
  void reset();

  /**
   * \returns  feat1 for our own advert: FEAT1_AUTH and our stratum while on and either our clock comes
   *           from NTP/GPS/a feed, or we are a relay that heard a trusted source lately; else 0
   */
  uint16_t advertFeat1(ClockSource own, uint32_t now_ms) const;

  /**
   * \brief  Call from onAdvertRecv() with an advert whose signature Mesh has checked.
   *         Sets 'rtc' (forwards or backwards) when the advert qualifies.
   */
  Verdict onAdvert(const mesh::Packet* packet, const uint8_t* pub_key, uint32_t timestamp,
                   const uint8_t* app_data, size_t app_data_len, mesh::RTCClock& rtc,
                   ClockSource own, uint32_t now_ms);

  /**
   * \brief  Call from loop(). \returns  true when a zero-hop advert should be sent now: soon after we
   *         start passing time on or hear it again, then every timesync.interval.
   * \param  jitter_ms  a random delay, so that neighbours don't answer the same advert at once
   */
  bool advertDue(uint32_t now_ms, ClockSource own, uint32_t jitter_ms);

  /**
   * \brief  The CLI: timesync, get/set timesync, .relay, .interval, .trust, and set timesync.time.
   * \returns  false if the command is not a timesync command (reply untouched)
   */
  bool handleCommand(const char* command, char* reply, mesh::RTCClock& rtc, ClockSource own,
                     uint32_t now_ms);

  uint16_t intervalMinutes() const;

  Prefs& getPrefs() { return _prefs; }
  /** \returns  true if 'prefs' (read from flash) is ours and sane: magic, enabled 0/1, prefix lengths */
  static bool validPrefs(const Prefs& prefs);
  int countTrusted() const;
  bool isTrusted(const uint8_t* pub_key) const;
  /** \brief  replaces the trust list from "none" or "<hex>[,<hex>...]"; false (list unchanged) on bad input */
  bool setTrustList(const char* text);
  void formatTrustList(char* reply) const;
  void formatStatus(char* reply, ClockSource own, uint32_t now_ms) const;
  /** \returns  'own', or CLOCK_FEED while the clock was set by 'set timesync.time' lately */
  ClockSource effectiveSource(ClockSource own, uint32_t now_ms) const;

  // status since boot
  uint32_t applied_count;
  uint8_t last_source[4];
  int32_t last_delta;          // seconds the clock moved, + = forwards
  uint32_t last_applied_ms;    // valid when applied_count > 0

protected:
  virtual void savePrefs() { }

private:
  struct Source {
    uint8_t key[TRUST_PREFIX_MAX];
    uint32_t last_ts;
    uint32_t heard_ms;
  };
  bool checkNotReplayed(const uint8_t* pub_key, uint32_t timestamp, uint32_t now_ms);

  bool isSynced(uint32_t now_ms) const;

  Prefs _prefs;
  Source _sources[MAX_SOURCES];
  uint8_t _stratum;              // ours, from the source we follow; valid while _synced
  bool _synced, _fed, _sent, _scheduled;
  uint32_t _synced_ms, _fed_ms, _sent_ms, _next_ms;
};

const char* clockSourceName(ClockSource src);

}
