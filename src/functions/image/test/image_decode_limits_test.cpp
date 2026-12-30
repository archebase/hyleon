#include "duckdb/hyleon/media/ffmpeg_support.hpp"

#include <cstdint>
#include <string>

#include "catch.hpp"
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;

namespace duckdb::hyleon::functions::image {
namespace {

constexpr int32_t kBudgetSide = 16384;

}

TEST_CASE("a decoded frame at the pixel budget is accepted", "[image_decode]") {
  REQUIRE((kMaxDecodedPixels == (1ULL << 28U)));
  REQUIRE((static_cast<uint64_t>(kBudgetSide) * static_cast<uint64_t>(kBudgetSide) ==
           kMaxDecodedPixels));
  REQUIRE_NOTHROW(CheckDecodedPixelBudget({kBudgetSide, kBudgetSide}, "test frame"));
  REQUIRE_NOTHROW(
      CheckDecodedPixelBudget({1, static_cast<int32_t>(kMaxDecodedPixels)}, "test frame"));
}

TEST_CASE("a decoded frame over the pixel budget is refused", "[image_decode]") {
  try {
    CheckDecodedPixelBudget({kBudgetSide + 1, kBudgetSide}, "test frame");
    FAIL("a frame wider than the decoded pixel budget was accepted");
  } catch (const InvalidInputException& error) {
    const auto message = string(error.what());
    REQUIRE((message.find(std::to_string(kBudgetSide + 1) + " x " + std::to_string(kBudgetSide)) !=
             string::npos));
    REQUIRE((message.find(std::to_string(kMaxDecodedPixels)) != string::npos));
  }
  REQUIRE_THROWS_AS(
      CheckDecodedPixelBudget({1, static_cast<int32_t>(kMaxDecodedPixels) + 1}, "test frame"),
      InvalidInputException);
  REQUIRE_THROWS_AS(CheckDecodedPixelBudget({kBudgetSide, kBudgetSide + 1}, "test frame"),
                    InvalidInputException);
}

TEST_CASE("a decoded frame without pixels is refused", "[image_decode]") {
  REQUIRE_THROWS_AS(CheckDecodedPixelBudget({0, 16}, "test frame"), InvalidInputException);
  REQUIRE_THROWS_AS(CheckDecodedPixelBudget({16, 0}, "test frame"), InvalidInputException);
  REQUIRE_THROWS_AS(CheckDecodedPixelBudget({0, 0}, "test frame"), InvalidInputException);
}

}
