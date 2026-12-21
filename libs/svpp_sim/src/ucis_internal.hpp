// =============================================================================
// ucis_internal.hpp — Shared Private UCIS XML DOM & Waiver Codec Helpers
// =============================================================================

/// @file ucis_internal.hpp
/// @brief Shared internal XML DOM representation, attribute parsers, and
///        `ExclusionKind` string codecs used by `ucis_db.cpp`,
///        `ucis_db_xml.cpp`, and `ucis_exclusions.cpp`.
///
/// Invariants:
///   - `ParseUcisXmlDocument` enforces a hard nesting depth limit (`64`) and
///     strips XML namespace prefixes so callers query local element/attribute
///     names directly without exception or RTTI overhead.
///   - `ExclusionKindToStr` and `ParseExclusionKindStr` provide the single
///     canonical wire representation shared across UCIS XML and JSON waivers.

#pragma once

#include <charconv>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/sim/ucis_db.hpp"

namespace svpp::sim::detail {

[[nodiscard]] inline uint64_t ParseU64(std::string_view s, uint64_t fallback = 0u) noexcept {
  uint64_t v = fallback;
  if (!s.empty()) {
    (void)std::from_chars(s.data(), s.data() + s.size(), v);
  }
  return v;
}

[[nodiscard]] inline int64_t ParseI64(std::string_view s, int64_t fallback = 0) noexcept {
  int64_t v = fallback;
  if (!s.empty()) {
    (void)std::from_chars(s.data(), s.data() + s.size(), v);
  }
  return v;
}

[[nodiscard]] inline bool ParseBoolAttr(std::string_view s, bool fallback = false) noexcept {
  if (s == "true" || s == "1") {
    return true;
  }
  if (s == "false" || s == "0") {
    return false;
  }
  return fallback;
}

[[nodiscard]] inline std::string_view ExclusionKindToStr(ExclusionKind k) noexcept {
  switch (k) {
    case ExclusionKind::kInstance:
      return "instance";
    case ExclusionKind::kCoverpointBin:
      return "coverpoint_bin";
    case ExclusionKind::kCrossBin:
      return "cross_bin";
    case ExclusionKind::kLine:
      return "line";
    case ExclusionKind::kBranch:
      return "branch";
    case ExclusionKind::kCondition:
      return "condition";
    case ExclusionKind::kMcdc:
      return "mcdc";
    case ExclusionKind::kToggle:
      return "toggle";
    case ExclusionKind::kFsmState:
      return "fsm_state";
    case ExclusionKind::kFsmTransition:
      return "fsm_transition";
  }
  return "instance";
}

[[nodiscard]] inline ExclusionKind ParseExclusionKindStr(std::string_view s) noexcept {
  if (s == "coverpoint_bin") {
    return ExclusionKind::kCoverpointBin;
  }
  if (s == "cross_bin") {
    return ExclusionKind::kCrossBin;
  }
  if (s == "line") {
    return ExclusionKind::kLine;
  }
  if (s == "branch") {
    return ExclusionKind::kBranch;
  }
  if (s == "condition") {
    return ExclusionKind::kCondition;
  }
  if (s == "mcdc") {
    return ExclusionKind::kMcdc;
  }
  if (s == "toggle") {
    return ExclusionKind::kToggle;
  }
  if (s == "fsm_state") {
    return ExclusionKind::kFsmState;
  }
  if (s == "fsm_transition") {
    return ExclusionKind::kFsmTransition;
  }
  return ExclusionKind::kInstance;
}

/// Lightweight DOM element node parsed from a UCIS 1.0 XML document.
struct XmlElem {
  std::string name;
  std::vector<std::pair<std::string, std::string>> attrs;
  std::string text;
  std::vector<std::unique_ptr<XmlElem>> children;

  [[nodiscard]] std::string Attr(std::string_view key, std::string_view fallback = {}) const {
    for (const auto& [k, v] : attrs) {
      if (k == key) {
        return v;
      }
    }
    return std::string(fallback);
  }

  [[nodiscard]] const XmlElem* Child(std::string_view cname) const noexcept {
    for (const auto& ch : children) {
      if (ch != nullptr && ch->name == cname) {
        return ch.get();
      }
    }
    return nullptr;
  }

  [[nodiscard]] std::vector<const XmlElem*> Children(std::string_view cname) const {
    std::vector<const XmlElem*> out;
    for (const auto& ch : children) {
      if (ch != nullptr && ch->name == cname) {
        out.push_back(ch.get());
      }
    }
    return out;
  }
};

/// Parses a UCIS XML document into a namespace-stripped `XmlElem` tree.
[[nodiscard]] Result<std::unique_ptr<XmlElem>> ParseUcisXmlDocument(std::string_view src);

/// Recursively decodes `<instanceCoverages>` subtrees into `db`.
void ParseUcisInstanceCoverages(const XmlElem& inst_node,
                                const std::unordered_map<uint32_t, std::string>& file_map,
                                UnifiedCoverageDb& db);

}  // namespace svpp::sim::detail
