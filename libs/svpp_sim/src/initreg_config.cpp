// =============================================================================
// initreg_config.cpp — Path-Hashed Deterministic Register Init & Scope Config
// =============================================================================

/// @file initreg_config.cpp
/// @brief Implements `--initreg-config` parsing, `+initreg+*` plusarg merging,
///        hierarchical scope/module rule matching, and FNV-1a + SplitMix64
///        path-hashed deterministic 4-state register initialization.

#include "initreg_config.hpp"

#include <fmt/format.h>

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/ir/gls_timing.hpp"

namespace svpp::sim {

namespace {

inline constexpr uint64_t kFnv1aOffsetBasis = 14695981039346656037ULL;
inline constexpr uint64_t kFnv1aPrime = 1099511628211ULL;
inline constexpr uint64_t kGoldenRatio64 = 0x9e3779b97f4a7c15ULL;

[[nodiscard]] uint64_t Fnv1a64(std::string_view text) noexcept {
  uint64_t h = kFnv1aOffsetBasis;
  for (const char ch : text) {
    h ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
    h *= kFnv1aPrime;
  }
  return h;
}

[[nodiscard]] uint64_t SplitMix64Next(uint64_t& state) noexcept {
  uint64_t z = (state += kGoldenRatio64);
  z = (z ^ (z >> 30u)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27u)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31u);
}

[[nodiscard]] std::string_view TrimWs(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
    s.remove_prefix(1u);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1u);
  }
  return s;
}

[[nodiscard]] std::string_view StripLineComment(std::string_view line) noexcept {
  const size_t hash_pos = line.find('#');
  const size_t slash_pos = line.find("//");
  size_t cut = std::string_view::npos;
  if (hash_pos != std::string_view::npos) {
    cut = hash_pos;
  }
  if (slash_pos != std::string_view::npos && (cut == std::string_view::npos || slash_pos < cut)) {
    cut = slash_pos;
  }
  return (cut == std::string_view::npos) ? line : line.substr(0u, cut);
}

[[nodiscard]] std::vector<std::string_view> SplitTokens(std::string_view line) {
  std::vector<std::string_view> out;
  size_t pos = 0u;
  while (pos < line.size()) {
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
      ++pos;
    }
    if (pos >= line.size()) {
      break;
    }
    const size_t start = pos;
    while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t') {
      ++pos;
    }
    out.push_back(line.substr(start, pos - start));
  }
  return out;
}

[[nodiscard]] std::optional<InitRegMode> ParseInitRegModeToken(
    std::string_view s, bool allow_none = true) noexcept {
  if (allow_none && (s == "x" || s == "X")) {
    return InitRegMode::kNone;
  }
  return ParseInitRegMode(s, allow_none);
}

[[nodiscard]] std::optional<uint64_t> ParseStrictU64(std::string_view raw) noexcept {
  if (raw.empty()) {
    return std::nullopt;
  }
  uint64_t val = 0u;
  const char* begin = raw.data();
  const char* end = raw.data() + raw.size();
  const auto [ptr, ec] = std::from_chars(begin, end, val, 10);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return val;
}

/// Matches a single dot-delimited hierarchy segment (`*` and `?` never cross `.`).
[[nodiscard]] bool GlobMatchSegment(std::string_view pat, std::string_view seg) noexcept {
  size_t pi = 0u;
  size_t si = 0u;
  size_t star_p = std::string_view::npos;
  size_t star_s = 0u;
  while (si < seg.size()) {
    if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == seg[si])) {
      ++pi;
      ++si;
    } else if (pi < pat.size() && pat[pi] == '*') {
      star_p = pi++;
      star_s = si;
    } else if (star_p != std::string_view::npos) {
      pi = star_p + 1u;
      si = ++star_s;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == '*') {
    ++pi;
  }
  return pi == pat.size();
}

