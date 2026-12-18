#include "svpp/sim/ucis_db.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <unordered_map>

namespace svpp::sim {

namespace {

[[nodiscard]] std::string EscapeXmlLocal(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8u);
  for (const char c : s) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      case '\'':
        out += "&apos;";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

[[nodiscard]] std::string UnescapeXml(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '&') {
      if (s.substr(i).starts_with("&amp;")) {
        out.push_back('&');
        i += 5u;
        continue;
      }
      if (s.substr(i).starts_with("&lt;")) {
        out.push_back('<');
        i += 4u;
        continue;
      }
      if (s.substr(i).starts_with("&gt;")) {
        out.push_back('>');
        i += 4u;
        continue;
      }
      if (s.substr(i).starts_with("&quot;")) {
        out.push_back('"');
        i += 6u;
        continue;
      }
      if (s.substr(i).starts_with("&apos;")) {
        out.push_back('\'');
        i += 6u;
        continue;
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

[[nodiscard]] std::string StripXmlNs(std::string_view name) {
  const size_t colon = name.find(':');
  return std::string(colon == std::string_view::npos ? name : name.substr(colon + 1u));
}

[[nodiscard]] uint64_t ParseU64(std::string_view s, uint64_t fallback = 0u) noexcept {
  uint64_t v = fallback;
  if (!s.empty()) {
    (void)std::from_chars(s.data(), s.data() + s.size(), v);
  }
  return v;
}

[[nodiscard]] int64_t ParseI64(std::string_view s, int64_t fallback = 0) noexcept {
  int64_t v = fallback;
  if (!s.empty()) {
    (void)std::from_chars(s.data(), s.data() + s.size(), v);
  }
  return v;
}

[[nodiscard]] bool ParseBoolAttr(std::string_view s, bool fallback = false) noexcept {
  if (s == "true" || s == "1") {
    return true;
  }
  if (s == "false" || s == "0") {
    return false;
  }
  return fallback;
}

[[nodiscard]] std::string_view ExclusionKindToStr(ExclusionKind k) noexcept {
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

[[nodiscard]] ExclusionKind ParseExclusionKindStr(std::string_view s) noexcept {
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

class MiniXmlParser {
 public:
  explicit MiniXmlParser(std::string_view src) : src_(src) {}

  [[nodiscard]] Result<std::unique_ptr<XmlElem>> ParseDocument() {
    SkipMisc();
    if (pos_ >= src_.size() || src_[pos_] != '<') {
      return std::unexpected(Error::Make(ErrorCode::kIo, "UCIS XML: missing root element"));
    }
    return ParseElement(0u);
  }

 private:
  static constexpr uint32_t kMaxDepth = 64u;

  void SkipWs() noexcept {
    while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_])) != 0) {
      ++pos_;
    }
  }

  void SkipMisc() noexcept {
    while (pos_ < src_.size()) {
      SkipWs();
      if (src_.substr(pos_).starts_with("<?")) {
        const size_t end = src_.find("?>", pos_ + 2u);
        pos_ = (end == std::string_view::npos) ? src_.size() : (end + 2u);
      } else if (src_.substr(pos_).starts_with("<!--")) {
        const size_t end = src_.find("-->", pos_ + 4u);
        pos_ = (end == std::string_view::npos) ? src_.size() : (end + 3u);
      } else if (src_.substr(pos_).starts_with("<!")) {
        const size_t end = src_.find('>', pos_ + 2u);
        pos_ = (end == std::string_view::npos) ? src_.size() : (end + 1u);
      } else {
        break;
      }
    }
  }

  [[nodiscard]] std::string ReadName() {
    const size_t start = pos_;
    while (pos_ < src_.size()) {
      const char c = src_[pos_];
      if (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-' || c == ':' ||
          c == '.') {
        ++pos_;
      } else {
        break;
      }
    }
    return std::string(src_.substr(start, pos_ - start));
  }

  [[nodiscard]] Result<std::unique_ptr<XmlElem>> ParseElement(uint32_t depth) {
    if (depth > kMaxDepth) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "UCIS XML: nesting depth exceeded"));
    }
    if (pos_ >= src_.size() || src_[pos_] != '<') {
      return std::unexpected(Error::Make(ErrorCode::kIo, "UCIS XML: expected '<'"));
    }
    ++pos_;
    const std::string raw_tag = ReadName();
    if (raw_tag.empty()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "UCIS XML: empty tag name"));
    }
    auto elem = std::make_unique<XmlElem>();
    elem->name = StripXmlNs(raw_tag);

    while (pos_ < src_.size()) {
      SkipWs();
      if (pos_ >= src_.size()) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "UCIS XML: unterminated start tag"));
      }
      if (src_[pos_] == '/' && pos_ + 1u < src_.size() && src_[pos_ + 1u] == '>') {
        pos_ += 2u;
        return elem;
      }
      if (src_[pos_] == '>') {
        ++pos_;
        break;
      }
      const std::string aname = StripXmlNs(ReadName());
      if (aname.empty()) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "UCIS XML: malformed attribute"));
      }
      SkipWs();
      if (pos_ >= src_.size() || src_[pos_] != '=') {
        return std::unexpected(Error::Make(ErrorCode::kIo, "UCIS XML: expected '=' in attribute"));
      }
      ++pos_;
      SkipWs();
      if (pos_ >= src_.size() || (src_[pos_] != '"' && src_[pos_] != '\'')) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "UCIS XML: expected quoted attribute value"));
      }
      const char q = src_[pos_++];
      const size_t vstart = pos_;
      while (pos_ < src_.size() && src_[pos_] != q) {
        ++pos_;
      }
      if (pos_ >= src_.size()) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "UCIS XML: unterminated attribute"));
      }
      const std::string aval = UnescapeXml(src_.substr(vstart, pos_ - vstart));
      ++pos_;  // closing quote
      elem->attrs.emplace_back(aname, aval);
    }

    while (pos_ < src_.size()) {
      const size_t tstart = pos_;
      while (pos_ < src_.size() && src_[pos_] != '<') {
        ++pos_;
      }
      if (pos_ > tstart) {
        std::string_view piece = src_.substr(tstart, pos_ - tstart);
        bool any_non_ws = false;
        for (const char c : piece) {
          if (std::isspace(static_cast<unsigned char>(c)) == 0) {
            any_non_ws = true;
            break;
          }
        }
        if (any_non_ws) {
          elem->text += UnescapeXml(piece);
        }
      }
      if (pos_ >= src_.size()) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "UCIS XML: unexpected EOF"));
      }
      if (src_.substr(pos_).starts_with("<!--")) {
        const size_t end = src_.find("-->", pos_ + 4u);
        pos_ = (end == std::string_view::npos) ? src_.size() : (end + 3u);
        continue;
      }
      if (src_.substr(pos_).starts_with("</")) {
        pos_ += 2u;
        const std::string close_tag = StripXmlNs(ReadName());
        SkipWs();
        if (pos_ < src_.size() && src_[pos_] == '>') {
          ++pos_;
        }
        if (close_tag != elem->name) {
          return std::unexpected(Error::Make(
              ErrorCode::kIo, fmt::format("UCIS XML: mismatched closing tag </{}> for <{}>",
                                          close_tag, elem->name)));
        }
        return elem;
      }
      SVPP_ASSIGN_OR_RETURN(auto child, ParseElement(depth + 1u));
      elem->children.push_back(std::move(child));
    }
    return elem;
  }

  std::string_view src_;
  size_t pos_ = 0;
};

