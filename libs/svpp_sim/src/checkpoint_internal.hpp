// =============================================================================
// svpp_sim/src/checkpoint_internal.hpp — Private Binary Codec & Stmt/Expr Table
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Internal framing and binary codec shared across `checkpoint.cpp`,
// `checkpoint_load.cpp`, `checkpoint_hvl.cpp`, and `checkpoint_ext.cpp`:
//   1. `StmtPointerTable`: deterministic preorder index over all `IrStmt`,
//      out-lvalue vectors, and `iff` expressions in `SimDesign`, allowing
//      process `ExecFrame` pointers and waiters to serialize as stable 32-bit
//      IDs across restart runs.
//   2. `BinWriter` / `BinReader`: little-endian, exception-free binary codec
//      for scalars, strings, byte blobs, 4-state `Logic4` planes, and
//      `HvlValue` tagged variants. `BinReader::NeedElements` performs
//      overflow-free bounds validation prior to any container allocation.
//   3. Cross-TU helpers (`ComputeDesignFingerprint`, `ReadAndVerifyCheckpointFile`,
//      `WriteHvlHeapSection`, `ReadHvlHeapSection`) keeping each translation
//      unit focused and bounded.
// =============================================================================

/// @file checkpoint_internal.hpp
/// @brief Private checkpoint binary codec, deterministic IR pointer table, and
///        cross-TU framing/HVL serialization declarations for `svpp_sim`.

#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "kernel_internal.hpp"
#include "svpp/sim/checkpoint.hpp"

namespace svpp::sim::ckpt_detail {

struct StmtPointerTable {
  std::vector<const ir::IrStmt*> id_to_stmt;
  std::unordered_map<const ir::IrStmt*, uint32_t> stmt_to_id;
  std::vector<const std::vector<std::optional<ir::IrLvalue>>*> id_to_lvals;
  std::unordered_map<const std::vector<std::optional<ir::IrLvalue>>*, uint32_t> lvals_to_id;
  std::vector<const ir::IrExpr*> id_to_expr;
  std::unordered_map<const ir::IrExpr*, uint32_t> expr_to_id;

  StmtPointerTable() {
    id_to_stmt.push_back(nullptr);
    id_to_lvals.push_back(nullptr);
    id_to_expr.push_back(nullptr);
  }

  void IndexExpr(const ir::IrExpr* ex) {
    if (ex == nullptr || expr_to_id.contains(ex)) {
      return;
    }
    const auto id = static_cast<uint32_t>(id_to_expr.size());
    id_to_expr.push_back(ex);
    expr_to_id.emplace(ex, id);
  }