/// Matches `pat` against `text` strictly per `.`-separated segment (same segment count).
[[nodiscard]] bool GlobMatchHierPerSegment(std::string_view pat, std::string_view text) noexcept {
  size_t p_pos = 0u;
  size_t t_pos = 0u;
  while (true) {
    const size_t p_dot = pat.find('.', p_pos);
    const size_t t_dot = text.find('.', t_pos);
    const std::string_view p_seg =
        (p_dot == std::string_view::npos) ? pat.substr(p_pos) : pat.substr(p_pos, p_dot - p_pos);
    const std::string_view t_seg =
        (t_dot == std::string_view::npos) ? text.substr(t_pos) : text.substr(t_pos, t_dot - t_pos);
    if (!GlobMatchSegment(p_seg, t_seg)) {
      return false;
    }
    const bool p_end = (p_dot == std::string_view::npos);
    const bool t_end = (t_dot == std::string_view::npos);
    if (p_end || t_end) {
      return p_end && t_end;
    }
    p_pos = p_dot + 1u;
    t_pos = t_dot + 1u;
  }
}

[[nodiscard]] bool MatchScopeOrDescendant(std::string_view pat, std::string_view scope_path,
                                          uint32_t max_depth = 0u) noexcept {
  if (pat.empty() || scope_path.empty()) {
    return false;
  }
  auto match_root = [&](std::string_view candidate) noexcept {
    return (max_depth > 0u) ? GlobMatchHierPerSegment(pat, candidate)
                            : ir::GlobMatchHier(pat, candidate);
  };
  if (match_root(scope_path)) {
    return true;
  }
  if (max_depth == 1u) {
    return false;
  }
  for (size_t dot = scope_path.find('.'); dot != std::string_view::npos;
       dot = scope_path.find('.', dot + 1u)) {
    if (match_root(scope_path.substr(0u, dot))) {
      if (max_depth == 0u) {
        return true;
      }
      uint32_t levels_below = 0u;
      for (size_t k = dot; k < scope_path.size(); ++k) {
        if (scope_path[k] == '.') {
          ++levels_below;
        }
      }
      if (levels_below <= max_depth - 1u) {
        return true;
      }
    }
  }
  return false;
}

[[nodiscard]] std::string_view EffectiveInstanceScopePath(const ir::SimDesign& design,
                                                          ScopeId scope) noexcept {
  ScopeId cur = scope;
  for (uint32_t guard = 0u; guard < 64u && cur.IsValid() && cur.Index() < design.scopes.size();
       ++guard) {
    const ir::SimScope& sc = design.scopes[cur.Index()];
    if (!sc.module_name.empty() || !sc.parent.IsValid()) {
      return sc.full_path;
    }
    cur = sc.parent;
  }
  return {};
}

[[nodiscard]] std::string_view EffectiveScopeModuleName(const ir::SimDesign& design,
                                                        ScopeId scope) noexcept {
  ScopeId cur = scope;
  for (uint32_t guard = 0u; guard < 64u && cur.IsValid() && cur.Index() < design.scopes.size();
       ++guard) {
    const ir::SimScope& sc = design.scopes[cur.Index()];
    if (!sc.module_name.empty()) {
      return sc.module_name;
    }
    cur = sc.parent;
  }
  return {};
}

[[nodiscard]] bool MatchModuleTree(const ir::SimDesign& design, ScopeId scope,
                                   std::string_view pattern, uint32_t max_depth) noexcept {
  if (pattern.empty()) {
    return false;
  }
  ScopeId cur = scope;
  uint32_t mod_level = 0u;
  for (uint32_t guard = 0u; guard < 256u && cur.IsValid() && cur.Index() < design.scopes.size();
       ++guard) {
    const ir::SimScope& sc = design.scopes[cur.Index()];
    if (!sc.module_name.empty()) {
      ++mod_level;
      if (max_depth > 0u && mod_level > max_depth) {
        return false;
      }
      if (ir::GlobMatchHier(pattern, sc.module_name)) {
        return true;
      }
    }
    cur = sc.parent;
  }
  return false;
}

