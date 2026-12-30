#include <cerrno>
#include <string>
#include <system_error>

#include "catch.hpp"
#include "hyleon/common/text/errno_text.hpp"
using namespace ::hyleon::common;
using namespace ::hyleon::common::text;

TEST_CASE("errno text names the error the code carries", "[pgwire_errno_text]") {
  REQUIRE((ErrnoText(EACCES) == std::error_code(EACCES, std::generic_category()).message()));
  REQUIRE((ErrnoText(EINVAL) == std::error_code(EINVAL, std::generic_category()).message()));
  REQUIRE((ErrnoText(ENOENT) == "No such file or directory"));
  REQUIRE_FALSE(ErrnoText(ENOENT).empty());
}

TEST_CASE("the no-argument errno text reads the thread errno", "[pgwire_errno_text]") {
  errno = EACCES;
  REQUIRE((ErrnoText() == ErrnoText(EACCES)));
  errno = ENOENT;
  REQUIRE((ErrnoText() == ErrnoText(ENOENT)));
  REQUIRE_FALSE((ErrnoText() == ErrnoText(EACCES)));
}
