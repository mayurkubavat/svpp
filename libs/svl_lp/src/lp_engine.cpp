// =============================================================================
// libs/svl_lp/src/lp_engine.cpp — Accellera systemc-lp UPF 3.1 Adapter
// =============================================================================
//
// Compiles with `-fexceptions -frtti` and `SC_CPLUSPLUS=201703L`.
// All exceptions (`std::exception`, `std::string`, `const char*`, `...`) are
// caught at the `noexcept` `sim::PowerIntentEngine` boundary and converted into
// `svl::Error` / `svl::Status`.
//
// IEEE 1801 (UPF 3.1) Runtime Architecture:
//   1. UPF Loading: `sc_lp::sclp_tcl_loader::load_file` / `load_string`
//      (serialized behind `LpTclMutex()` for TSan safety).
//   2. SV Binding: Every packed SV signal maps onto `sc_lp::external_var_ops`
//      and every unpacked SV array maps onto `sc_lp::memory_array_ops` over
//      `svl::StateBuffer`.
//   3. Native 4-State Semantics:
//        * `--lp-corrupt=x` injects true IEEE 1801 4-state `X` (`Logic4::AllX`)
//          on 4-state SV signals alongside `flip|scramble|jitter|zero|one`.
//        * Isolation clamping (`0|1|z|latch`) uses `StateBuffer::Force`/`Release`
//          so the underlying driven value plane stays orthogonal and immediately
//          resurfaces upon isolation release.
//        * Retention saves/restores full 4-state `Logic4` vectors and checks
//          edge/level triggers, save/restore/retention conditions, brownout,
//          simultaneous save+restore, and restore-without-save hazards.
//   4. Unified Co-Sim Mode (`use_global_simcontext = true`):
//        * Registers SV `external_var_ops` & `memory_array_ops` directly with
//          `sc_lp::sclp_simcontext::instance()` so a single `.upf` governs SV
//          RTL, SystemC `sc_power_policy_if`, UVM-SystemC RAL, TLM-2.0 DMI,
//          FC4SC PST covergroups, and CRAVE stimulus in lockstep.
// =============================================================================

#include "svl/lp/lp_engine.hpp"

#include <fmt/format.h>
#include <sysc/kernel/sc_power_policy_if.h>
#include <sysc_lp/datatypes/sclp_corrupt_policy.h>
#include <sysc_lp/datatypes/sclp_supply_types.h>
#include <sysc_lp/kernel/sclp_simcontext.h>
#include <sysc_lp/supply/sclp_upf_pkg.h>
#include <sysc_lp/upf/sclp_tcl_loader.h>
#include <sysc_lp/upf/sclp_upf_ir.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Weak default-visibility `sc_main` fallback for non-SystemC binaries that link
// `svl_lp` (and transitively `libsystemc.dylib` via `SystemCLP::systemc-lp`).
// Coalesces cleanly with `svl_crave`'s weak stub and is overridden by any real
// SystemC executable defining a strong `sc_main`.
extern "C" __attribute__((weak, visibility("default"))) int sc_main(int /*argc*/, char** /*argv*/) {
  return 0;
}