/// Replaces only `Bit4::kX` bits (`~val & xz`) in `base` according to `mode`, preserving any
/// explicit `0`, `1`, or `Z` bits and ensuring clean 2-state `0`/`1` output on initialized bits.
[[nodiscard]] Logic4 ApplyInitRegToLogic4(const Logic4& base, uint32_t width, bool is_signed,
                                          InitRegMode mode, uint64_t seed_state) {
  if (mode == InitRegMode::kNone || !base.HasX()) {
    return base;
  }
  const uint32_t eff_w = (width == 0u) ? 1u : width;
  const Logic4 sized =
      (base.Width() == eff_w && base.IsSigned() == is_signed) ? base : base.Resize(eff_w, is_signed);
  const size_t wc = WordCount(eff_w);
  const auto src_val = sized.ValWords();
  const auto src_xz = sized.XzWords();
  std::vector<uint32_t> dst_val(wc, 0u);
  std::vector<uint32_t> dst_xz(wc, 0u);

  uint64_t rng = seed_state;
  uint64_t rand64 = 0u;
  for (size_t w = 0u; w < wc; ++w) {
    const uint32_t v = (w < src_val.size()) ? src_val[w] : 0u;
    const uint32_t xz = (w < src_xz.size()) ? src_xz[w] : 0u;
    const uint32_t x_mask = (~v) & xz;
    uint32_t fill_word = 0u;
    if (mode == InitRegMode::kOne) {
      fill_word = 0xFFFF'FFFFu;
    } else if (mode == InitRegMode::kRandom) {
      if ((w & 1u) == 0u) {
        rand64 = SplitMix64Next(rng);
        fill_word = static_cast<uint32_t>(rand64 & 0xFFFF'FFFFULL);
      } else {
        fill_word = static_cast<uint32_t>(rand64 >> 32u);
      }
    }
    dst_val[w] = (v & ~x_mask) | (fill_word & x_mask);
    dst_xz[w] = xz & ~x_mask;
  }
  const uint32_t top_mask = TopWordMask(eff_w);
  dst_val[wc - 1u] &= top_mask;
  dst_xz[wc - 1u] &= top_mask;
  return Logic4::FromPlanes(eff_w, is_signed, std::move(dst_val), std::move(dst_xz));
}

}  // namespace

