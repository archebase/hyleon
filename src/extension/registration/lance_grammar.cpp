#include "lance_grammar.hpp"

#include "duckdb/hyleon/auth/role_grammar.hpp"
#include "duckdb/hyleon/functions/library/function_grammar.hpp"
#include "hyleon/common/detail/statement_grammar.hpp"

#include "duckdb/parser/grammar_extension.hpp"

#include <utility>
namespace duckdb::hyleon::auth {}
using namespace duckdb::hyleon::auth;
namespace duckdb::hyleon::functions::library {}
using namespace duckdb::hyleon::functions::library;
using namespace ::hyleon::common::detail;

namespace duckdb::hyleon::extension::registration {
namespace {

class LanceGrammarExtension final : public GrammarExtension {
public:
  LanceGrammarExtension() : GrammarExtension("hyleon", "Lance SQL statement syntax") {}

  [[nodiscard]] vector<GrammarChange> GetChanges() const override {
    vector<GrammarChange> changes;
    for (auto& change : HyleonShowGrammarChanges()) {
      changes.push_back(std::move(change));
    }
    for (auto& change : HyleonFunctionGrammarChanges()) {
      changes.push_back(std::move(change));
    }
    for (auto& change : HyleonAnalyzeGrammarChanges()) {
      changes.push_back(std::move(change));
    }
    for (auto& change : HyleonMaintenanceGrammarChanges()) {
      changes.push_back(std::move(change));
    }
    for (auto& change : HyleonCatalogGrammarChanges()) {
      changes.push_back(std::move(change));
    }
    for (auto& change : HyleonRoleGrammarChanges()) {
      changes.push_back(std::move(change));
    }
    for (auto& change : HyleonIndexGrammarChanges()) {
      changes.push_back(std::move(change));
    }
    return changes;
  }
};

}

void RegisterLanceGrammar(DatabaseInstance& db) {
  GrammarExtension::Register(db, make_shared_ptr<LanceGrammarExtension>());
}

}