void ParseInstanceCoverages(const XmlElem& inst_node,
                            const std::unordered_map<uint32_t, std::string>& file_map,
                            UnifiedCoverageDb& db) {
  auto resolve_file = [&](const XmlElem& el) -> std::pair<uint32_t, std::string> {
    const auto fid = static_cast<uint32_t>(ParseU64(el.Attr("file"), 0u));
    std::string fname = el.Attr("fileName");
    if (fname.empty()) {
      if (const auto it = file_map.find(fid); it != file_map.end()) {
        fname = it->second;
      } else {
        fname = fmt::format("<file:{}>", fid);
      }
    }
    return {fid, std::move(fname)};
  };

  for (const auto& ch_ptr : inst_node.children) {
    if (ch_ptr == nullptr) {
      continue;
    }
    const XmlElem& ch = *ch_ptr;
    if (ch.name == "instanceCoverages") {
      ParseInstanceCoverages(ch, file_map, db);
    } else if (ch.name == "statementCoverage") {
      for (const XmlElem* st : ch.Children("statementId")) {
        const auto [fid, fname] = resolve_file(*st);
        uint64_t hits = 0u;
        if (const XmlElem* cnt = st->Child("contents")) {
          hits = ParseU64(cnt->Attr("coverageCount"), 0u);
        }
        db.code.lines.push_back(LineCovItem{
            .file_id = fid,
            .file = fname,
            .line = static_cast<uint32_t>(ParseU64(st->Attr("line"), 0u)),
            .scope = st->Attr("scope"),
            .module_name = st->Attr("module"),
            .hits = hits,
            .excluded = ParseBoolAttr(st->Attr("excluded"), false),
        });
      }
    } else if (ch.name == "branchCoverage") {
      for (const XmlElem* br : ch.Children("branch")) {
        const auto [fid, fname] = resolve_file(*br);
        BranchCovItem bi;
        bi.file_id = fid;
        bi.file = fname;
        bi.line = static_cast<uint32_t>(ParseU64(br->Attr("line"), 0u));
        bi.scope = br->Attr("scope");
        bi.module_name = br->Attr("module");
        bi.kind = br->Attr("kind");
        bi.condition = br->Attr("condition");
        for (const XmlElem* arm : br->Children("branchBin")) {
          uint64_t hits = 0u;
          if (const XmlElem* cnt = arm->Child("contents")) {
            hits = ParseU64(cnt->Attr("coverageCount"), 0u);
          }
          bi.arms.push_back(BranchArmCov{
              .index = static_cast<uint32_t>(ParseU64(arm->Attr("index"), bi.arms.size())),
              .label = arm->Attr("name"),
              .hits = hits,
              .excluded = ParseBoolAttr(arm->Attr("excluded"), false),
          });
        }
        db.code.branches.push_back(std::move(bi));
      }
    } else if (ch.name == "conditionCoverage") {
      for (const XmlElem* cond : ch.Children("condition")) {
        const auto [fid, fname] = resolve_file(*cond);
        ConditionCovItem ci;
        ci.file_id = fid;
        ci.file = fname;
        ci.line = static_cast<uint32_t>(ParseU64(cond->Attr("line"), 0u));
        ci.scope = cond->Attr("scope");
        ci.module_name = cond->Attr("module");
        ci.kind = cond->Attr("kind");
        ci.expr = cond->Attr("expr");
        for (const XmlElem* a : cond->Children("atom")) {
          ci.atoms.push_back(ConditionAtomCov{
              .index = static_cast<uint32_t>(ParseU64(a->Attr("index"), ci.atoms.size())),
              .expr = a->Attr("expr"),
              .true_hits = ParseU64(a->Attr("trueHits"), 0u),
              .false_hits = ParseU64(a->Attr("falseHits"), 0u),
              .mcdc_covered = ParseBoolAttr(a->Attr("mcdc"), false),
              .excluded = ParseBoolAttr(a->Attr("excluded"), false),
          });
        }
        for (const XmlElem* r : cond->Children("evalRow")) {
          ci.eval_rows.push_back(ConditionEvalRow{
              .bits = static_cast<uint32_t>(ParseU64(r->Attr("bits"), 0u)),
              .mask = static_cast<uint32_t>(ParseU64(r->Attr("mask"), 0u)),
              .decision = ParseBoolAttr(r->Attr("decision"), false),
              .hits = ParseU64(r->Attr("coverageCount"), 0u),
          });
        }
        db.code.conditions.push_back(std::move(ci));
      }
    } else if (ch.name == "toggleCoverage") {
      for (const XmlElem* obj : ch.Children("toggleObject")) {
        const std::string s2s = obj->Attr("strict2State");
        if (!s2s.empty()) {
          db.code.strict_2state_toggle = ParseBoolAttr(s2s, true);
        }
        ToggleSignalCov ts;
        ts.full_path = obj->Attr("name");
        ts.scope = obj->Attr("scope");
        ts.module_name = obj->Attr("module");
        ts.width = static_cast<uint32_t>(ParseU64(obj->Attr("width"), 1u));
        for (const XmlElem* tb_el : obj->Children("toggleBit")) {
          ToggleBitCov tb;
          tb.bit = static_cast<uint32_t>(ParseU64(tb_el->Attr("bit"), ts.bits.size()));
          tb.excluded_01 = ParseBoolAttr(tb_el->Attr("excluded01"), false);
          tb.excluded_10 = ParseBoolAttr(tb_el->Attr("excluded10"), false);
          for (const XmlElem* bin : tb_el->Children("toggleBin")) {
            const std::string bname = bin->Attr("name");
            const uint64_t cnt = ParseU64(bin->Attr("coverageCount"), 0u);
            if (bname == "0->1") {
              tb.rise_01 = cnt;
            } else if (bname == "1->0") {
              tb.fall_10 = cnt;
            } else if (bname == "to_x") {
              tb.to_x = cnt;
            } else if (bname == "from_x") {
              tb.from_x = cnt;
            } else if (bname == "to_z") {
              tb.to_z = cnt;
            } else if (bname == "from_z") {
              tb.from_z = cnt;
            }
          }
          ts.bits.push_back(std::move(tb));
        }
        db.code.toggles.push_back(std::move(ts));
      }
    } else if (ch.name == "fsmCoverage") {
      for (const XmlElem* fm : ch.Children("fsm")) {
        FsmCovItem fi;
        fi.full_path = fm->Attr("name");
        fi.scope = fm->Attr("scope");
        fi.module_name = fm->Attr("module");
        std::unordered_map<std::string, uint64_t> state_val_by_name;
        for (const XmlElem* st : fm->Children("fsmState")) {
          uint64_t hits = 0u;
          if (const XmlElem* cnt = st->Child("contents")) {
            hits = ParseU64(cnt->Attr("coverageCount"), 0u);
          }
          const uint64_t val = ParseU64(st->Attr("value"), fi.states.size());
          const std::string sname = st->Attr("name");
          state_val_by_name[sname] = val;
          fi.states.push_back(FsmStateCov{
              .value = val,
              .name = sname,
              .hits = hits,
              .excluded = ParseBoolAttr(st->Attr("excluded"), false),
          });
        }
        for (const XmlElem* tr : fm->Children("fsmTransition")) {
          uint64_t hits = 0u;
          if (const XmlElem* cnt = tr->Child("contents")) {
            hits = ParseU64(cnt->Attr("coverageCount"), 0u);
          }
          const std::string fn = tr->Attr("from");
          const std::string tn = tr->Attr("to");
          const uint64_t fv = tr->Attr("fromVal").empty()
                                  ? (state_val_by_name.contains(fn) ? state_val_by_name[fn] : 0u)
                                  : ParseU64(tr->Attr("fromVal"), 0u);
          const uint64_t tv = tr->Attr("toVal").empty()
                                  ? (state_val_by_name.contains(tn) ? state_val_by_name[tn] : 0u)
                                  : ParseU64(tr->Attr("toVal"), 0u);
          fi.transitions.push_back(FsmTransitionCov{
              .from_val = fv,
              .to_val = tv,
              .from_name = fn,
              .to_name = tn,
              .hits = hits,
              .excluded = ParseBoolAttr(tr->Attr("excluded"), false),
          });
        }
        db.code.fsms.push_back(std::move(fi));
      }
    } else if (ch.name == "covergroupCoverage") {
      for (const XmlElem* cg : ch.Children("cgInstance")) {
        CovergroupSummary cgs;
        cgs.inst_name = cg->Attr("name");
        cgs.type_name = cg->Attr("alias");
        if (cgs.type_name.empty()) {
          if (const XmlElem* cgid = cg->Child("cgId")) {
            cgs.type_name = cgid->Attr("cgName");
          }
        }
        if (cgs.type_name.empty()) {
          cgs.type_name = cgs.inst_name;
        }
        if (const XmlElem* opts = cg->Child("options")) {
          cgs.weight = static_cast<uint32_t>(ParseU64(opts->Attr("weight"), 1u));
          cgs.goal = static_cast<uint32_t>(ParseU64(opts->Attr("goal"), 100u));
          cgs.at_least = static_cast<uint32_t>(ParseU64(opts->Attr("at_least"), 1u));
          cgs.auto_bin_max = static_cast<uint32_t>(ParseU64(opts->Attr("auto_bin_max"), 64u));
          cgs.per_instance = ParseBoolAttr(opts->Attr("per_instance"), false);
          cgs.merge_instances = ParseBoolAttr(opts->Attr("merge_instances"), false);
        }
        for (const XmlElem* cp : cg->Children("coverpoint")) {
          CoverpointSummary cps;
          cps.name = cp->Attr("name");
          uint32_t cp_al = cgs.at_least;
          if (const XmlElem* opts = cp->Child("options")) {
            cps.weight = static_cast<uint32_t>(ParseU64(opts->Attr("weight"), 1u));
            cp_al = static_cast<uint32_t>(ParseU64(opts->Attr("at_least"), cp_al));
          }
          for (const XmlElem* bn : cp->Children("coverpointBin")) {
            CoverageBinSummary bs;
            bs.name = bn->Attr("name");
            bs.at_least = cp_al;
            const std::string btype = bn->Attr("type");
            bs.is_ignore = (btype == "ignore");
            bs.is_illegal = (btype == "illegal");
            bs.excluded = ParseBoolAttr(bn->Attr("excluded"), false);
            uint64_t total_hits = 0u;
            for (const XmlElem* rn : bn->Children("range")) {
              const int64_t lo = ParseI64(rn->Attr("from"), 0);
              const int64_t hi = ParseI64(rn->Attr("to"), lo);
              bs.intervals.emplace_back(lo, hi);
              if (const XmlElem* stat = rn->Child("contents")) {
                total_hits += ParseU64(stat->Attr("coverageCount"), 0u);
              }
            }
            for (const XmlElem* sn : bn->Children("sequence")) {
              bs.is_transition = true;
              if (const XmlElem* stat = sn->Child("contents")) {
                total_hits += ParseU64(stat->Attr("coverageCount"), 0u);
              }
              std::string seq_str;
              for (const XmlElem* sv : sn->Children("seqValue")) {
                if (!seq_str.empty()) {
                  seq_str += " => ";
                }
                seq_str += sv->text;
              }
              if (!seq_str.empty()) {
                bs.sequences.push_back(std::move(seq_str));
              }
            }
            bs.hits = total_hits;
            cps.bins.push_back(std::move(bs));
          }
          cgs.coverpoints.push_back(std::move(cps));
        }
        for (const XmlElem* cx : cg->Children("cross")) {
          CrossSummary xs;
          xs.name = cx->Attr("name");
          uint32_t cx_al = cgs.at_least;
          if (const XmlElem* opts = cx->Child("options")) {
            xs.weight = static_cast<uint32_t>(ParseU64(opts->Attr("weight"), 1u));
            cx_al = static_cast<uint32_t>(ParseU64(opts->Attr("at_least"), cx_al));
          }
          for (const XmlElem* xb : cx->Children("crossBin")) {
            CoverageBinSummary xbs;
            xbs.name = xb->Attr("name");
            xbs.at_least = cx_al;
            const std::string btype = xb->Attr("type");
            xbs.is_ignore = (btype == "ignore");
            xbs.is_illegal = (btype == "illegal");
            xbs.excluded = ParseBoolAttr(xb->Attr("excluded"), false);
            if (const XmlElem* cnt = xb->Child("contents")) {
              xbs.hits = ParseU64(cnt->Attr("coverageCount"), 0u);
            }
            xs.bins.push_back(std::move(xbs));
          }
          cgs.crosses.push_back(std::move(xs));
        }
        db.functional.covergroups.push_back(std::move(cgs));
      }
    }
  }
}

}  // namespace

