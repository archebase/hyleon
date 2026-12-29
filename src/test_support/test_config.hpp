#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <toml++/toml.hpp>

namespace hyleon::testing {

namespace detail {

inline std::filesystem::path TestConfigPath() {
#ifdef HYLEON_TEST_SOURCE_DIR
  return std::filesystem::path(HYLEON_TEST_SOURCE_DIR) / "test-config.toml";
#else
  return std::filesystem::path("test-config.toml");
#endif
}

inline const toml::table& TestConfigDocument() {
  static const toml::table document = [] {
    const std::filesystem::path path = TestConfigPath();
    if (!std::filesystem::exists(path)) {
      return toml::table{};
    }
    try {
      return toml::parse_file(path.string());
    } catch (const toml::parse_error& error) {
      throw std::runtime_error(path.string() + ": " + std::string(error.description()));
    } catch (const std::exception& error) {
      throw std::runtime_error(path.string() + ": " + error.what());
    }
  }();
  return document;
}

template <class T>
inline std::optional<T> TestConfigValue(std::string_view section, std::string_view key) {
  const toml::table& document = TestConfigDocument();
  const toml::node* const node = document[section].node();
  if (node == nullptr) {
    return std::nullopt;
  }
  const toml::table* const table = node->as_table();
  if (table == nullptr) {
    throw std::runtime_error(TestConfigPath().string() + ": [" + std::string(section) +
                             "] has to be a table");
  }
  const toml::node* const value = (*table)[key].node();
  if (value == nullptr) {
    return std::nullopt;
  }
  if (const auto parsed = value->value_exact<T>()) {
    return *parsed;
  }
  throw std::runtime_error(TestConfigPath().string() + ": " + std::string(section) + "." +
                           std::string(key) + " has the wrong type");
}

}

inline std::optional<std::string> TestConfigString(std::string_view section,
                                                   std::string_view key) {
  return detail::TestConfigValue<std::string>(section, key);
}

inline std::optional<bool> TestConfigBool(std::string_view section, std::string_view key) {
  return detail::TestConfigValue<bool>(section, key);
}

inline std::optional<int64_t> TestConfigInteger(std::string_view section, std::string_view key) {
  return detail::TestConfigValue<int64_t>(section, key);
}

}
