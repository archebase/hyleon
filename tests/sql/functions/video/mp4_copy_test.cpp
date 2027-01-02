#include "catch.hpp"

#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <hyleon/common/bytes/little_endian.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/hyleon_extension.hpp"
#include "hyleon/media/h264_nal.hpp"
#include "hyleon/sql/functions/video_gop_split.hpp"

#include "../mcap/mcap_test_support.hpp"
#include "hyleon/pgwire/temp_file.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/h264_sps_test_support.hpp"
#include "hyleon/testing/test_helpers.hpp"

using namespace hyleon::sql;
using namespace hyleon::media;
using namespace ::hyleon::common;
using namespace ::hyleon::pgwire;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::MemoryFileSystem;
using ::hyleon::testing::OpenDescriptors;
using ::hyleon::testing::SampleH264;
using ::hyleon::testing::ScratchPath;
using ::hyleon::testing::TempEntriesIn;

void LoadSampleAccessUnits(duckdb::Connection& session) {
  REQUIRE((!session.Query("CREATE TABLE au (data BLOB)")->HasError()));
  const auto units = hyleon::sql::SplitH264AccessUnits(SampleH264());
  REQUIRE((units.size() > 1));
  duckdb::Appender appender(session, "au");
  for (const auto& unit : units) {
    appender.AppendRow(
        duckdb::Value::BLOB(duckdb::const_data_ptr_cast(unit.data.data()), unit.data.size()));
  }
  appender.Close();
}

std::string ParameterSetRow() {
  const auto sample = SampleH264();
  const auto units = hyleon::media::H264NalUnits(sample);
  std::string row;
  bool has_sps = false;
  bool has_pps = false;
  for (const auto& unit : units) {
    if (unit.type != hyleon::media::kH264NalTypeSps &&
        unit.type != hyleon::media::kH264NalTypePps) {
      continue;
    }
    if (unit.type == hyleon::media::kH264NalTypeSps) {
      if (has_sps) {
        continue;
      }
      has_sps = true;
    } else {
      if (has_pps) {
        continue;
      }
      has_pps = true;
    }
    const auto payload = hyleon::media::H264NalPayload(sample, unit);
    row.append("\x00\x00\x01", 3);
    row.append(payload.data(), payload.size());
  }
  REQUIRE((has_sps && has_pps));
  return row;
}

void RequireFourByteStartCode(const std::string& bytes, size_t offset) {
  REQUIRE((static_cast<uint8_t>(bytes[offset]) == 0));
  REQUIRE((static_cast<uint8_t>(bytes[offset + 1]) == 0));
  REQUIRE((static_cast<uint8_t>(bytes[offset + 2]) == 0));
  REQUIRE((static_cast<uint8_t>(bytes[offset + 3]) == 1));
}

std::string CopyErrorForSps(const std::string& sps) {
  const ScratchPath path("/tmp/hyleon_mp4_bad_sps.mp4");
  EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE((!session.Query("CREATE TABLE bad_au (data BLOB)")->HasError()));
  const std::string pps("\x68\xce\x38\x80", 4);
  std::string unit("\x00\x00\x01", 3);
  unit.append(sps);
  unit.append("\x00\x00\x01", 3);
  unit.append(pps);
  duckdb::Appender appender(session, "bad_au");
  appender.AppendRow(duckdb::Value::BLOB(duckdb::const_data_ptr_cast(unit.data()), unit.size()));
  appender.Close();
  auto result = session.Query("COPY (SELECT data FROM bad_au) TO '" + path + "' (FORMAT mp4)");
  REQUIRE((result->HasError()));
  return result->GetError();
}

}

