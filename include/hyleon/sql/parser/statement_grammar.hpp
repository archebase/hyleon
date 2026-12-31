#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/grammar_change.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"

#include <vector>

namespace hyleon::sql {

using duckdb::arena_ptr;
using duckdb::ExtensionStatement;
using duckdb::FinalizeTransformProcess;
using duckdb::GrammarChange;
using duckdb::make_uniq;
using duckdb::ParseResult;
using duckdb::ParserExtension;
using duckdb::ParserExtensionParseData;
using duckdb::PEGTransformer;
using duckdb::SQLStatement;
using duckdb::TransformProcess;
using duckdb::TransformResultValue;
using duckdb::unique_ptr;
using duckdb::vector;

vector<GrammarChange> HyleonShowGrammarChanges();
vector<GrammarChange> HyleonAnalyzeGrammarChanges();
vector<GrammarChange> HyleonIndexGrammarChanges();
vector<GrammarChange> HyleonMaintenanceGrammarChanges();
vector<GrammarChange> HyleonCatalogGrammarChanges();

inline arena_ptr<TransformResultValue> HyleonExtensionStatementResult(
    PEGTransformer& transformer, ParserExtension extension,
    unique_ptr<ParserExtensionParseData> parse_data) {
  auto statement = make_uniq<ExtensionStatement>(std::move(extension), std::move(parse_data));
  return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statement));
}

template <arena_ptr<TransformResultValue> (*FINALIZE)(PEGTransformer&, ParseResult&)>
arena_ptr<TransformProcess> StartHyleonRule(PEGTransformer& transformer,
                                            ParseResult& parse_result) {
  return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FINALIZE);
}

}
