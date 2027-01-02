// =============================================================================
// svpp_ir/src/ir_pack_mapped_view.cpp — Zero-Copy MappedSimDesignView
// =============================================================================

/// @file ir_pack_mapped_view.cpp
/// @brief Zero-copy `mmap` / aligned-buffer `MappedSimDesignView` verification,
///        O(1) path hash lookups, metadata accessors, and pool readers.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"
#include "svpp/ir/partition.hpp"

namespace svpp::ir {

namespace {

using namespace ir_cache_detail;

[[nodiscard]] bool IsPowerOfTwoOrZero(size_t n) noexcept {
  return n == 0u || ((n & (n - 1u)) == 0u);
}

[[nodiscard]] uint16_t ReaderMaxSectionVersion(uint16_t section_id) noexcept {
  return (section_id >= 1u && section_id <= 22u) ? kCurrentSectionVersion : 0u;
}

[[nodiscard]] std::optional<std::string_view> LookupPoolStrNoexcept(
    const ir_pack::StringPoolSection* sp, uint32_t id) noexcept {
  if (sp == nullptr || sp->offsets() == nullptr) {
    return std::nullopt;
  }
  const auto* offs = sp->offsets();
  if (static_cast<uint64_t>(id) + 1u >= offs->size()) {
    return std::nullopt;
  }
  const uint32_t lo = offs->Get(id);
  const uint32_t hi = offs->Get(id + 1u);
  const size_t blob_sz = sp->blob() != nullptr ? sp->blob()->size() : 0u;
  if (lo > hi || hi > blob_sz) {
    return std::nullopt;
  }
  if (lo == hi) {
    return std::string_view{};
  }
  return std::string_view(reinterpret_cast<const char*>(sp->blob()->data() + lo), hi - lo);
}

template <typename GetPathStrIdFn>
[[nodiscard]] std::optional<uint32_t> ProbePathTable(const flatbuffers::Vector<uint32_t>* slots,
                                                     const ir_pack::StringPoolSection* sp,
                                                     uint32_t elem_count, std::string_view key,
                                                     GetPathStrIdFn&& get_str_id) noexcept {
  if (slots == nullptr || slots->size() == 0u || elem_count == 0u) {
    return std::nullopt;
  }
  const size_t cap = slots->size();
  if (!IsPowerOfTwoOrZero(cap)) {
    return std::nullopt;
  }
  const size_t mask = cap - 1u;
  size_t idx = static_cast<size_t>(HashIrPath(key)) & mask;
  for (size_t step = 0u; step < cap; ++step) {
    const uint32_t cur = slots->Get(static_cast<flatbuffers::uoffset_t>(idx));
    if (cur == kNoId) {
      return std::nullopt;
    }
    if (cur < elem_count) {
      const auto sv = LookupPoolStrNoexcept(sp, get_str_id(cur));
      if (sv.has_value() && *sv == key) {
        return cur;
      }
    }
    idx = (idx + 1u) & mask;
  }
  return std::nullopt;
}

[[nodiscard]] Result<const ir_pack::IrPack*> VerifyIrPackBuffer(
    std::span<const uint8_t> payload, std::string_view expected_source_fp) {
  if (payload.data() == nullptr || payload.size() < 8u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack payload is empty or truncated"));
  }
  flatbuffers::Verifier::Options opts;
  opts.max_depth = 64u;
  opts.max_tables = 64'000'000u;
  opts.check_alignment = true;
  if (payload.size() >= opts.max_size) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack payload exceeds FlatBuffers max"));
  }
  flatbuffers::Verifier verifier(payload.data(), payload.size(), opts);
  if (!verifier.VerifyBuffer<ir_pack::IrPack>(ir_pack::IrPackIdentifier())) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "FlatBuffers IrPack verification failed"));
  }
  const auto* root = ir_pack::GetIrPack(payload.data());
  if (root == nullptr || root->header() == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack missing required header"));
  }
  const auto* hdr = root->header();
  if (hdr->container_version() != kIrPackContainerVersion) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack container_version mismatch"));
  }
  if (hdr->schema_version() != kIrCacheSchemaVersion ||
      hdr->layout_fingerprint() != kIrCacheLayoutFingerprint) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "IR pack schema_version or layout_fingerprint mismatch"));
  }
  if (hdr->sections() != nullptr) {
    if (hdr->sections()->size() > 256u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "IR pack header sections vector exceeds maximum"));
    }
    uint32_t seen_known_mask = 0u;
    std::vector<uint16_t> seen_ext_ids;
    for (const auto* sec : *hdr->sections()) {
      const uint16_t sid = sec->section_id();
      if (sid == 0u) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "IR pack section entry has invalid section_id 0"));
      }
      if (sec->min_reader_version() > sec->writer_version()) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, "IR pack section min_reader_version exceeds writer_version"));
      }
      const uint16_t max_ver = ReaderMaxSectionVersion(sid);
      if (sec->min_reader_version() > max_ver) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "IR pack section requires newer reader version"));
      }
      if (sid < 32u) {
        const uint32_t bit = 1u << sid;
        if ((seen_known_mask & bit) != 0u) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "IR pack header contains duplicate section_id"));
        }
        seen_known_mask |= bit;
      } else {
        if (std::find(seen_ext_ids.begin(), seen_ext_ids.end(), sid) != seen_ext_ids.end()) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "IR pack header contains duplicate section_id"));
        }
        seen_ext_ids.push_back(sid);
      }
    }
  }
  if (!expected_source_fp.empty()) {
    const std::string_view actual_fp = hdr->source_fingerprint() != nullptr
                                           ? hdr->source_fingerprint()->string_view()
                                           : std::string_view{};
    if (actual_fp != expected_source_fp) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack source fingerprint mismatch"));
    }
  }
  if (const auto* sp = root->string_pool(); sp != nullptr) {
    const uint32_t blob_size = sp->blob() != nullptr ? sp->blob()->size() : 0u;
    const auto* offs = sp->offsets();
    if (offs == nullptr) {
      if (blob_size > 0u) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "IR pack string_pool blob non-empty without offsets"));
      }
    } else {
      const flatbuffers::uoffset_t n = offs->size();
      if (n == 0u || static_cast<size_t>(n) > kMaxCacheElements + 1u) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "IR pack string_pool offsets size invalid"));
      }
      if (offs->Get(0u) != 0u) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "IR pack string_pool offsets[0] must be 0"));
      }
      uint32_t prev = 0u;
      for (flatbuffers::uoffset_t i = 1u; i < n; ++i) {
        const uint32_t cur = offs->Get(i);
        if (cur < prev) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "IR pack string_pool offsets not monotonic"));
        }
        prev = cur;
      }
      if (prev != blob_size) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, "IR pack string_pool offsets end does not match blob size"));
      }
    }
  }
  if (const auto* ph = root->path_hash(); ph != nullptr) {
    auto check_table = [](const flatbuffers::Vector<uint32_t>* v) noexcept {
      return v == nullptr || (v->size() <= kMaxCacheElements && IsPowerOfTwoOrZero(v->size()));
    };
    if (!check_table(ph->signal_slots()) || !check_table(ph->alias_slots()) ||
        !check_table(ph->array_slots()) || !check_table(ph->scope_slots())) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack path_hash size invalid"));
    }
  }
  return root;
}

}  // namespace

