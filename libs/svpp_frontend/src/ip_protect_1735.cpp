/// @file ip_protect_1735.cpp
/// @brief IEEE 1735-2014 `` `pragma protect `` encryption, strictly in-memory
///        decryption, rights-block parsing, and diagnostic/source redaction.

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ip_protect_crypto.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/frontend/ip_protect.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::frontend {

namespace {

using detail::Aes128CbcDecrypt;
using detail::Aes128CbcEncrypt;
using detail::Base64Decode;
using detail::Base64Encode;
using detail::DeriveAes128Key;
using svpp::base::ToLowerAscii;
using svpp::base::TrimAscii;

std::string Trim(std::string_view sv) {
  return std::string(TrimAscii(sv));
}

std::string Unquote(std::string_view sv) {
  std::string t = Trim(sv);
  if (t.size() >= 2u && t.front() == '"' && t.back() == '"') {
    return t.substr(1u, t.size() - 2u);
  }
  return t;
}

bool ParseRightsBool(std::string_view raw) noexcept {
  const std::string v = ToLowerAscii(Unquote(raw));
  return v == "true" || v == "1" || v == "all" || v == "allow" || v == "full" || v == "yes";
}

ir::IpErrorHandling ParseErrorHandling(std::string_view raw) noexcept {
  const std::string v = ToLowerAscii(Unquote(raw));
  if (v == "hide" || v == "none") {
    return ir::IpErrorHandling::kHide;
  }
  if (v == "delegated") {
    return ir::IpErrorHandling::kDelegated;
  }
  if (v == "plain" || v == "full") {
    return ir::IpErrorHandling::kPlain;
  }
  return ir::IpErrorHandling::kRedact;
}

void ParseRightsDirectiveLine(std::string_view body, ir::IpProtectionRights& rights) {
  std::string t = Trim(body);
  if (t.empty()) {
    return;
  }
  // Strip optional leading `control ` keyword per IEEE 1735-2014.
  if (ToLowerAscii(t).starts_with("control ")) {
    t = Trim(std::string_view(t).substr(8u));
  }
  const size_t eq = t.find('=');
  if (eq == std::string::npos) {
    return;
  }
  const std::string key = ToLowerAscii(TrimAscii(std::string_view(t).substr(0u, eq)));
  const std::string val = Trim(std::string_view(t).substr(eq + 1u));
  if (key == "waveform" || key == "runtime_waveform" || key == "wave") {
    rights.allow_waveform = ParseRightsBool(val);
  } else if (key == "vpi" || key == "pli" || key == "runtime_vpi") {
    rights.allow_vpi = ParseRightsBool(val);
  } else if (key == "debug" || key == "runtime_debug") {
    rights.allow_debug = ParseRightsBool(val);
  } else if (key == "runtime_visibility") {
    const bool allow = ParseRightsBool(val);
    rights.allow_waveform = allow;
    rights.allow_vpi = allow;
    rights.allow_debug = allow;
  } else if (key == "error_handling") {
    rights.error_handling = ParseErrorHandling(val);
  } else if (key == "viewport") {
    // Support `viewport = (object = "sig", access = "read")` or `viewport = "a,b"`.
    const size_t obj_pos = ToLowerAscii(val).find("object");
    if (obj_pos != std::string::npos) {
      const size_t oeq = val.find('=', obj_pos);
      if (oeq != std::string::npos) {
        size_t q1 = val.find('"', oeq + 1u);
        if (q1 != std::string::npos) {
          const size_t q2 = val.find('"', q1 + 1u);
          if (q2 != std::string::npos) {
            const std::string obj = val.substr(q1 + 1u, q2 - q1 - 1u);
            if (!obj.empty()) {
              rights.viewport_signals.push_back(obj);
            }
          }
        }
      }
    } else {
      std::string inner = Unquote(val);
      std::stringstream ss(inner);
      std::string tok;
      while (std::getline(ss, tok, ',')) {
        const std::string item = Unquote(tok);
        if (!item.empty()) {
          rights.viewport_signals.push_back(item);
        }
      }
    }
  }
}

void ExtractProtectedSymbols(std::string_view plaintext, std::vector<std::string>& module_names,
                             std::vector<std::string>& sensitive_tokens) {
  std::unordered_set<std::string> seen_mods;
  std::unordered_set<std::string> seen_toks;
  size_t i = 0;
  std::string prev_word;
  while (i < plaintext.size()) {
    if (std::isalpha(static_cast<unsigned char>(plaintext[i])) != 0 || plaintext[i] == '_') {
      const size_t start = i;
      while (i < plaintext.size() &&
             (std::isalnum(static_cast<unsigned char>(plaintext[i])) != 0 || plaintext[i] == '_')) {
        ++i;
      }
      const std::string word(plaintext.substr(start, i - start));
      if ((prev_word == "module" || prev_word == "macromodule" || prev_word == "interface") &&
          word != "automatic" && word != "static") {
        if (seen_mods.insert(word).second) {
          module_names.push_back(word);
        }
      }
      if (word.size() >= 4u && word != "module" && word != "endmodule" && word != "logic" &&
          word != "wire" && word != "input" && word != "output" && word != "inout" &&
          word != "begin" && word != "always" && word != "always_ff" && word != "always_comb" &&
          word != "assign" && word != "posedge" && word != "negedge" && word != "initial" &&
          word != "localparam" && word != "parameter" && word != "integer") {
        if (seen_toks.insert(word).second) {
          sensitive_tokens.push_back(word);
        }
      }
      prev_word = word;
      continue;
    }
    ++i;
  }
}

std::string MakeKeyMapId(std::string_view owner, std::string_view name) {
  return fmt::format("{}::{}", owner, name);
}

void CascadeScopeProtection(ir::SimDesign& design, ScopeId sid,
                            const ir::IpProtectionRights& rights) {
  if (!sid.IsValid() || sid.Index() >= design.scopes.size()) {
    return;
  }
  ir::SimScope& sc = design.scopes[sid.Index()];
  sc.ip_protected = true;
  sc.ip_rights = rights;
  for (SignalId sig_id : sc.signals) {
    if (sig_id.IsValid() && sig_id.Index() < design.signals.size()) {
      design.signals[sig_id.Index()].ip_protected = true;
    }
  }
  for (uint32_t alias_idx : sc.signal_aliases) {
    if (alias_idx < design.signal_aliases.size()) {
      design.signal_aliases[alias_idx].ip_protected = true;
    }
  }
  for (ArrayId arr_id : sc.arrays) {
    if (arr_id.IsValid() && arr_id.Index() < design.arrays.size()) {
      design.arrays[arr_id.Index()].ip_protected = true;
    }
  }
  for (ScopeId child : sc.children) {
    CascadeScopeProtection(design, child, rights);
  }
}

std::string RedactTextTokens(std::string text, const ProtectedEnvelopeMeta& env) {
  auto is_ident_char = [](char ch) noexcept {
    return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_';
  };
  for (const std::string& tok : env.sensitive_tokens) {
    if (tok.size() < 4u || env.rights.IsViewportSignal(tok)) {
      continue;
    }
    size_t pos = 0;
    while ((pos = text.find(tok, pos)) != std::string::npos) {
      const bool left_ok = (pos == 0u) || !is_ident_char(text[pos - 1u]);
      const bool right_ok =
          (pos + tok.size() >= text.size()) || !is_ident_char(text[pos + tok.size()]);
      if (left_ok && right_ok) {
        text.replace(pos, tok.size(), "<protected>");
        pos += 11u;
      } else {
        pos += 1u;
      }
    }
  }
  return text;
}

}  // namespace

void IpKeyStore::AddKey(const std::string& key_owner, const std::string& key_name,
                        std::vector<uint8_t> key_bytes) {
  keys_.insert_or_assign(MakeKeyMapId(key_owner, key_name), std::move(key_bytes));
}

void IpKeyStore::AddKeyString(const std::string& key_owner, const std::string& key_name,
                              std::string_view key_str) {
  std::vector<uint8_t> bytes(key_str.begin(), key_str.end());
  AddKey(key_owner, key_name, std::move(bytes));
}

Result<std::vector<uint8_t>> IpKeyStore::Resolve(const IpKeyRequest& req) const {
  const auto it = keys_.find(MakeKeyMapId(req.key_owner, req.key_name));
  if (it == keys_.end()) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    fmt::format("IEEE 1735 key not found in key store (owner='{}', keyname='{}')",
                                req.key_owner, req.key_name)));
  }
  return it->second;
}