Result<InitRegConfig> ParseInitRegConfigString(std::string_view text,
                                               std::string_view virtual_name) {
  InitRegConfig cfg;
  size_t pos = 0u;
  uint32_t line_no = 0u;
  while (pos <= text.size()) {
    const size_t nl = text.find('\n', pos);
    const std::string_view raw_line =
        (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
    ++line_no;
    const std::string_view cleaned = TrimWs(StripLineComment(raw_line));
    if (!cleaned.empty()) {
      const auto toks = SplitTokens(cleaned);
      const std::string_view kw = toks[0];
      if (kw == "default") {
        if (toks.size() != 2u) {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption,
              fmt::format("{}:{}: 'default' directive expects 1 mode argument", virtual_name,
                          line_no)));
        }
        const auto m = ParseInitRegModeToken(toks[1], /*allow_none=*/true);
        if (!m.has_value()) {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption,
              fmt::format("{}:{}: invalid initreg mode '{}' (expected 0|1|random|none|noinit|x)",
                          virtual_name, line_no, toks[1])));
        }
        cfg.mode = *m;
        cfg.mode_explicit = true;
      } else if (kw == "instance" || kw == "module") {
        if (toks.size() != 3u) {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption,
              fmt::format("{}:{}: '{}' directive expects '<pattern> <mode>'", virtual_name, line_no,
                          kw)));
        }
        const auto m = ParseInitRegModeToken(toks[2], /*allow_none=*/true);
        if (!m.has_value()) {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption,
              fmt::format("{}:{}: invalid initreg mode '{}' (expected 0|1|random|none|noinit|x)",
                          virtual_name, line_no, toks[2])));
        }
        cfg.rules.push_back(InitRegRule{
            .kind = (kw == "module") ? InitRegRuleKind::kModule : InitRegRuleKind::kInstance,
            .pattern = std::string(toks[1]),
            .mode = *m,
            .max_depth = 0u,
            .line = line_no,
        });
      } else if (kw == "tree" || kw == "modtree") {
        const bool is_modtree = (kw == "modtree");
        if (toks.size() != 3u && toks.size() != 4u) {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption,
              fmt::format("{}:{}: '{}' directive expects '<pattern> [<depth>] <mode>'",
                          virtual_name, line_no, kw)));
        }
        const std::string_view pat_tok = toks[1];
        if (pat_tok.empty() || (!is_modtree && (pat_tok.front() == '.' || pat_tok.back() == '.' ||
                                                pat_tok.find("..") != std::string_view::npos))) {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption,
              fmt::format("{}:{}: invalid tree path '{}' (empty hierarchy segment)", virtual_name,
                          line_no, pat_tok)));
        }
        uint32_t max_depth = 0u;
        const std::string_view mode_tok = (toks.size() == 4u) ? toks[3] : toks[2];
        if (toks.size() == 4u) {
          const auto depth_u64 = ParseStrictU64(toks[2]);
          if (!depth_u64.has_value() ||
              *depth_u64 > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
            return std::unexpected(Error::Make(
                ErrorCode::kInvalidOption,
                fmt::format("{}:{}: invalid {} depth '{}' (expected non-negative 32-bit integer)",
                            virtual_name, line_no, kw, toks[2])));
          }
          max_depth = static_cast<uint32_t>(*depth_u64);
        }
        const auto m = ParseInitRegModeToken(mode_tok, /*allow_none=*/true);
        if (!m.has_value()) {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption,
              fmt::format("{}:{}: invalid initreg mode '{}' (expected 0|1|random|none|noinit|x)",
                          virtual_name, line_no, mode_tok)));
        }
        cfg.rules.push_back(InitRegRule{
            .kind = is_modtree ? InitRegRuleKind::kModuleTree : InitRegRuleKind::kTree,
            .pattern = std::string(toks[1]),
            .mode = *m,
            .max_depth = max_depth,
            .line = line_no,
        });
      } else {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidOption,
            fmt::format("{}:{}: unknown initreg config directive '{}' "
                        "(expected default|instance|module|tree|modtree)",
                        virtual_name, line_no, kw)));
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1u;
  }
  return cfg;
}

Result<InitRegConfig> ParseInitRegConfigFile(const std::filesystem::path& path) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec) || ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to open initreg config '{}'", path.string())));
  }
  if (std::filesystem::is_directory(path, ec) || ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("initreg config path '{}' is a directory", path.string())));
  }
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to open initreg config '{}'", path.string())));
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to read initreg config '{}'", path.string())));
  }
  return ParseInitRegConfigString(ss.str(), path.string());
}