TEST_CASE("a four byte start code does not grow a NAL payload", "[mp4_copy]") {
  const auto sample = SampleH264();
  const std::string start_code("\x00\x00\x00\x01", 4);
  REQUIRE((sample.compare(0, start_code.size(), start_code) == 0));

  const auto units = hyleon::media::H264NalUnits(sample);
  REQUIRE((units.size() > 2));
  REQUIRE((units[0].type == 7));
  const auto sps = hyleon::media::H264NalPayload(sample, units[0]);
  REQUIRE((sps.size() == 24));
  REQUIRE((static_cast<uint8_t>(sps.back()) == 0x58));
  REQUIRE((units[1].type == 8));

  bool has_slice = false;
  hyleon::media::H264NalUnit slice_unit;
  for (const auto& unit : units) {
    if (unit.type == 5) {
      slice_unit = unit;
      has_slice = true;
      break;
    }
  }
  REQUIRE(has_slice);
  const auto slice = hyleon::media::H264NalPayload(sample, slice_unit);
  REQUIRE((slice.size() == 650));
  REQUIRE((static_cast<uint8_t>(slice.back()) == 0x93));
}

TEST_CASE("the mp4 decoder configuration carries the exact SPS bytes", "[mp4_copy]") {
  const ScratchPath path("/tmp/hyleon_mp4_avcc_test.mp4");

  duckdb::DuckDB engine(nullptr);
  engine.LoadStaticExtension<duckdb::HyleonExtension>();
  duckdb::Connection session(engine);
  REQUIRE((!session.Query("CREATE TABLE au (data BLOB)")->HasError()));

  const auto sample = SampleH264();
  const auto gops = hyleon::sql::SplitH264Gops(sample, 1);
  REQUIRE((gops.size() > 1));
  duckdb::Appender appender(session, "au");
  for (const auto& gop : gops) {
    appender.AppendRow(
        duckdb::Value::BLOB(duckdb::const_data_ptr_cast(gop.segment.data()), gop.segment.size()));
  }
  appender.Close();

  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4, FPS 30)");
  REQUIRE((!result->HasError()));

  const auto file = ReadFile(path.c_str());
  const auto avcc = file.find("avcC");
  REQUIRE((avcc != std::string::npos));
  const auto record = avcc + 4;
  REQUIRE((record + 8 < file.size()));
  const size_t sps_size = ::hyleon::common::ReadBigEndianU16(file, record + 6);
  REQUIRE((sps_size == 24));

  const auto units = hyleon::media::H264NalUnits(sample);
  const auto sps = hyleon::media::H264NalPayload(sample, units[0]);
  REQUIRE((sps.size() == sps_size));
  REQUIRE((std::string(std::string_view(file).substr(record + 8, sps_size)) == std::string(sps)));
}

TEST_CASE("the gop split keeps every byte of a four byte start code stream", "[mp4_copy]") {
  const auto sample = SampleH264();
  RequireFourByteStartCode(sample, 0);

  const auto units = hyleon::sql::SplitH264AccessUnits(sample);
  REQUIRE(!units.empty());
  std::string joined;
  for (const auto& unit : units) {
    joined += unit.data;
  }
  REQUIRE((joined == sample));

  const auto gops = hyleon::sql::SplitH264Gops(sample, 20);
  REQUIRE(!gops.empty());
  RequireFourByteStartCode(gops.front().segment, 0);
}

TEST_CASE("COPY refuses an empty NAL unit", "[mp4_copy]") {
  const std::string dangling("\x00\x00\x01\x65\x88\x00\x00\x00\x01", 9);
  REQUIRE_THROWS_AS(hyleon::media::H264NalUnits(dangling), duckdb::InvalidInputException);
}

