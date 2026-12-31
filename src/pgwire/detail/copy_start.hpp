#pragma once

#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/session.hpp"

#include <string_view>
#include <utility>

namespace hyleon::pgwire {

template <class OnRejected, class OnParsed>
Session::CopyOutcome ParseAndStartCopy(std::string_view sql, OnRejected&& on_rejected,
                                       OnParsed&& on_parsed) {
  CopyRequest statement;
  CopyError error;
  const CopyParseOutcome outcome = ParseCopyStatement(sql, statement, error);
  if (outcome == CopyParseOutcome::NotCopy) {
    return Session::CopyOutcome::NotCopy;
  }
  if (outcome == CopyParseOutcome::Rejected) {
    std::forward<OnRejected>(on_rejected)(error);
    return Session::CopyOutcome::Failed;
  }
  return std::forward<OnParsed>(on_parsed)(statement);
}

}
