// =============================================================================
// svpp/ir/stmt.hpp — Lvalues, Sensitivities & Procedural Statement IR (`IrStmt`)
// =============================================================================

/// @file stmt.hpp
/// @brief Lvalue targets, event sensitivity descriptors, and procedural statement IR nodes.

#pragma once

#include <concepts>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/ir/expr.hpp"

namespace svpp::ir {

// =============================================================================
// 1. Lvalues
// =============================================================================

/// @brief 8-byte heap-boxed optional value with `std::optional`-compatible accessors.
/// @tparam T Contained payload type.
template <typename T>
class OptionalBox {
 public:
  /// @brief Constructs an empty `OptionalBox`.
  constexpr OptionalBox() noexcept = default;
  /// @brief Constructs an empty `OptionalBox` from `std::nullopt`.
  constexpr OptionalBox(std::nullopt_t) noexcept {}
  /// @brief Constructs an engaged `OptionalBox` by moving @p val.
  /// @param val Payload value to box.
  OptionalBox(T&& val) : ptr_(std::make_unique<T>(std::move(val))) {}
  /// @brief Constructs an engaged `OptionalBox` by copying @p val.
  /// @param val Payload value to box.
  OptionalBox(const T& val)
    requires std::copy_constructible<T>
      : ptr_(std::make_unique<T>(val)) {}
  /// @brief Constructs an `OptionalBox` taking ownership of @p ptr.
  /// @param ptr Owned pointer (may be null).
  OptionalBox(std::unique_ptr<T> ptr) noexcept : ptr_(std::move(ptr)) {}
  /// @brief Move constructor.
  OptionalBox(OptionalBox&&) noexcept = default;
  /// @brief Move assignment operator.
  /// @return Reference to `*this`.
  OptionalBox& operator=(OptionalBox&&) noexcept = default;
  /// @brief Deep-copy constructor when `T` is copy-constructible.
  /// @param o Source `OptionalBox`.
  OptionalBox(const OptionalBox& o)
    requires std::copy_constructible<T>
      : ptr_(o.ptr_ ? std::make_unique<T>(*o.ptr_) : nullptr) {}
  /// @brief Deep-copy assignment operator when `T` is copy-constructible.
  /// @param o Source `OptionalBox`.
  /// @return Reference to `*this`.
  OptionalBox& operator=(const OptionalBox& o)
    requires std::copy_constructible<T>
  {
    if (this != &o) {
      ptr_ = o.ptr_ ? std::make_unique<T>(*o.ptr_) : nullptr;
    }
    return *this;
  }
  /// @brief Resets to empty via `std::nullopt`.
  /// @return Reference to `*this`.
  OptionalBox& operator=(std::nullopt_t) noexcept {
    ptr_.reset();
    return *this;
  }
  /// @brief Replaces the boxed payload by moving @p val.
  /// @param val New payload value.
  /// @return Reference to `*this`.
  OptionalBox& operator=(T&& val) {
    ptr_ = std::make_unique<T>(std::move(val));
    return *this;
  }
  /// @brief Replaces the boxed payload by copying @p val.
  /// @param val New payload value.
  /// @return Reference to `*this`.
  OptionalBox& operator=(const T& val)
    requires std::copy_constructible<T>
  {
    ptr_ = std::make_unique<T>(val);
    return *this;
  }

  /// @brief Returns true when a payload is present.
  /// @return True iff engaged.
  [[nodiscard]] bool has_value() const noexcept { return ptr_ != nullptr; }
  /// @brief Contextual boolean conversion returning `has_value()`.
  /// @return True iff engaged.
  [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }
  /// @brief Dereferences the engaged payload.
  /// @return Mutable reference to payload.
  [[nodiscard]] T& operator*() & noexcept { return *ptr_; }
  /// @brief Dereferences the engaged payload (const).
  /// @return Const reference to payload.
  [[nodiscard]] const T& operator*() const& noexcept { return *ptr_; }
  /// @brief Dereferences the engaged payload (rvalue).
  /// @return Rvalue reference to payload.
  [[nodiscard]] T&& operator*() && noexcept { return std::move(*ptr_); }
  /// @brief Member-access operator to engaged payload.
  /// @return Pointer to payload.
  [[nodiscard]] T* operator->() noexcept { return ptr_.get(); }
  /// @brief Member-access operator to engaged payload (const).
  /// @return Const pointer to payload.
  [[nodiscard]] const T* operator->() const noexcept { return ptr_.get(); }
  /// @brief Returns a mutable reference to the engaged payload.
  /// @return Mutable reference to payload.
  [[nodiscard]] T& value() & noexcept { return *ptr_; }
  /// @brief Returns a const reference to the engaged payload.
  /// @return Const reference to payload.
  [[nodiscard]] const T& value() const& noexcept { return *ptr_; }
  /// @brief Returns raw pointer to payload, or `nullptr` if empty.
  /// @return Pointer or `nullptr`.
  [[nodiscard]] T* get() noexcept { return ptr_.get(); }
  /// @brief Returns raw const pointer to payload, or `nullptr` if empty.
  /// @return Const pointer or `nullptr`.
  [[nodiscard]] const T* get() const noexcept { return ptr_.get(); }
  /// @brief Destroys any engaged payload and transitions to empty.
  void reset() noexcept { ptr_.reset(); }
  /// @brief Constructs a new payload in place from @p args.
  /// @tparam Args Constructor argument types.
  /// @param args Constructor arguments forwarded to `T`.
  /// @return Mutable reference to the newly constructed payload.
  template <typename... Args>
  T& emplace(Args&&... args) {
    ptr_ = std::make_unique<T>(std::forward<Args>(args)...);
    return *ptr_;
  }

 private:
  std::unique_ptr<T> ptr_;
};

/// @brief 4-byte `std::optional<uint32_t>` using `UINT32_MAX` as the empty sentinel.
struct OptionalU32 {
  static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();  ///< Empty sentinel.
  uint32_t raw = kEmpty;  ///< Stored value or `kEmpty`.

