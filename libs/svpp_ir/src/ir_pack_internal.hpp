// =============================================================================
// svpp_ir/src/ir_pack_internal.hpp — Internal SoA FlatBuffers Pack Helpers
// =============================================================================

/// @file ir_pack_internal.hpp
/// @brief Private builders, readers, bounds/cycle guards, and envelope helpers
///        shared across `svpp_ir`'s FlatBuffers SoA pack writer and reader TUs.

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/ir/codec.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/ir/ir_pack_generated.h"
#include "svpp/ir/mapped_view.hpp"

namespace svpp::ir::ir_cache_detail {

inline constexpr size_t kMaxCacheElements = 32'000'000u;
inline constexpr uint64_t kMaxHydratedBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
inline constexpr uint32_t kMaxCacheDepth = 4096u;
inline constexpr uint32_t kMaxSliceParentDepth = 64u;
inline constexpr uint32_t kMaxLogic4Words = 1'048'576u;
inline constexpr uint32_t kMaxLogic4Bits = kMaxLogic4Words * 32u;
inline constexpr uint32_t kNoId = std::numeric_limits<uint32_t>::max();
using svpp::ir::kMaxDpiTypeKind;
using svpp::ir::kMaxHvlKind;
using svpp::ir::kMaxSysFuncKind;
inline constexpr uint8_t kMaxHvlKindRaw = static_cast<uint8_t>(kMaxHvlKind);

enum class IrPackSectionId : uint16_t {
  kStringPool = 1,
  kPathHash = 2,
  kLogic4Pool = 3,
  kFiles = 4,
  kScopes = 5,
  kStructLayouts = 6,
  kSignals = 7,
  kSignalAliases = 8,
  kArrays = 9,
  kNets = 10,
  kExprArena = 11,
  kStmtArena = 12,
  kProcessTemplates = 13,
  kProcesses = 14,
  kSubprograms = 15,
  kEnumsClasses = 16,
  kConstraints = 17,
  kCovergroups = 18,
  kSva = 19,
  kClockings = 20,
  kGls = 21,
  kGateSwitch = 22,
};

inline constexpr uint16_t kCurrentSectionVersion = 1u;

// =============================================================================
// Envelope & Deterministic Path Hashing Helpers
// =============================================================================

[[nodiscard]] inline uint64_t HashIrPath(std::string_view key) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (const char c : key) {
    h ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
    h *= 1099511628211ULL;
  }
  h ^= h >> 33u;
  h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33u;
  h *= 0xc4ceb9fe1a85ec53ULL;
  h ^= h >> 33u;
  return h;
}

[[nodiscard]] std::vector<uint8_t> WrapIrPackEnvelope(std::span<const uint8_t> payload,
                                                      cache::Blake3Digest* out_digest = nullptr);

[[nodiscard]] std::optional<std::span<const uint8_t>> UnwrapVerifiedIrPackEnvelope(
    std::span<const uint8_t> raw, cache::Blake3Digest* out_digest = nullptr) noexcept;

[[nodiscard]] inline ir_pack::SourceLocFb PackLoc(const SourceLoc& loc) noexcept {
  return ir_pack::SourceLocFb(loc.file, loc.line, loc.column);
}

[[nodiscard]] inline SourceLoc UnpackLoc(const ir_pack::SourceLocFb* loc) noexcept {
  if (loc == nullptr) {
    return SourceLoc::Unknown();
  }
  return SourceLoc{.file = loc->file(), .line = loc->line(), .column = loc->column()};
}

[[nodiscard]] inline SourceLoc UnpackLoc(const ir_pack::SourceLocFb& loc) noexcept {
  return SourceLoc{.file = loc.file(), .line = loc.line(), .column = loc.column()};
}

[[nodiscard]] inline uint8_t EncodeBit4(Bit4 b) noexcept {
  switch (b) {
    case Bit4::kZero:
      return 0u;
    case Bit4::kOne:
      return 1u;
    case Bit4::kX:
      return 2u;
    case Bit4::kZ:
      return 3u;
  }
  return 2u;
}

