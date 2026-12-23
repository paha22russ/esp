#include "../src/OtaResultPolicy.h"
#include <cassert>
#include <initializer_list>
int main() {
  OtaVersion a, b;
  for (const char* bad : {"", ".1.2", "1.2", "1.2.", "1.2.x", "4.5.1-beta",
                          "1.2.3.4", "4294967296.0.0", "1.2.3 ", "<html>"})
    assert(!parseOtaVersion(bad, a));
  assert(!parseOtaVersion(nullptr, a));
  assert(parseOtaVersion("4.2.99", a) && parseOtaVersion("4.2.100", b));
  assert(compareOtaVersion(a,b) < 0 && compareOtaVersion(a,a) == 0);
  assert(otaAttemptSuperseded("4.2.58","4.2.57","4.2.58"));
  assert(otaAttemptSuperseded("4.2.59","4.2.57","4.2.58"));
  assert(!otaAttemptSuperseded("4.2.57","4.2.57","4.2.58"));
  assert(!otaAttemptSuperseded("4.2.58","4.2.58","4.2.58"));
  assert(!otaAttemptSuperseded("4.2.58","4.2.57","bad"));
}