namespace detail {

InitRegMode ResolvedInitRegPlan::ModeForScope(const ir::SimDesign& design, ScopeId scope,
                                              std::string_view full_path) const noexcept {
  InitRegMode eff = default_mode;
  if (rules.empty()) {
    return eff;
  }
  std::string_view scope_path;
  if (scope.IsValid() && scope.Index() < design.scopes.size()) {
    scope_path = design.scopes[scope.Index()].full_path;
  }
  const std::string_view inst_path = EffectiveInstanceScopePath(design, scope);
  const std::string_view mod_name = EffectiveScopeModuleName(design, scope);
  for (const InitRegRule& rule : rules) {
    bool matched = false;
    switch (rule.kind) {
      case InitRegRuleKind::kInstance:
        matched = (!scope_path.empty() && ir::GlobMatchHier(rule.pattern, scope_path)) ||
                  (!inst_path.empty() && inst_path != scope_path &&
                   ir::GlobMatchHier(rule.pattern, inst_path)) ||
                  (!full_path.empty() && ir::GlobMatchHier(rule.pattern, full_path));
        break;
      case InitRegRuleKind::kTree:
        matched = MatchScopeOrDescendant(rule.pattern, scope_path, rule.max_depth) ||
                  (!inst_path.empty() && inst_path != scope_path &&
                   MatchScopeOrDescendant(rule.pattern, inst_path, rule.max_depth));
        break;
      case InitRegRuleKind::kModule:
        matched = !mod_name.empty() && ir::GlobMatchHier(rule.pattern, mod_name);
        break;
      case InitRegRuleKind::kModuleTree:
        matched = MatchModuleTree(design, scope, rule.pattern, rule.max_depth);
        break;
    }
    if (matched) {
      eff = rule.mode;
    }
  }
  return eff;
}

Logic4 ResolvedInitRegPlan::InitSignalValue(const ir::SimDesign& design, const ir::SimSignal& sig,
                                            const Logic4& base_init) const {
  if (!active || sig.has_explicit_init || sig.net_kind != NetKind::kVar ||
      sig.backing_net.IsValid() || sig.is_user_nettype || !sig.four_state ||
      sig.hvl_kind != ir::HvlKind::kNone || sig.is_real || sig.is_shortreal || sig.is_const ||
      !base_init.HasX()) {
    return base_init;
  }
  const InitRegMode mode = ModeForScope(design, sig.scope, sig.full_path);
  if (mode == InitRegMode::kNone) {
    return base_init;
  }
  const uint64_t sig_seed = Fnv1a64(sig.full_path) ^ seed;
  return ApplyInitRegToLogic4(base_init, sig.width, sig.is_signed, mode, sig_seed);
}

InitRegMode ResolvedInitRegPlan::ModeForArray(const ir::SimDesign& design,
                                              const ir::SimArray& arr) const noexcept {
  if (!active || arr.net_kind != NetKind::kVar || !arr.elem_four_state ||
      arr.hvl_elem_kind != ir::HvlKind::kNone || arr.elem_is_real ||
      !arr.embedded_handle_offsets.empty() || arr.total_elems == 0u || !arr.elem_init.HasX()) {
    return InitRegMode::kNone;
  }
  return ModeForScope(design, arr.scope, arr.full_path);
}

Logic4 ResolvedInitRegPlan::InitArrayUniformValue(const ir::SimArray& arr,
                                                  InitRegMode mode) const {
  return ApplyInitRegToLogic4(arr.elem_init, arr.elem_width, arr.elem_signed, mode, 0u);
}

void ResolvedInitRegPlan::PopulateRandomArray(StateBuffer& state, ArrayId aid,
                                              const ir::SimArray& arr) const {
  const uint64_t base_hash = Fnv1a64(arr.full_path) ^ seed;
  for (uint32_t ei = 0u; ei < arr.total_elems; ++ei) {
    const uint64_t elem_seed = base_hash ^ (static_cast<uint64_t>(ei) * kGoldenRatio64);
    const Logic4 elem_val = ApplyInitRegToLogic4(arr.elem_init, arr.elem_width, arr.elem_signed,
                                                 InitRegMode::kRandom, elem_seed);
    (void)state.WriteArrayElem(aid, ei, elem_val);
  }
}

Result<ResolvedInitRegPlan> ResolveInitRegPlan(const RunOptions& options) {
  std::optional<InitRegMode> pa_mode;
  std::optional<uint64_t> pa_seed;
  std::optional<std::filesystem::path> pa_config;
  bool pa_implicit_random_from_seed = false;

  for (const std::string& raw_pa : options.plusargs) {
    std::string_view pa(raw_pa);
    if (!pa.empty() && pa.front() == '+') {
      pa.remove_prefix(1u);
    }
    const bool is_compat = pa.starts_with("vcs+initreg+");
    const bool is_native = !is_compat && pa.starts_with("initreg+");
    if (!is_compat && !is_native) {
      continue;
    }
    const std::string_view rest = pa.substr(is_compat ? 12u : 8u);
    if (rest.starts_with("seed+")) {
      const std::string_view sval = rest.substr(5u);
      const auto parsed = ParseStrictU64(sval);
      if (!parsed.has_value()) {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidOption,
            fmt::format("invalid +{}seed+ value '{}' (expected unsigned 64-bit integer)",
                        is_compat ? "vcs+initreg+" : "initreg+", sval)));
      }
      pa_seed = *parsed;
    } else if (rest.starts_with("config+")) {
      const std::string_view pval = rest.substr(7u);
      if (pval.empty()) {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidOption,
            fmt::format("missing path in '+{}config+' plusarg",
                        is_compat ? "vcs+initreg+" : "initreg+")));
      }
      pa_config = std::filesystem::path(pval);
    } else if (const auto m = ParseInitRegModeToken(rest, /*allow_none=*/true); m.has_value()) {
      pa_mode = *m;
    } else if (is_compat) {
      if (const auto parsed = ParseStrictU64(rest); parsed.has_value()) {
        pa_seed = *parsed;
        pa_implicit_random_from_seed = true;
      } else {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidOption,
            fmt::format("invalid +vcs+initreg+ plusarg '+{}' "
                        "(expected 0|1|random|<seed>|config+<path>)",
                        pa)));
      }
    } else {
      return std::unexpected(Error::Make(
          ErrorCode::kInvalidOption,
          fmt::format("invalid +initreg+ plusarg '+{}' (expected +initreg+0|1|random, "
                      "+initreg+seed+<N>, or +initreg+config+<path>)",
                      pa)));
    }
  }

  const InitRegConfig& cfg = options.initreg;
  ResolvedInitRegPlan plan;

  const bool has_explicit_seed = cfg.seed_explicit || cfg.seed != 1u;
  plan.seed = has_explicit_seed ? cfg.seed : pa_seed.value_or(cfg.seed);

  std::optional<std::filesystem::path> eff_cfg_path =
      cfg.config_path.has_value() ? cfg.config_path : pa_config;

  std::optional<InitRegMode> file_default_mode;
  if (eff_cfg_path.has_value()) {
    std::filesystem::path resolved = *eff_cfg_path;
    if (resolved.is_relative() && !options.work_dir.empty()) {
      resolved = options.work_dir / resolved;
    }
    SVPP_ASSIGN_OR_RETURN(InitRegConfig file_cfg, ParseInitRegConfigFile(resolved));
    if (file_cfg.mode_explicit) {
      file_default_mode = file_cfg.mode;
    }
    plan.rules.insert(plan.rules.end(), std::make_move_iterator(file_cfg.rules.begin()),
                      std::make_move_iterator(file_cfg.rules.end()));
  }
  plan.rules.insert(plan.rules.end(), cfg.rules.begin(), cfg.rules.end());

  const bool has_explicit_mode = cfg.mode_explicit || cfg.mode != InitRegMode::kNone;
  const bool has_config_or_rules = eff_cfg_path.has_value() || !plan.rules.empty();
  const bool implicit_random =
      (cfg.implicit_random_from_seed || pa_implicit_random_from_seed) && !has_config_or_rules;
  if (has_explicit_mode) {
    plan.default_mode = cfg.mode;
  } else if (pa_mode.has_value()) {
    plan.default_mode = *pa_mode;
  } else if (file_default_mode.has_value()) {
    plan.default_mode = *file_default_mode;
  } else if (implicit_random) {
    plan.default_mode = InitRegMode::kRandom;
  } else {
    plan.default_mode = InitRegMode::kNone;
  }

  plan.active = (plan.default_mode != InitRegMode::kNone) || !plan.rules.empty();
  return plan;
}

}  // namespace detail

}  // namespace svpp::sim
