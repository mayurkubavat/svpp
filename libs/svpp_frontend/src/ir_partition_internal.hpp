/// @file ir_partition_internal.hpp
/// @brief Private raw SystemVerilog tokenizer and AST scan helpers shared across
///        `ir_partition_stub.cpp`, `ir_partition_elig.cpp`, and `ir_partition_elig_ast.cpp`.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "sv/syntax/ast.hpp"

namespace svpp::frontend::ir_part_detail {

struct RawTok {
  enum class Kind : uint8_t { kIdent, kDirective, kSymbol, kOther };
  Kind kind = Kind::kOther;
  std::string_view text;
  size_t start = 0u;
  size_t end = 0u;
};

struct ModuleAstScanState {
  std::unordered_set<std::string> local_decls;
  std::unordered_set<std::string> local_subprograms;
  std::unordered_set<std::string> imported_pkgs;
  std::unordered_set<std::string> const_eval_pkgs;
  std::unordered_set<std::string> comb_called_local_subs;
  std::unordered_map<std::string, std::unordered_set<std::string>> sub_pkg_calls;
  std::unordered_map<std::string, std::unordered_set<std::string>> sub_local_calls;
  std::string active_subprogram;
  bool saw_upward_xmr = false;
  bool saw_defparam = false;
  bool saw_bind = false;
};

[[nodiscard]] std::vector<RawTok> LexSourceRaw(std::string_view src);
[[nodiscard]] size_t SkipBalancedRaw(std::span<const RawTok> toks, size_t idx,
                                     std::string_view open, std::string_view close) noexcept;
[[nodiscard]] size_t SkipToStmtSemiRaw(std::span<const RawTok> toks, size_t idx) noexcept;
[[nodiscard]] bool IsPortTypeDeclKw(std::string_view t) noexcept;

void ScanModuleAstForPartition(const sv::syntax::ModuleDecl& mod,
                               std::span<const sv::syntax::ModuleItem> unit_items,
                               ModuleAstScanState& st);

}  // namespace svpp::frontend::ir_part_detail