  /// @brief Constructs an empty `OptionalU32`.
  constexpr OptionalU32() noexcept = default;
  /// @brief Constructs an empty `OptionalU32` from `std::nullopt`.
  constexpr OptionalU32(std::nullopt_t) noexcept : raw(kEmpty) {}
  /// @brief Constructs an engaged `OptionalU32` holding @p v.
  /// @param v Unsigned 32-bit value.
  constexpr OptionalU32(uint32_t v) noexcept : raw(v) {}
  /// @brief Converts from `std::optional<uint32_t>` @p opt.
  /// @param opt Optional unsigned 32-bit value.
  constexpr OptionalU32(std::optional<uint32_t> opt) noexcept
      : raw(opt.has_value() ? *opt : kEmpty) {}

  /// @brief Returns true when a value is stored.
  /// @return True iff `raw != kEmpty`.
  [[nodiscard]] constexpr bool has_value() const noexcept { return raw != kEmpty; }
  /// @brief Contextual boolean conversion returning `has_value()`.
  /// @return True iff engaged.
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return raw != kEmpty; }
  /// @brief Dereferences the engaged value.
  /// @return Stored `uint32_t`.
  [[nodiscard]] constexpr uint32_t operator*() const noexcept { return raw; }
  /// @brief Returns the engaged value.
  /// @return Stored `uint32_t`.
  [[nodiscard]] constexpr uint32_t value() const noexcept { return raw; }
  /// @brief Returns the engaged value or @p fallback when empty.
  /// @param fallback Default value returned when empty.
  /// @return Stored value or @p fallback.
  [[nodiscard]] constexpr uint32_t value_or(uint32_t fallback) const noexcept {
    return has_value() ? raw : fallback;
  }
  /// @brief Implicit conversion to `std::optional<uint32_t>`.
  /// @return Equivalent `std::optional<uint32_t>`.
  constexpr operator std::optional<uint32_t>() const noexcept {
    return has_value() ? std::optional<uint32_t>(raw) : std::nullopt;
  }
  /// @brief Resets to empty (`kEmpty`).
  constexpr void reset() noexcept { raw = kEmpty; }
  /// @brief Equality comparison between two `OptionalU32` values.
  /// @param a Left operand.
  /// @param b Right operand.
  /// @return True iff equal.
  friend constexpr bool operator==(OptionalU32 a, OptionalU32 b) noexcept = default;
  /// @brief Equality comparison against `std::optional<uint32_t>`.
  /// @param a Left `OptionalU32` operand.
  /// @param b Right `std::optional<uint32_t>` operand.
  /// @return True iff both hold the same state and value.
  friend constexpr bool operator==(OptionalU32 a, std::optional<uint32_t> b) noexcept {
    return static_cast<std::optional<uint32_t>>(a) == b;
  }
};

/// @brief Bit-select, part-select, or packed struct field target slice on an lvalue.
struct BitSliceTarget {
  /// Enclosing outer slice stage whose bounds clip this inner slice, evaluated outer-to-inner.
  std::unique_ptr<BitSliceTarget> parent;
  uint32_t lsb = 0;    ///< Static bit offset relative to `parent` (or base).
  uint32_t width = 0;  ///< Bit width of this slice stage.
  IrExprPtr lsb_expr;  ///< Optional dynamic or signed/OOB bit offset relative to `parent`.
};

/// @brief Rare clocking-block output drive metadata attached to a `SignalLval`.
struct ClockingDriveMeta {
  uint64_t skew = 0;                 ///< Non-zero when driving via clocking `#N` skew.
  std::optional<uint32_t> block_id;  ///< Owning clocking block ID for direct drives.
  NetId net_id = NetId::Invalid();   ///< Backing net ID when target is a net (IEEE §14.16).
  DriverId net_driver = DriverId::Invalid();  ///< Dedicated clocking driver slot on `net_id`.
};

/// @brief Assignment target referencing a statically elaborated `SimSignal`.
struct SignalLval {
  SignalId signal = SignalId::Invalid();        ///< Target packed signal or HVL handle signal.
  OptionalBox<BitSliceTarget> slice;            ///< Optional bit/part/struct-field sub-slice.
  std::unique_ptr<ClockingDriveMeta> clocking;  ///< Non-null when driving via a clocking block.

  /// @brief Returns the clocking output drive skew, or `0` when unclocked.
  /// @return Clocking skew in simulation ticks.
  [[nodiscard]] uint64_t ClockingSkew() const noexcept {
    return clocking != nullptr ? clocking->skew : 0u;
  }
  /// @brief Returns the owning clocking block ID, or `std::nullopt` when unclocked.
  /// @return Optional clocking block ID.
  [[nodiscard]] std::optional<uint32_t> ClockingBlockId() const noexcept {
    return clocking != nullptr ? clocking->block_id : std::nullopt;
  }
  /// @brief Lazily allocates and returns mutable clocking drive metadata.
  /// @return Reference to `ClockingDriveMeta`.
  ClockingDriveMeta& EnsureClocking() {
    if (clocking == nullptr) {
      clocking = std::make_unique<ClockingDriveMeta>();
    }
    return *clocking;
  }
};

/// @brief Assignment target referencing an element (and optional slice) of a fixed `SimArray`.
struct ArrayLval {
  ArrayId array = ArrayId::Invalid();  ///< Target unpacked array.
  std::vector<IrExprPtr> indices;      ///< One index expression per unpacked dimension.
  OptionalBox<BitSliceTarget> slice;   ///< Optional bit/part-select within the element.
};

/// @brief Assignment target referencing a local variable slot in the active execution frame.
struct LocalLval {
  uint32_t slot = 0;                  ///< Local frame slot index.
  uint32_t width = 32;                ///< Full local variable bit width.
  bool is_signed = true;              ///< Signedness flag.
  bool four_state = false;            ///< 4-state storage flag.
  OptionalBox<BitSliceTarget> slice;  ///< Optional bit/part-select within the local variable.
};

/// @brief Concatenated assignment target `{a, b, c} = rhs` (MSB-first).
struct ConcatLval {
  std::vector<IrLvalue> parts;  ///< Target sub-lvalues ordered MSB-first.
};

