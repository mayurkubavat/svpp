/// @file dev_mcp_rung_6.cpp
/// @brief Rung 6 tools: Perses-style syntax-guided SystemVerilog reproducer reducer
///        (`svdev_reduce_repro`) and deterministic lexer-guided anonymizer with leak gate
///        (`svdev_anonymize_sv`) (`libs/svpp_dev_mcp`).

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dev_mcp_internal.hpp"
#include "sv/syntax/lexer.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::dev_mcp {

namespace {

struct ByteRange {
  size_t start = 0;
  size_t end = 0;
};

struct ReducePredicate {
  std::string kind;
  std::string match;
  std::optional<uint64_t> max_time;
};

size_t CountLines(std::string_view s) noexcept {
  if (s.empty()) return 0u;
  size_t n = 1u;
  for (size_t i = 0; i + 1u < s.size(); ++i) {
    if (s[i] == '\n') ++n;
  }
  return n;
}

bool ContainsMatch(std::string_view haystack, std::string_view needle) noexcept {
  return needle.empty() || haystack.find(needle) != std::string_view::npos;
}

bool EvaluatePredicate(const std::string& src, const ReducePredicate& pred,
                       const frontend::CompileOptions& base_copts) {
  sv::syntax::SourceManager sm;
  for (const auto& inc : base_copts.include_dirs) {
    sm.AddIncludeDir(inc);
  }
  const uint32_t fid = sm.AddBuffer("reduce_repro.sv", src);
  DiagnosticBag diags;

  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.initial_defines = base_copts.defines;
  pp_opts.vcs_compat_ops = base_copts.vcs_compat_ops;
  pp_opts.edition_policy = base_copts.edition_policy;
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sm, pp_opts);
  auto pp_res = pp.PreprocessFiles({fid});

  auto collect_diag_text = [&](const Error* fallback) {
    std::string txt;
    for (const Diagnostic& d : diags.Diagnostics()) {
      txt += std::string(DiagnosticCodeId(d.code)) + " " + d.message + "\n";
    }
    if (fallback != nullptr) {
      txt += fallback->Format() + "\n";
    }
    return txt;
  };

  if (!pp_res.has_value() || diags.HasErrors()) {
    return pred.kind == "parse_error" &&
           ContainsMatch(collect_diag_text(pp_res.has_value() ? nullptr : &pp_res.error()),
                         pred.match);
  }
  sv::syntax::FeatureFlags flags;
  flags.enable_crv = true;
  flags.enable_coverage = true;
  flags.edition = base_copts.lrm_edition;
  flags.edition_policy = base_copts.edition_policy;
  auto parse_res = sv::syntax::ParseTokens(*pp_res, flags, &sm, &diags);
  if (!parse_res.has_value() || diags.HasErrors()) {
    return pred.kind == "parse_error" &&
           ContainsMatch(collect_diag_text(parse_res.has_value() ? nullptr : &parse_res.error()),
                         pred.match);
  }
  if (pred.kind == "parse_error") return false;

  sv::sema::ElaborateOptions elab_opts;
  if (base_copts.top_module.has_value() && !base_copts.top_module->empty()) {
    elab_opts.top_module = *base_copts.top_module;
    elab_opts.top_modules.push_back(*base_copts.top_module);
  }
  elab_opts.sources = &sm;
  elab_opts.diagnostics = &diags;
  auto elab_res = sv::sema::Elaborate(*parse_res, elab_opts);
  if (!elab_res.has_value() || diags.HasErrors()) {
    return pred.kind == "elab_error" &&
           ContainsMatch(collect_diag_text(elab_res.has_value() ? nullptr : &elab_res.error()),
                         pred.match);
  }
  if (pred.kind == "elab_error") return false;

  auto low_res = frontend::LowerToIr(sm, *elab_res, &diags);
  if (!low_res.has_value() || diags.HasErrors()) {
    return pred.kind == "lower_error" &&
           ContainsMatch(collect_diag_text(low_res.has_value() ? nullptr : &low_res.error()),
                         pred.match);
  }
  if (pred.kind == "lower_error") return false;