void RecomputeFunctionalCoverageSummaries(CoverageReport& report) {
  for (CovergroupSummary& cg : report.covergroups) {
    double wsum = 0.0;
    double wtot = 0.0;
    for (CoverpointSummary& cp : cg.coverpoints) {
      cp.covered_bins = 0u;
      cp.total_bins = 0u;
      cp.excluded_bins = 0u;
      for (const CoverageBinSummary& b : cp.bins) {
        if (b.is_ignore || b.is_illegal) {
          continue;
        }
        if (b.excluded) {
          ++cp.excluded_bins;
          continue;
        }
        ++cp.total_bins;
        if (b.hits >= std::max<uint32_t>(1u, b.at_least)) {
          ++cp.covered_bins;
        }
      }
      cp.coverage_pct =
          cp.total_bins > 0u
              ? (100.0 * static_cast<double>(cp.covered_bins) / static_cast<double>(cp.total_bins))
              : (cp.excluded_bins > 0u ? 100.0 : 0.0);
      wsum += cp.coverage_pct * static_cast<double>(cp.weight);
      wtot += static_cast<double>(cp.weight);
    }
    for (CrossSummary& cx : cg.crosses) {
      if (!cx.bins.empty()) {
        cx.covered_bins = 0u;
        cx.total_bins = 0u;
        cx.excluded_bins = 0u;
        for (const CoverageBinSummary& b : cx.bins) {
          if (b.is_ignore || b.is_illegal) {
            continue;
          }
          if (b.excluded) {
            ++cx.excluded_bins;
            continue;
          }
          ++cx.total_bins;
          if (b.hits >= std::max<uint32_t>(1u, b.at_least)) {
            ++cx.covered_bins;
          }
        }
        cx.coverage_pct = cx.total_bins > 0u ? (100.0 * static_cast<double>(cx.covered_bins) /
                                                static_cast<double>(cx.total_bins))
                                             : (cx.excluded_bins > 0u ? 100.0 : 0.0);
      }
      wsum += cx.coverage_pct * static_cast<double>(cx.weight);
      wtot += static_cast<double>(cx.weight);
    }
    cg.inst_coverage_pct = wtot > 0.0 ? (wsum / wtot) : 0.0;
    cg.type_coverage_pct = cg.inst_coverage_pct;
  }

  // Group by `type_name` to compute type-level coverage honoring `merge_instances`.
  std::map<std::string, std::vector<size_t>> by_type;
  for (size_t i = 0; i < report.covergroups.size(); ++i) {
    by_type[report.covergroups[i].type_name].push_back(i);
  }
  double total_wsum = 0.0;
  double total_wtot = 0.0;
  for (const auto& [tname, idxs] : by_type) {
    (void)tname;
    bool merge_insts = false;
    uint32_t type_weight = 1u;
    for (const size_t idx : idxs) {
      if (report.covergroups[idx].merge_instances) {
        merge_insts = true;
      }
      type_weight = report.covergroups[idx].weight;
    }
    double type_pct = 0.0;
    if (idxs.size() == 1u) {
      type_pct = report.covergroups[idxs[0]].inst_coverage_pct;
    } else if (merge_insts) {
      struct BinAgg {
        uint64_t hits = 0;
        uint32_t at_least = 1;
        bool all_excluded = true;
      };
      std::map<std::string, std::map<std::string, BinAgg>> cp_agg;
      std::map<std::string, uint32_t> cp_w;
      std::map<std::string, std::map<std::string, BinAgg>> cx_agg;
      std::map<std::string, uint32_t> cx_w;
      for (const size_t idx : idxs) {
        const CovergroupSummary& cg = report.covergroups[idx];
        for (const CoverpointSummary& cp : cg.coverpoints) {
          cp_w.try_emplace(cp.name, cp.weight);
          auto& bmap = cp_agg[cp.name];
          for (const CoverageBinSummary& b : cp.bins) {
            if (b.is_ignore || b.is_illegal) {
              continue;
            }
            auto& entry = bmap[b.name];
            entry.hits += b.hits;
            entry.at_least = std::max(entry.at_least, b.at_least);
            entry.all_excluded = entry.all_excluded && b.excluded;
          }
        }
        for (const CrossSummary& cx : cg.crosses) {
          cx_w.try_emplace(cx.name, cx.weight);
          auto& bmap = cx_agg[cx.name];
          for (const CoverageBinSummary& b : cx.bins) {
            if (b.is_ignore || b.is_illegal) {
              continue;
            }
            auto& entry = bmap[b.name];
            entry.hits += b.hits;
            entry.at_least = std::max(entry.at_least, b.at_least);
            entry.all_excluded = entry.all_excluded && b.excluded;
          }
        }
      }
      double wsum = 0.0;
      double wtot = 0.0;
      auto fold_map = [&](const std::map<std::string, std::map<std::string, BinAgg>>& agg,
                          const std::map<std::string, uint32_t>& weights) {
        for (const auto& [name, bmap] : agg) {
          uint64_t cov = 0u;
          uint64_t tot = 0u;
          uint64_t excl = 0u;
          for (const auto& [bn, ba] : bmap) {
            (void)bn;
            if (ba.all_excluded) {
              ++excl;
              continue;
            }
            ++tot;
            if (ba.hits >= std::max<uint32_t>(1u, ba.at_least)) {
              ++cov;
            }
          }
          const double pct = tot > 0u
                                 ? (100.0 * static_cast<double>(cov) / static_cast<double>(tot))
                                 : (excl > 0u ? 100.0 : 0.0);
          const uint32_t w = weights.at(name);
          wsum += pct * static_cast<double>(w);
          wtot += static_cast<double>(w);
        }
      };
      fold_map(cp_agg, cp_w);
      fold_map(cx_agg, cx_w);
      type_pct = wtot > 0.0 ? (wsum / wtot) : 0.0;
    } else {
      double wsum = 0.0;
      double wtot = 0.0;
      for (const size_t idx : idxs) {
        wsum += report.covergroups[idx].inst_coverage_pct *
                static_cast<double>(report.covergroups[idx].weight);
        wtot += static_cast<double>(report.covergroups[idx].weight);
      }
      type_pct = wtot > 0.0 ? (wsum / wtot) : 0.0;
    }
    for (const size_t idx : idxs) {
      report.covergroups[idx].type_coverage_pct = type_pct;
    }
    total_wsum += type_pct * static_cast<double>(type_weight);
    total_wtot += static_cast<double>(type_weight);
  }
  report.total_coverage_pct = total_wtot > 0.0 ? (total_wsum / total_wtot) : 0.0;
}