/// @brief Indexed element target inside a dynamic HVL container (queue, dyn/assoc array, string).
struct HvlIndexLval {
  SignalId handle_sig = SignalId::Invalid();  ///< Static signal holding the container handle.
  std::optional<uint32_t> local_slot;         ///< Local slot holding the container handle.
  IrExprPtr handle_expr;                      ///< Dynamic base handle expression (`obj.arr[i]`).
  HvlKind kind = HvlKind::kQueue;             ///< Container handle category.
  bool elem_is_real = false;                  ///< True when container elements are `real`.
  IrExprPtr key_expr;                         ///< Subscript or associative key expression.
  OptionalBox<BitSliceTarget> slice;          ///< Optional bit/part/struct-field slice on element.
};

/// @brief Field or clocking-signal target on a class object or virtual interface handle.
struct ObjFieldLval {
  IrExprPtr obj_expr;                 ///< Receiver class object or virtual interface expression.
  std::string field_name;             ///< Member property or interface signal name.
  uint64_t clocking_skew = 0;         ///< Non-zero when driving through a `clocking` block.
  std::string clocking_name;          ///< Non-empty when driving through a named clocking block.
  OptionalBox<BitSliceTarget> slice;  ///< Optional bit/part/struct-field slice on target field.
};

/// @brief Whole fixed-size unpacked array passed as a `ref` argument (`ref int arr[4]`).
struct ArrayRefLval {
  ArrayId array = ArrayId::Invalid();  ///< Referenced fixed-size unpacked array.
};

/// @brief Single target item inside a streaming unpack LHS (`{>>{a, q}} = src;`).
struct StreamLvalItem {
  std::unique_ptr<IrLvalue> lval;            ///< Target lvalue receiving unpacked bits/elements.
  ArrayId fixed_array = ArrayId::Invalid();  ///< Non-invalid when unpacking into a fixed array.
  HvlKind hvl_kind = HvlKind::kNone;  ///< Container kind when unpacking into dyn array/queue.
  uint32_t elem_width = 0;            ///< Element width in bits for unpacked collections.
  bool elem_signed = false;           ///< Element signedness.
  bool elem_is_string = false;        ///< True when unpacking `string` elements.
};

/// @brief IEEE 1800-2023 §11.4.14 streaming unpack LHS (`{<<8{a, b, c, d}} = word;`).
struct StreamLval {
  bool is_left = false;               ///< True for `{<< ...}`, false for `{>> ...}`.
  uint32_t slice_size = 1;            ///< Static slice width in bits.
  IrExprPtr slice_size_expr;          ///< Optional dynamic slice-size expression.
  std::vector<StreamLvalItem> items;  ///< Ordered unpack target items.
};

/// @brief Assignable left-hand side target with resolved type metadata.
///
/// The four heavy rare targets (`ArrayLval`, `HvlIndexLval`, `ObjFieldLval`, `StreamLval`) are
/// heap-boxed so `IrLvalue` stays compact (`<= 64 B`) and `AssignIrStmt` stays inline.
struct IrLvalue {
  /// Concrete lvalue target variant.
  std::variant<SignalLval, std::unique_ptr<ArrayLval>, LocalLval, ConcatLval,
               std::unique_ptr<HvlIndexLval>, std::unique_ptr<ObjFieldLval>, ArrayRefLval,
               std::unique_ptr<StreamLval>>
      target;
  uint32_t width = 1;                     ///< Target bit width.
  bool is_signed = false;                 ///< Target signedness.
  bool four_state = true;                 ///< True for 4-state targets.
  bool is_real = false;                   ///< True when target is `real`/`shortreal`.
  HvlKind hvl_kind = HvlKind::kNone;      ///< HVL handle category when assigning a handle.
  ClassId class_id = ClassId::Invalid();  ///< Target class ID for class-handle targets.
  OptionalU32 covergroup_id;              ///< Target covergroup ID.
  OptionalU32 enum_id;                    ///< Target enum type ID.
};

static_assert(sizeof(IrLvalue) <= 64, "IrLvalue size regression");

// =============================================================================
// 2. Event Sensitivities & Procedural Statements
// =============================================================================

/// @brief Static event sensitivity item (`sig`, `posedge sig`, `negedge sig`, `edge sig`).
struct Sensitivity {
  SignalId signal = SignalId::Invalid();  ///< Observed signal identifier.
  IrEdge edge = IrEdge::kLevel;           ///< Edge or level transition trigger.
  std::shared_ptr<IrExpr> iff_expr;       ///< Optional IEEE §9.4.2.3 / §14.3 `iff` guard.
  OptionalU32 clocking_block_id;          ///< Set when this item represents `@(cb)` / `@(bus.cb)`.
};

/// @brief Empty no-op statement (`;`).
struct NopStmt {};

/// @brief Sequential `begin ... end` statement block.
struct BlockIrStmt {
  std::string label;                       ///< Optional block name (for `disable label;`).
  std::vector<IrStmtPtr> stmts;            ///< Ordered child statements.
  std::vector<uint32_t> auto_local_slots;  ///< Automatic slots detached per activation (§9.3.2).
};

/// @brief Rare intra-assignment `#delay` or `##N` cycle-delay timing control on `AssignIrStmt`.
struct AssignIntraDelay {
  IrExprPtr delay;                           ///< Optional intra-assignment `#delay`.
  IrExprPtr cycle_delay;                     ///< Optional `##N` cycle delay (`cb.sig <= ##N`).
  SignalId cycle_clk = SignalId::Invalid();  ///< Clock for intra-assignment `##N`.
  IrEdge cycle_edge = IrEdge::kPosedge;      ///< Clock edge for intra-assignment `##N`.
};

/// @brief Blocking (`=`) or non-blocking (`<=`) procedural assignment statement.
struct AssignIrStmt {
  bool non_blocking = false;                ///< True for NBA (`<=`), false for blocking.
  bool is_deposit = false;                  ///< True for `$deposit(lvalue, value)` one-shot write.
  IrLvalue lhs;                             ///< Assignment target.
  IrExprPtr rhs;                            ///< Assigned value expression.
  std::unique_ptr<AssignIntraDelay> intra;  ///< Non-null when `#delay` or `##N` is present.