  sim::RunOptions ropts;
  ropts.max_time = pred.max_time.value_or(100000u);
  if (pred.kind == "scalar_parallel_diff") {
    sim::Kernel k1(*low_res, ropts);
    auto r1 = k1.Run();
    sim::RunOptions popts = ropts;
    popts.backend = sim::BackendKind::kCpuParallel;
    popts.threads = 4u;
    sim::Kernel k2(*low_res, popts);
    auto r2 = k2.Run();
    if (!r1.has_value() || !r2.has_value()) {
      return r1.has_value() != r2.has_value();
    }
    if (r1->stdout_text != r2->stdout_text || r1->end_time != r2->end_time) {
      return true;
    }
    for (size_t i = 0; i < low_res->signals.size(); ++i) {
      const SignalId sid(static_cast<uint32_t>(i));
      const auto v1 = k1.State().ReadEffective(sid);
      const auto v2 = k2.State().ReadEffective(sid);
      if (v1.has_value() && v2.has_value() && v1->FormatCompactSv() != v2->FormatCompactSv()) {
        return true;
      }
    }
    return false;
  }

  sim::Kernel kernel(*low_res, ropts);
  auto run_res = kernel.Run();
  if (!run_res.has_value()) {
    if (pred.kind == "runtime_error") {
      return ContainsMatch(run_res.error().Format(), pred.match);
    }
    return false;
  }
  if (pred.kind == "fatal") {
    return run_res->fatal_count > 0u && ContainsMatch(run_res->stdout_text, pred.match);
  }
  if (pred.kind == "assert_fail") {
    if (run_res->assertions_failed == 0u) {
      return false;
    }
    if (pred.match.empty() || ContainsMatch(run_res->stdout_text, pred.match)) {
      return true;
    }
    for (const auto& ev : run_res->assertion_events) {
      if (ev.outcome == sim::AssertionOutcome::kFail &&
          (ContainsMatch(ev.label, pred.match) || ContainsMatch(ev.message, pred.match))) {
        return true;
      }
    }
    return false;
  }
  if (pred.kind == "stdout_contains") {
    return ContainsMatch(run_res->stdout_text, pred.match);
  }
  return false;
}

bool IsDirectMainFileLoc(sv::SourceLoc loc, uint32_t main_fid) noexcept {
  return loc.IsKnown() && loc.file == main_fid && loc.expansion_file == 0u;
}

bool IsDirectMainFileSpan(const sv::SourceSpan& span, uint32_t main_fid,
                          size_t src_size) noexcept {
  return IsDirectMainFileLoc(span.start, main_fid) && IsDirectMainFileLoc(span.end, main_fid) &&
         span.end_offset > span.start_offset && span.end_offset <= src_size;
}

size_t LocToByteOffset(const sv::syntax::SourceFile* sf, sv::SourceLoc loc,
                       uint32_t main_fid) noexcept {
  if (sf == nullptr || !IsDirectMainFileLoc(loc, main_fid) || loc.line == 0u ||
      loc.line > sf->line_offsets.size()) {
    return std::string::npos;
  }
  const size_t base = sf->line_offsets[loc.line - 1u];
  const size_t col = (loc.column > 0u) ? static_cast<size_t>(loc.column - 1u) : 0u;
  return std::min(base + col, sf->content.size());
}

ByteRange ExpandToWholeLines(std::string_view src, ByteRange r) noexcept {
  if (r.start >= r.end || r.end > src.size()) {
    return r;
  }
  size_t s = r.start;
  while (s > 0u && (src[s - 1u] == ' ' || src[s - 1u] == '\t')) {
    --s;
  }
  size_t e = r.end;
  while (e < src.size() && (src[e] == ' ' || src[e] == '\t' || src[e] == '\r')) {
    ++e;
  }
  if (e < src.size() && src[e] == '\n' && (s == 0u || src[s - 1u] == '\n')) {
    ++e;
    r.start = s;
    r.end = e;
  }
  return r;
}