[[nodiscard]] inline Result<Bit4> DecodeBit4(uint8_t raw) {
  switch (raw) {
    case 0u:
      return Bit4::kZero;
    case 1u:
      return Bit4::kOne;
    case 2u:
      return Bit4::kX;
    case 3u:
      return Bit4::kZ;
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid Bit4 enum value in IR pack"));
  }
}

template <typename Enum, Enum MaxVal>
[[nodiscard]] inline Result<Enum> CheckedEnum(uint8_t raw, const char* what) {
  if (raw > static_cast<uint8_t>(MaxVal)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, what));
  }
  return static_cast<Enum>(raw);
}

[[nodiscard]] inline bool ValidPositiveScale(double s) noexcept {
  return std::isfinite(s) && s >= 0.0;
}

// =============================================================================
// String Pool & Logic4 Pool Builders (Deterministic Interning)
// =============================================================================

struct StringPoolBuilder {
  std::vector<uint8_t> blob;
  std::vector<uint32_t> offsets{0u};
  StringMap<uint32_t> index;

  StringPoolBuilder() { (void)Intern(""); }

  uint32_t Intern(std::string_view sv) {
    if (const auto it = index.find(sv); it != index.end()) {
      return it->second;
    }
    const uint32_t id = static_cast<uint32_t>(offsets.size() - 1u);
    blob.insert(blob.end(), sv.begin(), sv.end());
    offsets.push_back(static_cast<uint32_t>(blob.size()));
    index.emplace(std::string(sv), id);
    return id;
  }

  flatbuffers::Offset<ir_pack::StringPoolSection> Finish(
      flatbuffers::FlatBufferBuilder& fbb) const {
    return ir_pack::CreateStringPoolSection(fbb, fbb.CreateVector(blob), fbb.CreateVector(offsets));
  }
};

struct Logic4Key {
  uint32_t width = 0;
  bool is_signed = false;
  std::vector<uint32_t> words;  // val_words followed by xz_words
  bool operator==(const Logic4Key&) const = default;
};

struct Logic4KeyHash {
  size_t operator()(const Logic4Key& k) const noexcept {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) noexcept { h = (h ^ v) * 1099511628211ULL; };
    mix(k.width);
    mix(k.is_signed ? 1u : 0u);
    mix(k.words.size());
    for (uint32_t w : k.words) {
      mix(w);
    }
    return static_cast<size_t>(h);
  }
};

struct Logic4PoolBuilder {
  std::vector<uint32_t> words;
  std::vector<ir_pack::Logic4DescFb> entries;
  std::unordered_map<Logic4Key, uint32_t, Logic4KeyHash> dedup;

  Result<uint32_t> Intern(const Logic4& v) {
    const uint32_t w = v.Width();
    const auto vw = v.ValWords();
    const auto xw = v.XzWords();
    const uint32_t wc = static_cast<uint32_t>(vw.size());
    if (w == 0u || wc == 0u || wc > kMaxLogic4Words || WordCount(w) != wc || xw.size() != wc) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid Logic4 value during IR pack"));
    }
    Logic4Key key;
    key.width = w;
    key.is_signed = v.IsSigned();
    key.words.reserve(static_cast<size_t>(wc) * 2u);
    key.words.insert(key.words.end(), vw.begin(), vw.end());
    key.words.insert(key.words.end(), xw.begin(), xw.end());
    if (const auto it = dedup.find(key); it != dedup.end()) {
      return it->second;
    }
    if (words.size() + key.words.size() > std::numeric_limits<uint32_t>::max()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "Logic4 pool word offset overflow"));
    }
    const uint32_t id = static_cast<uint32_t>(entries.size());
    const uint32_t word_offset = static_cast<uint32_t>(words.size());
    words.insert(words.end(), key.words.begin(), key.words.end());
    entries.emplace_back(w, word_offset, wc, v.IsSigned() ? 1u : 0u);
    dedup.emplace(std::move(key), id);
    return id;
  }

  flatbuffers::Offset<ir_pack::Logic4PoolSection> Finish(
      flatbuffers::FlatBufferBuilder& fbb) const {
    return ir_pack::CreateLogic4PoolSection(fbb, fbb.CreateVector(words),
                                            fbb.CreateVectorOfStructs(entries));
  }
};

