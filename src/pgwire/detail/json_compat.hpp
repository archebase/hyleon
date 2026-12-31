#pragma once

#include <array>
#include <string>
#include <string_view>

#include "hyleon/pgwire/sql_tokens.hpp"

namespace hyleon::pgwire {

SqlText RewritePostgresJson(std::string_view sql, const SqlTokens& initial_tokens,
                            SqlRewriteErrorOutlet failure = nullptr);

struct JsonCompatibilityMacro {
  const char* name;
  const char* definition;
};

constexpr std::array<JsonCompatibilityMacro, 5> kJsonCompatibilityMacros = {{
    {"jsonb_typeof", R"SQL((doc) AS CASE json_type(doc)
      WHEN 'OBJECT' THEN 'object' WHEN 'ARRAY' THEN 'array' WHEN 'VARCHAR' THEN 'string'
      WHEN 'BOOLEAN' THEN 'boolean' WHEN 'NULL' THEN 'null'
      WHEN 'BIGINT' THEN 'number' WHEN 'UBIGINT' THEN 'number' WHEN 'DOUBLE' THEN 'number' END)SQL"},
    {"jsonb_array_elements", R"SQL((doc) AS TABLE
      WITH supplied AS MATERIALIZED (SELECT doc AS input)
      SELECT expanded.value FROM supplied, LATERAL json_each(
        CASE WHEN input IS NULL THEN '[]'::JSON WHEN json_type(input)='ARRAY' THEN input
        ELSE error('cannot extract elements from a scalar or object')::JSON END) AS expanded
      ORDER BY expanded.id)SQL"},
    {"__hyleon_json_array_values", R"SQL((doc) AS
      list_extract(list_transform([doc], lambda _ja:
        CASE WHEN _ja IS NULL THEN []::JSON[]
          WHEN json_type(_ja)='ARRAY' THEN CAST(CAST(_ja AS VARCHAR) AS JSON[])
          ELSE CAST(error('cannot extract elements from a scalar or object') AS JSON[]) END),1))SQL"},
    {"jsonb_exists", R"SQL((doc, key) AS
      list_extract(list_transform([struct_pack(input := doc, member := key)], lambda _je:
        CASE WHEN _je.input IS NULL OR _je.member IS NULL THEN NULL
          WHEN json_type(_je.input)='OBJECT' THEN list_contains(json_keys(_je.input),_je.member)
          WHEN json_type(_je.input)='ARRAY' THEN list_contains(
            list_transform(CAST(CAST(_je.input AS VARCHAR) AS JSON[]),lambda _ev:
              CASE WHEN json_type(_ev)='VARCHAR' THEN json_extract_string(_ev,'$')
                ELSE NULL::VARCHAR END),_je.member)
          WHEN json_type(_je.input)='VARCHAR' THEN json_extract_string(_je.input,'$')=_je.member
          ELSE false END),1))SQL"},
    {"__hyleon_jsonb_path", R"SQL((doc, path) AS (
      WITH RECURSIVE walk(depth, value) AS (
        SELECT 0, CAST(doc AS JSON)
        UNION ALL SELECT depth+1,
          CASE WHEN list_extract(path,depth+1) IS NULL THEN NULL::JSON
            WHEN json_type(value)='OBJECT' THEN json_extract(value, '/' ||
              replace(replace(list_extract(path,depth+1),'~','~0'),'/','~1'))
            WHEN json_type(value)='ARRAY' AND regexp_full_match(list_extract(path,depth+1),'\s*[+-]?[0-9]+')
              THEN json_extract(value, CASE WHEN TRY_CAST(list_extract(path,depth+1) AS INTEGER) < 0
                THEN '$[#' || CAST(TRY_CAST(list_extract(path,depth+1) AS INTEGER) AS VARCHAR) || ']'
                ELSE '$[' || CAST(TRY_CAST(list_extract(path,depth+1) AS INTEGER) AS VARCHAR) || ']' END)
            ELSE NULL::JSON END
          FROM walk WHERE depth < len(path)
      ) SELECT value FROM walk WHERE depth = len(path)))SQL"},
}};

}