bool IsBlockOpen(sv::syntax::TokenKind k, const std::vector<sv::syntax::Token>& t,
                 size_t i) noexcept {
  using TK = sv::syntax::TokenKind;
  if (k == TK::kKwInterface) {
    return i + 1u >= t.size() || t[i + 1u].kind != TK::kKwClass;
  }
  return k == TK::kKwBegin || k == TK::kKwFork || k == TK::kKwCase || k == TK::kKwCasex ||
         k == TK::kKwCasez || k == TK::kKwGenerate || k == TK::kKwFunction || k == TK::kKwTask ||
         k == TK::kKwClass || k == TK::kKwProperty || k == TK::kKwSequence ||
         k == TK::kKwCovergroup || k == TK::kKwClocking || k == TK::kKwModule ||
         k == TK::kKwProgram;
}

bool IsBlockClose(sv::syntax::TokenKind k) noexcept {
  using TK = sv::syntax::TokenKind;
  return k == TK::kKwEnd || k == TK::kKwJoin || k == TK::kKwJoinAny || k == TK::kKwJoinNone ||
         k == TK::kKwEndcase || k == TK::kKwEndgenerate || k == TK::kKwEndfunction ||
         k == TK::kKwEndtask || k == TK::kKwEndclass || k == TK::kKwEndproperty ||
         k == TK::kKwEndsequence || k == TK::kKwEndgroup || k == TK::kKwEndclocking ||
         k == TK::kKwEndmodule || k == TK::kKwEndprogram || k == TK::kKwEndinterface;
}

std::optional<ByteRange> ScanTokenItemSpan(const std::vector<sv::syntax::Token>& tokens,
                                           size_t start_byte) noexcept {
  using TK = sv::syntax::TokenKind;
  if (start_byte == std::string::npos) {
    return std::nullopt;
  }
  size_t idx = 0;
  while (idx < tokens.size() && !tokens[idx].IsEof() &&
         tokens[idx].byte_offset + tokens[idx].byte_length <= start_byte) {
    ++idx;
  }
  if (idx >= tokens.size() || tokens[idx].IsEof()) {
    return std::nullopt;
  }
  int paren = 0, brace = 0, bracket = 0, block = 0;
  const TK first_k = tokens[idx].kind;
  const bool is_dpi = (first_k == TK::kKwImport || first_k == TK::kKwExport) &&
                      (idx + 1u < tokens.size() && tokens[idx + 1u].kind == TK::kStringLiteral);
  bool saw_fwd =
      first_k == TK::kKwTypedef || first_k == TK::kKwExtern || first_k == TK::kKwPure || is_dpi;
  const size_t real_start = std::min(start_byte, static_cast<size_t>(tokens[idx].byte_offset));
  for (size_t i = idx; i < tokens.size() && !tokens[i].IsEof(); ++i) {
    const TK k = tokens[i].kind;
    const bool top = (block == 0 && paren == 0 && brace == 0 && bracket == 0);
    if (top && (k == TK::kKwExtern || k == TK::kKwPure)) {
      saw_fwd = true;
    }
    if (k == TK::kLParen) ++paren;
    else if (k == TK::kRParen && paren > 0) --paren;
    else if (k == TK::kLBrace || k == TK::kTickLBrace) ++brace;
    else if (k == TK::kRBrace && brace > 0) --brace;
    else if (k == TK::kLBracket) ++bracket;
    else if (k == TK::kRBracket && bracket > 0) --bracket;
    else if (!saw_fwd && IsBlockOpen(k, tokens, i)) ++block;
    else if (!saw_fwd && IsBlockClose(k)) {
      if (block > 0) --block;
      if (paren == 0 && brace == 0 && bracket == 0 && block == 0) {
        size_t end_b = static_cast<size_t>(tokens[i].byte_offset + tokens[i].byte_length);
        if (i + 2u < tokens.size() && tokens[i + 1u].kind == TK::kColon &&
            tokens[i + 2u].kind == TK::kIdent) {
          end_b = static_cast<size_t>(tokens[i + 2u].byte_offset + tokens[i + 2u].byte_length);
        }
        return ByteRange{real_start, end_b};
      }
    } else if (k == TK::kSemicolon && top) {
      return ByteRange{real_start,
                       static_cast<size_t>(tokens[i].byte_offset + tokens[i].byte_length)};
    }
  }
  return std::nullopt;
}

