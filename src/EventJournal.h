#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

struct EventLogEntry {
  uint32_t timestamp;
  char eventType[20];
  char details[50];
  bool valid;
};

namespace journal {
constexpr unsigned capacity = 160;
constexpr size_t recordSize = offsetof(EventLogEntry, valid);
static_assert(recordSize == 74, "Check journal format before changing EventLogEntry");
constexpr const char* legacyPath = "/events.log";
inline const char* path(int slot) { return slot ? "/events1.bin" : "/events0.bin"; }

struct Header { uint32_t magic, generation, count; };
constexpr uint32_t magic = 0x31474f4c; // LOG1, ESP32 little endian
inline uint32_t crcStep(uint32_t crc, const void* src, size_t n) {
  const uint8_t* p = static_cast<const uint8_t*>(src);
  while (n--) {
    crc ^= *p++;
    for (unsigned j = 0; j < 8; ++j)
      crc = (crc >> 1) ^ (0xedb88320UL & (0UL - (crc & 1)));
  }
  return crc;
}

inline bool parseLegacy(char* line, EventLogEntry& e) {
  char* first = strchr(line, '\t');
  if (first) {
    if (first == line) return false;
    for (char* p = line; p != first; ++p) {
      if (*p < '0' || *p > '9') return false;
      unsigned d = *p - '0';
      if (e.timestamp > (UINT32_MAX - d) / 10) return false;
      e.timestamp = e.timestamp * 10 + d;
    }
    char* second = strchr(++first, '\t');
    if (!second || second == first || size_t(second - first) >= sizeof(e.eventType)) return false;
    memcpy(e.eventType, first, second - first);
    strncpy(e.details, second + 1, sizeof(e.details) - 1);
  } else {
    char* pipe = strstr(line, " | ");
    if (!pipe) return false;
    *pipe = 0;
    struct tm ti = {};
    ti.tm_isdst = -1;
    if (sscanf(line, "%4d-%2d-%2d %2d:%2d:%2d", &ti.tm_year, &ti.tm_mon,
               &ti.tm_mday, &ti.tm_hour, &ti.tm_min, &ti.tm_sec) == 6) {
      ti.tm_year -= 1900;
      --ti.tm_mon;
      time_t t = mktime(&ti);
      if (t > 0) e.timestamp = uint32_t(t);
    }
    strcpy(e.eventType, "LOG");
    strncpy(e.details, pipe + 3, sizeof(e.details) - 1);
  }
  e.valid = true;
  return true;
}

// Never poll available(): SPIFFS may report unread bytes after a page read fails.
// Only complete lines are imported. The old file is never opened for writing.
template<class F>
bool importLegacy(F& file, EventLogEntry* entries, uint8_t& head) {
  size_t left = file.size();
  if (left > capacity * 128) return false;
  uint8_t buf[128];
  char line[128];
  size_t used = 0;
  bool bad = false, clean = true;
  while (left) {
    size_t want = left < sizeof(buf) ? left : sizeof(buf);
    size_t got = file.read(buf, want);
    if (!got || got > want) return false;
    left -= got;
    for (size_t i = 0; i < got; ++i) {
      uint8_t c = buf[i];
      if (c == '\n') {
        line[used] = 0;
        EventLogEntry e = {};
        if (!bad && parseLegacy(line, e)) {
          entries[head] = e;
          head = (head + 1) % capacity;
        } else clean = false;
        bad = false;
        used = 0;
      } else if (c != '\r') {
        if (used == sizeof(line) - 1 || (c < 32 && c != '\t') || c == 255) bad = true;
        else line[used++] = char(c);
      }
    }
    if (got != want) return false;
  }
  return clean && !used && !bad;
}

template<class F>
bool readExact(F& f, void* dst, size_t size) {
  return f.read(static_cast<uint8_t*>(dst), size) == size;
}
template<class F>
bool writeExact(F& f, const void* src, size_t size) {
  return f.write(static_cast<const uint8_t*>(src), size) == size;
}

// Each generation is a header, chronological records without bool/padding, and CRC32.
class Store {
  int active = -1;
  uint32_t generation = 0;

  template<class F>
  static bool header(F& file, Header& h) {
    return file && readExact(file, &h, sizeof(h)) && h.magic == magic && h.count <= capacity
        && file.size() == sizeof(h) + h.count * recordSize + sizeof(uint32_t);
  }

  template<class FS>
  static bool verify(FS& fs, int slot, const Header& expected, EventLogEntry* entries,
                     uint32_t expectedCrc = 0) {
    auto file = fs.open(path(slot), "r");
    Header h;
    if (!header(file, h) || h.generation != expected.generation || h.count != expected.count)
      return false;
    uint32_t crc = crcStep(UINT32_MAX, &h, sizeof(h));
    for (unsigned i = 0; i < h.count; ++i) {
      EventLogEntry e = {};
      if (!readExact(file, &e, recordSize) || !e.eventType[0] ||
          e.eventType[sizeof(e.eventType)-1] || e.details[sizeof(e.details)-1]) return false;
      crc = crcStep(crc, &e, recordSize);
      e.valid = true;
      if (entries) entries[i] = e;
    }
    uint32_t stored;
    return readExact(file, &stored, sizeof(stored)) && stored == ~crc &&
           (entries || stored == expectedCrc);
  }

public:
  bool recovered = false;
  bool hasSnapshot() const { return active >= 0; }

  template<class FS>
  void load(FS& fs, EventLogEntry* entries, uint8_t& head) {
    *this = Store();
    head = 0;
    memset(entries, 0, capacity * sizeof(*entries));
    Header h[2] = {};
    bool ok[2] = {};
    for (int i = 0; i < 2; ++i) {
      if (!fs.exists(path(i))) continue;
      auto file = fs.open(path(i), "r");
      ok[i] = header(file, h[i]);
      if (!ok[i]) recovered = true;
    }
    int first = ok[1] && (!ok[0] || int32_t(h[1].generation - h[0].generation) > 0) ? 1 : 0;
    for (int i : {first, 1-first}) {
      if (!ok[i]) continue;
      if (verify(fs, i, h[i], entries)) {
        active = i;
        generation = h[i].generation;
        head = h[i].count % capacity;
        return;
      }
      recovered = true;
      memset(entries, 0, capacity * sizeof(*entries));
    }
    if (fs.exists(legacyPath)) {
      auto file = fs.open(legacyPath, "r");
      if (!file || !importLegacy(file, entries, head)) recovered = true;
    }
  }

  template<class FS>
  bool save(FS& fs, const EventLogEntry* entries, uint8_t head) {
    const int target = active == 0 ? 1 : 0;
    Header h = {magic, generation + 1, 0};
    for (unsigned i = 0; i < capacity; ++i) if (entries[i].valid) ++h.count;
    auto file = fs.open(path(target), "w");
    if (!file || !writeExact(file, &h, sizeof(h))) return false;
    uint32_t crc = crcStep(UINT32_MAX, &h, sizeof(h));
    for (unsigned i = 0; i < capacity; ++i) {
      const auto& e = entries[(head + i) % capacity];
      if (!e.valid) continue;
      if (!writeExact(file, &e, recordSize)) return false;
      crc = crcStep(crc, &e, recordSize);
    }
    crc = ~crc;
    if (!writeExact(file, &crc, sizeof(crc))) return false;
    file.flush();
    file.close();
    if (!verify(fs, target, h, nullptr, crc)) return false;
    active = target;
    generation = h.generation;
    return true;
  }
};
} // namespace journal
