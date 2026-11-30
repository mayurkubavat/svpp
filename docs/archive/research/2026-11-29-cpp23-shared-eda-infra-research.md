# Pure C++23 Shared Compiler and EDA Semantic Infrastructure Architecture

Consolidating `svlang/c++`, `sv++`, `svcc/c++`, `InFormal`, and future verification or physical-design applications onto a single `-fno-exceptions -fno-rtti` C++23 infrastructure requires separating lossless syntax, immutable elaborated semantics, multi-dialect lowered IRs, and versioned zero-copy persistence into strictly layered libraries hosted in `svlang/c++`. Rather than exposing a monolithic mutable AST (as in Verilator) or an all-in-one VPI object graph (as in Surelog/UHDM), the optimal spine combines Roslyn-style immutable Green/Red syntax trees, Salsa-inspired demand-driven incremental queries with durability tiers, data-oriented 32-bit typed handles with external side-tables, CIRCT-style multi-dialect lowering (`sv::ir_rtl`, `sv::ir_behav`, `sv::ir_power`), and FlatBuffers-backed Knowledge Database (KDB) persistence. Exception- and RTTI-bearing leaf libraries—specifically SystemC 3.0 (IEEE 1666-2023), UVM-SystemC, `systemc-lp`, CRAVE, FC4SC, and the Z3 C++ wrapper—must be quarantined behind `noexcept` hexagonal adapters returning C++23 `std::expected` (or bypassed in favor of Z3's pure C API) so stack unwinding never crosses `-fno-exceptions` frames.

Three evidence boundaries frame this architectural blueprint. First, while commercial EDA unified platforms (Synopsys Unified Compile/KDB/FSDB, Cadence Xcelium/Jasper/Verisium, and Siemens Questa QDB/UCDB/Visualizer) publicly document their separation of static design databases, dynamic trace stores, and coverage or fault databases, vendors do not publish internal C++ memory layouts or ABI mechanisms; lessons from commercial platforms below rely strictly on published user manuals, datasheets, and technical collateral. Second, no independent microbenchmark comparing pure Rust versus `-fno-exceptions` C++23 SystemVerilog compiler frontends on identical workloads was found; performance and safety trade-offs are grounded in published compiler profiling—including LLVM dynamic-cast studies, an ANTLR4 user grammar profile, `clangd` preamble-reuse notes, and the `slang-uhdm` equivalence verification suite. Third, because primary internal API documentation for CRAVE and FC4SC is not present in the surveyed material, their isolation design follows the same `-fexceptions -frtti` SystemC/UVM-SystemC leaf-adapter contract validated below.

## 1. Compiler and EDA Platform Precedents: What Worked vs. What Failed

Every shared compiler and EDA platform must reconcile four conflicting workloads: interactive IDEs require sub-10 ms partial reparsing of syntactically broken code, simulators require flattened cycle- or event-scheduled execution, formal engines require hierarchy-preserving word-level transition systems, and synthesis or static-analysis tools require lossless source traceability. Infrastructures that force all four workloads onto a single mutable representation consistently accumulate structural bottlenecks.

### Lessons from Open-Source Compiler and HDL Infrastructures

LLVM, MLIR, and CIRCT: Progressive Dialect Lowering and Concept-Based Passes. CIRCT illustrates why a single hardware IR breaks down across divergent EDA backends. Instead of collapsing SystemVerilog directly into a flat gate netlist, CIRCT stages lowering across specialized dialects: `moore` ingests post-elaboration SystemVerilog types and operations independently of the production `sv` emission dialect so frontend evolution does not disrupt downstream Verilog generation; `hw`, `comb`, and `seq` preserve explicit `hw.module` and `hw.instance` hierarchy alongside word-level combinational and sequential logic; `verif`, `ltl`, and `smt` model formal assertions, BMC, and logical equivalence (`circt-lec`) while retaining module boundaries needed for modular proof memoization (as used by BTOR2++/H-Houdini++); and simulation bifurcates into `arc` (flattened state-transfer functions for cycle-based `arcilator`) versus `llhd` (event-driven `llhd-sim`). At the pass-pipeline layer, LLVM's New PassManager replaced virtual-inheritance passes with concept-based polymorphism, lazy cached `AnalysisManager` queries, explicit `PreservedAnalyses` invalidation contracts, and strict IR-unit boundaries (`Module` vs. `Function`) that enable parallel execution.

Slang (libslang): Library-First CST/AST Separation and Arena Discipline. Slang became a widely adopted open-source SystemVerilog frontend largely because it was built as a reusable library from inception rather than a monolithic CLI. Its parsing layer uses a hand-written, error-recovering recursive-descent parser constructing a lossless Concrete Syntax Tree (`SyntaxNode` classes generated from `scripts/syntax.txt`) where every `Token` stores preceding `Trivia`—including skipped tokens from parse errors—enabling exact source round-tripping even on malformed files. Semantic elaboration (`Compilation` yielding a `RootSymbol`) is an entirely separate pass backed by an O(1) `BumpAllocator` for trivially destructible objects, supporting `freeze()`, `unfreeze()`, and `steal()` operations (plus `TypedBumpAllocator` when destructors are needed). Once finalized, the AST is read-only and stress-tested for concurrent multi-threaded traversal via `slang-threadtest`. This separation allowed independent projects to build `slang-server` (LSP), `yosys-slang` (synthesis with `--keep-hierarchy`), `slang-uhdm` (UHDM export), and the SVAN static analyzer—which an empirical study by Panova et al. reported detected 433 errors on an open-source RTL benchmark suite compared with 332 for Verilator and 323 for Synopsys VCS.

Roslyn and Clang/LibTooling: Why Mutable ASTs Undermine IDE Concurrency. Clang highlights a critical pitfall for dual batch/IDE compilers. Although Clang cleanly separates its stable C interface (`LibClang`) from its unstable full-control C++ interface (`LibTooling`), its internal `ASTContext` is mutable and non-threadsafe. As a `clangd` maintainer documented, parsing a main file mutates referenced preamble AST nodes (marking declarations "used," appending redeclaration chains, adding template instantiations), preventing safe in-memory preamble reuse across edits or concurrent code completion; `clangd` therefore serializes preambles to PCH—a representation estimated by that maintainer to be roughly 3x smaller than in-memory ASTs, but imposing serialization overhead on the interactive critical path. Microsoft's Roslyn avoided this trap via Red-Green Trees: an immutable, bottom-up, content-addressable Green Tree without parent pointers that stores only relative widths (enabling structural sharing and deduplication across edits), wrapped by an on-demand, top-down Red Tree facade synthesizing parent links and absolute text offsets that is discarded on every edit.

Concrete Failure Modes Across Open-Source EDA Toolchains. Four recurring architectural failure modes in deployed EDA and compiler systems directly dictate what your C++23 core must avoid:

1. Fat VPI-Coupled Read/Write Object Graphs (Surelog/UHDM). Surelog offers multithreaded parsing (and `-lowmem` multi-process execution) with Cap'n Proto disk persistence, exposing the IEEE VPI object model via UHDM. However, adopting a mutable VPI object graph as the core representation splits the design into non-elaborated flat modules and elaborated instance trees—forcing downstream plugins like UHDM-Yosys and UHDM-Verilator to merge both views because `topModules` omit process bodies unless specific elaboration flags (`-elabuhdm`) are used. Moreover, until `slang-uhdm` emerged, Surelog was the sole parser populating UHDM, creating API-overfitting risk. VPI and DPI belong in thin leaf adapters, never in the core IR.

2. Intrusive Mutable AST Scratchpads (Verilator). Verilator achieves high simulation throughput with a deeply mutable `AstNode` hierarchy (`op1p`–`op4p` children, intrusive `next`/`back` links, `astgen`-generated accessors). To avoid `std::map` overhead, every `AstNode` embeds five intrusive scratchpad fields (`user1`–`user5`) guarded by `AstUser1InUse` and cleared in O(1) via `user1ClearTree()`. While effective for a batch C++ emitter, intrusive node scratchpads prevent concurrent pass execution, immutable LSP snapshots, and zero-coupling third-party extensions. Verilator also restricts VPI access to `/* verilator public */` signals because global VPI observability inhibits optimization.

3. Single Global Mutable Design and Premature Flattening (Yosys/RTLIL). Yosys's `RTLIL` is an effective word-level synthesis IR (`Design` -> `Module` -> `Wire`, `Cell`, `SigSpec`, `Process` -> `SwitchRule`/`CaseRule`/`SyncRule`, `Memory`) whose `proc_*` pipeline (`proc_clean`, `proc_rmdead`, `proc_arst`, `proc_mux`, `proc_dff`, `proc_memwr`) lowers `always` blocks into flip-flops and multiplexers while preserving user identifiers via `\` vs. `$` prefixes and `hdlname` attributes. As a multi-tool platform, however, it is constrained by a single global mutable `RTLIL::Design` instance, lack of SystemVerilog class/SVA/UVM semantics, and flattening-oriented miter construction that erases module hierarchy needed for modular formal verification.

4. Cross-Repository ODR, TypeID, and Binary Version Breakage. Even well-layered C++ compiler infrastructures suffer subtle cross-repo ABI failures: UHDM `.uhdm` databases only interoperate with the exact UHDM version that wrote them; MLIR experienced cross-DSO `TypeID` duplication when shared libraries built with `-fvisibility=hidden` emitted separate local copies of static template IDs; and mixing `-fno-rtti`/`-fno-exceptions` core libraries with exception-bearing bindings (such as `pybind11`) triggers linker and runtime interoperability hazards unless quarantined at explicit boundaries.

### Commercial Unified EDA Platforms: The Database-Separation Pattern

Across publicly documented commercial EDA verification suites, architectural convergence is consistent: compile once through a unified front-end into decoupled, purpose-built databases rather than one monolithic in-memory graph. Synopsys uses its Unified Front-End (UFE) / Unified Compile flow to emit simulation binaries (`simv.daidir`), the static Knowledge Database (KDB), and the coverage database (VDB) in one pass—feeding VCS, VC Formal, and Verdi while keeping dynamic waveform traces isolated in FSDB and tracking RTL revisions via adaptive exclusions. Cadence links Xcelium (parallel/incremental build, low-power, concurrent fault simulation), Jasper (Core RTL Formal, C/C++ Apps, Static Lint/CDC/RDC/DFT), Palladium emulation, and Verisium Manager over shared coverage (`Unicov`) and fault databases, allowing Jasper FSV to formally annotate structurally safe faults so Xcelium simulates only the remaining fault set. Siemens Questa / Visualizer pairs a static design database (QDB) and Unified Coverage Database (UCDB) across Questa Sim, Questa Formal, and Veloce emulation, enabling Visualizer to load modules, hierarchies, and time windows on demand alongside synchronized time-cone X-tracing, logic-cone connectivity, UPF low-power overlays, and UVM class inspection.

The architectural lesson for your C++23 infrastructure is clear: unify the frontend and semantic spine, split lowered IRs into execution-specific dialects, and persist a versioned, zero-copy static KDB strictly separated from dynamic waveform traces and solver states.

## 2. Deep Design Pattern Synthesis for Pure C++23 (`-fno-exceptions -fno-rtti`)

Serving `svlang-lint`, sub-10 ms LSP editing, `sv++` full-SystemVerilog/UVM/UPF simulation, `svcc/c++` RTL-to-SystemC transpilation, and `InFormal` model checking from one codebase without virtual-dispatch bloat or exception-table overhead requires six interlocking C++23 design patterns.

### 2.1 Tiered Vertical Abstraction Spine and FlatBuffers KDB Persistence

Each vertical tier in `svlang/c++` enforces a strict one-way dependency DAG and an explicit immutability boundary so higher-level syntax or semantic churn cannot destabilize lowered IR or persistent disk schemas:

| Tier / Library | Allowed Core Dependencies | Primary Responsibilities & Representations | Mutability & Primary Consumers |
| --- | --- | --- | --- |
| sv::base | C++23 STL only | O(1) BumpAllocator (freeze/steal), TypedBumpAllocator, slab/pool allocators, StringInterner, SourceManager, DiagnosticEngine, TypedId<Tag>, LLVM-style isa/cast/dyn_cast, cross-DSO TypeID, Result<T> (std::expected). | Utility layer; consumed by all tiers and tools. |
| sv::syntax | sv::base | Lexer, IEEE 1800-2023 preprocessor, error-recovering recursive-descent parser emitting lossless Green/Red CST with attached Trivia (whitespace, comments, skipped error tokens). | Strictly immutable Green arenas + stack-allocated Red cursors; LSP, formatters, structural linters. |
| sv::sema | sv::base, sv::syntax | Demand-driven elaboration, name resolution, IEEE 1800 §11 expression sizing/width/signedness propagation, constant folding, SVA sequence/property binder, UPF target binder. | Immutable revision-tagged snapshots (never mutates sv::syntax); svlang-lint, LSP, IR lowerers. |
| sv::ir_rtl | sv::base, sv::sema | Hierarchy-preserving word-level hardware IR (ModuleOp, InstanceOp, CombOp, RegOp, MemOp, AssertOp/AssumeOp/CoverOp), preserving hdlname and source spans. | Pass-transformed via PassManager, then frozen; InFormal, svcc/c++, future CDC/RDC/synthesis. |
| sv::ir_behav | sv::base, sv::sema | Behavioral IR modeling IEEE 1800 event regions (Active/Inactive/NBA/Observed/Reactive), 4-state logic, SV classes, constraints, DPI, splitting cycle-based "arc" fast paths from event-driven execution. | Pass-transformed, then frozen; sv++ simulator kernel and UVM runtime. |
| sv::ir_power | sv::base, sv::sema | Declarative UPF 3.1 power-intent overlay (power domains, supply nets, isolation/retention/level-shifter strategies) referencing ir_rtl/ir_behav via SignalId/InstanceId handles. | Immutable overlay; sv++ (systemc-lp), low-power formal checks, Studio debugger. |
| sv::kdb | sv::base, sv::ir_*, FlatBuffers | Versioned, zero-copy memory-mapped (.svkdb) persistence for static design hierarchy, source maps, symbols, lowered IRs, and UPF metadata. | Read-only mmap archive; sv++ Studio, InFormal, waveform/coverage debuggers, AI/MCP backends. |

Two implementation refinements make this spine far more efficient in C++23 than its garbage-collected or exception-driven ancestors. First, whereas Roslyn's GC-managed Red facade nodes can create substantial heap memory pressure if large subtrees are traversed (requiring `WeakReference` eviction), C++23 eliminates Red heap allocations completely: Green nodes live in an immutable `BumpAllocator` storing `SyntaxKind`, byte `text_width`, child `GreenId` slices, and `Trivia`, while Red nodes are 24-byte stack-allocated value cursors `{const GreenTree* tree, GreenId id, RedParentIdx parent, uint32_t abs_offset}` materialized lazily on traversal.

Second, the architectural trade-off between FlatBuffers and Cap'n Proto strongly favors FlatBuffers under `-fno-exceptions -fno-rtti`. Cap'n Proto's C++ runtime (`kj`) relies fundamentally on C++ exceptions (`kj::ExceptionImpl`) for assertion failures and malformed-message detection; building with `KJ_NO_EXCEPTIONS` creates build friction and shifts error handling toward aborting rather than recoverable validation, while Cap'n Proto's strict 64-bit word-alignment requirement forces copies whenever IPC or file buffers are unaligned. FlatBuffers, by contrast, is deployed in constrained no-exceptions embedded runtimes (such as Android CHRE), reads memory-mapped `.svkdb` payloads with zero heap unpacking, supports forward and backward schema evolution via table vtables, and provides a non-throwing `flatbuffers::Verifier` returning `bool` to reject corrupted buffers safely. Prepending a 16-byte fixed header (`SVKDB\0`, `schema_major`, `schema_minor`, `flags`, `xxh64_checksum`) lets every downstream application instantaneously `mmap` a multi-gigabyte compiled SoC KDB and lazily page-fault only queried modules—matching Questa Visualizer's on-demand incremental loading model.

### 2.2 Data-Oriented Typed Handles and External Side-Tables

Replacing pointer-chasing object graphs with dense arena arrays indexed by strongly typed 32-bit handles (`SymbolId`, `SignalId`, `ExprId`, `OpId`)—following Zig's `MultiArrayList`, Carbon's linear vector AST, and Rust's `slotmap`—halves reference size from 64-bit pointers to 32-bit indices, makes FlatBuffers KDB serialization a near-direct copy, and enables zero-coupling horizontal extensibility. Downstream applications attach arbitrary domain metadata (CDC clock domains, UPF power domains, formal cone-of-influence bitsets, lint waivers, emitted SystemC variable identifiers) in external `SideTable` vectors without modifying a single core struct or header—achieving Verilator's O(1) `user1`–`user5` lookup performance without its 5-slot cap, intrusive mutation, or single-threaded limitation.

```cpp
#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace sv {
inline namespace v1 {

// Strongly typed 32-bit handle for immutable arenas (CST, Sema, Frozen IR).
template <typename Tag>
class TypedId {
public:
    static constexpr uint32_t kInvalid = std::numeric_limits<uint32_t>::max();
    constexpr TypedId() noexcept = default;
    constexpr explicit TypedId(uint32_t raw) noexcept : raw_(raw) {}

    [[nodiscard]] constexpr bool valid() const noexcept { return raw_ != kInvalid; }
    [[nodiscard]] constexpr uint32_t index() const noexcept { return raw_; }
    constexpr auto operator<=>(const TypedId&) const noexcept = default;

private:
    uint32_t raw_ = kInvalid;
};

struct SymbolTag {}; struct SignalTag {}; struct ExprTag {}; struct OpTag {};
using SymbolId = TypedId<SymbolTag>;
using SignalId = TypedId<SignalTag>;
using ExprId   = TypedId<ExprTag>;
using OpId     = TypedId<OpTag>;

// Generational 64-bit handle for mutable IR passes (prevents ABA / stale refs).
// Layout mirrors Rust slotmap: 32-bit index + 31-bit generation + 1-bit live bit.
template <typename Tag>
struct GenId {
    uint32_t index = std::numeric_limits<uint32_t>::max();
    uint32_t gen   = 0; // LSB = occupancy bit in slot table
    constexpr auto operator<=>(const GenId&) const noexcept = default;
};

// Zero-coupling O(1) horizontal extension table keyed by TypedId.
// Supports lazy growth and O(1) generation-counter reset without freeing storage.
template <typename Id, typename Value>
class SideTable {
public:
    explicit SideTable(size_t reserve_count = 0) {
        if (reserve_count > 0) {
            epochs_.resize(reserve_count, 0);
            values_.resize(reserve_count);
        }
    }

    // O(1) logical clear (Verilator user1ClearTree semantics, thread-local & non-intrusive).
    void clear() noexcept {
        if (++epoch_ == 0) { // Wrap-around guard once every 2^32 clears
            std::fill(epochs_.begin(), epochs_.end(), 0);
            epoch_ = 1;
        }
    }

    template <typename... Args>
    Value& emplace(Id id, Args&&... args) noexcept {
        const size_t idx = id.index();
        if (idx >= epochs_.size()) {
            const size_t new_sz = idx + 1;
            epochs_.resize(new_sz, 0);
            values_.resize(new_sz);
        }
        epochs_[idx] = epoch_;
        values_[idx] = Value{std::forward<Args>(args)...};
        return values_[idx];
    }

    [[nodiscard]] const Value* find(Id id) const noexcept {
        const size_t idx = id.index();
        if (idx < epochs_.size() && epochs_[idx] == epoch_) {
            return &values_[idx];
        }
        return nullptr;
    }

private:
    uint32_t epoch_ = 1;
    std::vector<uint32_t> epochs_;
    std::vector<Value> values_;
};

} // namespace v1
} // namespace sv
```

### 2.3 Demand-Driven Incremental Query Engine over Immutable Snapshots

Serving both sub-10 ms IDE/LSP keystroke cancellation and full-chip batch elaboration requires adapting the Salsa red-green incremental algorithm idiomatically to `-fno-exceptions` C++23. In Salsa, every input mutation increments a global revision counter R in O(1) time and updates a per-durability last-changed vector (`Durability::Low` for actively edited `.sv` files, `Medium` for `.f` filelists and macro definitions, `High` for UVM/vendor IP libraries, and `NeverChange` for built-in SystemVerilog types). Every memoized derived query stores its cached immutable result, a 64-bit content hash, its recorded dependency edges, `verified_at`, `updated_at`, and the minimum `durability` across transitive inputs.

When a query executes at revision R, the engine follows a four-step protocol:

1. Durability Fast Path: If `global_last_changed[query.durability] <= query.verified_at`, return the cached value in O(1) time without traversing any dependency edge.

2. Red-Green Revalidation and Early Cutoff (Backdating): Otherwise, recursively validate dependency queries in recorded order. If every dependency has `updated_at <= query.verified_at`, mark `query.verified_at = R` (Green) and skip recomputation. If any dependency changed (Red), re-run the query, compare the new output's content hash against the cached hash, and if unchanged (for example, an edit altered only comments or whitespace inside a module body without changing its port/item signature), backdate `updated_at` to its prior revision—halting downstream re-elaboration across the chip.

3. Batch-Mode Bypass: For batch CLI executions (`sv++`, `svcc/c++`, `InFormal`), all source inputs are registered at `Durability::NeverChange`. Running `QueryDb` in `Mode::BatchFrozen` disables dependency-edge tracking and memo locks once initial single-pass elaboration completes, yielding zero-overhead lock-free multi-threaded reads matching Slang's frozen compilation model.

4. Cooperative No-Exceptions Cancellation: Rust's Salsa cancels obsolete LSP work by unwinding with `panic_any(Cancelled)`. Under `-fno-exceptions`, C++23 replaces unwinding with an atomic `CancelToken` polled at query entry points and parser/elaborator loop back-edges, propagating `std::unexpected(QueryErr::Cancelled)` cleanly via `SV_TRY`.

```cpp
#pragma once
#include <atomic>
#include <cstdint>
#include <expected>

namespace sv::sema {
inline namespace v1 {

enum class Durability : uint8_t { Low = 0, Medium = 1, High = 2, NeverChange = 3 };
enum class QueryErr : uint8_t { Cancelled, CycleDetected, MissingInput };

template <typename T>
using QueryResult = std::expected<T, QueryErr>;

struct Revision { uint64_t value = 0; };

// Shared immutable snapshot token for concurrent LSP readers.
// Writer bumps global_rev_ on edit so in-flight LSP queries cancel cooperatively.
class CancelToken {
public:
    explicit CancelToken(const std::atomic<uint64_t>& global_rev, uint64_t snap_rev) noexcept
        : global_rev_(&global_rev), snap_rev_(snap_rev) {}

    [[nodiscard]] bool is_cancelled() const noexcept {
        return global_rev_->load(std::memory_order_acquire) != snap_rev_;
    }

private:
    const std::atomic<uint64_t>* global_rev_;
    uint64_t snap_rev_;
};

struct MemoHeader {
    uint64_t verified_at = 0;
    uint64_t updated_at  = 0;
    uint64_t content_hash = 0;
    Durability durability = Durability::Low;
    bool in_progress = false; // Thread-local cycle guard -> QueryErr::CycleDetected
};

class SemanticSnapshot {
public:
    [[nodiscard]] QueryResult<void> check_cancelled() const noexcept {
        if (cancel_.is_cancelled()) [[unlikely]] {
            return std::unexpected(QueryErr::Cancelled);
        }
        return {};
    }
    [[nodiscard]] Revision revision() const noexcept { return rev_; }

private:
    Revision rev_{};
    CancelToken cancel_;
};

} // namespace v1
} // namespace sv::sema
```

### 2.4 Concept-Based PassManager and MLIR-Style Op Interfaces

Published compiler profiling demonstrates the runtime cost of naive dynamic type checking: a VMIL '19 study profiling LLVM 8.0 reported that compiling a 10KLOC single-file C program performed 93.7 million dynamic subtype checks (`isa<>`), of which 73 million (78%) returned false—and even a minimal `HelloWorld.cpp` executed 5,537,150 checks with a 74% failure rate. Separately, an ANTLR4 C++ user's grammar profile reported that `dynamic_cast` consumed 8% of total runtime and `std::shared_ptr` reference counting consumed another 10%. Avoiding virtual AST visitors and standard RTTI therefore yields substantial performance and binary-size gains.

Combine three zero-RTTI mechanisms across `sv::sema` and `sv::ir_*`. First, use LLVM-style discriminator casting (isa, cast, dyn_cast), storing a compact 16-bit `Kind` enum in every closed hierarchy (`SyntaxNode`, `Symbol`, `Expr`, `IrOp`) with no vtable requirement and `static constexpr bool classof(const Base*)` range checks, reducing failed subtype tests to a single inline integer comparison. Second, implement LLVM's New PassManager using C++23 concepts: transformation and analysis passes are plain value structs satisfying `IRPass` / `IRAnalysis` concepts rather than inheriting from virtual base classes. `PassManager` erases each pass into a minimal internal handle and feeds returned `PreservedAnalyses` (keyed by cross-DSO `TypeID` and combined via `intersect()`) into `AnalysisManager` to lazily cache and selectively invalidate analyses across strict `Design` -> `Module` -> `Process` boundaries. Third, add MLIR-style external Op Interfaces: instead of bloating core `IrOp` classes with virtual methods like `isClockDomainCrossing()`, register lightweight interface function-pointer tables indexed by `OpKind` (`std::array`) so downstream repositories (`sv++`, `InFormal`, future CDC/synthesis passes) attach domain behaviors to core ops without modifying `svlang/c++` headers.

```cpp
#pragma once
#include <concepts>
#include <cstdint>
#include <expected>
#include <memory>
#include <string_view>
#include <vector>

namespace sv::ir {
inline namespace v1 {

// Cross-DSO safe TypeID (explicitly instantiated with SV_EXPORT in .cpp; see Section 2.6).
class TypeID {
public:
    constexpr explicit TypeID(const void* ptr = nullptr) noexcept : ptr_(ptr) {}
    constexpr bool operator==(const TypeID&) const noexcept = default;
    [[nodiscard]] constexpr const void* opaque() const noexcept { return ptr_; }
private:
    const void* ptr_;
};

template <typename T>
struct TypeIDResolver; // Specialized via SV_DECLARE_EXPLICIT_TYPE_ID(T)

template <typename T>
[[nodiscard]] inline TypeID type_id_of() noexcept {
    return TypeIDResolver<T>::resolve();
}

// PreservedAnalyses modeled on LLVM New PassManager (no RTTI, no exceptions).
class PreservedAnalyses {
public:
    static PreservedAnalyses all() noexcept {
        PreservedAnalyses pa;
        pa.all_preserved_ = true;
        return pa;
    }
    static PreservedAnalyses none() noexcept { return {}; }

    template <typename AnalysisT>
    void preserve() noexcept {
        if (!all_preserved_) preserved_.push_back(type_id_of<AnalysisT>());
    }

    template <typename AnalysisT>
    void abandon() noexcept {
        abandoned_.push_back(type_id_of<AnalysisT>());
    }

    [[nodiscard]] bool are_all_preserved() const noexcept {
        return all_preserved_ && abandoned_.empty();
    }

    [[nodiscard]] bool is_preserved(TypeID id) const noexcept {
        for (auto ab : abandoned_) if (ab == id) return false;
        if (all_preserved_) return true;
        for (auto pr : preserved_) if (pr == id) return true;
        return false;
    }

    void intersect(const PreservedAnalyses& rhs) noexcept {
        if (rhs.are_all_preserved()) return;
        if (are_all_preserved()) { *this = rhs; return; }
        all_preserved_ = all_preserved_ && rhs.all_preserved_;
        for (auto ab : rhs.abandoned_) abandoned_.push_back(ab);
        std::erase_if(preserved_, [&](TypeID id) { return !rhs.is_preserved(id); });
    }

private:
    bool all_preserved_ = false;
    std::vector<TypeID> preserved_;
    std::vector<TypeID> abandoned_;
};

template <typename IRUnit>
class AnalysisManager {
public:
    void invalidate(IRUnit& unit, const PreservedAnalyses& pa) noexcept;
};

struct PassError { uint32_t code; std::string_view message; };

template <typename P, typename IRUnit>
concept IRPass = requires(P& pass, IRUnit& unit, AnalysisManager<IRUnit>& am) {
    { P::name() } noexcept -> std::convertible_to<std::string_view>;
    { pass.run(unit, am) } noexcept -> std::same_as<std::expected<PreservedAnalyses, PassError>>;
};

// Concept-based type-erased PassManager (zero RTTI, zero exceptions).
template <typename IRUnit>
class PassManager {
public:
    template <IRPass<IRUnit> P>
    void add_pass(P pass) {
        struct Model final : Concept {
            P impl;
            explicit Model(P p) noexcept : impl(std::move(p)) {}
            std::string_view name() const noexcept override { return P::name(); }
            std::expected<PreservedAnalyses, PassError>
            run(IRUnit& u, AnalysisManager<IRUnit>& am) noexcept override {
                return impl.run(u, am);
            }
        };
        passes_.push_back(std::make_unique<Model>(std::move(pass)));
    }

    std::expected<PreservedAnalyses, PassError>
    run(IRUnit& unit, AnalysisManager<IRUnit>& am) noexcept {
        auto total = PreservedAnalyses::all();
        for (auto& p : passes_) {
            auto res = p->run(unit, am);
            if (!res) return std::unexpected(res.error());
            if (!res->are_all_preserved()) {
                am.invalidate(unit, *res);
                total.intersect(*res);
            }
        }
        return total;
    }

private:
    struct Concept {
        virtual ~Concept() = default;
        virtual std::string_view name() const noexcept = 0;
        virtual std::expected<PreservedAnalyses, PassError>
        run(IRUnit&, AnalysisManager<IRUnit>&) noexcept = 0;
    };
    std::vector<std::unique_ptr<Concept>> passes_;
};

} // namespace v1
} // namespace sv::ir
```

### 2.5 Hexagonal Ports and Adapters for Exception-Bearing Leaf Libraries

Mixing `-fno-exceptions -fno-rtti` core libraries with exception- and RTTI-dependent external EDA libraries (SystemC 3.0, UVM-SystemC, `systemc-lp`, CRAVE, FC4SC, Z3 C++) requires strict discipline around the Itanium C++ ABI and MSVC SEH unwind rules. Under the Itanium two-phase unwinder on Linux and macOS, if an exception escapes a leaf library into a stack frame compiled with `-fno-exceptions` (lacking unwind metadata), Phase 1 unwinding fails and the runtime aborts immediately without executing destructors. Within an `-fexceptions` translation unit, a `noexcept` boundary causes GCC's personality function to mark the callsite `nounwind` and Clang to emit an implicit `try { ... } catch (...) { std::terminate(); }` guard. Consequently, no exception may ever cross a hexagonal port boundary, and no shared core header may expose inline types whose layout or behavior depends on exceptions or RTTI.

For SystemC 3.0 (IEEE 1666-2023)—which uses a C++17 baseline, tracks module/port/process hierarchies through `sc_core::sc_object` and `sc_vector`, and reports errors through `sc_core::sc_report_handler` whose default `SC_ERROR` action (`SC_THROW`) dynamically allocates and throws `sc_core::sc_report`—isolate every `#include ` header inside a leaf adapter target (`svpp_sysc_adapter`) compiled `PRIVATE` with `-fexceptions -frtti`. Override `sc_report_handler::set_actions(SC_ERROR, SC_LOG | SC_CACHE)` where non-throwing capture is appropriate, and wrap all SystemC, UVM-SystemC, `systemc-lp`, CRAVE, and FC4SC entry points (`sc_start`, elaboration, TLM/UPF callbacks) inside an exhaustive `try`/`catch` firewall converting `sc_core::sc_report` and `std::exception` into `std::expected`.

For the Z3 solver, whose C++ header (`z3++.h`) converts API errors and out-of-memory conditions into `z3::exception` via `z3::context::check_error()`, two clean patterns exist. The preferred pattern for `InFormal` and `svcc/c++` binds directly to Z3's pure C API (`z3.h`: `Z3_mk_context_rc`, `Z3_inc_ref`/`Z3_dec_ref`, `Z3_interrupt`) behind thin, `-fno-exceptions` C++23 RAII wrappers—eliminating exception and RTTI dependencies entirely. Where `z3++.h` ergonomics are desired, quarantine it inside a `PRIVATE` `-fexceptions -frtti` adapter `.cpp` behind a `noexcept` port interface:

```cpp
// === Port Header (sv_solver_port.hpp) — compiled with -fno-exceptions -fno-rtti ===
#pragma once
#include <cstdint>
#include <expected>
#include <string>

namespace sv::ports {

enum class SolverStatus : uint8_t { Unsat, Sat, Unknown };
struct SolverError { uint32_t code; std::string detail; };

class ISmtBackend {
public:
    virtual ~ISmtBackend() noexcept = default;
    virtual std::expected<SolverStatus, SolverError> check_sat() noexcept = 0;
};

} // namespace sv::ports

// === Leaf Adapter (z3_cpp_adapter.cpp) — compiled PRIVATE with -fexceptions -frtti ===
#include "sv_solver_port.hpp"
#include <z3++.h>
#include <exception>

namespace sv::adapters {

class Z3CppBackend final : public ports::ISmtBackend {
public:
    std::expected<ports::SolverStatus, ports::SolverError> check_sat() noexcept override {
        try {
            switch (solver_.check()) {
                case z3::unsat:   return ports::SolverStatus::Unsat;
                case z3::sat:     return ports::SolverStatus::Sat;
                case z3::unknown: return ports::SolverStatus::Unknown;
            }
            return ports::SolverStatus::Unknown;
        } catch (const z3::exception& ex) {
            return std::unexpected(ports::SolverError{1, ex.msg()});
        } catch (const std::exception& ex) {
            return std::unexpected(ports::SolverError{2, ex.what()});
        } catch (...) {
            return std::unexpected(ports::SolverError{3, "unknown C++ exception in Z3 adapter"});
        }
    }
private:
    z3::context ctx_;
    z3::solver solver_{ctx_};
};

} // namespace sv::adapters
```

### 2.6 API and ABI Stability Contracts, Visibility, and Schema-First Codegen

Preserving binary compatibility across independent downstream repositories (`svlang/c++`, `sv++`, `svcc/c++`, `InFormal`) requires five concrete C++23 contracts enforced at compile and link time:

1. Inline Namespace ABI Versioning: Wrap every public symbol in `namespace sv { inline namespace v1 { ... } }` (following libc++'s `std::__1` pattern). Callers write `sv::Compilation`, while the mangled symbol encodes `v1`; when an incompatible layout change lands in `v2`, old and new binaries fail loudly at link time rather than corrupting memory silently.

2. Default Hidden Visibility and SV_HIDE_FROM_ABI: Compile all shared libraries with `-fvisibility=hidden -fvisibility-inlines-hidden` on ELF/Mach-O. Export intentional binary boundaries via `SV_EXPORT` (`__attribute__((visibility("default")))` / `__declspec(dllexport|dllimport)`), and annotate inline header helpers with `SV_HIDE_FROM_ABI` (internal linkage or `hidden` + `always_inline`, modeled on libc++'s `_LIBCPP_HIDE_FROM_ABI`) so header utilities never leak into the exported ABI surface.

3. Cross-DSO TypeID Uniqueness: As Red Hat and MLIR engineers documented, naive `template struct TypeId { static const char id; };` breaks under `-fvisibility=hidden` because weak template symbols collapse into local read-only symbols (`r`), giving the same C++ type distinct pointer addresses across `libsv_sema.so` and `libsvcc_plugin.so`. Resolve this exactly as MLIR does: mandate explicit `SV_DECLARE_EXPLICIT_TYPE_ID(MyAnalysis)` in headers and `SV_DEFINE_EXPLICIT_TYPE_ID(MyAnalysis)` in a single `.cpp` file exporting the resolver with `SV_EXPORT`.

4. PIMPL Facades and Handle-Scoped C-ABI Plugin Loading: Apply PIMPL (`std::unique_ptr`) at coarse facade boundaries (`CompilationDriver`, `KdbArchive`, `LspEngine`) so internal member additions do not alter `sizeof(T)`. For dynamic plugins (custom lint rules, formal apps, future CDC passes), mirror LLVM's `PassPluginLibraryInfo` contract: export `extern "C" SV_EXPORT sv_plugin_info_v1 svGetPluginInfo()` returning an ABI version constant (`SV_PLUGIN_API_VERSION`), plugin metadata, and a registration callback. Resolve `svGetPluginInfo` via handle-scoped lookup (`dlsym(dl_handle, "svGetPluginInfo")`) rather than global symbol search, avoiding LLVM's historical D104916 bug where loading multiple plugins silently resolved to a previously loaded plugin's weak symbol.

5. Schema-First TableGen-Style Code Generation: Following Slang's `scripts/syntax.txt` Python generator, Roslyn's XML tree spec, Verilator's `astgen`, and MLIR ODS, maintain a single declarative specification in `svlang/c++/spec/` (`syntax.yaml`, `sema_nodes.yaml`, `ir_ops.yaml`, `diagnostics.yaml`). One deterministic build-time generator emits C++23 node structs and `Kind` enums, `isa`/`cast`/`dyn_cast` `classof` predicates, exhaustive visitors and printers, FlatBuffers `.fbs` KDB schemas, and IEEE 1800 diagnostic catalogs—eliminating schema drift across frontend, IR, and KDB layers.

## 3. Multi-Repository C++ Infrastructure Management

Hosting the shared C++23 core inside `svlang/c++` while consuming it from independent GitHub repositories (`sv++`, `svcc/c++`, `InFormal`, `systemc-lp`, and future apps) requires a build system that supports both zero-friction atomic local refactoring and hermetic, version-pinned CI releases.

### Dual-Mode CMake (`find_package` + `FetchContent`) and Workspace Models

Every library target in `svlang/c++` (`sv::base`, `sv::syntax`, `sv::sema`, `sv::ir_rtl`, `sv::ir_behav`, `sv::ir_power`, `sv::kdb`) must expose identical namespaced targets whether built in-tree (`add_library(sv::sema ALIAS sv_sema)`) or installed (`svlangConfig.cmake` importing `sv::sema`). Downstream repositories—including `systemc-lp` when consuming `sv::ir_power` or `.svkdb` power-intent records through its adapter layer—link exclusively against `sv::*` without branching on how `svlang` was fetched.

| Multi-Repo Consumption Strategy | Mechanics | Best Use Case | Key Pitfalls & Mitigations |
| --- | --- | --- | --- |
| FetchContent + FIND_PACKAGE_ARGS | Downstream calls FetchContent_Declare(svlang ... FIND_PACKAGE_ARGS 1.0 CONFIG). Tries find_package(svlang) first; falls back to pinned Git tag if absent. | Default for standalone builds of sv++, svcc/c++, InFormal, and systemc-lp (zero pre-install friction). | Never pass REQUIRED after FIND_PACKAGE_ARGS (disables fallback). Keep internal svlang deps PRIVATE or export via find_dependency() to avoid CMake export-set errors. |
| Umbrella Superbuild Workspace (OVERRIDE_FIND_PACKAGE) | Top-level workspace/CMakeLists.txt declares FetchContent_Declare(svlang SOURCE_DIR ../svlang/c++ OVERRIDE_FIND_PACKAGE) before adding downstream repos. "First declare wins". | Atomic daily cross-repo refactoring in one Ninja build & IDE (clangd indexes all repos simultaneously). | All concrete target names across repos must be globally unique (prefix sv_, svpp_, svcc_, sclp_). Avoid Git submodules while core APIs are still evolving. |
| vcpkg Overlay Ports | vcpkg-configuration.json lists "overlay-ports": ["./vcpkg-overlays"] containing local portfiles for svlang, systemc, crave, fc4sc. | Pinning external third-party deps (flatbuffers, z3, systemc) consistently across Linux/macOS/Windows CI. | Overlay ports still run full install/packaging per edit; pair vcpkg for external deps with the Superbuild or FETCHCONTENT_SOURCE_DIR_SVLANG for internal active repos. |
| Conan 2 Editable Packages + Workspaces | Put svlang/c++ in Conan editable mode with conanws.yml, conan.lock, and CMake Presets. Consumers resolve headers/artifacts directly from local build tree without cache packaging. | Enterprise/multi-team binary caching (pre-built ABI-keyed binaries per compiler/OS/flag profile + lockfiles). | Never upload packages while dependencies are in editable mode; keep CMakeLists.txt Conan-agnostic (only find_package()) via CMakeToolchain. |

The cleanest operational topology standardizes on CMake 3.24+ with CMake Presets: each independent repo uses `FetchContent` with `FIND_PACKAGE_ARGS` for standalone builds; an optional `eda-workspace` umbrella `CMakeLists.txt` uses `OVERRIDE_FIND_PACKAGE` (or `-DFETCHCONTENT_SOURCE_DIR_SVLANG=/path/to/svlang/c++`) for atomic multi-repo edits; and a vcpkg manifest with overlay ports (or Conan 2 with `conan.lock`) pins third-party dependencies (`flatbuffers`, `z3`, `systemc`).

```cmake
# === In svlang/c++/CMakeLists.txt (Provider) ===
cmake_minimum_required(VERSION 3.24)
project(svlang VERSION 1.0.0 LANGUAGES CXX)

add_library(sv_base)
add_library(sv::base ALIAS sv_base)
target_compile_features(sv_base PUBLIC cxx_std_23)
target_compile_options(sv_base PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-fno-exceptions -fno-rtti -fvisibility=hidden -fvisibility-inlines-hidden>
    $<$<CXX_COMPILER_ID:MSVC>:/EHs-c- /GR->
)
target_sources(sv_base
    PRIVATE src/base/arena.cpp src/base/type_id.cpp
    PUBLIC FILE_SET HEADERS BASE_DIRS include FILES
        include/sv/base/arena.hpp
        include/sv/base/handles.hpp
        include/sv/base/type_id.hpp
)

# === In svcc/c++/CMakeLists.txt (Independent Consumer) ===
include(FetchContent)
FetchContent_Declare(
    svlang
    GIT_REPOSITORY https://github.com/your-org/svlang.git
    GIT_TAG        v1.0.0
    SOURCE_SUBDIR  c++
    FIND_PACKAGE_ARGS 1.0 CONFIG
)
FetchContent_MakeAvailable(svlang)

add_executable(svcc src/main.cpp)
target_link_libraries(svcc PRIVATE sv::sema sv::ir_rtl sv::kdb)

# === In eda-workspace/CMakeLists.txt (Atomic Local Superbuild) ===
include(FetchContent)
FetchContent_Declare(svlang SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/svlang/c++" OVERRIDE_FIND_PACKAGE)
FetchContent_MakeAvailable(svlang)
add_subdirectory(svcc/c++   svcc-build)
add_subdirectory(svpp       svpp-build)
add_subdirectory(systemc-lp sclp-build)
```

### Static vs. `BUILD_SHARED_LIBS` and ODR/Singleton Hazards

Support both static (`BUILD_SHARED_LIBS=OFF`) and shared (`BUILD_SHARED_LIBS=ON`) builds, assigning each a strict operational role. Static linking is the default for standalone CLI releases (`svcc`, `svlang-lint`, headless `InFormal`), enabling ThinLTO cross-library inlining across `sv::syntax` -> `sv::sema` -> `sv::ir_rtl` and single-binary deployment. Shared linking is mandatory for fast incremental edit-link cycles in the umbrella workspace, `sv++` Studio dynamic pass plugins, and Python/MCP bindings.

Whenever dynamic plugins are enabled, statically linking `libsv_base.a` into both a host executable and a loaded plugin `.so` creates a severe ODR split-brain hazard: the process instantiates duplicate `StringInterner` tables, duplicate `DiagnosticRegistry` singletons, and duplicate `TypeID` addresses—causing silent pointer-inequality failures and heap corruption. Prevent this structurally with two non-negotiable rules: first, plugin-capable hosts and plugins must link against shared `sv::*` libraries (plugins never statically link `sv::base`, mirroring LLVM's pass-plugin CMake rule); second, ban mutable process-global singletons across all core libraries by passing an explicit `sv::Context&` owning the string interner, diagnostic engine, and allocator into every compilation session.

### Automated ABI Contract Testing and Strict `#include` DAG Enforcement

Enforce binary compatibility and header layering through three automated CI gates rather than manual review:

1. Automated ABI Diffing (libabigail + Golden Consumers): On every tagged release (`v1.x.0`), CI builds `libsv_*.so` with DWARF debug info (`-g`) and archives an ABI corpus via `libabigail` (`abidw`). Every pull request runs `abidiff` against the archived baseline to catch unintended struct layout changes, removed exports, or mangling breaks. Pair `abidiff` with a golden consumer binary compiled once against `v1.0.0` headers and executed in CI against the newly built `libsv_*.so` via `LD_LIBRARY_PATH` to confirm runtime binary compatibility.

2. Self-Contained Public Headers (VERIFY_INTERFACE_HEADER_SETS): Because every library registers public headers via CMake `FILE_SET HEADERS`, run `cmake -DCMAKE_VERIFY_INTERFACE_HEADER_SETS=ON` and build `all_verify_interface_header_sets` in CI. CMake generates one translation unit per public header that includes only that header, immediately flagging headers that previously compiled only through accidental transitive includes. `FetchContent_MakeAvailable()` automatically disables verification for third-party dependencies so CI checks only your own headers.

3. Strict Direct-Dependency #include DAG Enforcement: Enforce the vertical tier ordering (`sv::base` -> `sv::syntax` -> `sv::sema` -> `sv::ir_*` -> `sv::kdb`, with zero `` or `` leakage) using Clang's `layering_check` discipline (generated per-target Clang module maps enforcing direct-dependency and private-header privacy via `-Wprivate-header`, as deployed in LLVM/Clang/MLIR and Pigweed). Because `layering_check` alone checks `.cpp` files and does not catch reliance on transitively included symbols, pair it with CMake's `VERIFY_INTERFACE_HEADER_SETS` (covering `.hpp` files) and `clang-tidy`'s `misc-include-cleaner` check.

## 4. Cross-Application Proof Harness and Maturity Flywheel

When every downstream tool consumes the exact same `svlang/c++` frontend and multi-dialect IR, bugs become cross-tool differential discrepancies that continuously harden the shared core.

### Four Mutual Differential Oracles and Conformance Gates

To guard against shared-frontend blind spots—where all internal tools agree solely because they inherit the same bug from `sv::sema`—combine internal cross-app oracles with external reference frontends and simulators (`libslang`, Verilator, `yosys-slang`) modeled on the `slang-uhdm` gated parity methodology:

1. Formal Counterexample (CEX) Replay in sv++: Whenever `InFormal` (BMC, IC3/PDR, or k-induction) falsifies an SVA property at cycle k, it emits a cycle-by-cycle primary-input and initial-state witness (following the BTOR2 violation-witness format simulated by `BtorSim`). CI replays that witness directly in `sv++` on the elaborated SystemVerilog DUT (`sv::ir_behav`). Failure to reproduce the exact assertion violation on cycle k immediately isolates a semantic mismatch between `sv::ir_rtl` lowering and `sv::ir_behav` event simulation.

2. RTL-to-SystemC Z3 Equivalence vs. Cycle-Accurate Co-Simulation Parity: `svcc/c++` lowers synthesizable `sv::ir_rtl` to IEEE 1666 C++17 SystemC and runs a Z3 miter proving next-state and output equivalence (mirroring `circt-lec`). Simultaneously, `sv++` drives randomized CRV stimulus (CRAVE) into both the native SV model and the compiled SystemC model cycle-by-cycle. Z3 exhaustively catches corner-case bit-width, signedness, and operator-precedence bugs across all 2^N input states, while co-simulation exposes reset-phase, delta-cycle, X-propagation, and SystemC `sc_signal` sensitivity bugs outside Z3's 2-state abstraction.

3. Incremental LSP vs. Batch Elaboration Oracle and Thread Stressing: On synthetic edit traces (character inserts, macro redefinitions, port renames), assert that incremental Salsa-style query outputs (symbols, diagnostics, types, widths) are bit-for-bit identical to a fresh batch elaboration—enforcing Salsa's soundness invariant. Run a `slang-threadtest`-style concurrent stress harness traversing frozen snapshots across threads under ASan, UBSan, and TSan.

4. Automated Delta Minimization and Shared IEEE 1800 Regression Sink: Following Antmicro's `sv-bugpoint` + `sv-obfuscate` workflow and `TRANSFUZZ`/`DifuzzRTL` differential fuzzing, any crash or cross-tool mismatch on large open-source cores (Ibex, OpenTitan, VeeR, Ariane, BlackParrot) or proprietary RTL is automatically minimized by `sv-bugpoint` against a predicate check script (exit 0 when the mismatch reproduces) and anonymized when needed. Commit the minimized reproducer once into `svlang/c++/tests/conformance/` tagged with its IEEE 1800 clause and `POSITIVE`/`NEGATIVE`/`VARYING` label (extending the IEEE 1800-2017 `sv-tests` tagging convention to IEEE 1800-2023).

### Why Dual Comparators and Downstream Gates Matter: The `slang-uhdm` Empirical Precedent

The open-source `slang-uhdm` project's published verification suite offers a sharp empirical warning against relying on structural equality alone. Across six test suites comparing a `slang`-backed UHDM exporter against Surelog—including 32,039 synthetic probe cases—structural comparison (`uhdm-cmp`) and downstream `uhdm2rtlil` Yosys synthesis achieved 100.0% parity, yet a strict comparator (`uhdm-strictcmp`) checking full names, source spans, sizes, values, and child ordering still revealed a 6.3% discrepancy gap (2,033 of 32,039 probes) masked by structural comparison.

Adopting this dual-comparator discipline in `svlang/c++` prevents subtle LSP span drift, broken `hdlname` back-annotation, and mis-ordered diagnostics from slipping past functional simulation tests. Commit versioned CSV parity baselines (`results/conformance_baseline.csv`), document intentional IEEE 1800-2023 disagreements with external reference tools (`libslang`, Verilator) in `FENCED.md`, and fail CI on any row regressing from `EQUAL`.

## 5. Rust-to-C++23 Migration Guide and Phased Execution Roadmap

Porting existing Rust SystemVerilog tooling (`svlang` and `svcc`) into `-fno-exceptions -fno-rtti` C++23 preserves Rust's algebraic clarity and memory discipline when you map each Rust compiler idiom directly to its zero-overhead C++23 counterpart instead of reverting to legacy virtual trees, `std::shared_ptr` graphs, or monolithic `std::variant` unions.

### Idiomatic Rust-to-C++23 Compiler Pattern Translation

| Rust Compiler Pattern | Recommended C++23 (-fno-exceptions -fno-rtti) Idiom | Pitfalls & Mandatory Guardrails |
| --- | --- | --- |
| enum Expr { ... } + exhaustive match | Hot AST/IR nodes: Compact Kind enum + union (or arena-allocated flat structs + Kind header) + switch (node.kind()) compiled with -Werror=switch. Small value ADTs (≤8 variants): std::variant + overloaded{...} + C++23 deducing this recursive lambdas. | Never place 40+ AST node types in one std::variant (severe compile-time and jump-table bloat); never call std::get (throws std::bad_variant_access); use std::get_if or switch on explicit Kind. |
| Result<T, E> + ? operator | std::expected<T, E> + monadic .and_then/.transform/.or_else + SerenityOS-style SV_TRY(expr) macro. | std::expected<T&, E> is illegal in C++23 (use T* or std::reference_wrapper<T>). Calling .value() throws std::bad_expected_access; always guard with if (!res) and use *res / res.error(). |
| &[T], &str, lifetimes 'a | std::span<const T>, std::string_view, backed by immutable frozen BumpAllocator arenas (matching Slang's SmallVector::copy(alloc) idiom). | C++ lacks a borrow checker: storing a std::span to a stack-local SmallVector causes silent UB. Always copy slices into the arena before returning, enable compiler hardening flags, and gate CI on ASan + UBSan. |
| bumpalo, la-arena, slotmap | BumpAllocator (trivially destructible CST/AST), TypedBumpAllocator (non-trivial destructors), slab/pool allocators built over bump blocks, DenseArena<TypedId, T>, and 64-bit generational SlotMap<GenId, T> (32-bit index + 31-bit gen + 1-bit live bit). | Enforce static_assert(std::is_trivially_destructible_v<T>) inside BumpAllocator::emplace<T> so non-trivial members (std::string, std::vector) never leak. |
| impl Trait (static dispatch) & CRTP | C++20/23 concept + C++23 deducing this (void visit(this auto& self, ...))—eliminating CRTP static_cast<Derived*>(this) boilerplate and 4x const/ref-qualifier overloads. | deducing this deduces the static type at the call site, not dynamic runtime types; constrain Self with C++20 concepts so signature drift fails loudly at compile time. |
| &dyn Trait (dynamic dispatch) | Non-owning fat pointer struct TraitRef { void* obj; const VTable* vt; } (zero heap allocation, zero RTTI) or pure abstract interface without dynamic_cast. | Avoid std::function in hot compiler loops (heap-allocates past SBO and can pull RTTI); prefer non-owning FunctionRef<Sig> or concept-erased handles. |
| Salsa panic_any(Cancelled) | Cooperative CancelToken returning std::unexpected(QueryErr::Cancelled) propagated via SV_TRY. | Never attempt setjmp/longjmp across C++ frames with non-trivial RAII objects (strict UB that skips destructors). |

```cpp
// Concrete C++23 Idioms: SV_TRY Error Propagation + Deducing-This Static Visitor
#pragma once
#include <expected>
#include <utility>

// Portable TRY macro for GCC/Clang statement expressions (with MSVC fallback SV_TRY_ASSIGN).
#if defined(__GNUC__) || defined(__clang__)
#define SV_TRY(expr)                                                   \
    ({                                                                 \
        auto&& _sv_res = (expr);                                       \
        if (!_sv_res.has_value()) [[unlikely]]                         \
            return std::unexpected(std::move(_sv_res).error());        \
        std::move(*_sv_res);                                           \
    })
#endif

#define SV_TRY_ASSIGN(lhs, expr)                                       \
    auto _sv_tmp_##__LINE__ = (expr);                                  \
    if (!_sv_tmp_##__LINE__.has_value()) [[unlikely]]                  \
        return std::unexpected(std::move(_sv_tmp_##__LINE__).error()); \
    lhs = std::move(*_sv_tmp_##__LINE__)

// C++23 "deducing this" eliminates CRTP boilerplate for AST/CST static visitors.
struct SyntaxVisitorBase {
    void visit_children(this auto& self, const auto& node) noexcept {
        for (const auto& child : node.children()) {
            self.dispatch(child);
        }
    }
};
```

### Pragmatic Five-Phase Execution Roadmap

To migrate `svlang/c++` and `svcc/c++` without halting active product work in `sv++`, `InFormal`, or `systemc-lp`, execute a strangler-fig, oracle-gated rollout where each phase lands a shippable, differentially verified vertical slice:

| Phase & Horizon | Deliverable Scope | Active Consumers & Integration | Hard Exit Gate (Go / No-Go) |
| --- | --- | --- | --- |
| Phase 0: Core Spine & Repo Skeleton (Weeks 1–4) | sv::base (arenas, handles, SideTable, TypeID, SV_TRY), dual-mode CMake (FILE_SET HEADERS + superbuild workspace), FlatBuffers .svkdb v0 schema, declarative node-codegen script, abidiff + VERIFY_INTERFACE_HEADER_SETS + layering_check CI. | Smoke consumers in sv++, svcc/c++, and systemc-lp verifying find_package + FetchContent resolution. | 100% green CI on GCC + Clang (-fno-exceptions -fno-rtti, ASan/UBSan/TSan), zero header-set or layering_check errors, archived abidiff baseline. |
| Phase 1: sv::syntax & sv::sema Cutover (Months 2–4) | Port Rust svlang lexer, IEEE 1800-2023 preprocessor, lossless Green/Red CST, elaborator, §11 type/width/signedness evaluator, and SVA binder into svlang/c++. Retire Rust svlang frontend. | svlang-lint runs natively on sv::sema (zero FFI); existing Rust svlang serves as live differential oracle during port. | ≥99.5% parity against existing Rust svlang & sv-tests baseline; zero TSan violations in svlang-threadtest concurrent traversal; sv-bugpoint reducer live in CI. |
| Phase 2: Multi-Dialect IR & svcc/c++ Port (Months 4–7) | Implement sv::ir_rtl + PassManager/AnalysisManager + FlatBuffers KDB read/write. Port Rust svcc into svcc/c++ over sv::ir_rtl with a -fno-exceptions Z3 C API adapter. | svcc/c++ emits IEEE 1666 C++17 SystemC + runs Z3 equivalence proofs on Ibex/OpenTitan/VeeR RTL subsets. | 100% Z3 formal equivalence + cycle-accurate Verilator/SystemC co-sim parity on benchmark RTL matrix; Rust svcc retired. |
| Phase 3: sv++, UPF 3.1, and InFormal Flywheel (Months 7–10) | Implement sv::ir_behav and sv::ir_power (UPF 3.1 overlay). Wire hexagonal noexcept leaf adapters for SystemC 3.0, systemc-lp, CRAVE, and FC4SC. Connect InFormal BMC/IC3/PDR to sv::ir_rtl. | sv++ and InFormal consume shared svlang/c++ + .svkdb natively; CEX witness replay loop activates. | Closed-loop CEX replay from InFormal reproduces exact failure cycle in sv++ across formal regression suite; zero unhandled exceptions crossing adapter boundaries. |
| Phase 4: Incremental LSP, Plugin ABI v1.0 & Horizontal Apps (Months 10–12+) | Activate full Salsa-style red-green query engine with durability tiers and cooperative <10 ms cancellation; freeze v1 inline namespace + SV_PLUGIN_API_VERSION = 1 C-ABI; publish .svkdb reader SDK. | LSP (VS Code/Neovim), sv++ Studio, plus greenfield horizontal apps (CDC/RDC, schematic extraction, AI/MCP tool backends). | Sub-10 ms p95 keystroke cancellation on 100KLOC workspace; 100% incremental-vs-batch semantic hash identity; golden v1.0.0 consumer binary passes against v1.x .so. |

Completing Phase 1 with `svlang-lint` and Phase 2 with `svcc/c++` before migrating `sv++` and `InFormal` validates the most error-prone IEEE 1800-2023 semantic edge cases—macro expansion, generate elaboration, §11 bit-width/signedness rules, and synthesizable RTL lowering—using fast, deterministic differential oracles. When full simulation, UPF, and formal engines plug into the spine in Phase 3, they inherit a verified, ABI-stable C++23 foundation rather than debugging frontend semantics inside a multi-engine simulator.

Sources used in the report CIRCT Tutorial - Beginners - LLVM Discussion Forums

## References & Cited Sources

1. [Moore Dialect - CIRCT - LLVM](https://circt.llvm.org/docs/Dialects/Moore/)

2. [Emitting BTOR2++: A CIRCT Flow for Hierarchy-Preserving](https://www2.eecs.berkeley.edu/Pubs/TechRpts/2026/EECS-2026-205.pdf)

3. [CIRCT: Lifting hardware development out of the 20th century - LLVM](https://llvm.org/devmtg/2021-11/slides/2021-CIRCT-LiftingHardwareDevOutOfThe20thCentury.pdf)

4. [121 CIRCT seq Dialect – MLIR Reference Manual - Cameron Durbin](http://www.cameronfdurbin.com/mlir-reference-manual/chapters/circt-seq)

5. [Verification Compiler User Guide, Version L-2016.06-SP - Scribd](https://www.scribd.com/document/345230820/Verification-Compiler-User-Guide-Version-L-2016-06-SP)

6. [Xcelium Logic Simulator Datasheet - EMA Design Automation](https://www.ema-eda.com/wp-content/uploads/2024/04/xcelium-logic-simulator-ds.pdf)

7. [Jasper Unified Formal and Static Verification Platform - Cadence](https://www.cadence.com/en_US/home/tools/system-design-and-verification/formal-and-static-verification.html)

8. [Jasper Core Formal Apps - Cadence](https://www.cadence.com/en_US/home/tools/system-design-and-verification/formal-and-static-verification/jasper-core-formal-apps.html)

9. [Mentor Graphics for Universities.pdf](https://info.cad-is.ru/Mentor%20Graphics%20for%20Universities.pdf)

10. [ast::Compilation class | slang Documentation](https://sv-lang.com/classslang_1_1ast_1_1_compilation.html)

11. [BumpAllocator class | slang Documentation](https://sv-lang.com/classslang_1_1_bump_allocator.html)

12. [Compilation Overview | slang Documentation](https://sv-lang.com/overview.html)

13. [The right approach to use slang as a formatter #828 - GitHub](https://github.com/MikePopoloski/slang/discussions/828)

14. [slang Documentation](https://sv-lang.com/)

15. [Parsing and Syntax | slang Documentation](https://sv-lang.com/parsing.html)

16. [slang namespace | slang Documentation](https://sv-lang.com/namespaceslang.html)

17. [GitHub - chipsalliance/Surelog: SystemVerilog Pre-processor](https://github.com/chipsalliance/Surelog)

18. [Support a second parser (other than Surelog) · Issue #319 - GitHub](https://github.com/chipsalliance/UHDM/issues/319)

19. [The RTL Intermediate Language (RTLIL) - YosysHQ Yosys 0.46](https://yosyshq.readthedocs.io/projects/yosys/en/0.46/yosys_internals/formats/rtlil_rep.html)

20. [GitHub - chipsalliance/uhdm2rtlil: Yosys SystemVerilog 1800-2023](https://github.com/chipsalliance/uhdm2rtlil)

21. [The Verilog and AST frontends - YosysHQ Yosys 0.71-dev](https://yosyshq.readthedocs.io/projects/yosys/en/latest/yosys_internals/flow/verilog_frontend.html)

22. [Synthesis with Yosys](https://ethz.ch/content/dam/ethz/special-interest/itet/efcl-dam/documents/winter-school-2026/track-1/ex03.pdf)

23. [Implementation Overview — Yosys documentation](https://blog.eowyn.net/yosys/CHAPTER_Overview.html)

24. [Streamline Projects with Verdi and VCS Coverage Tools - Synopsys](https://www.synopsys.com/blogs/chip-design/unified-coverage-planning-analysis.html)

25. [Data Preparation for Verdi | Synopsys - YouTube](https://www.youtube.com/watch?v=SGiSNNCVk4Y)

26. [Exploring the Next-Generation of Debugging with Verification](https://dvcon-proceedings.org/wp-content/uploads/Exploring-the-Next-Generation-of-Debugging-with-Verification-Management-System-and-Integrated-Development-Environment.pdf)

27. [C++ RPC - Cap'n Proto](https://capnproto.org/cxxrpc.html)

28. [Using the New Pass Manager - LLVM](https://llvm.org/docs/NewPassManager.html)

29. [Understanding the LLVM Pass Manager | by Vasu Sharma - Medium](https://medium.com/@in.tech.vasu.sharma/understanding-the-llvm-pass-manager-2f7efc2779bc)

30. [class PreservedAnalyses: LLVM/Clang 15.x documentation](https://docs.hdoc.io/hdoc/llvm-project/r9EDCE8A1E6A8CDD6.html)

31. [Interfaces - MLIR - LLVM](https://mlir.llvm.org/docs/Interfaces/)

32. [Flattening abstract syntax trees (and other compiler data structures](https://www.reddit.com/r/rust/comments/1dcmfmr/flattening_abstract_syntax_trees_and_other/)

33. [Flattening ASTs and other compiler data structures (2023)](https://news.ycombinator.com/item?id=42659061)

34. [FetchContent — CMake 4.5.1 Documentation](https://cmake.org/cmake/help/latest/module/FetchContent.html)

35. [cmake: Integrating FetchContent with find_package() - Stack Overflow](https://stackoverflow.com/questions/73621403/cmake-integrating-fetchcontent-with-find-package)

36. [Best practices for dependency management in a nested library](https://discourse.cmake.org/t/best-practices-for-dependency-management-in-a-nested-library-superproject-setup-fetchcontent-vs-find-package/15127)

37. [Using Dependencies Guide — CMake 4.5.1 Documentation](https://cmake.org/cmake/help/latest/guide/using-dependencies/index.html)

38. [Best practices for dependency management in a nested library](https://discourse.cmake.org/t/best-practices-for-dependency-management-in-a-nested-library-superproject-setup-fetchcontent-vs-find-package/15127)

39. [Any good guides for setting up multi-library CMake projects? - Reddit](https://www.reddit.com/r/cpp/comments/1avfs34/any_good_guides_for_setting_up_multilibrary_cmake/)

40. [Overlay ports - Microsoft Learn](https://learn.microsoft.com/en-us/vcpkg/concepts/overlay-ports)

41. [Simple vcpkg Overlay Ports Setup - GitHub Gist](https://gist.github.com/LegalizeAdulthood/35b9b2d993106180a7dcfca5b18db42d)

42. [vcpkg ignores overlay-ports in linux (maybe in CMake) · Issue #34626](https://github.com/microsoft/vcpkg/issues/34626)

43. [Libabigail & ABI compatibility - GitHub Pages](https://dyninst.github.io/scalable_tools_workshop/petascale2017/assets/slides/Libabigail%202017.pdf)

44. [Binary-level Software Compatibility Tool Agreement - arXiv](https://arxiv.org/pdf/2212.03364)

45. [libabigail(7) - Linux manual page - man7.org](https://man7.org/linux/man-pages/man7/libabigail.7.html)

46. [Analyzing ABI changes with Abigail - Deutsche Digitale Bibliothek](https://www.deutsche-digitale-bibliothek.de/item/LOEJBNNKMKM2F6FCYXW3XZ5VUDXHZ2V4)

47. [More work needed for TypeID duplication (help wanted) - MLIR](https://discourse.llvm.org/t/more-work-needed-for-typeid-duplication-help-wanted/4041)

48. [A compiler option, a hidden visibility, and a weak symbol walk into a](https://developers.redhat.com/articles/2021/10/27/compiler-option-hidden-visibility-and-weak-symbol-walk-bar)

49. `⚙` D89153 [mlir] Fix TypeID for shared libraries built with -fvisibility

50. [Inconsistent TypeID after linking libMLIR.so - MLIR](https://discourse.llvm.org/t/inconsistent-typeid-after-linking-libmlir-so/2122)

51. [PSA: Enable -fvisibility-inlines-hidden in your shared libraries to](https://holyblackcat.github.io/blog/2025/12/01/visibility-inlines-hidden.html)

52. [Limiting visibility of symbols when linking shared libraries](https://stackoverflow.com/questions/435352/limiting-visibility-of-symbols-when-linking-shared-libraries)

53. [mlir::TypeID Class Reference - LLVM](https://mlir.llvm.org/doxygen/classmlir_1_1TypeID.html)

54. [[question] Mixing C and C++ code if -fwasm-exceptions enabled](https://github.com/emscripten-core/emscripten/issues/18500)

55. [Finding And Preventing Bugs In c++ - Volt Software](https://volt-software.nl/posts/finding-and-preventing-bugs-in-cpp/)

56. [sv-bugpoint: pinpoint minimal bug-inducing SystemVerilog code](https://antmicro.com/blog/2024/09/sv-bugpoint-for-improved-debugging-in-sv-tools)

57. [sv-bugpoint - antmicro - GitHub](https://github.com/antmicro/sv-bugpoint)

58. [CHIPS Alliance launches the SV Tools Project for open source](https://www.chipsalliance.org/news/sv-tools-project-launch/)

59. [An open source SystemVerilog Test Suite - Antmicro](https://antmicro.com/blog/2019/11/systemverilog-test-suite)

60. [ispras/sv-tests: Test suites on Verilog and SystemVerilog standards](https://github.com/ispras/sv-tests)

61. [Bridging Hardware and Software Verification Witnesses](https://vewit.sosy-lab.org/2023/slides/nian-ze.pdf)

62. [BTOR2-Based C Program Verification via Hardware Model Checking](https://arxiv.org/abs/2607.17622)

63. [Logical Equivalence Checking - CIRCT](https://circt.llvm.org/docs/Tools/circt-lec/)

64. [Update libmultiprocess subtree to add nonunix platform support and](https://mirror.b10c.me/bitcoin-bitcoin/36747/)

65. [Bitcoin Core libmultiprocess GitHub mirror - B10C](https://mirror.b10c.me/bitcoin-core-multiprocess/)

66. [panic in a no-unwind function leads to not dropping local variables](https://github.com/rust-lang/rust/issues/123231)

67. [Understand what really happens when calling a throwing function in](https://stackoverflow.com/questions/78192646/understand-what-really-happens-when-calling-a-throwing-function-in-a-noexcept-fu)

68. [[RFC] Asynchronous unwind tables attribute - LLVM Dev List Archives](https://discourse.llvm.org/t/rfc-asynchronous-unwind-tables-attribute/59282)

69. [Exception Handling - Oracle Help Center](https://docs.oracle.com/cd/E19957-01/806-3571/Exception_Handling.html)

70. [How to unwind stack like C setjmp/longjmp or C++ throw - help](https://users.rust-lang.org/t/how-to-unwind-stack-like-c-setjmp-longjmp-or-c-throw/59253)

71. [Reports, Errors, and Debugging | Learn SystemC](https://www.learn-systemc.com/tutorials/031-reports-errors-and-debugging)

72. [Advanced Error Reporting | Learn SystemC](https://www.learn-systemc.com/tutorials/088-advanced-error-reporting)

73. [z3 C++ API function push and check_error · Issue #226 - GitHub](https://github.com/Z3Prover/z3/issues/226)

74. [exception Class Reference - Z3](https://z3prover.github.io/api/html/classz3_1_1exception.html)

75. [z3/examples/c++/example.cpp at master · Z3Prover/z3 - GitHub](https://github.com/Z3Prover/z3/blob/master/examples/c++/example.cpp)

76. [C API - Z3](https://z3prover.github.io/api/html/group__capi.html)

77. [VERIFY_INTERFACE_HEADER](https://cmake.org/cmake/help/latest/prop_tgt/VERIFY_INTERFACE_HEADER_SETS.html)

78. [CMAKE_VERIFY_INTERFACE_](https://cmake.org/cmake/help/latest/variable/CMAKE_VERIFY_INTERFACE_HEADER_SETS.html)

79. [Verify and improve your targets with Modern CMake](https://cpp-aachen.github.io/archive/2024-04-10/2024_04_10_CMake_File_Sets.pdf)

80. [Use CMake Header File Sets · Issue #21 · bemanproject/exemplar](https://github.com/bemanproject/exemplar/issues/21)

81. [Lightning Talk: 2 New Nice CMake Features I Learned in... - daily.dev](https://daily.dev/posts/lightning-talk-2-new-nice-cmake-features-i-learned-in-2025---lieven-de-cock-gls9rtslb)

82. [Modern C++ — Claude Code skill - Trail of Bits](https://trailofbits.com/skills/modern-cpp/)

83. [verilator/docs/internals.rst at master - GitHub](https://github.com/verilator/verilator/blob/master/docs/internals.rst)

84. [Verilator Internals #1: Debug, Stages, AstNode, V3Graph - Veripool](https://veripool.org/papers/Verilator_Internals1_202010.pdf)

85. [verilator/internals.pod at master - GitHub](https://github.com/grg/verilator/blob/master/internals.pod)

86. [verilator/docs/guide/connecting.rst at master - GitHub](https://github.com/verilator/verilator/blob/master/docs/guide/connecting.rst)

87. [Writing an LLVM Pass](https://llvm.org/docs/WritingAnLLVMNewPMPass.html)

88. [[NPM] Resolve llvmGetPassPluginInfo to the plugin being loaded](https://reviews.llvm.org/D104916)

89. [include/llvm/Plugins/PassPlugin.h File Reference](https://llvm.org/doxygen/PassPlugin_8h.html)

90. [FlatBuffers Docs](https://flatbuffers.dev/)

91. [FlatBuffers: a memory efficient serialization library](https://opensource.googleblog.com/2014/06/flatbuffers-memory-efficient.html)

92. [Packages in editable mode — conan 2.34.0 documentation](https://docs.conan.io/2/tutorial/developing_packages/editable_packages.html)

93. [[question] CMake + Conan Monorepo · Issue #18312 - GitHub](https://github.com/conan-io/conan/issues/18312)

94. [Conan C++ Package Manager Tutorial with CMake - StudyPlan.dev](https://www.studyplan.dev/cmake/conan-package-manager)

95. [Is there an overhead to using std::variant? : r/cpp_questions - Reddit](https://www.reddit.com/r/cpp_questions/comments/emn6jv/is_there_an_overhead_to_using_stdvariant/)

96. [std::variant and std::visit: Type-Safe Tagged Unions | MSK Institute](https://www.mskinstitute.in/tutorials/cpp-for-advanced/std-variant-visit-type-safe-unions)

97. [agent-skills/salsa/SKILL.md at main - GitHub](https://github.com/joshuadavidthomas/agent-skills/blob/main/salsa/SKILL.md)

98. [The "red-green" algorithm - Salsa - GitHub Pages](https://salsa-rs.github.io/salsa/reference/algorithm.html)

99. [Durable Incrementality - rust-analyzer](https://rust-analyzer.github.io/blog/2023/07/24/durable-incrementality.html)

100. [Durability in salsa - Rust - Docs.rs](https://docs.rs/salsa/latest/salsa/struct.Durability.html)

101. [Salsa - Rust Compiler Development Guide](https://rustc-dev-guide.rust-lang.org/queries/salsa.html)

102. [Salsa Algorithm Explained - Medium](https://medium.com/@eliah.lakhin/salsa-algorithm-explained-c5d6df1dd291)

103. [Choosing the Right Interface for Your Application - Clang - LLVM](https://clang.llvm.org/docs/Tooling.html)

104. [Keeping preamble as AST · clangd clangd · Discussion #1240 · GitHub](https://github.com/clangd/clangd/discussions/1240)

105. [How to set up LLVM-style RTTI for your class hierarchy](https://llvm.org/docs/HowToSetUpLLVMStyleRTTI.html)

106. [Efficient Fail-Fast Dynamic Subtype Checking - Rohan Padhye](https://rohan.padhye.org/files/failfast-vmil19.pdf)

107. [C++ target - remove dynamic_cast slowness? · Issue #1535 - GitHub](https://github.com/antlr/antlr4/issues/1535)

108. [Bazel C++ rules(cc_liibrary): why can a target access headers of its](https://stackoverflow.com/questions/67184754/bazel-c-rulescc-liibrary-why-can-a-target-access-headers-of-its-dependency)

109. [D141553 [bazel] Enable layering_check for llvm and clang](https://reviews.llvm.org/D141553)

110. [pw_toolchain: Bazel build system integrations - Pigweed](https://pigweed.dev/pw_toolchain/bazel.html)

111. [C++ and Bazel - Bazel Documentation](https://bazel.build/docs/bazel-and-cpp)

112. [error handling](https://dwrensha.github.io/capnproto-rust/2014/04/06/error-handling.html)

113. [Cap'n Proto terminate called after throwing an instance of 'kj](https://stackoverflow.com/questions/31982420/capn-proto-terminate-called-after-throwing-an-instance-of-kjexceptionimpl)

114. [capnproto/kjdoc/tour.md at v2 - GitHub](https://github.com/capnproto/capnproto/blob/v2/kjdoc/tour.md)

115. [Cap'n Proto unaligned data error while trying to send&receive](https://stackoverflow.com/questions/75006774/capn-proto-unaligned-data-error-while-trying-to-sendreceive-serialized-object)

116. [Questa Visualizer Debug Environment - Siemens](https://www.siemens.com/en-us/products/ic/questa-one/debug-analysis/visualizer-debug/)

117. [Visualizer Debug Environment - Siemens Digital Industries Software](https://resources.sw.siemens.com/en-US/fact-sheet-visualizer-tm-debug-environment/)

118. [Questa Visualizer adds coverage analysis to the platform | Siemens](https://resources.sw.siemens.com/en-US/white-paper-questa-visualizer-adds-coverage-analysis-to-the-platform/)

119. [C++23's Deducing this: what it is, why it is, how to use it](https://devblogs.microsoft.com/cppblog/cpp23-deducing-this/)

120. [C++23: Syntactic Sugar with Deducing This -- Rainer Grimm](https://isocpp.org/blog/2023/08/cpp23-syntactic-sugar-with-deducing-this-rainer-grimm)

121. [C++23: What Is "Deducing This"? - GitHub Gist](https://gist.github.com/MangaD/a5c5d430f8ef0d791b5a4f6664da1b95)

122. [c++ 23 deducing this : r/cpp - Reddit](https://www.reddit.com/r/cpp/comments/yeekh1/c_23_deducing_this/)

123. [Using C++23 “Deducing This” to Implement Static Polymorphism](https://medium.com/@rogerbooth/using-c-23-deducing-this-to-implement-static-polymorphism-11dd72e124a4)

124. [Symbol Visibility Macros — libc++ 13.0 documentation](https://releases.llvm.org/13.0.1/projects/libcxx/docs/DesignDocs/VisibilityMacros.html)

125. [libc++ Documentation - IBM](https://www.ibm.com/docs/en/SSRZSMX_17.1.1/pdf/Standard_Library.pdf)

126. [libc++'s ABI Guarantees](https://libcxx.llvm.org/ABIGuarantees.html)

127. [llvm-project/libcxx/include/__config at master - GitHub](https://github.com/CTSRD-CHERI/llvm-project/blob/master/libcxx/include/__config)

128. [ABI: Now or Never : r/cpp - Reddit](https://www.reddit.com/r/cpp/comments/dnr2e1/abi_now_or_never/)

129. [Stability of the C++ ABI: Evolution of a Programming Language](https://www.oracle.com/technical-resources/articles/it-infrastructure/stable-cplusplus-abi.html)

130. [slang-uhdm - heyfey - GitHub](https://github.com/heyfey/slang-uhdm)

131. [Application of SVAN Static Analysis Tool on Open RTL Benchmarks](https://www.mathnet.ru/php/getFT.phtml?jrnid=tisp&amp;paperid=1047&amp;what=fullt)

132. [Tools | slang Documentation](https://sv-lang.com/tools.html)

133. [difuzz-rtl/README.md at sim - compsec-snu - GitHub](https://github.com/compsec-snu/difuzz-rtl/blob/sim/README.md)

134. [Enabling Confused Deputy Attacks on EDA Software with TransFuzz](https://www.usenix.org/system/files/usenixsecurity25-solt.pdf)

135. [flatbuffers.h - Android GoogleSource](https://android.googlesource.com/platform/system/chre/+/7a96fd255d8f87d8995ae30ca160153a99fb649a/external/flatbuffers/include/flatbuffers/flatbuffers.h)

136. [2.7. FlatBuffers](https://d3s.mff.cuni.cz/files/teaching/nswi080/lectures/notes/ch02s07.html)

137. [Persistence, façades and Roslyn's red-green trees](https://ericlippert.com/2012/06/08/red-green-trees/)

138. [How does the release version of Roslyn implement immutable trees?](https://stackoverflow.com/questions/25963328/how-does-the-release-version-of-roslyn-implement-immutable-trees)

139. [Inside the .NET Compiler Platform – Performance Considerations](https://www.dotnetcodegeeks.com/2015/05/inside-the-net-compiler-platform-performance-considerations-during-syntax-analysis-speakroslyn.html)

140. [Designing an Incremental Compiler for Ballerina: A 2020 ... - Medium](https://medium.com/@sameerajayasoma/designing-an-incremental-compiler-for-ballerina-a-2020-design-document-5cda136593d3)

141. [IEEE 1666-2023 SystemC Deep Dive](https://workspace.accellera.org/document/dl/12245)

142. [SystemC Reference Implementation - accellera-official - GitHub](https://github.com/accellera-official/systemc)

143. [GitHub - hudson-trading/slang-server: A SystemVerilog language](https://github.com/hudson-trading/slang-server)

144. [serenity/Documentation/Patterns.md at master · SerenityOS ... - GitHub](https://github.com/SerenityOS/serenity/blob/master/Documentation/Patterns.md)

145. [Using std::expected from C++23 - C++ Stories](https://www.cppstories.com/2024/expected-cpp23/)

146. [C++23 std::expected Tutorial: Modern Error Handling Guide (2026)](https://medium.com/towardsdev/cpp-23-std-expected-tutorial-modern-error-handling-guide-2026-9494ebb44e81)

147. [std::expected in C++23: A Better Way to Handle Errors | SoftwareCraft](https://softwarecraft.ch/cpp-std-expected/)

148. [C++23: A New Way of Error Handling with std::expected](https://www.modernescpp.com/index.php/c23-a-new-way-of-error-handling-with-stdexpected/)

149. [Using std::expected from C++23 : r/cpp - Reddit](https://www.reddit.com/r/cpp/comments/1ajgbpz/using_stdexpected_from_c23/)

150. [Generational arena vs. slotmap? · Issue #13 - GitHub](https://github.com/fitzgen/generational-arena/issues/13)

151. [Using uninitialized memory for fun and profit (2008) | Hacker News](https://news.ycombinator.com/item?id=37360314)

152. [FlatBuffers: Memory Efficient Serialization Library - GitHub](https://github.com/google/flatbuffers)

153. [sc_object, Names, and Hierarchy - Learn SystemC](https://www.learn-systemc.com/tutorials/089-sc-object-names-and-hierarchy)

154. [Deep Dive: sc_vector Internals and Dynamic Assembly](https://www.learn-systemc.com/tutorials/095-deep-dive-sc-vector-internals-and-dynamic-assembly)

155. [circt/docs/Dialects/Arc.md at main - GitHub](https://github.com/llvm/circt/blob/main/docs/Dialects/Arc.md)

156. [Formal Verification of Hardware using MLIR - Research Collection](https://www.research-collection.ethz.ch/bitstreams/32bae539-0d9d-4095-a2e0-855c04460c39/download)

157. Sources read but not used Your Compiler is Backdooring Your Model: Understanding and

158. [11958297 files 8600432 settings 8347444 us 5796345 in - Faculty](https://faculty.nps.edu/ncrowe/coursematerials/english_single_word_freqs.txt)

159. [File and Folder Management Overview | PDF | Adobe Flash - Scribd](https://www.scribd.com/document/953749663/English-Single-Word-Freqs)

160. [Pagliacii/AWESOME-STARS.md at main - GitHub](https://github.com/Pagliacii/Pagliacii/blob/main/AWESOME-STARS.md)

161. [Buttevant 1056 geniuses Panorama detectives](https://downey-n1.cs.northwestern.edu/downloads/OTyper_data/mix_data/word_list.txt)

162. ['firrtl' Dialect - CIRCT - LLVM](https://circt.llvm.org/docs/Dialects/FIRRTL/)

163. [FIRRTL Dialect Rationale - CIRCT](https://circt.llvm.org/docs/Dialects/FIRRTL/RationaleFIRRTL/)

164. [123 CIRCT firrtl Dialect – MLIR Reference Manual - Cameron Durbin](https://www.cameronfdurbin.com/mlir-reference-manual/chapters/circt-firrtl)

165. [Tiny Tapeout SKY 26a Datasheet - GitHub Pages](https://tinytapeout.github.io/tinytapeout-sky-26a/datasheet.pdf)

166. [PDF document - device.report](https://device.report/m/f252bfc091806cc73889cf53dfef7d08ad1a7376a312004bccf35896571bd6e7)

167. [How to Launch CAD Tools Supported by CMC](https://www.cmc.ca/launch-cad-tools/)

168. [AI for Provenance and Traceability](https://csrc.nist.gov/csrc/media/events/2026/sushi-nist/documents/ai%20for%20provenance%20and%20traceability_jeremy%20muldavin.pdf)

169. [Cadence Design Systems, Inc. (CDNS) Q2 2025 Earnings Call](https://seekingalpha.com/article/4805277-cadence-design-systems-inc-cdns-q2-2025-earnings-call-transcript)

170. [Automotive Market Dynamics and Cadence Solution Overview](https://ispd.cc/ispd2027/slides/2024/protected/15_3_slides_final.pdf)

171. [AI-Driven Hardware Verification](https://www.ieee-edps.com/archives/2026/c/0900shojaei.pdf)

172. [Full text of "2014-02-12 Bigwords" - Internet Archive](https://archive.org/stream/2014-02-12Bigwords/bigwords06q_djvu.txt)

173. [Files - slang Documentation](https://sv-lang.com/files.html)

174. [Classes - slang Documentation](https://sv-lang.com/annotated.html)

175. [ast::Statement class | slang Documentation](https://sv-lang.com/classslang_1_1ast_1_1_statement.html)

176. [Issues · chipsalliance/UHDM - GitHub](https://github.com/chipsalliance/UHDM/issues)

177. [[Engine] Dual RTX 5080 prompt-processing hang with Xid 175 GSP](https://github.com/Niko1221/Strata/issues/6992)

178. [Verilator - Veripool](https://www.veripool.org/ftp/verilator_doc.pdf)

179. [Visualizer™ Debug Environment User's Manual](https://www.microchip.com/content/dam/mchp/documents/FPGA/swdocs/questasim/siemens_vis_ur_2026_1.pdf)

180. [run_vtr_flow — Verilog-to-Routing 9.0.0-dev documentation](https://docs.verilogtorouting.org/en/latest/vtr/run_vtr_flow/)

181. [yosys/README.md at main · YosysHQ/yosys - GitHub](https://github.com/YosysHQ/yosys/blob/main/README.md)

182. [Yosys and slang: A match made in heaven - Hacker News](https://news.ycombinator.com/item?id=41471220)

183. [Yosys Open SYnthesis Suite :: About - YosysHQ](https://yosyshq.net/yosys/)

184. [Logic Primitive Transformations with Yosys Techmap - YosysHQ Blog](https://blog.yosyshq.com/p/logic-primitive-transformations-with-yosys-techmap/)

185. [Verification Integration in the SoC World - Synopsys](https://www.synopsys.com/content/dam/synopsys/company/publications/advanced-verification-bulletin/advanced-verification-bulletin-issue1.pdf)

186. [include/llvm/IR/PassManager.h Source File](https://llvm.org/doxygen/IR_2PassManager_8h_source.html)

187. [llvm-project/llvm/include/llvm/IR/PassManager.h at main - GitHub](https://github.com/llvm/llvm-project/blob/main/llvm/include/llvm/IR/PassManager.h)

188. [Writing your first LLVM Transformation Passes - Dead Code](https://dev.to/cppchedy/writing-your-first-llvm-transformation-passes-dead-code-elimination-and-constant-propagation-1anj)

189. [Porting Burst to the New LLVM Pass Manager - Neil Henning](https://www.neilhenning.dev/posts/llvm-new-pass-manager/)

190. [Using the New Pass Manager — LLVM 22.0.0git documentation](https://rocm.docs.amd.com/projects/llvm-project/en/latest/LLVM/llvm/html/NewPassManager.html)

191. [tutorial-llvm-pass/tutorial_hello.md at main - GitHub](https://github.com/10x-Engineers/tutorial-llvm-pass/blob/main/tutorial_hello.md)

192. [How to make a custom LLVM analysis for custom passes in the new](https://stackoverflow.com/questions/79575470/how-to-make-a-custom-llvm-analysis-for-custom-passes-in-the-new-pass-manager)

193. [Use CMake FetchContent instead of vcpkg · Issue #141 - GitHub](https://github.com/libtcod/libtcod/issues/141)

194. [API for dependency providers (find_package() and FetchContent)](https://gitlab.kitware.com/cmake/cmake/-/issues/22619)

195. [Battling transitive C++ dependencies with FetchContent - Medium](https://medium.com/@nerudaj/battling-transitive-c-dependencies-with-fetchcontent-3ee0300a7973)

196. [Best practices for dependency management in a nested library](https://discourse.cmake.org/t/best-practices-for-dependency-management-in-a-nested-library-superproject-setup-fetchcontent-vs-find-package/15127)

197. [Simple way/guideline to make library conan/vcpkg compatible? : r/cpp](https://www.reddit.com/r/cpp/comments/1i9s90e/simple_wayguideline_to_make_library_conanvcpkg/)

198. [vcpkg-cmake-config 2026-07-21](https://vcpkg.io/en/package/vcpkg-cmake-config.html)

199. [CMake, Dependencies, Superbuilds and Vcpkg](https://cryos.net/2024/02/cmake-dependencies-superbuilds-and-vcpkg/)

200. [RTTI, More Problems - Russell McClellan](https://www.russellmcc.com/posts/2013-08-03-rtti.html)

201. [llvm-project/mlir/include/mlir/Support/TypeID.h at main - GitHub](https://github.com/llvm/llvm-project/blob/main/mlir/include/mlir/Support/TypeID.h)

202. [LLVM Language Reference Manual](https://llvm.org/docs/LangRef.html)

203. [How do I find where an exception was thrown in C++? - Stack Overflow](https://stackoverflow.com/questions/2443135/how-do-i-find-where-an-exception-was-thrown-in-c)

204. [Low-level, high-perf languages with proper exception-based error](https://www.reddit.com/r/ProgrammingLanguages/comments/1asxlo1/lowlevel_highperf_languages_with_proper/)

205. [Contracts for C++](https://isocpp.org/files/papers/P2900R6.pdf)

206. [C++ and Assembly: The Ideal Boundary Between Software](https://simplifycpp.org/articles/a1000/cpp-and-assembly-the-ideal-boundary-between-software-architecture-and-machine-control/)

207. [IAR C/C++ Development Guide](https://wwwfiles.iar.com/arm/webic/doc/EWARM_DevelopmentGuide.ENU.pdf)

208. [systemc-2.3/src/sysc/utils/sc_report_handler.cpp at master ... - GitHub](https://github.com/systemc/systemc-2.3/blob/master/src/sysc/utils/sc_report_handler.cpp)

209. [Error and Message Report - Learn SystemC](https://www.learnsystemc.com/basic/report)

210. [IEEE Standard for SystemVerilog— Unified Hardware Design](https://0x04.net/~mwk/vstd/ieee-1800-2005.pdf)

211. [IEEE 1800-2023 - IEEE SA](https://standards.ieee.org/ieee/1800/7743/)

212. [SystemVerilog Assertions for Design Engineers and Verification](https://sutherland-hdl.com/training/systemverilog-assertions)

213. [IEEE Standard for SystemVerilog— Unified Hardware Design ... - MIT](https://rfsoc.mit.edu/6S965/_static/F24/documentation/1800-2017.pdf)

214. [SV Tests - SystemVerilog Report](https://chipsalliance.github.io/sv-tests-results/)

215. [ipc: make ipc::disconnectIncoming wait for in-progress calls to](https://mirror.b10c.me/bitcoin-bitcoin/35932/)

216. [Mixing C (structured) and C++ exceptions - Microsoft Learn](https://learn.microsoft.com/en-us/cpp/cpp/mixing-c-structured-and-cpp-exceptions?view=msvc-170)

217. [Throwing from a noexcept function should be a contract violation.](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2024/p3205r0.pdf)

218. [Exception Handling - Mono Project](https://www.mono-project.com/docs/advanced/runtime/docs/exception-handling/)

219. [Embedded c++ programmers, if you were starting a project ... - Reddit](https://www.reddit.com/r/cpp/comments/jz2o8w/embedded_c_programmers_if_you_were_starting_a/)

220. [IAR C/C++ Development Guide](https://wwwfiles.iar.com/arm/webic/doc/EWARM_DevelopmentGuide.ENU.pdf)

221. [How to use Z3 C++ API to prove a theory based on input parameter?](https://stackoverflow.com/questions/42930514/how-to-use-z3-c-api-to-prove-a-theory-based-on-input-parameter)

222. [Segmentation fault using the Z3 API with C++ - Stack Overflow](https://stackoverflow.com/questions/31562924/segmentation-fault-using-the-z3-api-with-c)

223. [Need help in using z3 API in a c++ program - Stack Overflow](https://stackoverflow.com/questions/17514923/need-help-in-using-z3-api-in-a-c-program)

224. [CMP0209 — CMake 4.5.0-rc3 Documentation](https://cmake.org/cmake/help/latest/policy/CMP0209.html)

225. [VERIFY_HEADER_SETS for PRIVATE header sets (#23448) - GitLab](https://gitlab.kitware.com/cmake/cmake/-/issues/23448)

226. [CMAKE_VERIFY_INTERFACE_](https://cmake.org/cmake/help/latest/variable/CMAKE_VERIFY_INTERFACE_HEADER_SETS.html)

227. [VERIFY_INTERFACE_HEADER](https://cmake.org/cmake/help/latest/prop_tgt/VERIFY_INTERFACE_HEADER_SETS.html)

228. [How to properly add include directories with CMake - Stack Overflow](https://stackoverflow.com/questions/13703647/how-to-properly-add-include-directories-with-cmake)

229. [Verilator Internals - Veripool](https://veripool.org/papers/verilator_philips_internals.pdf)

230. [Verilator 5.054 documentation](https://verilator.org/guide/latest/verilating.html)

231. [Analyze Verilator processes and ASTs with the astsee suite - Antmicro](https://antmicro.com/blog/2024/01/analyze-verilator-processes-and-asts)

232. [Writing Your First LLVM Plugin Pass: Counting Add Instructions](https://dev.to/cppchedy/writing-your-first-llvm-plugin-pass-add-instruction-counter-25ib)

233. [Learning LLVM (Part-1) - Writing a simple LLVM pass - sh4dy's blog](https://sh4dy.com/2024/06/29/learning_llvm_01/)

234. [llvm - How to automatically register and load modern Pass in Clang?](https://stackoverflow.com/questions/54447985/how-to-automatically-register-and-load-modern-pass-in-clang)

235. [Building Your First LLVM Optimization Pass - iead](https://iead.dev/posts/llvm_opt_plugin_i/)

236. [How to verify a flatbuffer using reflection based schema.](https://groups.google.com/g/flatbuffers/c/2idde6xZv70)

237. [How to Open FLATBUFFER Files (FlatBuffers Schema Definition)](https://www.youtube.com/watch?v=Dpt7Co94Nd0)

238. [Packages in editable mode — conan 1.66.0 documentation](https://docs.conan.io/1/developing_packages/editable_packages.html)

239. [[bug] Conan 2.0 editable packages with CMakeDeps #12587 - GitHub](https://github.com/conan-io/conan/issues/12587)

240. [I created a conan2+cmake template project for building plugins (C++](https://www.reddit.com/r/cpp/comments/1ae7no5/i_created_a_conan2cmake_template_project_for/)

241. [How to use Conan to manage your own CMake-based libraries](https://cfd.university/learn/automating-cfd-solver-and-library-compilation-using-cmake/how-to-use-conan-to-manage-your-own-cmake-based-libraries/)

242. [Best practice for using Conan 2 with Cmake and multiple profiles](https://stackoverflow.com/questions/79030297/best-practice-for-using-conan-2-with-cmake-and-multiple-profiles)

243. [Modern CMake with Conan 2.0 - Medium](https://medium.com/@fberndt87/modern-cmake-with-conan-2-0-11773697598a)

244. [Conan and CMake presets rollout - LibESys AI Workflows](https://esys-ai.org/superbuild/conan-cmake-rollout/)

245. [android-14.0.0_r35 to android-14.0.0_r50 AOSP changelog](https://mikeng.github.io/aosp.changelog.to/android-14.0.0_r35-to-android-14.0.0_r50.html)

246. [salsa - Rust - Docs.rs](https://docs.rs/salsa)

247. [Salsa overview - GitHub Pages](https://salsa-rs.github.io/salsa/overview.html)

248. [r/rust on Reddit: Come contribute to Salsa 2022! (A library for](https://www.reddit.com/r/rust/comments/wskent/come_contribute_to_salsa_2022_a_library_for/)

249. [salsa/FAQ.md at master - GitHub](https://github.com/salsa-rs/salsa/blob/master/FAQ.md)

250. [Developing a Clang Libtooling-Based Refactoring Tool for CUDA](https://www.scirp.net/journal/paperinformation?paperid=131492)

251. [Global code completion and architecture of clangd - LLVM.org](https://llvm.org/devmtg/2018-04/slides/Biryukov-Global%20code%20completion%20and%20architecture%20of%20clangd.pdf)

252. [Improving clangd document open time with preamble caching - LLVM](https://llvm.org/devmtg/2023-10/slides/lightning-talks/10-Improving%20clangd%20document%20open%20time%20with%20preamble%20caching.pdf)

253. [How to set up LLVM-style RTTI for your class hierarchy](https://llvm.org/docs/HowToSetUpLLVMStyleRTTI.html)

254. [Is llvm's dyn_cast still used as an alternative to dynamic_cast?](https://stackoverflow.com/questions/67465671/is-llvms-dyn-cast-still-used-as-an-alternative-to-dynamic-cast)

255. [RTTI in LLVM — LLVM-Study-Notes 0.1 documentation](https://llvm-study-notes.readthedocs.io/en/latest/important-and-useful-llvm-apis/RTTI-in-LLVM.html)

256. [是否仍然使用dynamic_cast的dyn_cast作为llvm的替代品？-腾讯云](https://developer.cloud.tencent.com/ask/sof/267760)

257. [LLVM12-学习手册-全- - 绝不原创的飞龙- 博客园](https://www.cnblogs.com/apachecn/p/19130930)

258. [llvm::Init Class Reference](https://llvm.org/doxygen/classllvm_1_1Init.html)

259. [Diff - 2c3e005^! - platform/external/llvm - Git at Google](https://android.googlesource.com/platform/external/llvm/+/2c3e005%5E%21/)

260. [C / C++ Rules - Bazel Documentation](https://bazel.build/reference/be/c-cpp)

261. [layering_check doesn't work without sandboxing #21592 - GitHub](https://github.com/bazelbuild/bazel/issues/21592)

262. [Correct usage patterns · capnproto capnproto · Discussion #1849](https://github.com/capnproto/capnproto/discussions/1849)

263. [Build with capnp 1.0 fails · Issue #323 · capnproto/pycapnp - GitHub](https://github.com/capnproto/pycapnp/issues/323)

264. [capnproto/c++/src/kj/exception.c++ at v2 - GitHub](https://github.com/capnproto/capnproto/blob/v2/c%2B%2B/src/kj/exception.c%2B%2B)

265. [Passing skip_copy=True fails with 'expected segmentCount < 512](https://github.com/capnproto/pycapnp/issues/161)

266. [capnproto 0.10.3 fails to compile with clang-16 and C++20 #1622](https://github.com/capnproto/capnproto/issues/1622)

267. [Unable to send capnp messages over ZMQ - c++ - Stack Overflow](https://stackoverflow.com/questions/38647671/unable-to-send-capnp-messages-over-zmq)

268. [C++23: Deducing This – MC++ BLOG - Modernes C++](https://www.modernescpp.com/index.php/c23-deducing-this/)

269. [Using CRTP pattern implement an inheritable visitor - Stack Overflow](https://stackoverflow.com/questions/79836199/using-crtp-pattern-implement-an-inheritable-visitor)

270. [102609 – [C++23] P0847R7 - Deducing this - GNU.org](https://gcc.gnu.org/PR102609)

271. [c++ - How to use C++23 deducing this with CRTP for managing](https://stackoverflow.com/questions/79563651/how-to-use-c23-deducing-this-with-crtp-for-managing-polymorphic-behavior-in-co)

272. [C++23: Deducing this | Sandor Dargo's Blog](https://www.sandordargo.com/blog/2022/02/16/deducing-this-cpp23)

273. [clang-r487747/include/c++/v1/__config - Android GoogleSource](https://android.googlesource.com/platform/prebuilts/clang/host/darwin-x86.git/+/2626ca9a35a86146a05e60a8b956b714f8ca9347/clang-r487747/include/c++/v1/__config)

274. [Veryl Simulator: Performance Comparison with Verilator](https://veryl-lang.org/blog/veryl-simulator-performance/)

275. [Simulating (Verilated-Model Runtime)](https://verilator.org/guide/latest/simulating.html)

276. [Veryl simulator: performance comparison with Verilator : r/FPGA](https://www.reddit.com/r/FPGA/comments/1to62f8/veryl_simulator_performance_comparison_with/)

277. [verilator vs Surelog - compare differences and reviews? - LibHunt](https://www.libhunt.com/compare-verilator-vs-Surelog)

278. [Verilator C++ and SystemVerilog Testbench - sistenix.com](https://sistenix.com/verilator_tb.html)

279. [Automated Testing, Verification and Repair of RTL Hardware Designs](https://www2.eecs.berkeley.edu/Pubs/TechRpts/2024/Archive/EECS-2024-157.pdf)

280. [DIFUZZRTL: Differential Fuzz Testing to Find CPU Bugs - YouTube](https://www.youtube.com/watch?v=f6kb5t7FU3g)

281. [FlatBuffers: Use in C++ - 8th Wall](http://8thwall.org/flatbuffers-fork/flatbuffers_guide_use_cpp.html)

282. [Schema - FlatBuffers](https://flatbuffers.dev/schema/)

283. [Red-Green Trees - Yaakov's Blog](https://blog.yaakov.online/red-green-trees/)

284. [MLIR, Nanopass, and Green-Red Trees: Compiler Ideas That Make](https://alnovis.io/blog/compiler-ideas-for-code-generation)

285. [An ATerms library that uses red-green trees. - GitHub](https://github.com/Virtlink/redgreen-aterms)

286. [Roslyn | Fabulous adventures in coding](https://ericlippert.com/category/csharp/roslyn/)

287. [Persistence, façades and Roslyn's red-green trees - Hacker News](https://news.ycombinator.com/item?id=29680692)

288. [Locating TODO comments with Roslyn - Productive Rage](https://www.productiverage.com/locating-todo-comments-with-roslyn)

289. [Using dynamic_cast with std::exception - c++ - Stack Overflow](https://stackoverflow.com/questions/57615170/using-dynamic-cast-with-stdexception)

290. [Slang Language Server: Accelerated, Reliable SystemVerilog](https://www.youtube.com/watch?v=MvuNXqOaLes)

291. [can slang be used as Systemverilog LSP? #849 - GitHub](https://github.com/MikePopoloski/slang/discussions/849)

292. [C++23 - std::expected, the superior way of returning a value or an error](https://andreasfertig.com/blog/2022/09/cpp23-stdexpected-the-superior-way-of-returning-a-value-or-an-error/)

293. [C++23 std::expected In a Nutshell | by Alwin Arrasyid | Dev Genius](https://blog.devgenius.io/c-23-std-expected-in-a-nutshell-e8549479804c)

294. [The Definitive Guide to std::expected in C++ -- John Farrier](https://isocpp.org/blog/2024/10/the-definitive-guide-to-stdexpected-in-cpp)

295. [Five Issues with std::expected and How to Fix Them - Vitaly Fanaskov](https://www.youtube.com/watch?v=eRi8q1FjEoY)

296. [How to manage millions of game objects with a Slot Map / Object](https://stackoverflow.com/questions/38356323/how-to-manage-millions-of-game-objects-with-a-slot-map-object-pool-pattern-in)

297. [Data Oriented architectures other than ECS? : r/rust_gamedev - Reddit](https://www.reddit.com/r/rust_gamedev/comments/159zfye/data_oriented_architectures_other_than_ecs/)

298. [C++Now 2017: Allan Deutsch “The Slot Map Data Structure - YouTube](https://www.youtube.com/watch?v=SHaAR7XPtNU)

299. [Building - FlatBuffers Docs](https://flatbuffers.dev/building/)

300. [CMake package should expose a single canonical flatbuffers - GitHub](https://github.com/google/flatbuffers/issues/9206)

301. [flatbuffers/CMake/FindFlatBuffers.cmake at master - GitHub](https://github.com/google/flatbuffers/blob/master/CMake/FindFlatBuffers.cmake)

302. [flatbuffers/CMake/flatbuffers.pc.in at master · google/flatbuffers · GitHub](https://github.com/google/flatbuffers/blob/master/CMake/flatbuffers.pc.in)

303. [Is the build_flatbuffers cmake function expected to work? · Issue #5548](https://github.com/google/flatbuffers/issues/5548)

304. [Issue trying to compile flat buffers - Ubuntu 18.04 CMAKE version](https://github.com/google/flatbuffers/issues/7302)

305. [Cmake error · Issue #8889 · google/flatbuffers - GitHub](https://github.com/google/flatbuffers/issues/8889)

306. [Version.cmake - google/flatbuffers - GitHub](https://github.com/google/flatbuffers/blob/master/CMake/Version.cmake)

307. [flatbuffers/CMake/BuildFlatBuffers.cmake at master - GitHub](https://github.com/google/flatbuffers/blob/master/CMake/BuildFlatBuffers.cmake)

308. [SystemC: sc_core::sc_port_base Class Reference](https://eda-playground.readthedocs.io/en/latest/_static/systemc-2.3.1/sysc/a00143.html)

309. [SystemC: sc_core::sc_object Class Reference](https://eda-playground.readthedocs.io/en/latest/_static/systemc-2.3.1/sysc/a00125.html)

310. [Standard SystemC AMS extensions 2.0 Language Reference Manual](https://www.accellera.org/images/downloads/standards/systemc/SystemC_AMS_2_0_LRM.pdf)

311. [Improving the Usability and Performance of Tracing in SystemC](https://workspace.accellera.org/document/dl/10954)

312. [SystemC: sysc/communication/sc_port.h Source File - CECS](https://cecs.uci.edu/~doemer/risc/v062/html_oopsc/a00314_source.html)

313. [SystemC Synthesis Workgroup Update](https://workspace.accellera.org/document/dl/12714)

314. [SystemC Synthesizable Subset Version 1.4.7 - Accellera](https://www.accellera.org/images/downloads/standards/systemc/SystemC_Synthesis_Subset_1_4_7.pdf)

315. [The Definitive Guide to SystemC](https://newport.eecs.uci.edu/~doemer/f19_ecps203/DAC15_SystemC_Training.pdf)

316. [RFC: upstreaming CIRCT's Verif and SMT dialects - LLVM Discourse](https://discourse.llvm.org/t/rfc-upstreaming-circts-verif-and-smt-dialects/85299/20)