namespace ir_cache_detail {

Result<std::string_view> PackReaderCtx::GetStrView(uint32_t id) const {
  const auto sv = LookupPoolStrNoexcept(string_pool, id);
  if (!sv.has_value()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "string pool ID out of bounds in IR pack"));
  }
  return *sv;
}

Result<std::string> PackReaderCtx::GetStr(uint32_t id) {
  SVPP_ASSIGN_OR_RETURN(const std::string_view sv, GetStrView(id));
  SVPP_RETURN_IF_ERROR(ChargeBytes(static_cast<uint64_t>(sv.size()) + sizeof(std::string)));
  return std::string(sv);
}

Result<Logic4> PackReaderCtx::GetLogic4(uint32_t id) {
  if (logic4_pool == nullptr || logic4_pool->entries() == nullptr ||
      id >= logic4_pool->entries()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "Logic4 pool ID out of bounds in IR pack"));
  }
  const auto* e = logic4_pool->entries()->Get(id);
  const uint32_t w = e->width();
  const uint32_t off = e->word_offset();
  const uint32_t wc = e->word_count();
  const uint32_t fl = e->flags();
  const size_t total_words = logic4_pool->words() != nullptr ? logic4_pool->words()->size() : 0u;
  if (w == 0u || w > kMaxLogic4Bits || wc == 0u || wc > kMaxLogic4Words || WordCount(w) != wc ||
      (fl & ~1u) != 0u ||
      static_cast<uint64_t>(off) + static_cast<uint64_t>(wc) * 2u > total_words) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "corrupt Logic4 pool entry in IR pack"));
  }
  SVPP_RETURN_IF_ERROR(ChargeBytes(static_cast<uint64_t>(wc) * 8u + sizeof(Logic4)));
  const auto* words = logic4_pool->words();
  std::vector<uint32_t> vw(wc);
  std::vector<uint32_t> xw(wc);
  for (uint32_t i = 0; i < wc; ++i) {
    vw[i] = words->Get(off + i);
  }
  for (uint32_t i = 0; i < wc; ++i) {
    xw[i] = words->Get(off + wc + i);
  }
  return Logic4::FromPlanesSpan(w, (fl & 1u) != 0u, vw, xw);
}

