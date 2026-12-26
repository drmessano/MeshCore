#pragma once

#include "TimeSync.h"
// named here too, so PlatformIO's dependency finder builds this platform's file system for the library
#if defined(ESP32) || defined(RP2040_PLATFORM)
  #include <FS.h>
#elif defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  #include <Adafruit_LittleFS.h>
#endif
#include <helpers/IdentityStore.h>   // FILESYSTEM for this platform

#define TIMESYNC_PREFS_FILE  "/timesync_prefs"

namespace timesync {

/** \brief  TimeSync that keeps its settings in the node's file system as a Prefs struct. */
class FSTimeSync : public TimeSync {
  FILESYSTEM* _fs;
public:
  FSTimeSync() : _fs(NULL) { }
  /** \brief  loads the settings; a missing or foreign file leaves the defaults (on, trust nobody) */
  void begin(FILESYSTEM* fs);
protected:
  void savePrefs() override;
};

}