  /// @brief Returns the optional intra-assignment `#delay` expression, or `nullptr`.
  /// @return Const pointer to delay expression or `nullptr`.
  [[nodiscard]] const IrExpr* IntraDelay() const noexcept {
    return intra != nullptr ? intra->delay.get() : nullptr;
  }
  /// @brief Returns the mutable optional intra-assignment `#delay` expression, or `nullptr`.
  /// @return Pointer to delay expression or `nullptr`.
  [[nodiscard]] IrExpr* IntraDelay() noexcept {
    return intra != nullptr ? intra->delay.get() : nullptr;
  }
  /// @brief Returns the optional intra-assignment `##N` cycle-delay expression, or `nullptr`.
  /// @return Const pointer to cycle-delay expression or `nullptr`.
  [[nodiscard]] const IrExpr* IntraCycleDelay() const noexcept {
    return intra != nullptr ? intra->cycle_delay.get() : nullptr;
  }
  /// @brief Returns the mutable optional intra-assignment `##N` cycle-delay expression, or
  /// `nullptr`.
  /// @return Pointer to cycle-delay expression or `nullptr`.
  [[nodiscard]] IrExpr* IntraCycleDelay() noexcept {
    return intra != nullptr ? intra->cycle_delay.get() : nullptr;
  }
  /// @brief Returns true when either `#delay` or `##N` intra-assignment timing is present.
  /// @return True iff intra-assignment timing metadata is active.
  [[nodiscard]] bool HasIntraTiming() const noexcept {
    return intra != nullptr && (intra->delay != nullptr || intra->cycle_delay != nullptr);
  }
  /// @brief Lazily allocates and returns mutable intra-assignment timing metadata.
  /// @return Reference to `AssignIntraDelay`.
  AssignIntraDelay& EnsureIntra() {
    if (intra == nullptr) {
      intra = std::make_unique<AssignIntraDelay>();
    }
    return *intra;
  }
};

/// @brief Procedural `force`/`release` (§10.6.2) or procedural `assign`/`deassign` (§10.6.1).
struct ForceReleaseIrStmt {
  /// @brief Procedural override operation kind.
  enum class Kind : uint8_t {
    kForce,     ///< `force lhs = rhs;`
    kRelease,   ///< `release lhs;`
    kAssign,    ///< Procedural continuous `assign lhs = rhs;`
    kDeassign,  ///< `deassign lhs;`
  };
  Kind kind = Kind::kForce;               ///< Override operation kind.
  SignalId signal = SignalId::Invalid();  ///< Target signal identifier.
  OptionalBox<BitSliceTarget> slice;      ///< Optional bit/part-select or struct-field slice.
  IrExprPtr rhs;                          ///< Driven expression for `kForce`/`kAssign`.
  std::vector<SignalId> rhs_reads;        ///< Signals read by `rhs` (for continuous re-eval).
};

/// @brief IEEE 1800-2023 §12.4.2 / §12.5.3 branch violation check qualifier.
enum class IrBranchQualifier : uint8_t {
  kNone = 0,  ///< Unqualified `if` / `case`.
  kUnique,    ///< `unique if` / `unique case` (overlap and no-match check).
  kUnique0,   ///< `unique0 if` / `unique0 case` (overlap check only).
  kPriority,  ///< `priority if` / `priority case` (no-match check only).
};

/// @brief Conditional `if (cond) then_branch [else else_branch]` statement.
struct IfIrStmt {
  IrBranchQualifier qualifier = IrBranchQualifier::kNone;  ///< Optional `unique`/`priority`.
  IrExprPtr cond;                                          ///< Condition expression.
  std::string cond_text;                                   ///< Pretty-printed source condition.
  IrStmtPtr then_branch;                                   ///< Taken branch statement.
  IrStmtPtr else_branch;                                   ///< Optional fallback branch statement.
};

/// @brief SystemVerilog `case` matching semantics (IEEE 1800-2023 §12.5).
enum class IrCaseKind : uint8_t {
  kCase,        ///< Exact 4-state `case` (`===`).
  kCasex,       ///< `casex` (`X` and `Z` bits are don't-cares on both sides).
  kCasez,       ///< `casez` (`Z` and `?` bits are don't-cares).
  kCaseInside,  ///< `case (...) inside` asymmetric wildcard / range matching.
};

/// @brief Single arm inside a `CaseIrStmt`.
struct CaseIrItem {
  bool is_default = false;          ///< True for the `default:` arm.
  std::vector<IrExprPtr> patterns;  ///< Comma-separated match expressions/ranges.
  IrStmtPtr body;                   ///< Arm body statement.
};

/// @brief Multi-way `case`/`casex`/`casez`/`case inside` statement.
struct CaseIrStmt {
  IrCaseKind kind = IrCaseKind::kCase;                     ///< Case matching semantics.
  IrBranchQualifier qualifier = IrBranchQualifier::kNone;  ///< Optional `unique`/`priority`.
  IrExprPtr selector;                                      ///< Selector expression.
  std::string selector_text;                               ///< Source selector text for evidence.
  std::vector<CaseIrItem> items;                           ///< Ordered case arms.
};

/// @brief Procedural `for (init; cond; step) body` loop.
struct ForIrStmt {
  std::vector<IrStmtPtr> init;  ///< Initialization statements.
  IrExprPtr cond;               ///< Loop continuation condition (null = always true).
  std::vector<IrStmtPtr> step;  ///< Per-iteration step statements.
  IrStmtPtr body;               ///< Loop body statement.
};

/// @brief Procedural `while (cond) body` or `do body while (cond);` loop.
struct WhileIrStmt {
  bool is_do_while = false;  ///< True for `do ... while`, false for `while`.
  IrExprPtr cond;            ///< Loop continuation predicate.
  IrStmtPtr body;            ///< Loop body statement.
};

/// @brief Procedural `repeat (count) body` loop.
struct RepeatIrStmt {
  IrExprPtr count;  ///< Iteration count evaluated once on entry.
  IrStmtPtr body;   ///< Loop body statement.
};