Result<std::shared_ptr<ir::IrExpr>> PackReaderCtx::ReadSharedIffExpr(uint32_t expr_id) {
  if (expr_id == kNoId) {
    return std::shared_ptr<ir::IrExpr>{};
  }
  if (const auto it = shared_iff_cache.find(expr_id); it != shared_iff_cache.end()) {
    return it->second;
  }
  SVPP_ASSIGN_OR_RETURN(auto uptr, HydrateExpr(*this, expr_id));
  std::shared_ptr<ir::IrExpr> sptr(std::move(uptr));
  shared_iff_cache.emplace(expr_id, sptr);
  return sptr;
}

}  // namespace ir_cache_detail

MappedSimDesignView::MappedSimDesignView(MappedSimDesignView&& other) noexcept
    : mapping_(std::move(other.mapping_)),
      aligned_storage_(std::move(other.aligned_storage_)),
      payload_(other.payload_),
      root_(other.root_),
      digest_(other.digest_) {
  other.payload_ = {};
  other.root_ = nullptr;
  other.digest_ = {};
}

MappedSimDesignView& MappedSimDesignView::operator=(MappedSimDesignView&& other) noexcept {
  if (this != &other) {
    mapping_ = std::move(other.mapping_);
    aligned_storage_ = std::move(other.aligned_storage_);
    payload_ = other.payload_;
    root_ = other.root_;
    digest_ = other.digest_;
    other.payload_ = {};
    other.root_ = nullptr;
    other.digest_ = {};
  }
  return *this;
}

Result<MappedSimDesignView> MappedSimDesignView::Open(const std::filesystem::path& path,
                                                      std::string_view expected_source_fp) {
  SVPP_ASSIGN_OR_RETURN(auto mf, cache::MappedFile::OpenReadOnly(path));
  cache::Blake3Digest digest{};
  const auto unwrapped = UnwrapVerifiedIrPackEnvelope(mf.RawBytes(), &digest);
  if (!unwrapped.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "IR pack file envelope magic, length, or BLAKE3 mismatch"));
  }
  SVPP_ASSIGN_OR_RETURN(auto view,
                        FromRawPayloadWithDigest(*unwrapped, expected_source_fp, digest));
  view.mapping_ = std::move(mf);
  return view;
}

Result<MappedSimDesignView> MappedSimDesignView::FromBuffer(std::span<const uint8_t> bytes,
                                                            std::string_view expected_source_fp) {
  cache::Blake3Digest digest{};
  const auto unwrapped = UnwrapVerifiedIrPackEnvelope(bytes, &digest);
  if (!unwrapped.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "IR pack buffer envelope magic, length, or BLAKE3 mismatch"));
  }
  return FromRawPayloadWithDigest(*unwrapped, expected_source_fp, digest);
}

Result<MappedSimDesignView> MappedSimDesignView::FromRawPayload(
    std::span<const uint8_t> payload, std::string_view expected_source_fp) {
  return FromRawPayloadWithDigest(payload, expected_source_fp, std::nullopt);
}

