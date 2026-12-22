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

  timesync::ClockSource ownClock() {
    if (_ntp_synced) return timesync::CLOCK_NTP;
    LocationProvider* gps = _sensors.getLocationProvider();
    return (gps && gps->isValid() && !gps->waitingTimeSync()) ? timesync::CLOCK_GPS : timesync::CLOCK_NONE;
  }

public:
  TimeSyncNode(SensorManager& sensors, mesh::RTCClock& rtc) : _sensors(sensors), _rtc(rtc) { }

  void begin(FILESYSTEM* fs) { _sync.begin(fs); }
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
  bool advertDue(mesh::RNG& rng) { return _sync.advertDue(millis(), ownClock(), rng.nextInt(2000, 8000)); }
};
