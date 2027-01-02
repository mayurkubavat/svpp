/// @file dev_mcp_rung_2.cpp
/// @brief Rung 2 tools (`svdev_ir_inspect`, `svdev_ir_memory`, `svdev_ircache_inspect`) for
///        `libs/svpp_dev_mcp`.

#include <fmt/format.h>
#include <yyjson.h>

#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "dev_mcp_internal.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/ir/codec.hpp"
#include "svpp/ir/mapped_view.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::dev_mcp {

namespace {

uint64_t ReadU64Le(const uint8_t* p) noexcept {
  uint64_t v = 0u;
  for (uint32_t i = 0; i < 8u; ++i) {
    v |= static_cast<uint64_t>(p[i]) << (i * 8u);
  }
  return v;
}

std::string HexBytes(const uint8_t* data, size_t n) {
  std::string out;
  out.reserve(n * 2u);
  for (size_t i = 0; i < n; ++i) {
    out += fmt::format("{:02x}", data[i]);
  }
  return out;
}

Result<std::string> HandleIrInspect(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  bool reloaded = false;
  SVPP_RETURN_IF_ERROR(sess->EnsureCompiled(reloaded));
  const ir::SimDesign& design = *sess->design;

  const std::string section = GetOptStr(args, "section").value_or("signals");
  const std::string name_glob = GetOptStr(args, "name_glob").value_or("*");
  const size_t cursor = static_cast<size_t>(GetOptU64(args, "cursor").value_or(0u));
  const size_t limit = static_cast<size_t>(GetOptU64(args, "limit").value_or(100u));

  std::vector<std::string> entries;
  if (section == "scopes") {
    for (const auto& sc : design.scopes) {
      if (!MatchGlob(name_glob, sc.full_path)) {
        continue;
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, o);
      yyjson_mut_obj_add_uint(d, o, "id", sc.id.raw);
      yyjson_mut_obj_add_strncpy(d, o, "full_path", sc.full_path.data(), sc.full_path.size());
      yyjson_mut_obj_add_strncpy(d, o, "module_name", sc.module_name.data(), sc.module_name.size());
      yyjson_mut_obj_add_uint(d, o, "signal_count", sc.signals.size());
      yyjson_mut_obj_add_uint(d, o, "child_count", sc.children.size());
      entries.push_back(WriteMutDoc(d));
    }
  } else if (section == "signals") {
    for (const auto& s : design.signals) {
      if (!MatchGlob(name_glob, s.full_path)) {
        continue;
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, o);
      yyjson_mut_obj_add_uint(d, o, "id", s.id.raw);
      yyjson_mut_obj_add_strncpy(d, o, "full_path", s.full_path.data(), s.full_path.size());
      yyjson_mut_obj_add_uint(d, o, "width", s.width);
      yyjson_mut_obj_add_bool(d, o, "four_state", s.four_state);
      yyjson_mut_obj_add_bool(d, o, "is_signed", s.is_signed);
      yyjson_mut_obj_add_bool(d, o, "is_port", s.is_port);
      entries.push_back(WriteMutDoc(d));
    }
  } else if (section == "arrays") {
    for (const auto& a : design.arrays) {
      if (!MatchGlob(name_glob, a.full_path)) {
        continue;
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, o);
      yyjson_mut_obj_add_uint(d, o, "id", a.id.raw);
      yyjson_mut_obj_add_strncpy(d, o, "full_path", a.full_path.data(), a.full_path.size());
      yyjson_mut_obj_add_uint(d, o, "elem_width", a.elem_width);
      yyjson_mut_obj_add_uint(d, o, "total_elems", a.total_elems);
      entries.push_back(WriteMutDoc(d));
    }
  } else if (section == "processes") {
    for (const auto& p : design.processes) {
      const std::string sp = (p.scope.IsValid() && p.scope.Index() < design.scopes.size())
                                 ? design.scopes[p.scope.Index()].full_path
                                 : "";
      if (!MatchGlob(name_glob, sp)) {
        continue;
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, o);
      yyjson_mut_obj_add_uint(d, o, "id", p.id.raw);
      yyjson_mut_obj_add_strncpy(d, o, "scope", sp.data(), sp.size());
      const std::string_view kn = SimProcKindName(p.kind);
      yyjson_mut_obj_add_strncpy(d, o, "kind", kn.data(), kn.size());
      yyjson_mut_obj_add_uint(d, o, "read_signals", p.read_signals.size());
      yyjson_mut_obj_add_uint(d, o, "write_signals", p.write_signals.size());
      yyjson_mut_obj_add_bool(d, o, "templated", p.template_id.IsValid());
      entries.push_back(WriteMutDoc(d));
    }
  } else if (section == "classes") {
    for (const auto& c : design.classes) {
      if (!MatchGlob(name_glob, c.name)) {
        continue;
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, o);
      yyjson_mut_obj_add_uint(d, o, "id", c.id.raw);
      yyjson_mut_obj_add_strncpy(d, o, "name", c.name.data(), c.name.size());
      yyjson_mut_obj_add_bool(d, o, "is_virtual", c.is_virtual);
      yyjson_mut_obj_add_uint(d, o, "field_count", c.fields.size());
      yyjson_mut_obj_add_uint(d, o, "method_count", c.vtable.size());
      entries.push_back(WriteMutDoc(d));
    }
  } else if (section == "assertions") {
    for (const auto& a : design.assertions) {
      if (!MatchGlob(name_glob, a.label) && !MatchGlob(name_glob, a.hier_scope_path)) {
        continue;
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, o);
      yyjson_mut_obj_add_uint(d, o, "id", a.id);
      yyjson_mut_obj_add_strncpy(d, o, "label", a.label.data(), a.label.size());
      yyjson_mut_obj_add_strncpy(d, o, "scope_path", a.hier_scope_path.data(),
                                 a.hier_scope_path.size());
      yyjson_mut_obj_add_bool(d, o, "is_expect", a.is_expect);
      entries.push_back(WriteMutDoc(d));
    }
  } else {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format(
            "unknown section '{}' (expected scopes|signals|arrays|processes|classes|assertions)",
            section)));
  }

  return BuildBoundedListJson("items", entries, cursor, limit, budget_bytes,
                              [&](yyjson_mut_doc* doc, yyjson_mut_val* root) {
                                yyjson_mut_obj_add_strncpy(doc, root, "section", section.data(),
                                                           section.size());
                                yyjson_mut_obj_add_bool(doc, root, "reloaded", reloaded);
                              });
}