Result<MappedSimDesignView> MappedSimDesignView::FromRawPayloadWithDigest(
    std::span<const uint8_t> payload, std::string_view expected_source_fp,
    std::optional<cache::Blake3Digest> precomputed_digest) {
  MappedSimDesignView view;
  std::span<const uint8_t> aligned_payload = payload;
  if (!payload.empty() && payload.data() != nullptr &&
      (reinterpret_cast<uintptr_t>(payload.data()) % 16u) != 0u) {
    const size_t nchunks = (payload.size() + 15u) / 16u;
    view.aligned_storage_.resize(nchunks);
    std::memcpy(view.aligned_storage_.data(), payload.data(), payload.size());
    aligned_payload = std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(view.aligned_storage_.data()), payload.size());
  }
  SVPP_ASSIGN_OR_RETURN(const auto* root, VerifyIrPackBuffer(aligned_payload, expected_source_fp));
  view.payload_ = aligned_payload;
  view.root_ = root;
  view.digest_ = precomputed_digest.has_value() ? *precomputed_digest
                                                : cache::Blake3Stream::HashBytes(aligned_payload);
  return view;
}

IrPackMetadata MappedSimDesignView::Metadata() const {
  IrPackMetadata meta;
  if (root_ == nullptr || root_->header() == nullptr) {
    return meta;
  }
  const auto* hdr = root_->header();
  meta.container_version = hdr->container_version();
  meta.schema_version = hdr->schema_version();
  meta.layout_fingerprint = hdr->layout_fingerprint();
  meta.payload_bytes = static_cast<uint64_t>(payload_.size());
  meta.content_blake3 = digest_.ToHex();
  if (hdr->source_fingerprint() != nullptr) {
    meta.source_fingerprint = hdr->source_fingerprint()->str();
  }
  meta.timescale.unit_exp = hdr->timescale_unit_exp();
  meta.timescale.precision_exp = hdr->timescale_precision_exp();
  if (root_->files() != nullptr && root_->files()->files() != nullptr) {
    meta.file_count = root_->files()->files()->size();
  }
  if (root_->scopes() != nullptr && root_->scopes()->rows() != nullptr) {
    meta.scope_count = root_->scopes()->rows()->size();
  }
  if (root_->signals() != nullptr && root_->signals()->cores() != nullptr) {
    meta.signal_count = root_->signals()->cores()->size();
  }
  if (root_->signal_aliases() != nullptr && root_->signal_aliases()->aliases() != nullptr) {
    meta.signal_alias_count = root_->signal_aliases()->aliases()->size();
  }
  if (root_->arrays() != nullptr && root_->arrays()->rows() != nullptr) {
    meta.array_count = root_->arrays()->rows()->size();
  }
  if (root_->processes() != nullptr && root_->processes()->processes() != nullptr) {
    meta.process_count = root_->processes()->processes()->size();
  }
  return meta;
}

std::optional<uint32_t> MappedSimDesignView::FindSignalAlias(
    std::string_view full_path) const noexcept {
  if (root_ == nullptr || root_->path_hash() == nullptr || root_->signal_aliases() == nullptr ||
      root_->signal_aliases()->aliases() == nullptr) {
    return std::nullopt;
  }
  const auto* aliases = root_->signal_aliases()->aliases();
  return ProbePathTable(root_->path_hash()->alias_slots(), root_->string_pool(), aliases->size(),
                        full_path,
                        [&](uint32_t idx) { return aliases->Get(idx)->full_path_str(); });
}

std::optional<SignalId> MappedSimDesignView::FindSignal(std::string_view full_path) const noexcept {
  if (root_ == nullptr || root_->path_hash() == nullptr) {
    return std::nullopt;
  }
  if (root_->signals() != nullptr && root_->signals()->cores() != nullptr) {
    const auto* cores = root_->signals()->cores();
    if (const auto idx =
            ProbePathTable(root_->path_hash()->signal_slots(), root_->string_pool(), cores->size(),
                           full_path, [&](uint32_t i) { return cores->Get(i)->full_path_str(); });
        idx.has_value()) {
      return SignalId(*idx);
    }
  }
  if (const auto aidx = FindSignalAlias(full_path);
      aidx.has_value() && root_->signal_aliases() != nullptr &&
      root_->signal_aliases()->aliases() != nullptr &&
      *aidx < root_->signal_aliases()->aliases()->size()) {
    return SignalId(root_->signal_aliases()->aliases()->Get(*aidx)->target());
  }
  return std::nullopt;
}

