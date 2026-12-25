#include "metadata_internal.hpp"

#include "catch.hpp"

using hyleon::metadata::PgErrorText;

TEST_CASE("a missing postgres error message reads as empty text", "[metadata]") {
  REQUIRE(PgErrorText(nullptr).empty());
  REQUIRE(PgErrorText("").empty());
}

TEST_CASE("a postgres error message loses its trailing newlines", "[metadata]") {
  REQUIRE((PgErrorText("database \"hyleon\" does not exist\n") ==
           "database \"hyleon\" does not exist"));
  REQUIRE((PgErrorText("could not connect\r\n\r\n") == "could not connect"));
  REQUIRE((PgErrorText("\n\n").empty()));
  REQUIRE((PgErrorText("could not connect\nDETAIL: the server closed the connection") ==
           "could not connect\nDETAIL: the server closed the connection"));
}
