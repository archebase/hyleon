#include "lance_grammar.hpp"

#include "auth/role_grammar.hpp"
#include "function_library/function_grammar.hpp"
#include "lance_statement_grammar.hpp"

#include "duckdb/parser/grammar_extension.hpp"

#include <utility>

namespace duckdb {
namespace {

class LanceGrammarExtension final : public GrammarExtension {
public:
  LanceGrammarExtension() : GrammarExtension("physical_ai", "Lance SQL statement syntax") {}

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