// =============================================================================
// Writer Context (All Flat Arenas)
// =============================================================================

struct PackWriterCtx {
  flatbuffers::FlatBufferBuilder fbb{4096};
  StringPoolBuilder strings;
  Logic4PoolBuilder logic4s;
  uint32_t depth = 0u;

  // Expr / Lval / BitSlice / FormatPrint arenas
  std::vector<ir_pack::BitSliceFb> bit_slices;
  std::vector<ir_pack::ClockingDriveFb> clocking_drives;
  std::vector<ir_pack::TaggedMemberCheckFb> tag_checks;
  std::vector<flatbuffers::Offset<ir_pack::PrintFieldFb>> print_fields;
  std::vector<flatbuffers::Offset<ir_pack::FormatPrintFb>> format_prints;

  std::vector<ir_pack::LvalHeaderFb> lvals;
  std::vector<ir_pack::LvalSignalFb> lval_signals;
  std::vector<flatbuffers::Offset<ir_pack::LvalArrayFb>> lval_arrays;
  std::vector<ir_pack::LvalLocalFb> lval_locals;
  std::vector<flatbuffers::Offset<ir_pack::LvalConcatFb>> lval_concats;
  std::vector<ir_pack::LvalArrayRefFb> lval_array_refs;
  std::vector<ir_pack::LvalHvlIndexFb> lval_hvl_indices;
  std::vector<ir_pack::LvalObjFieldFb> lval_obj_fields;
  std::vector<flatbuffers::Offset<ir_pack::LvalStreamFb>> lval_streams;

  std::vector<ir_pack::ExprHeaderFb> exprs;
  std::vector<ir_pack::ExprConstFb> expr_consts;
  std::vector<ir_pack::ExprStringConstFb> expr_string_consts;
  std::vector<ir_pack::ExprSignalReadFb> expr_signal_reads;
  std::vector<flatbuffers::Offset<ir_pack::ExprArrayReadFb>> expr_array_reads;
  std::vector<ir_pack::ExprLocalReadFb> expr_local_reads;
  std::vector<ir_pack::ExprUnaryFb> expr_unaries;
  std::vector<ir_pack::ExprBinaryFb> expr_binaries;
  std::vector<ir_pack::ExprTernaryFb> expr_ternaries;
  std::vector<flatbuffers::Offset<ir_pack::ExprConcatFb>> expr_concats;
  std::vector<flatbuffers::Offset<ir_pack::ExprReplicateFb>> expr_replicates;
  std::vector<ir_pack::ExprSliceFb> expr_slices;
  std::vector<ir_pack::ExprCastFb> expr_casts;
  std::vector<flatbuffers::Offset<ir_pack::ExprSysFuncFb>> expr_sysfuncs;
  std::vector<flatbuffers::Offset<ir_pack::ExprFuncCallFb>> expr_funccalls;
  std::vector<flatbuffers::Offset<ir_pack::ExprInsideFb>> expr_insides;
  std::vector<ir_pack::ExprAssignFb> expr_assigns;
  std::vector<flatbuffers::Offset<ir_pack::ExprHvlNewFb>> expr_hvl_news;
  std::vector<flatbuffers::Offset<ir_pack::ExprHvlMethodCallFb>> expr_hvl_method_calls;
  std::vector<ir_pack::ExprHvlIndexReadFb> expr_hvl_index_reads;
  std::vector<ir_pack::ExprObjFieldReadFb> expr_obj_field_reads;
  std::vector<ir_pack::ExprScopeHandleFb> expr_scope_handles;
  std::vector<flatbuffers::Offset<ir_pack::ExprScopeArrayIndexFb>> expr_scope_array_indices;
  std::vector<flatbuffers::Offset<ir_pack::RandomizePayloadFb>> expr_randomizes;
  std::vector<ir_pack::ExprCrvModeFb> expr_crv_modes;
  std::vector<ir_pack::ExprCovTypeQueryFb> expr_cov_type_queries;
  std::vector<flatbuffers::Offset<ir_pack::ExprStreamFb>> expr_streams;
  std::vector<ir_pack::ExprArrayMethodFb> expr_array_methods;
  std::vector<flatbuffers::Offset<ir_pack::ExprCollectionLitFb>> expr_collection_lits;

