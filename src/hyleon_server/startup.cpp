#include "hyleon_server/startup.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iterator>
#include <utility>
#include <vector>

#include "metadata/metadata_store.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/scram.hpp"
#include "pgwire/security_observability.hpp"

namespace hyleon::server {
namespace {

[[nodiscard]] FunctionRestore ReadFunctionRestore(duckdb::QueryResult& result) {
  FunctionRestore restore;
  if (result.HasError()) {
    restore.ok = false;
    restore.error = hyleon::pgwire::DescribeFailure(result.GetErrorObject()).message;
    return restore;
  }
  const auto chunk = result.Fetch();
  if (!chunk || chunk->size() == 0) {
    restore.ok = false;
    restore.error = "the function library restore query returned no row";
    return restore;
  }
  const auto count = [&](duckdb::idx_t column) {
    return static_cast<duckdb::idx_t>(chunk->GetValue(column, 0).GetValue<int64_t>());
  };
  restore.restored = count(0);
  restore.disabled = count(1);
  restore.changed = count(2);
  restore.skipped = count(3);
  return restore;
}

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
    if (hyleon::pgwire::IsFatalException(thrown)) {
      std::rethrow_exception(thrown);
    }
    registry.ok = false;
    registry.error =
        hyleon::pgwire::DescribeCaughtException("metadata tables could not be read").message;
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
      role.password_verifier = pgwire::GenerateScramVerifier(password);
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
    hyleon::pgwire::LogRoleEvent("role_create", "bootstrap", role.name);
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
  auto result = connection.Query(
      "SELECT restored, disabled, changed, skipped FROM __hyleon_restore_functions()");
  if (!result) {
    FunctionRestore restore;
    restore.ok = false;
    restore.error = hyleon::pgwire::DescribeFailure(result.get()).message;
    return restore;
  }
  return ReadFunctionRestore(*result);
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