Result<std::string> HandleIrMemory(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  bool reloaded = false;
  SVPP_RETURN_IF_ERROR(sess->EnsureCompiled(reloaded));
  const ir::IrMemoryStats st = sess->design->ComputeIrMemoryStats();

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "ok", true);
  yyjson_mut_obj_add_uint(doc, root, "signals_bytes", st.signals_bytes);
  yyjson_mut_obj_add_uint(doc, root, "arrays_bytes", st.arrays_bytes);
  yyjson_mut_obj_add_uint(doc, root, "scopes_bytes", st.scopes_bytes);
  yyjson_mut_obj_add_uint(doc, root, "processes_bytes", st.processes_bytes);
  yyjson_mut_obj_add_uint(doc, root, "process_templates_bytes", st.process_templates_bytes);
  yyjson_mut_obj_add_uint(doc, root, "expr_nodes_bytes", st.expr_nodes_bytes);
  yyjson_mut_obj_add_uint(doc, root, "stmt_nodes_bytes", st.stmt_nodes_bytes);
  yyjson_mut_obj_add_uint(doc, root, "subprograms_bytes", st.subprograms_bytes);
  yyjson_mut_obj_add_uint(doc, root, "struct_fields_bytes", st.struct_fields_bytes);
  yyjson_mut_obj_add_uint(doc, root, "paths_bytes", st.paths_bytes);
  yyjson_mut_obj_add_uint(doc, root, "other_bytes", st.other_bytes);
  yyjson_mut_obj_add_uint(doc, root, "total_bytes", st.total_bytes);
  yyjson_mut_obj_add_uint(doc, root, "expr_nodes_count", st.expr_nodes_count);
  yyjson_mut_obj_add_uint(doc, root, "stmt_nodes_count", st.stmt_nodes_count);
  yyjson_mut_obj_add_uint(doc, root, "unique_struct_layouts", st.unique_struct_layouts);
  yyjson_mut_obj_add_uint(doc, root, "unique_process_templates", st.unique_process_templates);
  yyjson_mut_obj_add_uint(doc, root, "templated_processes", st.templated_processes);
  return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
}

