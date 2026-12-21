// =============================================================================
// libs/svpp_lp/src/lp_expr.cpp — UPF Path Matching, Corruption & Expr Eval
// =============================================================================
//
// Provides shared low-power helpers used across `svpp_lp`:
//   * Process-wide mutex for libtcl & global `sclp_simcontext::instance()`
//   * UPF-to-SystemVerilog hierarchical path and glob matching
//   * 4-state / 2-state deterministic `Logic4` corruption value synthesis
//   * Recursive-descent evaluators for UPF boolean expressions (`BoolExprEval`)
//     and `-supply_expr` predicates (`SupplyExprEval`)
// =============================================================================

/// @file lp_expr.cpp
/// @brief Hierarchical path matchers, `Logic4` corruption generators, and UPF
///        boolean/supply expression evaluators.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

#include "lp_internal.hpp"

namespace svpp::lp::detail {

std::mutex& LpGlobalMutex() {
  static std::mutex mu;
  return mu;
}

[[nodiscard]] Error MakeSafeErrorObj(ErrorCode code, std::string_view prefix,
                                     std::string_view detail) noexcept {
  try {
    std::string msg;
    msg.reserve(prefix.size() + detail.size());
    msg.append(prefix);
    msg.append(detail);
    return Error::Make(code, std::move(msg));
  } catch (...) {
    return Error{.code = code, .message = {}, .loc = SourceLoc::Unknown(), .suggestions = {}};
  }
}

bool PathMatchesPrefix(std::string_view obj_path, std::string_view scope_prefix) noexcept {
  if (scope_prefix.empty()) {
    return false;
  }
  if (obj_path == scope_prefix) {
    return true;
  }
  return obj_path.size() > scope_prefix.size() && obj_path.starts_with(scope_prefix) &&
         (obj_path[scope_prefix.size()] == '.' || obj_path[scope_prefix.size()] == '[');
}

bool SinglePatternMatches(std::string_view sc_path, std::string_view pat) {
  if (pat.find('*') != std::string_view::npos || pat.find('?') != std::string_view::npos) {
    if (sc_lp::upf_design_intent::glob_match(pat, sc_path)) {
      return true;
    }
    const std::string prefix_glob = std::string(pat) + ".*";
    return sc_lp::upf_design_intent::glob_match(prefix_glob, sc_path);
  }
  return PathMatchesPrefix(sc_path, pat);
}

bool UpfPathMatches(std::string_view raw_sv_path, std::string_view raw_upf_path,
                    std::string_view design_top) {
  const std::string sv_norm = sc_lp::upf_design_intent::normalize_path(raw_sv_path);
  const std::string upf_base = sc_lp::upf_design_intent::strip_bit_slice(
      sc_lp::upf_design_intent::normalize_path(raw_upf_path));
  if (sv_norm.empty() || upf_base.empty()) {
    return false;
  }
  if (SinglePatternMatches(sv_norm, upf_base)) {
    return true;
  }
  if (!design_top.empty() && PathMatchesPrefix(upf_base, design_top) &&
      upf_base.size() > design_top.size() + 1u) {
    const std::string_view stripped = std::string_view(upf_base).substr(design_top.size() + 1u);
    if (SinglePatternMatches(sv_norm, stripped)) {
      return true;
    }
  }
  const size_t dot = sv_norm.find('.');
  if (dot != std::string::npos) {
    const std::string_view after_root = std::string_view(sv_norm).substr(dot + 1u);
    if (SinglePatternMatches(after_root, upf_base)) {
      return true;
    }
    if (!design_top.empty() && PathMatchesPrefix(upf_base, design_top) &&
        upf_base.size() > design_top.size() + 1u) {
      const std::string_view stripped = std::string_view(upf_base).substr(design_top.size() + 1u);
      if (SinglePatternMatches(after_root, stripped)) {
        return true;
      }
    }
  }
  return false;
}

Logic4 MakeAllOnes(uint32_t width, bool is_signed) {
  Logic4 out(std::max<uint32_t>(1, width), is_signed);
  for (uint32_t i = 0; i < out.Width(); ++i) {
    out.SetBit(i, Bit4::kOne);
  }
  return out;
}

Logic4 MakeScrambledLogic4(uint32_t width, bool is_signed, uint64_t seed) {
  const uint32_t w = std::max<uint32_t>(1, width);
  const size_t nwords = (w + 31u) / 32u;
  std::vector<uint32_t> val(nwords, 0u);
  std::vector<uint32_t> xz(nwords, 0u);
  uint64_t word = sc_core::sc_power_detail::splitmix64(seed);
  for (size_t i = 0; i < nwords; ++i) {
    if ((i & 1u) == 0u) {
      if (i > 0u) {
        word = sc_core::sc_power_detail::splitmix64(word);
      }
      val[i] = static_cast<uint32_t>(word & 0xFFFF'FFFFULL);
    } else {
      val[i] = static_cast<uint32_t>((word >> 32u) & 0xFFFF'FFFFULL);
    }
  }
  return Logic4::FromPlanes(w, is_signed, std::move(val), std::move(xz));
}

Logic4 ComputeCorruptValue(const Logic4& cur, uint32_t width, bool is_signed, bool four_state,
                           sim::LpCorruptPolicy policy, uint64_t seed) {
  switch (policy) {
    case sim::LpCorruptPolicy::kX:
      if (four_state) {
        return Logic4::AllX(width, is_signed);
      }
      return MakeScrambledLogic4(width, is_signed, seed);
    case sim::LpCorruptPolicy::kFlip: {
      Logic4 flipped = cur.Resize(width, is_signed).BitNot();
      if (!four_state) {
        flipped = flipped.ToTwoState();
      }
      return flipped;
    }
    case sim::LpCorruptPolicy::kScramble:
    case sim::LpCorruptPolicy::kJitter:
      return MakeScrambledLogic4(width, is_signed, seed);
    case sim::LpCorruptPolicy::kZero:
      return Logic4::Zero(width, is_signed);
    case sim::LpCorruptPolicy::kOne:
      return MakeAllOnes(width, is_signed);
  }
  return Logic4::AllX(width, is_signed);
}

sc_lp::corrupt_policy_e ToSclpPolicy(sim::LpCorruptPolicy pol) noexcept {
  switch (pol) {
    case sim::LpCorruptPolicy::kX:
      return sc_lp::corrupt_policy_e::ALL_X;
    case sim::LpCorruptPolicy::kFlip:
      return sc_lp::corrupt_policy_e::FLIP_CURRENT;
    case sim::LpCorruptPolicy::kScramble:
      return sc_lp::corrupt_policy_e::SEEDED_SCRAMBLE;
    case sim::LpCorruptPolicy::kJitter:
      return sc_lp::corrupt_policy_e::CORRUPT_JITTER;
    case sim::LpCorruptPolicy::kZero:
      return sc_lp::corrupt_policy_e::ALL_ZEROS;
    case sim::LpCorruptPolicy::kOne:
      return sc_lp::corrupt_policy_e::ALL_ONES;
  }
  return sc_lp::corrupt_policy_e::ALL_X;
}

sim::LpSimState FromSclpSimstate(sc_lp::simstate_e s) noexcept {
  switch (s) {
    case sc_lp::simstate_e::NORMAL:
      return sim::LpSimState::kNormal;
    case sc_lp::simstate_e::CORRUPT:
      return sim::LpSimState::kCorrupt;
    case sc_lp::simstate_e::CORRUPT_ON_ACTIVITY:
      return sim::LpSimState::kCorruptOnActivity;
    case sc_lp::simstate_e::CORRUPT_STATE_ON_CHANGE:
      return sim::LpSimState::kCorruptStateOnChange;
  }
  return sim::LpSimState::kCorrupt;
}

bool Logic4EqualsExact(const Logic4& a, const Logic4& b) noexcept {
  if (a.Width() != b.Width()) {
    return false;
  }
  const auto av = a.ValWords();
  const auto ax = a.XzWords();
  const auto bv = b.ValWords();
  const auto bx = b.XzWords();
  return av.size() == bv.size() && std::equal(av.begin(), av.end(), bv.begin()) &&
         std::equal(ax.begin(), ax.end(), bx.begin());
}

void BoolExprEval::SkipWs() {
  while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_])) != 0) {
    ++pos_;
  }
}