size_t RewindDeclQualifiers(const std::vector<sv::syntax::Token>& tokens,
                            size_t start_byte) noexcept {
  size_t idx = 0;
  while (idx < tokens.size() && !tokens[idx].IsEof() &&
         tokens[idx].byte_offset + tokens[idx].byte_length <= start_byte) {
    ++idx;
  }
  size_t res = start_byte;
  while (idx > 0u) {
    const auto k = tokens[idx - 1u].kind;
    using TK = sv::syntax::TokenKind;
    if (k == TK::kKwExtern || k == TK::kKwPure || k == TK::kKwVirtual || k == TK::kKwStatic ||
        k == TK::kKwAutomatic || k == TK::kKwConst || k == TK::kKwVar || k == TK::kKwLocal ||
        k == TK::kKwProtected || k == TK::kKwRand || k == TK::kKwRandc ||
        (k == TK::kKwInterface && idx < tokens.size() && tokens[idx].kind == TK::kKwClass)) {
      res = static_cast<size_t>(tokens[--idx].byte_offset);
      continue;
    }
    break;
  }
  return res;
}

std::optional<ByteRange> ComputeModuleItemSpan(const sv::syntax::SourceFile* sf, uint32_t main_fid,
                                               size_t src_size,
                                               const std::vector<sv::syntax::Token>& tokens,
                                               const sv::syntax::ModuleItem& mi) noexcept {
  if (const auto* vd = std::get_if<sv::syntax::VarDecl>(&mi.node)) {
    if (!IsDirectMainFileLoc(vd->loc, main_fid)) {
      return std::nullopt;
    }
    const sv::SourceLoc base =
        IsDirectMainFileLoc(vd->type.loc, main_fid) ? vd->type.loc : vd->loc;
    const size_t st = LocToByteOffset(sf, base, main_fid);
    if (st != std::string::npos) {
      return ScanTokenItemSpan(tokens, RewindDeclQualifiers(tokens, st));
    }
    return std::nullopt;
  }
  if (const auto* sub = std::get_if<sv::syntax::SubprogramDecl>(&mi.node)) {
    if (sub->span.IsKnown()) {
      return IsDirectMainFileSpan(sub->span, main_fid, src_size)
                 ? std::optional<ByteRange>(
                       ByteRange{RewindDeclQualifiers(tokens, sub->span.start_offset),
                                 sub->span.end_offset})
                 : std::nullopt;
    }
  } else if (const auto* cls = std::get_if<sv::syntax::ClassDecl>(&mi.node)) {
    if (cls->span.IsKnown()) {
      return IsDirectMainFileSpan(cls->span, main_fid, src_size)
                 ? std::optional<ByteRange>(
                       ByteRange{RewindDeclQualifiers(tokens, cls->span.start_offset),
                                 cls->span.end_offset})
                 : std::nullopt;
    }
  } else if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&mi.node)) {
    if (!IsDirectMainFileLoc(proc->loc, main_fid)) {
      return std::nullopt;
    }
    const size_t st = LocToByteOffset(sf, proc->loc, main_fid);
    if (st != std::string::npos && proc->body != nullptr &&
        IsDirectMainFileSpan(proc->body->span, main_fid, src_size) &&
        proc->body->span.end_offset > st) {
      return ByteRange{st, proc->body->span.end_offset};
    }
  }
  const size_t st = LocToByteOffset(sf, mi.loc, main_fid);
  return st == std::string::npos ? std::nullopt
                                 : ScanTokenItemSpan(tokens, RewindDeclQualifiers(tokens, st));
}

void AppendForwardTypedefSpans(const std::vector<sv::syntax::Token>& tokens, std::string_view src,
                               std::vector<ByteRange>& out) {
  using TK = sv::syntax::TokenKind;
  for (size_t i = 0; i + 2u < tokens.size() && !tokens[i].IsEof(); ++i) {
    if (tokens[i].kind != TK::kKwTypedef) {
      continue;
    }
    size_t j = i + 1u;
    if (j + 2u < tokens.size() && tokens[j].kind == TK::kKwInterface &&
        tokens[j + 1u].kind == TK::kKwClass) {
      j += 2u;
    } else if (tokens[j].kind == TK::kKwClass || tokens[j].kind == TK::kKwStruct ||
               tokens[j].kind == TK::kKwUnion || tokens[j].kind == TK::kKwEnum ||
               tokens[j].kind == TK::kKwInterface) {
      ++j;
    }
    if (j + 1u < tokens.size() && tokens[j].kind == TK::kIdent &&
        tokens[j + 1u].kind == TK::kSemicolon) {
      const size_t s = static_cast<size_t>(tokens[i].byte_offset);
      const size_t e = static_cast<size_t>(tokens[j + 1u].byte_offset + tokens[j + 1u].byte_length);
      if (e <= src.size()) {
        out.push_back(ExpandToWholeLines(src, ByteRange{s, e}));
      }
      i = j + 1u;
    }
  }
}