  // Stmt arena
  std::vector<ir_pack::StmtHeaderFb> stmts;
  std::vector<ir_pack::AssignIntraDelayFb> assign_intras;
  std::vector<flatbuffers::Offset<ir_pack::StmtBlockFb>> stmt_blocks;
  std::vector<ir_pack::StmtAssignFb> stmt_assigns;
  std::vector<flatbuffers::Offset<ir_pack::StmtForceReleaseFb>> stmt_force_releases;
  std::vector<ir_pack::StmtIfFb> stmt_ifs;
  std::vector<flatbuffers::Offset<ir_pack::StmtCaseFb>> stmt_cases;
  std::vector<flatbuffers::Offset<ir_pack::StmtForFb>> stmt_fors;
  std::vector<ir_pack::StmtWhileFb> stmt_whiles;
  std::vector<ir_pack::StmtRepeatFb> stmt_repeats;
  std::vector<ir_pack::StmtForeverFb> stmt_forevers;
  std::vector<ir_pack::StmtDelayFb> stmt_delays;
  std::vector<flatbuffers::Offset<ir_pack::StmtEventWaitFb>> stmt_event_waits;
  std::vector<flatbuffers::Offset<ir_pack::StmtTaskCallFb>> stmt_task_calls;
  std::vector<ir_pack::StmtReturnFb> stmt_returns;
  std::vector<flatbuffers::Offset<ir_pack::StmtDisplayFb>> stmt_displays;
  std::vector<ir_pack::StmtFinishFb> stmt_finishes;
  std::vector<ir_pack::StmtAssertFb> stmt_asserts;
  std::vector<flatbuffers::Offset<ir_pack::StmtForkFb>> stmt_forks;
  std::vector<ir_pack::StmtWaitCondFb> stmt_wait_conds;
  std::vector<ir_pack::StmtReadMemFb> stmt_read_mems;
  std::vector<flatbuffers::Offset<ir_pack::StmtAssertControlFb>> stmt_assert_controls;
  std::vector<ir_pack::StmtExpectFb> stmt_expects;
  std::vector<ir_pack::StmtDisableBlockFb> stmt_disable_blocks;
  std::vector<ir_pack::StmtCastFb> stmt_casts;
  std::vector<flatbuffers::Offset<ir_pack::StmtFileIoFb>> stmt_file_ios;
  std::vector<flatbuffers::Offset<ir_pack::StmtTimeSysTaskFb>> stmt_time_sys_tasks;
  std::vector<ir_pack::StmtTriggerEventFb> stmt_trigger_events;
  std::vector<ir_pack::StmtWaitEventHandleFb> stmt_wait_event_handles;
  std::vector<flatbuffers::Offset<ir_pack::StmtWaitOrderFb>> stmt_wait_orders;
  std::vector<flatbuffers::Offset<ir_pack::StmtHvlMethodCallFb>> stmt_hvl_method_calls;
  std::vector<ir_pack::StmtCycleDelayFb> stmt_cycle_delays;
  std::vector<ir_pack::StmtRandomizeFb> stmt_randomizes;
  std::vector<ir_pack::StmtCrvModeFb> stmt_crv_modes;
  std::vector<ir_pack::StmtCovDbFb> stmt_cov_dbs;
  std::vector<ir_pack::StmtArrayMethodFb> stmt_array_methods;
  std::vector<flatbuffers::Offset<ir_pack::StmtDumpControlFb>> stmt_dump_controls;
  std::vector<ir_pack::StmtHdlXmrOpFb> stmt_hdl_xmr_ops;