bool BoolExprEval::ParseOr() {
  bool lhs = ParseXor();
  while (true) {
    SkipWs();
    if (pos_ < src_.size() && src_[pos_] == '|') {
      ++pos_;
      if (pos_ < src_.size() && src_[pos_] == '|') {
        ++pos_;
      }
      const bool rhs = ParseXor();
      lhs = lhs || rhs;
    } else {
      break;
    }
  }
  return lhs;
}

bool BoolExprEval::ParseXor() {
  bool lhs = ParseAnd();
  while (true) {
    SkipWs();
    if (pos_ < src_.size() && src_[pos_] == '^') {
      ++pos_;
      const bool rhs = ParseAnd();
      lhs = (lhs != rhs);
    } else {
      break;
    }
  }
  return lhs;
}

bool BoolExprEval::ParseAnd() {
  bool lhs = ParseEq();
  while (true) {
    SkipWs();
    if (pos_ < src_.size() && src_[pos_] == '&') {
      ++pos_;
      if (pos_ < src_.size() && src_[pos_] == '&') {
        ++pos_;
      }
      const bool rhs = ParseEq();
      lhs = lhs && rhs;
    } else {
      break;
    }
  }
  return lhs;
}

bool BoolExprEval::ParseEq() {
  bool lhs = ParseUnary();
  while (true) {
    SkipWs();
    if (pos_ + 1u < src_.size() && src_[pos_] == '=' && src_[pos_ + 1u] == '=') {
      pos_ += 2u;
      const bool rhs = ParseUnary();
      lhs = (lhs == rhs);
    } else if (pos_ + 1u < src_.size() && src_[pos_] == '!' && src_[pos_ + 1u] == '=') {
      pos_ += 2u;
      const bool rhs = ParseUnary();
      lhs = (lhs != rhs);
    } else {
      break;
    }
  }
  return lhs;
}

