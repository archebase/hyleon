#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "hyleon/pgwire/copy.hpp"
#include "sql_tokens.hpp"

namespace hyleon::pgwire {

struct TempTableAtCommit {
  std::string name;
  bool drop = false;
};

struct DomainChange {
  std::string catalog;
  std::string name;
  std::string base;
  bool drop = false;
};

class DomainRegistry {
public:
  static constexpr size_t kMaxEntries = 1024;

  [[nodiscard]] std::optional<std::string> Find(std::string_view catalog,
                                                std::string_view name) const;
  std::optional<std::string> Apply(const DomainChange& change);
  void Revert(const DomainChange& change, const std::optional<std::string>& previous);
  [[nodiscard]] size_t Size() const;

private:
  struct Entry {
    std::string catalog;
    std::string name;
    std::string base;
  };

  std::vector<Entry> entries_;
};

struct RewriteScope {
  std::string_view catalog;
  const std::map<std::string, std::string, std::less<>>* settings = nullptr;
  std::vector<TempTableAtCommit>* tables_at_commit = nullptr;
  std::string* error = nullptr;
  std::function<std::vector<std::string>(const std::string&)> table_columns = nullptr;
  std::function<std::optional<SqlRewriteFailure>(std::string_view, std::string_view, bool,
                                                 std::string&)>
      set_config = nullptr;
  DomainRegistry* domains = nullptr;
  std::vector<DomainChange>* domain_changes = nullptr;
  std::function<std::optional<std::string>(std::string_view)> setting_value = nullptr;
};

std::string RewritePostgresSql(std::string_view sql, RewriteScope scope,
                               SqlRewriteErrorOutlet failure = nullptr);

std::string RewritePostgresSql(std::string_view sql, const CopySyntax& syntax, RewriteScope scope,
                               SqlRewriteErrorOutlet failure);

}
