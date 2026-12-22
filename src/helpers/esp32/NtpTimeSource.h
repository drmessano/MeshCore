#pragma once

#include <Arduino.h>
#include <Mesh.h>
#include <FS.h>
#include <WiFi.h>
#include <esp_sntp.h>
#include <time.h>

#define NTP_PREFS_FILE      "/ntp_prefs"
#define NTP_PREFS_MAGIC     0x3150544E   // "NTP1"

#define NTP_DEFAULT_SERVER  "pool.ntp.org"
#define NTP_INTERVAL_MS     (60UL * 60 * 1000)       // between syncs
#define NTP_RETRY_MS        (5UL * 60 * 1000)        // after a failed attempt
#define NTP_TIMEOUT_MS      (30UL * 1000)            // Wi-Fi connect plus NTP reply
#define NTP_VALID_MS        (3UL * 60 * 60 * 1000)   // a time source this long after a reply
#define NTP_MIN_EPOCH       1735689600UL             // 2025-01-01

/**
 * \brief  Sets the clock from an NTP server. Wi-Fi is on only while syncing, and never
 *         unless an SSID has been set. Nothing here blocks: call loop() from the main loop.
 */
class NtpTimeSource {
  struct Prefs {
    uint32_t magic;
    char ssid[33];
    char password[65];
    char server[64];
  };
  enum State : uint8_t { IDLE, CONNECTING, WAITING };

  mesh::RTCClock& _rtc;
  fs::FS* _fs = NULL;
  Prefs _prefs;
  State _state = IDLE;
  bool _synced = false, _suspended = false, _gps = false;
  uint32_t _next_ms = 0, _started_ms = 0, _synced_ms = 0;

  static volatile bool& replied() {
    static volatile bool flag = false;
    return flag;
  }
  static void onReply(struct timeval* tv) { replied() = true; }

  void save() {
    if (_fs == NULL) return;
    File f = _fs->open(NTP_PREFS_FILE, "w", true);
    if (!f) return;
    f.write((const uint8_t*)&_prefs, sizeof(_prefs));
    f.close();
  }

  void radioOff() {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    _state = IDLE;
  }

  // sync again soon, eg. after the settings changed
  void restart() {
    if (_state != IDLE) radioOff();
    _next_ms = millis();
  }

  static bool setText(char* dest, size_t size, const char* value) {
    if (strlen(value) >= size) return false;
    strcpy(dest, strcmp(value, "none") == 0 ? "" : value);
    return true;
  }

public:
  explicit NtpTimeSource(mesh::RTCClock& rtc) : _rtc(rtc) {
    memset(&_prefs, 0, sizeof(_prefs));
    _prefs.magic = NTP_PREFS_MAGIC;
    strcpy(_prefs.server, NTP_DEFAULT_SERVER);
  }

  void begin(fs::FS* fs) {
    _fs = fs;
    if (!_fs->exists(NTP_PREFS_FILE)) return;
    File f = _fs->open(NTP_PREFS_FILE, "r");
    if (!f) return;
    Prefs loaded;
    size_t len = f.read((uint8_t*)&loaded, sizeof(loaded));
    f.close();
    if (len == sizeof(loaded) && loaded.magic == NTP_PREFS_MAGIC) {
      loaded.ssid[sizeof(loaded.ssid) - 1] = 0;
      loaded.password[sizeof(loaded.password) - 1] = 0;
      loaded.server[sizeof(loaded.server) - 1] = 0;
      _prefs = loaded;
    }
  }

  /** \returns  true while an NTP server has replied in the last 3 hours */
  bool isSynced() const { return _synced && millis() - _synced_ms < NTP_VALID_MS; }

  /** stops using Wi-Fi until the next reboot, so that 'start ota' can have it */
  void suspend() {
    if (_state != IDLE) {
      WiFi.disconnect(false);
      _state = IDLE;
    }
    _suspended = true;
  }

  /** \param  gps  true while GPS has the clock: NTP then stays off, as GPS ranks above it */
  void loop(bool gps) {
    _gps = gps;
    uint32_t now = millis();
    if (_synced && !isSynced()) _synced = false;   // before millis() wraps past it
    if (_suspended || _prefs.ssid[0] == 0) return;
    if (_gps) {
      if (_state != IDLE) radioOff();
      return;
    }

    if (_state == IDLE) {
      if ((int32_t)(now - _next_ms) < 0) return;
      WiFi.persistent(false);
      WiFi.mode(WIFI_STA);
      WiFi.begin(_prefs.ssid, _prefs.password);
      _started_ms = now;
      _state = CONNECTING;
    } else if (now - _started_ms >= NTP_TIMEOUT_MS) {
      radioOff();
      _next_ms = now + NTP_RETRY_MS;
    } else if (_state == CONNECTING) {
      if (WiFi.status() == WL_CONNECTED) {
        replied() = false;
        sntp_set_time_sync_notification_cb(onReply);
        configTime(0, 0, _prefs.server[0] ? _prefs.server : NTP_DEFAULT_SERVER);
        _state = WAITING;
      }
    } else if (replied()) {
      uint32_t t = (uint32_t)time(NULL);
      if (t >= NTP_MIN_EPOCH) {
        _rtc.setCurrentTime(t);
        _synced = true;
        _synced_ms = now;
      }
      radioOff();
      _next_ms = now + NTP_INTERVAL_MS;
    }
  }

  /** \brief  The CLI: ntp, set wifi.ssid, set wifi.pwd, set ntp.server. \returns false for other commands */
  bool handleCommand(const char* command, char* reply) {
    bool ok;
    if (strcmp(command, "ntp") == 0) {
      int len = sprintf(reply, "Wi-Fi: %s, server: %s\n", _prefs.ssid[0] ? _prefs.ssid : "not set",
                        _prefs.server[0] ? _prefs.server : NTP_DEFAULT_SERVER);
      if (_suspended) {
        strcpy(&reply[len], "Stopped for OTA until reboot");
      } else if (_gps) {
        strcpy(&reply[len], "Paused: GPS has the clock");
      } else if (_synced) {
        sprintf(&reply[len], "Last reply: %lus ago", (unsigned long)((millis() - _synced_ms) / 1000));
      } else {
        strcpy(&reply[len], "Last reply: -none-");
      }
      return true;
    } else if (strncmp(command, "set wifi.ssid ", 14) == 0) {
      ok = setText(_prefs.ssid, sizeof(_prefs.ssid), &command[14]);
    } else if (strncmp(command, "set wifi.pwd ", 13) == 0) {
      ok = setText(_prefs.password, sizeof(_prefs.password), &command[13]);
    } else if (strncmp(command, "set ntp.server ", 15) == 0) {
      ok = setText(_prefs.server, sizeof(_prefs.server), &command[15]);
    } else {
      return false;
    }
    if (ok) {
      save();
      if (!_suspended) restart();
      strcpy(reply, "OK");
    } else {
      strcpy(reply, "Err - too long");
    }
    return true;
  }
};
