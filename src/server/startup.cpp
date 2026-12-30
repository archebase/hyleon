#include "hyleon/server/startup.hpp"

#include <algorithm>
#include <exception>
#include <fstream>
#include <ios>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/hyleon/functions/library/function_statements.hpp"
#include "duckdb/main/database.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/pgwire/scram.hpp"
#include "hyleon/pgwire/security_observability.hpp"
namespace duckdb::hyleon::functions::library {}
using namespace duckdb::hyleon::functions::library;
using namespace ::hyleon::common::failure;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;

namespace hyleon::server {
namespace {

bool ReadBootstrapPasswordFile(const std::string& path, std::string& password, std::string& error) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    error = "could not read auth.bootstrap_password_file \"" + path + "\"";
    return false;
  }
  std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  if (file.bad()) {
    error = "could not read auth.bootstrap_password_file \"" + path + "\"";
    return false;
  }
  while (!content.empty() && (content.back() == '\n' || content.back() == '\r')) {
    content.pop_back();
  }
  if (content.empty()) {
    error = "auth.bootstrap_password_file \"" + path + "\" is empty";
    return false;
  }
  password = std::move(content);
  return true;
}

}

CatalogRegistry ReadCatalogRegistry(const CatalogReader& read) {
  CatalogRegistry registry;
  try {
    registry.catalogs = read();
  } catch (...) {
    const std::exception_ptr thrown = std::current_exception();
    if (::hyleon::common::failure::IsFatalException(thrown)) {
      std::rethrow_exception(thrown);
    }
    registry.ok = false;
    registry.error =
        ::hyleon::common::failure::DescribeCaughtException("metadata tables could not be read")
            .message;
  }
  return registry;
}

BootstrapOutcome BootstrapSuperuser(metadata::MetadataStore& store, const BootstrapInput& input) {
  BootstrapOutcome outcome;
  try {
    const std::vector<metadata::RoleInfo> roles = store.ListRoles();
    if (!roles.empty()) {
      for (const auto& role : roles) {
        if (role.superuser) {
          outcome.role_id = role.id;
          outcome.role_name = role.name;
          break;
        }
      }
      return outcome;
    }
    const std::string role_name = !input.role.empty() ? input.role : input.legacy_user;
    if (role_name.empty()) {
      outcome.ok = false;
      outcome.error =
          "the metadata store has no roles; set auth.bootstrap_role and "
          "auth.bootstrap_password_file (or the legacy auth.user and auth.password) for the first "
          "start";
      return outcome;
    }
    std::string password;
    if (!input.password_file.empty()) {
      std::string file_error;
      if (!ReadBootstrapPasswordFile(input.password_file, password, file_error)) {
        outcome.ok = false;
        outcome.error = std::move(file_error);
        return outcome;
      }
    } else if (!input.legacy_password.empty()) {
      password = input.legacy_password;
    }
    if (password.empty() && input.require_password) {
      outcome.ok = false;
      outcome.error =
          "auth.method = \"scram-sha-256\" needs auth.bootstrap_password_file or the legacy "
          "auth.password to create the first role";
      return outcome;
    }
    metadata::RoleInfo role;
    role.name = role_name;
    role.superuser = true;
    role.can_login = true;
    if (!password.empty()) {
      role.password_verifier = ::hyleon::pgwire::GenerateScramVerifier(password);
    }
    const metadata::WriteResult created = store.CreateRole(role);
    if (created != metadata::WriteResult::Changed) {
      outcome.ok = false;
      outcome.error = "could not create the bootstrap role \"" + role_name + "\"";
      return outcome;
    }
    if (role.id == 0) {
      metadata::RoleInfo stored;
      if (!store.GetRole(role_name, stored)) {
        outcome.ok = false;
        outcome.error = "the bootstrap role \"" + role_name + "\" could not be read back";
        return outcome;
      }
      role = std::move(stored);
    }
    (void)store.ClaimUnownedObjects(role.id);
    ::hyleon::pgwire::LogRoleEvent("role_create", "bootstrap", role.name);
    outcome.created = true;
    outcome.role_id = role.id;
    outcome.role_name = role.name;
    return outcome;
  } catch (const std::exception& error) {
    outcome.ok = false;
    outcome.error = "the bootstrap role could not be created: " + std::string(error.what());
    return outcome;
  }
}

FunctionRestore RestoreFunctionLibrary(duckdb::Connection& connection) {
  FunctionRestore restore;
  try {
    const auto result = duckdb::hyleon::functions::library::RestoreRegisteredFunctions(
        duckdb::DatabaseInstance::GetDatabase(*connection.context));
    restore.restored = result.restored;
    restore.disabled = result.disabled;
    restore.changed = result.changed;
    restore.skipped = result.skipped;
  } catch (...) {
    const std::exception_ptr thrown = std::current_exception();
    if (::hyleon::common::failure::IsFatalException(thrown)) {
      std::rethrow_exception(thrown);
    }
    restore.ok = false;
    restore.error = ::hyleon::common::failure::DescribeCaughtException(
                        "the function library could not be restored")
                        .message;
  }
  return restore;
}

SessionCatalog SelectSessionCatalog(const std::string& default_catalog,
                                    const std::vector<metadata::CatalogInfo>& attached) {
  SessionCatalog session;
  if (default_catalog.empty()) {
    return session;
  }
  const bool attached_default = std::any_of(
      attached.begin(), attached.end(),
      [&](const metadata::CatalogInfo& catalog) { return catalog.name == default_catalog; });
  if (attached_default) {
    session.name = default_catalog;
    return session;
  }
  session.error = default_catalog +
                  " is the configured default catalog but the server did not attach it; sessions "
                  "start without a default catalog";
  return session;
}

}