TEST_CASE("COPY remuxes access units into an mp4", "[mp4_copy]") {
  const ScratchPath path("/tmp/hyleon_mp4_copy_test.mp4");

  EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE((!session.Query("CREATE TABLE au (data BLOB)")->HasError()));

  const auto gops = hyleon::sql::SplitH264Gops(SampleH264(), 1);
  REQUIRE((gops.size() > 1));
  duckdb::Appender appender(session, "au");
  for (const auto& gop : gops) {
    appender.AppendRow(
        duckdb::Value::BLOB(duckdb::const_data_ptr_cast(gop.segment.data()), gop.segment.size()));
  }
  appender.Close();

  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4, FPS 30)");
  REQUIRE((!result->HasError()));

  const auto file = ReadFile(path.c_str());
  REQUIRE((file.size() > 256));
  REQUIRE((file.compare(4, 4, "ftyp") == 0));
  REQUIRE((file.find("moov") != std::string::npos));
  REQUIRE((file.find("mdat") != std::string::npos));
}

TEST_CASE("COPY skips a NULL access unit and keeps the frames around it", "[mp4_copy]") {
  const ScratchPath path("/tmp/hyleon_mp4_null_unit.mp4");

  EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE((!session.Query("CREATE TABLE au (data BLOB)")->HasError()));

  const auto gops = hyleon::sql::SplitH264Gops(SampleH264(), 1);
  REQUIRE((gops.size() > 1));
  duckdb::Appender appender(session, "au");
  appender.AppendRow(duckdb::Value(duckdb::LogicalType::BLOB));
  for (const auto& gop : gops) {
    appender.AppendRow(
        duckdb::Value::BLOB(duckdb::const_data_ptr_cast(gop.segment.data()), gop.segment.size()));
  }
  appender.AppendRow(duckdb::Value(duckdb::LogicalType::BLOB));
  appender.Close();

  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4, FPS 30)");
  REQUIRE((!result->HasError()));

  const auto file = ReadFile(path.c_str());
  REQUIRE((file.size() > 256));
  REQUIRE((file.compare(4, 4, "ftyp") == 0));
  REQUIRE((file.find("mdat") != std::string::npos));
}

TEST_CASE("COPY skips a parameter-set-only row without writing a zero-length sample",
          "[mp4_copy]") {
  const ScratchPath path("/tmp/hyleon_mp4_parameter_only_row.mp4");
  EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE((!session.Query("CREATE TABLE au (data BLOB)")->HasError()));

  const auto gops = hyleon::sql::SplitH264Gops(SampleH264(), 1);
  REQUIRE((gops.size() > 1));
  const auto parameters = ParameterSetRow();
  duckdb::Appender appender(session, "au");
  appender.AppendRow(
      duckdb::Value::BLOB(duckdb::const_data_ptr_cast(parameters.data()), parameters.size()));
  for (const auto& gop : gops) {
    appender.AppendRow(
        duckdb::Value::BLOB(duckdb::const_data_ptr_cast(gop.segment.data()), gop.segment.size()));
  }
  appender.Close();

  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4, FPS 30)");
  REQUIRE((!result->HasError()));
  const auto probe = session.Query("SELECT frame_count FROM video_probe('" + path + "')");
  REQUIRE((!probe->HasError()));
  REQUIRE((probe->RowCount() == 1));
  REQUIRE((probe->Collection().GetValue(0, 0).ToString() == std::to_string(gops.size())));
}

TEST_CASE("COPY refuses a table that only carries parameter sets", "[mp4_copy]") {
  const ScratchPath path("/tmp/hyleon_mp4_parameter_only_table.mp4");
  EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE((!session.Query("CREATE TABLE au (data BLOB)")->HasError()));
  const auto parameters = ParameterSetRow();
  duckdb::Appender appender(session, "au");
  appender.AppendRow(
      duckdb::Value::BLOB(duckdb::const_data_ptr_cast(parameters.data()), parameters.size()));
  appender.Close();

  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4, FPS 30)");
  REQUIRE((result->HasError()));
  REQUIRE((result->GetError().find("no access unit was written") != std::string::npos));
}

TEST_CASE("a copy without a data column is refused", "[mp4_copy]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session, "COPY (SELECT 1 AS value) TO '/tmp/hyleon_mp4_refused.mp4' (FORMAT mp4)",
      "data column");
}