  void IndexStmt(const ir::IrStmt* st) {
    if (st == nullptr || stmt_to_id.contains(st)) {
      return;
    }
    const auto id = static_cast<uint32_t>(id_to_stmt.size());
    id_to_stmt.push_back(st);
    stmt_to_id.emplace(st, id);

    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            for (const auto& s : node.stmts) {
              IndexStmt(s.get());
            }
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            IndexStmt(node.then_branch.get());
            IndexStmt(node.else_branch.get());
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            for (const auto& item : node.items) {
              IndexStmt(item.body.get());
            }
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            for (const auto& s : node.init) {
              IndexStmt(s.get());
            }
            for (const auto& s : node.step) {
              IndexStmt(s.get());
            }
            IndexStmt(node.body.get());
          } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
            for (const ir::Sensitivity& ev : node.events) {
              IndexExpr(ev.iff_expr.get());
            }
            IndexStmt(node.body.get());
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                               std::is_same_v<T, ir::RepeatIrStmt> ||
                               std::is_same_v<T, ir::ForeverIrStmt> ||
                               std::is_same_v<T, ir::DelayIrStmt> ||
                               std::is_same_v<T, ir::WaitCondIrStmt> ||
                               std::is_same_v<T, ir::WaitEventHandleIrStmt> ||
                               std::is_same_v<T, ir::CycleDelayIrStmt>) {
            IndexStmt(node.body.get());
          } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
            for (const auto& b : node.branches) {
              IndexStmt(b.get());
            }
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
            if (node != nullptr) {
              IndexStmt(node->pass_stmt.get());
              IndexStmt(node->fail_stmt.get());
            }
          } else if constexpr (std::is_same_v<T, ir::WaitOrderIrStmt> ||
                               std::is_same_v<T, ir::ExpectIrStmt>) {
            IndexStmt(node.pass_stmt.get());
            IndexStmt(node.fail_stmt.get());
          } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
            const auto* ptr = &node.arg_lvals;
            if (!lvals_to_id.contains(ptr)) {
              const auto lid = static_cast<uint32_t>(id_to_lvals.size());
              id_to_lvals.push_back(ptr);
              lvals_to_id.emplace(ptr, lid);
            }
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrStmt>>) {
            if (node != nullptr) {
              const auto* ptr = &node->arg_lvals;
              if (!lvals_to_id.contains(ptr)) {
                const auto lid = static_cast<uint32_t>(id_to_lvals.size());
                id_to_lvals.push_back(ptr);
                lvals_to_id.emplace(ptr, lid);
              }
            }
          }
        },
        st->node);
  }

  static StmtPointerTable Build(const ir::SimDesign& design) {
    StmtPointerTable tbl;
    for (const ir::SimProcess& p : design.processes) {
      tbl.IndexStmt(p.body.get());
    }
    for (const ir::ProcessTemplate& tmpl : design.process_templates) {
      tbl.IndexStmt(tmpl.body.get());
    }
    for (const ir::SimSubprogram& sub : design.subprograms) {
      for (const auto& s : sub.body) {
        tbl.IndexStmt(s.get());
      }
    }
    return tbl;
  }

  [[nodiscard]] uint32_t EncodeStmt(const ir::IrStmt* st) const noexcept {
    if (st == nullptr) {
      return 0u;
    }
    const auto it = stmt_to_id.find(st);
    return (it != stmt_to_id.end()) ? it->second : 0u;
  }

  [[nodiscard]] uint32_t EncodeDisplay(const ir::DisplayIrStmt* ds) const noexcept {
    if (ds == nullptr) {
      return 0u;
    }
    for (size_t i = 1u; i < id_to_stmt.size(); ++i) {
      if (const auto* d = std::get_if<ir::DisplayIrStmt>(&id_to_stmt[i]->node); d == ds) {
        return static_cast<uint32_t>(i);
      }
    }
    return 0u;
  }

  [[nodiscard]] const ir::DisplayIrStmt* DecodeDisplay(uint32_t stmt_id) const noexcept {
    if (stmt_id == 0u || stmt_id >= id_to_stmt.size() || id_to_stmt[stmt_id] == nullptr) {
      return nullptr;
    }
    return std::get_if<ir::DisplayIrStmt>(&id_to_stmt[stmt_id]->node);
  }

  [[nodiscard]] uint32_t EncodeLvals(
      const std::vector<std::optional<ir::IrLvalue>>* lv) const noexcept {
    if (lv == nullptr) {
      return 0u;
    }
    const auto it = lvals_to_id.find(lv);
    return (it != lvals_to_id.end()) ? it->second : 0u;
  }

  [[nodiscard]] uint32_t EncodeExpr(const ir::IrExpr* ex) const noexcept {
    if (ex == nullptr) {
      return 0u;
    }
    const auto it = expr_to_id.find(ex);
    return (it != expr_to_id.end()) ? it->second : 0u;
  }
};

struct BinWriter {
  std::vector<uint8_t> buf;