/// @brief Unbounded `forever body` loop.
struct ForeverIrStmt {
  IrStmtPtr body;  ///< Loop body statement.
};

/// @brief Time-delay control `#delay body` (or `#1step body`).
struct DelayIrStmt {
  IrExprPtr delay;       ///< Delay expression in scope time units (null when `is_step`).
  IrStmtPtr body;        ///< Statement executed after delay expires.
  bool is_step = false;  ///< True for IEEE 1800 §5.8 `#1step` (exact 1 global precision tick).
};

/// @brief Dynamic event sensitivity resolved at runtime (e.g. `@(vif.clk)`, `@(obj.ev)`).
struct DynamicSensitivity {
  IrExprPtr target_expr;             ///< Expression yielding signal/event/VIF handle.
  IrEdge edge = IrEdge::kLevel;      ///< Edge or level transition kind.
  std::string clocking_name;         ///< Non-empty for `@(vif.cb)` / `@(ifs[i].cb)` events.
  std::shared_ptr<IrExpr> iff_expr;  ///< Optional IEEE §9.4.2.3 `iff` guard expression.
};

/// @brief Out-of-line 8-byte vector wrapper keeping rare `IrStmt` fields zero-overhead when empty.
/// @tparam T Element value type.
template <typename T>
struct SparseVec {
  std::unique_ptr<std::vector<T>> ptr;  ///< Lazily allocated backing storage (`nullptr` = empty).

  /// @brief Assigns from a moved `std::vector<T>`, releasing storage if empty.
  /// @param v Source vector.
  /// @return Reference to `*this`.
  SparseVec& operator=(std::vector<T>&& v) {
    if (v.empty()) {
      ptr.reset();
    } else {
      ptr = std::make_unique<std::vector<T>>(std::move(v));
    }
    return *this;
  }

  /// @brief Assigns from an initializer list, releasing storage if empty.
  /// @param il Initializer list of elements.
  /// @return Reference to `*this`.
  SparseVec& operator=(std::initializer_list<T> il) {
    if (il.size() == 0u) {
      ptr.reset();
    } else {
      ptr = std::make_unique<std::vector<T>>(il);
    }
    return *this;
  }

  /// @brief Returns true when no elements are stored.
  /// @return True if empty.
  [[nodiscard]] bool empty() const noexcept { return ptr == nullptr || ptr->empty(); }
  /// @brief Returns the number of stored elements.
  /// @return Element count.
  [[nodiscard]] size_t size() const noexcept { return ptr != nullptr ? ptr->size() : 0u; }
  /// @brief Returns the allocated element capacity.
  /// @return Allocated capacity.
  [[nodiscard]] size_t capacity() const noexcept { return ptr != nullptr ? ptr->capacity() : 0u; }
  /// @brief Returns heap memory consumed by the backing vector in bytes.
  /// @return Heap byte count.
  [[nodiscard]] uint64_t HeapBytes() const noexcept {
    return ptr == nullptr ? 0u
                          : sizeof(std::vector<T>) + static_cast<uint64_t>(ptr->capacity()) * sizeof(T);
  }
  /// @brief Reserves storage for at least @p n elements when `n > 0`.
  /// @param n Minimum capacity to reserve.
  void reserve(size_t n) {
    if (n == 0u) return;
    if (ptr == nullptr) ptr = std::make_unique<std::vector<T>>();
    ptr->reserve(n);
  }
  /// @brief Appends a copy of @p v.
  /// @param v Element to append.
  void push_back(const T& v) {
    if (ptr == nullptr) ptr = std::make_unique<std::vector<T>>();
    ptr->push_back(v);
  }
  /// @brief Constructs an element in place at the end.
  /// @tparam Args Constructor argument types.
  /// @param args Constructor arguments forwarded to `T`.
  /// @return Reference to the inserted element.
  template <typename... Args>
  T& emplace_back(Args&&... args) {
    if (ptr == nullptr) ptr = std::make_unique<std::vector<T>>();
    return ptr->emplace_back(std::forward<Args>(args)...);
  }
  /// @brief Returns mutable reference to element @p i.
  /// @param i Zero-based element index.
  /// @return Mutable reference to element @p i.
  [[nodiscard]] T& operator[](size_t i) noexcept { return (*ptr)[i]; }
  /// @brief Returns const reference to element @p i.
  /// @param i Zero-based element index.
  /// @return Const reference to element @p i.
  [[nodiscard]] const T& operator[](size_t i) const noexcept { return (*ptr)[i]; }
  /// @brief Mutable begin pointer (`nullptr` when empty).
  /// @return Begin pointer.
  [[nodiscard]] T* begin() noexcept { return ptr != nullptr ? ptr->data() : nullptr; }
  /// @brief Mutable end pointer (`nullptr` when empty).
  /// @return End pointer.
  [[nodiscard]] T* end() noexcept { return ptr != nullptr ? ptr->data() + ptr->size() : nullptr; }
  /// @brief Const begin pointer (`nullptr` when empty).
  /// @return Begin pointer.
  [[nodiscard]] const T* begin() const noexcept { return ptr != nullptr ? ptr->data() : nullptr; }
  /// @brief Const end pointer (`nullptr` when empty).
  /// @return End pointer.
  [[nodiscard]] const T* end() const noexcept {
    return ptr != nullptr ? ptr->data() + ptr->size() : nullptr;
  }
};

/// @brief Procedural event control `@(...) body`.
struct EventWaitIrStmt {
  std::vector<Sensitivity> events;                 ///< Static signal event list.
  SparseVec<ArrayId> array_events;                 ///< Static unpacked-array level sensitivity list.
  std::vector<DynamicSensitivity> dynamic_events;  ///< Dynamic handle/VIF event list.
  std::optional<uint32_t> sequence_monitor;        ///< IEEE §9.4.2.4 named sequence endpoint ID.
  IrStmtPtr body;                                  ///< Statement executed once an event fires.
};

/// @brief Level-sensitive `wait (cond) body` statement.
struct WaitCondIrStmt {
  IrExprPtr cond;  ///< Condition awaited until non-zero.
  IrStmtPtr body;  ///< Statement executed once `cond` holds.
};

