#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hyleon::pgwire {

enum class PgSettingType : std::uint8_t {
  Bool,
  Integer,
  Real,
  String,
  Enum,
};

enum class PgSettingContext : std::uint8_t {
  Internal,
  Postmaster,
  Sighup,
  Backend,
  SuperuserBackend,
  Superuser,
  User,
};

struct PgSettingMetadata {
  std::string_view name;
  PgSettingType type = PgSettingType::String;
  PgSettingContext context = PgSettingContext::User;
  std::string_view boot_value;
  std::string_view unit;
  std::string_view min_value;
  std::string_view max_value;
  std::string_view enum_values;
  std::string_view short_desc;
  std::string_view extra_desc;
  std::string_view category;
  bool show_all = true;
};

const std::vector<PgSettingMetadata>& PgSettingMetadataEntries();

const PgSettingMetadata* FindPgSettingMetadata(std::string_view name);

std::vector<std::string_view> SplitPgEnumValues(std::string_view text);

std::string PgSettingsViewSelect();

}