namespace svl::lp {

namespace {

/// Process-wide mutex serializing libtcl interpreter creation inside
/// `sc_lp::sclp_tcl_loader` and any access to global `sclp_simcontext::instance()`.
std::mutex& LpGlobalMutex() {
  static std::mutex mu;
  return mu;
}

[[nodiscard]] Error MakeSafeErrorObj(ErrorCode code, std::string_view prefix,
                                     std::string_view detail = {}) noexcept {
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

[[nodiscard]] constexpr sc_lp::supply_net_type MakeSupplyNet(sc_lp::supply_state_e st,
                                                             int32_t uv) noexcept {
  return sc_lp::supply_net_type{.state = st, .voltage_uv = uv};
}

std::string ToLowerCopy(std::string_view sv) {
  std::string out(sv);
  std::ranges::transform(out, out.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string ToUpperCopy(std::string_view sv) {
  std::string out(sv);
  std::ranges::transform(out, out.begin(),
                         [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

uint64_t Fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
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
  return sc_lp::corrupt_policy_e::FLIP_CURRENT;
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

// =============================================================================
// UPF Boolean & Supply Expression Parsers (mirroring IEEE 1801 & systemc-lp)
// =============================================================================

class BoolExprEval {
 public:
  BoolExprEval(std::string_view expr, const std::unordered_map<std::string, bool>& vars)
      : src_(expr), vars_(vars) {}

  bool Eval() { return ParseOr(); }

 private:
  std::string_view src_;
  size_t pos_ = 0;
  const std::unordered_map<std::string, bool>& vars_;

  void SkipWs() {
    while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_])) != 0) {
      ++pos_;
    }
  }

  bool ParseOr() {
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

  bool ParseXor() {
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

  bool ParseAnd() {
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

  bool ParseEq() {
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

  bool ParseUnary() {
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
};

class SupplyExprEval {
 public:
  using SupplyLookupFn = std::function<sc_lp::supply_net_type(const std::string&)>;
  using StateLookupFn = std::function<std::string(const std::string&)>;

  SupplyExprEval(std::string_view expr, SupplyLookupFn sup_fn, StateLookupFn st_fn)
      : src_(expr), sup_fn_(std::move(sup_fn)), st_fn_(std::move(st_fn)) {}

  bool Eval() {
    SkipWs();
    if (src_.empty()) {
      return true;
    }
    return ParseOr();
  }

 private:
  std::string_view src_;
  size_t pos_ = 0;
  SupplyLookupFn sup_fn_;
  StateLookupFn st_fn_;

  void SkipWs() {
    while (pos_ < src_.size() &&
           (std::isspace(static_cast<unsigned char>(src_[pos_])) != 0 || src_[pos_] == '`')) {
      ++pos_;
    }
  }

  std::string ReadIdent() {
    SkipWs();
    const size_t s = pos_;
    while (pos_ < src_.size() && (std::isalnum(static_cast<unsigned char>(src_[pos_])) != 0 ||
                                  src_[pos_] == '_' || src_[pos_] == '.' || src_[pos_] == '/')) {
      ++pos_;
    }
    return std::string(src_.substr(s, pos_ - s));
  }

  bool ParseOr() {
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

  bool ParseAnd() {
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

  bool ParseUnary() {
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

  bool MatchSupplyRhs(const sc_lp::supply_net_type& actual, const std::string& lhs_name) {
    SkipWs();
    if (pos_ < src_.size() && src_[pos_] == '{') {
      ++pos_;
      const std::string st_tok = ToUpperCopy(ReadIdent());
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
        const size_t vs = pos_;
        while (pos_ < src_.size() && src_[pos_] != '}' && src_[pos_] != ',') {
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
    const std::string u = ToUpperCopy(rhs_tok);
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

  bool ParseAtom() {
    const std::string lhs = ReadIdent();
    if (lhs.empty()) {
      return false;
    }
    const std::string ulhs = ToUpperCopy(lhs);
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
};

std::string WriteMutJson(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

// =============================================================================
// Concrete Leaf Adapter: `SvlLpEngine`
// =============================================================================

class SvlLpEngine final : public sim::PowerIntentEngine {
 public:
  explicit SvlLpEngine(sim::LpOptions options) : options_(std::move(options)) {}

  std::string_view BackendName() const noexcept override { return "systemc-lp:upf3.1"; }

  Status OnElaborate(const ir::SimDesign& design, StateBuffer& state) noexcept override {
    return GuardStatus([&]() -> Status { return OnElaborateImpl(design, state); });
  }

  Status OnPostDelta(uint64_t time, uint32_t delta, StateBuffer& state,
                     std::vector<SignalId>& changed_signals) noexcept override {
    return GuardStatus(
        [&]() -> Status { return OnPostDeltaImpl(time, delta, state, changed_signals); });
  }

  Status OnPreTimestep(uint64_t time, StateBuffer& state,
                       std::vector<SignalId>& changed_signals) noexcept override {
    return GuardStatus([&]() -> Status { return OnPreTimestepImpl(time, state, changed_signals); });
  }

  Status OnPostStop(StateBuffer& state) noexcept override {
    return GuardStatus([&]() -> Status { return OnPostStopImpl(state); });
  }

  sim::LpSimState QueryDomainSimstate(std::string_view domain) const noexcept override {
    try {
      if (options_.use_global_simcontext) {
        std::scoped_lock<std::mutex> lock(LpGlobalMutex());
        return FromSclpSimstate(sc_lp::sclp_simcontext::instance().get_domain_simstate(domain));
      }
      const auto it = domains_.find(std::string(domain));
      return (it != domains_.end()) ? FromSclpSimstate(it->second.simstate)
                                    : sim::LpSimState::kNormal;
    } catch (...) {
      return sim::LpSimState::kNormal;
    }
  }

  std::string QueryActivePst(std::string_view pst) const noexcept override {
    try {
      if (options_.use_global_simcontext) {
        std::scoped_lock<std::mutex> lock(LpGlobalMutex());
        return sc_lp::sclp_simcontext::instance().get_active_pst_state(pst);
      }
      if (!enabled_) {
        return "DISABLED";
      }
      if (!psts_.empty()) {
        if (pst.empty()) {
          return psts_.begin()->second.active_state;
        }
        if (const auto it = psts_.find(std::string(pst)); it != psts_.end()) {
          return it->second.active_state;
        }
      }
      if (!pst.empty()) {
        if (const auto dit = domains_.find(std::string(pst)); dit != domains_.end()) {
          return dit->second.active_power_state;
        }
      }
      return "DISABLED";
    } catch (...) {
      return {};
    }
  }

  std::optional<std::string> DomainForSignal(std::string_view hier_path) const noexcept override {
    try {
      std::string dom = FindDomainForPath(hier_path);
      if (dom.empty()) {
        return std::nullopt;
      }
      return dom;
    } catch (...) {
      return std::nullopt;
    }
  }

  sim::PowerSummaryReport Summary() const noexcept override {
    try {
      return BuildSummaryImpl();
    } catch (...) {
      return sim::PowerSummaryReport{};
    }
  }

  std::vector<sim::PowerDomainEvent> DrainPendingEvents() noexcept override {
    std::vector<sim::PowerDomainEvent> out;
    out.swap(pending_events_);
    return out;
  }

  std::vector<sim::PstTransitionEvent> DrainPendingPstTransitions() noexcept override {
    std::vector<sim::PstTransitionEvent> out;
    out.swap(pending_pst_transitions_);
    return out;
  }

  bool SupplyOn(std::string_view net_or_port, double voltage_v) noexcept override {
    return SetSupplyImpl(net_or_port, sc_lp::supply_state_e::FULL_ON,
                         sc_lp::supply_net_type::volts_to_uv(voltage_v));
  }

  bool SupplyOff(std::string_view net_or_port) noexcept override {
    return SetSupplyImpl(net_or_port, sc_lp::supply_state_e::OFF, 0);
  }

  bool SupplyPartialOn(std::string_view net_or_port, double voltage_v) noexcept override {
    return SetSupplyImpl(net_or_port, sc_lp::supply_state_e::PARTIAL_ON,
                         sc_lp::supply_net_type::volts_to_uv(voltage_v));
  }

  int GetSupplyState(std::string_view net_or_port) const noexcept override {
    try {
      return static_cast<int>(GetSupplyImpl(net_or_port).state);
    } catch (...) {
      return static_cast<int>(sc_lp::supply_state_e::UNDETERMINED);
    }
  }

  double GetSupplyVoltage(std::string_view net_or_port) const noexcept override {
    try {
      return GetSupplyImpl(net_or_port).voltage_v();
    } catch (...) {
      return 0.0;
    }
  }

  int GetDomainSimstateInt(std::string_view domain) const noexcept override {
    return static_cast<int>(QueryDomainSimstate(domain));
  }

 private:
  struct BoundSignal {
    SignalId id = SignalId::Invalid();
    std::string hier_path;
    uint32_t width = 1;
    bool is_signed = false;
    bool four_state = true;
    bool is_sequential = false;
    bool is_input_port = false;
    std::string domain;
    std::string sink_domain;
    bool is_boundary = false;
    bool is_retained = false;
    bool has_iso_rule = false;
    bool no_isolation = false;
    bool simstate_enabled = true;
    sc_lp::corruption_control_e corrupt_control = sc_lp::corruption_control_e::ALL;
    std::shared_ptr<Logic4> retained_shadow;
    std::optional<Logic4> last_corrupted_val;
    sc_lp::external_var_ops ops;
  };

  struct BoundMemory {
    ArrayId id = ArrayId::Invalid();
    std::string hier_path;
    uint32_t elem_width = 1;
    uint32_t elem_count = 0;
    bool elem_signed = false;
    bool elem_four_state = true;
    std::string periph_domain;
    std::string array_net;
    bool in_retention = false;
    bool array_was_off = false;
    std::shared_ptr<std::vector<Logic4>> snapshot_words;
    sc_lp::memory_array_ops ops;
  };

  struct RuntimeDomain {
    std::string name;
    std::string primary_supply_set;
    std::string primary_power_net;
    std::string primary_ground_net;
    std::string controlling_switch;
    std::string active_power_state;
    std::string prev_active_power_state;
    sc_lp::simstate_e simstate = sc_lp::simstate_e::NORMAL;
    uint64_t collapse_epoch = 0;
    uint64_t jitter_step = 0;
    bool retention_valid = false;
    bool awaiting_restore = false;
    bool restored_ok = false;
    bool iso_asserted = false;
    bool has_iso_strategy = false;
    bool has_ret_strategy = false;
    bool simstate_behavior_enabled = true;
    sc_lp::corruption_control_e corrupt_control = sc_lp::corruption_control_e::ALL;
  };

  struct BoundAck {
    std::string port_name;
    double delay_ns = 0.0;
    SignalId ack_sig = SignalId::Invalid();
    bool initialized = false;
    bool target_high = false;
    bool actual_high = false;
    bool pending_rise = false;
    uint64_t rise_ready_time = 0;
  };

  struct BoundSwitch {
    sc_lp::upf_power_switch_def def;
    std::vector<std::pair<std::string, SignalId>> ctrls;
    std::vector<BoundAck> acks;
    bool fault_latched = false;
  };

  struct BoundIso {
    sc_lp::upf_isolation_def def;
    std::string domain;
    SignalId ctrl_sig = SignalId::Invalid();
    bool last_active = false;
    std::vector<SignalId> target_signals;
    std::unordered_map<uint32_t, Logic4> latched_values;
  };

  struct BoundRet {
    sc_lp::upf_retention_def def;
    std::string domain;
    SignalId save_sig = SignalId::Invalid();
    SignalId restore_sig = SignalId::Invalid();
    std::vector<std::pair<std::string, SignalId>> cond_vars;
    bool prev_save = false;
    bool prev_restore = false;
    bool initialized = false;
    bool save_level_holding = false;
    bool sim_sr_hazard_fired = false;
    bool brownout_hazard_fired = false;
    bool ret_cond_hazard_fired = false;
    std::vector<size_t> bound_sig_indices;
  };

  struct RuntimePst {
    std::string name;
    std::string active_state;
    std::string prev_active_state;
    bool is_legal = true;
    std::vector<std::string> legal_states;
    std::set<std::string> hit_states;
    std::set<std::string> hit_transitions;
  };

  template <typename Fn>
  static Status GuardStatus(Fn&& fn) noexcept {
    try {
      return fn();
    } catch (const std::exception& e) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kRuntime, "systemc-lp exception: ", e.what()));
    } catch (const std::string& s) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kRuntime, "systemc-lp exception: ", s));
    } catch (const char* s) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kRuntime, "systemc-lp exception: ", s != nullptr ? s : ""));
    } catch (...) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kRuntime, "systemc-lp threw an unknown exception"));
    }
  }

  std::string FindDomainForPath(std::string_view hier_path) const {
    std::string best_dom;
    size_t best_len = 0;
    for (const auto& [dname, ddef] : intent_.domains) {
      if (ddef.include_scope) {
        const std::string sc = ddef.scope.empty() ? intent_.design_top : ddef.scope;
        if (sc.empty() || UpfPathMatches(hier_path, sc, intent_.design_top)) {
          const size_t l = sc.size();
          if (l > best_len || best_dom.empty()) {
            best_len = l;
            best_dom = dname;
          }
        }
      }
      for (const std::string& el : ddef.elements) {
        if (UpfPathMatches(hier_path, el, intent_.design_top)) {
          if (el.size() + 10u > best_len) {
            best_len = el.size() + 10u;
            best_dom = dname;
          }
        }
      }
    }
    return best_dom;
  }

  bool IsElementRetained(std::string_view hier_path, std::string* domain_out = nullptr) const {
    const std::string dom = FindDomainForPath(hier_path);
    if (domain_out != nullptr) {
      *domain_out = dom;
    }
    if (dom.empty()) {
      return false;
    }
    for (const auto& [rname, rdef] : intent_.retentions) {
      (void)rname;
      if (rdef.domain != dom) {
        continue;
      }
      std::vector<std::string> elems;
      std::vector<std::string> excls;
      intent_.expand_retention_strategy(rdef, elems, excls);
      bool excluded = false;
      for (const std::string& ex : excls) {
        if (UpfPathMatches(hier_path, ex, intent_.design_top)) {
          excluded = true;
          break;
        }
      }
      if (excluded) {
        continue;
      }
      if (elems.empty()) {
        return true;
      }
      for (const std::string& el : elems) {
        if (UpfPathMatches(hier_path, el, intent_.design_top)) {
          return true;
        }
      }
    }
    return false;
  }

  SignalId FindSvSignal(std::string_view raw_path) const {
    if (raw_path.empty()) {
      return SignalId::Invalid();
    }
    for (const BoundSignal& bs : bound_signals_) {
      if (UpfPathMatches(bs.hier_path, raw_path, intent_.design_top)) {
        return bs.id;
      }
    }
    return SignalId::Invalid();
  }

  bool ReadBoolSignal(SignalId sig, const StateBuffer& state) const {
    if (!sig.IsValid()) {
      return false;
    }
    const auto v = state.ReadEffective(sig);
    return v.has_value() && v->IsKnown() && v->IsTrue();
  }

  void RecordChanged(SignalId sig, std::vector<SignalId>& out) const {
    if (!sig.IsValid()) {
      return;
    }
    if (std::ranges::find(out, sig) == out.end()) {
      out.push_back(sig);
    }
  }

  void EmitEvent(sim::PowerDomainEvent ev) {
    all_events_.push_back(ev);
    pending_events_.push_back(std::move(ev));
  }

  void EmitPstTransition(sim::PstTransitionEvent ev) {
    all_pst_transitions_.push_back(ev);
    pending_pst_transitions_.push_back(std::move(ev));
  }

  sc_lp::supply_net_type GetSupplyImpl(std::string_view net_or_port) const {
    if (options_.use_global_simcontext) {
      std::scoped_lock<std::mutex> lock(LpGlobalMutex());
      return sc_lp::sclp_simcontext::instance().get_supply(net_or_port);
    }
    if (!enabled_) {
      return MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 1'000'000);
    }
    if (const auto it = net_values_.find(std::string(net_or_port)); it != net_values_.end()) {
      return it->second;
    }
    const std::string norm =
        sc_lp::upf_design_intent::normalize_path(net_or_port, intent_.design_top);
    if (const auto it2 = net_values_.find(norm); it2 != net_values_.end()) {
      return it2->second;
    }
    return MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
  }

  bool SetSupplyImpl(std::string_view net_or_port, sc_lp::supply_state_e st,
                     int32_t voltage_uv) noexcept {
    try {
      if (options_.use_global_simcontext) {
        std::scoped_lock<std::mutex> lock(LpGlobalMutex());
        return sc_lp::sclp_simcontext::instance().set_supply(net_or_port, st, voltage_uv);
      }
      if (!enabled_ && intent_.empty()) {
        return true;
      }
      const std::string key(net_or_port);
      const sc_lp::supply_net_type val =
          MakeSupplyNet(st, (st == sc_lp::supply_state_e::OFF) ? 0 : voltage_uv);
      net_values_[key] = val;
      for (const auto& conn : intent_.connections) {
        bool matches_port = false;
        for (const std::string& p : conn.port_names) {
          if (p == key || sc_lp::upf_design_intent::normalize_path(p, intent_.design_top) == key) {
            matches_port = true;
            break;
          }
        }
        if (conn.net_name == key || matches_port) {
          net_values_[conn.net_name] = val;
          for (const std::string& p : conn.port_names) {
            net_values_[p] = val;
          }
        }
      }
      return true;
    } catch (...) {
      return false;
    }
  }

  Status LoadUpfIntent() {
    intent_.clear();
    std::string err;
    bool loaded = false;
    {
      std::scoped_lock<std::mutex> lock(LpGlobalMutex());
      if (options_.use_global_simcontext) {
        auto& gctx = sc_lp::sclp_simcontext::instance();
        if (!options_.upf_path.empty()) {
          if (!gctx.is_enabled()) {
            loaded = gctx.load_upf_file(options_.upf_path.string());
          } else {
            loaded = true;
          }
          upf_source_ = options_.upf_path.string();
        } else if (!options_.upf_inline.empty()) {
          if (!gctx.is_enabled()) {
            loaded = gctx.load_upf_string(options_.upf_inline);
          } else {
            loaded = true;
          }
          upf_source_ = "<inline-upf>";
        } else {
          loaded = gctx.is_enabled();
          upf_source_ = "<global-sclp>";
        }
        if (loaded) {
          intent_ = gctx.intent();
        }
      } else {
        if (!options_.upf_path.empty()) {
          upf_source_ = options_.upf_path.string();
          loaded = sc_lp::sclp_tcl_loader::load_file(options_.upf_path.string(), intent_, &err);
        } else if (!options_.upf_inline.empty()) {
          upf_source_ = "<inline-upf>";
          loaded = sc_lp::sclp_tcl_loader::load_string(options_.upf_inline, intent_, &err);
        } else {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption, "PowerIntentEngine requires --upf <file> or inline UPF"));
        }
      }
    }
    if (!loaded) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("failed to load UPF '{}': {}", upf_source_,
                                  err.empty() ? "invalid UPF script or missing file" : err)));
    }
    enabled_ = !intent_.empty();
    return OkStatus();
  }

  Status OnElaborateImpl(const ir::SimDesign& design, StateBuffer& state) {
    SVL_RETURN_IF_ERROR(LoadUpfIntent());
    if (!enabled_) {
      return OkStatus();
    }

    live_state_ = &state;
    active_changed_ = nullptr;
    domains_.clear();
    psts_.clear();
    net_values_.clear();
    active_ss_states_.clear();
    prev_ss_states_.clear();
    active_group_states_.clear();
    prev_group_states_.clear();
    bound_signals_.clear();
    bound_memories_.clear();
    switches_.clear();
    isolations_.clear();
    retentions_.clear();
    lint_findings_.clear();
    all_events_.clear();
    pending_events_.clear();
    all_pst_transitions_.clear();
    pending_pst_transitions_.clear();

    // 1. Seed initial supply states from `add_port_state` & supply nets.
    for (const auto& [pname, pdef] : intent_.supply_ports) {
      if (pdef.is_output || net_values_.contains(pname)) {
        continue;
      }
      if (!pdef.default_on_state.empty() && pdef.states.contains(pdef.default_on_state)) {
        SetSupplyImpl(pname, sc_lp::supply_state_e::FULL_ON,
                      pdef.states.at(pdef.default_on_state).nom_voltage_uv);
        continue;
      }
      for (const auto& [sname, sdef] : pdef.states) {
        (void)sname;
        if (sdef.state == sc_lp::supply_state_e::FULL_ON) {
          SetSupplyImpl(pname, sc_lp::supply_state_e::FULL_ON, sdef.nom_voltage_uv);
          break;
        }
      }
    }
    for (const auto& [nname, ndef] : intent_.supply_nets) {
      (void)ndef;
      if (!net_values_.contains(nname)) {
        const std::string low = ToLowerCopy(nname);
        if (low.find("vss") != std::string::npos || low.find("gnd") != std::string::npos) {
          net_values_[nname] = MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 0);
        } else {
          net_values_[nname] = MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 1'000'000);
        }
      }
    }

    // 2. Build runtime domains & link primary power/ground nets and controlling switches.
    for (const auto& [dname, ddef] : intent_.domains) {
      RuntimeDomain rdom;
      rdom.name = dname;
      rdom.primary_supply_set = ddef.primary_supply_set;
      rdom.primary_power_net = ddef.primary_power_net;
      rdom.primary_ground_net = ddef.primary_ground_net;
      if (!ddef.primary_supply_set.empty()) {
        if (const auto sit = intent_.supply_sets.find(ddef.primary_supply_set);
            sit != intent_.supply_sets.end()) {
          if (!sit->second.power_net.empty()) {
            rdom.primary_power_net = sit->second.power_net;
          }
          if (!sit->second.ground_net.empty()) {
            rdom.primary_ground_net = sit->second.ground_net;
          }
        }
      }
      for (const auto& [sw_name, sw_def] : intent_.power_switches) {
        if (sw_def.domain == dname ||
            (!rdom.primary_power_net.empty() &&
             sw_def.output_supply_port.second == rdom.primary_power_net)) {
          rdom.controlling_switch = sw_name;
          break;
        }
      }
      domains_.emplace(dname, std::move(rdom));
    }

    // 3. Classify SV signals as sequential vs combinational and detect cross-domain boundaries.
    std::vector<bool> is_seq(design.signals.size(), false);
    std::vector<std::unordered_set<std::string>> reader_domains(design.signals.size());

    for (const ir::SimProcess& proc : design.processes) {
      const bool proc_seq =
          (proc.kind == ir::SimProcessKind::kAlwaysFf) ||
          (proc.kind == ir::SimProcessKind::kAlways &&
           std::ranges::any_of(proc.sensitivity, [](const auto& s) {
             return s.edge == ir::IrEdge::kPosedge || s.edge == ir::IrEdge::kNegedge;
           }));
      std::string proc_dom;
      if (proc.scope.IsValid() && proc.scope.Index() < design.scopes.size()) {
        proc_dom = FindDomainForPath(design.scopes[proc.scope.Index()].full_path);
      }
      for (SignalId w : proc.write_signals) {
        if (w.IsValid() && w.Index() < design.signals.size() && proc_seq) {
          is_seq[w.Index()] = true;
        }
      }
      for (SignalId r : proc.read_signals) {
        if (r.IsValid() && r.Index() < design.signals.size() && !proc_dom.empty()) {
          reader_domains[r.Index()].insert(proc_dom);
        }
      }
    }

    // 4. Bind every packed SV signal onto `sc_lp::external_var_ops`.
    bound_signals_.reserve(design.signals.size());
    for (const ir::SimSignal& sig : design.signals) {
      BoundSignal bs;
      bs.id = sig.id;
      bs.hier_path = sig.full_path;
      bs.width = sig.width;
      bs.is_signed = sig.is_signed;
      bs.four_state = sig.four_state;
      bs.is_sequential = (sig.id.Index() < is_seq.size()) && is_seq[sig.id.Index()];
      bs.domain = FindDomainForPath(sig.full_path);
      bs.is_input_port = sig.is_input_port;
      bs.is_retained = IsElementRetained(sig.full_path);
      bs.retained_shadow = std::make_shared<Logic4>(
          state.ReadDriven(sig.id).value_or(Logic4::Zero(sig.width, sig.is_signed)));

      // Determine cross-domain sink if a process in another power domain reads this signal.
      if (!bs.domain.empty() && sig.id.Index() < reader_domains.size()) {
        for (const std::string& rdom : reader_domains[sig.id.Index()]) {
          if (rdom != bs.domain) {
            bs.sink_domain = rdom;
            bs.is_boundary = true;
            break;
          }
        }
      }

      const SignalId sid = bs.id;
      const uint32_t w = bs.width;
      const bool sg = bs.is_signed;
      const bool fs = bs.four_state;
      auto shadow = bs.retained_shadow;

      bs.ops.hier_path = bs.hier_path;
      bs.ops.is_sequential = bs.is_sequential;
      bs.ops.read_bool_fn = [this, sid]() -> bool {
        if (live_state_ == nullptr) {
          return false;
        }
        const auto v = live_state_->ReadEffective(sid);
        return v.has_value() && v->IsKnown() && v->IsTrue();
      };
      bs.ops.write_bool_fn = [this, sid, w, sg](bool v) {
        if (live_state_ == nullptr) {
          return;
        }
        const auto res = live_state_->Deposit(sid, Logic4::FromU64(w, v ? 1u : 0u, sg));
        if (res.has_value() && *res && active_changed_ != nullptr) {
          RecordChanged(sid, *active_changed_);
        }
      };
      bs.ops.save_fn = [this, sid, shadow]() {
        if (live_state_ == nullptr) {
          return;
        }
        if (const auto v = live_state_->ReadDriven(sid); v.has_value()) {
          *shadow = *v;
        }
      };
      bs.ops.restore_fn = [this, sid, shadow]() {
        if (live_state_ == nullptr) {
          return;
        }
        const auto res = live_state_->Deposit(sid, *shadow);
        if (res.has_value() && *res && active_changed_ != nullptr) {
          RecordChanged(sid, *active_changed_);
        }
      };
      bs.ops.corrupt_fn = [this, sid, w, sg, fs](sc_lp::corrupt_policy_e /*pol*/, uint64_t seed) {
        if (live_state_ == nullptr) {
          return;
        }
        const Logic4 cur = live_state_->ReadDriven(sid).value_or(Logic4::Zero(w, sg));
        const Logic4 corrupted = ComputeCorruptValue(cur, w, sg, fs, options_.corrupt_policy, seed);
        const auto res = live_state_->Deposit(sid, corrupted);
        if (res.has_value() && *res && active_changed_ != nullptr) {
          RecordChanged(sid, *active_changed_);
        }
      };

      bound_signals_.push_back(std::move(bs));
    }

    // 5. Apply `set_simstate_behavior` and `sim_corruption_control` overrides.
    for (const auto& sb : intent_.simstate_behaviors) {
      auto excluded = [&](std::string_view p) {
        return std::ranges::any_of(sb.exclude_elements, [&](const std::string& ex) {
          return UpfPathMatches(p, ex, intent_.design_top);
        });
      };
      if (sb.domain.empty() && sb.elements.empty()) {
        for (auto& [_, dom] : domains_) {
          if (sb.exclude_elements.empty()) {
            dom.simstate_behavior_enabled = sb.enable;
          }
        }
        for (BoundSignal& bs : bound_signals_) {
          if (!excluded(bs.hier_path)) {
            bs.simstate_enabled = sb.enable;
          }
        }
      } else if (!sb.domain.empty() && sb.elements.empty()) {
        if (const auto dit = domains_.find(sb.domain); dit != domains_.end()) {
          if (sb.exclude_elements.empty()) {
            dit->second.simstate_behavior_enabled = sb.enable;
          }
          for (BoundSignal& bs : bound_signals_) {
            if (bs.domain == sb.domain && !excluded(bs.hier_path)) {
              bs.simstate_enabled = sb.enable;
            }
          }
        }
      } else if (!sb.elements.empty()) {
        for (BoundSignal& bs : bound_signals_) {
          if (excluded(bs.hier_path)) {
            continue;
          }
          for (const std::string& el : sb.elements) {
            if (UpfPathMatches(bs.hier_path, el, intent_.design_top)) {
              bs.simstate_enabled = sb.enable;
              break;
            }
          }
        }
      }
    }

    for (const auto& cc : intent_.corruption_controls) {
      auto excluded = [&](std::string_view p) {
        return std::ranges::any_of(cc.exclude_elements, [&](const std::string& ex) {
          return UpfPathMatches(p, ex, intent_.design_top);
        });
      };
      if (cc.domain.empty() && cc.elements.empty()) {
        for (auto& [_, dom] : domains_) {
          if (cc.exclude_elements.empty()) {
            dom.corrupt_control = cc.mode;
          }
        }
        for (BoundSignal& bs : bound_signals_) {
          if (!excluded(bs.hier_path)) {
            bs.corrupt_control = cc.mode;
          }
        }
      } else if (!cc.domain.empty() && cc.elements.empty()) {
        if (const auto dit = domains_.find(cc.domain); dit != domains_.end()) {
          if (cc.exclude_elements.empty()) {
            dit->second.corrupt_control = cc.mode;
          }
          for (BoundSignal& bs : bound_signals_) {
            if (bs.domain == cc.domain && !excluded(bs.hier_path)) {
              bs.corrupt_control = cc.mode;
            }
          }
        }
      } else if (!cc.elements.empty()) {
        for (BoundSignal& bs : bound_signals_) {
          if (excluded(bs.hier_path)) {
            continue;
          }
          for (const std::string& el : cc.elements) {
            if (UpfPathMatches(bs.hier_path, el, intent_.design_top)) {
              bs.corrupt_control = cc.mode;
              break;
            }
          }
        }
      }
    }

    // 6. Bind power switches.
    for (const auto& [sw_name, sw_def] : intent_.power_switches) {
      (void)sw_name;
      BoundSwitch bsw;
      bsw.def = sw_def;
      if (bsw.def.input_supply_ports.empty() && !bsw.def.input_supply_port.second.empty()) {
        bsw.def.input_supply_ports.push_back(bsw.def.input_supply_port);
      }
      for (const auto& [cp_name, cp_path] : sw_def.control_ports) {
        bsw.ctrls.emplace_back(cp_name, FindSvSignal(cp_path));
      }
      for (const auto& [ack_name, ack_path] : sw_def.ack_ports) {
        BoundAck ba;
        ba.port_name = ack_name;
        ba.ack_sig = FindSvSignal(ack_path);
        for (const auto& [dp_name, d_ns] : sw_def.ack_delays_ns) {
          if (dp_name == ack_name) {
            ba.delay_ns = d_ns;
            break;
          }
        }
        bsw.acks.push_back(std::move(ba));
      }
      switches_.push_back(std::move(bsw));
    }

    // 7. Bind isolation strategies onto SV signals (`StateBuffer::Force`/`Release`).
    for (const auto& [iso_name, iso_def] : intent_.isolations) {
      (void)iso_name;
      const auto dit = domains_.find(iso_def.domain);
      if (dit == domains_.end()) {
        continue;
      }
      BoundIso bi;
      bi.def = iso_def;
      bi.domain = iso_def.domain;
      bi.ctrl_sig = FindSvSignal(iso_def.isolation_signal);
      if (!iso_def.no_isolation) {
        dit->second.has_iso_strategy = true;
      }
      for (BoundSignal& bs : bound_signals_) {
        bool target_match = false;
        if (!iso_def.elements.empty()) {
          for (const std::string& el : iso_def.elements) {
            if (UpfPathMatches(bs.hier_path, el, intent_.design_top)) {
              target_match = true;
              break;
            }
          }
        } else if (bs.is_boundary) {
          const bool match_out = (bs.domain == iso_def.domain);
          const bool match_in = (bs.sink_domain == iso_def.domain);
          if (iso_def.applies_to == sc_lp::applies_to_e::OUTPUTS) {
            target_match = match_out;
          } else if (iso_def.applies_to == sc_lp::applies_to_e::INPUTS) {
            target_match = match_in;
          } else {
            target_match = match_out || match_in;
          }
        }
        for (const std::string& ex : iso_def.exclude_elements) {
          if (UpfPathMatches(bs.hier_path, ex, intent_.design_top)) {
            target_match = false;
            break;
          }
        }
        if (target_match) {
          bs.has_iso_rule = !iso_def.no_isolation;
          bs.no_isolation = iso_def.no_isolation;
          bi.target_signals.push_back(bs.id);
        }
      }
      isolations_.push_back(std::move(bi));
    }

    // 8. Bind retention strategies onto SV registers.
    for (const auto& [ret_name, ret_def] : intent_.retentions) {
      (void)ret_name;
      const auto dit = domains_.find(ret_def.domain);
      if (dit == domains_.end()) {
        continue;
      }
      BoundRet br;
      br.def = ret_def;
      br.domain = ret_def.domain;
      dit->second.has_ret_strategy = true;
      br.save_sig = FindSvSignal(ret_def.save_signal);
      br.restore_sig = FindSvSignal(ret_def.restore_signal);

      auto bind_cond_tokens = [&](const std::string& expr) {
        size_t pos = 0;
        while (pos < expr.size()) {
          while (pos < expr.size() && std::isalnum(static_cast<unsigned char>(expr[pos])) == 0 &&
                 expr[pos] != '_' && expr[pos] != '.' && expr[pos] != '/') {
            ++pos;
          }
          const size_t s = pos;
          while (pos < expr.size() && (std::isalnum(static_cast<unsigned char>(expr[pos])) != 0 ||
                                       expr[pos] == '_' || expr[pos] == '.' || expr[pos] == '/')) {
            ++pos;
          }
          const std::string tok = expr.substr(s, pos - s);
          const std::string low = ToLowerCopy(tok);
          if (tok.empty() || tok == "0" || tok == "1" || low == "true" || low == "false") {
            continue;
          }
          const std::string norm_tok =
              sc_lp::upf_design_intent::normalize_path(tok, intent_.design_top);
          SignalId cs = FindSvSignal(norm_tok);
          if (!cs.IsValid()) {
            cs = FindSvSignal(tok);
          }
          if (cs.IsValid()) {
            br.cond_vars.emplace_back(tok, cs);
            if (norm_tok != tok) {
              br.cond_vars.emplace_back(norm_tok, cs);
            }
          }
        }
      };
      bind_cond_tokens(ret_def.save_condition);
      bind_cond_tokens(ret_def.restore_condition);
      bind_cond_tokens(ret_def.retention_condition);

      for (size_t idx = 0; idx < bound_signals_.size(); ++idx) {
        std::string edom;
        if (IsElementRetained(bound_signals_[idx].hier_path, &edom) && edom == ret_def.domain) {
          br.bound_sig_indices.push_back(idx);
        }
      }
      retentions_.push_back(std::move(br));
    }

    // 9. Bind SV unpacked arrays onto dual-rail SRAM `sc_lp::memory_array_ops`.
    bound_memories_.reserve(design.arrays.size());
    for (const ir::SimArray& arr : design.arrays) {
      BoundMemory bm;
      bm.id = arr.id;
      bm.hier_path = arr.full_path;
      bm.elem_width = arr.elem_width;
      bm.elem_count = arr.total_elems;
      bm.elem_signed = arr.elem_signed;
      bm.elem_four_state = arr.elem_four_state;
      bm.periph_domain = FindDomainForPath(arr.full_path);
      bm.snapshot_words = std::make_shared<std::vector<Logic4>>();

      if (!bm.periph_domain.empty() && domains_.contains(bm.periph_domain)) {
        for (const auto& [rname, rdef] : intent_.retentions) {
          (void)rname;
          if (rdef.domain != bm.periph_domain) {
            continue;
          }
          std::vector<std::string> elems;
          std::vector<std::string> excls;
          intent_.expand_retention_strategy(rdef, elems, excls);
          bool excluded = false;
          for (const std::string& ex : excls) {
            if (UpfPathMatches(arr.full_path, ex, intent_.design_top)) {
              excluded = true;
              break;
            }
          }
          if (excluded) {
            continue;
          }
          bool elem_ok = elems.empty();
          for (const std::string& el : elems) {
            if (UpfPathMatches(arr.full_path, el, intent_.design_top)) {
              elem_ok = true;
              break;
            }
          }
          if (elem_ok) {
            if (!rdef.retention_power_net.empty()) {
              bm.array_net = rdef.retention_power_net;
            } else if (!rdef.retention_supply_set.empty() &&
                       intent_.supply_sets.contains(rdef.retention_supply_set)) {
              bm.array_net = intent_.supply_sets.at(rdef.retention_supply_set).power_net;
            }
            if (!bm.array_net.empty()) {
              break;
            }
          }
        }
        if (bm.array_net.empty()) {
          bm.array_net = domains_.at(bm.periph_domain).primary_power_net;
        }
      }

      const ArrayId aid = bm.id;
      const uint32_t ew = bm.elem_width;
      const uint32_t ec = bm.elem_count;
      const bool es = bm.elem_signed;
      const bool efs = bm.elem_four_state;
      auto snap = bm.snapshot_words;

      bm.ops.hier_path = bm.hier_path;
      bm.ops.periphery_domain = bm.periph_domain;
      bm.ops.array_supply_net = bm.array_net;
      bm.ops.snapshot_fn = [this, aid, ec, ew, es, snap]() {
        if (live_state_ == nullptr) {
          return;
        }
        snap->clear();
        snap->reserve(ec);
        for (uint32_t i = 0; i < ec; ++i) {
          snap->push_back(live_state_->ReadArrayElem(aid, i).value_or(Logic4::Zero(ew, es)));
        }
      };
      bm.ops.check_write_disturb_fn = [this, aid, ec, ew, es, efs, snap](
                                          sc_lp::corrupt_policy_e /*pol*/, uint64_t seed) -> bool {
        if (live_state_ == nullptr || snap->size() != ec) {
          return false;
        }
        bool disturbed = false;
        for (uint32_t i = 0; i < ec; ++i) {
          const Logic4 cur = live_state_->ReadArrayElem(aid, i).value_or(Logic4::Zero(ew, es));
          if (!Logic4EqualsExact(cur, (*snap)[i])) {
            disturbed = true;
            const Logic4 bad = ComputeCorruptValue(cur, ew, es, efs, options_.corrupt_policy,
                                                   seed ^ (static_cast<uint64_t>(i) + 1u));
            [[maybe_unused]] const auto wr = live_state_->WriteArrayElem(aid, i, bad);
            (*snap)[i] = bad;
          }
        }
        return disturbed;
      };
      bm.ops.corrupt_array_fn = [this, aid, ec, ew, es, efs](sc_lp::corrupt_policy_e /*pol*/,
                                                             uint64_t seed) {
        if (live_state_ == nullptr) {
          return;
        }
        for (uint32_t i = 0; i < ec; ++i) {
          const Logic4 cur = live_state_->ReadArrayElem(aid, i).value_or(Logic4::Zero(ew, es));
          const Logic4 bad = ComputeCorruptValue(cur, ew, es, efs, options_.corrupt_policy,
                                                 seed ^ (static_cast<uint64_t>(i) + 1u));
          [[maybe_unused]] const auto wr = live_state_->WriteArrayElem(aid, i, bad);
        }
      };

      bound_memories_.push_back(std::move(bm));
    }

    // 10. Initialize PST tracking tables.
    for (const auto& [pname, pdef] : intent_.psts) {
      RuntimePst rp;
      rp.name = pname;
      for (const auto& [row_name, _] : pdef.states) {
        rp.legal_states.push_back(row_name);
      }
      psts_.emplace(pname, std::move(rp));
    }

    // 11. In global SystemC co-sim mode, register all SV `external_var_ops` & `memory_array_ops`
    //     into `sc_lp::sclp_simcontext::instance()` and install a domain observer so SystemC
    //     UPF transitions emit `PowerDomainEvent`s into `svl`'s `WaveDb`!
    if (options_.use_global_simcontext) {
      std::scoped_lock<std::mutex> lock(LpGlobalMutex());
      auto& gctx = sc_lp::sclp_simcontext::instance();
      gctx.set_corrupt_policy(ToSclpPolicy(options_.corrupt_policy), options_.seed);
      for (const BoundSignal& bs : bound_signals_) {
        gctx.register_external_var(bs.ops);
      }
      for (const BoundMemory& bm : bound_memories_) {
        gctx.register_memory_array(bm.ops);
      }
      gctx.add_domain_observer(
          [this](const sc_lp::sclp_runtime_domain& dom, sc_lp::domain_event_e ev) {
            sim::PowerDomainEvent pev;
            pev.time = last_time_;
            pev.delta = last_delta_;
            pev.domain = dom.name;
            if (const auto dit = domains_.find(dom.name); dit != domains_.end()) {
              pev.switch_name = dit->second.controlling_switch;
            }
            switch (ev) {
              case sc_lp::domain_event_e::ENTER_CORRUPT:
                pev.kind = sim::LpDomainEventKind::kEnterCorrupt;
                pev.detail = fmt::format("UPF power collapse of domain '{}' ({})", dom.name,
                                         sc_lp::to_cstr(dom.simstate));
                CollectDomainSignals(dom.name, pev.affected_signals, pev.affected_paths);
                break;
              case sc_lp::domain_event_e::EXIT_CORRUPT:
                pev.kind = sim::LpDomainEventKind::kExitCorrupt;
                pev.detail = fmt::format("domain '{}' returned to NORMAL", dom.name);
                break;
              case sc_lp::domain_event_e::RETENTION_SAVE:
                pev.kind = sim::LpDomainEventKind::kRetentionSave;
                pev.detail = fmt::format("retention save on domain '{}'", dom.name);
                break;
              case sc_lp::domain_event_e::RETENTION_RESTORE:
                pev.kind = sim::LpDomainEventKind::kRetentionRestore;
                pev.detail = fmt::format("retention restore on domain '{}'", dom.name);
                break;
              case sc_lp::domain_event_e::RETENTION_HAZARD:
                pev.kind = sim::LpDomainEventKind::kRetentionHazard;
                pev.detail = fmt::format("retention hazard on domain '{}'", dom.name);
                CollectDomainSignals(dom.name, pev.affected_signals, pev.affected_paths);
                break;
            }
            EmitEvent(std::move(pev));
          });
    }

    // 12. Run static UPF sign-off lint if enabled (`--lp-lint=warn|error`).
    if (options_.lint_mode != sim::LpLintMode::kOff) {
      RunStaticLint();
      if (options_.lint_mode == sim::LpLintMode::kError && !lint_findings_.empty()) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, fmt::format("UPF static lint failed with {} finding(s): {}",
                                                 lint_findings_.size(), lint_findings_.front())));
      }
    }

    elaborated_ = true;
    return OkStatus();
  }

  void CollectDomainSignals(std::string_view domain_name, std::vector<SignalId>& ids_out,
                            std::vector<std::string>& paths_out) const {
    for (const BoundSignal& bs : bound_signals_) {
      if (bs.domain == domain_name && SignalAllowsCorruption(bs)) {
        ids_out.push_back(bs.id);
        paths_out.push_back(bs.hier_path);
      }
    }
  }

  static bool SignalAllowsCorruption(const BoundSignal& bs) noexcept {
    if (!bs.simstate_enabled || bs.is_input_port) {
      return false;
    }
    switch (bs.corrupt_control) {
      case sc_lp::corruption_control_e::ALL:
        return true;
      case sc_lp::corruption_control_e::NONE:
        return false;
      case sc_lp::corruption_control_e::REGISTER_ONLY:
        return bs.is_sequential;
      case sc_lp::corruption_control_e::COMBINATIONAL_ONLY:
        return !bs.is_sequential;
    }
    return true;
  }

  void EvaluateIsolations(uint64_t time, uint32_t delta, StateBuffer& state,
                          std::vector<SignalId>& changed) {
    std::unordered_map<std::string, bool> dom_iso_conj;
    std::unordered_map<std::string, bool> dom_iso_seen;

    for (BoundIso& bi : isolations_) {
      if (bi.def.no_isolation) {
        continue;
      }
      bool active = false;
      if (bi.ctrl_sig.IsValid()) {
        const bool v = ReadBoolSignal(bi.ctrl_sig, state);
        active = (bi.def.isolation_sense == sc_lp::signal_sense_e::LOW) ? !v : v;
      }
      std::string iso_net = bi.def.isolation_power_net;
      if (iso_net.empty() && !bi.def.isolation_supply_set.empty()) {
        if (const auto sit = intent_.supply_sets.find(bi.def.isolation_supply_set);
            sit != intent_.supply_sets.end()) {
          iso_net = sit->second.power_net;
        }
      }
      if (iso_net.empty() && bi.def.has_explicit_location &&
          bi.def.location == sc_lp::location_e::SELF) {
        if (const auto dit = domains_.find(bi.domain); dit != domains_.end()) {
          iso_net = dit->second.primary_power_net;
        }
      }
      if (!iso_net.empty()) {
        const auto isup = GetSupplyImpl(iso_net);
        if (isup.state != sc_lp::supply_state_e::FULL_ON &&
            isup.state != sc_lp::supply_state_e::PARTIAL_ON) {
          active = false;
        }
      }

      if (!dom_iso_seen[bi.domain]) {
        dom_iso_seen[bi.domain] = true;
        dom_iso_conj[bi.domain] = active;
      } else {
        dom_iso_conj[bi.domain] = dom_iso_conj[bi.domain] && active;
      }
      if (const auto dit = domains_.find(bi.domain); dit != domains_.end()) {
        dit->second.iso_asserted = dom_iso_conj[bi.domain];
      }

      if (active != bi.last_active) {
        bi.last_active = active;
        std::vector<SignalId> affected;
        std::vector<std::string> affected_paths;
        for (SignalId sid : bi.target_signals) {
          if (!sid.IsValid() || sid.Index() >= bound_signals_.size()) {
            continue;
          }
          const BoundSignal& bs = bound_signals_[sid.Index()];
          if (active) {
            Logic4 clamp = Logic4::Zero(bs.width, bs.is_signed);
            switch (bi.def.clamp_value) {
              case sc_lp::clamp_value_e::ZERO:
                clamp = Logic4::Zero(bs.width, bs.is_signed);
                break;
              case sc_lp::clamp_value_e::ONE:
                clamp = MakeAllOnes(bs.width, bs.is_signed);
                break;
              case sc_lp::clamp_value_e::HIGH_Z:
                clamp = Logic4::AllZ(bs.width, bs.is_signed);
                break;
              case sc_lp::clamp_value_e::LATCH: {
                const Logic4 latched =
                    state.ReadEffective(sid).value_or(Logic4::Zero(bs.width, bs.is_signed));
                bi.latched_values.insert_or_assign(sid.raw, latched);
                clamp = latched;
                break;
              }
            }
            const auto res = state.Force(sid, clamp);
            if (res.has_value() && *res) {
              RecordChanged(sid, changed);
            }
          } else {
            const auto res = state.Release(sid);
            if (res.has_value() && *res) {
              RecordChanged(sid, changed);
            }
          }
          affected.push_back(sid);
          affected_paths.push_back(bs.hier_path);
        }
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = bi.domain,
            .kind =
                active ? sim::LpDomainEventKind::kIsoAssert : sim::LpDomainEventKind::kIsoDeassert,
            .switch_name = {},
            .detail = fmt::format("isolation '{}' {} on domain '{}'", bi.def.name,
                                  active ? "asserted" : "deasserted", bi.domain),
            .affected_signals = std::move(affected),
            .affected_paths = std::move(affected_paths),
        });
      }
    }
  }

  Status OnPostDeltaImpl(uint64_t time, uint32_t delta, StateBuffer& state,
                         std::vector<SignalId>& changed) {
    if (!enabled_ || !elaborated_) {
      return OkStatus();
    }
    live_state_ = &state;
    active_changed_ = &changed;
    last_time_ = time;
    last_delta_ = delta;

    if (options_.use_global_simcontext) {
      {
        std::scoped_lock<std::mutex> lock(LpGlobalMutex());
        sc_lp::sclp_simcontext::instance().evaluate_power_network();
      }
      // Also enforce SV 4-state isolation clamping (`StateBuffer::Force`/`Release`), which
      // `systemc-lp`'s `bound_iso` omits for `external_var_ops` (Fork Issue `SCLP-02`).
      EvaluateIsolations(time, delta, state, changed);
      active_changed_ = nullptr;
      return OkStatus();
    }

    // --- Standalone SV UPF 3.1 Evaluation ---
    SolveSupplySwitches(time, state, changed);
    EvaluateIsolations(time, delta, state, changed);

    std::unordered_map<std::string, bool> logic_vars;
    std::unordered_map<std::string, sc_lp::simstate_e> next_simstates;
    EvaluatePowerStates(state, logic_vars, next_simstates);
    EvaluateRetentions(time, delta, state, logic_vars, next_simstates);
    ApplySimstateTransitions(time, delta, next_simstates);
    CheckDualRailSrams(time, delta);

    active_changed_ = nullptr;
    return OkStatus();
  }

  Status OnPreTimestepImpl(uint64_t time, StateBuffer& state, std::vector<SignalId>& changed) {
    if (!enabled_ || !elaborated_) {
      return OkStatus();
    }
    live_state_ = &state;
    active_changed_ = &changed;
    last_time_ = time;

    if (options_.use_global_simcontext) {
      std::scoped_lock<std::mutex> lock(LpGlobalMutex());
      sc_lp::sclp_simcontext::instance().evaluate_power_network();
      active_changed_ = nullptr;
      return OkStatus();
    }

    // 1. Evaluate quiescent PST tables and transitions.
    CheckPsts(time);

    // 2. Re-scramble `CORRUPT` domain registers on each timestep under `kJitter`.
    if (options_.corrupt_policy == sim::LpCorruptPolicy::kJitter) {
      for (auto& [dname, dom] : domains_) {
        if (dom.simstate != sc_lp::simstate_e::CORRUPT) {
          continue;
        }
        ++dom.jitter_step;
        const uint64_t j_salt = dom.jitter_step * 0x9e3779b97f4a7c15ULL;
        for (BoundSignal& bs : bound_signals_) {
          if (bs.is_sequential && bs.domain == dname && SignalAllowsCorruption(bs) &&
              bs.ops.corrupt_fn) {
            bs.ops.corrupt_fn(sc_lp::corrupt_policy_e::CORRUPT_JITTER,
                              options_.seed ^ Fnv1a64(bs.hier_path) ^ dom.collapse_epoch ^ j_salt);
            if (live_state_ != nullptr) {
              if (const auto after = live_state_->ReadDriven(bs.id); after.has_value()) {
                bs.last_corrupted_val = *after;
              }
            }
          }
        }
      }
    }

    // 3. Re-check dual-rail SRAM write-disturb before advancing time.
    CheckDualRailSrams(time, last_delta_);

    active_changed_ = nullptr;
    return OkStatus();
  }

  Status OnPostStopImpl(StateBuffer& /*state*/) {
    if (!enabled_ || options_.ucis_out.empty()) {
      return OkStatus();
    }
    std::ofstream out(options_.ucis_out);
    if (!out.is_open()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo,
                      fmt::format("failed to open --lp-ucis '{}'", options_.ucis_out.string())));
    }
    out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        << "<UCIS xmlns:ucis=\"http://www.w3.org/2001/XMLSchema-instance\" ucisVersion=\"1.0\">\n"
        << "  <instanceCoverages name=\"svl_lp\">\n";
    for (const auto& [pname, rp] : psts_) {
      out << "    <covergroupCoverage name=\"cg_pst_" << pname << "\">\n"
          << "      <coverpoint name=\"cp_pst_state\">\n";
      for (const std::string& st : rp.legal_states) {
        const uint64_t hits = rp.hit_states.contains(st) ? 1u : 0u;
        out << "        <bin name=\"" << st << "\" count=\"" << hits << "\"/>\n";
      }
      out << "      </coverpoint>\n"
          << "      <coverpoint name=\"cp_pst_transition\">\n";
      for (const std::string& tr : rp.hit_transitions) {
        out << "        <bin name=\"" << tr << "\" count=\"1\"/>\n";
      }
      out << "      </coverpoint>\n"
          << "    </covergroupCoverage>\n";
    }
    out << "  </instanceCoverages>\n</UCIS>\n";
    return OkStatus();
  }

  void SolveSupplySwitches(uint64_t time, const StateBuffer& state,
                           std::vector<SignalId>& changed) {
    for (size_t iter = 0; iter < switches_.size() + 1u; ++iter) {
      bool any_changed = false;
      std::unordered_map<std::string, std::vector<sc_lp::supply_net_type>> net_drivers;

      for (BoundSwitch& sw : switches_) {
        std::unordered_map<std::string, bool> vars;
        for (const auto& [cname, csig] : sw.ctrls) {
          vars[cname] = ReadBoolSignal(csig, state);
        }

        bool has_err = false;
        for (const auto& es : sw.def.error_states) {
          if (BoolExprEval(es.boolean_expr, vars).Eval()) {
            has_err = true;
            break;
          }
        }
        bool any_off = false;
        for (const auto& os : sw.def.off_states) {
          if (BoolExprEval(os.boolean_expr, vars).Eval()) {
            any_off = true;
            break;
          }
        }

        auto find_in_net = [&](const std::string& in_port_name) -> std::string {
          for (const auto& [pn, nn] : sw.def.input_supply_ports) {
            if (pn == in_port_name) {
              return nn;
            }
          }
          return sw.def.input_supply_ports.empty() ? sw.def.input_supply_port.second
                                                   : sw.def.input_supply_ports.front().second;
        };

        std::vector<std::string> active_in_nets;
        for (const auto& ons : sw.def.on_states) {
          if (BoolExprEval(ons.boolean_expr, vars).Eval()) {
            const std::string net = find_in_net(ons.input_supply_port);
            if (std::ranges::find(active_in_nets, net) == active_in_nets.end()) {
              active_in_nets.push_back(net);
            }
          }
        }
        std::vector<std::string> partial_in_nets;
        for (const auto& ps : sw.def.on_partial_states) {
          if (BoolExprEval(ps.boolean_expr, vars).Eval()) {
            const std::string net = find_in_net(ps.input_supply_port);
            if (std::ranges::find(partial_in_nets, net) == partial_in_nets.end()) {
              partial_in_nets.push_back(net);
            }
          }
        }

        const bool any_on = !active_in_nets.empty();
        const bool any_partial = !partial_in_nets.empty();
        const bool contention = (active_in_nets.size() > 1u) || (any_on && any_partial) ||
                                ((any_on || any_partial) && any_off);

        sc_lp::supply_net_type next_out = MakeSupplyNet(sc_lp::supply_state_e::OFF, 0);
        if (has_err || contention) {
          next_out = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
          sw.fault_latched = true;
        } else {
          sw.fault_latched = false;
          if (any_on) {
            const auto in_val = GetSupplyImpl(active_in_nets.front());
            if (in_val.state == sc_lp::supply_state_e::FULL_ON ||
                in_val.state == sc_lp::supply_state_e::PARTIAL_ON) {
              next_out = in_val;
            } else if (in_val.state == sc_lp::supply_state_e::UNDETERMINED) {
              next_out = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
            }
          } else if (any_partial) {
            const auto in_val = GetSupplyImpl(partial_in_nets.front());
            if (in_val.state == sc_lp::supply_state_e::FULL_ON ||
                in_val.state == sc_lp::supply_state_e::PARTIAL_ON) {
              next_out = MakeSupplyNet(sc_lp::supply_state_e::PARTIAL_ON, in_val.voltage_uv);
            }
          } else if (!sw.def.off_states.empty() && !any_off) {
            next_out = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
          }
        }

        const std::string& out_net = sw.def.output_supply_port.second;
        if (!out_net.empty()) {
          net_drivers[out_net].push_back(next_out);
          net_values_[sw.def.name + "/" + sw.def.output_supply_port.first] = next_out;
        }

        const bool sw_ready = (next_out.state == sc_lp::supply_state_e::FULL_ON ||
                               next_out.state == sc_lp::supply_state_e::PARTIAL_ON);
        for (BoundAck& ba : sw.acks) {
          bool next_ack = ba.actual_high;
          if (!ba.initialized || ba.delay_ns <= 0.0) {
            ba.target_high = sw_ready;
            ba.pending_rise = false;
            next_ack = sw_ready;
          } else if (!sw_ready) {
            ba.target_high = false;
            ba.pending_rise = false;
            next_ack = false;
          } else {
            if (!ba.target_high) {
              ba.target_high = true;
              ba.pending_rise = true;
              ba.rise_ready_time = time + static_cast<uint64_t>(std::llround(ba.delay_ns));
            }
            if (ba.pending_rise && time >= ba.rise_ready_time) {
              ba.pending_rise = false;
              next_ack = true;
            }
          }
          if (!ba.initialized || ba.actual_high != next_ack) {
            ba.initialized = true;
            ba.actual_high = next_ack;
            if (ba.ack_sig.IsValid() && ba.ack_sig.Index() < bound_signals_.size()) {
              const auto& bs = bound_signals_[ba.ack_sig.Index()];
              if (bs.ops.write_bool_fn) {
                bs.ops.write_bool_fn(next_ack);
              }
              RecordChanged(ba.ack_sig, changed);
            }
          }
        }
      }

      for (const auto& [out_net, drvs] : net_drivers) {
        sc_lp::supply_resolve_e res_mode = sc_lp::supply_resolve_e::UNRESOLVED;
        if (const auto nit = intent_.supply_nets.find(out_net); nit != intent_.supply_nets.end()) {
          res_mode = nit->second.resolve;
        }
        sc_lp::supply_net_type resolved = MakeSupplyNet(sc_lp::supply_state_e::OFF, 0);
        if (drvs.size() == 1u) {
          resolved = drvs.front();
        } else {
          std::vector<sc_lp::supply_net_type> active_drvs;
          bool any_undet = false;
          for (const auto& d : drvs) {
            if (d.state == sc_lp::supply_state_e::UNDETERMINED) {
              any_undet = true;
            } else if (d.state != sc_lp::supply_state_e::OFF) {
              active_drvs.push_back(d);
            }
          }
          if (any_undet) {
            resolved = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
          } else if (active_drvs.empty()) {
            resolved = MakeSupplyNet(sc_lp::supply_state_e::OFF, 0);
          } else if (active_drvs.size() == 1u) {
            resolved = active_drvs.front();
          } else if (res_mode == sc_lp::supply_resolve_e::PARALLEL) {
            resolved = active_drvs.front();
            for (size_t k = 1u; k < active_drvs.size(); ++k) {
              if (active_drvs[k].state != resolved.state ||
                  std::abs(active_drvs[k].voltage_uv - resolved.voltage_uv) > 1'000) {
                resolved = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
                break;
              }
            }
          } else {
            resolved = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
          }
        }

        if (net_values_[out_net] != resolved) {
          net_values_[out_net] = resolved;
          for (const auto& conn : intent_.connections) {
            if (conn.net_name == out_net) {
              for (const std::string& p : conn.port_names) {
                net_values_[p] = resolved;
              }
            }
          }
          any_changed = true;
        }
      }
      if (!any_changed) {
        break;
      }
    }
  }

  void EvaluatePowerStates(const StateBuffer& state,
                           std::unordered_map<std::string, bool>& logic_vars_out,
                           std::unordered_map<std::string, sc_lp::simstate_e>& next_simstates_out) {
    logic_vars_out.clear();
    next_simstates_out.clear();
    for (const BoundSwitch& sw : switches_) {
      for (const auto& [cn, cs] : sw.ctrls) {
        logic_vars_out[cn] = ReadBoolSignal(cs, state);
      }
    }
    for (const BoundIso& bi : isolations_) {
      if (!bi.def.isolation_signal.empty() && bi.ctrl_sig.IsValid()) {
        logic_vars_out[bi.def.isolation_signal] = ReadBoolSignal(bi.ctrl_sig, state);
      }
    }

    for (const auto& [ss_name, ss_def] : intent_.supply_sets) {
      active_ss_states_[ss_name].clear();
      for (const auto& [st_name, entry] : ss_def.states) {
        auto sup_lookup = [&](const std::string& tok) -> sc_lp::supply_net_type {
          if (tok == "power") {
            return GetSupplyImpl(ss_def.power_net);
          }
          if (tok == "ground") {
            return ss_def.ground_net.empty() ? MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 0)
                                             : GetSupplyImpl(ss_def.ground_net);
          }
          return GetSupplyImpl(tok);
        };
        auto st_lookup = [&](const std::string& tok) -> std::string {
          const auto it = active_ss_states_.find(tok);
          return (it != active_ss_states_.end()) ? it->second : std::string{};
        };
        bool ok = true;
        if (!entry.supply_expr.empty()) {
          ok = SupplyExprEval(entry.supply_expr, sup_lookup, st_lookup).Eval();
        }
        if (ok && !entry.logic_expr.empty()) {
          ok = BoolExprEval(entry.logic_expr, logic_vars_out).Eval();
        }
        if (ok) {
          active_ss_states_[ss_name] = st_name;
          break;
        }
      }
    }

    for (auto& [dname, dom] : domains_) {
      const auto& ddef = intent_.domains.at(dname);
      sc_lp::supply_net_type pwr = MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 1'000'000);
      if (!dom.primary_power_net.empty()) {
        pwr = GetSupplyImpl(dom.primary_power_net);
      }
      bool gnd_ok = true;
      if (!dom.primary_ground_net.empty()) {
        const auto gnd = GetSupplyImpl(dom.primary_ground_net);
        gnd_ok = (gnd.state == sc_lp::supply_state_e::FULL_ON && gnd.voltage_uv == 0);
      }
      sc_lp::simstate_e next_st = sc_lp::simstate_e::NORMAL;
      if (!gnd_ok || pwr.state == sc_lp::supply_state_e::OFF ||
          pwr.state == sc_lp::supply_state_e::UNDETERMINED || pwr.voltage_uv <= 0) {
        next_st = sc_lp::simstate_e::CORRUPT;
      } else if (pwr.state == sc_lp::supply_state_e::PARTIAL_ON) {
        next_st = sc_lp::simstate_e::CORRUPT_STATE_ON_CHANGE;
      }

      const std::map<std::string, sc_lp::upf_power_state_entry>* state_map = &ddef.states;
      if (state_map->empty() && !dom.primary_supply_set.empty() &&
          intent_.supply_sets.contains(dom.primary_supply_set)) {
        state_map = &intent_.supply_sets.at(dom.primary_supply_set).states;
      }
      dom.active_power_state.clear();
      for (const auto& [st_name, entry] : *state_map) {
        auto sup_lookup = [&](const std::string& tok) -> sc_lp::supply_net_type {
          if (tok == "power" || tok == "primary.power") {
            return pwr;
          }
          if (tok == "ground" || tok == "primary.ground") {
            return dom.primary_ground_net.empty() ? MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 0)
                                                  : GetSupplyImpl(dom.primary_ground_net);
          }
          if (intent_.supply_sets.contains(tok)) {
            return GetSupplyImpl(intent_.supply_sets.at(tok).power_net);
          }
          return GetSupplyImpl(tok);
        };
        auto st_lookup = [&](const std::string& tok) -> std::string {
          if (tok == "primary" && !dom.primary_supply_set.empty()) {
            return active_ss_states_[dom.primary_supply_set];
          }
          if (const auto it = active_ss_states_.find(tok); it != active_ss_states_.end()) {
            return it->second;
          }
          if (const auto dit = domains_.find(tok); dit != domains_.end()) {
            return dit->second.active_power_state;
          }
          return {};
        };
        bool ok = true;
        if (!entry.supply_expr.empty()) {
          ok = SupplyExprEval(entry.supply_expr, sup_lookup, st_lookup).Eval();
        }
        if (ok && !entry.logic_expr.empty()) {
          ok = BoolExprEval(entry.logic_expr, logic_vars_out).Eval();
        }
        if (ok) {
          dom.active_power_state = st_name;
          if (entry.has_explicit_simstate) {
            next_st = entry.simstate;
          }
          break;
        }
      }
      if (!dom.simstate_behavior_enabled) {
        next_st = sc_lp::simstate_e::NORMAL;
      }
      next_simstates_out[dname] = next_st;
    }
  }

  void EvaluateRetentions(
      uint64_t time, uint32_t delta, const StateBuffer& state,
      const std::unordered_map<std::string, bool>& logic_vars,
      const std::unordered_map<std::string, sc_lp::simstate_e>& next_simstates) {
    auto is_sense_active = [](bool val, sc_lp::signal_sense_e s) noexcept {
      return (s == sc_lp::signal_sense_e::LOW || s == sc_lp::signal_sense_e::NEGEDGE) ? !val : val;
    };
    auto trigger_edge = [](bool cur, bool prev, sc_lp::signal_sense_e sense,
                           bool first_sample) noexcept -> bool {
      switch (sense) {
        case sc_lp::signal_sense_e::HIGH:
        case sc_lp::signal_sense_e::POSEDGE:
          return !first_sample && cur && !prev;
        case sc_lp::signal_sense_e::LOW:
        case sc_lp::signal_sense_e::NEGEDGE:
          return !first_sample && !cur && prev;
      }
      return false;
    };

    auto min_retention_floor_uv = [&](const std::string& net, sc_lp::supply_state_e st) -> int32_t {
      if (net.empty() ||
          (st != sc_lp::supply_state_e::PARTIAL_ON && st != sc_lp::supply_state_e::FULL_ON)) {
        return 0;
      }
      int32_t min_matching = 0;
      int32_t min_any_on = 0;
      auto inspect_port = [&](const std::string& pname) {
        const auto pit = intent_.supply_ports.find(pname);
        if (pit == intent_.supply_ports.end()) {
          return;
        }
        for (const auto& [_, ps] : pit->second.states) {
          if (ps.state == sc_lp::supply_state_e::OFF || ps.min_voltage_uv <= 0) {
            continue;
          }
          if (min_any_on == 0 || ps.min_voltage_uv < min_any_on) {
            min_any_on = ps.min_voltage_uv;
          }
          if (ps.state == st && (min_matching == 0 || ps.min_voltage_uv < min_matching)) {
            min_matching = ps.min_voltage_uv;
          }
        }
      };
      inspect_port(net);
      for (const auto& conn : intent_.connections) {
        if (conn.net_name == net) {
          for (const std::string& p : conn.port_names) {
            inspect_port(p);
          }
        }
      }
      return (min_matching > 0) ? min_matching : min_any_on;
    };

    for (BoundRet& br : retentions_) {
      RuntimeDomain& dom = domains_.at(br.domain);
      std::string ret_net = br.def.retention_power_net;
      if (ret_net.empty() && !br.def.retention_supply_set.empty()) {
        if (const auto sit = intent_.supply_sets.find(br.def.retention_supply_set);
            sit != intent_.supply_sets.end()) {
          ret_net = sit->second.power_net;
        }
      }
      const auto ret_sup = ret_net.empty()
                               ? MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 1'000'000)
                               : GetSupplyImpl(ret_net);
      const bool ret_state_on = (ret_sup.state == sc_lp::supply_state_e::FULL_ON ||
                                 ret_sup.state == sc_lp::supply_state_e::PARTIAL_ON);
      const int32_t min_floor_uv = min_retention_floor_uv(ret_net, ret_sup.state);
      const bool ret_brownout =
          (ret_state_on && min_floor_uv > 0 && ret_sup.voltage_uv < min_floor_uv);
      const bool ret_supply_ok = (ret_state_on && ret_sup.voltage_uv > 0 && !ret_brownout);

      auto corrupt_retained_regs = [&](uint64_t salt, std::string detail) {
        std::vector<SignalId> affected;
        std::vector<std::string> paths;
        for (size_t idx : br.bound_sig_indices) {
          BoundSignal& bs = bound_signals_[idx];
          if (bs.ops.corrupt_fn) {
            bs.ops.corrupt_fn(ToSclpPolicy(options_.corrupt_policy),
                              options_.seed ^ Fnv1a64(bs.hier_path) ^ salt);
          }
          affected.push_back(bs.id);
          paths.push_back(bs.hier_path);
        }
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = dom.name,
            .kind = sim::LpDomainEventKind::kRetentionHazard,
            .switch_name = dom.controlling_switch,
            .detail = std::move(detail),
            .affected_signals = std::move(affected),
            .affected_paths = std::move(paths),
        });
      };

      if (ret_brownout) {
        if (dom.retention_valid && !br.brownout_hazard_fired) {
          br.brownout_hazard_fired = true;
          dom.retention_valid = false;
          dom.awaiting_restore = false;
          corrupt_retained_regs(
              0xB80AE007ULL,
              fmt::format("retention supply '{}' brownout ({} mV < {} mV) on domain '{}'", ret_net,
                          ret_sup.voltage_uv / 1000, min_floor_uv / 1000, dom.name));
        }
        dom.retention_valid = false;
      } else {
        br.brownout_hazard_fired = false;
        if (!ret_supply_ok) {
          dom.retention_valid = false;
        }
      }

      const sc_lp::simstate_e next_dom_st = next_simstates.at(dom.name);
      std::unordered_map<std::string, bool> cond_map = logic_vars;
      for (const auto& [ck, csig] : br.cond_vars) {
        cond_map[ck] = ReadBoolSignal(csig, state);
      }
      const bool ret_cond_ok = br.def.retention_condition.empty() ||
                               BoolExprEval(br.def.retention_condition, cond_map).Eval();

      if (dom.retention_valid && next_dom_st != sc_lp::simstate_e::NORMAL && !ret_cond_ok) {
        if (!br.ret_cond_hazard_fired) {
          br.ret_cond_hazard_fired = true;
          dom.retention_valid = false;
          dom.awaiting_restore = false;
          corrupt_retained_regs(0xC04DFA11ULL,
                                fmt::format("retention condition '{}' violated on domain '{}'",
                                            br.def.retention_condition, dom.name));
        }
      } else if (ret_cond_ok || next_dom_st == sc_lp::simstate_e::NORMAL) {
        br.ret_cond_hazard_fired = false;
      }

      if (br.def.use_retention_as_primary && !br.save_sig.IsValid() && !br.restore_sig.IsValid()) {
        const sc_lp::simstate_e prev_st = dom.simstate;
        if (prev_st == sc_lp::simstate_e::NORMAL && next_dom_st != sc_lp::simstate_e::NORMAL &&
            ret_supply_ok) {
          if (!ret_cond_ok) {
            dom.retention_valid = false;
            corrupt_retained_regs(
                0xC04DFA12ULL,
                fmt::format("retention condition violated on sleep entry '{}'", dom.name));
          } else {
            for (size_t idx : br.bound_sig_indices) {
              if (bound_signals_[idx].ops.save_fn) {
                bound_signals_[idx].ops.save_fn();
              }
            }
            dom.retention_valid = true;
            EmitEvent(sim::PowerDomainEvent{
                .time = time,
                .delta = delta,
                .domain = dom.name,
                .kind = sim::LpDomainEventKind::kRetentionSave,
                .switch_name = dom.controlling_switch,
                .detail = fmt::format("automatic retention save on domain '{}'", dom.name),
                .affected_signals = {},
                .affected_paths = {},
            });
          }
        } else if (prev_st != sc_lp::simstate_e::NORMAL &&
                   next_dom_st == sc_lp::simstate_e::NORMAL && ret_supply_ok &&
                   dom.retention_valid) {
          for (size_t idx : br.bound_sig_indices) {
            if (bound_signals_[idx].ops.restore_fn) {
              bound_signals_[idx].ops.restore_fn();
            }
          }
          dom.awaiting_restore = false;
          dom.restored_ok = true;
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = dom.name,
              .kind = sim::LpDomainEventKind::kRetentionRestore,
              .switch_name = dom.controlling_switch,
              .detail = fmt::format("automatic retention restore on domain '{}'", dom.name),
              .affected_signals = {},
              .affected_paths = {},
          });
        }
        continue;
      }

      const bool cur_save = ReadBoolSignal(br.save_sig, state);
      const bool cur_restore = ReadBoolSignal(br.restore_sig, state);
      const bool save_active_lvl =
          br.save_sig.IsValid() && is_sense_active(cur_save, br.def.save_sense);
      const bool rest_active_lvl =
          br.restore_sig.IsValid() && is_sense_active(cur_restore, br.def.restore_sense);
      const bool save_cond_ok =
          br.def.save_condition.empty() || BoolExprEval(br.def.save_condition, cond_map).Eval();
      const bool rest_cond_ok = br.def.restore_condition.empty() ||
                                BoolExprEval(br.def.restore_condition, cond_map).Eval();

      if (br.initialized && save_active_lvl && rest_active_lvl && save_cond_ok && rest_cond_ok) {
        if (!br.sim_sr_hazard_fired) {
          br.sim_sr_hazard_fired = true;
          dom.retention_valid = false;
          corrupt_retained_regs(
              0x5A7E5E5ULL,
              fmt::format("simultaneous retention save and restore on domain '{}'", dom.name));
        }
        br.prev_save = cur_save;
        br.prev_restore = cur_restore;
        continue;
      }
      br.sim_sr_hazard_fired = false;

      const bool save_trig =
          br.save_sig.IsValid() && save_cond_ok &&
          trigger_edge(cur_save, br.prev_save, br.def.save_sense, !br.initialized);
      const bool rest_trig =
          br.restore_sig.IsValid() && rest_cond_ok &&
          trigger_edge(cur_restore, br.prev_restore, br.def.restore_sense, !br.initialized);
      br.prev_save = cur_save;
      br.prev_restore = cur_restore;
      br.initialized = true;

      if (save_trig) {
        if (dom.simstate != sc_lp::simstate_e::NORMAL || next_dom_st != sc_lp::simstate_e::NORMAL ||
            !ret_supply_ok) {
          dom.retention_valid = false;
          corrupt_retained_regs(
              0x5A7E0FFULL,
              fmt::format("retention save triggered while primary/retention supply OFF on '{}'",
                          dom.name));
        } else {
          std::vector<SignalId> affected;
          std::vector<std::string> paths;
          for (size_t idx : br.bound_sig_indices) {
            if (bound_signals_[idx].ops.save_fn) {
              bound_signals_[idx].ops.save_fn();
            }
            affected.push_back(bound_signals_[idx].id);
            paths.push_back(bound_signals_[idx].hier_path);
          }
          dom.retention_valid = true;
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = dom.name,
              .kind = sim::LpDomainEventKind::kRetentionSave,
              .switch_name = dom.controlling_switch,
              .detail = fmt::format("retention save '{}' on domain '{}'", br.def.name, dom.name),
              .affected_signals = std::move(affected),
              .affected_paths = std::move(paths),
          });
        }
      }

      if (rest_trig) {
        if (next_dom_st != sc_lp::simstate_e::NORMAL || !dom.retention_valid || !ret_supply_ok) {
          dom.retention_valid = false;
          corrupt_retained_regs(
              0x9E5709EULL,
              fmt::format("retention restore triggered without valid saved state on '{}'",
                          dom.name));
        } else {
          std::vector<SignalId> affected;
          std::vector<std::string> paths;
          for (size_t idx : br.bound_sig_indices) {
            if (bound_signals_[idx].ops.restore_fn) {
              bound_signals_[idx].ops.restore_fn();
            }
            affected.push_back(bound_signals_[idx].id);
            paths.push_back(bound_signals_[idx].hier_path);
          }
          dom.awaiting_restore = false;
          dom.restored_ok = true;
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = dom.name,
              .kind = sim::LpDomainEventKind::kRetentionRestore,
              .switch_name = dom.controlling_switch,
              .detail = fmt::format("retention restore '{}' on domain '{}'", br.def.name, dom.name),
              .affected_signals = std::move(affected),
              .affected_paths = std::move(paths),
          });
        }
      }
    }
  }

  void ApplySimstateTransitions(
      uint64_t time, uint32_t delta,
      const std::unordered_map<std::string, sc_lp::simstate_e>& next_simstates) {
    for (auto& [dname, dom] : domains_) {
      const sc_lp::simstate_e prev_st = dom.simstate;
      const sc_lp::simstate_e next_st = next_simstates.at(dname);
      if (prev_st == next_st) {
        // Keep unpowered registers corrupted if an ungated clock/assign overwrote them while OFF,
        // without double-flipping already-corrupted values under `kFlip`.
        if (next_st == sc_lp::simstate_e::CORRUPT && live_state_ != nullptr) {
          for (BoundSignal& bs : bound_signals_) {
            if (bs.domain != dname || !SignalAllowsCorruption(bs) || !bs.ops.corrupt_fn) {
              continue;
            }
            const auto cur = live_state_->ReadDriven(bs.id);
            if (cur.has_value() && bs.last_corrupted_val.has_value() &&
                !Logic4EqualsExact(*cur, *bs.last_corrupted_val)) {
              const auto res = live_state_->Deposit(bs.id, *bs.last_corrupted_val);
              if (res.has_value() && *res && active_changed_ != nullptr) {
                RecordChanged(bs.id, *active_changed_);
              }
            }
          }
        }
        continue;
      }

      dom.simstate = next_st;
      if (next_st != sc_lp::simstate_e::NORMAL) {
        if (prev_st == sc_lp::simstate_e::NORMAL) {
          ++dom.collapse_epoch;
          dom.jitter_step = 0;
          dom.restored_ok = false;
          dom.awaiting_restore = dom.retention_valid;
        }
        std::vector<SignalId> affected;
        std::vector<std::string> paths;
        if (next_st == sc_lp::simstate_e::CORRUPT ||
            next_st == sc_lp::simstate_e::CORRUPT_ON_ACTIVITY) {
          for (BoundSignal& bs : bound_signals_) {
            if (bs.domain != dname || !SignalAllowsCorruption(bs)) {
              continue;
            }
            if (next_st == sc_lp::simstate_e::CORRUPT_ON_ACTIVITY && !bs.is_sequential) {
              continue;
            }
            if (bs.ops.corrupt_fn) {
              bs.ops.corrupt_fn(ToSclpPolicy(options_.corrupt_policy),
                                options_.seed ^ Fnv1a64(bs.hier_path) ^ dom.collapse_epoch);
              if (live_state_ != nullptr) {
                if (const auto after = live_state_->ReadDriven(bs.id); after.has_value()) {
                  bs.last_corrupted_val = *after;
                }
              }
            }
            affected.push_back(bs.id);
            paths.push_back(bs.hier_path);
          }
        }
        if (prev_st == sc_lp::simstate_e::NORMAL) {
          const std::string sw_note = dom.controlling_switch.empty()
                                          ? fmt::format("supply '{}' off", dom.primary_power_net)
                                          : fmt::format("switch '{}' off", dom.controlling_switch);
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = dname,
              .kind = sim::LpDomainEventKind::kEnterCorrupt,
              .switch_name = dom.controlling_switch,
              .detail = fmt::format("UPF power collapse of domain '{}' ({})", dname, sw_note),
              .affected_signals = std::move(affected),
              .affected_paths = std::move(paths),
          });
        }
      } else {
        for (BoundSignal& bs : bound_signals_) {
          if (bs.domain == dname) {
            bs.last_corrupted_val.reset();
          }
        }
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = dname,
            .kind = sim::LpDomainEventKind::kExitCorrupt,
            .switch_name = dom.controlling_switch,
            .detail = fmt::format("domain '{}' powered ON (NORMAL)", dname),
            .affected_signals = {},
            .affected_paths = {},
        });
      }
    }
  }

  void CheckDualRailSrams(uint64_t time, uint32_t delta) {
    for (BoundMemory& bm : bound_memories_) {
      const bool periph_on = bm.periph_domain.empty() || !domains_.contains(bm.periph_domain) ||
                             domains_.at(bm.periph_domain).simstate == sc_lp::simstate_e::NORMAL;
      const auto arr_sup = bm.array_net.empty()
                               ? MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 1'000'000)
                               : GetSupplyImpl(bm.array_net);
      const bool array_on = (arr_sup.state == sc_lp::supply_state_e::FULL_ON ||
                             arr_sup.state == sc_lp::supply_state_e::PARTIAL_ON);
      const uint64_t epoch = (!bm.periph_domain.empty() && domains_.contains(bm.periph_domain))
                                 ? domains_.at(bm.periph_domain).collapse_epoch
                                 : 1ULL;
      const uint64_t seed = options_.seed ^ Fnv1a64(bm.hier_path) ^ epoch;

      if (!array_on) {
        if (!bm.array_was_off && bm.ops.corrupt_array_fn) {
          bm.ops.corrupt_array_fn(ToSclpPolicy(options_.corrupt_policy), seed);
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = bm.periph_domain,
              .kind = sim::LpDomainEventKind::kEnterCorrupt,
              .switch_name = {},
              .detail = fmt::format("SRAM array '{}' rail '{}' turned OFF (array corrupted)",
                                    bm.hier_path, bm.array_net),
              .affected_signals = {},
              .affected_paths = {bm.hier_path},
          });
        }
        bm.array_was_off = true;
        bm.in_retention = false;
      } else {
        bm.array_was_off = false;
        if (!periph_on) {
          if (!bm.in_retention) {
            if (bm.ops.snapshot_fn) {
              bm.ops.snapshot_fn();
            }
            bm.in_retention = true;
          } else if (bm.ops.check_write_disturb_fn &&
                     bm.ops.check_write_disturb_fn(ToSclpPolicy(options_.corrupt_policy), seed)) {
            EmitEvent(sim::PowerDomainEvent{
                .time = time,
                .delta = delta,
                .domain = bm.periph_domain,
                .kind = sim::LpDomainEventKind::kSramDisturb,
                .switch_name = {},
                .detail = fmt::format("SRAM write-disturb hazard on '{}' while periphery '{}' OFF",
                                      bm.hier_path, bm.periph_domain),
                .affected_signals = {},
                .affected_paths = {bm.hier_path},
            });
          }
        } else {
          if (bm.in_retention && bm.ops.check_write_disturb_fn &&
              bm.ops.check_write_disturb_fn(ToSclpPolicy(options_.corrupt_policy), seed)) {
            EmitEvent(sim::PowerDomainEvent{
                .time = time,
                .delta = delta,
                .domain = bm.periph_domain,
                .kind = sim::LpDomainEventKind::kSramDisturb,
                .switch_name = {},
                .detail = fmt::format("SRAM write-disturb hazard on '{}' while periphery '{}' OFF",
                                      bm.hier_path, bm.periph_domain),
                .affected_signals = {},
                .affected_paths = {bm.hier_path},
            });
          }
          bm.in_retention = false;
        }
      }
    }
  }

  void CheckPsts(uint64_t time) {
    for (const auto& [pst_name, pst_def] : intent_.psts) {
      RuntimePst& st_out = psts_.at(pst_name);
      st_out.active_state.clear();
      st_out.is_legal = false;

      for (const auto& [row_name, row_states] : pst_def.states) {
        if (row_states.size() != pst_def.supplies.size()) {
          continue;
        }
        bool row_matches = true;
        for (size_t i = 0; i < pst_def.supplies.size(); ++i) {
          const std::string& sup_name = pst_def.supplies[i];
          const std::string& exp_port_state = row_states[i];
          const sc_lp::supply_net_type actual = GetSupplyImpl(sup_name);
          bool cell_ok = false;
          const auto pit = intent_.supply_ports.find(sup_name);
          if (pit != intent_.supply_ports.end() && pit->second.states.contains(exp_port_state)) {
            const auto& ps = pit->second.states.at(exp_port_state);
            if (ps.state == sc_lp::supply_state_e::OFF) {
              cell_ok = (actual.state == sc_lp::supply_state_e::OFF);
            } else {
              cell_ok = (actual.state == ps.state && actual.voltage_uv >= ps.min_voltage_uv &&
                         actual.voltage_uv <= ps.max_voltage_uv);
            }
          } else {
            const std::string low = ToLowerCopy(exp_port_state);
            if (low == "off") {
              cell_ok = (actual.state == sc_lp::supply_state_e::OFF);
            } else if (low == "partial" || low == "partial_on") {
              cell_ok = (actual.state == sc_lp::supply_state_e::PARTIAL_ON);
            } else {
              cell_ok = (actual.state == sc_lp::supply_state_e::FULL_ON);
            }
          }
          if (!cell_ok) {
            row_matches = false;
            break;
          }
        }
        if (row_matches) {
          st_out.active_state = row_name;
          st_out.is_legal = true;
          break;
        }
      }

      if (!st_out.is_legal && !pst_def.states.empty()) {
        if (st_out.prev_active_state != "<ILLEGAL>") {
          EmitPstTransition(sim::PstTransitionEvent{
              .time = time,
              .pst_name = pst_name,
              .from_state = st_out.prev_active_state,
              .to_state = "<ILLEGAL>",
              .is_legal = false,
          });
          st_out.prev_active_state = "<ILLEGAL>";
        }
      } else if (st_out.is_legal && !st_out.active_state.empty()) {
        st_out.hit_states.insert(st_out.active_state);
        if (st_out.prev_active_state != st_out.active_state) {
          const bool trans_legal =
              st_out.prev_active_state.empty() || st_out.prev_active_state == "<ILLEGAL>" ||
              sc_lp::is_upf_transition_legal(pst_def.transitions, st_out.prev_active_state,
                                             st_out.active_state);
          if (!st_out.prev_active_state.empty()) {
            st_out.hit_transitions.insert(st_out.prev_active_state + "_to_" + st_out.active_state);
          }
          EmitPstTransition(sim::PstTransitionEvent{
              .time = time,
              .pst_name = pst_name,
              .from_state = st_out.prev_active_state,
              .to_state = st_out.active_state,
              .is_legal = trans_legal,
          });
          st_out.prev_active_state = st_out.active_state;
        }
      }
    }
  }

  void RunStaticLint() {
    lint_findings_.clear();

    auto can_supply_turn_off = [&](const std::string& net) -> bool {
      if (net.empty()) {
        return false;
      }
      for (const auto& [_, sw_def] : intent_.power_switches) {
        if (sw_def.output_supply_port.second == net) {
          return true;
        }
      }
      auto port_has_off = [&](const std::string& pname) {
        const auto pit = intent_.supply_ports.find(pname);
        if (pit == intent_.supply_ports.end()) {
          return false;
        }
        return std::any_of(
            pit->second.states.begin(), pit->second.states.end(),
            [](const auto& kv) { return kv.second.state == sc_lp::supply_state_e::OFF; });
      };
      if (port_has_off(net)) {
        return true;
      }
      for (const auto& conn : intent_.connections) {
        if (conn.net_name == net) {
          for (const std::string& p : conn.port_names) {
            if (port_has_off(p)) {
              return true;
            }
          }
        }
      }
      return false;
    };

    auto can_domain_collapse = [&](const RuntimeDomain& dom) -> bool {
      if (!dom.simstate_behavior_enabled) {
        return false;
      }
      if (can_supply_turn_off(dom.primary_power_net)) {
        return true;
      }
      if (const auto dit = intent_.domains.find(dom.name); dit != intent_.domains.end()) {
        for (const auto& [_, st] : dit->second.states) {
          if (!st.illegal && st.has_explicit_simstate && st.simstate != sc_lp::simstate_e::NORMAL) {
            return true;
          }
        }
      }
      return false;
    };

    // Rule 1: LINT_ISO_MISSING (works natively on SV cross-domain boundary signals!)
    for (const BoundSignal& bs : bound_signals_) {
      if (!bs.is_boundary || bs.domain.empty() || bs.sink_domain.empty() ||
          bs.domain == bs.sink_domain || bs.has_iso_rule || bs.no_isolation) {
        continue;
      }
      const auto src_it = domains_.find(bs.domain);
      const auto dst_it = domains_.find(bs.sink_domain);
      if (src_it == domains_.end() || dst_it == domains_.end()) {
        continue;
      }
      if (can_domain_collapse(src_it->second) &&
          src_it->second.primary_power_net != dst_it->second.primary_power_net) {
        lint_findings_.push_back(fmt::format(
            "[LINT_ISO_MISSING] Un-isolated boundary signal '{}' crosses from collapsible domain "
            "'{}' to domain '{}'",
            bs.hier_path, bs.domain, bs.sink_domain));
      }
    }

    // Rule 2: LINT_ISO_SELF_SUPPLY
    for (const auto& [iso_name, iso_def] : intent_.isolations) {
      if (iso_def.no_isolation) {
        continue;
      }
      const auto dit = domains_.find(iso_def.domain);
      if (dit == domains_.end() || !can_domain_collapse(dit->second)) {
        continue;
      }
      std::string iso_net = iso_def.isolation_power_net;
      if (iso_net.empty() && !iso_def.isolation_supply_set.empty() &&
          intent_.supply_sets.contains(iso_def.isolation_supply_set)) {
        iso_net = intent_.supply_sets.at(iso_def.isolation_supply_set).power_net;
      }
      if (iso_net.empty()) {
        if (iso_def.location == sc_lp::location_e::SELF) {
          lint_findings_.push_back(fmt::format(
              "[LINT_ISO_SELF_SUPPLY] Isolation '{}' on collapsible domain '{}' uses -location "
              "self without an independent isolation supply",
              iso_name, iso_def.domain));
        }
      } else if (iso_net == dit->second.primary_power_net || can_supply_turn_off(iso_net)) {
        lint_findings_.push_back(fmt::format(
            "[LINT_ISO_SELF_SUPPLY] Isolation '{}' on collapsible domain '{}' is powered by "
            "collapsible rail '{}'",
            iso_name, iso_def.domain, iso_net));
      }
    }

    // Rule 3: LINT_RET_SUPPLY_OFF
    for (const auto& [ret_name, ret_def] : intent_.retentions) {
      const auto dit = domains_.find(ret_def.domain);
      if (dit == domains_.end() || !can_domain_collapse(dit->second)) {
        continue;
      }
      std::string ret_net = ret_def.retention_power_net;
      if (ret_net.empty() && !ret_def.retention_supply_set.empty() &&
          intent_.supply_sets.contains(ret_def.retention_supply_set)) {
        ret_net = intent_.supply_sets.at(ret_def.retention_supply_set).power_net;
      }
      if (ret_net.empty() || ret_net == dit->second.primary_power_net ||
          can_supply_turn_off(ret_net)) {
        lint_findings_.push_back(fmt::format(
            "[LINT_RET_SUPPLY_OFF] Retention '{}' on collapsible domain '{}' uses collapsible or "
            "primary rail '{}'",
            ret_name, ret_def.domain, ret_net.empty() ? dit->second.primary_power_net : ret_net));
      }
    }

    // Rule 6: LINT_INRUSH_UNSTAGGERED
    for (const auto& lim : intent_.inrush_limits) {
      size_t matched = 0;
      size_t zero_delay = 0;
      for (const auto& [_, sw_def] : intent_.power_switches) {
        if (!lim.domain.empty() && sw_def.domain != lim.domain) {
          continue;
        }
        ++matched;
        const bool has_pos =
            std::ranges::any_of(sw_def.ack_delays_ns, [](const auto& p) { return p.second > 0.0; });
        if (!has_pos) {
          ++zero_delay;
        }
      }
      if (matched > lim.max_concurrent && zero_delay > 0u) {
        lint_findings_.push_back(fmt::format(
            "[LINT_INRUSH_UNSTAGGERED] Inrush limit ({}) covers {} switches, {} lack -ack_delay",
            lim.max_concurrent, matched, zero_delay));
      }
    }
  }

  sim::PowerSummaryReport BuildSummaryImpl() const {
    sim::PowerSummaryReport rep;
    rep.enabled = enabled_;
    rep.upf_source = upf_source_;
    rep.corrupt_policy = std::string(sim::LpCorruptPolicyName(options_.corrupt_policy));
    rep.seed = options_.seed;
    rep.lint_count = lint_findings_.size();
    rep.lint_findings = lint_findings_;
    rep.events = all_events_;
    rep.pst_transitions = all_pst_transitions_;

    for (const auto& [dname, dom] : domains_) {
      sim::PowerDomainSummary ds;
      ds.name = dname;
      ds.primary_power_net = dom.primary_power_net;
      ds.primary_ground_net = dom.primary_ground_net;
      ds.simstate = std::string(sim::LpSimStateName(QueryDomainSimstate(dname)));
      ds.active_power_state = dom.active_power_state;
      ds.iso_asserted = dom.iso_asserted;
      ds.retention_valid = dom.retention_valid;
      ds.collapse_count = dom.collapse_epoch;
      rep.domains.push_back(std::move(ds));
    }
    for (const auto& [pname, rp] : psts_) {
      sim::PstSummary ps;
      ps.name = pname;
      ps.active_state = QueryActivePst(pname);
      ps.is_legal = rp.is_legal;
      ps.legal_states = rp.legal_states;
      rep.psts.push_back(std::move(ps));
    }
    return rep;
  }

  sim::LpOptions options_;
  sc_lp::upf_design_intent intent_;
  std::string upf_source_;
  bool enabled_ = false;
  bool elaborated_ = false;
  uint64_t last_time_ = 0;
  uint32_t last_delta_ = 0;

  StateBuffer* live_state_ = nullptr;
  std::vector<SignalId>* active_changed_ = nullptr;

  std::map<std::string, sc_lp::supply_net_type> net_values_;
  std::map<std::string, RuntimeDomain> domains_;
  std::map<std::string, RuntimePst> psts_;
  std::unordered_map<std::string, std::string> active_ss_states_;
  std::unordered_map<std::string, std::string> prev_ss_states_;
  std::unordered_map<std::string, std::string> active_group_states_;
  std::unordered_map<std::string, std::string> prev_group_states_;

  std::vector<BoundSignal> bound_signals_;
  std::vector<BoundMemory> bound_memories_;
  std::vector<BoundSwitch> switches_;
  std::vector<BoundIso> isolations_;
  std::vector<BoundRet> retentions_;

  std::vector<std::string> lint_findings_;
  std::vector<sim::PowerDomainEvent> all_events_;
  std::vector<sim::PowerDomainEvent> pending_events_;
  std::vector<sim::PstTransitionEvent> all_pst_transitions_;
  std::vector<sim::PstTransitionEvent> pending_pst_transitions_;
};

}  // namespace