  // Constraints arenas (referenced by both ConstraintClassIR and RandomizeIrExpr)
  std::vector<ir_pack::CIndexedPathHopFb> c_hops;
  std::vector<ir_pack::CExprHeaderFb> c_exprs;
  std::vector<ir_pack::CExprConstFb> c_consts;
  std::vector<ir_pack::CExprVarRefFb> c_var_refs;
  std::vector<flatbuffers::Offset<ir_pack::CExprArrayIndexFb>> c_array_indices;
  std::vector<flatbuffers::Offset<ir_pack::CExprArraySizeFb>> c_array_sizes;
  std::vector<ir_pack::CExprArrayReduceFb> c_array_reduces;
  std::vector<ir_pack::CExprUnaryFb> c_unaries;
  std::vector<ir_pack::CExprBinaryFb> c_binaries;
  std::vector<ir_pack::CExprTernaryFb> c_ternaries;
  std::vector<ir_pack::CExprSliceFb> c_slices;
  std::vector<ir_pack::CExprCastFb> c_casts;
  std::vector<ir_pack::CExprSysFuncFb> c_sysfuncs;
  std::vector<flatbuffers::Offset<ir_pack::CExprInsideFb>> c_insides;
  std::vector<ir_pack::CExprLoopFoldFb> c_loop_folds;

  std::vector<ir_pack::CItemHeaderFb> c_items;
  std::vector<ir_pack::CItemExprFb> ci_exprs;
  std::vector<flatbuffers::Offset<ir_pack::CItemDistFb>> ci_dists;
  std::vector<flatbuffers::Offset<ir_pack::CItemSolveOrderFb>> ci_solve_orders;
  std::vector<flatbuffers::Offset<ir_pack::CItemImplicationFb>> ci_implications;
  std::vector<flatbuffers::Offset<ir_pack::CItemIfElseFb>> ci_if_elses;
  std::vector<flatbuffers::Offset<ir_pack::CItemUniqueFb>> ci_uniques;
  std::vector<flatbuffers::Offset<ir_pack::CItemForeachFb>> ci_foreaches;
  std::vector<flatbuffers::Offset<ir_pack::ConstraintBlockFb>> c_blocks;

  // DPI struct fields arena
  std::vector<flatbuffers::Offset<ir_pack::DpiStructFieldFb>> dpi_struct_fields;

  // CrossSelect arena
  std::vector<flatbuffers::Offset<ir_pack::CrossSelectFb>> cross_selects;

  // SVA seq & prop arenas
  std::vector<flatbuffers::Offset<ir_pack::SvaSeqNodeFb>> sva_seqs;
  std::vector<ir_pack::SvaPropNodeFb> sva_props;
};

struct PackWriteDepthGuard {
  PackWriterCtx& ctx;
  bool entered = false;
  explicit PackWriteDepthGuard(PackWriterCtx& c) noexcept : ctx(c) {
    if (ctx.depth < kMaxCacheDepth) {
      ++ctx.depth;
      entered = true;
    }
  }
  ~PackWriteDepthGuard() {
    if (entered) {
      --ctx.depth;
    }
  }
  PackWriteDepthGuard(const PackWriteDepthGuard&) = delete;
  PackWriteDepthGuard& operator=(const PackWriteDepthGuard&) = delete;
};

// =============================================================================
// Reader Context (Bounds, Cycle & Budget Guards)
// =============================================================================