Result<UnifiedCoverageDb> ReadUnifiedUcisXml(std::string_view path) {
  std::ifstream in{std::string(path)};
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("ReadUnifiedUcisXml: failed to open '{}'", path)));
  }
  std::ostringstream buf;
  buf << in.rdbuf();
  const std::string content = buf.str();

  MiniXmlParser parser(content);
  SVPP_ASSIGN_OR_RETURN(auto root, parser.ParseDocument());
  if (root == nullptr || root->name != "UCIS") {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("ReadUnifiedUcisXml: '{}' is not a UCIS XML file", path)));
  }

  UnifiedCoverageDb db;
  db.test_name = std::filesystem::path(std::string(path)).stem().string();

  std::unordered_map<uint32_t, std::string> file_map;
  for (const XmlElem* sf_grp : root->Children("sourceFiles")) {
    for (const XmlElem* sf : sf_grp->Children("sourceFile")) {
      const auto fid = static_cast<uint32_t>(ParseU64(sf->Attr("id"), 0u));
      if (fid > 0u) {
        file_map[fid] = sf->Attr("fileName");
      }
    }
  }
  for (const XmlElem* hn : root->Children("historyNodes")) {
    const std::string ln = hn->Attr("logicalName");
    if (!ln.empty()) {
      db.merged_tests.push_back(ln);
    }
  }
  if (db.merged_tests.size() == 1u && db.merged_tests[0] != "svpp_unified") {
    db.test_name = db.merged_tests[0];
  }

  for (const XmlElem* inst : root->Children("instanceCoverages")) {
    ParseInstanceCoverages(*inst, file_map, db);
  }

  for (const XmlElem* excl_grp : root->Children("exclusions")) {
    for (const XmlElem* ex : excl_grp->Children("exclusion")) {
      db.applied_exclusions.push_back(ExclusionRule{
          .id = ex->Attr("id"),
          .kind = ParseExclusionKindStr(ex->Attr("kind")),
          .scope = ex->Attr("scope"),
          .target = ex->Attr("target"),
          .rationale = ex->Attr("rationale"),
          .author = ex->Attr("author"),
      });
    }
  }

  RecomputeFunctionalCoverageSummaries(db.functional);
  RecomputeCodeCoverageSummaries(db.code);
  return db;
}