  void U8(uint8_t v) { buf.push_back(v); }
  void Bool(bool v) { buf.push_back(v ? 1u : 0u); }
  void U32(uint32_t v) {
    for (size_t i = 0; i < 4u; ++i) {
      buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  }
  void U64(uint64_t v) {
    for (size_t i = 0; i < 8u; ++i) {
      buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  }
  void I64(int64_t v) { U64(static_cast<uint64_t>(v)); }
  void Str(std::string_view s) {
    U32(static_cast<uint32_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
  }
  void Bytes(std::span<const uint8_t> data) {
    U32(static_cast<uint32_t>(data.size()));
    buf.insert(buf.end(), data.begin(), data.end());
  }
  void Logic(const Logic4& lv) {
    U32(lv.Width());
    Bool(lv.IsSigned());
    const auto vw = lv.ValWords();
    const auto xw = lv.XzWords();
    U32(static_cast<uint32_t>(vw.size()));
    for (uint32_t w : vw) {
      U32(w);
    }
    for (uint32_t w : xw) {
      U32(w);
    }
  }
  void Value(const HvlValue& hv) {
    Bool(hv.is_string);
    if (hv.is_string) {
      Str(hv.str);
    } else {
      Logic(hv.bits);
    }
  }
};

struct BinReader {
  std::span<const uint8_t> buf;
  size_t pos = 0;

  [[nodiscard]] bool Need(size_t n) const noexcept { return n <= buf.size() - pos; }
  /// Overflow-free pre-allocation check ensuring at least `count * min_bytes_per_elem`
  /// unread bytes remain in `buf` before resizing a target container.
  [[nodiscard]] bool NeedElements(size_t count, size_t min_bytes_per_elem) const noexcept {
    if (min_bytes_per_elem == 0u) {
      return true;
    }
    return count <= (buf.size() - pos) / min_bytes_per_elem;
  }
  bool U8(uint8_t& out) noexcept {
    if (!Need(1u)) {
      return false;
    }
    out = buf[pos++];
    return true;
  }
  bool Bool(bool& out) noexcept {
    uint8_t b = 0;
    if (!U8(b)) {
      return false;
    }
    out = (b != 0u);
    return true;
  }
  bool U32(uint32_t& out) noexcept {
    if (!Need(4u)) {
      return false;
    }
    out = 0;
    for (size_t i = 0; i < 4u; ++i) {
      out |= static_cast<uint32_t>(buf[pos++]) << (i * 8u);
    }
    return true;
  }
  bool U64(uint64_t& out) noexcept {
    if (!Need(8u)) {
      return false;
    }
    out = 0;
    for (size_t i = 0; i < 8u; ++i) {
      out |= static_cast<uint64_t>(buf[pos++]) << (i * 8u);
    }
    return true;
  }
  bool I64(int64_t& out) noexcept {
    uint64_t u = 0;
    if (!U64(u)) {
      return false;
    }
    out = static_cast<int64_t>(u);
    return true;
  }
  bool Str(std::string& out) {
    uint32_t len = 0;
    if (!U32(len) || !Need(len)) {
      return false;
    }
    out.assign(reinterpret_cast<const char*>(buf.data() + pos), len);
    pos += len;
    return true;
  }
  bool Bytes(std::vector<uint8_t>& out) {
    uint32_t len = 0;
    if (!U32(len) || !Need(len)) {
      return false;
    }
    out.assign(buf.begin() + static_cast<std::ptrdiff_t>(pos),
               buf.begin() + static_cast<std::ptrdiff_t>(pos + len));
    pos += len;
    return true;
  }
  bool Logic(Logic4& out) {
    uint32_t width = 0;
    bool is_signed = false;
    uint32_t nwords = 0;
    if (!U32(width) || !Bool(is_signed) || !U32(nwords)) {
      return false;
    }
    if (width == 0u || width > 1'048'576u || nwords != WordCount(width) ||
        !NeedElements(nwords, 8u)) {
      return false;
    }
    std::vector<uint32_t> vw(nwords);
    std::vector<uint32_t> xw(nwords);
    for (uint32_t& w : vw) {
      if (!U32(w)) {
        return false;
      }
    }
    for (uint32_t& w : xw) {
      if (!U32(w)) {
        return false;
      }
    }
    out = Logic4::FromPlanes(width, is_signed, std::move(vw), std::move(xw));
    return true;
  }
  bool Value(HvlValue& out) {
    bool is_str = false;
    if (!Bool(is_str)) {
      return false;
    }
    if (is_str) {
      std::string s;
      if (!Str(s)) {
        return false;
      }
      out = HvlValue::FromString(std::move(s));
      return true;
    }
    Logic4 lv;
    if (!Logic(lv)) {
      return false;
    }
    out = HvlValue::FromLogic(std::move(lv));
    return true;
  }
};

struct RawCheckpointFile {
  CheckpointMetadata meta;
  std::vector<uint8_t> payload;
};

[[nodiscard]] inline bool IsValidEdgeByte(uint8_t e) noexcept {
  return e <= static_cast<uint8_t>(ir::IrEdge::kEdge);
}

[[nodiscard]] uint64_t ComputeDesignFingerprint(const ir::SimDesign& design) noexcept;
[[nodiscard]] Result<RawCheckpointFile> ReadAndVerifyCheckpointFile(
    const std::filesystem::path& path,
    uint64_t max_payload_bytes = kDefaultMaxCheckpointBytes);

void WriteStateBufferSection(BinWriter& w, const ir::SimDesign& design, const StateBuffer& state);
[[nodiscard]] Status ReadStateBufferSection(BinReader& r, const ir::SimDesign& design,
                                            StateBuffer& state);

void WriteHvlHeapSection(BinWriter& w, const HvlHeap& heap);
[[nodiscard]] Status ReadHvlHeapSection(BinReader& r, HvlHeap& heap, size_t nprocs, size_t nclasses,
                                        uint32_t version = 4u);

}  // namespace svpp::sim::ckpt_detail