IpKeyResolver IpKeyStore::AsResolver() const {
  const auto snapshot = keys_;
  return [snapshot](const IpKeyRequest& req) -> Result<std::vector<uint8_t>> {
    const auto it = snapshot.find(MakeKeyMapId(req.key_owner, req.key_name));
    if (it == snapshot.end()) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("IEEE 1735 key not found in key store (owner='{}', keyname='{}')",
                                  req.key_owner, req.key_name)));
    }
    return it->second;
  };
}

Result<std::string> EncryptEnvelope1735(std::string_view plaintext_sv,
                                        const IpEncryptOptions& options) {
  const std::string method = ToLowerAscii(options.data_method);
  if (method != "aes128-cbc" && method != "xor-stream" && method != "raw") {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, fmt::format("unsupported IEEE 1735 data_method '{}'", method)));
  }
  if (method != "raw" && options.key_bytes.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       "IEEE 1735 encryption requires non-empty key_bytes"));
  }

  std::string payload_b64;
  if (method == "aes128-cbc") {
    const auto cipher = Aes128CbcEncrypt(plaintext_sv, options.key_bytes, options.iv);
    payload_b64 = Base64Encode(cipher);
  } else if (method == "xor-stream") {
    const auto k = DeriveAes128Key(options.key_bytes);
    std::vector<uint8_t> buf(plaintext_sv.size());
    for (size_t i = 0; i < plaintext_sv.size(); ++i) {
      const auto p = static_cast<unsigned>(static_cast<uint8_t>(plaintext_sv[i]));
      const auto kb = static_cast<unsigned>(k[i % k.size()]);
      const auto mask = static_cast<unsigned>((i * 31u + 7u) & 0xFFu);
      buf[i] = static_cast<uint8_t>(p ^ kb ^ mask);
    }
    payload_b64 = Base64Encode(buf);
  } else {
    std::vector<uint8_t> raw(plaintext_sv.begin(), plaintext_sv.end());
    payload_b64 = Base64Encode(raw);
  }

  const char* eh_str = "redact";
  switch (options.rights.error_handling) {
    case ir::IpErrorHandling::kRedact:
      eh_str = "redact";
      break;
    case ir::IpErrorHandling::kHide:
      eh_str = "hide";
      break;
    case ir::IpErrorHandling::kDelegated:
      eh_str = "delegated";
      break;
    case ir::IpErrorHandling::kPlain:
      eh_str = "plain";
      break;
  }

  std::string out;
  out += "`pragma protect begin_protected\n";
  out += "`pragma protect version = 2\n";
  out += "`pragma protect encrypt_agent = \"svpp_1735\"\n";
  out += fmt::format("`pragma protect key_keyowner = \"{}\"\n", options.key_owner);
  out += fmt::format("`pragma protect key_keyname = \"{}\"\n", options.key_name);
  out += fmt::format("`pragma protect key_method = \"{}\"\n", options.key_method);
  out += "`pragma protect key_block\n";
  out += Base64Encode(std::vector<uint8_t>(options.key_name.begin(), options.key_name.end()), 76u);
  out += "`pragma protect rights_block\n";
  out += fmt::format("`pragma protect error_handling = \"{}\"\n", eh_str);
  out += fmt::format("`pragma protect waveform = \"{}\"\n",
                     options.rights.allow_waveform ? "true" : "none");
  out += fmt::format("`pragma protect vpi = \"{}\"\n", options.rights.allow_vpi ? "true" : "none");
  out +=
      fmt::format("`pragma protect debug = \"{}\"\n", options.rights.allow_debug ? "true" : "none");
  for (const std::string& vp : options.rights.viewport_signals) {
    out += fmt::format("`pragma protect viewport = (object = \"{}\", access = \"read\")\n", vp);
  }
  out += fmt::format("`pragma protect data_method = \"{}\"\n", method);
  out += "`pragma protect encoding = (enctype = \"base64\", line_length = 76)\n";
  out += "`pragma protect data_block\n";
  out += payload_b64;
  out += "`pragma protect end_protected\n";
  return out;
}

