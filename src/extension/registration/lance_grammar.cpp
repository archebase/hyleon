#include "lance_grammar.hpp"

#include "hyleon/auth/role_grammar.hpp"
#include "hyleon/sql/functions/function_grammar.hpp"
#include "hyleon/sql/parser/statement_grammar.hpp"

#include "duckdb/parser/grammar_extension.hpp"

#include <utility>
using namespace ::duckdb;
namespace hyleon::auth {}
using namespace hyleon::auth;
namespace hyleon::sql {}
using namespace hyleon::sql;

namespace hyleon::extension {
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