/// @brief Procedural `task` or void `function` call statement.
struct TaskCallIrStmt {
  uint32_t subprogram_id = 0;                      ///< Target index into `SimDesign::subprograms`.
  bool preserve_this = false;                      ///< True for `super.new(...)`/`super.task(...)`.
  std::vector<IrExprPtr> args;                     ///< Positional arguments.
  std::vector<std::optional<IrLvalue>> arg_lvals;  ///< Output/inout/ref writeback targets.
};

/// @brief Procedural `return [value];` statement.
struct ReturnIrStmt {
  IrExprPtr value;  ///< Optional return value expression (null for void/task return).
};

/// @brief Loop exit `break;` statement.
struct BreakIrStmt {};

/// @brief Loop next-iteration `continue;` statement.
struct ContinueIrStmt {};

/// @brief Built-in display, monitor, and severity system task kinds (IEEE 1800-2023 §20.10 / §21).
enum class DisplayKind : uint8_t {
  kDisplay,     ///< `$display`
  kWrite,       ///< `$write`
  kStrobe,      ///< `$strobe`
  kMonitor,     ///< `$monitor`
  kMonitorOn,   ///< `$monitoron`
  kMonitorOff,  ///< `$monitoroff`
  kInfo,        ///< `$info`
  kWarning,     ///< `$warning`
  kError,       ///< `$error`
  kFatal,       ///< `$fatal`
};

/// @brief Console output or severity messaging system task statement.
struct DisplayIrStmt {
  DisplayKind kind = DisplayKind::kDisplay;  ///< Task kind.
  std::vector<IrExprPtr> args;               ///< Format string and argument expressions.
};

/// @brief Memory file I/O task (`$readmemh`/`$readmemb`/`$writememh`/`$writememb`, §21.4).
struct ReadMemIrStmt {
  bool is_hex = true;                  ///< True for hex (`*memh`), false for binary (`*memb`).
  bool is_write = false;               ///< True for `$writemem*`, false for `$readmem*`.
  IrExprPtr filename_expr;             ///< File path string expression.
  ArrayId array = ArrayId::Invalid();  ///< Target/source unpacked memory array.
  IrExprPtr start_expr;                ///< Optional start address expression.
  IrExprPtr finish_expr;               ///< Optional end address expression.
};

/// @brief Simulation termination task (`$finish`, `$stop`, or `program` `$exit`).
struct FinishIrStmt {
  bool is_stop = false;  ///< True for `$stop`.
  bool is_exit = false;  ///< True for IEEE 1800 §24.7 `$exit` inside `program` blocks.
  IrExprPtr diag_level;  ///< Optional IEEE 1800 §20.2 diagnostic level expression (`0`/`1`/`2`).
};

/// @brief Assertion directive kind (IEEE 1800-2023 §16).
enum class AssertKind : uint8_t {
  kAssert,  ///< `assert`
  kAssume,  ///< `assume`
  kCover,   ///< `cover`
  kExpect,  ///< `expect`
};

/// @brief Immediate vs deferred assertion evaluation timing (IEEE 1800-2023 §16.4).
enum class AssertDeferKind : uint8_t {
  kImmediate = 0,  ///< Simple immediate assertion evaluated inline.
  kObserved,       ///< Observed deferred `assert #0` / `assume #0` / `cover #0`.
  kFinal,          ///< Final deferred `assert final` / `assume final` / `cover final`.
};

/// @brief Immediate or deferred procedural assertion statement.
struct AssertIrStmt {
  AssertKind kind = AssertKind::kAssert;                     ///< Directive kind.
  AssertDeferKind defer_kind = AssertDeferKind::kImmediate;  ///< Immediate vs deferred kind.
  ScopeId scope = ScopeId::Invalid();                        ///< Enclosing scope for reporting.
  std::string label;                                         ///< Optional assertion label.
  std::string cond_text;                                     ///< Source condition text.
  IrExprPtr cond;                                            ///< Boolean check expression.
  IrStmtPtr pass_stmt;                                       ///< Optional pass action block.
  IrStmtPtr fail_stmt;                                       ///< Optional `else` fail action block.
};

/// @brief IEEE 1800-2023 §20.11 Runtime Assertion Control Tasks (`$asserton`/`$assertoff`/etc.).
struct AssertControlIrStmt {
  IrExprPtr control_type;                 ///< IEEE Table 20-5 (1=Lock..11=VacuousOff).
  IrExprPtr assertion_type;               ///< IEEE Table 20-6 bitmask (Conc/Imm/ObsDef/FinDef/Exp).
  IrExprPtr directive_type;               ///< IEEE Table 20-7 bitmask (Assert/Cover/Assume/Expect).
  IrExprPtr levels;                       ///< Hierarchy depth (0=all, 1=target only, N=N levels).
  std::vector<std::string> target_paths;  ///< Resolved scope or assertion full paths (empty=all).
};

/// @brief IEEE 1800-2023 §16.17 procedural blocking `expect (property_spec) [pass] [else fail]`.
struct ExpectIrStmt {
  uint32_t assertion_id = 0;           ///< Index into `SimDesign::assertions` (`is_expect==true`).
  ScopeId scope = ScopeId::Invalid();  ///< Enclosing scope.
  std::string label;                   ///< Optional expect label.
  IrStmtPtr pass_stmt;                 ///< Optional pass action block.
  IrStmtPtr fail_stmt;                 ///< Optional fail action block.
};

/// @brief Concurrency join discipline for `fork ... join*` blocks (IEEE 1800-2023 §9.3.2).
enum class IrForkJoinKind : uint8_t {
  kJoin,      ///< `fork ... join` (wait for all branches).
  kJoinAny,   ///< `fork ... join_any` (wait for first completing branch).
  kJoinNone,  ///< `fork ... join_none` (spawn detached branches immediately).
};

/// @brief Parallel `fork ... join` / `join_any` / `join_none` block statement.
struct ForkIrStmt {
  IrForkJoinKind join_kind = IrForkJoinKind::kJoin;  ///< Join synchronization mode.
  std::vector<IrStmtPtr> branches;                   ///< Child branch statements.
};