Result<IpDecryptBufferResult> DecryptSource1735(std::string_view file_path,
                                                std::string_view content,
                                                const IpKeyResolver& resolver) {
  IpDecryptBufferResult res;
  if (!content.contains("`pragma protect")) {
    res.decrypted_source = std::string(content);
    res.redacted_source = std::string(content);
    return res;
  }

  enum class State : uint8_t {
    kPlain,
    kHeader,
    kKeyBlock,
    kRightsBlock,
    kDataBlock,
    kPlainBegin,
  };
  State st = State::kPlain;
  ProtectedEnvelopeMeta cur_env;
  int env_version = 2;
  bool has_rights_block = false;
  std::string key_method;
  std::string wrapped_key;
  std::string data_payload;
  std::string plain_begin_payload;
  uint32_t out_line = 1u;

  auto append_line = [&](std::string& dst, std::string_view line) {
    dst.append(line);
    dst.push_back('\n');
  };

  auto flush_decrypted = [&](std::string_view plain_sv) {
    cur_env.file_path = std::string(file_path);
    cur_env.start_line = out_line;
    ExtractProtectedSymbols(plain_sv, cur_env.module_names, cur_env.sensitive_tokens);
    std::istringstream pss{std::string(plain_sv)};
    std::string pline;
    bool any = false;
    while (std::getline(pss, pline)) {
      if (!pline.empty() && pline.back() == '\r') {
        pline.pop_back();
      }
      append_line(res.decrypted_source, pline);
      append_line(res.redacted_source, "/* <IEEE 1735 protected> */");
      ++out_line;
      any = true;
    }
    if (!any) {
      append_line(res.decrypted_source, "");
      append_line(res.redacted_source, "/* <IEEE 1735 protected> */");
      ++out_line;
    }
    cur_env.end_line = (out_line > cur_env.start_line) ? (out_line - 1u) : cur_env.start_line;
    res.envelopes.push_back(std::move(cur_env));
    res.had_protected_envelope = true;
  };

  std::istringstream iss{std::string(content)};
  std::string raw_line;
  while (std::getline(iss, raw_line)) {
    if (!raw_line.empty() && raw_line.back() == '\r') {
      raw_line.pop_back();
    }
    const std::string trimmed = Trim(raw_line);
    const bool is_pragma = trimmed.starts_with("`pragma protect");

    if (is_pragma) {
      const std::string body = Trim(std::string_view(trimmed).substr(15u));
      const std::string body_low = ToLowerAscii(body);

      if (body_low == "begin_protected") {
        st = State::kHeader;
        cur_env = ProtectedEnvelopeMeta{};
        cur_env.data_method = "aes128-cbc";
        env_version = 2;
        has_rights_block = false;
        key_method.clear();
        wrapped_key.clear();
        data_payload.clear();
        continue;
      }
      if (body_low == "begin") {
        st = State::kPlainBegin;
        cur_env = ProtectedEnvelopeMeta{};
        cur_env.data_method = "plain";
        plain_begin_payload.clear();
        continue;
      }
      if (body_low == "end") {
        if (st == State::kPlainBegin) {
          flush_decrypted(plain_begin_payload);
          st = State::kPlain;
        }
        continue;
      }
      if (body_low == "end_protected") {
        if (st != State::kPlain) {
          const std::string method = ToLowerAscii(cur_env.data_method);
          SVPP_ASSIGN_OR_RETURN(std::vector<uint8_t> raw_bytes, Base64Decode(data_payload));
          std::string plain;
          if (method == "raw") {
            if (!raw_bytes.empty()) {
              plain.assign(reinterpret_cast<const char*>(raw_bytes.data()), raw_bytes.size());
            }
          } else {
            if (!resolver) {
              // Legacy IEEE 1800 §34 opaque foreign-tool v1 envelope with no rights block and no
              // registered key resolver: skip the opaque envelope without failing surrounding code.
              if (env_version == 1 && !has_rights_block && cur_env.key_name.empty()) {
                append_line(res.decrypted_source, "");
                append_line(res.redacted_source, "/* <IEEE 1735 opaque protected> */");
                ++out_line;
                st = State::kPlain;
                continue;
              }
              return std::unexpected(
                  Error::Make(ErrorCode::kCompile,
                              fmt::format("IEEE 1735 encrypted envelope in '{}' requires an "
                                          "IpKeyResolver callback (owner='{}', keyname='{}')",
                                          file_path, cur_env.key_owner, cur_env.key_name)));
            }
            IpKeyRequest req{
                .key_owner = cur_env.key_owner,
                .key_name = cur_env.key_name,
                .key_method = key_method,
                .wrapped_key_block = Trim(wrapped_key),
            };
            SVPP_ASSIGN_OR_RETURN(std::vector<uint8_t> key_bytes, resolver(req));
            if (method == "aes128-cbc") {
              SVPP_ASSIGN_OR_RETURN(plain, Aes128CbcDecrypt(raw_bytes, key_bytes));
            } else if (method == "xor-stream") {
              const auto k = DeriveAes128Key(key_bytes);
              plain.resize(raw_bytes.size());
              for (size_t i = 0; i < raw_bytes.size(); ++i) {
                const auto c = static_cast<unsigned>(raw_bytes[i]);
                const auto kb = static_cast<unsigned>(k[i % k.size()]);
                const auto mask = static_cast<unsigned>((i * 31u + 7u) & 0xFFu);
                plain[i] = static_cast<char>(c ^ kb ^ mask);
              }
            } else {
              return std::unexpected(
                  Error::Make(ErrorCode::kCompile,
                              fmt::format("unsupported IEEE 1735 data_method '{}'", method)));
            }
          }
          flush_decrypted(plain);
          st = State::kPlain;
        }
        continue;
      }
      if (st != State::kPlain) {
        if (body_low == "key_block") {
          st = State::kKeyBlock;
          continue;
        }
        if (body_low == "rights_block") {
          has_rights_block = true;
          st = State::kRightsBlock;
          continue;
        }
        if (body_low == "data_block") {
          st = State::kDataBlock;
          continue;
        }
        const size_t eq = body.find('=');
        if (eq != std::string::npos) {
          const std::string k = ToLowerAscii(TrimAscii(std::string_view(body).substr(0u, eq)));
          const std::string v = Unquote(std::string_view(body).substr(eq + 1u));
          if (k == "version") {
            if (v == "1") {
              env_version = 1;
            } else if (v == "2") {
              env_version = 2;
            }
          } else if (k == "key_keyowner") {
            cur_env.key_owner = v;
          } else if (k == "key_keyname") {
            cur_env.key_name = v;
          } else if (k == "key_method") {
            key_method = v;
          } else if (k == "data_method") {
            cur_env.data_method = v;
          } else {
            ParseRightsDirectiveLine(body, cur_env.rights);
          }
        }
        continue;
      }
    }

    switch (st) {
      case State::kPlain:
        append_line(res.decrypted_source, raw_line);
        append_line(res.redacted_source, raw_line);
        ++out_line;
        break;
      case State::kHeader:
        break;
      case State::kKeyBlock:
        wrapped_key += trimmed;
        break;
      case State::kRightsBlock:
        ParseRightsDirectiveLine(trimmed, cur_env.rights);
        break;
      case State::kDataBlock:
        data_payload += trimmed;
        break;
      case State::kPlainBegin:
        plain_begin_payload += raw_line;
        plain_begin_payload.push_back('\n');
        break;
    }
  }

  if (st != State::kPlain) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        fmt::format("unterminated IEEE 1735 `pragma protect envelope in '{}'", file_path)));
  }
  return res;
}