TEST_CASE("a copy to a missing mp4 path is an I/O failure that names the path", "[mp4_copy]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  LoadSampleAccessUnits(session);
  const ScratchPath path("/tmp/hyleon_mp4_copy_missing_dir/out.mp4");
  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4)");
  REQUIRE((result->HasError()));
  REQUIRE((result->GetErrorType() == duckdb::ExceptionType::IO));
  REQUIRE((result->GetError().find("cannot write") != std::string::npos));
  REQUIRE((result->GetError().find(path) != std::string::npos));
}

TEST_CASE("COPY writes an mp4 to a file system that is not the local one", "[mp4_copy]") {
  duckdb::DuckDB engine(nullptr);
  auto memory = duckdb::make_uniq<MemoryFileSystem>();
  const auto& memory_files = *memory;
  duckdb::DBConfig::GetConfig(*engine.instance).file_system->RegisterSubSystem(std::move(memory));
  engine.LoadStaticExtension<duckdb::HyleonExtension>();
  duckdb::Connection session(engine);
  LoadSampleAccessUnits(session);

  const std::string path = "memory://hyleon/journey.mp4";
  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4, FPS 30)");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));

  const auto& file = memory_files.Content(path);
  REQUIRE((file.size() > 256));
  REQUIRE((file.compare(4, 4, "ftyp") == 0));
  REQUIRE((file.find("moov") != std::string::npos));
  REQUIRE((file.find("mdat") != std::string::npos));
}

TEST_CASE("a copy refuses an SPS longer than the decoder configuration length field",
          "[mp4_copy]") {
  const auto sps = SpsNal({.pic_width_in_mbs_minus1 = 19, .pic_height_in_map_units_minus1 = 14});
  std::string oversized = sps;
  oversized.append(static_cast<size_t>(1) << 16U, static_cast<char>(0xAA));
  const auto error = CopyErrorForSps(oversized);
  REQUIRE((error.find("does not fit the 16-bit length") != std::string::npos));
}

TEST_CASE("a copy refuses a PPS longer than the decoder configuration length field", "[mp4_copy]") {
  const ScratchPath path("/tmp/hyleon_mp4_bad_pps.mp4");
  EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE((!session.Query("CREATE TABLE bad_pps (data BLOB)")->HasError()));
  const auto sample = SampleH264();
  const auto sample_units = hyleon::media::H264NalUnits(sample);
  REQUIRE((sample_units[0].type == 7));
  const auto sps = std::string(hyleon::media::H264NalPayload(sample, sample_units[0]));
  std::string pps(1, static_cast<char>(0x68));
  pps.append(static_cast<size_t>(1) << 16U, static_cast<char>(0xAA));
  std::string start_code(3, static_cast<char>(0x00));
  start_code.push_back(static_cast<char>(0x01));
  std::string unit = start_code;
  unit.append(sps);
  unit.append(start_code);
  unit.append(pps);
  unit.append(start_code);
  unit.push_back(static_cast<char>(0x65));
  unit.push_back(static_cast<char>(0x88));
  duckdb::Appender appender(session, "bad_pps");
  appender.AppendRow(duckdb::Value::BLOB(duckdb::const_data_ptr_cast(unit.data()), unit.size()));
  appender.Close();
  auto result = session.Query("COPY (SELECT data FROM bad_pps) TO '" + path + "' (FORMAT mp4)");
  REQUIRE((result->HasError()));
  REQUIRE((result->GetError().find("does not fit the 16-bit length") != std::string::npos));
}

TEST_CASE("a copy refuses an SPS whose exp-Golomb value is too long", "[mp4_copy]") {
  const std::string sps("\x67\x42\x00\x1e\x00\x00\x00\x00\x80", 9);
  const auto error = CopyErrorForSps(sps);
  REQUIRE((error.find("exp-Golomb") != std::string::npos));
}