Status WriteUnifiedUcisXml(const UnifiedCoverageDb& db, std::string_view path) {
  if (path.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "WriteUnifiedUcisXml: empty output path"));
  }
  SVPP_RETURN_IF_ERROR(WriteCodeCoverageUcisXml(
      db.code, path, db.functional.covergroups.empty() ? nullptr : &db.functional));

  if (db.applied_exclusions.empty() && db.merged_tests.size() <= 1u && db.test_name.empty()) {
    return OkStatus();
  }

  // Splice merged history nodes & exclusion audit block cleanly inside `</ucis:UCIS>`.
  std::ifstream in{std::string(path)};
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("WriteUnifiedUcisXml: re-read failed '{}'", path)));
  }
  std::ostringstream buf;
  buf << in.rdbuf();
  in.close();
  std::string xml = buf.str();

  std::ostringstream extra;
  if (db.merged_tests.size() > 1u) {
    uint32_t hid = 2u;
    for (const std::string& tn : db.merged_tests) {
      extra << "  <historyNodes historyNodeId=\"" << hid++ << "\" logicalName=\""
            << EscapeXmlLocal(tn) << "\"/>\n";
    }
  } else if (!db.test_name.empty()) {
    const std::string needle = R"(logicalName="svpp_unified")";
    const size_t pos = xml.find(needle);
    if (pos != std::string::npos) {
      xml.replace(pos, needle.size(),
                  fmt::format(R"(logicalName="{}")", EscapeXmlLocal(db.test_name)));
    }
  }
  if (!db.applied_exclusions.empty()) {
    extra << "  <exclusions>\n";
    for (const ExclusionRule& r : db.applied_exclusions) {
      extra << "    <exclusion id=\"" << EscapeXmlLocal(r.id) << "\" kind=\""
            << ExclusionKindToStr(r.kind) << "\" scope=\"" << EscapeXmlLocal(r.scope)
            << "\" target=\"" << EscapeXmlLocal(r.target) << "\" rationale=\""
            << EscapeXmlLocal(r.rationale) << "\" author=\"" << EscapeXmlLocal(r.author)
            << "\"/>\n";
    }
    extra << "  </exclusions>\n";
  }

  const std::string extra_str = extra.str();
  if (!extra_str.empty()) {
    const size_t close_pos = xml.rfind("</ucis:UCIS>");
    if (close_pos != std::string::npos) {
      xml.insert(close_pos, extra_str);
    }
  }

  std::ofstream out(std::string(path), std::ios::out | std::ios::trunc);
  if (!out.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("WriteUnifiedUcisXml: failed to open '{}'", path)));
  }
  out << xml;
  out.flush();
  if (!out.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("WriteUnifiedUcisXml: write failed '{}'", path)));
  }
  return OkStatus();
}

}  // namespace svpp::sim