std::optional<sim::LpCorruptPolicy> ParseLpCorruptPolicy(std::string_view name) noexcept {
  try {
    const std::string low = ToLowerCopy(name);
    if (low == "x" || low == "4state" || low == "all_x") {
      return sim::LpCorruptPolicy::kX;
    }
    if (low == "flip") {
      return sim::LpCorruptPolicy::kFlip;
    }
    if (low == "scramble") {
      return sim::LpCorruptPolicy::kScramble;
    }
    if (low == "jitter") {
      return sim::LpCorruptPolicy::kJitter;
    }
    if (low == "zero" || low == "0") {
      return sim::LpCorruptPolicy::kZero;
    }
    if (low == "one" || low == "1") {
      return sim::LpCorruptPolicy::kOne;
    }
    return std::nullopt;
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<sim::LpLintMode> ParseLpLintMode(std::string_view name) noexcept {
  try {
    const std::string low = ToLowerCopy(name);
    if (low == "off" || low == "0" || low == "false") {
      return sim::LpLintMode::kOff;
    }
    if (low == "warn" || low == "on" || low == "1" || low == "true") {
      return sim::LpLintMode::kWarn;
    }
    if (low == "error" || low == "strict") {
      return sim::LpLintMode::kError;
    }
    return std::nullopt;
  } catch (...) {
    return std::nullopt;
  }
}

std::unique_ptr<sim::PowerIntentEngine> CreateLpEngine(sim::LpOptions options) {
  return std::make_unique<SvlLpEngine>(std::move(options));
}

std::filesystem::path SystemcLpUpfPkgPath() noexcept {
  try {
#ifdef SVL_SYSTEMC_LP_UPF_PKG_SV
    return {SVL_SYSTEMC_LP_UPF_PKG_SV};
#else
    return {};
#endif
  } catch (...) {
    return {};
  }
}

std::string FormatPowerSummaryJson(const sim::PowerSummaryReport& report) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svl.power/1");
  yyjson_mut_obj_add_bool(doc, root, "enabled", report.enabled);
  yyjson_mut_obj_add_strncpy(doc, root, "upf_source", report.upf_source.data(),
                             report.upf_source.size());
  yyjson_mut_obj_add_strncpy(doc, root, "corrupt_policy", report.corrupt_policy.data(),
                             report.corrupt_policy.size());
  yyjson_mut_obj_add_uint(doc, root, "seed", report.seed);
  yyjson_mut_obj_add_uint(doc, root, "lint_count", report.lint_count);

  yyjson_mut_val* larr = yyjson_mut_arr(doc);
  for (const std::string& f : report.lint_findings) {
    yyjson_mut_arr_add_strncpy(doc, larr, f.data(), f.size());
  }
  yyjson_mut_obj_add_val(doc, root, "lint_findings", larr);

  yyjson_mut_val* darr = yyjson_mut_arr(doc);
  for (const sim::PowerDomainSummary& d : report.domains) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "name", d.name.data(), d.name.size());
    yyjson_mut_obj_add_strncpy(doc, o, "primary_power_net", d.primary_power_net.data(),
                               d.primary_power_net.size());
    yyjson_mut_obj_add_strncpy(doc, o, "primary_ground_net", d.primary_ground_net.data(),
                               d.primary_ground_net.size());
    yyjson_mut_obj_add_strncpy(doc, o, "simstate", d.simstate.data(), d.simstate.size());
    yyjson_mut_obj_add_strncpy(doc, o, "active_power_state", d.active_power_state.data(),
                               d.active_power_state.size());
    yyjson_mut_obj_add_bool(doc, o, "iso_asserted", d.iso_asserted);
    yyjson_mut_obj_add_bool(doc, o, "retention_valid", d.retention_valid);
    yyjson_mut_obj_add_uint(doc, o, "collapse_count", d.collapse_count);
    yyjson_mut_arr_append(darr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "domains", darr);

  yyjson_mut_val* parr = yyjson_mut_arr(doc);
  for (const sim::PstSummary& p : report.psts) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "name", p.name.data(), p.name.size());
    yyjson_mut_obj_add_strncpy(doc, o, "active_state", p.active_state.data(),
                               p.active_state.size());
    yyjson_mut_obj_add_bool(doc, o, "is_legal", p.is_legal);
    yyjson_mut_val* lstates = yyjson_mut_arr(doc);
    for (const std::string& ls : p.legal_states) {
      yyjson_mut_arr_add_strncpy(doc, lstates, ls.data(), ls.size());
    }
    yyjson_mut_obj_add_val(doc, o, "legal_states", lstates);
    yyjson_mut_arr_append(parr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "psts", parr);

  yyjson_mut_val* earr = yyjson_mut_arr(doc);
  for (const sim::PowerDomainEvent& ev : report.events) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "time", ev.time);
    yyjson_mut_obj_add_uint(doc, o, "delta", ev.delta);
    yyjson_mut_obj_add_strncpy(doc, o, "domain", ev.domain.data(), ev.domain.size());
    const std::string_view kname = sim::LpDomainEventKindName(ev.kind);
    yyjson_mut_obj_add_strncpy(doc, o, "kind", kname.data(), kname.size());
    if (!ev.switch_name.empty()) {
      yyjson_mut_obj_add_strncpy(doc, o, "switch", ev.switch_name.data(), ev.switch_name.size());
    }
    yyjson_mut_obj_add_strncpy(doc, o, "detail", ev.detail.data(), ev.detail.size());
    yyjson_mut_arr_append(earr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "events", earr);

  yyjson_mut_val* tarr = yyjson_mut_arr(doc);
  for (const sim::PstTransitionEvent& tr : report.pst_transitions) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "time", tr.time);
    yyjson_mut_obj_add_strncpy(doc, o, "pst", tr.pst_name.data(), tr.pst_name.size());
    yyjson_mut_obj_add_strncpy(doc, o, "from_state", tr.from_state.data(), tr.from_state.size());
    yyjson_mut_obj_add_strncpy(doc, o, "to_state", tr.to_state.data(), tr.to_state.size());
    yyjson_mut_obj_add_bool(doc, o, "is_legal", tr.is_legal);
    yyjson_mut_arr_append(tarr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "pst_transitions", tarr);

  return WriteMutJson(doc);
}

std::string FormatPowerSummaryText(const sim::PowerSummaryReport& report) {
  std::ostringstream os;
  os << "UPF Low-Power Summary (" << (report.enabled ? "enabled" : "disabled") << ")\n";
  if (!report.upf_source.empty()) {
    os << "  Source:  " << report.upf_source << "\n";
  }
  os << "  Corrupt: " << report.corrupt_policy << " (seed=" << report.seed << ")\n";
  os << "  Lint:    " << report.lint_count << " finding(s)\n";
  for (const sim::PowerDomainSummary& d : report.domains) {
    os << "  Domain " << d.name << ": simstate=" << d.simstate
       << " iso=" << (d.iso_asserted ? "1" : "0") << " ret=" << (d.retention_valid ? "1" : "0")
       << " collapses=" << d.collapse_count << "\n";
  }
  for (const sim::PstSummary& p : report.psts) {
    os << "  PST " << p.name << ": active=" << p.active_state
       << " legal=" << (p.is_legal ? "true" : "false") << "\n";
  }
  return os.str();
}

}  // namespace svl::lp