TEST_CASE("a copy refuses an SPS that describes an oversized picture", "[mp4_copy]") {
  const auto error = CopyErrorForSps(
      SpsNal({.pic_width_in_mbs_minus1 = 1024, .pic_height_in_map_units_minus1 = 1024}));
  REQUIRE((error.find("picture") != std::string::npos));
}

TEST_CASE("a copy refuses an SPS whose cropping leaves no picture", "[mp4_copy]") {
  const auto error = CopyErrorForSps(SpsNal({.pic_width_in_mbs_minus1 = 19,
                                             .pic_height_in_map_units_minus1 = 14,
                                             .crop_left = 200,
                                             .crop_right = 200}));
  REQUIRE((error.find("picture") != std::string::npos));
}

TEST_CASE("a copy refuses an SPS with chroma_format_idc above three", "[mp4_copy]") {
  const auto error =
      CopyErrorForSps(SpsNal({.profile = {.profile_idc = 100, .chroma_format_idc = 4},
                              .pic_width_in_mbs_minus1 = 19,
                              .pic_height_in_map_units_minus1 = 14}));
  REQUIRE((error.find("chroma_format_idc = 4") != std::string::npos));
  REQUIRE((error.find("outside the 0..3 range") != std::string::npos));
}

TEST_CASE("a copy refuses an mp4 option it does not know", "[mp4_copy]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session,
      "COPY (SELECT 'jpeg'::BLOB AS data) TO '/tmp/hyleon_mp4_copy_unknown_option.mp4' "
      "(FORMAT mp4, FPSS 30)",
      "Unrecognized option \"fpss\"");
}

TEST_CASE("COPY FORMAT mp4 stages in the standard temp directory when temp_directory is unset",
          "[mp4_copy]") {
  const std::filesystem::path relative = std::filesystem::current_path() / ".tmp";
  std::filesystem::remove_all(relative);
  const ScratchPath path("/tmp/hyleon_mp4_default_temp_directory.mp4");

  EngineFixture fixture;
  auto& session = fixture.Session();
  LoadSampleAccessUnits(session);
  auto configured = session.Query("SELECT current_setting('temp_directory')");
  REQUIRE((!configured->HasError()));
  REQUIRE((configured->Collection().GetValue(0, 0).ToString() == ".tmp"));

  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4, FPS 30)");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));

  REQUIRE((std::filesystem::is_regular_file(path.c_str())));
  REQUIRE(!std::filesystem::exists(relative));
  std::filesystem::remove_all(relative);
}

namespace {

std::pair<std::string, std::string> StageTwoExclusiveTempFiles(
    const std::filesystem::path& directory) {
  int descriptor = -1;
  std::string staged;
  REQUIRE((!::hyleon::pgwire::CreateTempFile(directory.string(), "hyleon_mp4_test_", ".mp4",
                                             descriptor, staged)));
  REQUIRE((descriptor >= 0));
  REQUIRE((std::filesystem::is_regular_file(staged)));
  REQUIRE((std::filesystem::path(staged).parent_path() == directory));
  REQUIRE((std::filesystem::path(staged).filename().string().starts_with("hyleon_mp4_test_")));

  int second_descriptor = -1;
  std::string second;
  REQUIRE((!::hyleon::pgwire::CreateTempFile(directory.string(), "hyleon_mp4_test_", ".mp4",
                                             second_descriptor, second)));
  REQUIRE((second != staged));
  REQUIRE((std::filesystem::is_regular_file(staged)));

  ::close(descriptor);
  ::close(second_descriptor);
  return {staged, second};
}

void RequireCopyKeepsStagedFiles(EngineFixture& fixture, const std::filesystem::path& directory,
                                 const ScratchPath& path, const std::string& staged,
                                 const std::string& second) {
  auto& session = fixture.Session();
  LoadSampleAccessUnits(session);
  REQUIRE((!session.Query("SET GLOBAL temp_directory = '" + directory.string() + "'")->HasError()));
  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4, FPS 30)");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));

