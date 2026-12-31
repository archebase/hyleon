#include "hyleon/sql/functions/video_probe.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/hyleon_extension.hpp"
#include "duckdb/main/connection.hpp"
#include "hyleon/sql/functions/fmp4_encode.hpp"
#include "hyleon/sql/functions/video_decode.hpp"

#include "catch.hpp"
#include "hyleon/testing/test_helpers.hpp"

using namespace hyleon::sql;
using namespace ::hyleon::testing;

namespace hyleon::sql {

using duckdb::Connection;
using duckdb::DuckDB;
using duckdb::FileHandle;
using duckdb::FileOpener;
using duckdb::FileOpenFlags;
using duckdb::HyleonExtension;
using duckdb::IOException;
using duckdb::LogicalTypeId;
using duckdb::optional_ptr;
using duckdb::unique_ptr;

namespace {

using ::hyleon::testing::ReadFile;
using ::hyleon::testing::ScratchPath;
using ::hyleon::testing::WriteFile;

class FaultyReadHandle : public FileHandle {
public:
  FaultyReadHandle(FileSystem& file_system, const string& path, std::shared_ptr<string> content)
      : FileHandle(file_system, path, FileOpenFlags::FILE_FLAGS_READ),
        content_(std::move(content)) {}

  void Close() override {}

  std::shared_ptr<string> content_;
  int64_t position = 0;
};

class FaultyReadFileSystem : public FileSystem {
public:
  FaultyReadFileSystem(std::shared_ptr<string> content, int64_t fail_offset)
      : content_(std::move(content)), fail_offset_(fail_offset) {}

  unique_ptr<FileHandle> OpenFile(const string& path, [[maybe_unused]] FileOpenFlags flags,
                                  [[maybe_unused]] optional_ptr<FileOpener> opener) override {
    return make_uniq<FaultyReadHandle>(*this, path, content_);
  }

  int64_t Read(FileHandle& handle, void* buffer, int64_t nr_bytes) override {
    auto& file = handle.Cast<FaultyReadHandle>();
    if (file.position >= static_cast<int64_t>(file.content_->size())) {
      return 0;
    }
    if (file.position >= fail_offset_) {
      throw IOException("cannot read %s at offset %lld", handle.GetPath(), file.position);
    }
    const auto reachable = fail_offset_ - file.position;
    const auto read = std::min<int64_t>(nr_bytes, reachable);
    const std::string_view slice(file.content_->data(), file.content_->size());
    std::memcpy(buffer,
                slice.substr(static_cast<size_t>(file.position), static_cast<size_t>(read)).data(),
                static_cast<size_t>(read));
    file.position += read;
    return read;
  }

  int64_t GetFileSize(FileHandle& handle) override {
    return static_cast<int64_t>(handle.Cast<FaultyReadHandle>().content_->size());
  }

  void Seek(FileHandle& handle, idx_t location) override {
    handle.Cast<FaultyReadHandle>().position = static_cast<int64_t>(location);
  }

  bool CanSeek() override {
    return true;
  }

  idx_t SeekPosition(FileHandle& handle) override {
    return static_cast<idx_t>(handle.Cast<FaultyReadHandle>().position);
  }

  bool CanHandleFile([[maybe_unused]] const string& path) override {
    return true;
  }