bool BoolExprEval::ParseUnary() {
  SkipWs();
  if (pos_ < src_.size() && (src_[pos_] == '!' || src_[pos_] == '~')) {
    ++pos_;
    return !ParseUnary();
  }
  if (pos_ < src_.size() && src_[pos_] == '(') {
    ++pos_;
    const bool v = ParseOr();
    SkipWs();
    if (pos_ < src_.size() && src_[pos_] == ')') {
      ++pos_;
    }
    return v;
  }
  const size_t start = pos_;
  while (pos_ < src_.size() && (std::isalnum(static_cast<unsigned char>(src_[pos_])) != 0 ||
                                src_[pos_] == '_' || src_[pos_] == '.' || src_[pos_] == '/')) {
    ++pos_;
  }
  const std::string tok(src_.substr(start, pos_ - start));
  if (tok == "1" || tok == "true" || tok == "TRUE") {
    return true;
  }
  if (tok == "0" || tok == "false" || tok == "FALSE" || tok.empty()) {
    return false;
  }
  if (const auto it = vars_.find(tok); it != vars_.end()) {
    return it->second;
  }
  const std::string norm = sc_lp::upf_design_intent::normalize_path(tok);
  if (const auto it2 = vars_.find(norm); it2 != vars_.end()) {
    return it2->second;
  }
  return false;
}

bool SupplyExprEval::Eval() {
  SkipWs();
  if (src_.empty()) {
    return true;
  }
  return ParseOr();
}

void SupplyExprEval::SkipWs() {
  while (pos_ < src_.size() &&
         (std::isspace(static_cast<unsigned char>(src_[pos_])) != 0 || src_[pos_] == '`')) {
    ++pos_;
  }
}

std::string SupplyExprEval::ReadIdent() {
  SkipWs();
  const size_t s = pos_;
  while (pos_ < src_.size() && (std::isalnum(static_cast<unsigned char>(src_[pos_])) != 0 ||
                                src_[pos_] == '_' || src_[pos_] == '.' || src_[pos_] == '/')) {
    ++pos_;
  }
  return std::string(src_.substr(s, pos_ - s));
}

bool SupplyExprEval::ParseOr() {
  bool lhs = ParseAnd();
  while (true) {
    SkipWs();
    if (pos_ < src_.size() && src_[pos_] == '|') {
      ++pos_;
      if (pos_ < src_.size() && src_[pos_] == '|') {
        ++pos_;
      }
      const bool rhs = ParseAnd();
      lhs = lhs || rhs;
    } else {
      break;
    }
  }
  return lhs;
}

bool SupplyExprEval::ParseAnd() {
  bool lhs = ParseUnary();
  while (true) {
    SkipWs();
    if (pos_ < src_.size() && src_[pos_] == '&') {
      ++pos_;
      if (pos_ < src_.size() && src_[pos_] == '&') {
        ++pos_;
      }
      const bool rhs = ParseUnary();
      lhs = lhs && rhs;
    } else {
      break;
    }
  }
  return lhs;
}

