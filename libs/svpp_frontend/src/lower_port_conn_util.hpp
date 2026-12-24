/**
 * @file lower_port_conn_util.hpp
 * @brief Shared port-connection map builder for `svpp_frontend` (`lower_scope.cpp` and
 *        `lower_behavior.cpp`).
 */
#pragma once

#include <cstddef>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"

namespace svpp::frontend::detail {

/// @brief Builds the effective `port_name -> actual_expr` map for a module, interface, or checker
///        instance, honoring explicit unconnected `.port()` and empty positional `, ,` entries
///        even when combined with `.*` in either order (IEEE 1800-2023 §23.3.2).
///
/// A mapped value of `nullptr` represents an implicit named (`.port`) or wildcard (`.*`)
/// connection to a same-named signal in the enclosing scope. Explicitly unconnected ports
/// (`.port()` or empty positional slots) are omitted from the returned map and excluded from `.*`.
[[nodiscard]] inline std::unordered_map<std::string, const lang::Expr*> BuildPortConnMap(
    const lang::ModuleInstDecl& iast, const std::vector<lang::ElaboratedSignal>& ports) {
  std::unordered_map<std::string, const lang::Expr*> result;
  std::unordered_set<std::string> explicitly_unconnected;
  bool has_wildcard = false;
  size_t pos_idx = 0;

  // Pass 1: Explicit named and positional connections (tracking `pos_idx` separately from `.*`).
  for (const lang::NamedConn& nc : iast.port_conns) {
    if (nc.is_wildcard) {
      has_wildcard = true;
      continue;
    }
    std::string pname;
    if (!nc.port_name.empty()) {
      pname = nc.port_name;
    } else {
      if (pos_idx < ports.size()) {
        pname = ports[pos_idx].name;
      }
      ++pos_idx;
    }
    if (pname.empty()) {
      continue;
    }
    if (nc.is_unconnected || (nc.port_name.empty() && nc.expr == nullptr)) {
      explicitly_unconnected.insert(pname);
      result.erase(pname);
    } else {
      explicitly_unconnected.erase(pname);
      result.insert_or_assign(std::move(pname), nc.expr.get());
    }
  }

  // Pass 2: Wildcard `.*` connects any remaining port not explicitly connected or unconnected.
  if (has_wildcard) {
    for (const lang::ElaboratedSignal& p : ports) {
      if (!explicitly_unconnected.contains(p.name) && !result.contains(p.name)) {
        result.emplace(p.name, nullptr);
      }
    }
  }

  return result;
}

}  // namespace svpp::frontend::detail