struct PackReaderCtx {
  const ir_pack::IrPack* root = nullptr;
  const ir_pack::StringPoolSection* string_pool = nullptr;
  const ir_pack::Logic4PoolSection* logic4_pool = nullptr;
  const ir_pack::ExprArenaSection* expr_arena = nullptr;
  const ir_pack::StmtArenaSection* stmt_arena = nullptr;
  const ir_pack::ConstraintsSection* constraints = nullptr;
  const ir_pack::SubprogramsSection* subprograms = nullptr;
  const ir_pack::CovergroupsSection* covergroups = nullptr;
  const ir_pack::SvaSection* sva = nullptr;

  uint32_t depth = 0u;
  size_t hydrated_nodes = 0u;
  uint64_t hydrated_bytes = 0u;

  // Cycle-detection visiting states (0 = unvisited, 1 = active on stack, 2 = memoized done)
  std::vector<uint8_t> expr_visiting;
  std::vector<uint8_t> lval_visiting;
  std::vector<uint8_t> slice_visiting;
  std::vector<uint8_t> pf_visiting;
  std::vector<uint8_t> stmt_visiting;
  std::vector<uint8_t> dpi_field_visiting;
  std::vector<uint8_t> cexpr_state;
  std::vector<ir::ConstraintExprPtr> cexpr_cache;
  std::vector<uint8_t> citem_visiting;
  std::vector<uint8_t> csel_state;
  std::vector<ir::CrossSelectExprPtr> csel_cache;
  std::vector<uint8_t> sva_seq_visiting;
  std::vector<uint8_t> sva_prop_visiting;
  std::unordered_map<uint32_t, std::shared_ptr<ir::IrExpr>> shared_iff_cache;

  [[nodiscard]] Status ChargeBytes(uint64_t bytes) {
    if (bytes > kMaxHydratedBytes || hydrated_bytes > kMaxHydratedBytes - bytes) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack hydration byte budget exceeded"));
    }
    hydrated_bytes += bytes;
    return OkStatus();
  }

  template <typename T>
  [[nodiscard]] Status ChargeVec(size_t count) {
    if (count == 0u) {
      return OkStatus();
    }
    constexpr uint64_t kElemSize = static_cast<uint64_t>(sizeof(T));
    if (count > kMaxHydratedBytes / kElemSize) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack hydration byte budget exceeded"));
    }
    return ChargeBytes(static_cast<uint64_t>(count) * kElemSize);
  }

  [[nodiscard]] Status BumpBudget() {
    if (++hydrated_nodes > kMaxCacheElements) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "IR pack hydrated node budget exceeded (DAG expansion)"));
    }
    return ChargeBytes(64u);
  }

  [[nodiscard]] Result<std::string_view> GetStrView(uint32_t id) const;
  [[nodiscard]] Result<std::string> GetStr(uint32_t id);
  [[nodiscard]] Result<Logic4> GetLogic4(uint32_t id);
  [[nodiscard]] Result<std::shared_ptr<ir::IrExpr>> ReadSharedIffExpr(uint32_t expr_id);
};

struct PackReadDepthGuard {
  PackReaderCtx& ctx;
  bool entered = false;
  explicit PackReadDepthGuard(PackReaderCtx& c) noexcept : ctx(c) {
    if (ctx.depth < kMaxCacheDepth) {
      ++ctx.depth;
      entered = true;
    }
  }
  ~PackReadDepthGuard() {
    if (entered) {
      --ctx.depth;
    }
  }
  PackReadDepthGuard(const PackReadDepthGuard&) = delete;
  PackReadDepthGuard& operator=(const PackReadDepthGuard&) = delete;
};

// =============================================================================
// Writer Function Declarations
// =============================================================================

[[nodiscard]] Result<std::vector<uint8_t>> BuildIrPackFlatBuffer(
    const SimDesign& design, std::string_view source_fingerprint);

// Core helpers (`ir_pack_writer_core.cpp`)
[[nodiscard]] ir_pack::ClassFieldDimFb PackClassFieldDim(const ir::ClassFieldDim& d) noexcept;
[[nodiscard]] Result<flatbuffers::Offset<ir_pack::LocalSlotMetaFb>> PackLocalSlotMeta(
    PackWriterCtx& ctx, const ir::LocalSlotMeta& lm);