void FinalizeProtectedCompilation(
    CompileResult& res, const std::vector<ProtectedEnvelopeMeta>& envelopes,
    const std::vector<std::pair<std::string, std::string>>& redacted_buffers) {
  if (envelopes.empty()) {
    return;
  }

  // 1. Tag protected files, scopes, signals, and arrays on `res.design`.
  if (res.design.has_value()) {
    ir::SimDesign& design = *res.design;
    for (ir::SourceFileInfo& f : design.files) {
      for (const ProtectedEnvelopeMeta& env : envelopes) {
        if (f.path == env.file_path) {
          f.ip_protected = true;
          break;
        }
      }
    }
    for (const ProtectedEnvelopeMeta& env : envelopes) {
      for (const ir::SimScope& sc : design.scopes) {
        bool match = false;
        for (const std::string& mn : env.module_names) {
          if (sc.module_name == mn) {
            match = true;
            break;
          }
        }
        if (match) {
          CascadeScopeProtection(design, sc.id, env.rights);
        }
      }
    }
  }

  // 2. Sanitize every diagnostic that falls inside a protected envelope (or mentions protected
  //    identifiers) so zero plaintext leaks in compiler error/warning output.
  auto find_env_for_span = [&](const DiagnosticSpan& sp) -> const ProtectedEnvelopeMeta* {
    for (const ProtectedEnvelopeMeta& env : envelopes) {
      const bool file_match = (!sp.file_path.empty() && sp.file_path == env.file_path) ||
                              (env.file_id != 0u && sp.file_id == env.file_id);
      if (file_match && sp.line >= env.start_line && sp.line <= env.end_line) {
        return &env;
      }
    }
    return nullptr;
  };

  for (Diagnostic& d : res.diagnostics.MutableDiagnostics()) {
    const ProtectedEnvelopeMeta* env = find_env_for_span(d.span);
    if (env == nullptr) {
      // Even if a diagnostic points outside the envelope (e.g. instantiation/elab error),
      // still scrub any protected internal tokens if rights forbid plain error handling.
      // Only clear `d.suggestions` on diagnostics belonging to a protected file.
      for (const ProtectedEnvelopeMeta& e : envelopes) {
        if (e.rights.error_handling != ir::IpErrorHandling::kPlain) {
          d.message = RedactTextTokens(std::move(d.message), e);
          const bool same_file = (!d.span.file_path.empty() && d.span.file_path == e.file_path) ||
                                 (e.file_id != 0u && d.span.file_id == e.file_id);
          if (same_file) {
            d.suggestions.clear();
          } else {
            for (std::string& sug : d.suggestions) {
              sug = RedactTextTokens(std::move(sug), e);
            }
          }
        }
      }
      continue;
    }
    if (env->rights.error_handling == ir::IpErrorHandling::kPlain) {
      continue;
    }
    if (env->rights.error_handling == ir::IpErrorHandling::kHide) {
      d.message = "compilation error inside IEEE 1735 protected IP envelope";
      d.span.line = 0;
      d.span.column = 0;
      d.span.label.clear();
    } else if (env->rights.error_handling == ir::IpErrorHandling::kDelegated) {
      d.message = fmt::format("delegated IEEE 1735 IP diagnostic ({})", DiagnosticCodeId(d.code));
      d.span.label = "protected";
    } else {
      d.message = RedactTextTokens(std::move(d.message), *env);
      d.span.label = "protected";
    }
    d.suggestions.clear();
    for (DiagnosticNote& note : d.notes) {
      note.message = RedactTextTokens(std::move(note.message), *env);
      if (find_env_for_span(note.span) != nullptr) {
        note.span.label = "protected";
      }
    }
  }

  // 3. Replace `res.sources` with redacted source buffers so ZERO decrypted plaintext survives
  //    in memory after compilation returns.
  if (!redacted_buffers.empty()) {
    auto redacted_sm = std::make_shared<lang::SourceManager>();
    for (const auto& [path, redacted_text] : redacted_buffers) {
      (void)redacted_sm->AddBuffer(path, redacted_text);
    }
    res.sources = std::move(redacted_sm);
  }
}

}  // namespace svpp::frontend
