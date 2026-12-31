#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/extension/positional_arguments.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/metadata_write_policy.hpp"
#include "hyleon/sql/parser/parser_extension_plan.hpp"
#include "hyleon/sql/parser/statement_grammar.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/sql/analyze.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"

using namespace ::duckdb;
using namespace hyleon::sql;
using namespace hyleon::storage;
using namespace hyleon::extension;
using namespace ::hyleon::common;
using namespace ::hyleon::metadata;

namespace hyleon::storage {

struct HyleonAnalyzeParseData final : public ParserExtensionParseData {
  QualifiedName table;

  [[nodiscard]] unique_ptr<ParserExtensionParseData> Copy() const override {
    auto copy = make_uniq<HyleonAnalyzeParseData>();
    copy->table = table;
    return copy;
  }

  [[nodiscard]] string ToString() const override {
    return "ANALYZE TABLE " + table.ToString();
  }
};

ParserExtensionPlanResult HyleonAnalyzePlan([[maybe_unused]] ParserExtensionInfo* info,
                                            ClientContext& context,
                                            unique_ptr<ParserExtensionParseData> parse_data_p) {
  auto* parse_data = dynamic_cast<HyleonAnalyzeParseData*>(parse_data_p.get());
  if (parse_data == nullptr) {
    throw InternalException("HyleonAnalyzePlan received unexpected parse data");
  }

  const auto target = ResolveTableName(context, parse_data->table);

  ParserExtensionPlanResult result;
  result.function = HyleonInternalAnalyzeTableFunction();
  result.parameters = {Value(target.catalog.GetIdentifierName()),
                       Value(target.schema.GetIdentifierName()),
                       Value(target.table.GetIdentifierName())};
  result.return_type = StatementReturnType::QUERY_RESULT;
  return result;
}

void InitializeHyleonAnalyzePlan() {
  hyleon::sql::InstallStatementParserExtension(
      hyleon::sql::StatementParserExtension(HyleonAnalyzePlan), HyleonAnalyzePlan);
}

namespace {

ParserExtension HyleonAnalyzeParserExtension() {
  return hyleon::sql::StatementParserExtension(HyleonAnalyzePlan);
}

}

namespace {

arena_ptr<TransformResultValue> FinalizeHyleonAnalyzeTable(PEGTransformer& transformer,
                                                           ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonAnalyzeParseData>();
  data->table = transformer.Transform<QualifiedName>(list.GetChild(2));
  return HyleonExtensionStatementResult(transformer, HyleonAnalyzeParserExtension(),
                                        std::move(data));
}

}

vector<GrammarChange> HyleonAnalyzeGrammarChanges() {
  vector<GrammarChange> changes;
  changes.push_back(
      GrammarChange::AddRule("HyleonAnalyzeTableStatement <- 'ANALYZE' 'TABLE' QualifiedName",
                             StartHyleonRule<FinalizeHyleonAnalyzeTable>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonAnalyzeTableStatement"));
  return changes;
}

}

namespace hyleon::sql {

vector<GrammarChange> HyleonAnalyzeGrammarChanges() {
  return ::hyleon::storage::HyleonAnalyzeGrammarChanges();
}

}
