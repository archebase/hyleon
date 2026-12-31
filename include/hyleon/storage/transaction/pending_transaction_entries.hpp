#pragma once

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb/common/common.hpp"

namespace hyleon::storage {

using duckdb::transaction_t;
using duckdb::vector;
using std::lock_guard;
using std::mutex;
using std::unordered_map;

template <class ENTRY>
class PendingTransactionEntries {
public:
  void Record(transaction_t txid, ENTRY entry) {
    lock_guard<mutex> const guard(lock_);
    entries_[txid].push_back(std::move(entry));
  }

  template <class MATCH>
  bool AnyOf(transaction_t txid, MATCH match) const {
    lock_guard<mutex> const guard(lock_);
    auto found = entries_.find(txid);
    if (found == entries_.end()) {
      return false;
    }
    return std::ranges::any_of(found->second, match);
  }

  template <class VISIT>
  auto Visit(transaction_t txid, VISIT visit) const {
    lock_guard<mutex> const guard(lock_);
    auto found = entries_.find(txid);
    static const vector<ENTRY> kNoEntries;
    return visit(found == entries_.end() ? kNoEntries : found->second);
  }

  vector<ENTRY> Take(transaction_t txid) {
    lock_guard<mutex> const guard(lock_);
    auto found = entries_.find(txid);
    if (found == entries_.end()) {
      return {};
    }
    auto taken = std::move(found->second);
    entries_.erase(found);
    return taken;
  }

  void Clear(transaction_t txid) {
    lock_guard<mutex> const guard(lock_);
    entries_.erase(txid);
  }

private:
  mutable mutex lock_;
  unordered_map<transaction_t, vector<ENTRY>> entries_;
};

}