  [[nodiscard]] string GetName() const override {
    return "faulty-read";
  }

private:
  std::shared_ptr<string> content_;
  int64_t fail_offset_;
};

string FragmentedMp4() {
  return ReadFile("tests/sql/functions/video/data/init.mp4") +
         ReadFile("tests/sql/functions/video/data/fragment.m4s");
}

int64_t FramePayloadOffset(const string& content) {
  const auto anchor = content.find("mdat");
  REQUIRE((anchor != string::npos));
  return static_cast<int64_t>(anchor);
}

}

TEST_CASE("a probe reports every column of a fragmented mp4", "[video_probe]") {
  const auto content = ReadFile("tests/sql/functions/video/data/init.mp4") +
                       ReadFile("tests/sql/functions/video/data/fragment.m4s");
  const ScratchPath file(std::filesystem::temp_directory_path() /
                         "hyleon_video_probe_fragmented.mp4");
  WriteFile(file, content);
  DuckDB database(nullptr);
  const Connection connection(database);
  auto file_system = FileSystem::CreateLocal();

  const auto rows = ProbeVideoStreams(*connection.context, *file_system, file);

  REQUIRE((rows.size() == 1));
  REQUIRE(!rows[0].frame_count_unknown);
  REQUIRE(!rows[0].fps_unknown);
  REQUIRE(!rows[0].duration_s_unknown);
}

TEST_CASE("a probe writes a NULL column for a field the stream cannot supply", "[video_probe]") {
  const ScratchPath file(std::filesystem::temp_directory_path() /
                         "hyleon_video_probe_null_columns.h264");
  WriteFile(file, ReadFile("tests/sql/functions/video/data/frames.h264"));
  DuckDB database(nullptr);
  database.LoadStaticExtension<HyleonExtension>();
  Connection connection(database);

  const auto result =
      connection.Query("SELECT duration_s, frame_count, fps FROM video_probe('" + file + "')");

  REQUIRE((!result->HasError()));
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).IsNull()));
  REQUIRE((result->Collection().GetValue(1, 0).IsNull()));
  REQUIRE((!result->Collection().GetValue(2, 0).IsNull()));
}

TEST_CASE("a probe writes every field of a row through its column vector", "[video_probe]") {
  const ScratchPath file(std::filesystem::temp_directory_path() /
                         "hyleon_video_probe_all_columns.h264");
  WriteFile(file, ReadFile("tests/sql/functions/video/data/frames.h264"));
  DuckDB database(nullptr);
  database.LoadStaticExtension<HyleonExtension>();
  Connection connection(database);

  const auto expected = connection.Query("SELECT * FROM video_probe('" + file + "')");
  REQUIRE((!expected->HasError()));
  REQUIRE((expected->RowCount() == 1));
  const auto& row = expected->Collection();
  REQUIRE((row.GetValue(0, 0).type().id() == LogicalTypeId::INTEGER));
  REQUIRE((row.GetValue(1, 0).type().id() == LogicalTypeId::VARCHAR));
  REQUIRE((row.GetValue(2, 0).type().id() == LogicalTypeId::INTEGER));
  REQUIRE((row.GetValue(3, 0).type().id() == LogicalTypeId::INTEGER));
  REQUIRE((row.GetValue(4, 0).type().id() == LogicalTypeId::VARCHAR));
  REQUIRE((row.GetValue(5, 0).type().id() == LogicalTypeId::BIGINT));
  REQUIRE((row.GetValue(6, 0).type().id() == LogicalTypeId::DOUBLE));
  REQUIRE((row.GetValue(7, 0).type().id() == LogicalTypeId::DOUBLE));
  const auto stream_index = row.GetValue(0, 0).GetValue<int32_t>();
  const auto codec = row.GetValue(1, 0).GetValue<string>();
  const auto width = row.GetValue(2, 0).GetValue<int32_t>();
  const auto height = row.GetValue(3, 0).GetValue<int32_t>();
  const auto pixel_format = row.GetValue(4, 0).GetValue<string>();
  REQUIRE((stream_index == 0));
  REQUIRE((!codec.empty()));
  REQUIRE((width > 0));
  REQUIRE((height > 0));
  REQUIRE((!pixel_format.empty()));
  REQUIRE((row.GetValue(5, 0).IsNull()));
  REQUIRE((!row.GetValue(6, 0).IsNull()));
  REQUIRE((row.GetValue(6, 0).GetValue<double>() > 0));

  const auto text =
      ::hyleon::testing::QueryRowsAsText(connection, "SELECT * FROM video_probe('" + file + "')");
  REQUIRE((text.size() == 1));
}