// Expr / Lval / Slice / FormatPrint (`ir_pack_writer_expr.cpp`)
[[nodiscard]] Result<uint32_t> EmitBitSlice(PackWriterCtx& ctx,
                                            const ir::OptionalBox<ir::BitSliceTarget>& sl);
[[nodiscard]] Result<uint32_t> EmitLvalue(PackWriterCtx& ctx, const ir::IrLvalue& lv);
[[nodiscard]] Result<uint32_t> EmitExpr(PackWriterCtx& ctx, const ir::IrExpr* expr);
[[nodiscard]] Result<uint32_t> EmitRandomizePayload(PackWriterCtx& ctx,
                                                    const ir::RandomizeIrExpr& n);
[[nodiscard]] flatbuffers::Offset<ir_pack::ExprArenaSection> FinishExprArenaSection(
    PackWriterCtx& ctx);

// Stmt / Sensitivity / GateEvalSpec (`ir_pack_writer_stmt.cpp`)
[[nodiscard]] Result<ir_pack::SensitivityFb> PackSensitivity(PackWriterCtx& ctx,
                                                             const ir::Sensitivity& s);
[[nodiscard]] Result<uint32_t> EmitStmt(PackWriterCtx& ctx, const ir::IrStmt* stmt);
[[nodiscard]] Result<flatbuffers::Offset<ir_pack::GateEvalSpecFb>> PackGateEvalSpec(
    PackWriterCtx& ctx, const ir::GateEvalSpec& gs);
[[nodiscard]] flatbuffers::Offset<ir_pack::StmtArenaSection> FinishStmtArenaSection(
    PackWriterCtx& ctx);

// HVL / CRV / Covergroup / SVA / Clockings / Subprograms (`ir_pack_writer_hvl.cpp`)
[[nodiscard]] ir_pack::RandFieldDeclFb PackRandFieldDecl(PackWriterCtx& ctx,
                                                         const ir::RandFieldDecl& f);
[[nodiscard]] Result<uint32_t> EmitConstraintBlock(PackWriterCtx& ctx,
                                                   const ir::ConstraintBlockIR& blk);
[[nodiscard]] Result<flatbuffers::Offset<ir_pack::SubprogramsSection>> BuildSubprogramsSection(
    PackWriterCtx& ctx, const SimDesign& d);
[[nodiscard]] Result<flatbuffers::Offset<ir_pack::EnumsClassesSection>> BuildEnumsClassesSection(
    PackWriterCtx& ctx, const SimDesign& d);
[[nodiscard]] Result<flatbuffers::Offset<ir_pack::ConstraintsSection>> BuildConstraintsSection(
    PackWriterCtx& ctx, const SimDesign& d);
[[nodiscard]] Result<flatbuffers::Offset<ir_pack::CovergroupsSection>> BuildCovergroupsSection(
    PackWriterCtx& ctx, const SimDesign& d);
[[nodiscard]] Result<flatbuffers::Offset<ir_pack::SvaSection>> BuildSvaSection(PackWriterCtx& ctx,
                                                                               const SimDesign& d);
[[nodiscard]] Result<flatbuffers::Offset<ir_pack::ClockingsSection>> BuildClockingsSection(
    PackWriterCtx& ctx, const SimDesign& d);

// GLS & GateSwitch (`ir_pack_writer_gls.cpp`)
[[nodiscard]] flatbuffers::Offset<ir_pack::GlsSection> BuildGlsSection(PackWriterCtx& ctx,
                                                                       const ir::GlsTimingIR& gls);
[[nodiscard]] flatbuffers::Offset<ir_pack::GateSwitchSection> BuildGateSwitchSection(
    PackWriterCtx& ctx, const ir::GateSwitchIR& gs);

// =============================================================================
// Reader Function Declarations
// =============================================================================