/// @brief Procedural `wait fork;` synchronization statement.
struct WaitForkIrStmt {};

/// @brief Procedural `disable fork;` child-process termination statement.
struct DisableForkIrStmt {};

/// @brief Procedural `disable <block_name>;` named block termination statement.
struct DisableBlockIrStmt {
  std::string target_block;  ///< Name of the enclosing labeled block to exit.
};

/// @brief Task form of `$cast(dest, src)` dynamic type cast (IEEE 1800-2023 §6.24.2).
struct CastIrStmt {
  IrLvalue dest;                ///< Target lvalue receiving the cast value.
  IrExprPtr src;                ///< Source expression to check and convert.
  bool silent_on_fail = false;  ///< True for `void'($cast(dst, src))` (suppresses runtime error).
};

/// @brief File descriptor I/O system tasks (`$fclose`, `$fwrite`, `$fdisplay`, etc.).
struct FileIoIrStmt {
  /// @brief File I/O system task opcode.
  enum class Kind : uint8_t {
    kFclose,    ///< `$fclose(fd)`
    kFwrite,    ///< `$fwrite(fd, ...)`
    kFdisplay,  ///< `$fdisplay(fd, ...)`
    kFstrobe,   ///< `$fstrobe(fd, ...)`
    kFflush,    ///< `$fflush([fd])`
    kFscanf,    ///< `$fscanf(fd, ...)`
    kFgets,     ///< `$fgets(str, fd)`
    kFread,     ///< `$fread(mem, fd, ...)`
    kFerror,    ///< `$ferror(fd, str)`
  };
  Kind kind = Kind::kFdisplay;                     ///< File I/O operation kind.
  IrExprPtr fd_expr;                               ///< File descriptor / MCD expression.
  ArrayId array_target = ArrayId::Invalid();       ///< Target unpacked array for `$fread`.
  std::vector<IrExprPtr> args;                     ///< Positional arguments.
  std::vector<std::optional<IrLvalue>> arg_lvals;  ///< Output targets for `$fscanf`/`$fgets`/etc.
};

/// @brief IEEE 1800-2023 §20.4.1 `$printtimescale`, §20.4.2 `$timeformat`, and `$sdf_annotate`.
struct TimeSysTaskIrStmt {
  /// @brief Timing / timescale utility system task opcode.
  enum class Kind : uint8_t {
    kPrintTimescale,  ///< `$printtimescale([scope])`
    kTimeFormat,      ///< `$timeformat(units, prec, suffix, min_width)`
    kSdfAnnotate,     ///< `$sdf_annotate(sdf_file, ...)`
  };
  Kind kind = Kind::kPrintTimescale;          ///< Utility task kind.
  ScopeId target_scope = ScopeId::Invalid();  ///< Resolved target scope (when applicable).
  std::vector<IrExprPtr> args;                ///< Positional arguments.
};

/// @brief Named event trigger statement (`-> ev;` or `->> [#delay] ev;`, §15.5.1).
struct TriggerEventIrStmt {
  bool non_blocking = false;                 ///< True for `->>`, false for immediate `->`.
  SignalId event_sig = SignalId::Invalid();  ///< Static event signal (`Invalid` if local/dynamic).
  std::optional<uint32_t> local_slot;        ///< Local variable slot holding event handle.
  IrExprPtr event_expr;                      ///< Dynamic event handle expression (`obj.ev`).
  IrExprPtr delay;                           ///< Optional delay for `->> #delay ev;`.
};

/// @brief Named event wait `@(ev) body` targeting a static or local event handle.
struct WaitEventHandleIrStmt {
  SignalId event_sig = SignalId::Invalid();  ///< Static event signal (`Invalid` if local).
  std::optional<uint32_t> local_slot;        ///< Local variable slot holding event handle.
  IrStmtPtr body;                            ///< Statement executed when the event triggers.
};

/// @brief IEEE 1800-2023 §15.5.4 `wait_order(e1, e2, ...) pass_stmt [else fail_stmt]`.
struct WaitOrderIrStmt {
  std::vector<IrExprPtr> events;  ///< Ordered list of event handle expressions.
  IrStmtPtr pass_stmt;            ///< Statement executed if events trigger strictly in order.
  IrStmtPtr fail_stmt;            ///< Statement executed if events trigger out of order.
};

/// @brief Statement form of an HVL handle method invocation (e.g. `q.push_back(v);`).
struct HvlMethodCallIrStmt {
  IrExprPtr receiver;                     ///< Receiver handle expression.
  std::optional<IrLvalue> receiver_lval;  ///< Receiver lvalue for mutating string/container.
  std::string method;                     ///< Method name to dispatch.
  std::vector<IrExprPtr> args;            ///< Positional arguments.
  std::vector<std::optional<IrLvalue>> arg_lvals;  ///< Optional out/inout/ref lvalues.
  uint64_t default_arg_mask = 0;  ///< Bit i set iff `args[i]` came from callee default.
  std::optional<uint32_t> static_subprogram_id;  ///< Non-virtual static dispatch target (§8.20).
};

/// @brief Clocking cycle delay statement `##cycles body` (IEEE 1800-2023 §14.11).
struct CycleDelayIrStmt {
  IrExprPtr cycles;                          ///< Number of clocking events to wait.
  SignalId clock_sig = SignalId::Invalid();  ///< Associated clocking signal.
  IrEdge clock_edge = IrEdge::kPosedge;      ///< Clocking event edge.
  OptionalU32 clocking_block_id;             ///< Associated clocking block ID (for `iff` / region).
  IrStmtPtr body;                            ///< Statement executed after `cycles` edges.
};

/// @brief Statement form of `obj.randomize() [with { ... }]` / `std::randomize(...)`.
struct RandomizeIrStmt {
  std::unique_ptr<RandomizeIrExpr> expr;  ///< Boxed randomization expression payload.
};