bool SupplyExprEval::ParseUnary() {
  SkipWs();
  if (pos_ < src_.size() && (src_[pos_] == '!' || src_[pos_] == '~')) {
    ++pos_;
    return !ParseUnary();
  }
  if (pos_ < src_.size() && src_[pos_] == '(') {
    ++pos_;
    const bool v = ParseOr();
    SkipWs();
    if (pos_ < src_.size() && src_[pos_] == ')') {
      ++pos_;
    }
    return v;
  }
  return ParseAtom();
}

bool SupplyExprEval::MatchSupplyRhs(const sc_lp::supply_net_type& actual,
                                    const std::string& lhs_name) {
  SkipWs();
  if (pos_ < src_.size() && src_[pos_] == '{') {
    ++pos_;
    const std::string st_tok = base::ToUpperAscii(ReadIdent());
    sc_lp::supply_state_e exp_st = sc_lp::supply_state_e::OFF;
    if (st_tok == "FULL_ON") {
      exp_st = sc_lp::supply_state_e::FULL_ON;
    } else if (st_tok == "PARTIAL_ON") {
      exp_st = sc_lp::supply_state_e::PARTIAL_ON;
    } else if (st_tok == "UNDETERMINED") {
      exp_st = sc_lp::supply_state_e::UNDETERMINED;
    }
    bool has_volt = false;
    int32_t exp_uv = 0;
    SkipWs();
    if (pos_ < src_.size() && src_[pos_] == ',') {
      ++pos_;
      SkipWs();
    }
    if (pos_ < src_.size() && (std::isdigit(static_cast<unsigned char>(src_[pos_])) != 0 ||
                               src_[pos_] == '.' || src_[pos_] == '+' || src_[pos_] == '-')) {
      const size_t vs = pos_;
      while (pos_ < src_.size() && src_[pos_] != '}' && src_[pos_] != ',' &&
             std::isspace(static_cast<unsigned char>(src_[pos_])) == 0) {
        ++pos_;
      }
      const std::string vstr(src_.substr(vs, pos_ - vs));
      exp_uv = sc_lp::supply_net_type::volts_to_uv(std::strtod(vstr.c_str(), nullptr));
      has_volt = true;
    }
    while (pos_ < src_.size() && src_[pos_] != '}') {
      ++pos_;
    }
    if (pos_ < src_.size() && src_[pos_] == '}') {
      ++pos_;
    }
    if (actual.state != exp_st) {
      return false;
    }
    if (has_volt && exp_st != sc_lp::supply_state_e::OFF) {
      return std::abs(actual.voltage_uv - exp_uv) <= 10'000;
    }
    return true;
  }
  const std::string rhs_tok = ReadIdent();
  const std::string u = base::ToUpperAscii(rhs_tok);
  if (u == "FULL_ON") {
    return actual.state == sc_lp::supply_state_e::FULL_ON;
  }
  if (u == "PARTIAL_ON") {
    return actual.state == sc_lp::supply_state_e::PARTIAL_ON;
  }
  if (u == "OFF") {
    return actual.state == sc_lp::supply_state_e::OFF;
  }
  if (u == "UNDETERMINED") {
    return actual.state == sc_lp::supply_state_e::UNDETERMINED;
  }
  const std::string active_named = st_fn_ ? st_fn_(lhs_name) : std::string{};
  return !active_named.empty() && active_named == rhs_tok;
}

bool SupplyExprEval::ParseAtom() {
  const std::string lhs = ReadIdent();
  if (lhs.empty()) {
    return false;
  }
  const std::string ulhs = base::ToUpperAscii(lhs);
  if (lhs == "1" || ulhs == "TRUE") {
    return true;
  }
  if (lhs == "0" || ulhs == "FALSE") {
    return false;
  }
  SkipWs();
  bool is_neq = false;
  if (pos_ + 1u < src_.size() && src_[pos_] == '=' && src_[pos_ + 1u] == '=') {
    pos_ += 2u;
  } else if (pos_ + 1u < src_.size() && src_[pos_] == '!' && src_[pos_ + 1u] == '=') {
    pos_ += 2u;
    is_neq = true;
  } else {
    const sc_lp::supply_net_type s = sup_fn_(lhs);
    return s.state == sc_lp::supply_state_e::FULL_ON;
  }
  const sc_lp::supply_net_type actual = sup_fn_(lhs);
  const bool eq = MatchSupplyRhs(actual, lhs);
  return is_neq ? !eq : eq;
}

std::string WriteMutJson(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

}  // namespace svpp::lp::detail
