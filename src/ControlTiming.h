#pragma once
#include <stdint.h>

// Durations in the boiler controls are much shorter than 2^31 ms.
// A sample taken just before an action started must not look like 49 days.
constexpr uint32_t controlElapsed(uint32_t now, uint32_t started) {
  return uint32_t(now - started) < 0x80000000u ? uint32_t(now - started) : 0u;
}

// Count two distinct supply conversions above the confirmed high water mark.
struct HeatProgress {
  float confirmed = 0;
  float candidate = 0;
  uint32_t lastSample = 0;
  bool pending = false;

  void begin(float temperature) {
    confirmed = temperature;
    pending = false;
  }

  bool advance(float temperature, uint32_t sample) {
    if (pending && sample == lastSample) return false;
    lastSample = sample;
    if (temperature < confirmed + 0.125f) {
      pending = false;
      return false;
    }
    if (!pending) {
      candidate = temperature;
      pending = true;
      return false;
    }
    confirmed = temperature < candidate ? temperature : candidate;
    pending = false;
    return true;
  }
};
