#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/string_util.hpp"

#include <cstring>

namespace duckdb {

static constexpr const char* LANCE_DATASET_DIRECTORY_SUFFIX = ".lance";

inline idx_t LanceDatasetDirectorySuffixLength() {
  return strlen(LANCE_DATASET_DIRECTORY_SUFFIX);
}

inline bool IsSafeLanceDatasetName(const string& name) {
  if (name.empty() || name == "." || name == "..") {
    return false;
  }
  return name.find('/') == string::npos && name.find('\\') == string::npos;
}

inline string UnsafeLanceNameMessage(const string& object, const string& name) {
  return "Unsafe Lance " + object + " name: " + name;
}

inline string UnsafeLanceNameForStatementMessage(const string& object, const string& statement,
                                                 const string& name) {
  return "Unsafe Lance " + object + " name for " + statement + ": " + name;
}

[[noreturn]] inline void ThrowUnsafeLanceName(const string& object, const string& name) {
  throw InvalidInputException("%s", UnsafeLanceNameMessage(object, name));
}

[[noreturn]] inline void ThrowUnsafeLanceNameForStatement(const string& object,
                                                          const string& statement,
                                                          const string& name) {
  throw InvalidInputException("%s", UnsafeLanceNameForStatementMessage(object, statement, name));
}

inline string LanceRelationExistsMessage(const string& relation) {
  return "relation \"" + relation + "\" already exists";
}

[[noreturn]] inline void ThrowLanceRelationExists(const string& relation) {
  throw CatalogException("%s", LanceRelationExistsMessage(relation));
}

inline const char* DirectoryNamespaceRootMissingMessage() {
  return "Lance directory namespace root is empty";
}

[[noreturn]] inline void ThrowDirectoryNamespaceRootMissing() {
  throw InternalException("%s", DirectoryNamespaceRootMissingMessage());
}

inline string LanceDatasetDirectoryName(const string& dataset_name) {
  return dataset_name + LANCE_DATASET_DIRECTORY_SUFFIX;
}

inline bool IsLanceDatasetDirectoryName(const string& directory_name) {
  return StringUtil::EndsWith(directory_name, LANCE_DATASET_DIRECTORY_SUFFIX);
}

inline string LanceDatasetNameFromDirectoryName(const string& directory_name) {
  if (!IsLanceDatasetDirectoryName(directory_name)) {
    throw InternalException(R"(Lance dataset directory name "%s" does not end with "%s")",
                            directory_name, LANCE_DATASET_DIRECTORY_SUFFIX);
  }
  return directory_name.substr(0, directory_name.size() - LanceDatasetDirectorySuffixLength());
}

}
