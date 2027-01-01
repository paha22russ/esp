#pragma once
#include "SupplyGuard.h"

// One entry per mapped channel. Called once per independent Convert T.
// A power-on scratchpad reads exactly 0x0550, even with a correct CRC.
struct TemperatureFilter {
  bool pending85 = false;
  bool valid = false;
  float last = 0;
  uint32_t at = 0;
  // Display cache only. Never feed this value to the supply watchdog or controls.
  float displayed = 0;
  uint32_t displayedAt = 0;
  bool hasDisplay = false;
  bool recovering = false;
  bool recheck = false;

  void powerChanged() {
    pending85 = valid = recheck = false;
    recovering = true;
  }

  bool held(uint32_t now) const {
    return hasDisplay && (recovering || recheck || !valid) &&
           uint32_t(now - displayedAt) <= SupplyGuard::sampleGapMs;
  }

  bool fresh(uint32_t now) const {
    return valid && uint32_t(now - at) <= SupplyGuard::sampleGapMs;
  }

  bool accept(uint32_t now, float value, float alarm = 126.0f) {
    bool recent = uint32_t(now - at) <= SupplyGuard::sampleGapMs;
    if (!recent) hasDisplay = false;
    bool confirmed = recent && (pending85 || (valid && last >= 82.0f));
    bool firstAfterGap = recovering || (!valid && hasDisplay && !pending85);
    pending85 = false;
    recheck = false;
    valid = false;
    if (!SupplyGuard::validReading(value)) {
      recovering = true;
      return false;
    }
    at = now;
    if (value == 85.0f && !confirmed) {
      pending85 = true;
      return false;
    }
    last = value;
    valid = true;
    recovering = false;
    recheck = firstAfterGap && value < alarm;
    if (!recheck) {
      displayed = value;
      displayedAt = now;
      hasDisplay = true;
    }
    return true;
  }
};