TEST_CASE("the two mp4 writers store the same frame rate differently", "[video_probe]") {
  const auto source = ReadFile("tests/sql/functions/video/data/init.mp4") +
                      ReadFile("tests/sql/functions/video/data/fragment.m4s");
  const auto frames = DecodeH264AllFrames(source, "rgb8");
  REQUIRE((frames.size() > 1));
  REQUIRE((frames[0].data.size() % (size_t{3} * 64U) == 0));
  const auto height = static_cast<uint32_t>(frames[0].data.size() / (size_t{3} * 64U));
  constexpr uint32_t WIDTH = 64;

  duckdb::vector<EncodeImage> images;
  for (size_t index = 0; index < frames.size(); index++) {
    EncodeImage image;
    image.width = WIDTH;
    image.height = height;
    image.encoding = "rgb8";
    image.pts_us = static_cast<int64_t>(index) * 33366;
    image.data = frames[index].data;
    images.push_back(std::move(image));
  }
  const auto encoded = EncodeImagesAsFmp4(images);
  const ScratchPath encoded_file(std::filesystem::temp_directory_path() /
                                 "hyleon_video_probe_rate_2997.mp4");
  WriteFile(encoded_file, encoded.init + encoded.fragment);

  DuckDB database(nullptr);
  database.LoadStaticExtension<HyleonExtension>();
  const Connection connection(database);
  auto file_system = FileSystem::CreateLocal();
  const auto derived = ProbeVideoStreams(*connection.context, *file_system, encoded_file);
  REQUIRE((derived.size() == 1));
  REQUIRE(!derived[0].fps_unknown);
  REQUIRE((derived[0].fps == Approx(29.97).margin(1e-3)));

  const ScratchPath single_file(std::filesystem::temp_directory_path() /
                                "hyleon_video_probe_rate_5.mp4");
  WriteFile(single_file, source);
  const auto single = ProbeVideoStreams(*connection.context, *file_system, single_file);
  REQUIRE((single.size() == 1));
  REQUIRE(!single[0].fps_unknown);
  REQUIRE((single[0].fps == Approx(5.0).margin(1e-6)));
}

TEST_CASE("a copy refuses a container it cannot read", "[video_probe]") {
  DuckDB database(nullptr);
  const Connection connection(database);
  auto file_system = FileSystem::CreateLocal();
  const ScratchPath empty(std::filesystem::temp_directory_path() / "hyleon_video_probe_empty.mp4");
  WriteFile(empty, "");
  REQUIRE_THROWS_AS(ProbeVideoStreams(*connection.context, *file_system, empty),
                    InvalidInputException);

  const string missing = "tests/sql/functions/video/data/missing.mp4";
  try {
    ProbeVideoStreams(*connection.context, *file_system, missing);
    FAIL("a container that is not there was accepted");
  } catch (const IOException& error) {
    REQUIRE((string(error.what()).find(missing) != string::npos));
  }
}

TEST_CASE("a probe counts every frame of a container it rewinds", "[video_probe]") {
  auto content = std::make_shared<string>(FragmentedMp4());
  FaultyReadFileSystem file_system(content, static_cast<int64_t>(content->size()));
  DuckDB database(nullptr);
  const Connection connection(database);

  const auto rows = ProbeVideoStreams(*connection.context, file_system, "/fragmented.mp4");

  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0].frame_count == 5));
  REQUIRE(!rows[0].frame_count_unknown);
}

TEST_CASE("a probe reports a storage failure while it counts frames", "[video_probe]") {
  auto content = std::make_shared<string>(FragmentedMp4());
  FaultyReadFileSystem file_system(content, FramePayloadOffset(*content));
  DuckDB database(nullptr);
  const Connection connection(database);

  try {
    ProbeVideoStreams(*connection.context, file_system, "/fragmented.mp4");
    FAIL("a storage failure while counting frames was reported as an unknown frame count");
  } catch (const IOException& error) {
    REQUIRE((string(error.what()).find("video_probe cannot count the frames") != string::npos));
  }
}

}