  REQUIRE((std::filesystem::is_regular_file(staged)));
  REQUIRE((std::filesystem::is_regular_file(second)));
  REQUIRE((TempEntriesIn(directory.string()).size() == 2));
}

}

TEST_CASE("an mp4 staged temp file is created exclusively and cleaned up after the copy",
          "[mp4_copy]") {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon-mp4-exclusive-temp";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);

  const auto [staged, second] = StageTwoExclusiveTempFiles(directory);
  const ScratchPath path("/tmp/hyleon_mp4_exclusive.mp4");
  EngineFixture fixture;
  RequireCopyKeepsStagedFiles(fixture, directory, path, staged, second);
  std::filesystem::remove_all(directory);
}

namespace {

std::string CreateMp4TempDirectory() {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon-mp4-failure-temp";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  return directory.string();
}

void UseMp4TempDirectory(EngineFixture& engine, const std::string& directory) {
  auto applied = engine.GlobalSession().Query("SET temp_directory = '" + directory + "'");
  INFO(directory);
  if (applied->HasError()) {
    INFO(applied->GetError());
  }
  REQUIRE((!applied->HasError()));
}

void RequireDirectoryUnchanged(const std::string& directory,
                               const std::vector<std::string>& before) {
  INFO("staged entries before: " << before.size());
  INFO("staged entries after: " << TempEntriesIn(directory).size());
  REQUIRE((TempEntriesIn(directory) == before));
}

std::string Mp4CopyError(duckdb::Connection& session, const std::string& table,
                         const std::string& target) {
  auto result = session.Query("COPY (SELECT data FROM " + table + ") TO '" + target +
                              "' (FORMAT mp4, FPS 30)");
  REQUIRE((result->HasError()));
  return result->GetError();
}

}

TEST_CASE("a copy to an existing mp4 target replaces it in one step", "[mp4_copy]") {
  const ScratchPath path("/tmp/hyleon_mp4_overwrite_target.mp4");

  EngineFixture fixture;
  auto& session = fixture.Session();
  LoadSampleAccessUnits(session);
  ::hyleon::testing::WriteFile(path, "old bytes");
  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4, FPS 30)");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));
  const auto file = ReadFile(path.c_str());
  REQUIRE((file.size() > 256));
  REQUIRE((file.find("ftyp") != std::string::npos));
}

TEST_CASE("an mp4 copy refuses a target whose temporary name is already taken", "[mp4_copy]") {
  const ScratchPath path("/tmp/hyleon_mp4_tmp_name_taken.mp4");
  const std::string temporary =
      "/tmp/tmp_" + std::string(std::filesystem::path(std::string(path)).filename());

  EngineFixture fixture;
  auto& session = fixture.Session();
  LoadSampleAccessUnits(session);
  ::hyleon::testing::WriteFile(path, "old bytes");
  ::hyleon::testing::WriteFile(temporary, "another writer");
  auto result = session.Query("COPY (SELECT data FROM au) TO '" + path + "' (FORMAT mp4, FPS 30)");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((result->HasError()));
  REQUIRE((ReadFile(temporary) == "another writer"));
  REQUIRE((ReadFile(path.c_str()) == "old bytes"));
}

TEST_CASE("an mp4 copy to an unwritable target leaves no staged file behind", "[mp4_copy]") {
  const std::string directory = CreateMp4TempDirectory();
  const ScratchPath target("/tmp/hyleon_mp4_failure_gone/out.mp4");
  const auto before = TempEntriesIn(directory);

  EngineFixture fixture;
  auto& session = fixture.Session();
  UseMp4TempDirectory(fixture, directory);
  LoadSampleAccessUnits(session);
  std::filesystem::remove_all("/tmp/hyleon_mp4_failure_gone");
  const auto error = Mp4CopyError(session, "au", target.c_str());
  INFO(error);
  REQUIRE((error.find("cannot write ") != std::string::npos));
  RequireDirectoryUnchanged(directory, before);

  std::filesystem::remove_all(directory);
}