Result<std::string> HandleIrCacheInspect(DevMcpState& state, yyjson_val* args,
                                         size_t budget_bytes) {
  const auto path_opt = GetOptStr(args, "path");
  std::filesystem::path cache_path;
  bool temp_file = false;
  ScopedTempFile temp_guard;
  if (path_opt.has_value() && !path_opt->empty()) {
    cache_path = *path_opt;
  } else {
    SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
    bool reloaded = false;
    SVPP_RETURN_IF_ERROR(sess->EnsureCompiled(reloaded));
    std::error_code ec;
    const auto tmp_dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("cannot resolve temp directory: {}", ec.message())));
    }
    const uint64_t nonce =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const uint64_t sid_hash = base::Fnv1a64(sess->id);
    cache_path = tmp_dir / fmt::format("svpp_dev_mcp_{:016x}_{}.ircache", sid_hash, nonce);
    temp_file = true;
    temp_guard.Reset(cache_path);
    SVPP_ASSIGN_OR_RETURN(const auto saved_meta,
                          sim::SaveSimDesignCache(*sess->design, cache_path));
    (void)saved_meta;
  }

  std::error_code ec;
  const auto st = std::filesystem::status(cache_path, ec);
  if (ec || !std::filesystem::exists(st)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("cannot stat '{}': {}", cache_path.string(),
                                                ec ? ec.message() : "no such file")));
  }
  if (!std::filesystem::is_regular_file(st)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo,
                    fmt::format("refusing to inspect non-regular file '{}'", cache_path.string())));
  }
  const uintmax_t file_bytes = std::filesystem::file_size(cache_path, ec);
  if (ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("cannot determine size of '{}': {}", cache_path.string(), ec.message())));
  }
  if (file_bytes > kMaxReadFileBytes) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit,
                    fmt::format("cache file '{}' size {} exceeds limit of {} bytes",
                                cache_path.string(), file_bytes, kMaxReadFileBytes)));
  }

  std::array<uint8_t, 16> hdr{};
  size_t hdr_bytes = 0u;
  {
    std::ifstream ifs(cache_path, std::ios::binary);
    if (!ifs.is_open()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("failed to open '{}'", cache_path.string())));
    }
    ifs.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
    if (ifs.bad()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("failed to read '{}'", cache_path.string())));
    }
    hdr_bytes = static_cast<size_t>(ifs.gcount());
  }

  bool magic_valid = false;
  std::string magic_hex;
  uint64_t payload_bytes = 0;
  if (hdr_bytes >= 8u) {
    magic_hex = HexBytes(hdr.data(), 8u);
    magic_valid = std::memcmp(hdr.data(), ir::kIrPackEnvelopeMagic.data(), 8u) == 0;
  }
  if (hdr_bytes >= 16u) {
    payload_bytes = ReadU64Le(hdr.data() + 8u);
  }

  ir::IrPackMetadata meta{};
  bool valid = false;
  std::string validation_error;
  {
    auto view_res = ir::MappedSimDesignView::Open(cache_path);
    if (view_res.has_value()) {
      valid = true;
      meta = view_res->Metadata();
    } else {
      validation_error = view_res.error().Format();
    }
  }
  temp_guard.Cleanup();

  const uint32_t schema_ver = valid ? meta.schema_version : 0u;
  const bool schema_match = valid && (schema_ver == sim::kIrCacheSchemaVersion);
  const bool layout_match = valid && (meta.layout_fingerprint == sim::kIrCacheLayoutFingerprint);

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "roundtrip_from_session", temp_file);
  yyjson_mut_obj_add_strncpy(doc, root, "magic_hex", magic_hex.data(), magic_hex.size());
  yyjson_mut_obj_add_bool(doc, root, "magic_valid", magic_valid);
  yyjson_mut_obj_add_uint(doc, root, "schema_version", schema_ver);
  yyjson_mut_obj_add_uint(doc, root, "expected_schema_version", sim::kIrCacheSchemaVersion);
  yyjson_mut_obj_add_bool(doc, root, "schema_match", schema_match);
  const std::string exp_fp = fmt::format("{:016x}", sim::kIrCacheLayoutFingerprint);
  const std::string act_fp = valid ? fmt::format("{:016x}", meta.layout_fingerprint) : "";
  yyjson_mut_obj_add_strncpy(doc, root, "layout_fingerprint", act_fp.data(), act_fp.size());
  yyjson_mut_obj_add_strncpy(doc, root, "expected_layout_fingerprint", exp_fp.data(),
                             exp_fp.size());
  yyjson_mut_obj_add_bool(doc, root, "layout_match", layout_match);
  yyjson_mut_obj_add_uint(doc, root, "file_bytes", static_cast<uint64_t>(file_bytes));
  yyjson_mut_obj_add_uint(doc, root, "payload_bytes", valid ? meta.payload_bytes : payload_bytes);
  yyjson_mut_obj_add_bool(doc, root, "valid", valid);
  if (valid) {
    yyjson_mut_obj_add_uint(doc, root, "container_version", meta.container_version);
    yyjson_mut_obj_add_uint(doc, root, "scope_count", meta.scope_count);
    yyjson_mut_obj_add_uint(doc, root, "signal_count", meta.signal_count);
    yyjson_mut_obj_add_uint(doc, root, "array_count", meta.array_count);
    yyjson_mut_obj_add_uint(doc, root, "process_count", meta.process_count);
    yyjson_mut_obj_add_strncpy(doc, root, "content_sha256", meta.content_blake3.data(),
                               meta.content_blake3.size());
    yyjson_mut_obj_add_strncpy(doc, root, "source_fingerprint", meta.source_fingerprint.data(),
                               meta.source_fingerprint.size());
  } else {
    yyjson_mut_obj_add_strncpy(doc, root, "validation_error", validation_error.data(),
                               validation_error.size());
  }
  return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
}

}  // namespace

Result<std::string> DispatchRung2(DevMcpState& state, std::string_view tool, yyjson_val* args,
                                  size_t budget_bytes) {
  if (tool == "svdev_ir_inspect") {
    return HandleIrInspect(state, args, budget_bytes);
  }
  if (tool == "svdev_ir_memory") {
    return HandleIrMemory(state, args, budget_bytes);
  }
  if (tool == "svdev_ircache_inspect") {
    return HandleIrCacheInspect(state, args, budget_bytes);
  }
  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, fmt::format("unhandled tool '{}'", tool)));
}

}  // namespace svpp::dev_mcp