std::optional<ScopeId> MappedSimDesignView::FindScope(std::string_view full_path) const noexcept {
  if (root_ == nullptr || root_->path_hash() == nullptr || root_->scopes() == nullptr ||
      root_->scopes()->rows() == nullptr) {
    return std::nullopt;
  }
  const auto* rows = root_->scopes()->rows();
  const auto idx =
      ProbePathTable(root_->path_hash()->scope_slots(), root_->string_pool(), rows->size(),
                     full_path, [&](uint32_t i) { return rows->Get(i)->full_path_str(); });
  return idx.has_value() ? std::optional<ScopeId>(ScopeId(*idx)) : std::nullopt;
}

std::optional<ArrayId> MappedSimDesignView::FindArray(std::string_view full_path) const noexcept {
  if (root_ == nullptr || root_->path_hash() == nullptr || root_->arrays() == nullptr ||
      root_->arrays()->rows() == nullptr) {
    return std::nullopt;
  }
  const auto* rows = root_->arrays()->rows();
  const auto idx =
      ProbePathTable(root_->path_hash()->array_slots(), root_->string_pool(), rows->size(),
                     full_path, [&](uint32_t i) { return rows->Get(i)->full_path_str(); });
  return idx.has_value() ? std::optional<ArrayId>(ArrayId(*idx)) : std::nullopt;
}

std::optional<MappedSignalView> MappedSimDesignView::SignalInfo(SignalId id) const noexcept {
  if (root_ == nullptr || !id.IsValid() || root_->signals() == nullptr ||
      root_->signals()->cores() == nullptr || id.Index() >= root_->signals()->cores()->size()) {
    return std::nullopt;
  }
  const auto* c = root_->signals()->cores()->Get(id.raw);
  const auto name = LookupPoolStrNoexcept(root_->string_pool(), c->name_str());
  const auto fp = LookupPoolStrNoexcept(root_->string_pool(), c->full_path_str());
  if (!name.has_value() || !fp.has_value() ||
      c->net_kind() > static_cast<uint8_t>(NetKind::kTrireg) || c->hvl_kind() > kMaxHvlKindRaw) {
    return std::nullopt;
  }
  const uint32_t fl = c->flags();
  return MappedSignalView{
      .id = SignalId(c->id()),
      .scope = ScopeId(c->scope()),
      .name = *name,
      .full_path = *fp,
      .width = c->width(),
      .msb = c->msb(),
      .lsb = c->lsb(),
      .is_signed = (fl & (1u << 0u)) != 0u,
      .four_state = (fl & (1u << 1u)) != 0u,
      .net_kind = static_cast<NetKind>(c->net_kind()),
      .hvl_kind = static_cast<HvlKind>(c->hvl_kind()),
      .is_port = (fl & (1u << 2u)) != 0u,
      .is_input_port = (fl & (1u << 3u)) != 0u,
      .is_inout = (fl & (1u << 4u)) != 0u,
      .is_ref = (fl & (1u << 5u)) != 0u,
      .is_real = (fl & (1u << 7u)) != 0u,
      .is_shortreal = (fl & (1u << 8u)) != 0u,
      .is_const = (fl & (1u << 10u)) != 0u,
      .ip_protected = (fl & (1u << 11u)) != 0u,
  };
}

std::optional<MappedScopeView> MappedSimDesignView::ScopeInfo(ScopeId id) const noexcept {
  if (root_ == nullptr || !id.IsValid() || root_->scopes() == nullptr ||
      root_->scopes()->rows() == nullptr || id.Index() >= root_->scopes()->rows()->size()) {
    return std::nullopt;
  }
  const auto* r = root_->scopes()->rows()->Get(id.raw);
  const auto name = LookupPoolStrNoexcept(root_->string_pool(), r->name_str());
  const auto fp = LookupPoolStrNoexcept(root_->string_pool(), r->full_path_str());
  const auto mod = LookupPoolStrNoexcept(root_->string_pool(), r->module_name_str());
  if (!name.has_value() || !fp.has_value() || !mod.has_value()) {
    return std::nullopt;
  }
  const uint32_t fl = r->flags();
  return MappedScopeView{
      .id = ScopeId(r->id()),
      .parent = ScopeId(r->parent()),
      .name = *name,
      .full_path = *fp,
      .module_name = *mod,
      .timescale = {.unit_exp = r->unit_exp(), .precision_exp = r->prec_exp()},
      .has_timescale = (fl & (1u << 0u)) != 0u,
      .is_program = (fl & (1u << 1u)) != 0u,
      .is_checker = (fl & (1u << 2u)) != 0u,
      .ip_protected = (fl & (1u << 3u)) != 0u,
      .child_count = r->children_len(),
      .signal_count = r->signals_len(),
      .array_count = r->arrays_len(),
  };
}

