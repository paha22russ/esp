#pragma once
#include <stdint.h>

struct OtaVersion {
  uint32_t part[3];
};

inline bool parseOtaVersion(const char* text, OtaVersion& out) {
  if (!text) return false;
  for (unsigned i = 0; i < 3; ++i) {
    if (*text < '0' || *text > '9') return false;
    uint32_t value = 0;
    do {
      unsigned digit = *text++ - '0';
      if (value > (UINT32_MAX - digit) / 10) return false;
      value = value * 10 + digit;
    } while (*text >= '0' && *text <= '9');
    out.part[i] = value;
    if (i < 2 && *text++ != '.') return false;
  }
  return *text == '\0';
}

inline int compareOtaVersion(const OtaVersion& a, const OtaVersion& b) {
  for (unsigned i = 0; i < 3; ++i) {
    if (a.part[i] != b.part[i]) return a.part[i] < b.part[i] ? -1 : 1;
  }
  return 0;
}

inline bool otaAttemptSuperseded(const char* running, const char* from, const char* target) {
  OtaVersion current, previous, requested;
  return parseOtaVersion(running, current) && parseOtaVersion(from, previous)
      && parseOtaVersion(target, requested) && compareOtaVersion(requested, previous) > 0
      && compareOtaVersion(current, requested) >= 0;
}
