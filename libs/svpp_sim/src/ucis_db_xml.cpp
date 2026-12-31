// =============================================================================
// ucis_db_xml.cpp — Minimal UCIS 1.0 XML DOM Parser & Instance Tree Decoder
// =============================================================================

/// @file ucis_db_xml.cpp
/// @brief Self-contained XML 1.0 recursive-descent parser (`-fno-exceptions`,
///        `-fno-rtti`, depth capped at 64) and `<instanceCoverages>` decoder
///        populating `UnifiedCoverageDb` from UCIS 1.0 XML elements.
///
/// Architecture & Invariants:
///   - `MiniXmlParser` skips processing instructions (`<?...?>`), comments
///     (`<!--...-->`), and DOCTYPE/declarations (`<!...>`); unescapes the 5
///     predefined XML entities (`&amp;`, `&lt;`, `&gt;`, `&quot;`, `&apos;`);
///     and validates matching start/end tags after stripping namespace prefixes.
///   - `ParseUcisInstanceCoverages` decodes nested `<instanceCoverages>`,
///     `<statementCoverage>`, `<branchCoverage>`, `<conditionCoverage>`,
///     `<toggleCoverage>`, `<fsmCoverage>`, and `<covergroupCoverage>` blocks
///     into `db.code` and `db.functional`.

#include <fmt/format.h>

#include <cctype>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ucis_internal.hpp"

namespace svpp::sim::detail {

namespace {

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

// Depth-bounded non-validating XML 1.0 parser returning `Result` on syntax errors.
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

}  // namespace

Result<std::unique_ptr<XmlElem>> ParseUcisXmlDocument(std::string_view src) {
  MiniXmlParser parser(src);
  return parser.ParseDocument();
}

void ParseUcisInstanceCoverages(const XmlElem& inst_node,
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
      ParseUcisInstanceCoverages(ch, file_map, db);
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
    } else if (ch.name == "assertionCoverage") {
      for (const XmlElem* asrt : ch.Children("assertion")) {
        AssertionCovItem item;
        item.label = asrt->Attr("name");
        item.kind = asrt->Attr("kind", "assert");
        item.is_concurrent = ParseBoolAttr(asrt->Attr("concurrent"), false);
        for (const XmlElem* bin : asrt->Children("assertionBin")) {
          const std::string bname = bin->Attr("name");
          uint64_t cnt = ParseU64(bin->Attr("coverageCount"), 0u);
          if (const XmlElem* c = bin->Child("contents");
              c != nullptr && bin->Attr("coverageCount").empty()) {
            cnt = ParseU64(c->Attr("coverageCount"), 0u);
          }
          if (bname == "attempts") {
            item.attempts += cnt;
          } else if (bname == "pass") {
            item.pass_count += cnt;
          } else if (bname == "vacuous") {
            item.vacuous_count += cnt;
          } else if (bname == "fail") {
            item.fail_count += cnt;
          } else if (bname == "cover") {
            item.cover_count += cnt;
          } else if (bname == "disabled") {
            item.disabled_count += cnt;
          } else if (bname == "killed") {
            item.killed_count += cnt;
          }
        }
        db.assertions.push_back(std::move(item));
      }
    } else if (ch.name == "covergroupCoverage") {
      const auto cg_instances = ch.Children("cgInstance");
      if (cg_instances.empty() && !ch.Children("coverpoint").empty()) {
        // Flat `<covergroupCoverage name="..."><coverpoint name="..."><bin name="..."
        // count="..."/>` emitted by `--lp-ucis` PST coverage.
        CovergroupSummary cgs;
        cgs.inst_name = ch.Attr("name");
        cgs.type_name = ch.Attr("alias");
        if (cgs.type_name.empty()) {
          cgs.type_name = cgs.inst_name;
        }
        for (const XmlElem* cp : ch.Children("coverpoint")) {
          CoverpointSummary cps;
          cps.name = cp->Attr("name");
          uint32_t cp_al = 1u;
          if (const XmlElem* opts = cp->Child("options")) {
            cps.weight = static_cast<uint32_t>(ParseU64(opts->Attr("weight"), 1u));
            cp_al = static_cast<uint32_t>(ParseU64(opts->Attr("at_least"), 1u));
          }
          for (const XmlElem* bn : cp->Children("bin")) {
            CoverageBinSummary bs;
            bs.name = bn->Attr("name");
            bs.at_least = cp_al;
            const std::string btype = bn->Attr("type");
            bs.is_ignore = (btype == "ignore");
            bs.is_illegal = (btype == "illegal");
            bs.excluded = ParseBoolAttr(bn->Attr("excluded"), false);
            bs.hits = ParseU64(bn->Attr("count"), 0u);
            cps.bins.push_back(std::move(bs));
          }
          for (const XmlElem* bn : cp->Children("coverpointBin")) {
            CoverageBinSummary bs;
            bs.name = bn->Attr("name");
            bs.at_least = cp_al;
            const std::string btype = bn->Attr("type");
            bs.is_ignore = (btype == "ignore");
            bs.is_illegal = (btype == "illegal");
            bs.excluded = ParseBoolAttr(bn->Attr("excluded"), false);
            uint64_t total_hits = ParseU64(bn->Attr("count"), 0u);
            for (const XmlElem* rn : bn->Children("range")) {
              if (const XmlElem* stat = rn->Child("contents")) {
                total_hits += ParseU64(stat->Attr("coverageCount"), 0u);
              }
            }
            bs.hits = total_hits;
            cps.bins.push_back(std::move(bs));
          }
          cgs.coverpoints.push_back(std::move(cps));
        }
        db.functional.covergroups.push_back(std::move(cgs));
      }
      for (const XmlElem* cg : cg_instances) {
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

}  // namespace svpp::sim::detail
