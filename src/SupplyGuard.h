#pragma once
#include <stdint.h>
#if __cplusplus >= 201402L
#define SUPPLY_CONSTEXPR constexpr
#else
#define SUPPLY_CONSTEXPR
#endif

// Independent of sensor power-reset timers. Unsigned subtraction handles millis wrap.
struct SupplyGuard {
  static constexpr uint32_t timeoutMs = 300000;
  static constexpr uint32_t stableMs = 60000;
  static constexpr uint32_t sampleGapMs = 15000;
  bool seen = false;
  bool fault = false;
  bool stabilizing = false;
  uint32_t lastGood = 0;
  uint32_t stableSince = 0;
  float stableMin = 0;
  float stableMax = 0;

  static constexpr bool validReading(float value) {
    return value >= -55.0f && value <= 125.0f; // NaN/Inf fail these bounds too.
  }
  SUPPLY_CONSTEXPR void sample(uint32_t now, float value, bool valid) {
    if (!valid || !validReading(value)) {
      stabilizing = false;
      return;
    }
    // A sample arriving after the timeout must still pass recovery stabilization.
    if ((seen && uint32_t(now - lastGood) > timeoutMs) ||
        (!seen && now > timeoutMs)) fault = true;
    if (fault) {
      if (!stabilizing || uint32_t(now - lastGood) > sampleGapMs ||
          value < stableMax - 2.0f || value > stableMin + 2.0f) {
        stabilizing = true;
        stableSince = now;
        stableMin = stableMax = value;
      } else {
        if (value < stableMin) stableMin = value;
        if (value > stableMax) stableMax = value;
        if (uint32_t(now - stableSince) >= stableMs) {
          fault = false;
          stabilizing = false;
        }
      }
    }
    seen = true;
    lastGood = now;
  }
  SUPPLY_CONSTEXPR void tick(uint32_t now) {
    if (uint32_t(now - lastGood) > timeoutMs) {
      fault = true;
      stabilizing = false;
    } else if (fault && uint32_t(now - lastGood) > sampleGapMs) {
      stabilizing = false;
    }
  }
};

#undef SUPPLY_CONSTEXPR