/// @brief Setter form of `obj[.field].rand_mode(v)` / `obj[.cname].constraint_mode(v)`.
struct CrvModeIrStmt {
  bool is_constraint_mode = false;  ///< False for `rand_mode`, true for `constraint_mode`.
  IrExprPtr obj_expr;               ///< Target class object expression.
  std::string target_name;          ///< Empty = whole object; non-empty = field/constraint name.
  IrExprPtr value_expr;             ///< Boolean enable/disable expression.
};

/// @brief Coverage database system task (`$set_coverage_db_name` / `$load_coverage_db`).
struct CovDbIrStmt {
  bool is_load = false;  ///< `false` = `$set_coverage_db_name`, `true` = `$load_coverage_db`.
  IrExprPtr path_expr;   ///< Database file path string expression.
};

/// @brief IEEE 1800-2023 §7.12 in-place array ordering statement
/// (`sort`/`rsort`/`reverse`/`shuffle`).
struct ArrayMethodIrStmt {
  ArrayMethodKind kind = ArrayMethodKind::kSort;  ///< Ordering operation kind.
  ArrayId fixed_array = ArrayId::Invalid();       ///< Target fixed array (`Invalid` for HVL).
  IrExprPtr collection_expr;                      ///< Target HVL collection expression.
  HvlKind collection_kind = HvlKind::kNone;       ///< Kind of `collection_expr`.
  uint32_t elem_width = 32;                       ///< Element bit width.
  bool elem_signed = true;                        ///< Element signedness.
  bool elem_is_string = false;                    ///< True for `string` elements.
  uint32_t item_slot = 0;                         ///< Local slot bound to iterator `item`.
  uint32_t index_slot = 0;                        ///< Local slot bound to `item.index`.
  IrExprPtr with_expr;                            ///< Optional `with (key_expr)` projection.
};

/// @brief IEEE 1800-2023 §21.7 waveform dump control & transaction recording system tasks.
struct DumpControlIrStmt {
  /// @brief Dump control or transaction recording opcode.
  enum class Kind : uint8_t {
    kDumpFile,   ///< `$dumpfile(path)`
    kDumpVars,   ///< `$dumpvars([level[, scopes...]])`
    kDumpOff,    ///< `$dumpoff`
    kDumpOn,     ///< `$dumpon`
    kDumpLimit,  ///< `$dumplimit(bytes)`
    kDumpFlush,  ///< `$dumpflush`
    kTrBegin,    ///< `$svpp_tr_begin(stream, label)`
    kTrEnd,      ///< `$svpp_tr_end(id, status)`
    kDumpAll,    ///< `$dumpall`
  };
  Kind kind = Kind::kDumpVars;            ///< Dump control operation kind.
  IrExprPtr path_or_stream_expr;          ///< Filename (`$dumpfile`) or stream name (`$svpp_tr_*`).
  IrExprPtr level_or_limit_or_id_expr;    ///< Depth (`$dumpvars`), limit, or transaction ID.
  IrExprPtr label_or_status_expr;         ///< Label (`$svpp_tr_begin`) or status (`$svpp_tr_end`).
  std::vector<std::string> target_paths;  ///< Resolved scope or signal paths for `$dumpvars`.
};

/// @brief Native event-driven hierarchical HDL control system tasks
///        (`$hdl_xmr_force`, `$hdl_xmr_release`, `$hdl_xmr_deposit`,
///        `$hdl_xmr_mirror`, `$hdl_xmr_mirror_force`, `$hdl_xmr`).
struct HdlXmrOpIrStmt {
  /// @brief Hierarchical HDL control operation kind.
  enum class Kind : uint8_t {
    kForce = 0,    ///< `$hdl_xmr_force(target, value)`
    kRelease,      ///< `$hdl_xmr_release(target)`
    kDeposit,      ///< `$hdl_xmr_deposit(target, value)`
    kMirror,       ///< `$hdl_xmr_mirror(src, dst)` / `$hdl_xmr(src, dst)`
    kMirrorForce,  ///< `$hdl_xmr_mirror_force(src, dst)`
  };
  Kind kind = Kind::kForce;                   ///< Operation kind.
  IrExprPtr arg0;                             ///< Target path (force/release/deposit) or src path.
  IrExprPtr arg1;                             ///< Value expr (force/deposit) or dst path (mirror).
  ScopeId caller_scope = ScopeId::Invalid();  ///< Caller scope for relative path fallback.
};

/// @brief Discriminated union of all procedural statement IR node payloads.
///
/// The four rare heavy payloads (`AssertIrStmt`, `CastIrStmt`, `HvlMethodCallIrStmt`, and
/// `RandomizeIrStmt::expr`) are heap-boxed so `sizeof(IrStmt) <= 112`.
using IrStmtVariant =
    std::variant<NopStmt, BlockIrStmt, AssignIrStmt, ForceReleaseIrStmt, IfIrStmt, CaseIrStmt,
                 ForIrStmt, WhileIrStmt, RepeatIrStmt, ForeverIrStmt, DelayIrStmt, EventWaitIrStmt,
                 WaitCondIrStmt, TaskCallIrStmt, ReturnIrStmt, BreakIrStmt, ContinueIrStmt,
                 DisplayIrStmt, ReadMemIrStmt, FinishIrStmt, std::unique_ptr<AssertIrStmt>,
                 AssertControlIrStmt, ExpectIrStmt, ForkIrStmt, WaitForkIrStmt, DisableForkIrStmt,
                 DisableBlockIrStmt, std::unique_ptr<CastIrStmt>, FileIoIrStmt, TriggerEventIrStmt,
                 WaitEventHandleIrStmt, WaitOrderIrStmt, std::unique_ptr<HvlMethodCallIrStmt>,
                 CycleDelayIrStmt, RandomizeIrStmt, CrvModeIrStmt, CovDbIrStmt, ArrayMethodIrStmt,
                 TimeSysTaskIrStmt, DumpControlIrStmt, HdlXmrOpIrStmt>;

/// @brief Immutable procedural statement IR node with source location.
struct IrStmt {
  IrStmtVariant node;                    ///< Concrete statement payload.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location for diagnostics/evidence/breakpoints.
};

static_assert(sizeof(IrStmt) <= 112, "IrStmt size regression");

}  // namespace svpp::ir