Result<SimDesign> MappedSimDesignView::Hydrate() const {
  if (root_ == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "cannot hydrate closed MappedSimDesignView"));
  }
  PackReaderCtx ctx;
  ctx.root = root_;
  ctx.string_pool = root_->string_pool();
  ctx.logic4_pool = root_->logic4_pool();
  ctx.expr_arena = root_->expr_arena();
  ctx.stmt_arena = root_->stmt_arena();
  ctx.constraints = root_->constraints();
  ctx.subprograms = root_->subprograms();
  ctx.covergroups = root_->covergroups();
  ctx.sva = root_->sva();

  if (ctx.expr_arena != nullptr) {
    if (ctx.expr_arena->exprs() != nullptr) {
      ctx.expr_visiting.assign(ctx.expr_arena->exprs()->size(), 0u);
    }
    if (ctx.expr_arena->lvals() != nullptr) {
      ctx.lval_visiting.assign(ctx.expr_arena->lvals()->size(), 0u);
    }
    if (ctx.expr_arena->bit_slices() != nullptr) {
      ctx.slice_visiting.assign(ctx.expr_arena->bit_slices()->size(), 0u);
    }
    if (ctx.expr_arena->print_fields() != nullptr) {
      ctx.pf_visiting.assign(ctx.expr_arena->print_fields()->size(), 0u);
    }
  }
  if (ctx.stmt_arena != nullptr && ctx.stmt_arena->stmts() != nullptr) {
    ctx.stmt_visiting.assign(ctx.stmt_arena->stmts()->size(), 0u);
  }
  if (ctx.subprograms != nullptr && ctx.subprograms->dpi_struct_fields() != nullptr) {
    ctx.dpi_field_visiting.assign(ctx.subprograms->dpi_struct_fields()->size(), 0u);
  }
  if (ctx.constraints != nullptr) {
    if (ctx.constraints->c_exprs() != nullptr) {
      const size_t n = ctx.constraints->c_exprs()->size();
      ctx.cexpr_state.assign(n, 0u);
      ctx.cexpr_cache.resize(n);
    }
    if (ctx.constraints->c_items() != nullptr) {
      ctx.citem_visiting.assign(ctx.constraints->c_items()->size(), 0u);
    }
  }
  if (ctx.covergroups != nullptr && ctx.covergroups->cross_selects() != nullptr) {
    const size_t n = ctx.covergroups->cross_selects()->size();
    ctx.csel_state.assign(n, 0u);
    ctx.csel_cache.resize(n);
  }
  if (ctx.sva != nullptr) {
    if (ctx.sva->sva_seqs() != nullptr) {
      ctx.sva_seq_visiting.assign(ctx.sva->sva_seqs()->size(), 0u);
    }
    if (ctx.sva->sva_props() != nullptr) {
      ctx.sva_prop_visiting.assign(ctx.sva->sva_props()->size(), 0u);
    }
  }

  SimDesign d;
  SVPP_RETURN_IF_ERROR(HydrateCoreSections(ctx, d));
  SVPP_RETURN_IF_ERROR(HydrateSubprogramsSection(ctx, d));
  SVPP_RETURN_IF_ERROR(HydrateEnumsClassesSection(ctx, d));
  SVPP_RETURN_IF_ERROR(HydrateConstraintsSection(ctx, d));
  SVPP_RETURN_IF_ERROR(HydrateCovergroupsSection(ctx, d));
  SVPP_RETURN_IF_ERROR(HydrateSvaSection(ctx, d));
  SVPP_RETURN_IF_ERROR(HydrateClockingsSection(ctx, d));
  SVPP_RETURN_IF_ERROR(HydrateGlsSection(ctx, d.gls));
  SVPP_RETURN_IF_ERROR(HydrateGateSwitchSection(ctx, d.gate_switch));
  SVPP_RETURN_IF_ERROR(ValidateDeserializedTemplateSlots(d));
  d.RebuildPathIndices();
  PrecomputeExprTypes(d);
  return d;
}

}  // namespace svpp::ir