// Core helpers (`ir_pack_mapped_view.cpp`, `ir_pack_reader_core.cpp`)
[[nodiscard]] Status HydrateCoreSections(PackReaderCtx& ctx, SimDesign& d);
[[nodiscard]] Result<ir::ClassFieldDim> UnpackClassFieldDim(const ir_pack::ClassFieldDimFb& fb);
[[nodiscard]] Result<ir::LocalSlotMeta> UnpackLocalSlotMeta(PackReaderCtx& ctx,
                                                            const ir_pack::LocalSlotMetaFb* fb);

// Expr / Lval / Slice / FormatPrint (`ir_pack_reader_lval.cpp`, `ir_pack_reader_expr.cpp`)
[[nodiscard]] Result<ir::OptionalBox<ir::BitSliceTarget>> HydrateBitSlice(PackReaderCtx& ctx,
                                                                          uint32_t slice_id);
[[nodiscard]] Result<std::unique_ptr<ir::FormatPrintInfo>> HydrateFormatPrint(PackReaderCtx& ctx,
                                                                              uint32_t fp_id);
[[nodiscard]] Result<ir::IrLvalue> HydrateLvalue(PackReaderCtx& ctx, uint32_t lval_id);
[[nodiscard]] Result<ir::IrExprPtr> HydrateExpr(PackReaderCtx& ctx, uint32_t expr_id);
[[nodiscard]] Result<ir::RandomizeIrExpr> HydrateRandomizePayload(PackReaderCtx& ctx,
                                                                  uint32_t rand_id);

// Stmt / Sensitivity / GateEvalSpec (`ir_pack_reader_stmt.cpp`)
[[nodiscard]] Result<ir::Sensitivity> HydrateSensitivity(PackReaderCtx& ctx,
                                                         const ir_pack::SensitivityFb& fb);
[[nodiscard]] Result<ir::IrStmtPtr> HydrateStmt(PackReaderCtx& ctx, uint32_t stmt_id);
[[nodiscard]] Result<ir::GateEvalSpec> HydrateGateEvalSpec(PackReaderCtx& ctx,
                                                           const ir_pack::GateEvalSpecFb* fb);

// HVL / CRV / Covergroup / SVA / Clockings / Subprograms (`ir_pack_reader_hvl.cpp`)
[[nodiscard]] Result<ir::RandFieldDecl> UnpackRandFieldDecl(PackReaderCtx& ctx,
                                                            const ir_pack::RandFieldDeclFb& fb);
[[nodiscard]] Result<ir::ConstraintBlockIR> HydrateConstraintBlock(PackReaderCtx& ctx,
                                                                   uint32_t block_id);
[[nodiscard]] Status HydrateSubprogramsSection(PackReaderCtx& ctx, SimDesign& d);
[[nodiscard]] Status HydrateEnumsClassesSection(PackReaderCtx& ctx, SimDesign& d);
[[nodiscard]] Status HydrateConstraintsSection(PackReaderCtx& ctx, SimDesign& d);
[[nodiscard]] Status HydrateCovergroupsSection(PackReaderCtx& ctx, SimDesign& d);
[[nodiscard]] Status HydrateSvaSection(PackReaderCtx& ctx, SimDesign& d);
[[nodiscard]] Status HydrateClockingsSection(PackReaderCtx& ctx, SimDesign& d);

// GLS & GateSwitch (`ir_pack_reader_gls.cpp`)
[[nodiscard]] Status HydrateGlsSection(PackReaderCtx& ctx, ir::GlsTimingIR& gls);
[[nodiscard]] Status HydrateGateSwitchSection(PackReaderCtx& ctx, ir::GateSwitchIR& gs);

// Post-load validators (`ir_cache_validate.cpp`, `ir_pack_validate_gls.cpp`)
[[nodiscard]] Status ValidateDeserializedTemplateSlots(const ir::SimDesign& d);
[[nodiscard]] Status ValidateDeserializedGlsAndGateSwitch(const ir::SimDesign& d);

}  // namespace svpp::ir::ir_cache_detail
