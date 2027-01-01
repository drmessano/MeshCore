#pragma once

#include <Mesh.h>
#include <timesync/FSTimeSync.h>   // meshcore-timesync, see lib_deps
#include <helpers/SensorManager.h>

// Glue between the meshcore-timesync library and a node's firmware.
class TimeSyncNode {
  timesync::FSTimeSync _sync;
  SensorManager& _sensors;
  mesh::RTCClock& _rtc;
  bool _ntp_synced = false;

  bool _gps_seen = false;
  uint32_t _gps_ms = 0;

  // Own clock, best first: GPS, then NTP (a fed time is the library's last resort)
  timesync::ClockSource ownClock() {
    if (hasGps()) return timesync::CLOCK_GPS;
    return _ntp_synced ? timesync::CLOCK_NTP : timesync::CLOCK_NONE;
  }

public:
  TimeSyncNode(SensorManager& sensors, mesh::RTCClock& rtc) : _sensors(sensors), _rtc(rtc) { }

  void begin(FILESYSTEM* fs) { _sync.begin(fs); }

  // true while GPS has the clock: a good fix, or one in the last hour (a GPS in periodic
  // mode sleeps between fixes, and the time is re-read every half hour)
  bool hasGps() {
    LocationProvider* gps = _sensors.getLocationProvider();
    if (gps && gps->isValid() && !gps->waitingTimeSync()) {
      _gps_seen = true;
      _gps_ms = millis();
    } else if (_gps_seen && millis() - _gps_ms >= 60UL * 60 * 1000) {
      _gps_seen = false;
    }
    return _gps_seen;
  }
  // for firmware with its own NTP client
  void setNtpSynced(bool synced) { _ntp_synced = synced; }
  uint16_t feat1() { return _sync.advertFeat1(ownClock(), millis()); }

  void onAdvert(const mesh::Packet* packet, const mesh::Identity& id, uint32_t timestamp,
                const uint8_t* app_data, size_t app_data_len) {
    _sync.onAdvert(packet, id.pub_key, timestamp, app_data, app_data_len, _rtc, ownClock(), millis());
  }

  bool handleCommand(const char* command, char* reply) {
    return _sync.handleCommand(command, reply, _rtc, ownClock(), millis());
  }

  // true when a zero-hop advert should go out now
  // also takes a lone source's time once the wait after boot is over
  bool advertDue(mesh::RNG& rng) {
    _sync.poll(_rtc, ownClock(), millis());
    return _sync.advertDue(millis(), ownClock(), rng.nextInt(2000, 8000));
  }
};
