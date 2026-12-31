#define CATCH_CONFIG_RUNNER
#include "catch.hpp"

#include <cstring>
#include <span>

namespace hyleon::testing {

using HelperEntry = int (*)(const char* path);

namespace {

HelperEntry& HelperEntrySlot() {
  static HelperEntry entry = nullptr;
  return entry;
}

}

HelperEntry GetHelperEntry() {
  return HelperEntrySlot();
}

void SetHelperEntry(HelperEntry entry) {
  HelperEntrySlot() = entry;
}

}

int main(int argc, char** argv) {
  const auto args = std::span(argv, static_cast<size_t>(argc));
  if (argc == 3 && std::strcmp(args[1], "--hold-registry") == 0) {
    const auto entry = ::hyleon::testing::GetHelperEntry();
    if (entry == nullptr) {
      return 2;
    }
    return entry(args[2]);
  }
  return Catch::Session().run(argc, argv);
}
