#ifdef ARDUINO

#include "FSTimeSync.h"

namespace timesync {

void FSTimeSync::begin(FILESYSTEM* fs) {
  _fs = fs;
  if (!_fs->exists(TIMESYNC_PREFS_FILE)) return;
#if defined(RP2040_PLATFORM)
  File f = _fs->open(TIMESYNC_PREFS_FILE, "r");
#else
  File f = _fs->open(TIMESYNC_PREFS_FILE);
#endif
  if (!f) return;
  Prefs loaded;
  memset(&loaded, 0, sizeof(loaded));
  size_t len = f.read((uint8_t*)&loaded, sizeof(loaded));
  f.close();
  if (len == sizeof(loaded) && validPrefs(loaded)) {
    getPrefs() = loaded;
  }
}

void FSTimeSync::savePrefs() {
  if (_fs == NULL) return;
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  _fs->remove(TIMESYNC_PREFS_FILE);
  File f = _fs->open(TIMESYNC_PREFS_FILE, FILE_O_WRITE);
#elif defined(RP2040_PLATFORM)
  File f = _fs->open(TIMESYNC_PREFS_FILE, "w");
#else
  File f = _fs->open(TIMESYNC_PREFS_FILE, "w", true);
#endif
  if (!f) return;
  f.write((const uint8_t*)&getPrefs(), sizeof(Prefs));
  f.close();
}

}

#endif
