#include "storage_stubs/MockStorage.h"
#include "../src/EventJournal.h"
#include <cassert>
#include <fstream>
#include <iterator>

// Model a deleted SPIFFS page: size still advertises bytes but reads stop.
struct BrokenFile {
  String bytes;
  size_t end, pos = 0, calls = 0;
  size_t size() const { return bytes.size(); }
  size_t read(uint8_t* out, size_t count) {
    assert(++calls <= 161);
    size_t n = std::min(count, end - pos);
    memcpy(out, bytes.data() + pos, n);
    pos += n;
    return n;
  }
};

int main(int argc, char** argv) {
  using namespace journal;
  EventLogEntry rows[capacity] = {};
  uint8_t head = 0;
  String good = "1\tBOOT\tok\n";
  BrokenFile stopped{String(512, 'x'), 0};
  assert(!importLegacy(stopped, rows, head) && stopped.calls == 1 && !head);
  BrokenFile shortPage{good + String(200, 'a'), good.size() + 2};
  assert(!importLegacy(shortPage, rows, head) && head == 1);
  BrokenFile oversized{String(20481, 'x'), 0};
  assert(!importLegacy(oversized, rows, head) && !oversized.calls);
  String malformed = String(256, 'x') + "\n4294967296\tBOOT\tx\n0\tOK\t\n" +
                     "2026-01-02 12:00:00 | old\n0\tPUMP\tunfinished";
  BrokenFile bad{malformed, malformed.size()};
  assert(!importLegacy(bad, rows, head) && head == 3);
  assert(!strcmp(rows[1].eventType,"OK") && !strcmp(rows[2].details,"old"));
  if (argc == 2) {
    std::ifstream input(argv[1], std::ios::binary);
    String bytes((std::istreambuf_iterator<char>(input)), {});
    assert(bytes.size() == 6436);
    BrokenFile page{bytes, 25 * 251};
    head = 0;
    assert(!importLegacy(page, rows, head) && head == 155);
    assert(page.calls == 50 && page.pos == page.end);
    BrokenFile restored{bytes, bytes.size()};
    head = 0;
    assert(importLegacy(restored, rows, head) && head == 0 && rows[159].valid);
  }
  Store store;
  disk[legacyPath] = {good.begin(), good.end()};
  store.load(SPIFFS, rows, head);
  assert(!store.recovered && head == 1 && rows[0].timestamp == 1);
  assert(store.save(SPIFFS, rows, head));
  rows[0].timestamp = 2;
  shortWrite = true;
  assert(!store.save(SPIFFS, rows, head));
  shortWrite = false;
  store.load(SPIFFS, rows, head);
  assert(store.recovered && rows[0].timestamp == 1);
  rows[0].timestamp = 2;
  corruptWrite = true;
  assert(!store.save(SPIFFS, rows, head));
  corruptWrite = false;
  assert(store.save(SPIFFS, rows, head));
  store.load(SPIFFS, rows, head);
  assert(!store.recovered && rows[0].timestamp == 2);
  disk[path(1)][sizeof(Header)] ^= 1;
  store.load(SPIFFS, rows, head);
  assert(store.recovered && rows[0].timestamp == 1 && head == 1);
  for (unsigned i = 0; i < capacity; ++i) {
    rows[i] = rows[0];
    rows[i].timestamp = i;
  }
  assert(store.save(SPIFFS, rows, 17));
  store.load(SPIFFS, rows, head);
  assert(head == 0 && rows[0].timestamp == 17 && rows[159].timestamp == 16);
  disk[path(1)].pop_back();
  disk[path(0)].clear();
  store.load(SPIFFS, rows, head);
  assert(store.recovered && !store.hasSnapshot() && head == 1 && !rows[1].valid);
  memset(rows, 0, sizeof(rows));
  assert(store.save(SPIFFS, rows, 0));
  store.load(SPIFFS, rows, head);
  assert(store.hasSnapshot() && head == 0 && !rows[0].valid);
}
