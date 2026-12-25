#pragma once
#include "SupplyGuard.h"

// One entry per mapped channel. Called once per independent Convert T.
// A power-on scratchpad reads exactly 0x0550, even with a correct CRC.
struct TemperatureFilter {
  bool pending85 = false;
  bool valid = false;
  float last = 0;
  uint32_t at = 0;

  bool fresh(uint32_t now) const {
    return valid && uint32_t(now - at) <= SupplyGuard::sampleGapMs;
  }

  bool accept(uint32_t now, float value) {
    bool recent = uint32_t(now - at) <= SupplyGuard::sampleGapMs;
    bool confirmed = recent && (pending85 || (valid && last >= 82.0f));
    pending85 = false;
    valid = false;
    if (!SupplyGuard::validReading(value)) return false;
    at = now;
    if (value == 85.0f && !confirmed) {
      pending85 = true;
      return false;
    }
    last = value;
    valid = true;
    return true;
  }
};