struct StmtEdit {
  size_t start = 0;
  size_t end = 0;
  std::string replacement;
};

void CollectStmtEdits(const sv::syntax::Stmt* stmt, std::string_view src, uint32_t main_fid,
                      std::vector<StmtEdit>& edits) {
  if (stmt == nullptr) {
    return;
  }
  if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&stmt->node)) {
    for (const auto& lv : blk->local_vars) {
      if (IsDirectMainFileSpan(lv.span, main_fid, src.size())) {
        const ByteRange r = ExpandToWholeLines(src, {lv.span.start_offset, lv.span.end_offset});
        edits.push_back(StmtEdit{r.start, r.end, ""});
      }
    }
    for (const auto& ch : blk->stmts) {
      if (ch == nullptr) continue;
      if (IsDirectMainFileSpan(ch->span, main_fid, src.size())) {
        const ByteRange r = ExpandToWholeLines(src, {ch->span.start_offset, ch->span.end_offset});
        edits.push_back(StmtEdit{r.start, r.end, ""});
      }
      CollectStmtEdits(ch.get(), src, main_fid, edits);
    }
  } else if (const auto* ifs = std::get_if<sv::syntax::IfStmt>(&stmt->node)) {
    auto add_branch = [&](const sv::syntax::Stmt* br) {
      if (br != nullptr && IsDirectMainFileSpan(br->span, main_fid, src.size())) {
        edits.push_back(StmtEdit{
            stmt->span.start_offset, stmt->span.end_offset,
            std::string(src.substr(br->span.start_offset,
                                   br->span.end_offset - br->span.start_offset))});
      }
    };
    if (IsDirectMainFileSpan(stmt->span, main_fid, src.size())) {
      add_branch(ifs->then_branch.get());
      add_branch(ifs->else_branch.get());
    }
    CollectStmtEdits(ifs->then_branch.get(), src, main_fid, edits);
    CollectStmtEdits(ifs->else_branch.get(), src, main_fid, edits);
  } else {
    const sv::syntax::Stmt* body = nullptr;
    if (const auto* ev = std::get_if<sv::syntax::EventCtrlStmt>(&stmt->node)) body = ev->body.get();
    else if (const auto* dl = std::get_if<sv::syntax::DelayStmt>(&stmt->node)) body = dl->body.get();
    else if (const auto* fs = std::get_if<sv::syntax::ForStmt>(&stmt->node)) body = fs->body.get();
    else if (const auto* ws = std::get_if<sv::syntax::WhileStmt>(&stmt->node)) body = ws->body.get();
    else if (const auto* rs = std::get_if<sv::syntax::RepeatStmt>(&stmt->node)) body = rs->body.get();
    else if (const auto* fr = std::get_if<sv::syntax::ForeverStmt>(&stmt->node)) body = fr->body.get();
    CollectStmtEdits(body, src, main_fid, edits);
  }
}