TEST_CASE("an mp4 access unit without SPS and PPS leaves no staged file behind", "[mp4_copy]") {
  const std::string directory = CreateMp4TempDirectory();
  const ScratchPath target("/tmp/hyleon_mp4_failure_sps.mp4");
  const auto before = TempEntriesIn(directory);

  EngineFixture fixture;
  auto& session = fixture.Session();
  UseMp4TempDirectory(fixture, directory);
  REQUIRE((!session.Query("CREATE TABLE bad_first (data BLOB)")->HasError()));
  const std::string pps("\x68\xce\x38\x80", 4);
  std::string unit("\x00\x00\x01\x65\x88", 5);
  unit.append("\x00\x00\x01", 3);
  unit.append(pps);
  duckdb::Appender appender(session, "bad_first");
  appender.AppendRow(duckdb::Value::BLOB(duckdb::const_data_ptr_cast(unit.data()), unit.size()));
  appender.Close();

  const auto error = Mp4CopyError(session, "bad_first", target.c_str());
  INFO(error);
  REQUIRE((error.find("SPS") != std::string::npos));
  RequireDirectoryUnchanged(directory, before);

  std::filesystem::remove_all(directory);
}

TEST_CASE("an mp4 copy whose decoder configuration is refused leaves no staged file behind",
          "[mp4_copy]") {
  const std::string directory = CreateMp4TempDirectory();
  const ScratchPath target("/tmp/hyleon_mp4_failure_record.mp4");
  const auto before = TempEntriesIn(directory);
  std::string oversized =
      SpsNal({.pic_width_in_mbs_minus1 = 19, .pic_height_in_map_units_minus1 = 14});
  oversized.append(static_cast<size_t>(1) << 16U, static_cast<char>(0xAA));

  EngineFixture fixture;
  auto& session = fixture.Session();
  UseMp4TempDirectory(fixture, directory);
  REQUIRE((!session.Query("CREATE TABLE bad_record (data BLOB)")->HasError()));
  std::string unit("\x00\x00\x01", 3);
  unit.append(oversized);
  unit.append("\x00\x00\x01", 3);
  unit.append(std::string("\x68\xce\x38\x80", 4));
  duckdb::Appender appender(session, "bad_record");
  appender.AppendRow(duckdb::Value::BLOB(duckdb::const_data_ptr_cast(unit.data()), unit.size()));
  appender.Close();

  const auto error = Mp4CopyError(session, "bad_record", target.c_str());
  INFO(error);
  REQUIRE((error.find("does not fit the 16-bit length") != std::string::npos));
  RequireDirectoryUnchanged(directory, before);

  std::filesystem::remove_all(directory);
}

TEST_CASE("repeated failing mp4 copies do not leak file descriptors", "[mp4_copy]") {
  const std::string directory = CreateMp4TempDirectory();
  const std::vector<std::string> expected_entries = TempEntriesIn(directory);
  const std::filesystem::path target = "/tmp/hyleon_mp4_failure_gone/out.mp4";
  const OpenDescriptors descriptors;

  EngineFixture fixture;
  auto& session = fixture.Session();
  UseMp4TempDirectory(fixture, directory);
  LoadSampleAccessUnits(session);
  std::filesystem::remove_all("/tmp/hyleon_mp4_failure_gone");
  for (int attempt = 0; attempt < 64; attempt++) {
    REQUIRE(
        (Mp4CopyError(session, "au", target.string()).find("cannot write ") != std::string::npos));
  }
  const auto entries = TempEntriesIn(directory);
  std::filesystem::remove_all(directory);
  INFO("descriptors added: " << descriptors.Added());
  REQUIRE((descriptors.Added() == 0));
  REQUIRE((entries == expected_entries));
}
