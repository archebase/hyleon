#include "duckdb/hyleon/functions/algorithm/algorithm_identity.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "hyleon/common/text/hex.hpp"
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::functions::algorithm {
namespace {

constexpr size_t kIdentityLength = 12;

string Sha256Hex(const string& text) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int digest_size = 0;
  EVP_MD_CTX* const context = EVP_MD_CTX_new();
  if (context == nullptr) {
    throw InternalException("cannot allocate the sha256 context");
  }
  EVP_DigestInit_ex(context, EVP_sha256(), nullptr);
  EVP_DigestUpdate(context, text.data(), text.size());
  EVP_DigestFinal_ex(context, digest.data(), &digest_size);
  EVP_MD_CTX_free(context);

  const auto characters = std::min<size_t>(static_cast<size_t>(digest_size) * 2, kIdentityLength);
  string hex;
  hex.reserve(characters);
  for (size_t index = 0; index < (characters + 1) / 2; index++) {
    ::hyleon::common::text::AppendHexByte(hex, digest.at(index));
  }
  hex.resize(characters);
  return hex;
}

void IdentityFunction(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  const auto count = args.size();
  UnifiedVectorFormat version_format;
  UnifiedVectorFormat arguments_format;
  args.data[0].ToUnifiedFormat(version_format);
  args.data[1].ToUnifiedFormat(arguments_format);
  const std::span<const string_t> versions(UnifiedVectorFormat::GetData<string_t>(version_format),
                                           static_cast<size_t>(count));
  const std::span<const string_t> arguments(
      UnifiedVectorFormat::GetData<string_t>(arguments_format), static_cast<size_t>(count));
  auto* result_data = FlatVector::GetDataMutable<string_t>(result);
  const std::span<string_t> result_rows(result_data, static_cast<size_t>(count));
  auto& validity = FlatVector::ValidityMutable(result);
  for (idx_t index = 0; index < count; index++) {
    const auto version_index = version_format.sel->get_index(index);
    const auto arguments_index = arguments_format.sel->get_index(index);
    if (!version_format.validity.RowIsValid(version_index) ||
        !arguments_format.validity.RowIsValid(arguments_index)) {
      validity.SetInvalid(index);
      continue;
    }
    validity.SetValid(index);
    const auto fingerprint =
        JobFingerprint(versions[version_index].GetString(), arguments[arguments_index].GetString());
    result_rows[index] = StringVector::AddString(result, fingerprint);
  }
}

}

string JobFingerprint(const string& version, const string& algo_args) {
  string text;
  text.reserve(version.size() + 1 + algo_args.size());
  text.append(version);
  text.push_back('|');
  text.append(algo_args);
  return Sha256Hex(text);
}

void RegisterJobFingerprintFunction(ExtensionLoader& loader) {
  ScalarFunction identity(Identifier("job_fingerprint"),
                          {LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::VARCHAR,
                          IdentityFunction);
  identity.SetStability(FunctionStability::CONSISTENT);
  identity.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
  identity.SetFallible();
  loader.RegisterFunction(identity);
}

}