std::string StripCommentsAndBlankLines(std::string_view src) {
  sv::syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer("strip.sv", std::string(src));
  DiagnosticBag diags;
  auto lex_res = sv::syntax::LexBuffer(sm, fid, 0u, 0u, &diags,
                                       sv::syntax::LexOptions{.capture_trivia = true});
  if (!lex_res.has_value()) {
    return std::string(src);
  }
  std::string out;
  out.reserve(src.size());
  for (const auto& tok : *lex_res) {
    bool stripped_block = false;
    bool emitted_ws = false;
    for (const auto& tr : tok.leading_trivia) {
      if (tr.kind == sv::syntax::TriviaKind::kLineComment) {
        continue;
      }
      if (tr.kind == sv::syntax::TriviaKind::kBlockComment) {
        stripped_block = true;
        continue;
      }
      if (tr.kind == sv::syntax::TriviaKind::kWhitespace ||
          tr.kind == sv::syntax::TriviaKind::kNewline) {
        emitted_ws = true;
      }
      out += tr.text;
    }
    if (tok.IsEof()) {
      break;
    }
    if (stripped_block && !emitted_ws && !out.empty() &&
        std::isspace(static_cast<unsigned char>(out.back())) == 0) {
      out.push_back(' ');
    }
    if (!tok.raw_text.empty()) {
      out.append(std::string_view(tok.raw_text));
    } else {
      out += tok.text;
    }
  }
  // Collapse blank and trailing-whitespace lines.
  std::string clean;
  clean.reserve(out.size());
  size_t pos = 0;
  while (pos < out.size()) {
    size_t nl = out.find('\n', pos);
    const size_t end = (nl == std::string::npos) ? out.size() : nl;
    std::string_view line(out.data() + pos, end - pos);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
      line.remove_suffix(1u);
    }
    if (!base::TrimAscii(line).empty()) {
      clean.append(line);
      clean.push_back('\n');
    }
    pos = (nl == std::string::npos) ? out.size() : (nl + 1u);
  }
  return clean;
}

Result<std::string> HandleReduceRepro(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  std::string source;
  frontend::CompileOptions copts;
  if (const auto s = GetOptStr(args, "source"); s.has_value()) {
    source = *s;
  } else {
    SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
    SVPP_RETURN_IF_ERROR(sess->RefreshIfStale());
    SVPP_ASSIGN_OR_RETURN(source, sess->ReadCombinedSource());
    copts = sess->BuildCompileOptions();
  }
  for (const std::string& inc : GetStrArray(args, "includes")) {
    copts.include_dirs.emplace_back(inc);
  }
  for (const std::string& inc : GetStrArray(args, "include_dirs")) {
    copts.include_dirs.emplace_back(inc);
  }
  for (auto& [k, v] : GetStrMap(args, "defines")) {
    copts.defines[k] = std::move(v);
  }
  if (const auto top = GetOptStr(args, "top"); top.has_value() && !top->empty()) {
    copts.top_module = *top;
  }

  yyjson_val* pred_obj = yyjson_obj_get(args, "predicate");
  if (pred_obj == nullptr || !yyjson_is_obj(pred_obj)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "svdev_reduce_repro requires 'predicate' object"));
  }
  const auto pkind = GetOptStr(pred_obj, "kind");
  if (!pkind.has_value() || pkind->empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "predicate requires 'kind' string"));
  }
  ReducePredicate pred{
      .kind = *pkind,
      .match = GetOptStr(pred_obj, "match").value_or(""),
      .max_time = GetOptU64(pred_obj, "max_time"),
  };
  const uint64_t max_iters =
      std::clamp<uint64_t>(GetOptU64(args, "max_iterations").value_or(80u), 1u, 500u);
  const uint64_t max_wall_ms =
      std::min<uint64_t>(GetOptU64(args, "max_wall_ms").value_or(30000u), 600000u);

  if (!EvaluatePredicate(source, pred, copts)) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("initial source does not satisfy predicate '{}'", pred.kind)));
  }

  const auto start_tp = std::chrono::steady_clock::now();
  const auto deadline =
      start_tp + std::chrono::milliseconds(static_cast<int64_t>(max_wall_ms));
  bool wall_time_exceeded = false;
  auto deadline_reached = [&]() -> bool {
    if (std::chrono::steady_clock::now() >= deadline) {
      wall_time_exceeded = true;
      return true;
    }
    return false;
  };

  const size_t orig_lines = CountLines(source);
  const size_t orig_bytes = source.size();
  std::string current = source;
  uint64_t iterations = 0;

  auto try_edit = [&](size_t start, size_t end, std::string_view repl) -> bool {
    if (iterations >= max_iters || deadline_reached() || start >= end || end > current.size()) {
      return false;
    }
    if (repl.size() >= (end - start)) {
      return false;
    }
    std::string candidate;
    candidate.reserve(current.size() - (end - start) + repl.size());
    candidate.append(current, 0u, start);
    candidate.append(repl);
    candidate.append(current, end, std::string::npos);
    ++iterations;
    if (EvaluatePredicate(candidate, pred, copts)) {
      current = std::move(candidate);
      return true;
    }
    return false;
  };

  auto parse_current = [&](sv::syntax::SourceManager& sm, uint32_t& out_fid,
                           std::vector<sv::syntax::Token>& tokens,
                           sv::syntax::CompilationUnit& unit) -> bool {
    for (const auto& inc : copts.include_dirs) {
      sm.AddIncludeDir(inc);
    }
    out_fid = sm.AddBuffer("reduce_ast.sv", current);
    DiagnosticBag d;
    auto lex_r = sv::syntax::LexBuffer(
        sm, out_fid, 0u, 0u, &d,
        sv::syntax::LexOptions{.capture_trivia = false,
                               .vcs_compat_ops = copts.vcs_compat_ops,
                               .keyword_edition = copts.lrm_edition});
    if (!lex_r.has_value()) {
      return false;
    }
    tokens = std::move(*lex_r);
    sv::syntax::PreprocessOptions pp_o;
    pp_o.initial_defines = copts.defines;
    pp_o.vcs_compat_ops = copts.vcs_compat_ops;
    pp_o.edition_policy = copts.edition_policy;
    pp_o.diagnostics = &d;
    sv::syntax::Preprocessor pp(sm, pp_o);
    auto pp_r = pp.PreprocessFiles({out_fid});
    if (!pp_r.has_value()) {
      return false;
    }
    sv::syntax::FeatureFlags flags;
    flags.enable_crv = true;
    flags.enable_coverage = true;
    flags.edition = copts.lrm_edition;
    flags.edition_policy = copts.edition_policy;
    auto pr = sv::syntax::ParseTokensRecovering(*pp_r, flags, &sm, d);
    unit = std::move(pr.unit);
    return true;
  };

  auto run_fixpoint_edits = [&](auto&& collect_fn) -> bool {
    bool any_changed = false;
    bool progress = true;
    while (progress && iterations < max_iters && !deadline_reached()) {
      progress = false;
      sv::syntax::SourceManager sm;
      uint32_t fid = 0;
      std::vector<sv::syntax::Token> tokens;
      sv::syntax::CompilationUnit unit;
      if (!parse_current(sm, fid, tokens, unit)) {
        break;
      }
      std::vector<StmtEdit> edits;
      collect_fn(sm.GetFile(fid), fid, tokens, unit, edits);
      std::sort(edits.begin(), edits.end(),
                [](const StmtEdit& a, const StmtEdit& b) { return a.start > b.start; });
      for (const StmtEdit& e : edits) {
        if (deadline_reached()) {
          break;
        }
        if (try_edit(e.start, e.end, e.replacement)) {
          progress = true;
          any_changed = true;
          break;
        }
      }
    }
    return any_changed;
  };

  // Outer Perses-style fixpoint across Passes 1-3 so items made dead by statement pruning
  // (e.g. dead variables or unused helper declarations) are pruned on the next cycle.
  bool outer_progress = true;
  while (outer_progress && iterations < max_iters && !deadline_reached()) {
    outer_progress = false;

    // Pass 1: Top-level modules, packages, and $unit items.
    outer_progress |= run_fixpoint_edits(
        [&](const sv::syntax::SourceFile* sf, uint32_t fid,
            const std::vector<sv::syntax::Token>& tokens, const sv::syntax::CompilationUnit& unit,
            std::vector<StmtEdit>& edits) {
          auto push_range = [&](ByteRange r) {
            r = ExpandToWholeLines(current, r);
            edits.push_back(StmtEdit{r.start, r.end, ""});
          };
          for (const auto& m : unit.modules) {
            if (IsDirectMainFileSpan(m.span, fid, current.size())) {
              push_range({m.span.start_offset, m.span.end_offset});
            }
          }
          for (const auto& p : unit.packages) {
            if (IsDirectMainFileSpan(p.span, fid, current.size())) {
              push_range({p.span.start_offset, p.span.end_offset});
            }
          }
          for (const auto& ui : unit.unit_items) {
            if (auto r = ComputeModuleItemSpan(sf, fid, current.size(), tokens, ui);
                r.has_value()) {
              push_range(*r);
            }
          }
        });

    // Pass 2: Module and package body items (plus forward typedefs).
    outer_progress |= run_fixpoint_edits(
        [&](const sv::syntax::SourceFile* sf, uint32_t fid,
            const std::vector<sv::syntax::Token>& tokens, const sv::syntax::CompilationUnit& unit,
            std::vector<StmtEdit>& edits) {
          auto collect_items = [&](const std::vector<sv::syntax::ModuleItem>& items) {
            for (const auto& mi : items) {
              if (auto r = ComputeModuleItemSpan(sf, fid, current.size(), tokens, mi);
                  r.has_value()) {
                const ByteRange exp = ExpandToWholeLines(current, *r);
                edits.push_back(StmtEdit{exp.start, exp.end, ""});
              }
            }
          };
          for (const auto& m : unit.modules) {
            collect_items(m.items);
          }
          for (const auto& p : unit.packages) {
            collect_items(p.items);
          }
          std::vector<ByteRange> fwd;
          AppendForwardTypedefSpans(tokens, current, fwd);
          for (const ByteRange& r : fwd) {
            edits.push_back(StmtEdit{r.start, r.end, ""});
          }
        });

    // Pass 3: Statement-level pruning & if-branch simplification.
    outer_progress |= run_fixpoint_edits(
        [&](const sv::syntax::SourceFile* /*sf*/, uint32_t fid,
            const std::vector<sv::syntax::Token>& /*tokens*/,
            const sv::syntax::CompilationUnit& unit, std::vector<StmtEdit>& edits) {
          auto collect_body = [&](const std::vector<sv::syntax::ModuleItem>& items) {
            for (const auto& mi : items) {
              if (const auto* pr = std::get_if<sv::syntax::ProcessDecl>(&mi.node)) {
                CollectStmtEdits(pr->body.get(), current, fid, edits);
              } else if (const auto* sub = std::get_if<sv::syntax::SubprogramDecl>(&mi.node)) {
                for (const auto& st : sub->body) {
                  CollectStmtEdits(st.get(), current, fid, edits);
                }
              }
            }
          };
          for (const auto& m : unit.modules) {
            collect_body(m.items);
          }
          for (const auto& p : unit.packages) {
            collect_body(p.items);
          }
        });
  }

  // Pass 4: Safe comment and whitespace cleanup.
  if (iterations < max_iters && !deadline_reached()) {
    std::string cleaned = StripCommentsAndBlankLines(current);
    if (!cleaned.empty() && cleaned.size() < current.size()) {
      ++iterations;
      if (EvaluatePredicate(cleaned, pred, copts)) {
        current = std::move(cleaned);
      }
    }
  }

  const bool verified = wall_time_exceeded ? true : EvaluatePredicate(current, pred, copts);
  const auto elapsed_ms = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start_tp)
          .count());
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "ok", verified);
  yyjson_mut_obj_add_bool(doc, root, "predicate_verified", verified);
  yyjson_mut_obj_add_bool(doc, root, "wall_time_exceeded", wall_time_exceeded);
  yyjson_mut_obj_add_uint(doc, root, "elapsed_ms", elapsed_ms);
  yyjson_mut_obj_add_uint(doc, root, "original_lines", orig_lines);
  yyjson_mut_obj_add_uint(doc, root, "reduced_lines", CountLines(current));
  yyjson_mut_obj_add_uint(doc, root, "original_bytes", orig_bytes);
  yyjson_mut_obj_add_uint(doc, root, "reduced_bytes", current.size());
  yyjson_mut_obj_add_uint(doc, root, "iterations", iterations);
  yyjson_mut_obj_add_strncpy(doc, root, "reduced_source", current.data(), current.size());
  return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
}

}  // namespace

Result<std::string> DispatchRung6(DevMcpState& state, std::string_view tool, yyjson_val* args,
                                  size_t budget_bytes) {
  if (tool == "svdev_reduce_repro") {
    return HandleReduceRepro(state, args, budget_bytes);
  }
  if (tool == "svdev_anonymize_sv") {
    return HandleAnonymizeSv(state, args, budget_bytes);
  }
  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, fmt::format("unhandled tool '{}'", tool)));
}

}  // namespace svpp::dev_mcp
