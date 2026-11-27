//! `svlang` front-end adapter: lowers IEEE 1800-2023 SystemVerilog into [`SimDesign`].
//!
//! # Architectural Boundary
//!
//! **This is the ONLY module in `svrun` permitted to import `svlang`.**
//! Every downstream module (`value`, `ir`, `partition`, `backend`, `scheduler`,
//! `trace`, `debug`, `session`) operates solely on `svrun`'s own IR types.

use std::collections::BTreeMap;
use std::path::PathBuf;

use svlang::semantic::expr::{
    enclosing_package, extract_subroutine_formals, map_bit_offset, parse_arg_list_slots,
    resolve_call_arg_map, subroutine_decl_name,
};
use svlang::syntax::{parse_source, Child, TokenKind};
use svlang::{
    BinaryOp, BitState, CVal, Compilation, Driver, ElabItem, ElabItemKind, ElaboratedDesign,
    ExprArena, ExprBinder, ExprId, ExprKind, InstanceId, Loc, LocalBinding, LocalId, Locator,
    NodeId, PortDir, RtlType, Severity, Symbol, SymbolId, SymbolKind, SyntaxKind, Tree, UnaryOp,
};

use crate::error::{SimError, SimResult};
use crate::ir::{
    ArrayDecl, ArrayId, CallArg, CaseKind, DisplayKind, EdgeKind, ExecDomain, FormatArg, LhsTarget,
    LocalSlot, ParamDir, ProcessDecl, ProcessId, ProcessKind, ScopeId, ScopeInfo, SensitivityItem,
    SignalDecl, SignalId, SimBinaryOp, SimDesign, SimExpr, SimUnaryOp, SourceLoc, Stmt, StmtId,
    StmtMeta, SubroutineDecl, SubroutineId, SubroutineParam,
};
use crate::value::{Bit4, Logic4, NetKind};

/// Source inputs handed to the `svlang` front end.
#[derive(Clone, Debug, Default)]
pub struct FrontendInputs {
    /// Filesystem `.sv`/`.v` source files.
    pub files: Vec<PathBuf>,
    /// In-memory `(virtual_name, source_text)` buffers.
    pub sources: Vec<(String, String)>,
    /// Simulator CLI/filelist arguments (`-f`, `-F`, `+incdir+`, `+define+`, `-G`, ...).
    pub args: Vec<String>,
    /// Explicit include directories.
    pub include_dirs: Vec<PathBuf>,
    /// Preprocessor macro defines `(name, optional_value)`.
    pub defines: Vec<(String, Option<String>)>,
    /// Explicit top-level module names.
    pub tops: Vec<String>,
    /// Parameter overrides `(name, value_expr)`.
    pub params: Vec<(String, String)>,
    /// Whether to compile all files as a single `$unit` compilation unit.
    pub single_unit: bool,
}

/// Compiles SystemVerilog inputs with `svlang` and lowers the elaborated design into [`SimDesign`].
pub fn compile_to_ir(inputs: &FrontendInputs) -> SimResult<SimDesign> {
    let mut driver = Driver::new().single_unit(inputs.single_unit);
    if !inputs.args.is_empty() {
        driver
            .add_args(&inputs.args)
            .map_err(|e| SimError::Compile(vec![e.to_string()]))?;
    }
    for dir in &inputs.include_dirs {
        driver = driver.include_dir(dir);
    }
    for (name, val) in &inputs.defines {
        driver = driver.define(name, val.clone());
    }
    for top in &inputs.tops {
        driver = driver.top(top);
    }
    for (k, v) in &inputs.params {
        driver = driver.param(k, v);
    }
    for file in &inputs.files {
        driver = driver.add_file(file);
    }
    for (name, text) in &inputs.sources {
        driver = driver.add_source(name, text);
    }

    let comp = driver
        .compile()
        .map_err(|e| SimError::Compile(vec![e.to_string()]))?;
    lower_compilation(&comp)
}

/// Lowers an already-built `svlang::Compilation` into [`SimDesign`].
fn lower_compilation(comp: &Compilation) -> SimResult<SimDesign> {
    let (diags, elab) = comp.check();
    let errors: Vec<String> = diags
        .into_iter()
        .filter(|d| d.severity == Severity::Error)
        .map(|d| d.to_string())
        .collect();
    if !errors.is_empty() {
        return Err(SimError::Compile(errors));
    }
    if elab.design.tops.is_empty() {
        return Err(SimError::Elaborate(
            "no top module found to simulate".to_string(),
        ));
    }

    let mut lowerer = IrLowerer::new(comp.trees(), &elab.design);
    lowerer.lower_all()?;
    Ok(lowerer.finish())
}

struct IrLowerer<'a> {
    trees: &'a [Tree],
    elab: &'a ElaboratedDesign,
    locator: Locator,
    parents: Vec<Vec<u32>>,
    design: SimDesign,
    inst_to_scope: BTreeMap<InstanceId, ScopeId>,
    sym_to_signal: BTreeMap<SymbolId, SignalId>,
    sym_to_array: BTreeMap<SymbolId, ArrayId>,
    net_alias_segments: BTreeMap<SymbolId, Vec<(SignalId, u32, u32)>>,
    sub_cache: BTreeMap<(Option<InstanceId>, String, usize, u32), SubroutineId>,
    next_local_slot: u32,
    local_widths: Vec<u32>,
}

#[derive(Clone, Copy, Debug)]
struct PackedSymMeta {
    width: u32,
    signed: bool,
    four_state: bool,
    is_net: bool,
    net_kind: Option<NetKind>,
    is_input_port: bool,
    is_port: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct RawNetSeg {
    sym: SymbolId,
    lo: u32,
    width: u32,
}

#[derive(Clone, Debug)]
struct SliceAliasEdge {
    lhs_sym: SymbolId,
    lhs_lo: u32,
    lhs_w: u32,
    rhs_segs: Vec<RawNetSeg>,
    whole_replace: bool,
}

struct UnionFind {
    parent: Vec<usize>,
}

impl UnionFind {
    fn new(n: usize) -> Self {
        Self {
            parent: (0..n).collect(),
        }
    }

    fn find(&mut self, mut x: usize) -> usize {
        while self.parent[x] != x {
            let p = self.parent[x];
            self.parent[x] = self.parent[p];
            x = p;
        }
        x
    }

    fn union(&mut self, a: usize, b: usize) {
        let ra = self.find(a);
        let rb = self.find(b);
        if ra != rb {
            self.parent[rb] = ra;
        }
    }
}

struct SubLoweringCtx {
    is_automatic: bool,
    ret_ty: Option<RtlType>,
    static_locals: Vec<(LocalSlot, u32, bool, bool)>,
}

impl<'a> IrLowerer<'a> {
    fn new(trees: &'a [Tree], elab: &'a ElaboratedDesign) -> Self {
        let top = elab
            .tops
            .first()
            .and_then(|id| elab.instances.get(id.0 as usize))
            .map(|inst| inst.definition.clone())
            .unwrap_or_default();
        let parents = trees
            .iter()
            .map(|t| {
                let mut parent = vec![u32::MAX; t.nodes.len()];
                for n in t.preorder() {
                    for c in t.children(n) {
                        parent[c.0 as usize] = n.0;
                    }
                }
                parent
            })
            .collect();
        let initial_files = if elab.files.is_empty() {
            vec![String::new()]
        } else {
            elab.files.clone()
        };
        Self {
            trees,
            elab,
            locator: Locator::new(initial_files),
            parents,
            design: SimDesign {
                top,
                ..SimDesign::default()
            },
            inst_to_scope: BTreeMap::new(),
            sym_to_signal: BTreeMap::new(),
            sym_to_array: BTreeMap::new(),
            net_alias_segments: BTreeMap::new(),
            sub_cache: BTreeMap::new(),
            next_local_slot: 0,
            local_widths: Vec::new(),
        }
    }

    fn finish(mut self) -> SimDesign {
        self.design.files = self.locator.into_files();
        self.design
    }

    const fn loc_to_source_loc(loc: Loc) -> SourceLoc {
        SourceLoc {
            file: loc.file,
            line: loc.line,
            column: loc.column,
            expansion: loc.expansion,
        }
    }

    fn node_loc(&mut self, tree_idx: usize, node: NodeId) -> SourceLoc {
        let Some(tree) = self.trees.get(tree_idx) else {
            return SourceLoc::UNKNOWN;
        };
        let Some((first_tok, _)) = tree.token_bounds(node) else {
            return SourceLoc::UNKNOWN;
        };
        Self::loc_to_source_loc(self.locator.loc(tree_idx, tree, first_tok))
    }

    fn alloc_stmt(&mut self, loc: SourceLoc, summary: String) -> StmtId {
        let id = StmtId(self.design.stmt_table.len() as u32);
        self.design.stmt_table.push(StmtMeta { id, loc, summary });
        id
    }

    fn wrap_stmt(&mut self, loc: SourceLoc, summary: String, stmt: Stmt) -> Stmt {
        if stmt == Stmt::Noop || matches!(stmt, Stmt::Meta { .. }) {
            return stmt;
        }
        let id = self.alloc_stmt(loc, summary);
        Stmt::Meta {
            id,
            inner: Box::new(stmt),
        }
    }

    fn alloc_local_slot(&mut self, width: u32, four_state: bool) -> LocalSlot {
        let slot = LocalSlot(self.next_local_slot);
        self.next_local_slot += 1;
        let idx = slot.0 as usize;
        if self.design.local_four_state.len() <= idx {
            self.design.local_four_state.resize(idx + 1, true);
        }
        self.design.local_four_state[idx] = four_state;
        if self.local_widths.len() <= idx {
            self.local_widths.resize(idx + 1, 32);
        }
        self.local_widths[idx] = width.max(1);
        slot
    }

    fn lower_all(&mut self) -> SimResult<()> {
        // Pass 1A: allocate scopes, validate net kinds, and allocate unpacked arrays.
        for inst in &self.elab.instances {
            let scope_id = ScopeId(self.design.scopes.len() as u32);
            self.inst_to_scope.insert(inst.id, scope_id);
            self.design
                .scope_locs
                .push(Self::loc_to_source_loc(inst.loc));
            self.design.scopes.push(ScopeInfo {
                id: scope_id,
                name: inst.name.clone(),
                full_path: inst.path.clone(),
                module: inst.definition.clone(),
                parent: None,
                children: Vec::new(),
                signals: Vec::new(),
            });
        }
        for inst in &self.elab.instances {
            let scope_id = self.inst_to_scope[&inst.id];
            if let Some(parent_inst) = inst.parent {
                if let Some(&parent_scope) = self.inst_to_scope.get(&parent_inst) {
                    self.design.scopes[scope_id.0 as usize].parent = Some(parent_scope);
                    self.design.scopes[parent_scope.0 as usize]
                        .children
                        .push(scope_id);
                }
            }
        }

        let mut inst_depths = vec![0u32; self.elab.instances.len()];
        for inst in &self.elab.instances {
            let mut d = 0u32;
            let mut cur = inst.parent;
            while let Some(pid) = cur {
                d += 1;
                cur = self
                    .elab
                    .instances
                    .get(pid.0 as usize)
                    .and_then(|p| p.parent);
            }
            inst_depths[inst.id.0 as usize] = d;
        }

        let mut sym_meta: Vec<Option<PackedSymMeta>> = vec![None; self.elab.symbols.len()];
        for sym in &self.elab.symbols {
            if matches!(sym.kind, SymbolKind::Param { .. } | SymbolKind::Genvar) {
                continue;
            }
            let Some(&scope_id) = self.inst_to_scope.get(&sym.instance) else {
                continue;
            };
            if let RtlType::UnpackedArray { elem, dims } = &sym.ty {
                if dims.is_empty() {
                    continue;
                }
                if matches!(
                    sym.kind,
                    SymbolKind::Net { .. } | SymbolKind::Port { is_net: true, .. }
                ) {
                    return Err(SimError::UnsupportedConstruct(format!(
                        "unpacked net array '{}' is not supported",
                        sym.full_path
                    )));
                }
                if let SymbolKind::Port { dir, .. } = sym.kind {
                    if matches!(dir, PortDir::Inout | PortDir::Ref) {
                        return Err(SimError::UnsupportedConstruct(format!(
                            "{} unpacked array port '{}' is not supported",
                            dir.as_str(),
                            sym.full_path
                        )));
                    }
                }
                let Some((elem_width, signed, four_state)) = elem.integral_shape() else {
                    return Err(SimError::UnsupportedConstruct(format!(
                        "unpacked array '{}' has non-packed element type",
                        sym.full_path
                    )));
                };
                let arr_id = ArrayId(self.design.arrays.len() as u32);
                self.sym_to_array.insert(sym.id, arr_id);
                self.design
                    .array_by_path
                    .insert(sym.full_path.clone(), arr_id);
                self.design
                    .array_locs
                    .push(Self::loc_to_source_loc(sym.loc));
                self.design.arrays.push(ArrayDecl {
                    id: arr_id,
                    name: sym.rel_path.clone(),
                    full_path: sym.full_path.clone(),
                    scope: scope_id,
                    dims: dims.clone(),
                    elem_width,
                    signed,
                    four_state,
                });
                continue;
            }

            let Some((width, signed, four_state)) = sym.ty.integral_shape() else {
                continue;
            };
            let (is_net, net_kind) = self.resolve_net_kind(sym)?;
            let is_input_port = matches!(
                sym.kind,
                SymbolKind::Port {
                    dir: PortDir::Input,
                    ..
                }
            );
            let is_port = matches!(sym.kind, SymbolKind::Port { .. });
            sym_meta[sym.id.0 as usize] = Some(PackedSymMeta {
                width,
                signed,
                four_state,
                is_net,
                net_kind,
                is_input_port,
                is_port,
            });
        }

        // Pass 1B: Union-Find collapsing across whole-net `inout` port connections and `NetAlias`,
        // plus collecting slice/concat net aliases.
        let sym_count = self.elab.symbols.len();
        let mut uf = UnionFind::new(sym_count);
        let mut slice_edges: Vec<SliceAliasEdge> = Vec::new();

        for inst in &self.elab.instances {
            let Some(parent_id) = inst.parent else {
                continue;
            };
            for (port_idx, &formal_sym_id) in inst.ports.iter().enumerate() {
                let formal_sym = &self.elab.symbols[formal_sym_id.0 as usize];
                let SymbolKind::Port {
                    dir: PortDir::Inout,
                    ..
                } = formal_sym.kind
                else {
                    continue;
                };
                let Some(formal_meta) = sym_meta[formal_sym_id.0 as usize] else {
                    continue;
                };
                let Some(conn) = find_port_conn(&inst.port_conns, &formal_sym.name, port_idx)
                else {
                    continue;
                };

                if let Some((ti, en)) = conn.expr {
                    let mut arena = ExprArena::new();
                    let mut binder = ExprBinder::new(
                        self.trees,
                        self.elab,
                        parent_id,
                        &conn.scope_prefix,
                        &conn.gen_consts,
                        &mut arena,
                    );
                    let Some(eid) = binder.bind_self(ti, en) else {
                        let msg = binder
                            .diags
                            .into_iter()
                            .map(|d| d.message)
                            .collect::<Vec<_>>()
                            .join("; ");
                        return Err(SimError::UnsupportedConstruct(format!(
                            "failed to bind inout port '{}.{}': {msg}",
                            inst.path, formal_sym.name
                        )));
                    };
                    let segs = extract_net_expr_segments(&arena, eid, self.elab, &sym_meta)?;
                    let total_w: u32 = segs.iter().map(|s| s.width).sum();
                    if total_w != formal_meta.width {
                        return Err(SimError::UnsupportedConstruct(format!(
                            "inout port '{}.{}' width {} does not match actual width {}",
                            inst.path, formal_sym.name, formal_meta.width, total_w
                        )));
                    }
                    if segs.len() == 1
                        && segs[0].lo == 0
                        && sym_meta[segs[0].sym.0 as usize].is_some_and(|m| m.width == total_w)
                    {
                        uf.union(segs[0].sym.0 as usize, formal_sym_id.0 as usize);
                    } else {
                        slice_edges.push(SliceAliasEdge {
                            lhs_sym: formal_sym_id,
                            lhs_lo: 0,
                            lhs_w: formal_meta.width,
                            rhs_segs: segs,
                            whole_replace: true,
                        });
                    }
                } else if conn.implicit_named || conn.wildcard {
                    if let Some(psym) = self.elab.instances[parent_id.0 as usize]
                        .resolve_lexical(&conn.scope_prefix, &formal_sym.name)
                    {
                        let Some(pmeta) = sym_meta[psym.0 as usize] else {
                            return Err(SimError::UnsupportedConstruct(format!(
                                "inout port '{}.{}' actual '{}' is not a packed net",
                                inst.path,
                                formal_sym.name,
                                self.elab.symbols[psym.0 as usize].full_path
                            )));
                        };
                        if !pmeta.is_net {
                            return Err(SimError::UnsupportedConstruct(format!(
                                "inout port '{}.{}' actual '{}' must be a net",
                                inst.path,
                                formal_sym.name,
                                self.elab.symbols[psym.0 as usize].full_path
                            )));
                        }
                        if pmeta.width != formal_meta.width {
                            return Err(SimError::UnsupportedConstruct(format!(
                                "inout port '{}.{}' width {} does not match actual width {}",
                                inst.path, formal_sym.name, formal_meta.width, pmeta.width
                            )));
                        }
                        uf.union(psym.0 as usize, formal_sym_id.0 as usize);
                    } else if conn.implicit_named {
                        return Err(SimError::Elaborate(format!(
                            "undeclared identifier '{}' in implicit inout connection '{}.{}'",
                            formal_sym.name, inst.path, formal_sym.name
                        )));
                    }
                }
            }
        }

        // Collect `ElabItemKind::NetAlias` (`alias a = b;` / `alias a = b = c;`).
        for inst in &self.elab.instances {
            for item in &inst.items {
                if item.kind != ElabItemKind::NetAlias {
                    continue;
                }
                let tree = &self.trees[item.tree];
                let terms: Vec<NodeId> = tree
                    .children(item.node)
                    .filter(|&c| tree.kind(c) != SyntaxKind::Attribute)
                    .collect();
                if terms.len() < 2 {
                    return Err(SimError::Elaborate(
                        "malformed 'alias' statement".to_string(),
                    ));
                }
                let mut term_segs: Vec<(Vec<RawNetSeg>, u32)> = Vec::with_capacity(terms.len());
                for &tn in &terms {
                    let mut arena = ExprArena::new();
                    let mut binder = ExprBinder::new(
                        self.trees,
                        self.elab,
                        inst.id,
                        &item.scope_prefix,
                        &item.gen_consts,
                        &mut arena,
                    );
                    let Some(eid) = binder.bind_self(item.tree, tn) else {
                        let msg = binder
                            .diags
                            .into_iter()
                            .map(|d| d.message)
                            .collect::<Vec<_>>()
                            .join("; ");
                        return Err(SimError::UnsupportedConstruct(format!(
                            "failed to bind 'alias' operand: {msg}"
                        )));
                    };
                    let segs = extract_net_expr_segments(&arena, eid, self.elab, &sym_meta)?;
                    let w: u32 = segs.iter().map(|s| s.width).sum();
                    if w == 0 {
                        return Err(SimError::Elaborate(
                            "'alias' net operand must have non-zero width".to_string(),
                        ));
                    }
                    term_segs.push((segs, w));
                }
                let base_w = term_segs[0].1;
                for (k, (segs_k, w_k)) in term_segs.iter().enumerate().skip(1) {
                    if *w_k != base_w {
                        return Err(SimError::Elaborate(format!(
                            "'alias' nets must have equal width (got {base_w} and {w_k})"
                        )));
                    }
                    let segs_0 = &term_segs[0].0;
                    let is_whole = |segs: &[RawNetSeg]| -> Option<SymbolId> {
                        if segs.len() == 1
                            && segs[0].lo == 0
                            && sym_meta[segs[0].sym.0 as usize].is_some_and(|m| m.width == base_w)
                        {
                            Some(segs[0].sym)
                        } else {
                            None
                        }
                    };
                    match (is_whole(segs_0), is_whole(segs_k)) {
                        (Some(s0), Some(sk)) => {
                            uf.union(s0.0 as usize, sk.0 as usize);
                        }
                        (Some(s0), None) => {
                            if segs_k.len() > 1
                                && segs_k.iter().all(|seg| {
                                    seg.lo == 0
                                        && sym_meta[seg.sym.0 as usize]
                                            .is_some_and(|m| m.width == seg.width)
                                })
                            {
                                // `alias big = {hi, lo}` -> alias each part to slice of `big`
                                let mut bit_top = base_w;
                                for seg in segs_k {
                                    bit_top -= seg.width;
                                    slice_edges.push(SliceAliasEdge {
                                        lhs_sym: seg.sym,
                                        lhs_lo: 0,
                                        lhs_w: seg.width,
                                        rhs_segs: vec![RawNetSeg {
                                            sym: s0,
                                            lo: bit_top,
                                            width: seg.width,
                                        }],
                                        whole_replace: true,
                                    });
                                }
                            } else {
                                slice_edges.push(SliceAliasEdge {
                                    lhs_sym: s0,
                                    lhs_lo: 0,
                                    lhs_w: base_w,
                                    rhs_segs: segs_k.clone(),
                                    whole_replace: true,
                                });
                            }
                        }
                        (None, Some(sk)) => {
                            if segs_0.len() > 1
                                && segs_0.iter().all(|seg| {
                                    seg.lo == 0
                                        && sym_meta[seg.sym.0 as usize]
                                            .is_some_and(|m| m.width == seg.width)
                                })
                            {
                                let mut bit_top = base_w;
                                for seg in segs_0 {
                                    bit_top -= seg.width;
                                    slice_edges.push(SliceAliasEdge {
                                        lhs_sym: seg.sym,
                                        lhs_lo: 0,
                                        lhs_w: seg.width,
                                        rhs_segs: vec![RawNetSeg {
                                            sym: sk,
                                            lo: bit_top,
                                            width: seg.width,
                                        }],
                                        whole_replace: true,
                                    });
                                }
                            } else {
                                slice_edges.push(SliceAliasEdge {
                                    lhs_sym: sk,
                                    lhs_lo: 0,
                                    lhs_w: base_w,
                                    rhs_segs: segs_0.clone(),
                                    whole_replace: true,
                                });
                            }
                        }
                        (None, None) => {
                            // Align MSB-to-LSB segments between `segs_0` and `segs_k`.
                            align_slice_alias_segs(segs_0, segs_k, &mut slice_edges, k == 1);
                        }
                    }
                }
            }
        }

        // Compute canonical representative and merged NetKind per Union-Find equivalence class.
        let mut class_members: BTreeMap<usize, Vec<SymbolId>> = BTreeMap::new();
        for (idx, meta_opt) in sym_meta.iter().enumerate() {
            if meta_opt.is_some() {
                let root = uf.find(idx);
                class_members
                    .entry(root)
                    .or_default()
                    .push(SymbolId(idx as u32));
            }
        }

        let mut canon_root_for_sym: Vec<Option<SymbolId>> = vec![None; sym_count];
        let mut canon_net_kind: BTreeMap<SymbolId, Option<NetKind>> = BTreeMap::new();
        let mut canon_members: BTreeMap<SymbolId, Vec<SymbolId>> = BTreeMap::new();

        for members in class_members.values() {
            let mut best_sym = members[0];
            let mut best_key = (
                inst_depths[self.elab.symbols[best_sym.0 as usize].instance.0 as usize],
                u8::from(sym_meta[best_sym.0 as usize].is_some_and(|m| m.is_port)),
                best_sym.0,
            );
            let mut merged_nk: Option<NetKind> = None;
            for &sid in members {
                let sym = &self.elab.symbols[sid.0 as usize];
                let meta = sym_meta[sid.0 as usize];
                let key = (
                    inst_depths[sym.instance.0 as usize],
                    u8::from(meta.is_some_and(|m| m.is_port)),
                    sid.0,
                );
                if key < best_key {
                    best_key = key;
                    best_sym = sid;
                }
                if let Some(nk) = meta.and_then(|m| m.net_kind) {
                    merged_nk = Some(match merged_nk {
                        None => nk,
                        Some(prev) => merge_net_kind(prev, nk, &sym.full_path)?,
                    });
                }
            }
            for &sid in members {
                canon_root_for_sym[sid.0 as usize] = Some(best_sym);
            }
            canon_net_kind.insert(best_sym, merged_nk);
            canon_members.insert(best_sym, members.clone());
        }

        // Rewrite `slice_edges` to canonical UF roots and identify wholly-aliased roots.
        let mut normalized_edges: Vec<SliceAliasEdge> = Vec::new();
        let mut wholly_aliased_roots: BTreeMap<SymbolId, Vec<RawNetSeg>> = BTreeMap::new();
        for edge in slice_edges {
            let Some(lhs_canon) = canon_root_for_sym[edge.lhs_sym.0 as usize] else {
                continue;
            };
            let rhs_canon: Vec<RawNetSeg> = edge
                .rhs_segs
                .into_iter()
                .map(|seg| RawNetSeg {
                    sym: canon_root_for_sym[seg.sym.0 as usize].unwrap_or(seg.sym),
                    lo: seg.lo,
                    width: seg.width,
                })
                .collect();
            if edge.whole_replace {
                if let Some(prev_rhs) = wholly_aliased_roots.get(&lhs_canon).cloned() {
                    align_slice_alias_segs(&prev_rhs, &rhs_canon, &mut normalized_edges, true);
                } else {
                    wholly_aliased_roots.insert(lhs_canon, rhs_canon);
                }
            } else {
                normalized_edges.push(SliceAliasEdge {
                    lhs_sym: lhs_canon,
                    lhs_lo: edge.lhs_lo,
                    lhs_w: edge.lhs_w,
                    rhs_segs: rhs_canon,
                    whole_replace: false,
                });
            }
        }

        // Check self-overlapping partial alias edges.
        for edge in &normalized_edges {
            let mut rhs_cursor = edge.lhs_w;
            for seg in &edge.rhs_segs {
                rhs_cursor -= seg.width;
                if seg.sym == edge.lhs_sym {
                    let a_lo = edge.lhs_lo + rhs_cursor;
                    let a_hi = a_lo + seg.width - 1;
                    let b_lo = seg.lo;
                    let b_hi = b_lo + seg.width - 1;
                    if a_lo <= b_hi && b_lo <= a_hi && a_lo != b_lo {
                        return Err(SimError::UnsupportedConstruct(format!(
                            "self-overlapping 'alias' on '{}' is not supported",
                            self.elab.symbols[edge.lhs_sym.0 as usize].full_path
                        )));
                    }
                }
            }
        }

        // Pass 1C: allocate one SignalDecl per non-wholly-aliased canonical UF root.
        let mut root_to_sig: BTreeMap<SymbolId, SignalId> = BTreeMap::new();
        for (&root_sym_id, members) in &canon_members {
            if wholly_aliased_roots.contains_key(&root_sym_id) {
                continue;
            }
            let sym = &self.elab.symbols[root_sym_id.0 as usize];
            let Some(meta) = sym_meta[root_sym_id.0 as usize] else {
                continue;
            };
            let Some(&scope_id) = self.inst_to_scope.get(&sym.instance) else {
                continue;
            };
            let net_kind = canon_net_kind.get(&root_sym_id).copied().flatten();
            let init = if meta.is_input_port {
                default_signal_init(meta.width, meta.signed, meta.four_state, meta.is_net)
            } else if let Some(cv) = &sym.cval {
                let converted = cval_to_logic4(cv)
                    .resize(meta.width, cv.s)
                    .with_signed(meta.signed);
                if meta.four_state {
                    converted
                } else {
                    converted.to_two_state()
                }
            } else {
                default_signal_init(meta.width, meta.signed, meta.four_state, meta.is_net)
            };

            let sig_id = SignalId(self.design.signals.len() as u32);
            root_to_sig.insert(root_sym_id, sig_id);
            self.design.scopes[scope_id.0 as usize].signals.push(sig_id);
            self.design
                .signal_locs
                .push(Self::loc_to_source_loc(sym.loc));
            self.design.signals.push(SignalDecl {
                id: sig_id,
                name: sym.rel_path.clone(),
                full_path: sym.full_path.clone(),
                scope: scope_id,
                width: meta.width,
                signed: meta.signed,
                four_state: meta.four_state,
                is_net: meta.is_net,
                net_kind,
                init,
            });
            for &member_id in members {
                self.sym_to_signal.insert(member_id, sig_id);
                let member_path = &self.elab.symbols[member_id.0 as usize].full_path;
                self.design
                    .signal_by_path
                    .insert(member_path.clone(), sig_id);
            }
        }

        // Resolve per-bit mappings for wholly-aliased and partially-aliased roots via fixed-point.
        let mut bit_maps: BTreeMap<SymbolId, Vec<(SymbolId, u32)>> = BTreeMap::new();
        for (&root_id, rhs_segs) in &wholly_aliased_roots {
            let mut bits = segs_to_bits_lsb_first(rhs_segs);
            let expected = sym_meta[root_id.0 as usize].map_or(0, |m| m.width as usize);
            if bits.len() == expected {
                bit_maps.insert(root_id, bits);
            } else {
                bits.truncate(expected);
                bit_maps.insert(root_id, bits);
            }
        }
        let mut extra_nk_merges: Vec<((SymbolId, u32), (SymbolId, u32))> = Vec::new();
        for edge in &normalized_edges {
            let w = sym_meta[edge.lhs_sym.0 as usize].map_or(0, |m| m.width as usize);
            let entry = bit_maps
                .entry(edge.lhs_sym)
                .or_insert_with(|| (0..w as u32).map(|b| (edge.lhs_sym, b)).collect());
            let rhs_bits = segs_to_bits_lsb_first(&edge.rhs_segs);
            for (k, bit_ref) in rhs_bits.into_iter().enumerate() {
                let dst_bit = edge.lhs_lo as usize + k;
                if dst_bit < entry.len() {
                    let prev_ref = entry[dst_bit];
                    if prev_ref != (edge.lhs_sym, dst_bit as u32) && prev_ref != bit_ref {
                        extra_nk_merges.push(((edge.lhs_sym, dst_bit as u32), prev_ref));
                    }
                    entry[dst_bit] = bit_ref;
                }
            }
        }

        if !bit_maps.is_empty() {
            let max_iters = bit_maps.len() + 4;
            let keys: Vec<SymbolId> = bit_maps.keys().copied().collect();
            for _ in 0..max_iters {
                let mut changed = false;
                for &k in &keys {
                    let cur = bit_maps[&k].clone();
                    let mut next = Vec::with_capacity(cur.len());
                    for (idx, &(target_sym, target_bit)) in cur.iter().enumerate() {
                        if (target_sym, target_bit) == (k, idx as u32) {
                            next.push((target_sym, target_bit));
                        } else if let Some(target_map) = bit_maps.get(&target_sym) {
                            let mapped = target_map[target_bit as usize];
                            if mapped == (k, idx as u32) {
                                return Err(SimError::Elaborate(format!(
                                    "cyclic net/inout alias involving '{}'",
                                    self.elab.symbols[k.0 as usize].full_path
                                )));
                            }
                            if mapped != (target_sym, target_bit) {
                                changed = true;
                            }
                            next.push(mapped);
                        } else {
                            next.push((target_sym, target_bit));
                        }
                    }
                    bit_maps.insert(k, next);
                }
                if !changed {
                    break;
                }
            }

            // Merge per-bit NetKind across all partial/whole alias bit mappings.
            let mut per_bit_kinds: BTreeMap<SymbolId, Vec<NetKind>> = BTreeMap::new();
            for (&root_sym_id, &sig_id) in &root_to_sig {
                if let Some(nk) = canon_net_kind.get(&root_sym_id).copied().flatten() {
                    let w = self.design.signals[sig_id.0 as usize].width as usize;
                    per_bit_kinds.insert(root_sym_id, vec![nk; w]);
                }
            }
            for (src_sym_id, bits_lsb) in &bit_maps {
                if let Some(src_nk) = canon_net_kind.get(src_sym_id).copied().flatten() {
                    for &(target_sym, target_bit) in bits_lsb {
                        if let Some(kinds) = per_bit_kinds.get_mut(&target_sym) {
                            if let Some(slot) = kinds.get_mut(target_bit as usize) {
                                *slot = merge_net_kind(
                                    *slot,
                                    src_nk,
                                    &self.elab.symbols[target_sym.0 as usize].full_path,
                                )?;
                            }
                        }
                    }
                }
            }
            let resolve_bit_ref = |r: (SymbolId, u32)| -> (SymbolId, u32) {
                bit_maps
                    .get(&r.0)
                    .and_then(|v| v.get(r.1 as usize).copied())
                    .unwrap_or(r)
            };
            for (lhs_ref, prev_ref) in extra_nk_merges {
                let ca = resolve_bit_ref(lhs_ref);
                let cb = resolve_bit_ref(prev_ref);
                let nk_a = per_bit_kinds
                    .get(&ca.0)
                    .and_then(|v| v.get(ca.1 as usize).copied())
                    .or_else(|| canon_net_kind.get(&ca.0).copied().flatten());
                let nk_b = per_bit_kinds
                    .get(&cb.0)
                    .and_then(|v| v.get(cb.1 as usize).copied())
                    .or_else(|| canon_net_kind.get(&cb.0).copied().flatten());
                if let (Some(a), Some(b)) = (nk_a, nk_b) {
                    let merged =
                        merge_net_kind(a, b, &self.elab.symbols[ca.0 .0 as usize].full_path)?;
                    if let Some(slot) = per_bit_kinds
                        .get_mut(&ca.0)
                        .and_then(|v| v.get_mut(ca.1 as usize))
                    {
                        *slot = merged;
                    }
                    if let Some(slot) = per_bit_kinds
                        .get_mut(&cb.0)
                        .and_then(|v| v.get_mut(cb.1 as usize))
                    {
                        *slot = merged;
                    }
                }
            }
            for (&root_sym_id, &sig_id) in &root_to_sig {
                if let Some(kinds) = per_bit_kinds.remove(&root_sym_id) {
                    if let Some(&first) = kinds.first() {
                        if kinds.iter().all(|&k| k == first) {
                            self.design.signals[sig_id.0 as usize].net_kind = Some(first);
                        } else {
                            self.design.per_bit_net_kind.insert(sig_id, kinds);
                        }
                    }
                }
            }

            for (root_id, bits_lsb) in &bit_maps {
                let mut segs_msb = Vec::new();
                for &(target_sym, target_bit) in bits_lsb.iter().rev() {
                    let Some(&sig) = root_to_sig.get(&target_sym) else {
                        return Err(SimError::Elaborate(format!(
                            "cyclic or unresolved net/inout alias on '{}'",
                            self.elab.symbols[root_id.0 as usize].full_path
                        )));
                    };
                    if let Some((last_sig, last_lo, last_w)) = segs_msb.last_mut() {
                        if *last_sig == sig && *last_lo == target_bit + 1 {
                            *last_lo = target_bit;
                            *last_w += 1;
                            continue;
                        }
                    }
                    segs_msb.push((sig, target_bit, 1));
                }
                if let Some(members) = canon_members.get(root_id) {
                    for &member_id in members {
                        self.net_alias_segments.insert(member_id, segs_msb.clone());
                    }
                }
            }
        }

        // Allocate read-only mirror signals for wholly-aliased symbols so `signal_by_path` and
        // VCD/FST tracing observe them without introducing any feedback into internal logic.
        for &root_id in wholly_aliased_roots.keys() {
            let Some(members) = canon_members.get(&root_id) else {
                continue;
            };
            for &member_id in members {
                let sym = &self.elab.symbols[member_id.0 as usize];
                let Some(meta) = sym_meta[member_id.0 as usize] else {
                    continue;
                };
                let Some(&scope_id) = self.inst_to_scope.get(&sym.instance) else {
                    continue;
                };
                let mirror_id = SignalId(self.design.signals.len() as u32);
                self.design.scopes[scope_id.0 as usize]
                    .signals
                    .push(mirror_id);
                self.design
                    .signal_by_path
                    .insert(sym.full_path.clone(), mirror_id);
                self.design
                    .signal_locs
                    .push(Self::loc_to_source_loc(sym.loc));
                self.design.signals.push(SignalDecl {
                    id: mirror_id,
                    name: sym.rel_path.clone(),
                    full_path: sym.full_path.clone(),
                    scope: scope_id,
                    width: meta.width,
                    signed: meta.signed,
                    four_state: meta.four_state,
                    is_net: meta.is_net,
                    net_kind: None,
                    init: Logic4::all_z(meta.width, meta.signed),
                });
                let rhs = self.sym_read_expr(member_id)?;
                let sym_loc = Self::loc_to_source_loc(sym.loc);
                let body = self.wrap_stmt(
                    sym_loc,
                    format!("alias {}", sym.rel_path),
                    Stmt::Assign {
                        lhs: LhsTarget::Signal(mirror_id),
                        rhs,
                        nonblocking: false,
                    },
                );
                self.push_process(
                    scope_id,
                    format!(
                        "{}.alias_mirror#{}",
                        sym.full_path,
                        self.design.processes.len()
                    ),
                    ProcessKind::ContinuousAssign,
                    sym_loc,
                    body,
                );
            }
        }

        // Emit ContinuousAssign for non-root UF members or wholly-aliased members with `sym.cval`.
        for sym in &self.elab.symbols {
            let Some(meta) = sym_meta[sym.id.0 as usize] else {
                continue;
            };
            if meta.is_input_port {
                continue;
            }
            let Some(cv) = &sym.cval else {
                continue;
            };
            let is_root_with_own_sig = canon_root_for_sym[sym.id.0 as usize] == Some(sym.id)
                && !wholly_aliased_roots.contains_key(&sym.id);
            if is_root_with_own_sig {
                continue;
            }
            let Some(&scope_id) = self.inst_to_scope.get(&sym.instance) else {
                continue;
            };
            let val = {
                let converted = cval_to_logic4(cv)
                    .resize(meta.width, cv.s)
                    .with_signed(meta.signed);
                if meta.four_state {
                    converted
                } else {
                    converted.to_two_state()
                }
            };
            if val == Logic4::all_z(meta.width, meta.signed) && meta.is_net {
                continue;
            }
            let lhs = self.sym_lhs_target(sym.id)?;
            let kind = if meta.is_net {
                ProcessKind::ContinuousAssign
            } else {
                ProcessKind::Initial
            };
            let sym_loc = Self::loc_to_source_loc(sym.loc);
            let body = self.wrap_stmt(
                sym_loc,
                format!("init {}", sym.rel_path),
                Stmt::Assign {
                    lhs,
                    rhs: SimExpr::Const(val),
                    nonblocking: false,
                },
            );
            self.push_process(
                scope_id,
                format!(
                    "{}.init_cval#{}",
                    sym.full_path,
                    self.design.processes.len()
                ),
                kind,
                sym_loc,
                body,
            );
        }

        // Pass 2: lower dynamic declaration initializers (e.g. `wire y = a & b;` or array inits).
        for sym in &self.elab.symbols {
            let Some((tree_idx, init_node)) = sym.init_node else {
                continue;
            };
            if sym.cval.is_some() && !self.sym_to_array.contains_key(&sym.id) {
                continue;
            }
            if matches!(
                sym.kind,
                SymbolKind::Port {
                    dir: PortDir::Input,
                    ..
                }
            ) {
                continue;
            }
            let Some(&scope_id) = self.inst_to_scope.get(&sym.instance) else {
                continue;
            };
            if let Some(&arr_id) = self.sym_to_array.get(&sym.id) {
                let mut arena = ExprArena::new();
                let empty_locals = BTreeMap::new();
                let empty_typedefs = BTreeMap::new();
                let eid = self
                    .bind_expr_into_arena(
                        sym.instance,
                        &sym.init_scope_prefix,
                        &[],
                        &empty_locals,
                        &empty_typedefs,
                        tree_idx,
                        init_node,
                        BindMode::Assigned(&sym.ty),
                        &mut arena,
                    )
                    .map_err(|e| match e {
                        SimError::UnsupportedConstruct(msg) => SimError::UnsupportedConstruct(
                            format!("array initializer binding failed: {msg}"),
                        ),
                        other => other,
                    })?;
                let dims = self.design.arrays[arr_id.0 as usize].dims.clone();
                let mut stmts = Vec::new();
                self.lower_unpacked_array_init(arr_id, &dims, &[], &arena, eid, &mut stmts)?;
                if !stmts.is_empty() {
                    let sym_loc = Self::loc_to_source_loc(sym.loc);
                    let raw_body = if stmts.len() == 1 {
                        stmts.into_iter().next().unwrap_or(Stmt::Noop)
                    } else {
                        Stmt::Block(stmts)
                    };
                    let body = self.wrap_stmt(sym_loc, format!("init {}", sym.rel_path), raw_body);
                    self.push_process(
                        scope_id,
                        format!("{}.init#{}", sym.full_path, self.design.processes.len()),
                        ProcessKind::Initial,
                        sym_loc,
                        body,
                    );
                }
                continue;
            }

            if !self.sym_to_signal.contains_key(&sym.id)
                && !self.net_alias_segments.contains_key(&sym.id)
            {
                continue;
            }
            let expr = self.bind_and_lower_assigned_expr(
                sym.instance,
                &sym.init_scope_prefix,
                &[],
                &BTreeMap::new(),
                &BTreeMap::new(),
                tree_idx,
                init_node,
                &sym.ty,
            )?;
            let is_net = matches!(
                sym.kind,
                SymbolKind::Net { .. } | SymbolKind::Port { is_net: true, .. }
            );
            let kind = if is_net {
                ProcessKind::ContinuousAssign
            } else {
                ProcessKind::Initial
            };
            let lhs = self.sym_lhs_target(sym.id)?;
            let sym_loc = Self::loc_to_source_loc(sym.loc);
            let body = self.wrap_stmt(
                sym_loc,
                format!("init {}", sym.rel_path),
                Stmt::Assign {
                    lhs,
                    rhs: expr,
                    nonblocking: false,
                },
            );
            self.push_process(
                scope_id,
                format!("{}.init#{}", sym.full_path, self.design.processes.len()),
                kind,
                sym_loc,
                body,
            );
        }

        // Pass 3: lower module port connections (`input` parent->child, `output` child->parent,
        // and unconnected `input` port defaults; `inout` already wired in Pass 1B).
        for inst in &self.elab.instances {
            let Some(parent_id) = inst.parent else {
                continue;
            };
            let parent_scope = self.inst_to_scope[&parent_id];
            let child_scope = self.inst_to_scope[&inst.id];
            for (port_idx, &formal_sym_id) in inst.ports.iter().enumerate() {
                let formal_sym = &self.elab.symbols[formal_sym_id.0 as usize];
                let SymbolKind::Port { dir, is_net } = formal_sym.kind else {
                    continue;
                };
                if !self.sym_to_signal.contains_key(&formal_sym_id)
                    && !self.net_alias_segments.contains_key(&formal_sym_id)
                {
                    continue;
                }
                let conn_opt = find_port_conn(&inst.port_conns, &formal_sym.name, port_idx);

                match dir {
                    PortDir::Input => {
                        let connected_rhs = match conn_opt {
                            Some(conn) if conn.expr.is_some() => {
                                let Some((ti, en)) = conn.expr else {
                                    continue;
                                };
                                Some(self.bind_and_lower_assigned_expr(
                                    parent_id,
                                    &conn.scope_prefix,
                                    &conn.gen_consts,
                                    &BTreeMap::new(),
                                    &BTreeMap::new(),
                                    ti,
                                    en,
                                    &formal_sym.ty,
                                )?)
                            }
                            Some(conn) if conn.implicit_named || conn.wildcard => {
                                if let Some(psym) = self.elab.instances[parent_id.0 as usize]
                                    .resolve_lexical(&conn.scope_prefix, &formal_sym.name)
                                {
                                    if self.sym_to_signal.contains_key(&psym)
                                        || self.net_alias_segments.contains_key(&psym)
                                    {
                                        Some(self.sym_read_expr(psym)?)
                                    } else {
                                        None
                                    }
                                } else if conn.implicit_named {
                                    return Err(SimError::Elaborate(format!(
                                        "undeclared identifier '{}' in implicit input connection '{}.{}'",
                                        formal_sym.name, inst.path, formal_sym.name
                                    )));
                                } else {
                                    None
                                }
                            }
                            _ => None,
                        };
                        if let Some(rhs) = connected_rhs {
                            let lhs = self.sym_lhs_target(formal_sym_id)?;
                            let loc = conn_opt.map_or_else(
                                || Self::loc_to_source_loc(formal_sym.loc),
                                |c| Self::loc_to_source_loc(c.loc),
                            );
                            let body = self.wrap_stmt(
                                loc,
                                format!(".{}()", formal_sym.name),
                                Stmt::Assign {
                                    lhs,
                                    rhs,
                                    nonblocking: false,
                                },
                            );
                            self.push_process(
                                parent_scope,
                                format!("{}.port_in.{}", inst.path, formal_sym.name),
                                ProcessKind::ContinuousAssign,
                                loc,
                                body,
                            );
                        } else if let Some(cv) = &formal_sym.cval {
                            let Some(meta) = sym_meta[formal_sym_id.0 as usize] else {
                                continue;
                            };
                            let converted = cval_to_logic4(cv)
                                .resize(meta.width, cv.s)
                                .with_signed(meta.signed);
                            let val = if meta.four_state {
                                converted
                            } else {
                                converted.to_two_state()
                            };
                            let kind = if is_net {
                                ProcessKind::ContinuousAssign
                            } else {
                                ProcessKind::Initial
                            };
                            let lhs = self.sym_lhs_target(formal_sym_id)?;
                            let loc = Self::loc_to_source_loc(formal_sym.loc);
                            let body = self.wrap_stmt(
                                loc,
                                format!("port default {}", formal_sym.name),
                                Stmt::Assign {
                                    lhs,
                                    rhs: SimExpr::Const(val),
                                    nonblocking: false,
                                },
                            );
                            self.push_process(
                                child_scope,
                                format!("{}.port_default.{}", inst.path, formal_sym.name),
                                kind,
                                loc,
                                body,
                            );
                        } else if let Some((ti, init_node)) = formal_sym.init_node {
                            let rhs = self.bind_and_lower_assigned_expr(
                                inst.id,
                                &formal_sym.init_scope_prefix,
                                &[],
                                &BTreeMap::new(),
                                &BTreeMap::new(),
                                ti,
                                init_node,
                                &formal_sym.ty,
                            )?;
                            let kind = if is_net {
                                ProcessKind::ContinuousAssign
                            } else {
                                ProcessKind::Initial
                            };
                            let lhs = self.sym_lhs_target(formal_sym_id)?;
                            let loc = Self::loc_to_source_loc(formal_sym.loc);
                            let body = self.wrap_stmt(
                                loc,
                                format!("port default {}", formal_sym.name),
                                Stmt::Assign {
                                    lhs,
                                    rhs,
                                    nonblocking: false,
                                },
                            );
                            self.push_process(
                                child_scope,
                                format!("{}.port_default.{}", inst.path, formal_sym.name),
                                kind,
                                loc,
                                body,
                            );
                        }
                    }
                    PortDir::Output => {
                        let lhs = match conn_opt {
                            Some(conn) if conn.expr.is_some() => {
                                let Some((ti, en)) = conn.expr else {
                                    continue;
                                };
                                let (lhs, _) = self.lower_lhs_node(
                                    parent_id,
                                    &conn.scope_prefix,
                                    &conn.gen_consts,
                                    &BTreeMap::new(),
                                    &BTreeMap::new(),
                                    ti,
                                    en,
                                )?;
                                lhs
                            }
                            Some(conn) if conn.implicit_named || conn.wildcard => {
                                if let Some(psym) = self.elab.instances[parent_id.0 as usize]
                                    .resolve_lexical(&conn.scope_prefix, &formal_sym.name)
                                {
                                    if self.sym_to_signal.contains_key(&psym)
                                        || self.net_alias_segments.contains_key(&psym)
                                    {
                                        self.sym_lhs_target(psym)?
                                    } else {
                                        continue;
                                    }
                                } else if conn.implicit_named {
                                    return Err(SimError::Elaborate(format!(
                                        "undeclared identifier '{}' in implicit output connection '{}.{}'",
                                        formal_sym.name, inst.path, formal_sym.name
                                    )));
                                } else {
                                    continue;
                                }
                            }
                            _ => continue,
                        };
                        let rhs = self.sym_read_expr(formal_sym_id)?;
                        let loc = conn_opt.map_or_else(
                            || Self::loc_to_source_loc(formal_sym.loc),
                            |c| Self::loc_to_source_loc(c.loc),
                        );
                        let body = self.wrap_stmt(
                            loc,
                            format!(".{}()", formal_sym.name),
                            Stmt::Assign {
                                lhs,
                                rhs,
                                nonblocking: false,
                            },
                        );
                        self.push_process(
                            parent_scope,
                            format!("{}.port_out.{}", inst.path, formal_sym.name),
                            ProcessKind::ContinuousAssign,
                            loc,
                            body,
                        );
                    }
                    PortDir::Inout | PortDir::Ref => {}
                }
            }
        }

        // Pass 4: lower active module items (`assign`, `initial`, `always*`, `GateInst`).
        for inst in &self.elab.instances {
            let scope_id = self.inst_to_scope[&inst.id];
            let items: Vec<ElabItem> = inst.items.clone();
            for item in &items {
                match item.kind {
                    ElabItemKind::ContinuousAssign => {
                        self.lower_continuous_assign(inst.id, scope_id, item)?;
                    }
                    ElabItemKind::ProceduralBlock => {
                        self.lower_procedural_block(inst.id, scope_id, item)?;
                    }
                    ElabItemKind::GateInst => {
                        self.lower_gate_inst(inst.id, scope_id, item)?;
                    }
                    _ => {}
                }
            }
        }

        Ok(())
    }

    fn push_process(
        &mut self,
        scope: ScopeId,
        name: String,
        kind: ProcessKind,
        loc: SourceLoc,
        body: Stmt,
    ) {
        let mut reads = Vec::new();
        let mut writes = Vec::new();
        let mut array_reads = Vec::new();
        let mut array_writes = Vec::new();
        self.design.collect_io_transitive(
            &body,
            &mut reads,
            &mut writes,
            &mut array_reads,
            &mut array_writes,
        );
        reads.sort_unstable();
        reads.dedup();
        writes.sort_unstable();
        writes.dedup();
        array_reads.sort_unstable();
        array_reads.dedup();
        array_writes.sort_unstable();
        array_writes.dedup();

        let is_dataflow = matches!(
            kind,
            ProcessKind::ContinuousAssign | ProcessKind::AlwaysComb | ProcessKind::AlwaysLatch
        ) && !self.design.stmt_has_behavioral_effects(&body);
        let domain = if is_dataflow {
            ExecDomain::Dataflow
        } else {
            ExecDomain::Behavioral
        };

        let sensitivity = match kind {
            ProcessKind::ContinuousAssign | ProcessKind::AlwaysComb | ProcessKind::AlwaysLatch => {
                reads
                    .iter()
                    .copied()
                    .map(|signal| SensitivityItem {
                        signal,
                        edge: EdgeKind::Any,
                    })
                    .collect()
            }
            _ => Vec::new(),
        };

        let id = ProcessId(self.design.processes.len() as u32);
        self.design.process_locs.push(loc);
        self.design.processes.push(ProcessDecl {
            id,
            name,
            scope,
            kind,
            domain,
            sensitivity,
            reads,
            writes,
            array_reads,
            array_writes,
            body,
        });
    }

    fn lower_continuous_assign(
        &mut self,
        inst_id: InstanceId,
        scope_id: ScopeId,
        item: &ElabItem,
    ) -> SimResult<()> {
        let tree = &self.trees[item.tree];
        // ContinuousAssign contains one or more `BinaryExpr` (`lhs = rhs`) children.
        let children: Vec<NodeId> = tree.children(item.node).collect();
        for child in children {
            let tree = &self.trees[item.tree];
            if tree.kind(child) == SyntaxKind::BinaryExpr {
                if let Some((lhs_node, op, rhs_node)) = split_binary_expr(tree, child) {
                    if op == "=" {
                        let (lhs, lhs_ty) = self.lower_lhs_node(
                            inst_id,
                            &item.scope_prefix,
                            &item.gen_consts,
                            &BTreeMap::new(),
                            &BTreeMap::new(),
                            item.tree,
                            lhs_node,
                        )?;
                        let rhs = self.bind_and_lower_assigned_expr(
                            inst_id,
                            &item.scope_prefix,
                            &item.gen_consts,
                            &BTreeMap::new(),
                            &BTreeMap::new(),
                            item.tree,
                            rhs_node,
                            &lhs_ty,
                        )?;
                        let idx = self.design.processes.len();
                        let path = self.elab.instances[inst_id.0 as usize].path.clone();
                        let mut loc = self.node_loc(item.tree, child);
                        if loc.is_unknown() {
                            loc = Self::loc_to_source_loc(item.loc);
                        }
                        let summary = readable_node_text(&self.trees[item.tree], child);
                        let body = self.wrap_stmt(
                            loc,
                            summary,
                            Stmt::Assign {
                                lhs,
                                rhs,
                                nonblocking: false,
                            },
                        );
                        self.push_process(
                            scope_id,
                            format!("{path}.assign#{idx}"),
                            ProcessKind::ContinuousAssign,
                            loc,
                            body,
                        );
                    }
                }
            }
        }
        Ok(())
    }

    fn lower_gate_inst(
        &mut self,
        inst_id: InstanceId,
        scope_id: ScopeId,
        item: &ElabItem,
    ) -> SimResult<()> {
        let tree = &self.trees[item.tree];
        let gate_kw = first_keyword_text(tree, item.node)
            .unwrap_or("")
            .to_string();
        if !matches!(
            gate_kw.as_str(),
            "and"
                | "nand"
                | "or"
                | "nor"
                | "xor"
                | "xnor"
                | "buf"
                | "not"
                | "bufif0"
                | "bufif1"
                | "notif0"
                | "notif1"
                | "pullup"
                | "pulldown"
        ) {
            return Err(SimError::UnsupportedConstruct(format!(
                "gate primitive '{gate_kw}' is not supported"
            )));
        }

        let instances: Vec<NodeId> = tree
            .children(item.node)
            .filter(|&c| tree.kind(c) == SyntaxKind::Instance)
            .collect();
        let empty_locals = BTreeMap::new();
        let empty_typedefs = BTreeMap::new();

        for inst_node in instances {
            let tree = &self.trees[item.tree];
            let Some(al) = tree.child(inst_node, SyntaxKind::ArgList) else {
                continue;
            };
            let args: Vec<NodeId> = tree
                .children(al)
                .filter(|&c| tree.kind(c) != SyntaxKind::Attribute)
                .filter_map(|c| {
                    if tree.kind(c) == SyntaxKind::Arg {
                        tree.children(c)
                            .find(|&k| tree.kind(k) != SyntaxKind::Attribute)
                    } else {
                        Some(c)
                    }
                })
                .collect();

            let arr_len = if let Some(dim_node) = tree.child(inst_node, SyntaxKind::Dim) {
                let (l, r) = self
                    .eval_dim_bounds(
                        inst_id,
                        &item.scope_prefix,
                        &item.gen_consts,
                        &empty_locals,
                        &empty_typedefs,
                        item.tree,
                        dim_node,
                    )
                    .ok_or_else(|| {
                        SimError::Elaborate(
                            "gate instance array bounds must be constant".to_string(),
                        )
                    })?;
                u32::try_from(l.abs_diff(r) + 1).map_err(|_| {
                    SimError::Elaborate("gate instance array size exceeds u32".to_string())
                })?
            } else {
                1u32
            };

            let inst_path = self.elab.instances[inst_id.0 as usize].path.clone();

            if matches!(gate_kw.as_str(), "pullup" | "pulldown") {
                let Some(&net_node) = args.first() else {
                    return Err(SimError::Elaborate(format!(
                        "gate primitive '{gate_kw}' requires 1 terminal"
                    )));
                };
                let (lhs, _) = self.lower_lhs_node(
                    inst_id,
                    &item.scope_prefix,
                    &item.gen_consts,
                    &empty_locals,
                    &empty_typedefs,
                    item.tree,
                    net_node,
                )?;
                let desired = if gate_kw == "pullup" {
                    NetKind::Tri1
                } else {
                    NetKind::Tri0
                };
                let mut net_slices = Vec::new();
                if !collect_lhs_net_slices(&lhs, &self.design, &mut net_slices) {
                    return Err(SimError::Elaborate(format!(
                        "{gate_kw} target '{}' must be a net",
                        bare_text(&self.trees[item.tree], net_node).trim()
                    )));
                }
                for (sig, lo, width) in net_slices {
                    let decl = &mut self.design.signals[sig.0 as usize];
                    let Some(base_nk) = decl.net_kind else {
                        return Err(SimError::Elaborate(format!(
                            "{gate_kw} target '{}' must be a net",
                            decl.full_path
                        )));
                    };
                    if lo == 0
                        && width == decl.width
                        && !self.design.per_bit_net_kind.contains_key(&sig)
                    {
                        let merged = merge_net_kind(base_nk, desired, &decl.full_path)?;
                        decl.net_kind = Some(merged);
                    } else {
                        let decl_width = decl.width as usize;
                        let full_path = decl.full_path.clone();
                        let entry = self
                            .design
                            .per_bit_net_kind
                            .entry(sig)
                            .or_insert_with(|| vec![base_nk; decl_width]);
                        for b in lo..(lo + width) {
                            if let Some(slot) = entry.get_mut(b as usize) {
                                *slot = merge_net_kind(*slot, desired, &full_path)?;
                            }
                        }
                        if let Some(&first) = entry.first() {
                            if entry.iter().all(|&k| k == first) {
                                self.design.signals[sig.0 as usize].net_kind = Some(first);
                                self.design.per_bit_net_kind.remove(&sig);
                            }
                        }
                    }
                }
                continue;
            }

            if matches!(gate_kw.as_str(), "bufif0" | "bufif1" | "notif0" | "notif1") {
                if args.len() != 3 {
                    return Err(SimError::Elaborate(format!(
                        "gate primitive '{gate_kw}' requires 3 terminals"
                    )));
                }
                let (lhs, _) = self.lower_lhs_node(
                    inst_id,
                    &item.scope_prefix,
                    &item.gen_consts,
                    &empty_locals,
                    &empty_typedefs,
                    item.tree,
                    args[0],
                )?;
                let (raw_data, data_w) = self.bind_and_lower_self_expr_with_width(
                    inst_id,
                    &item.scope_prefix,
                    &item.gen_consts,
                    &empty_locals,
                    &empty_typedefs,
                    item.tree,
                    args[1],
                )?;
                let (raw_en, en_w) = self.bind_and_lower_self_expr_with_width(
                    inst_id,
                    &item.scope_prefix,
                    &item.gen_consts,
                    &empty_locals,
                    &empty_typedefs,
                    item.tree,
                    args[2],
                )?;
                let data = size_gate_operand(raw_data, data_w, arr_len);
                let enable = size_gate_enable(raw_en, en_w, arr_len);
                let invert_data = matches!(gate_kw.as_str(), "notif0" | "notif1");
                let active_low = matches!(gate_kw.as_str(), "bufif0" | "notif0");
                let idx = self.design.processes.len();
                let mut gate_loc = self.node_loc(item.tree, inst_node);
                if gate_loc.is_unknown() {
                    gate_loc = Self::loc_to_source_loc(item.loc);
                }
                let gate_summary = readable_node_text(&self.trees[item.tree], inst_node);
                let body = self.wrap_stmt(
                    gate_loc,
                    gate_summary,
                    Stmt::Assign {
                        lhs,
                        rhs: SimExpr::TriBuf {
                            invert_data,
                            active_low,
                            data: Box::new(data),
                            enable: Box::new(enable),
                        },
                        nonblocking: false,
                    },
                );
                self.push_process(
                    scope_id,
                    format!("{inst_path}.{gate_kw}#{idx}"),
                    ProcessKind::ContinuousAssign,
                    gate_loc,
                    body,
                );
                continue;
            }

            if args.len() < 2 {
                return Err(SimError::Elaborate(format!(
                    "gate primitive '{gate_kw}' requires at least 2 terminals"
                )));
            }

            if matches!(gate_kw.as_str(), "buf" | "not") {
                let in_node = *args.last().ok_or_else(|| {
                    SimError::Elaborate(format!("gate primitive '{gate_kw}' missing input"))
                })?;
                let (raw_in, in_w) = self.bind_and_lower_self_expr_with_width(
                    inst_id,
                    &item.scope_prefix,
                    &item.gen_consts,
                    &empty_locals,
                    &empty_typedefs,
                    item.tree,
                    in_node,
                )?;
                let sized_in = size_gate_operand(raw_in, in_w, arr_len);
                let rhs = if gate_kw == "not" {
                    SimExpr::Unary {
                        op: SimUnaryOp::BitNot,
                        arg: Box::new(sized_in),
                    }
                } else {
                    sized_in
                };
                for &out_node in &args[..args.len() - 1] {
                    let (lhs, _) = self.lower_lhs_node(
                        inst_id,
                        &item.scope_prefix,
                        &item.gen_consts,
                        &empty_locals,
                        &empty_typedefs,
                        item.tree,
                        out_node,
                    )?;
                    let idx = self.design.processes.len();
                    let mut gate_loc = self.node_loc(item.tree, inst_node);
                    if gate_loc.is_unknown() {
                        gate_loc = Self::loc_to_source_loc(item.loc);
                    }
                    let gate_summary = readable_node_text(&self.trees[item.tree], inst_node);
                    let body = self.wrap_stmt(
                        gate_loc,
                        gate_summary,
                        Stmt::Assign {
                            lhs,
                            rhs: rhs.clone(),
                            nonblocking: false,
                        },
                    );
                    self.push_process(
                        scope_id,
                        format!("{inst_path}.{gate_kw}#{idx}"),
                        ProcessKind::ContinuousAssign,
                        gate_loc,
                        body,
                    );
                }
            } else {
                let (lhs, _) = self.lower_lhs_node(
                    inst_id,
                    &item.scope_prefix,
                    &item.gen_consts,
                    &empty_locals,
                    &empty_typedefs,
                    item.tree,
                    args[0],
                )?;
                let mut acc: Option<SimExpr> = None;
                for &inp in &args[1..] {
                    let (raw_in, in_w) = self.bind_and_lower_self_expr_with_width(
                        inst_id,
                        &item.scope_prefix,
                        &item.gen_consts,
                        &empty_locals,
                        &empty_typedefs,
                        item.tree,
                        inp,
                    )?;
                    let iv = size_gate_operand(raw_in, in_w, arr_len);
                    acc = Some(match acc {
                        None => iv,
                        Some(prev) => {
                            let op = match gate_kw.as_str() {
                                "and" | "nand" => SimBinaryOp::BitAnd,
                                "or" | "nor" => SimBinaryOp::BitOr,
                                _ => SimBinaryOp::BitXor,
                            };
                            SimExpr::Binary {
                                op,
                                lhs: Box::new(prev),
                                rhs: Box::new(iv),
                            }
                        }
                    });
                }
                if let Some(mut rhs) = acc {
                    if matches!(gate_kw.as_str(), "nand" | "nor" | "xnor") {
                        rhs = SimExpr::Unary {
                            op: SimUnaryOp::BitNot,
                            arg: Box::new(rhs),
                        };
                    }
                    let idx = self.design.processes.len();
                    let mut gate_loc = self.node_loc(item.tree, inst_node);
                    if gate_loc.is_unknown() {
                        gate_loc = Self::loc_to_source_loc(item.loc);
                    }
                    let gate_summary = readable_node_text(&self.trees[item.tree], inst_node);
                    let body = self.wrap_stmt(
                        gate_loc,
                        gate_summary,
                        Stmt::Assign {
                            lhs,
                            rhs,
                            nonblocking: false,
                        },
                    );
                    self.push_process(
                        scope_id,
                        format!("{inst_path}.{gate_kw}#{idx}"),
                        ProcessKind::ContinuousAssign,
                        gate_loc,
                        body,
                    );
                }
            }
        }
        Ok(())
    }

    fn lower_procedural_block(
        &mut self,
        inst_id: InstanceId,
        scope_id: ScopeId,
        item: &ElabItem,
    ) -> SimResult<()> {
        let tree = &self.trees[item.tree];
        let kw = first_keyword_text(tree, item.node).unwrap_or("always");
        let kind = match kw {
            "initial" => ProcessKind::Initial,
            "always_comb" => ProcessKind::AlwaysComb,
            "always_ff" => ProcessKind::AlwaysFf,
            "always_latch" => ProcessKind::AlwaysLatch,
            "always" => ProcessKind::Always,
            "final" => {
                return Ok(());
            }
            other => {
                return Err(SimError::UnsupportedConstruct(format!(
                    "procedural block keyword '{other}'"
                )));
            }
        };

        let body_node = tree
            .children(item.node)
            .find(|&c| tree.kind(c) != SyntaxKind::Attribute);
        let Some(body_node) = body_node else {
            return Ok(());
        };

        let mut locals = BTreeMap::new();
        let mut local_typedefs = BTreeMap::new();
        let body = self.lower_stmt(
            inst_id,
            &item.scope_prefix,
            &item.gen_consts,
            &mut locals,
            &mut local_typedefs,
            None,
            item.tree,
            body_node,
        )?;

        let idx = self.design.processes.len();
        let path = self.elab.instances[inst_id.0 as usize].path.clone();
        let mut loc = Self::loc_to_source_loc(item.loc);
        if loc.is_unknown() {
            loc = self.node_loc(item.tree, body_node);
        }
        self.push_process(scope_id, format!("{path}.{kw}#{idx}"), kind, loc, body);
        Ok(())
    }

    fn subroutine_is_automatic(&self, tree_idx: usize, fn_node: NodeId) -> bool {
        let tree = &self.trees[tree_idx];
        for c in &tree.node(fn_node).children {
            if let Child::Token(ti) = *c {
                match &*tree.tokens[ti as usize].text {
                    "automatic" => return true,
                    "static" => return false,
                    _ => {}
                }
            }
        }
        let mut cur = self
            .parents
            .get(tree_idx)
            .and_then(|p| p.get(fn_node.0 as usize))
            .copied()
            .unwrap_or(u32::MAX);
        while cur != u32::MAX {
            let nid = NodeId(cur);
            let k = tree.kind(nid);
            if matches!(
                k,
                SyntaxKind::ModuleDecl
                    | SyntaxKind::InterfaceDecl
                    | SyntaxKind::PackageDecl
                    | SyntaxKind::ProgramDecl
            ) {
                for c in &tree.node(nid).children {
                    if let Child::Token(ti) = *c {
                        match &*tree.tokens[ti as usize].text {
                            "automatic" => return true,
                            "static" => return false,
                            _ => {}
                        }
                    }
                }
                return k == SyntaxKind::ProgramDecl;
            }
            cur = self
                .parents
                .get(tree_idx)
                .and_then(|p| p.get(cur as usize))
                .copied()
                .unwrap_or(u32::MAX);
        }
        false
    }

    fn ensure_subroutine_lowered(
        &mut self,
        kind: ElabItemKind,
        fn_tree: usize,
        fn_node: NodeId,
        fn_inst: Option<InstanceId>,
        fn_scope_prefix: &str,
    ) -> SimResult<SubroutineId> {
        let cache_key = (fn_inst, fn_scope_prefix.to_string(), fn_tree, fn_node.0);
        if let Some(&id) = self.sub_cache.get(&cache_key) {
            return Ok(id);
        }

        let is_task = kind == ElabItemKind::TaskDecl;
        let is_automatic = self.subroutine_is_automatic(fn_tree, fn_node);
        let gen_consts: Vec<(String, CVal)> = if let Some(inst_id) = fn_inst {
            self.elab.instances[inst_id.0 as usize]
                .items
                .iter()
                .find(|it| {
                    it.kind == kind
                        && it.tree == fn_tree
                        && it.node == fn_node
                        && it.scope_prefix == fn_scope_prefix
                })
                .map(|it| it.gen_consts.clone())
                .unwrap_or_default()
        } else {
            Vec::new()
        };
        let effective_inst = fn_inst.unwrap_or(self.elab.tops[0]);
        let raw_name = subroutine_decl_name(&self.trees[fn_tree], fn_node)
            .unwrap_or_else(|| format!("sub_{}", self.design.subroutines.len()));
        let sub_name = if let Some(inst_id) = fn_inst {
            let ipath = &self.elab.instances[inst_id.0 as usize].path;
            if fn_scope_prefix.is_empty() {
                format!("{ipath}.{raw_name}")
            } else {
                format!("{ipath}.{fn_scope_prefix}.{raw_name}")
            }
        } else if let Some(pkg) = enclosing_package(&self.trees[fn_tree], fn_node) {
            format!("{pkg}::{raw_name}")
        } else {
            format!("$unit::{raw_name}")
        };

        let formals = extract_subroutine_formals(&self.trees[fn_tree], fn_node);
        let mut sub_locals: BTreeMap<String, LocalInfo> = BTreeMap::new();
        let mut params: Vec<SubroutineParam> = Vec::with_capacity(formals.len());
        let empty_locals = BTreeMap::new();
        let empty_typedefs = BTreeMap::new();

        for formal in &formals {
            let mut arena = ExprArena::new();
            let mut binder = ExprBinder::new(
                self.trees,
                self.elab,
                effective_inst,
                fn_scope_prefix,
                &gen_consts,
                &mut arena,
            );
            let fty = binder
                .resolve_subroutine_dtype(
                    fn_tree,
                    formal.dtype,
                    formal.decl,
                    fn_inst,
                    fn_scope_prefix,
                )
                .ok_or_else(|| {
                    let msg = binder
                        .diags
                        .into_iter()
                        .map(|d| d.message)
                        .collect::<Vec<_>>()
                        .join("; ");
                    SimError::UnsupportedConstruct(format!(
                        "failed to resolve formal '{}' type in '{sub_name}': {msg}",
                        formal.name
                    ))
                })?;
            let Some((width, signed, four_state)) = fty.integral_shape() else {
                return Err(SimError::UnsupportedConstruct(format!(
                    "non-packed formal '{}' in '{sub_name}' is not supported",
                    formal.name
                )));
            };
            let packed_bounds = if matches!(fty, RtlType::Integral { .. }) {
                formal.dtype.and_then(|dt| {
                    let t = &self.trees[fn_tree];
                    let dt_dims: Vec<NodeId> = t
                        .children(dt)
                        .filter(|&c| t.kind(c) == SyntaxKind::Dim)
                        .collect();
                    match dt_dims.as_slice() {
                        [dim] => self.eval_dim_bounds(
                            effective_inst,
                            fn_scope_prefix,
                            &gen_consts,
                            &empty_locals,
                            &empty_typedefs,
                            fn_tree,
                            *dim,
                        ),
                        _ => None,
                    }
                })
            } else {
                None
            };
            let slot = self.alloc_local_slot(width, four_state);
            sub_locals.insert(
                formal.name.clone(),
                LocalInfo {
                    slot,
                    ty: fty,
                    packed_bounds,
                    cval: None,
                },
            );
            let dir = match formal.dir {
                PortDir::Input => ParamDir::Input,
                PortDir::Output => ParamDir::Output,
                PortDir::Inout => ParamDir::Inout,
                PortDir::Ref => ParamDir::Ref,
            };
            params.push(SubroutineParam {
                slot,
                name: formal.name.clone(),
                dir,
                width,
                signed,
                four_state,
            });
        }

        let (ret_slot, ret_width, ret_signed, ret_four_state, ret_ty_opt) = if is_task {
            (None, 1, false, false, None)
        } else {
            let mut arena = ExprArena::new();
            let mut binder = ExprBinder::new(
                self.trees,
                self.elab,
                effective_inst,
                fn_scope_prefix,
                &gen_consts,
                &mut arena,
            );
            let ret_ty = binder
                .resolve_function_return_type(fn_tree, fn_node, fn_inst, fn_scope_prefix)
                .ok_or_else(|| {
                    let msg = binder
                        .diags
                        .into_iter()
                        .map(|d| d.message)
                        .collect::<Vec<_>>()
                        .join("; ");
                    SimError::UnsupportedConstruct(format!(
                        "failed to resolve return type of '{sub_name}': {msg}"
                    ))
                })?;
            if ret_ty == RtlType::Void {
                (None, 1, false, false, None)
            } else {
                let Some((rw, rs, r4)) = ret_ty.integral_shape() else {
                    return Err(SimError::UnsupportedConstruct(format!(
                        "non-packed return type in '{sub_name}' is not supported"
                    )));
                };
                let ret_bounds = if matches!(ret_ty, RtlType::Integral { .. }) {
                    let t = &self.trees[fn_tree];
                    t.child(fn_node, SyntaxKind::ReturnType).and_then(|rt| {
                        let dt_or_rt = t.child(rt, SyntaxKind::DataType).unwrap_or(rt);
                        let dims: Vec<NodeId> = t
                            .children(dt_or_rt)
                            .filter(|&c| t.kind(c) == SyntaxKind::Dim)
                            .collect();
                        match dims.as_slice() {
                            [dim] => self.eval_dim_bounds(
                                effective_inst,
                                fn_scope_prefix,
                                &gen_consts,
                                &empty_locals,
                                &empty_typedefs,
                                fn_tree,
                                *dim,
                            ),
                            _ => None,
                        }
                    })
                } else {
                    None
                };
                let rslot = self.alloc_local_slot(rw, r4);
                sub_locals.insert(
                    raw_name,
                    LocalInfo {
                        slot: rslot,
                        ty: ret_ty.clone(),
                        packed_bounds: ret_bounds,
                        cval: None,
                    },
                );
                (Some(rslot), rw, rs, r4, Some(ret_ty))
            }
        };

        let sub_id = SubroutineId(self.design.subroutines.len() as u32);
        self.sub_cache.insert(cache_key, sub_id);
        let sub_loc = self.node_loc(fn_tree, fn_node);
        self.design.subroutine_locs.push(sub_loc);
        self.design.subroutines.push(SubroutineDecl {
            id: sub_id,
            name: sub_name,
            is_task,
            is_automatic,
            params,
            ret_slot,
            ret_width,
            ret_signed,
            ret_four_state,
            static_locals: Vec::new(),
            body: Stmt::Noop,
        });

        let mut sub_ctx = SubLoweringCtx {
            is_automatic,
            ret_ty: ret_ty_opt,
            static_locals: Vec::new(),
        };
        let mut local_typedefs = BTreeMap::new();
        let body_node = self.trees[fn_tree].child(fn_node, SyntaxKind::Body);
        let body = if let Some(bn) = body_node {
            self.lower_stmt(
                effective_inst,
                fn_scope_prefix,
                &gen_consts,
                &mut sub_locals,
                &mut local_typedefs,
                Some(&mut sub_ctx),
                fn_tree,
                bn,
            )?
        } else {
            Stmt::Noop
        };

        self.design.subroutines[sub_id.0 as usize].static_locals = sub_ctx.static_locals;
        self.design.subroutines[sub_id.0 as usize].body = body;
        Ok(sub_id)
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        local_typedefs: &mut BTreeMap<String, RtlType>,
        mut sub_ctx: Option<&mut SubLoweringCtx>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let trees = self.trees;
        let tree = &trees[tree_idx];
        match tree.kind(node) {
            SyntaxKind::EmptyStmt | SyntaxKind::ImportDecl => Ok(Stmt::Noop),
            SyntaxKind::SeqBlock | SyntaxKind::Body => {
                let mut saved_locals = locals.clone();
                let mut saved_typedefs = local_typedefs.clone();
                let mut out = Vec::new();
                for child in tree.children(node) {
                    let ck = tree.kind(child);
                    if matches!(
                        ck,
                        SyntaxKind::Attribute
                            | SyntaxKind::Name
                            | SyntaxKind::EndLabel
                            | SyntaxKind::StmtLabel
                    ) {
                        continue;
                    }
                    let stmt = self.lower_stmt(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        &mut saved_locals,
                        &mut saved_typedefs,
                        sub_ctx.as_deref_mut(),
                        tree_idx,
                        child,
                    )?;
                    if stmt != Stmt::Noop {
                        out.push(stmt);
                    }
                }
                Ok(if out.len() == 1 {
                    out.into_iter().next().unwrap_or(Stmt::Noop)
                } else {
                    Stmt::Block(out)
                })
            }
            SyntaxKind::DataDecl => self.lower_local_decl(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                sub_ctx,
                true,
                tree_idx,
                node,
            ),
            SyntaxKind::ParamDecl => self.lower_local_param_decl(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                sub_ctx,
                tree_idx,
                node,
            ),
            SyntaxKind::TypedefDecl => {
                if let (Some(dt), Some(nm)) = (
                    tree.child(node, SyntaxKind::DataType),
                    tree.child(node, SyntaxKind::Name),
                ) {
                    let name = bare_text(tree, nm).trim().to_string();
                    let mut arena = ExprArena::new();
                    let mut binder = ExprBinder::new(
                        self.trees,
                        self.elab,
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        &mut arena,
                    );
                    for (k, v) in local_typedefs.iter() {
                        binder.local_typedefs.insert(k.clone(), v.clone());
                    }
                    if let Some(ty) =
                        binder.eval_simple_dtype(tree_idx, dt, Some(inst_id), scope_prefix)
                    {
                        local_typedefs.insert(name, ty);
                    }
                }
                Ok(Stmt::Noop)
            }
            SyntaxKind::ReturnStmt => {
                let expr_opt = tree
                    .children(node)
                    .find(|&c| tree.kind(c) != SyntaxKind::Attribute);
                let val_opt = match expr_opt {
                    Some(en) => {
                        let ret_ty = sub_ctx.as_ref().and_then(|s| s.ret_ty.clone());
                        Some(match ret_ty {
                            Some(ref ty) => self.bind_and_lower_assigned_expr(
                                inst_id,
                                scope_prefix,
                                gen_consts,
                                locals,
                                local_typedefs,
                                tree_idx,
                                en,
                                ty,
                            )?,
                            None => self.bind_and_lower_self_expr(
                                inst_id,
                                scope_prefix,
                                gen_consts,
                                locals,
                                local_typedefs,
                                tree_idx,
                                en,
                            )?,
                        })
                    }
                    None => None,
                };
                let loc = self.node_loc(tree_idx, node);
                let summary = readable_node_text(&self.trees[tree_idx], node);
                Ok(self.wrap_stmt(loc, summary, Stmt::Return(val_opt)))
            }
            SyntaxKind::TimedStmt => self.lower_timed_stmt(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                sub_ctx,
                tree_idx,
                node,
            ),
            SyntaxKind::ExprStmt => {
                let inner = tree
                    .children(node)
                    .find(|&c| tree.kind(c) != SyntaxKind::Attribute);
                let Some(inner) = inner else {
                    return Ok(Stmt::Noop);
                };
                self.lower_expr_stmt(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    inner,
                )
            }
            SyntaxKind::IfStmt => {
                let mut children = tree.children(node).filter(|&c| {
                    !matches!(tree.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel)
                });
                let cond_node = children.next().ok_or_else(|| {
                    SimError::UnsupportedConstruct("malformed if statement".to_string())
                })?;
                let then_node = children.next().ok_or_else(|| {
                    SimError::UnsupportedConstruct(
                        "missing then branch in if statement".to_string(),
                    )
                })?;
                let else_clause = children.find(|&c| tree.kind(c) == SyntaxKind::ElseClause);
                let cond = self.bind_and_lower_cond_expr(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    cond_node,
                )?;
                let then_branch = Box::new(self.lower_stmt(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    sub_ctx.as_deref_mut(),
                    tree_idx,
                    then_node,
                )?);
                let else_branch = if let Some(ec) = else_clause {
                    let en = tree
                        .children(ec)
                        .find(|&c| tree.kind(c) != SyntaxKind::Attribute);
                    match en {
                        Some(n) => Some(Box::new(self.lower_stmt(
                            inst_id,
                            scope_prefix,
                            gen_consts,
                            locals,
                            local_typedefs,
                            sub_ctx,
                            tree_idx,
                            n,
                        )?)),
                        None => None,
                    }
                } else {
                    None
                };
                let mut if_loc = self.node_loc(tree_idx, cond_node);
                if if_loc.is_unknown() {
                    if_loc = self.node_loc(tree_idx, node);
                }
                let cond_summary =
                    strip_outer_parens(&readable_node_text(&self.trees[tree_idx], cond_node))
                        .to_string();
                Ok(self.wrap_stmt(
                    if_loc,
                    cond_summary,
                    Stmt::If {
                        cond,
                        then_branch,
                        else_branch,
                    },
                ))
            }
            SyntaxKind::CaseStmt => self.lower_case_stmt(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                sub_ctx,
                tree_idx,
                node,
            ),
            SyntaxKind::LoopStmt => self.lower_loop_stmt(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                sub_ctx,
                tree_idx,
                node,
            ),
            other => Err(SimError::UnsupportedConstruct(format!(
                "statement kind {other:?} is not supported"
            ))),
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_local_decl(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        mut sub_ctx: Option<&mut SubLoweringCtx>,
        allow_static_local: bool,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let trees = self.trees;
        let tree = &trees[tree_idx];
        let own = own_toks(tree, node);
        if own
            .iter()
            .any(|&t| matches!(t, "input" | "output" | "inout" | "ref"))
        {
            // Non-ANSI subroutine port declarations inside `Body` are already bound via formals.
            return Ok(Stmt::Noop);
        }
        let has_explicit_automatic = own.contains(&"automatic");
        let explicit_dt = tree.child(node, SyntaxKind::DataType);

        let mut stmts = Vec::new();
        for decl in tree
            .children(node)
            .filter(|&c| tree.kind(c) == SyntaxKind::Declarator)
        {
            let name = tree
                .child(decl, SyntaxKind::Name)
                .map(|n| bare_text(tree, n).trim().to_string())
                .unwrap_or_default();
            if name.is_empty() {
                continue;
            }
            let clean_name = name.strip_prefix('\\').unwrap_or(&name).to_string();

            let mut arena = ExprArena::new();
            let mut binder = ExprBinder::new(
                self.trees,
                self.elab,
                inst_id,
                scope_prefix,
                gen_consts,
                &mut arena,
            );
            for (k, v) in local_typedefs {
                binder.local_typedefs.insert(k.clone(), v.clone());
            }
            let ty = binder
                .resolve_subroutine_dtype(
                    tree_idx,
                    explicit_dt,
                    Some(decl),
                    Some(inst_id),
                    scope_prefix,
                )
                .ok_or_else(|| {
                    let msg = binder
                        .diags
                        .into_iter()
                        .map(|d| d.message)
                        .collect::<Vec<_>>()
                        .join("; ");
                    SimError::UnsupportedConstruct(format!(
                        "failed to resolve local '{clean_name}' type: {msg}"
                    ))
                })?;
            let Some((width, signed, four_state)) = ty.integral_shape() else {
                return Err(SimError::UnsupportedConstruct(format!(
                    "local variable '{clean_name}' has non-packed type {ty:?}"
                )));
            };
            let packed_bounds = if matches!(ty, RtlType::Integral { .. }) {
                explicit_dt.and_then(|dt| {
                    let dt_dims: Vec<NodeId> = tree
                        .children(dt)
                        .filter(|&c| tree.kind(c) == SyntaxKind::Dim)
                        .collect();
                    match dt_dims.as_slice() {
                        [dim] => self.eval_dim_bounds(
                            inst_id,
                            scope_prefix,
                            gen_consts,
                            locals,
                            local_typedefs,
                            tree_idx,
                            *dim,
                        ),
                        _ => None,
                    }
                })
            } else {
                None
            };

            let init_node = tree
                .children(decl)
                .find(|&c| !matches!(tree.kind(c), SyntaxKind::Name | SyntaxKind::Dim));
            let init = match init_node {
                Some(en) => Some(self.bind_and_lower_assigned_expr(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    en,
                    &ty,
                )?),
                None => None,
            };
            let slot = self.alloc_local_slot(width, four_state);
            locals.insert(
                clean_name,
                LocalInfo {
                    slot,
                    ty,
                    packed_bounds,
                    cval: None,
                },
            );
            if let Some(ctx) = sub_ctx.as_deref_mut() {
                if allow_static_local
                    && (own.contains(&"static") || (!ctx.is_automatic && !has_explicit_automatic))
                {
                    ctx.static_locals.push((slot, width, signed, four_state));
                }
            }
            stmts.push(Stmt::LocalDecl {
                slot,
                width,
                signed,
                four_state,
                init,
            });
        }

        let raw = if stmts.len() == 1 {
            stmts.into_iter().next().unwrap_or(Stmt::Noop)
        } else {
            Stmt::Block(stmts)
        };
        let loc = self.node_loc(tree_idx, node);
        let summary = readable_node_text(&self.trees[tree_idx], node);
        Ok(self.wrap_stmt(loc, summary, raw))
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_local_param_decl(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        mut sub_ctx: Option<&mut SubLoweringCtx>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let trees = self.trees;
        let tree = &trees[tree_idx];
        let explicit_dt = tree.child(node, SyntaxKind::DataType);
        let explicit_ty = if let Some(dt) = explicit_dt {
            let mut arena = ExprArena::new();
            let mut binder = ExprBinder::new(
                self.trees,
                self.elab,
                inst_id,
                scope_prefix,
                gen_consts,
                &mut arena,
            );
            for (k, v) in local_typedefs {
                binder.local_typedefs.insert(k.clone(), v.clone());
            }
            binder.eval_simple_dtype(tree_idx, dt, Some(inst_id), scope_prefix)
        } else {
            None
        };

        let mut stmts = Vec::new();
        for decl in tree
            .children(node)
            .filter(|&c| tree.kind(c) == SyntaxKind::Declarator)
        {
            let name = tree
                .child(decl, SyntaxKind::Name)
                .map(|n| bare_text(tree, n).trim().to_string())
                .unwrap_or_default();
            if name.is_empty() {
                continue;
            }
            let clean_name = name.strip_prefix('\\').unwrap_or(&name).to_string();
            let init_node = tree
                .children(decl)
                .find(|&c| !matches!(tree.kind(c), SyntaxKind::Name | SyntaxKind::Dim));
            let Some(en) = init_node else {
                continue;
            };
            let mut arena = ExprArena::new();
            let mut binder = ExprBinder::new(
                self.trees,
                self.elab,
                inst_id,
                scope_prefix,
                gen_consts,
                &mut arena,
            );
            populate_binder_locals(&mut binder, locals, local_typedefs);
            let eid_opt = match &explicit_ty {
                Some(ty) => binder.bind_assigned(tree_idx, en, ty),
                None => binder.bind_self(tree_idx, en),
            };
            let Some(eid) = eid_opt else {
                let msg = binder
                    .diags
                    .into_iter()
                    .map(|d| d.message)
                    .collect::<Vec<_>>()
                    .join("; ");
                return Err(SimError::UnsupportedConstruct(format!(
                    "failed to bind localparam '{clean_name}': {msg}"
                )));
            };
            let ty = explicit_ty
                .clone()
                .unwrap_or_else(|| arena.get(eid).ty.clone());
            let cval = arena.get(eid).cval.clone();
            let Some((width, signed, four_state)) = ty.integral_shape() else {
                return Err(SimError::UnsupportedConstruct(format!(
                    "non-packed localparam '{clean_name}' is not supported"
                )));
            };
            let init_expr = self.lower_bound_expr(&arena, eid)?;
            let slot = self.alloc_local_slot(width, four_state);
            locals.insert(
                clean_name,
                LocalInfo {
                    slot,
                    ty,
                    packed_bounds: None,
                    cval,
                },
            );
            if let Some(ctx) = sub_ctx.as_deref_mut() {
                if !ctx.is_automatic {
                    ctx.static_locals.push((slot, width, signed, four_state));
                }
            }
            stmts.push(Stmt::LocalDecl {
                slot,
                width,
                signed,
                four_state,
                init: Some(init_expr),
            });
        }
        let raw = if stmts.len() == 1 {
            stmts.into_iter().next().unwrap_or(Stmt::Noop)
        } else {
            Stmt::Block(stmts)
        };
        let loc = self.node_loc(tree_idx, node);
        let summary = readable_node_text(&self.trees[tree_idx], node);
        Ok(self.wrap_stmt(loc, summary, raw))
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_timed_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        local_typedefs: &mut BTreeMap<String, RtlType>,
        sub_ctx: Option<&mut SubLoweringCtx>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let trees = self.trees;
        let tree = &trees[tree_idx];
        let mut children = tree
            .children(node)
            .filter(|&c| !matches!(tree.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel));
        let tc_node = children.next().ok_or_else(|| {
            SimError::UnsupportedConstruct("missing timing control in timed statement".to_string())
        })?;
        let body_node = children.next();

        let body = match body_node {
            Some(bn) => self.lower_stmt(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                sub_ctx,
                tree_idx,
                bn,
            )?,
            None => Stmt::Noop,
        };

        let first_tok = first_token_text(tree, tc_node).unwrap_or("");
        if first_tok == "#" {
            let delay_expr_node = tree
                .children(tc_node)
                .find(|&c| tree.kind(c) != SyntaxKind::Attribute);
            let ticks = if let Some(dn) = delay_expr_node {
                self.bind_and_lower_self_expr(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    dn,
                )?
            } else {
                let num_text = second_token_text(tree, tc_node).unwrap_or("0");
                let parsed = num_text.trim().parse::<u64>().unwrap_or(0);
                SimExpr::Const(Logic4::from_u64(64, false, parsed))
            };
            let loc = self.node_loc(tree_idx, node);
            return Ok(self.wrap_stmt(
                loc,
                readable_node_text(&self.trees[tree_idx], node),
                Stmt::Delay {
                    ticks,
                    body: Box::new(body),
                },
            ));
        }

        if first_tok == "@" {
            let mut events = Vec::new();
            let tc_text = bare_text(tree, tc_node);
            if tc_text.contains('*') && tree.child(tc_node, SyntaxKind::EventExpr).is_none() {
                // `@*` / `@(*)` implicit combinational sensitivity: every signal read transitively.
                let mut reads = Vec::new();
                let mut writes = Vec::new();
                let mut array_reads = Vec::new();
                let mut array_writes = Vec::new();
                self.design.collect_io_transitive(
                    &body,
                    &mut reads,
                    &mut writes,
                    &mut array_reads,
                    &mut array_writes,
                );
                reads.sort_unstable();
                reads.dedup();
                for sig in reads {
                    events.push(SensitivityItem {
                        signal: sig,
                        edge: EdgeKind::Any,
                    });
                }
                let loc = self.node_loc(tree_idx, node);
                return Ok(self.wrap_stmt(
                    loc,
                    readable_node_text(&self.trees[tree_idx], tc_node),
                    Stmt::EventWait {
                        events,
                        body: Box::new(body),
                    },
                ));
            }

            let mut ev_nodes: Vec<NodeId> = tree
                .children(tc_node)
                .filter(|&c| tree.kind(c) == SyntaxKind::EventExpr)
                .collect();
            if ev_nodes.is_empty() {
                if let Some(expr_n) = tree
                    .children(tc_node)
                    .find(|&c| tree.kind(c) != SyntaxKind::Attribute)
                {
                    ev_nodes.push(expr_n);
                }
            }

            for ev_n in ev_nodes {
                let (edge, expr_n) = if tree.kind(ev_n) == SyntaxKind::EventExpr {
                    let edge_kw = first_token_text(tree, ev_n).unwrap_or("");
                    let edge = match edge_kw {
                        "posedge" => EdgeKind::Posedge,
                        "negedge" => EdgeKind::Negedge,
                        "edge" => EdgeKind::Edge,
                        _ => EdgeKind::Any,
                    };
                    let expr_child = tree
                        .children(ev_n)
                        .find(|&c| tree.kind(c) != SyntaxKind::Attribute)
                        .ok_or_else(|| {
                            SimError::UnsupportedConstruct("empty event expression".to_string())
                        })?;
                    (edge, expr_child)
                } else {
                    (EdgeKind::Any, ev_n)
                };

                let lowered = self.bind_and_lower_self_expr(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    expr_n,
                )?;
                let mut sigs = Vec::new();
                lowered.collect_reads(&mut sigs);
                sigs.sort_unstable();
                sigs.dedup();
                for sig in sigs {
                    events.push(SensitivityItem { signal: sig, edge });
                }
            }
            let loc = self.node_loc(tree_idx, node);
            return Ok(self.wrap_stmt(
                loc,
                readable_node_text(&self.trees[tree_idx], tc_node),
                Stmt::EventWait {
                    events,
                    body: Box::new(body),
                },
            ));
        }

        Err(SimError::UnsupportedConstruct(format!(
            "timing control '{first_tok}' is not supported"
        )))
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_expr_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let trees = self.trees;
        let tree = &trees[tree_idx];
        match tree.kind(node) {
            SyntaxKind::BinaryExpr => {
                if let Some((lhs_node, op, rhs_node)) = split_binary_expr(tree, node) {
                    let nonblocking = match op {
                        "<=" => true,
                        "=" => false,
                        "+=" | "-=" | "&=" | "|=" | "^=" => {
                            let (lhs, lhs_ty) = self.lower_lhs_node(
                                inst_id,
                                scope_prefix,
                                gen_consts,
                                locals,
                                local_typedefs,
                                tree_idx,
                                lhs_node,
                            )?;
                            let lhs_read = self.bind_and_lower_assigned_expr(
                                inst_id,
                                scope_prefix,
                                gen_consts,
                                locals,
                                local_typedefs,
                                tree_idx,
                                lhs_node,
                                &lhs_ty,
                            )?;
                            let rhs_val = self.bind_and_lower_assigned_expr(
                                inst_id,
                                scope_prefix,
                                gen_consts,
                                locals,
                                local_typedefs,
                                tree_idx,
                                rhs_node,
                                &lhs_ty,
                            )?;
                            let bin = match op {
                                "+=" => SimBinaryOp::Add,
                                "-=" => SimBinaryOp::Sub,
                                "&=" => SimBinaryOp::BitAnd,
                                "|=" => SimBinaryOp::BitOr,
                                _ => SimBinaryOp::BitXor,
                            };
                            let loc = self.node_loc(tree_idx, node);
                            return Ok(self.wrap_stmt(
                                loc,
                                readable_node_text(&self.trees[tree_idx], node),
                                Stmt::Assign {
                                    lhs,
                                    rhs: SimExpr::Binary {
                                        op: bin,
                                        lhs: Box::new(lhs_read),
                                        rhs: Box::new(rhs_val),
                                    },
                                    nonblocking: false,
                                },
                            ));
                        }
                        other => {
                            return Err(SimError::UnsupportedConstruct(format!(
                                "assignment operator '{other}'"
                            )));
                        }
                    };
                    // Check if LHS is a whole unpacked array (`mem = '{...}` or `mem = other_mem`).
                    if let Some(stmt) = self.try_lower_whole_array_assign(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        local_typedefs,
                        tree_idx,
                        lhs_node,
                        rhs_node,
                        nonblocking,
                    )? {
                        let loc = self.node_loc(tree_idx, node);
                        return Ok(self.wrap_stmt(
                            loc,
                            readable_node_text(&self.trees[tree_idx], node),
                            stmt,
                        ));
                    }
                    let (lhs, lhs_ty) = self.lower_lhs_node(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        local_typedefs,
                        tree_idx,
                        lhs_node,
                    )?;
                    let rhs = self.bind_and_lower_assigned_expr(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        local_typedefs,
                        tree_idx,
                        rhs_node,
                        &lhs_ty,
                    )?;
                    let loc = self.node_loc(tree_idx, node);
                    return Ok(self.wrap_stmt(
                        loc,
                        readable_node_text(&self.trees[tree_idx], node),
                        Stmt::Assign {
                            lhs,
                            rhs,
                            nonblocking,
                        },
                    ));
                }
                Ok(Stmt::Noop)
            }
            SyntaxKind::PostfixExpr | SyntaxKind::PrefixExpr => {
                let text = bare_text(tree, node);
                let is_inc = text.contains("++");
                let is_dec = text.contains("--");
                if is_inc || is_dec {
                    let target_node = tree.children(node).next().ok_or_else(|| {
                        SimError::UnsupportedConstruct("malformed ++/--".to_string())
                    })?;
                    let (lhs, lhs_ty) = self.lower_lhs_node(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        local_typedefs,
                        tree_idx,
                        target_node,
                    )?;
                    let cur = self.bind_and_lower_assigned_expr(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        local_typedefs,
                        tree_idx,
                        target_node,
                        &lhs_ty,
                    )?;
                    let (w, s, _) = lhs_ty.integral_shape().unwrap_or((32, true, false));
                    let one = SimExpr::Const(Logic4::from_u64(w, s, 1));
                    let op = if is_inc {
                        SimBinaryOp::Add
                    } else {
                        SimBinaryOp::Sub
                    };
                    let loc = self.node_loc(tree_idx, node);
                    return Ok(self.wrap_stmt(
                        loc,
                        readable_node_text(&self.trees[tree_idx], node),
                        Stmt::Assign {
                            lhs,
                            rhs: SimExpr::Binary {
                                op,
                                lhs: Box::new(cur),
                                rhs: Box::new(one),
                            },
                            nonblocking: false,
                        },
                    ));
                }
                Ok(Stmt::Noop)
            }
            SyntaxKind::CallExpr
            | SyntaxKind::NameExpr
            | SyntaxKind::ScopedExpr
            | SyntaxKind::MemberExpr => self.lower_sys_call_stmt(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                tree_idx,
                node,
            ),
            SyntaxKind::CastExpr => {
                let kids: Vec<NodeId> = tree
                    .children(node)
                    .filter(|&c| tree.kind(c) != SyntaxKind::Attribute)
                    .collect();
                if kids.len() >= 2 && bare_text(tree, kids[0]).trim() == "void" {
                    let mut inner = kids[1];
                    while tree.kind(inner) == SyntaxKind::ParenExpr {
                        if let Some(sub) = tree
                            .children(inner)
                            .find(|&c| tree.kind(c) != SyntaxKind::Attribute)
                        {
                            inner = sub;
                        } else {
                            break;
                        }
                    }
                    if matches!(
                        tree.kind(inner),
                        SyntaxKind::CallExpr
                            | SyntaxKind::NameExpr
                            | SyntaxKind::ScopedExpr
                            | SyntaxKind::MemberExpr
                    ) {
                        return self.lower_sys_call_stmt(
                            inst_id,
                            scope_prefix,
                            gen_consts,
                            locals,
                            local_typedefs,
                            tree_idx,
                            inner,
                        );
                    }
                    let expr = self.bind_and_lower_self_expr(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        local_typedefs,
                        tree_idx,
                        inner,
                    )?;
                    if let SimExpr::Call { sub, args } = expr {
                        let loc = self.node_loc(tree_idx, node);
                        return Ok(self.wrap_stmt(
                            loc,
                            readable_node_text(&self.trees[tree_idx], node),
                            Stmt::Call { sub, args },
                        ));
                    }
                    return Ok(Stmt::Noop);
                }
                Err(SimError::UnsupportedConstruct(
                    "cast expression statement requires void'(...)".to_string(),
                ))
            }
            other => Err(SimError::UnsupportedConstruct(format!(
                "expression statement {other:?}"
            ))),
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn try_lower_whole_array_assign(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        lhs_node: NodeId,
        rhs_node: NodeId,
        nonblocking: bool,
    ) -> SimResult<Option<Stmt>> {
        let mut lhs_arena = ExprArena::new();
        let mut lhs_binder = ExprBinder::new(
            self.trees,
            self.elab,
            inst_id,
            scope_prefix,
            gen_consts,
            &mut lhs_arena,
        );
        populate_binder_locals(&mut lhs_binder, locals, local_typedefs);
        let Some(lhs_eid) = lhs_binder.bind_self(tree_idx, lhs_node) else {
            return Ok(None);
        };
        let lhs_ty = lhs_arena.get(lhs_eid).ty.clone();
        if !matches!(lhs_ty, RtlType::UnpackedArray { .. }) {
            return Ok(None);
        }
        let ExprKind::Symbol(sym_id) = lhs_arena.get(lhs_eid).kind else {
            return Ok(None);
        };
        let Some(&arr_id) = self.sym_to_array.get(&sym_id) else {
            return Ok(None);
        };

        let mut rhs_arena = ExprArena::new();
        let rhs_eid = self
            .bind_expr_into_arena(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                tree_idx,
                rhs_node,
                BindMode::Assigned(&lhs_ty),
                &mut rhs_arena,
            )
            .map_err(|e| match e {
                SimError::UnsupportedConstruct(msg) => SimError::UnsupportedConstruct(format!(
                    "array assignment binding failed: {msg}"
                )),
                other => other,
            })?;
        let dims = self.design.arrays[arr_id.0 as usize].dims.clone();
        let mut stmts = Vec::new();
        self.lower_unpacked_array_assign(
            arr_id,
            &dims,
            &[],
            &rhs_arena,
            rhs_eid,
            nonblocking,
            &mut stmts,
        )?;
        Ok(Some(if stmts.len() == 1 {
            stmts.into_iter().next().unwrap_or(Stmt::Noop)
        } else {
            Stmt::Block(stmts)
        }))
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_sys_call_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let trees = self.trees;
        let tree = &trees[tree_idx];
        let callee_node = if tree.kind(node) == SyntaxKind::CallExpr {
            tree.children(node).next().unwrap_or(node)
        } else {
            node
        };
        let callee = bare_text(tree, callee_node).trim().to_string();
        let arg_list = tree.child(node, SyntaxKind::ArgList);
        let arg_nodes: Vec<NodeId> = arg_list
            .map(|al| {
                tree.children(al)
                    .filter(|&a| tree.kind(a) == SyntaxKind::Arg)
                    .filter_map(|a| tree.children(a).next())
                    .collect()
            })
            .unwrap_or_default();

        let stmt = match callee.as_str() {
            "$finish" => Ok(Stmt::Finish),
            "$stop" => Ok(Stmt::Stop),
            "$dumpfile" => {
                let path = arg_nodes.first().map_or_else(
                    || "dump.vcd".to_string(),
                    |&n| unquote_sv_string(&bare_text(tree, n)),
                );
                Ok(Stmt::DumpFile(path))
            }
            "$dumpvars" => Ok(Stmt::DumpVars),
            "$display" | "$write" | "$strobe" => {
                let kind = match callee.as_str() {
                    "$write" => DisplayKind::Write,
                    "$strobe" => DisplayKind::Strobe,
                    _ => DisplayKind::Display,
                };
                let mut args = Vec::with_capacity(arg_nodes.len());
                for an in arg_nodes {
                    let raw = bare_text(tree, an);
                    let trimmed = raw.trim();
                    if tree.kind(an) == SyntaxKind::Literal && trimmed.starts_with('"') {
                        args.push(FormatArg::Literal(unquote_sv_string(trimmed)));
                    } else if trimmed == "$time" || trimmed == "$stime" || trimmed == "$realtime" {
                        args.push(FormatArg::Expr(SimExpr::SysTime));
                    } else {
                        let expr = self.bind_and_lower_self_expr(
                            inst_id,
                            scope_prefix,
                            gen_consts,
                            locals,
                            local_typedefs,
                            tree_idx,
                            an,
                        )?;
                        args.push(FormatArg::Expr(expr));
                    }
                }
                Ok(Stmt::Display { kind, args })
            }
            "$readmemh" | "$readmemb" => {
                let hex = callee == "$readmemh";
                if !(2..=4).contains(&arg_nodes.len()) {
                    return Err(SimError::Elaborate(format!(
                        "{callee} requires 2 to 4 arguments, got {}",
                        arg_nodes.len()
                    )));
                }
                let path_node = arg_nodes[0];
                let raw_path = bare_text(tree, path_node);
                let trimmed_path = raw_path.trim();
                let path = if tree.kind(path_node) == SyntaxKind::Literal
                    && trimmed_path.starts_with('"')
                {
                    unquote_sv_string(trimmed_path)
                } else {
                    // Try evaluating constant packed string expression (`localparam [8*N-1:0]`).
                    let mut arena = ExprArena::new();
                    let mut binder = ExprBinder::new(
                        self.trees,
                        self.elab,
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        &mut arena,
                    );
                    populate_binder_locals(&mut binder, locals, local_typedefs);
                    let Some(eid) = binder.bind_self(tree_idx, path_node) else {
                        return Err(SimError::UnsupportedConstruct(format!(
                            "{callee} filename must be a string literal"
                        )));
                    };
                    let Some(cv) = arena.get(eid).cval.as_ref() else {
                        return Err(SimError::UnsupportedConstruct(format!(
                            "{callee} filename must be a constant string literal"
                        )));
                    };
                    cval_to_ascii_string(cv)
                };

                let mut mem_arena = ExprArena::new();
                let mut mem_binder = ExprBinder::new(
                    self.trees,
                    self.elab,
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    &mut mem_arena,
                );
                populate_binder_locals(&mut mem_binder, locals, local_typedefs);
                let Some(mem_eid) = mem_binder.bind_self(tree_idx, arg_nodes[1]) else {
                    let msg = mem_binder
                        .diags
                        .into_iter()
                        .map(|d| d.message)
                        .collect::<Vec<_>>()
                        .join("; ");
                    return Err(SimError::UnsupportedConstruct(format!(
                        "failed to bind {callee} memory argument: {msg}"
                    )));
                };
                let ExprKind::Symbol(sym_id) = mem_arena.get(mem_eid).kind else {
                    return Err(SimError::UnsupportedConstruct(format!(
                        "{callee} memory argument must be an unpacked array symbol"
                    )));
                };
                let array = self.sym_to_array.get(&sym_id).copied().ok_or_else(|| {
                    SimError::UnsupportedConstruct(format!(
                        "{callee} target '{}' is not a lowered unpacked array",
                        self.elab.symbols[sym_id.0 as usize].full_path
                    ))
                })?;

                let start = match arg_nodes.get(2) {
                    Some(&sn) => Some(self.bind_and_lower_self_expr(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        local_typedefs,
                        tree_idx,
                        sn,
                    )?),
                    None => None,
                };
                let finish = match arg_nodes.get(3) {
                    Some(&fn_) => Some(self.bind_and_lower_self_expr(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        local_typedefs,
                        tree_idx,
                        fn_,
                    )?),
                    None => None,
                };
                Ok(Stmt::ReadMem {
                    hex,
                    path,
                    array,
                    start,
                    finish,
                })
            }
            _ if callee.starts_with('$') => Err(SimError::UnsupportedConstruct(format!(
                "system task '{callee}' is not supported"
            ))),
            _ => {
                // User-defined `task` or `function` call statement (`ExprBinder::bind_self` rejects tasks).
                let resolved = match tree.kind(callee_node) {
                    SyntaxKind::NameExpr => {
                        let clean = callee.strip_prefix('\\').unwrap_or(&callee);
                        if let Some(home) = enclosing_package(tree, callee_node) {
                            self.elab.resolve_subroutine_in_package(&home, clean)
                        } else {
                            self.elab
                                .resolve_subroutine(inst_id, scope_prefix, None, clean)
                        }
                    }
                    SyntaxKind::ScopedExpr => {
                        let toks: Vec<&str> = tree
                            .token_range(callee_node)
                            .into_iter()
                            .map(|ti| &*tree.tokens[ti as usize].text)
                            .collect();
                        if let [pkg, "::", nm] = toks.as_slice() {
                            let clean = nm.strip_prefix('\\').unwrap_or(nm);
                            self.elab
                                .resolve_subroutine(inst_id, scope_prefix, Some(pkg), clean)
                        } else {
                            None
                        }
                    }
                    SyntaxKind::MemberExpr => {
                        if let Some(full_path) = self.eval_hier_member_path(
                            inst_id,
                            scope_prefix,
                            gen_consts,
                            locals,
                            local_typedefs,
                            tree_idx,
                            callee_node,
                        ) {
                            self.resolve_hier_subroutine(inst_id, scope_prefix, &full_path)
                        } else {
                            None
                        }
                    }
                    _ => None,
                };
                let Some((sub_kind, sub_tree, sub_node, sub_inst, sub_prefix)) = resolved else {
                    return Err(SimError::UnsupportedConstruct(format!(
                        "undeclared subroutine '{callee}'"
                    )));
                };

                let sub_id = self.ensure_subroutine_lowered(
                    sub_kind,
                    sub_tree,
                    sub_node,
                    sub_inst,
                    &sub_prefix,
                )?;
                let formals = extract_subroutine_formals(&self.trees[sub_tree], sub_node);
                let formal_names: Vec<&str> = formals.iter().map(|f| f.name.as_str()).collect();
                let slots = parse_arg_list_slots(tree, arg_list);
                let mut diags = Vec::new();
                let tok = tree.token_bounds(node).map_or(0, |(t, _)| t);
                let loc = svlang::semantic::Locator::default().loc(tree_idx, tree, tok);
                let Some(mapped) = resolve_call_arg_map(
                    &slots,
                    &formal_names,
                    &format!("subroutine '{callee}'"),
                    loc,
                    &mut diags,
                ) else {
                    let msg = diags
                        .into_iter()
                        .map(|d| d.message)
                        .collect::<Vec<_>>()
                        .join("; ");
                    return Err(SimError::Elaborate(format!(
                        "invalid arguments in call to '{callee}': {msg}"
                    )));
                };

                let sub_effective_inst = sub_inst.unwrap_or(self.elab.tops[0]);
                let sub_gen_consts: Vec<(String, CVal)> = if let Some(si) = sub_inst {
                    self.elab.instances[si.0 as usize]
                        .items
                        .iter()
                        .find(|it| {
                            it.kind == sub_kind
                                && it.tree == sub_tree
                                && it.node == sub_node
                                && it.scope_prefix == sub_prefix
                        })
                        .map(|it| it.gen_consts.clone())
                        .unwrap_or_default()
                } else {
                    Vec::new()
                };

                let mut call_args = Vec::with_capacity(formals.len());
                for (i, formal) in formals.iter().enumerate() {
                    let mut fty_arena = ExprArena::new();
                    let mut fty_binder = ExprBinder::new(
                        self.trees,
                        self.elab,
                        sub_effective_inst,
                        &sub_prefix,
                        &sub_gen_consts,
                        &mut fty_arena,
                    );
                    let fty = fty_binder
                        .resolve_subroutine_dtype(
                            sub_tree,
                            formal.dtype,
                            formal.decl,
                            sub_inst,
                            &sub_prefix,
                        )
                        .ok_or_else(|| {
                            SimError::UnsupportedConstruct(format!(
                                "failed to resolve formal '{}' type in '{callee}'",
                                formal.name
                            ))
                        })?;

                    let arg = match formal.dir {
                        PortDir::Input => {
                            let expr = if let Some(arg_n) = mapped[i] {
                                self.bind_and_lower_assigned_expr(
                                    inst_id,
                                    scope_prefix,
                                    gen_consts,
                                    locals,
                                    local_typedefs,
                                    tree_idx,
                                    arg_n,
                                    &fty,
                                )?
                            } else if let Some(def_n) = formal.default_expr {
                                self.bind_and_lower_assigned_expr(
                                    sub_effective_inst,
                                    &sub_prefix,
                                    &sub_gen_consts,
                                    &BTreeMap::new(),
                                    &BTreeMap::new(),
                                    sub_tree,
                                    def_n,
                                    &fty,
                                )?
                            } else {
                                return Err(SimError::Elaborate(format!(
                                    "missing argument '{}' in call to '{callee}'",
                                    formal.name
                                )));
                            };
                            CallArg {
                                expr: Some(expr),
                                target: None,
                            }
                        }
                        PortDir::Output => {
                            let target = if let Some(arg_n) = mapped[i] {
                                let (lhs, _) = self.lower_lhs_node(
                                    inst_id,
                                    scope_prefix,
                                    gen_consts,
                                    locals,
                                    local_typedefs,
                                    tree_idx,
                                    arg_n,
                                )?;
                                Some(lhs)
                            } else if formal.default_expr.is_some() {
                                None
                            } else {
                                return Err(SimError::Elaborate(format!(
                                    "missing output argument '{}' in call to '{callee}'",
                                    formal.name
                                )));
                            };
                            CallArg { expr: None, target }
                        }
                        PortDir::Inout | PortDir::Ref => {
                            let Some(arg_n) = mapped[i] else {
                                return Err(SimError::Elaborate(format!(
                                    "missing {} argument '{}' in call to '{callee}'",
                                    formal.dir.as_str(),
                                    formal.name
                                )));
                            };
                            let (lhs, _) = self.lower_lhs_node(
                                inst_id,
                                scope_prefix,
                                gen_consts,
                                locals,
                                local_typedefs,
                                tree_idx,
                                arg_n,
                            )?;
                            let expr = self.bind_and_lower_assigned_expr(
                                inst_id,
                                scope_prefix,
                                gen_consts,
                                locals,
                                local_typedefs,
                                tree_idx,
                                arg_n,
                                &fty,
                            )?;
                            CallArg {
                                expr: Some(expr),
                                target: Some(lhs),
                            }
                        }
                    };
                    call_args.push(arg);
                }

                Ok(Stmt::Call {
                    sub: sub_id,
                    args: call_args,
                })
            }
        }?;
        let loc = self.node_loc(tree_idx, node);
        let summary = readable_node_text(&self.trees[tree_idx], node);
        Ok(self.wrap_stmt(loc, summary, stmt))
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_case_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        local_typedefs: &mut BTreeMap<String, RtlType>,
        mut sub_ctx: Option<&mut SubLoweringCtx>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let trees = self.trees;
        let tree = &trees[tree_idx];
        let kind = tree
            .node(node)
            .children
            .iter()
            .find_map(|c| match *c {
                Child::Token(t) => match &*tree.tokens[t as usize].text {
                    "casez" => Some(CaseKind::CaseZ),
                    "casex" => Some(CaseKind::CaseX),
                    "case" => Some(CaseKind::Case),
                    _ => None,
                },
                Child::Node(_) => None,
            })
            .unwrap_or(CaseKind::Case);

        let mut child_iter = tree.node(node).children.iter().peekable();
        let mut disc_node = None;
        for c in &mut child_iter {
            if let Child::Node(n) = *c {
                if tree.kind(n) != SyntaxKind::Attribute {
                    disc_node = Some(n);
                    break;
                }
            }
        }
        let disc_node = disc_node
            .ok_or_else(|| SimError::UnsupportedConstruct("malformed case header".to_string()))?;
        let expr = self.bind_and_lower_self_expr(
            inst_id,
            scope_prefix,
            gen_consts,
            locals,
            local_typedefs,
            tree_idx,
            disc_node,
        )?;

        let disc_text =
            strip_outer_parens(&readable_node_text(&self.trees[tree_idx], disc_node)).to_string();
        let mut case_loc = self.node_loc(tree_idx, disc_node);
        if case_loc.is_unknown() {
            case_loc = self.node_loc(tree_idx, node);
        }

        let mut arms: Vec<(Vec<SimExpr>, Stmt)> = Vec::new();
        let mut arm_metas: Vec<(SourceLoc, String)> = Vec::new();
        let mut default: Option<Box<Stmt>> = None;
        let mut pending_pats: Vec<NodeId> = Vec::new();
        let mut seen_default = false;
        let mut expect_body = false;
        let mut default_tok: Option<u32> = None;

        for c in child_iter {
            match *c {
                Child::Token(ti) => {
                    let txt = &*tree.tokens[ti as usize].text;
                    if txt == "default" {
                        seen_default = true;
                        default_tok = Some(ti);
                    } else if txt == ":" {
                        expect_body = true;
                    }
                }
                Child::Node(n) => {
                    if tree.kind(n) == SyntaxKind::Attribute {
                        continue;
                    }
                    if expect_body || (seen_default && is_stmt_kind(tree.kind(n))) {
                        let body = self.lower_stmt(
                            inst_id,
                            scope_prefix,
                            gen_consts,
                            locals,
                            local_typedefs,
                            sub_ctx.as_deref_mut(),
                            tree_idx,
                            n,
                        )?;
                        if seen_default {
                            default = Some(Box::new(body));
                            seen_default = false;
                        } else {
                            let arm_loc = pending_pats
                                .first()
                                .map_or(case_loc, |&pn| self.node_loc(tree_idx, pn));
                            let arm_summary = pending_pats
                                .iter()
                                .map(|&pn| readable_node_text(&self.trees[tree_idx], pn))
                                .collect::<Vec<_>>()
                                .join(", ");
                            let mut pat_exprs = Vec::with_capacity(pending_pats.len());
                            for pn in pending_pats.drain(..) {
                                pat_exprs.push(self.bind_and_lower_self_expr(
                                    inst_id,
                                    scope_prefix,
                                    gen_consts,
                                    locals,
                                    local_typedefs,
                                    tree_idx,
                                    pn,
                                )?);
                            }
                            arm_metas.push((arm_loc, arm_summary));
                            arms.push((pat_exprs, body));
                        }
                        expect_body = false;
                    } else {
                        pending_pats.push(n);
                    }
                }
            }
        }

        let case_id = self.alloc_stmt(case_loc, disc_text);
        self.design.case_arms.insert(case_id, arm_metas);
        if let Some(d_tok) = default_tok {
            let d_loc =
                Self::loc_to_source_loc(self.locator.loc(tree_idx, &self.trees[tree_idx], d_tok));
            if !d_loc.is_unknown() {
                self.design.case_default_locs.insert(case_id, d_loc);
            }
        }
        Ok(Stmt::Meta {
            id: case_id,
            inner: Box::new(Stmt::Case {
                kind,
                expr,
                arms,
                default,
            }),
        })
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_loop_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        local_typedefs: &mut BTreeMap<String, RtlType>,
        mut sub_ctx: Option<&mut SubLoweringCtx>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let trees = self.trees;
        let tree = &trees[tree_idx];
        let kw = first_keyword_text(tree, node).unwrap_or("");
        let nodes: Vec<NodeId> = tree
            .children(node)
            .filter(|&c| !matches!(tree.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel))
            .collect();

        let stmt = match kw {
            "repeat" => {
                if nodes.len() < 2 {
                    return Err(SimError::UnsupportedConstruct(
                        "malformed repeat loop".to_string(),
                    ));
                }
                let count = self.bind_and_lower_self_expr(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    nodes[0],
                )?;
                let body = self.lower_stmt(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    sub_ctx,
                    tree_idx,
                    nodes[1],
                )?;
                Stmt::Repeat {
                    count,
                    body: Box::new(body),
                }
            }
            "while" => {
                if nodes.len() < 2 {
                    return Err(SimError::UnsupportedConstruct(
                        "malformed while loop".to_string(),
                    ));
                }
                let cond = self.bind_and_lower_cond_expr(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    nodes[0],
                )?;
                let body = self.lower_stmt(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    sub_ctx,
                    tree_idx,
                    nodes[1],
                )?;
                Stmt::While {
                    cond,
                    body: Box::new(body),
                }
            }
            "forever" => {
                let body_node = nodes.first().copied().ok_or_else(|| {
                    SimError::UnsupportedConstruct("malformed forever loop".to_string())
                })?;
                let body = self.lower_stmt(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    sub_ctx,
                    tree_idx,
                    body_node,
                )?;
                Stmt::While {
                    cond: SimExpr::Const(Logic4::from_bool(true)),
                    body: Box::new(body),
                }
            }
            "for" => {
                let mut loop_locals = locals.clone();
                let mut loop_typedefs = local_typedefs.clone();
                let mut semi_count = 0usize;
                let mut in_parens = false;
                let mut init_node = None;
                let mut cond_node = None;
                let mut step_node = None;
                let mut body_node = None;

                for c in &tree.node(node).children {
                    match *c {
                        Child::Token(ti) => match &*tree.tokens[ti as usize].text {
                            "(" => in_parens = true,
                            ")" => in_parens = false,
                            ";" if in_parens => semi_count += 1,
                            _ => {}
                        },
                        Child::Node(n) => {
                            if matches!(tree.kind(n), SyntaxKind::Attribute | SyntaxKind::StmtLabel)
                            {
                                continue;
                            }
                            if in_parens {
                                match semi_count {
                                    0 => init_node = Some(n),
                                    1 => cond_node = Some(n),
                                    _ => step_node = Some(n),
                                }
                            } else {
                                body_node = Some(n);
                            }
                        }
                    }
                }

                // Per IEEE 1800-2023 §12.7.1, `for`-loop init variables are implicitly `automatic`.
                let init = match init_node {
                    Some(n) if tree.kind(n) == SyntaxKind::DataDecl => {
                        Some(Box::new(self.lower_local_decl(
                            inst_id,
                            scope_prefix,
                            gen_consts,
                            &mut loop_locals,
                            &loop_typedefs,
                            sub_ctx.as_deref_mut(),
                            false,
                            tree_idx,
                            n,
                        )?))
                    }
                    Some(n) => Some(Box::new(self.lower_expr_stmt(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        &loop_locals,
                        &loop_typedefs,
                        tree_idx,
                        n,
                    )?)),
                    None => None,
                };
                let cond = match cond_node {
                    Some(n) => Some(self.bind_and_lower_cond_expr(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        &loop_locals,
                        &loop_typedefs,
                        tree_idx,
                        n,
                    )?),
                    None => None,
                };
                let step = match step_node {
                    Some(n) => Some(Box::new(self.lower_expr_stmt(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        &loop_locals,
                        &loop_typedefs,
                        tree_idx,
                        n,
                    )?)),
                    None => None,
                };
                let body = match body_node {
                    Some(n) => Box::new(self.lower_stmt(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        &mut loop_locals,
                        &mut loop_typedefs,
                        sub_ctx,
                        tree_idx,
                        n,
                    )?),
                    None => Box::new(Stmt::Noop),
                };
                Stmt::For {
                    init,
                    cond,
                    step,
                    body,
                }
            }
            other => {
                return Err(SimError::UnsupportedConstruct(format!(
                    "loop kind '{other}' is not supported"
                )));
            }
        };
        let loc = self.node_loc(tree_idx, node);
        let summary = readable_node_text(&self.trees[tree_idx], node);
        Ok(self.wrap_stmt(loc, summary, stmt))
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_lhs_node(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<(LhsTarget, RtlType)> {
        let mut arena = ExprArena::new();
        let eid = self
            .bind_expr_into_arena(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                tree_idx,
                node,
                BindMode::SelfExpr,
                &mut arena,
            )
            .map_err(|e| match e {
                SimError::UnsupportedConstruct(msg) => {
                    SimError::UnsupportedConstruct(format!("failed to bind assignment LHS: {msg}"))
                }
                other => other,
            })?;
        let lhs_ty = arena.get(eid).ty.clone();
        let target = self.bound_expr_to_lhs(&arena, eid)?;
        Ok((target, lhs_ty))
    }

    fn bound_expr_to_lhs(&mut self, arena: &ExprArena, id: ExprId) -> SimResult<LhsTarget> {
        match &arena.get(id).kind {
            ExprKind::Symbol(sym_id) => self.sym_lhs_target(*sym_id),
            ExprKind::Local(lid) => Ok(LhsTarget::Local(LocalSlot(lid.0))),
            ExprKind::Concat(parts) => {
                let mut out = Vec::with_capacity(parts.len());
                for &p in parts {
                    out.push(self.bound_expr_to_lhs(arena, p)?);
                }
                Ok(LhsTarget::Concat(out))
            }
            ExprKind::Member {
                base,
                packed_slice: Some((lo, width)),
                ..
            } => {
                let base_lhs = self.bound_expr_to_lhs(arena, *base)?;
                self.apply_lhs_slice(base_lhs, *lo, *width)
            }
            ExprKind::BitSelect {
                base,
                index,
                bounds,
                elem_width,
            } => {
                let base_w = arena.get(*base).ty.bit_width().unwrap_or(1);
                let idx = arena
                    .get(*index)
                    .cval
                    .as_ref()
                    .and_then(cval_to_i128)
                    .ok_or_else(|| {
                        SimError::UnsupportedConstruct(
                            "dynamic bit-select LHS is not supported".to_string(),
                        )
                    })?;
                let sub_lo =
                    map_bit_offset(idx, *bounds, *elem_width, base_w).ok_or_else(|| {
                        SimError::UnsupportedConstruct(format!(
                            "bit-select index {idx} out of bounds {:?} on LHS",
                            *bounds
                        ))
                    })?;
                let base_lhs = self.bound_expr_to_lhs(arena, *base)?;
                self.apply_lhs_slice(base_lhs, sub_lo, *elem_width)
            }
            ExprKind::PartSelect {
                base,
                msb,
                lsb,
                bounds,
                elem_width,
            } => {
                let (left, right) = *bounds;
                let count = (msb.abs_diff(*lsb) + 1) as u32;
                let sub_lo = if left >= right {
                    (lsb.min(msb) - right).max(0) as u32 * *elem_width
                } else {
                    (right - msb.max(lsb)).max(0) as u32 * *elem_width
                };
                let base_lhs = self.bound_expr_to_lhs(arena, *base)?;
                self.apply_lhs_slice(base_lhs, sub_lo, count * *elem_width)
            }
            ExprKind::IndexedPartSelect {
                base,
                base_idx,
                width,
                ascending,
                bounds,
                elem_width,
            } => {
                let base_w = arena.get(*base).ty.bit_width().unwrap_or(1);
                let idx = arena
                    .get(*base_idx)
                    .cval
                    .as_ref()
                    .and_then(cval_to_i128)
                    .ok_or_else(|| {
                        SimError::UnsupportedConstruct(
                            "dynamic indexed part-select LHS is not supported".to_string(),
                        )
                    })?;
                let sub_lo =
                    indexed_part_select_lo(idx, *width, *ascending, *bounds, *elem_width, base_w)
                        .ok_or_else(|| {
                        SimError::UnsupportedConstruct(
                            "indexed part-select LHS out of bounds".into(),
                        )
                    })?;
                let base_lhs = self.bound_expr_to_lhs(arena, *base)?;
                self.apply_lhs_slice(base_lhs, sub_lo, *width * *elem_width)
            }
            ExprKind::ArrayIndex { .. } => {
                let mut rev_indices = Vec::new();
                let mut cur = id;
                while let ExprKind::ArrayIndex { base, index, .. } = &arena.get(cur).kind {
                    rev_indices.push(self.lower_bound_expr(arena, *index)?);
                    cur = *base;
                }
                rev_indices.reverse();
                let ExprKind::Symbol(sym_id) = &arena.get(cur).kind else {
                    return Err(SimError::UnsupportedConstruct(
                        "unpacked array LHS base must be an array symbol".to_string(),
                    ));
                };
                let array = self.sym_to_array.get(sym_id).copied().ok_or_else(|| {
                    SimError::UnsupportedConstruct(format!(
                        "symbol '{}' is not a lowered unpacked array",
                        self.elab.symbols[sym_id.0 as usize].full_path
                    ))
                })?;
                Ok(LhsTarget::ArrayElem {
                    array,
                    indices: rev_indices,
                    slice: None,
                })
            }
            other => Err(SimError::UnsupportedConstruct(format!(
                "assignment LHS kind {other:?} is not supported"
            ))),
        }
    }

    fn apply_lhs_slice(
        &self,
        target: LhsTarget,
        sub_lo: u32,
        sub_width: u32,
    ) -> SimResult<LhsTarget> {
        match target {
            LhsTarget::Signal(sig) => Ok(LhsTarget::SignalSlice {
                sig,
                lo: sub_lo,
                width: sub_width,
            }),
            LhsTarget::SignalSlice { sig, lo, .. } => Ok(LhsTarget::SignalSlice {
                sig,
                lo: lo + sub_lo,
                width: sub_width,
            }),
            LhsTarget::Local(slot) => Ok(LhsTarget::LocalSlice {
                slot,
                lo: sub_lo,
                width: sub_width,
                four_state: self.design.local_four_state(slot),
            }),
            LhsTarget::LocalSlice {
                slot,
                lo,
                four_state,
                ..
            } => Ok(LhsTarget::LocalSlice {
                slot,
                lo: lo + sub_lo,
                width: sub_width,
                four_state,
            }),
            LhsTarget::ArrayElem {
                array,
                indices,
                slice: None,
            } => Ok(LhsTarget::ArrayElem {
                array,
                indices,
                slice: Some((sub_lo, sub_width)),
            }),
            LhsTarget::ArrayElem {
                array,
                indices,
                slice: Some((lo, _)),
            } => Ok(LhsTarget::ArrayElem {
                array,
                indices,
                slice: Some((lo + sub_lo, sub_width)),
            }),
            LhsTarget::Concat(parts) => {
                let req_lo = sub_lo;
                let req_hi = sub_lo + sub_width;
                let mut cursor = 0u32;
                let mut selected = Vec::new();
                for part in parts.into_iter().rev() {
                    let pw = self.lhs_target_width(&part);
                    let p_lo = cursor;
                    let p_hi = cursor + pw;
                    cursor = p_hi;
                    if req_hi <= p_lo || req_lo >= p_hi {
                        continue;
                    }
                    let ov_lo = req_lo.max(p_lo) - p_lo;
                    let ov_hi = req_hi.min(p_hi) - p_lo;
                    let ov_w = ov_hi - ov_lo;
                    if ov_lo == 0 && ov_w == pw {
                        selected.push(part);
                    } else {
                        selected.push(self.apply_lhs_slice(part, ov_lo, ov_w)?);
                    }
                }
                selected.reverse();
                if selected.len() == 1 {
                    Ok(selected
                        .into_iter()
                        .next()
                        .unwrap_or(LhsTarget::Concat(Vec::new())))
                } else {
                    Ok(LhsTarget::Concat(selected))
                }
            }
        }
    }

    fn lhs_target_width(&self, target: &LhsTarget) -> u32 {
        match target {
            LhsTarget::Signal(sig) => self
                .design
                .signals
                .get(sig.0 as usize)
                .map_or(1, |s| s.width),
            LhsTarget::SignalSlice { width, .. } | LhsTarget::LocalSlice { width, .. } => *width,
            LhsTarget::Local(slot) => self
                .local_widths
                .get(slot.0 as usize)
                .copied()
                .unwrap_or(32),
            LhsTarget::ArrayElem { array, slice, .. } => slice.map_or_else(
                || self.design.array(*array).map_or(32, |a| a.elem_width),
                |(_, w)| w,
            ),
            LhsTarget::Concat(parts) => parts.iter().map(|p| self.lhs_target_width(p)).sum(),
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn bind_and_lower_self_expr(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<SimExpr> {
        let (expr, _) = self.bind_and_lower_self_expr_with_width(
            inst_id,
            scope_prefix,
            gen_consts,
            locals,
            local_typedefs,
            tree_idx,
            node,
        )?;
        Ok(expr)
    }

    #[allow(clippy::too_many_arguments)]
    fn bind_and_lower_self_expr_with_width(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<(SimExpr, u32)> {
        let raw = bare_text(&self.trees[tree_idx], node);
        if raw.trim() == "$time" || raw.trim() == "$stime" {
            return Ok((SimExpr::SysTime, 64));
        }
        let mut arena = ExprArena::new();
        let eid = self.bind_expr_into_arena(
            inst_id,
            scope_prefix,
            gen_consts,
            locals,
            local_typedefs,
            tree_idx,
            node,
            BindMode::SelfExpr,
            &mut arena,
        )?;
        let w = arena.get(eid).ty.bit_width().unwrap_or(1);
        let expr = self.lower_bound_expr(&arena, eid)?;
        Ok((expr, w))
    }

    #[allow(clippy::too_many_arguments)]
    fn bind_and_lower_cond_expr(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<SimExpr> {
        let mut arena = ExprArena::new();
        let eid = self.bind_expr_into_arena(
            inst_id,
            scope_prefix,
            gen_consts,
            locals,
            local_typedefs,
            tree_idx,
            node,
            BindMode::Cond,
            &mut arena,
        )?;
        self.lower_bound_expr(&arena, eid)
    }

    #[allow(clippy::too_many_arguments)]
    fn bind_and_lower_assigned_expr(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        node: NodeId,
        lhs_ty: &RtlType,
    ) -> SimResult<SimExpr> {
        let raw = bare_text(&self.trees[tree_idx], node);
        if raw.trim() == "$time" || raw.trim() == "$stime" {
            return Ok(SimExpr::SysTime);
        }
        let mut arena = ExprArena::new();
        let eid = self.bind_expr_into_arena(
            inst_id,
            scope_prefix,
            gen_consts,
            locals,
            local_typedefs,
            tree_idx,
            node,
            BindMode::Assigned(lhs_ty),
            &mut arena,
        )?;
        self.lower_bound_expr(&arena, eid)
    }

    #[allow(clippy::too_many_arguments)]
    fn bind_expr_into_arena(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        node: NodeId,
        mode: BindMode<'_>,
        arena: &mut ExprArena,
    ) -> SimResult<ExprId> {
        let mut outer_hcalls = Vec::new();
        self.collect_outer_hier_calls(
            inst_id,
            scope_prefix,
            gen_consts,
            locals,
            local_typedefs,
            tree_idx,
            node,
            &mut outer_hcalls,
        );
        if outer_hcalls.is_empty() {
            let mut binder = ExprBinder::new(
                self.trees,
                self.elab,
                inst_id,
                scope_prefix,
                gen_consts,
                arena,
            );
            populate_binder_locals(&mut binder, locals, local_typedefs);
            let (eid_opt, ctx_label) = match mode {
                BindMode::SelfExpr => (binder.bind_self(tree_idx, node), "expression"),
                BindMode::Cond => (binder.bind_condition(tree_idx, node), "condition"),
                BindMode::Assigned(ty) => (
                    binder.bind_assigned(tree_idx, node, ty),
                    "assigned expression",
                ),
            };
            return eid_opt.ok_or_else(|| {
                let msg = binder
                    .diags
                    .into_iter()
                    .map(|d| d.message)
                    .collect::<Vec<_>>()
                    .join("; ");
                SimError::UnsupportedConstruct(format!("{ctx_label} binding failed: {msg}"))
            });
        }

        let mut hcall_spans = Vec::with_capacity(outer_hcalls.len());
        let mut substs = BTreeMap::new();
        for (idx, call_node) in outer_hcalls.into_iter().enumerate() {
            let placeholder = format!("__svrun_hcall_{idx}");
            let bounds = self.trees[tree_idx]
                .token_bounds(call_node)
                .ok_or_else(|| {
                    SimError::UnsupportedConstruct(
                        "missing token bounds for hierarchical call".to_string(),
                    )
                })?;
            let hcall_eid = self.bind_hier_call_node(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                tree_idx,
                call_node,
                arena,
            )?;
            hcall_spans.push((bounds.0, bounds.1, placeholder.clone()));
            substs.insert(placeholder, hcall_eid);
        }

        let tree = &self.trees[tree_idx];
        let (node_lo, node_hi) = tree.token_bounds(node).ok_or_else(|| {
            SimError::UnsupportedConstruct("missing token bounds for expression".to_string())
        })?;
        let (wrap_prefix, wrap_suffix) = if let Some(pkg) = enclosing_package(tree, node) {
            (format!("package {pkg}; logic __x = "), "; endpackage\n")
        } else {
            (
                "module __svrun_wrap; logic __x = ".to_string(),
                "; endmodule\n",
            )
        };
        let prefix_len = wrap_prefix.len() as u32;
        let mut spliced = String::new();
        let mut col_to_tok: Vec<(u32, u32)> = Vec::new();
        let mut h_idx = 0usize;
        let mut ti = node_lo;
        let mut prev_was_int_lit = false;
        let mut prev_was_int_base = false;
        while ti <= node_hi {
            if h_idx < hcall_spans.len() && ti == hcall_spans[h_idx].0 {
                if !spliced.is_empty() && !prev_was_int_base {
                    spliced.push(' ');
                }
                let col = prefix_len + spliced.len() as u32 + 1;
                col_to_tok.push((col, hcall_spans[h_idx].0));
                spliced.push_str(&hcall_spans[h_idx].2);
                prev_was_int_lit = false;
                prev_was_int_base = false;
                ti = hcall_spans[h_idx].1 + 1;
                h_idx += 1;
                continue;
            }
            let tok = &tree.tokens[ti as usize];
            let cur_is_int_base = tok.kind == TokenKind::IntegerBase;
            if !(spliced.is_empty() || prev_was_int_base || (prev_was_int_lit && cur_is_int_base)) {
                spliced.push(' ');
            }
            let col = prefix_len + spliced.len() as u32 + 1;
            col_to_tok.push((col, ti));
            spliced.push_str(&tok.text);
            prev_was_int_lit = tok.kind == TokenKind::IntegerLiteral;
            prev_was_int_base = cur_is_int_base;
            ti += 1;
        }

        let wrap_src = format!("{wrap_prefix}{spliced}{wrap_suffix}");
        let syn_tree = parse_source(
            &wrap_src,
            "__svrun_wrap.sv",
            svlang::syntax::Options::default(),
        );
        if !syn_tree.errors.is_empty() {
            return Err(SimError::UnsupportedConstruct(format!(
                "failed to parse hierarchical call expression '{}'",
                bare_text(&self.trees[tree_idx], node).trim()
            )));
        }
        let syn_expr_node = find_wrap_init_expr(&syn_tree).ok_or_else(|| {
            SimError::UnsupportedConstruct(
                "failed to locate wrapped hierarchical expression".to_string(),
            )
        })?;

        let syn_tree_idx = self.trees.len();
        let pre_syn_len = arena.exprs.len();
        let mut binder = ExprBinder::new(
            self.trees,
            self.elab,
            inst_id,
            scope_prefix,
            gen_consts,
            arena,
        );
        binder.extra_tree = Some(&syn_tree);
        for (name, eid) in substs {
            binder.expr_substs.insert(name, eid);
        }
        populate_binder_locals(&mut binder, locals, local_typedefs);
        let (eid_opt, ctx_label) = match mode {
            BindMode::SelfExpr => (binder.bind_self(syn_tree_idx, syn_expr_node), "expression"),
            BindMode::Cond => (
                binder.bind_condition(syn_tree_idx, syn_expr_node),
                "condition",
            ),
            BindMode::Assigned(ty) => (
                binder.bind_assigned(syn_tree_idx, syn_expr_node, ty),
                "assigned expression",
            ),
        };
        let eid = eid_opt.ok_or_else(|| {
            let msg = binder
                .diags
                .into_iter()
                .map(|d| d.message)
                .collect::<Vec<_>>()
                .join("; ");
            SimError::UnsupportedConstruct(format!("{ctx_label} binding failed: {msg}"))
        })?;
        // Remap synthetic `__svrun_wrap.sv` locations back to the original CST tree so
        // `SimExpr::Cond` (and any nested expressions) preserve real file/line/macro spans.
        let min_syn_file = self.elab.files.len().max(1);
        for be in &mut arena.exprs[pre_syn_len..] {
            if (be.loc.file as usize) >= min_syn_file && be.loc.line == 1 {
                let idx = col_to_tok.partition_point(|&(c, _)| c <= be.loc.column);
                let orig_tok = if idx > 0 {
                    col_to_tok[idx - 1].1
                } else {
                    node_lo
                };
                be.loc = self.locator.loc(tree_idx, &self.trees[tree_idx], orig_tok);
            }
        }
        Ok(eid)
    }

    #[allow(clippy::too_many_arguments)]
    fn collect_outer_hier_calls(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        node: NodeId,
        out: &mut Vec<NodeId>,
    ) {
        let tree = &self.trees[tree_idx];
        if tree.kind(node) == SyntaxKind::CallExpr
            && self.is_hier_call_expr(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                tree_idx,
                node,
            )
        {
            out.push(node);
            return;
        }
        let kids: Vec<NodeId> = tree.children(node).collect();
        for c in kids {
            if self.trees[tree_idx].kind(c) != SyntaxKind::Attribute {
                self.collect_outer_hier_calls(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    c,
                    out,
                );
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn is_hier_call_expr(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        call_node: NodeId,
    ) -> bool {
        let tree = &self.trees[tree_idx];
        let Some(callee_node) = tree
            .children(call_node)
            .find(|&c| tree.kind(c) != SyntaxKind::Attribute)
        else {
            return false;
        };
        if tree.kind(callee_node) != SyntaxKind::MemberExpr {
            return false;
        }
        let al = tree.child(call_node, SyntaxKind::ArgList);
        let slots = parse_arg_list_slots(tree, al);
        let own = own_toks(tree, callee_node);
        let is_enum_method = slots.is_empty()
            && own
                .last()
                .is_some_and(|&m| matches!(m, "first" | "last" | "num" | "next" | "prev"));
        if !is_enum_method {
            return true;
        }
        self.eval_hier_member_path(
            inst_id,
            scope_prefix,
            gen_consts,
            locals,
            local_typedefs,
            tree_idx,
            callee_node,
        )
        .and_then(|full_path| self.resolve_hier_subroutine(inst_id, scope_prefix, &full_path))
        .is_some()
    }

    #[allow(clippy::too_many_arguments)]
    fn bind_hier_call_node(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        call_node: NodeId,
        arena: &mut ExprArena,
    ) -> SimResult<ExprId> {
        let tree = &self.trees[tree_idx];
        let callee_node = tree
            .children(call_node)
            .find(|&c| tree.kind(c) != SyntaxKind::Attribute)
            .ok_or_else(|| {
                SimError::UnsupportedConstruct("missing callee in hierarchical call".to_string())
            })?;
        let callee_text = bare_text(tree, callee_node).trim().to_string();
        let al = tree.child(call_node, SyntaxKind::ArgList);
        let slots = parse_arg_list_slots(tree, al);
        let call_tok = tree.token_bounds(call_node).map_or(0, |(lo, _)| lo);
        let loc =
            svlang::semantic::Locator::new(self.elab.files.clone()).loc(tree_idx, tree, call_tok);

        let full_path = self
            .eval_hier_member_path(
                inst_id,
                scope_prefix,
                gen_consts,
                locals,
                local_typedefs,
                tree_idx,
                callee_node,
            )
            .ok_or_else(|| {
                SimError::UnsupportedConstruct(format!("unsupported call target '{callee_text}'"))
            })?;
        let (sub_kind, fn_tree, fn_node, fn_inst, fn_scope_prefix) = self
            .resolve_hier_subroutine(inst_id, scope_prefix, &full_path)
            .ok_or_else(|| {
                SimError::UnsupportedConstruct(format!("unsupported call target '{callee_text}'"))
            })?;
        let sub_nm = full_path
            .rsplit_once('.')
            .map_or(full_path.clone(), |(_, leaf)| leaf.to_string());
        if sub_kind != ElabItemKind::FunctionDecl {
            return Err(SimError::UnsupportedConstruct(format!(
                "cannot call task '{sub_nm}' in expression"
            )));
        }

        let formals = extract_subroutine_formals(&self.trees[fn_tree], fn_node);
        let formal_names: Vec<&str> = formals.iter().map(|f| f.name.as_str()).collect();
        let mut diags = Vec::new();
        let callee_desc = format!("function '{sub_nm}'");
        let Some(mapped) =
            resolve_call_arg_map(&slots, &formal_names, &callee_desc, loc, &mut diags)
        else {
            let msg = diags
                .into_iter()
                .map(|d| d.message)
                .collect::<Vec<_>>()
                .join("; ");
            return Err(SimError::Elaborate(format!(
                "invalid arguments in call to '{callee_text}': {msg}"
            )));
        };

        let sub_effective_inst = fn_inst.unwrap_or(self.elab.tops[0]);
        let sub_gen_consts: Vec<(String, CVal)> = if let Some(si) = fn_inst {
            self.elab.instances[si.0 as usize]
                .items
                .iter()
                .find(|it| {
                    it.kind == sub_kind
                        && it.tree == fn_tree
                        && it.node == fn_node
                        && it.scope_prefix == fn_scope_prefix
                })
                .map(|it| it.gen_consts.clone())
                .unwrap_or_default()
        } else {
            Vec::new()
        };

        let mut bound_args = Vec::with_capacity(formals.len());
        let empty_locals = BTreeMap::new();
        let empty_typedefs = BTreeMap::new();
        for (i, formal) in formals.iter().enumerate() {
            let mut fty_arena = ExprArena::new();
            let mut fty_binder = ExprBinder::new(
                self.trees,
                self.elab,
                sub_effective_inst,
                &fn_scope_prefix,
                &sub_gen_consts,
                &mut fty_arena,
            );
            let fty = fty_binder
                .resolve_subroutine_dtype(
                    fn_tree,
                    formal.dtype,
                    formal.decl,
                    fn_inst,
                    &fn_scope_prefix,
                )
                .ok_or_else(|| {
                    SimError::UnsupportedConstruct(format!(
                        "failed to resolve formal '{}' type in '{callee_text}'",
                        formal.name
                    ))
                })?;
            let bound = if let Some(arg_n) = mapped[i] {
                self.bind_expr_into_arena(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    arg_n,
                    BindMode::Assigned(&fty),
                    arena,
                )?
            } else if let Some(def_n) = formal.default_expr {
                self.bind_expr_into_arena(
                    sub_effective_inst,
                    &fn_scope_prefix,
                    &sub_gen_consts,
                    &empty_locals,
                    &empty_typedefs,
                    fn_tree,
                    def_n,
                    BindMode::Assigned(&fty),
                    arena,
                )?
            } else {
                return Err(SimError::Elaborate(format!(
                    "missing argument '{}' in call to '{callee_text}'",
                    formal.name
                )));
            };
            bound_args.push(bound);
        }

        let mut ret_arena = ExprArena::new();
        let mut ret_binder = ExprBinder::new(
            self.trees,
            self.elab,
            sub_effective_inst,
            &fn_scope_prefix,
            &sub_gen_consts,
            &mut ret_arena,
        );
        let ret_ty = ret_binder
            .resolve_function_return_type(fn_tree, fn_node, fn_inst, &fn_scope_prefix)
            .ok_or_else(|| {
                let msg = ret_binder
                    .diags
                    .into_iter()
                    .map(|d| d.message)
                    .collect::<Vec<_>>()
                    .join("; ");
                SimError::UnsupportedConstruct(format!(
                    "failed to resolve return type of '{callee_text}': {msg}"
                ))
            })?;

        Ok(arena.alloc(
            ExprKind::FuncCall {
                callee: (fn_tree, fn_node),
                callee_inst: fn_inst,
                callee_scope_prefix: fn_scope_prefix,
                name: sub_nm,
                args: bound_args,
            },
            ret_ty,
            None,
            loc,
        ))
    }

    #[allow(clippy::too_many_arguments)]
    fn eval_hier_member_path(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        node: NodeId,
    ) -> Option<String> {
        let tree = &self.trees[tree_idx];
        match tree.kind(node) {
            SyntaxKind::NameExpr => {
                let raw = bare_text(tree, node);
                let trimmed = raw.trim();
                Some(trimmed.strip_prefix('\\').unwrap_or(trimmed).to_string())
            }
            SyntaxKind::MemberExpr => {
                let kids: Vec<NodeId> = tree
                    .children(node)
                    .filter(|&c| tree.kind(c) != SyntaxKind::Attribute)
                    .collect();
                let base = *kids.first()?;
                let prefix = self.eval_hier_member_path(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    base,
                )?;
                let own = own_toks(tree, node);
                let leaf_raw = *own.last()?;
                let leaf = leaf_raw.strip_prefix('\\').unwrap_or(leaf_raw);
                Some(format!("{prefix}.{leaf}"))
            }
            SyntaxKind::SelectExpr => {
                let kids: Vec<NodeId> = tree
                    .children(node)
                    .filter(|&c| tree.kind(c) != SyntaxKind::Attribute)
                    .collect();
                let base = *kids.first()?;
                let idx_node = *kids.get(1)?;
                let prefix = self.eval_hier_member_path(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    local_typedefs,
                    tree_idx,
                    base,
                )?;
                let mut arena = ExprArena::new();
                let mut binder = ExprBinder::new(
                    self.trees,
                    self.elab,
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    &mut arena,
                );
                populate_binder_locals(&mut binder, locals, local_typedefs);
                let eid = binder.bind_self(tree_idx, idx_node)?;
                let idx_val = arena.get(eid).cval.as_ref().and_then(cval_to_i128)?;
                Some(format!("{prefix}[{idx_val}]"))
            }
            _ => None,
        }
    }

    fn resolve_hier_subroutine(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        full_path: &str,
    ) -> Option<(ElabItemKind, usize, NodeId, Option<InstanceId>, String)> {
        let (hier_inst_path, sub_nm) = full_path.rsplit_once('.')?;
        let clean = sub_nm.strip_prefix('\\').unwrap_or(sub_nm);

        // 1. Direct instance path (`m0.s0.fn`, `$root.top.m0.s0.fn`).
        if let Some(target_inst) = self
            .elab
            .resolve_instance(inst_id, scope_prefix, hier_inst_path)
        {
            if let Some((sp, _, k, t, n)) = self.elab.instances[target_inst.0 as usize]
                .subroutines
                .iter()
                .find(|(sp, nm, _, _, _)| sp.is_empty() && nm == clean)
            {
                return Some((*k, *t, *n, Some(target_inst), sp.clone()));
            }
        }

        // 2. Child instance + generate scope (`m0.g[0].fn`, `$root.top.g[0].fn`).
        for (dot_idx, _) in hier_inst_path.rmatch_indices('.') {
            let inst_part = &hier_inst_path[..dot_idx];
            let gen_part = &hier_inst_path[dot_idx + 1..];
            if let Some(target_inst) = self.elab.resolve_instance(inst_id, scope_prefix, inst_part)
            {
                if let Some((sp, _, k, t, n)) = self.elab.instances[target_inst.0 as usize]
                    .subroutines
                    .iter()
                    .find(|(sp, nm, _, _, _)| sp == gen_part && nm == clean)
                {
                    return Some((*k, *t, *n, Some(target_inst), sp.clone()));
                }
            }
        }

        // 3. Generate scope inside the current instance (`g[0].fn`).
        if !hier_inst_path.starts_with("$root.") {
            let mut prefix = scope_prefix;
            loop {
                let candidate = if prefix.is_empty() {
                    hier_inst_path.to_string()
                } else {
                    format!("{prefix}.{hier_inst_path}")
                };
                if let Some((sp, _, k, t, n)) = self.elab.instances[inst_id.0 as usize]
                    .subroutines
                    .iter()
                    .find(|(sp, nm, _, _, _)| sp == &candidate && nm == clean)
                {
                    return Some((*k, *t, *n, Some(inst_id), sp.clone()));
                }
                if prefix.is_empty() {
                    break;
                }
                prefix = match prefix.rfind('.') {
                    Some(i) => &prefix[..i],
                    None => "",
                };
            }
        }

        None
    }

    fn lower_bound_expr(&mut self, arena: &ExprArena, id: ExprId) -> SimResult<SimExpr> {
        let be = arena.get(id);
        match &be.kind {
            ExprKind::Const(cv) => Ok(SimExpr::Const(cval_to_logic4(cv))),
            ExprKind::UnbasedUnsized(bs) => {
                let (w, s, _) = be.ty.integral_shape().unwrap_or((1, false, true));
                Ok(SimExpr::Const(Logic4::filled(w, s, bit_state_to_bit4(*bs))))
            }
            ExprKind::Symbol(sym_id) => {
                let sym = &self.elab.symbols[sym_id.0 as usize];
                if let Some(cv) = &sym.cval {
                    if matches!(sym.kind, SymbolKind::Param { .. } | SymbolKind::Genvar) {
                        return Ok(SimExpr::Const(cval_to_logic4(cv)));
                    }
                }
                self.sym_read_expr(*sym_id)
            }
            ExprKind::Local(lid) => Ok(SimExpr::Local(LocalSlot(lid.0))),
            ExprKind::Unary { op, arg } => Ok(SimExpr::Unary {
                op: map_unary(*op),
                arg: Box::new(self.lower_bound_expr(arena, *arg)?),
            }),
            ExprKind::Binary { op, lhs, rhs } => Ok(SimExpr::Binary {
                op: map_binary(*op)?,
                lhs: Box::new(self.lower_bound_expr(arena, *lhs)?),
                rhs: Box::new(self.lower_bound_expr(arena, *rhs)?),
            }),
            ExprKind::Cond {
                cond,
                then_val,
                else_val,
            } => {
                let cond_ir = self.lower_bound_expr(arena, *cond)?;
                let then_ir = self.lower_bound_expr(arena, *then_val)?;
                let else_ir = self.lower_bound_expr(arena, *else_val)?;
                let loc = if (be.loc.file as usize) < self.locator.files().len() {
                    Self::loc_to_source_loc(be.loc)
                } else {
                    SourceLoc::UNKNOWN
                };
                let summary = cond_ir.display_compact(Some(&self.design));
                let meta_id = self.alloc_stmt(loc, summary);
                Ok(SimExpr::Cond {
                    cond: Box::new(cond_ir),
                    then_val: Box::new(then_ir),
                    else_val: Box::new(else_ir),
                    meta: Some(meta_id),
                })
            }
            ExprKind::Concat(parts) => {
                let mut out = Vec::with_capacity(parts.len());
                for &p in parts {
                    out.push(self.lower_bound_expr(arena, p)?);
                }
                Ok(SimExpr::Concat(out))
            }
            ExprKind::Replicate { count, expr } => Ok(SimExpr::Replicate {
                count: *count,
                expr: Box::new(self.lower_bound_expr(arena, *expr)?),
            }),
            ExprKind::Member {
                base,
                packed_slice: Some((lo, width)),
                ..
            } => {
                let base_expr = self.lower_bound_expr(arena, *base)?;
                let sliced = SimExpr::Slice {
                    base: Box::new(base_expr),
                    lo: *lo,
                    width: *width,
                };
                // `Logic4::slice` always returns unsigned; preserve `signed` field semantics.
                if be.ty.is_signed() {
                    Ok(SimExpr::CastSign {
                        arg: Box::new(sliced),
                        signed: true,
                    })
                } else {
                    Ok(sliced)
                }
            }
            ExprKind::BitSelect {
                base,
                index,
                bounds,
                elem_width,
            } => Ok(SimExpr::DynSelect {
                base: Box::new(self.lower_bound_expr(arena, *base)?),
                index: Box::new(self.lower_bound_expr(arena, *index)?),
                bounds: *bounds,
                elem_width: *elem_width,
            }),
            ExprKind::PartSelect {
                base,
                msb,
                lsb,
                bounds,
                elem_width,
            } => {
                let (left, right) = *bounds;
                let count = (msb.abs_diff(*lsb) + 1) as u32;
                let lo = if left >= right {
                    (lsb.min(msb) - right).max(0) as u32 * *elem_width
                } else {
                    (right - msb.max(lsb)).max(0) as u32 * *elem_width
                };
                Ok(SimExpr::Slice {
                    base: Box::new(self.lower_bound_expr(arena, *base)?),
                    lo,
                    width: count * *elem_width,
                })
            }
            ExprKind::IndexedPartSelect {
                base,
                base_idx,
                width,
                ascending,
                bounds,
                elem_width,
            } => {
                let base_expr = self.lower_bound_expr(arena, *base)?;
                let base_w = arena.get(*base).ty.bit_width().unwrap_or(1);
                if let Some(idx) = arena.get(*base_idx).cval.as_ref().and_then(cval_to_i128) {
                    if let Some(lo) = indexed_part_select_lo(
                        idx,
                        *width,
                        *ascending,
                        *bounds,
                        *elem_width,
                        base_w,
                    ) {
                        return Ok(SimExpr::Slice {
                            base: Box::new(base_expr),
                            lo,
                            width: *width * *elem_width,
                        });
                    }
                }
                let idx_expr = self.lower_bound_expr(arena, *base_idx)?;
                let count = (*width).max(1);
                let mut parts = Vec::with_capacity(count as usize);
                // Assemble MSB-to-LSB using per-element `DynSelect` (handles OOB/X/Z cleanly).
                for k in 0..count {
                    let offset = if *ascending {
                        i64::from(count - 1 - k)
                    } else {
                        -(i64::from(k))
                    };
                    let elem_idx = if offset == 0 {
                        idx_expr.clone()
                    } else {
                        SimExpr::Binary {
                            op: SimBinaryOp::Add,
                            lhs: Box::new(idx_expr.clone()),
                            rhs: Box::new(SimExpr::Const(Logic4::from_i64(64, true, offset))),
                        }
                    };
                    parts.push(SimExpr::DynSelect {
                        base: Box::new(base_expr.clone()),
                        index: Box::new(elem_idx),
                        bounds: *bounds,
                        elem_width: *elem_width,
                    });
                }
                if parts.len() == 1 {
                    Ok(parts
                        .into_iter()
                        .next()
                        .unwrap_or(SimExpr::Const(Logic4::all_x(1, false))))
                } else {
                    Ok(SimExpr::Concat(parts))
                }
            }
            ExprKind::ArrayIndex { .. } => {
                let mut rev_indices = Vec::new();
                let mut cur = id;
                while let ExprKind::ArrayIndex { base, index, .. } = &arena.get(cur).kind {
                    rev_indices.push(self.lower_bound_expr(arena, *index)?);
                    cur = *base;
                }
                rev_indices.reverse();
                let ExprKind::Symbol(sym_id) = &arena.get(cur).kind else {
                    return Err(SimError::UnsupportedConstruct(
                        "unpacked array read base must be an array symbol".to_string(),
                    ));
                };
                let array = self.sym_to_array.get(sym_id).copied().ok_or_else(|| {
                    SimError::UnsupportedConstruct(format!(
                        "symbol '{}' is not a lowered unpacked array",
                        self.elab.symbols[sym_id.0 as usize].full_path
                    ))
                })?;
                Ok(SimExpr::ArrayRead {
                    array,
                    indices: rev_indices,
                })
            }
            ExprKind::FuncCall {
                callee: (fn_tree, fn_node),
                callee_inst,
                callee_scope_prefix,
                args,
                ..
            } => {
                let sub_id = self.ensure_subroutine_lowered(
                    ElabItemKind::FunctionDecl,
                    *fn_tree,
                    *fn_node,
                    *callee_inst,
                    callee_scope_prefix,
                )?;
                let formals = extract_subroutine_formals(&self.trees[*fn_tree], *fn_node);
                let mut call_args = Vec::with_capacity(formals.len());
                for (formal, &arg_eid) in formals.iter().zip(args.iter()) {
                    let arg = match formal.dir {
                        PortDir::Input => CallArg {
                            expr: Some(self.lower_bound_expr(arena, arg_eid)?),
                            target: None,
                        },
                        PortDir::Output => CallArg {
                            expr: None,
                            target: Some(
                                self.bound_expr_to_lhs(arena, strip_output_casts(arena, arg_eid))?,
                            ),
                        },
                        PortDir::Inout | PortDir::Ref => CallArg {
                            expr: Some(self.lower_bound_expr(arena, arg_eid)?),
                            target: Some(
                                self.bound_expr_to_lhs(arena, strip_output_casts(arena, arg_eid))?,
                            ),
                        },
                    };
                    call_args.push(arg);
                }
                Ok(SimExpr::Call {
                    sub: sub_id,
                    args: call_args,
                })
            }
            ExprKind::Resize { arg, width, signed } => Ok(SimExpr::Resize {
                arg: Box::new(self.lower_bound_expr(arena, *arg)?),
                width: *width,
                signed: *signed,
            }),
            ExprKind::CastSign { arg, signed } => Ok(SimExpr::CastSign {
                arg: Box::new(self.lower_bound_expr(arena, *arg)?),
                signed: *signed,
            }),
            ExprKind::CastFourState { arg, four_state } => Ok(SimExpr::CastFourState {
                arg: Box::new(self.lower_bound_expr(arena, *arg)?),
                four_state: *four_state,
            }),
            other => {
                if let Some(cv) = &be.cval {
                    return Ok(SimExpr::Const(cval_to_logic4(cv)));
                }
                Err(SimError::UnsupportedConstruct(format!(
                    "expression kind {other:?} is not supported"
                )))
            }
        }
    }

    fn resolve_net_kind(&self, sym: &Symbol) -> SimResult<(bool, Option<NetKind>)> {
        match &sym.kind {
            SymbolKind::Net { net_type } => {
                let nk = map_net_keyword(net_type, &sym.full_path)?;
                Ok((true, Some(nk)))
            }
            SymbolKind::Port { dir, is_net: false } => {
                if *dir == PortDir::Inout {
                    return Err(SimError::UnsupportedConstruct(format!(
                        "non-net inout port '{}' is not supported",
                        sym.full_path
                    )));
                }
                if *dir == PortDir::Ref {
                    return Err(SimError::UnsupportedConstruct(format!(
                        "ref module port '{}' is not supported",
                        sym.full_path
                    )));
                }
                Ok((false, None))
            }
            SymbolKind::Port { dir, is_net: true } => {
                if *dir == PortDir::Ref {
                    return Err(SimError::UnsupportedConstruct(format!(
                        "ref module port '{}' is not supported",
                        sym.full_path
                    )));
                }
                let kw = self.recover_port_net_keyword(sym).unwrap_or("wire");
                let nk = map_net_keyword(kw, &sym.full_path)?;
                Ok((true, Some(nk)))
            }
            SymbolKind::Var | SymbolKind::Param { .. } | SymbolKind::Genvar => Ok((false, None)),
        }
    }

    fn recover_port_net_keyword(&self, sym: &Symbol) -> Option<&str> {
        let (ti, dnode) = sym.decl_node;
        let tree = self.trees.get(ti)?;
        let parent_table = self.parents.get(ti)?;
        let parent_idx = *parent_table.get(dnode.0 as usize)?;
        if parent_idx == u32::MAX {
            return None;
        }
        let parent_node = NodeId(parent_idx);
        match tree.kind(parent_node) {
            SyntaxKind::Port => {
                let list_idx = *parent_table.get(parent_node.0 as usize)?;
                if list_idx == u32::MAX {
                    return None;
                }
                let port_list = NodeId(list_idx);
                if tree.kind(port_list) != SyntaxKind::PortList {
                    return None;
                }
                let mut cur_net_kw: Option<&str> = None;
                for p in tree
                    .children(port_list)
                    .filter(|&c| tree.kind(c) == SyntaxKind::Port)
                {
                    let own = own_toks(tree, p);
                    let new_dir = own
                        .iter()
                        .any(|&t| matches!(t, "input" | "output" | "inout" | "ref"));
                    let has_dt = tree.child(p, SyntaxKind::DataType).is_some();
                    let net_kw = own.iter().copied().find(|t| is_net_keyword(t));
                    let has_var = own.contains(&"var");
                    if new_dir || has_dt || net_kw.is_some() || has_var {
                        cur_net_kw = net_kw;
                    }
                    if p == parent_node {
                        break;
                    }
                }
                cur_net_kw
            }
            SyntaxKind::DataDecl => {
                if let Some(kw) = own_toks(tree, parent_node)
                    .into_iter()
                    .find(|t| is_net_keyword(t))
                {
                    return Some(kw);
                }
                // Split non-ANSI port declaration (`tri0 a; inout a;` overwrites `decl_node`).
                let mut cur = parent_idx;
                while cur != u32::MAX {
                    let nid = NodeId(cur);
                    if matches!(
                        tree.kind(nid),
                        SyntaxKind::ModuleDecl
                            | SyntaxKind::InterfaceDecl
                            | SyntaxKind::ProgramDecl
                    ) {
                        for dd in tree
                            .children(nid)
                            .filter(|&c| tree.kind(c) == SyntaxKind::DataDecl)
                        {
                            let Some(kw) =
                                own_toks(tree, dd).into_iter().find(|t| is_net_keyword(t))
                            else {
                                continue;
                            };
                            let has_name = tree
                                .children(dd)
                                .filter(|&d| tree.kind(d) == SyntaxKind::Declarator)
                                .any(|d| {
                                    tree.child(d, SyntaxKind::Name)
                                        .is_some_and(|n| bare_text(tree, n).trim() == sym.name)
                                });
                            if has_name {
                                return Some(kw);
                            }
                        }
                        break;
                    }
                    cur = *parent_table.get(cur as usize).unwrap_or(&u32::MAX);
                }
                None
            }
            _ => None,
        }
    }

    fn sym_read_expr(&self, sym_id: SymbolId) -> SimResult<SimExpr> {
        let sym = &self.elab.symbols[sym_id.0 as usize];
        if let Some(segs) = self.net_alias_segments.get(&sym_id) {
            let mut parts = Vec::with_capacity(segs.len());
            for &(sig, lo, width) in segs {
                let full_w = self.design.signals[sig.0 as usize].width;
                if lo == 0 && width == full_w {
                    parts.push(SimExpr::Signal(sig));
                } else {
                    parts.push(SimExpr::Slice {
                        base: Box::new(SimExpr::Signal(sig)),
                        lo,
                        width,
                    });
                }
            }
            let raw = if parts.len() == 1 {
                parts
                    .into_iter()
                    .next()
                    .unwrap_or(SimExpr::Const(Logic4::all_z(1, false)))
            } else {
                SimExpr::Concat(parts)
            };
            if sym.ty.is_signed() {
                return Ok(SimExpr::CastSign {
                    arg: Box::new(raw),
                    signed: true,
                });
            }
            return Ok(raw);
        }
        let sig = self.sym_to_signal.get(&sym_id).copied().ok_or_else(|| {
            SimError::UnsupportedConstruct(format!(
                "symbol '{}' cannot be lowered to a scalar/packed signal",
                sym.full_path
            ))
        })?;
        Ok(SimExpr::Signal(sig))
    }

    fn sym_lhs_target(&self, sym_id: SymbolId) -> SimResult<LhsTarget> {
        if let Some(segs) = self.net_alias_segments.get(&sym_id) {
            let mut parts = Vec::with_capacity(segs.len());
            for &(sig, lo, width) in segs {
                let full_w = self.design.signals[sig.0 as usize].width;
                if lo == 0 && width == full_w {
                    parts.push(LhsTarget::Signal(sig));
                } else {
                    parts.push(LhsTarget::SignalSlice { sig, lo, width });
                }
            }
            return Ok(if parts.len() == 1 {
                parts
                    .into_iter()
                    .next()
                    .unwrap_or(LhsTarget::Concat(Vec::new()))
            } else {
                LhsTarget::Concat(parts)
            });
        }
        let sig = self.sym_to_signal.get(&sym_id).copied().ok_or_else(|| {
            SimError::UnsupportedConstruct(format!(
                "LHS symbol '{}' is not a packed integral signal",
                self.elab.symbols[sym_id.0 as usize].full_path
            ))
        })?;
        Ok(LhsTarget::Signal(sig))
    }

    fn lower_unpacked_array_init(
        &mut self,
        array: ArrayId,
        dims: &[(i128, i128)],
        prefix: &[SimExpr],
        arena: &ExprArena,
        eid: ExprId,
        out: &mut Vec<Stmt>,
    ) -> SimResult<()> {
        self.lower_unpacked_array_assign(array, dims, prefix, arena, eid, false, out)
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_unpacked_array_assign(
        &mut self,
        array: ArrayId,
        dims: &[(i128, i128)],
        prefix: &[SimExpr],
        arena: &ExprArena,
        eid: ExprId,
        nonblocking: bool,
        out: &mut Vec<Stmt>,
    ) -> SimResult<()> {
        if dims.is_empty() {
            let rhs = self.lower_bound_expr(arena, eid)?;
            out.push(Stmt::Assign {
                lhs: LhsTarget::ArrayElem {
                    array,
                    indices: prefix.to_vec(),
                    slice: None,
                },
                rhs,
                nonblocking,
            });
            return Ok(());
        }
        let (left, right) = dims[0];
        let cnt = (left.abs_diff(right) + 1) as usize;
        match &arena.get(eid).kind {
            ExprKind::AssignPattern(items) => {
                for (k, (_, sub_eid)) in items.iter().enumerate() {
                    let idx_val = if left <= right {
                        left + k as i128
                    } else {
                        left - k as i128
                    };
                    let mut next_prefix = prefix.to_vec();
                    next_prefix.push(SimExpr::Const(i128_to_logic4(idx_val)));
                    self.lower_unpacked_array_assign(
                        array,
                        &dims[1..],
                        &next_prefix,
                        arena,
                        *sub_eid,
                        nonblocking,
                        out,
                    )?;
                }
                Ok(())
            }
            ExprKind::Symbol(src_sym) => {
                let src_arr = self.sym_to_array.get(src_sym).copied().ok_or_else(|| {
                    SimError::UnsupportedConstruct(format!(
                        "array assignment source '{}' is not an unpacked array",
                        self.elab.symbols[src_sym.0 as usize].full_path
                    ))
                })?;
                let src_dims = self.design.arrays[src_arr.0 as usize].dims.clone();
                if src_dims.len() < dims.len() {
                    return Err(SimError::Elaborate(
                        "unpacked array dimension mismatch in assignment".to_string(),
                    ));
                }
                let src_dim = src_dims[src_dims.len() - dims.len()];
                for k in 0..cnt {
                    let dst_idx = if left <= right {
                        left + k as i128
                    } else {
                        left - k as i128
                    };
                    let src_idx = if src_dim.0 <= src_dim.1 {
                        src_dim.0 + k as i128
                    } else {
                        src_dim.0 - k as i128
                    };
                    let mut next_dst = prefix.to_vec();
                    next_dst.push(SimExpr::Const(i128_to_logic4(dst_idx)));
                    if dims.len() == 1 {
                        let mut src_indices = Vec::new();
                        for (di, _) in next_dst.iter().enumerate() {
                            let sd = src_dims[di];
                            let d_val = if dims[0].0 <= dims[0].1 {
                                sd.0 + k as i128
                            } else {
                                sd.0 - k as i128
                            };
                            let _ = d_val;
                        }
                        src_indices.push(SimExpr::Const(i128_to_logic4(src_idx)));
                        if prefix.is_empty() {
                            out.push(Stmt::Assign {
                                lhs: LhsTarget::ArrayElem {
                                    array,
                                    indices: next_dst,
                                    slice: None,
                                },
                                rhs: SimExpr::ArrayRead {
                                    array: src_arr,
                                    indices: src_indices,
                                },
                                nonblocking,
                            });
                        } else {
                            return Err(SimError::UnsupportedConstruct(
                                "multi-dim whole unpacked array copy is not supported".to_string(),
                            ));
                        }
                    } else {
                        return Err(SimError::UnsupportedConstruct(
                            "multi-dim whole unpacked array copy is not supported".to_string(),
                        ));
                    }
                }
                Ok(())
            }
            other => Err(SimError::UnsupportedConstruct(format!(
                "unsupported unpacked array initializer {other:?}"
            ))),
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn eval_dim_bounds(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        local_typedefs: &BTreeMap<String, RtlType>,
        tree_idx: usize,
        dim_node: NodeId,
    ) -> Option<(i128, i128)> {
        let kids: Vec<NodeId> = self.trees[tree_idx]
            .children(dim_node)
            .filter(|&c| self.trees[tree_idx].kind(c) != SyntaxKind::Attribute)
            .collect();
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(
            self.trees,
            self.elab,
            inst_id,
            scope_prefix,
            gen_consts,
            &mut arena,
        );
        populate_binder_locals(&mut binder, locals, local_typedefs);
        if kids.len() == 2 {
            let le = binder.bind_self(tree_idx, kids[0])?;
            let re = binder.bind_self(tree_idx, kids[1])?;
            let lc = arena.get(le).cval.as_ref().and_then(cval_to_i128)?;
            let rc = arena.get(re).cval.as_ref().and_then(cval_to_i128)?;
            Some((lc, rc))
        } else if kids.len() == 1 {
            let se = binder.bind_self(tree_idx, kids[0])?;
            let n = arena.get(se).cval.as_ref().and_then(cval_to_i128)?;
            (n > 0).then_some((0, n - 1))
        } else {
            None
        }
    }
}

#[derive(Clone, Debug)]
struct LocalInfo {
    slot: LocalSlot,
    ty: RtlType,
    packed_bounds: Option<(i128, i128)>,
    cval: Option<CVal>,
}

fn populate_binder_locals(
    binder: &mut ExprBinder<'_>,
    locals: &BTreeMap<String, LocalInfo>,
    local_typedefs: &BTreeMap<String, RtlType>,
) {
    for (name, info) in locals {
        binder.insert_local(
            name.clone(),
            LocalBinding {
                id: LocalId(info.slot.0),
                ty: info.ty.clone(),
                packed_bounds: info.packed_bounds,
                cval: info.cval.clone(),
            },
        );
    }
    for (name, ty) in local_typedefs {
        binder.local_typedefs.insert(name.clone(), ty.clone());
    }
}

fn find_port_conn<'a>(
    conns: &'a [svlang::PortConn],
    port_name: &str,
    port_idx: usize,
) -> Option<&'a svlang::PortConn> {
    conns
        .iter()
        .find(|c| c.port_name.as_deref() == Some(port_name))
        .or_else(|| {
            conns
                .iter()
                .find(|c| c.port_name.is_none() && !c.wildcard && c.arg_index == port_idx)
        })
        .or_else(|| conns.iter().find(|c| c.wildcard))
}

fn is_net_keyword(kw: &str) -> bool {
    matches!(
        kw,
        "wire"
            | "tri"
            | "wand"
            | "wor"
            | "triand"
            | "trior"
            | "tri0"
            | "tri1"
            | "trireg"
            | "supply0"
            | "supply1"
            | "uwire"
            | "interconnect"
    )
}

fn map_net_keyword(kw: &str, path: &str) -> SimResult<NetKind> {
    match kw {
        "wire" => Ok(NetKind::Wire),
        "tri" => Ok(NetKind::Tri),
        "tri0" => Ok(NetKind::Tri0),
        "tri1" => Ok(NetKind::Tri1),
        other => Err(SimError::UnsupportedConstruct(format!(
            "net type '{other}' on '{path}' is not supported (supported: wire, tri, tri0, tri1)"
        ))),
    }
}

fn merge_net_kind(a: NetKind, b: NetKind, path: &str) -> SimResult<NetKind> {
    match (a, b) {
        (x, y) if x == y => Ok(x),
        (NetKind::Tri0, NetKind::Tri1) | (NetKind::Tri1, NetKind::Tri0) => {
            Err(SimError::Elaborate(format!(
                "conflicting tri0 and tri1 net kinds on aliased net '{path}'"
            )))
        }
        (NetKind::Tri0, _) | (_, NetKind::Tri0) => Ok(NetKind::Tri0),
        (NetKind::Tri1, _) | (_, NetKind::Tri1) => Ok(NetKind::Tri1),
        (NetKind::Tri, _) | (_, NetKind::Tri) => Ok(NetKind::Tri),
        (NetKind::Wire, NetKind::Wire) => Ok(NetKind::Wire),
    }
}

#[derive(Clone, Copy)]
enum BindMode<'a> {
    SelfExpr,
    Cond,
    Assigned(&'a RtlType),
}

fn find_wrap_init_expr(tree: &Tree) -> Option<NodeId> {
    let unit = tree
        .child(tree.root, SyntaxKind::ModuleDecl)
        .or_else(|| tree.child(tree.root, SyntaxKind::PackageDecl))?;
    let data_decl = tree.child(unit, SyntaxKind::DataDecl)?;
    let declarator = tree.child(data_decl, SyntaxKind::Declarator)?;
    tree.children(declarator).find(|&c| {
        !matches!(
            tree.kind(c),
            SyntaxKind::Name | SyntaxKind::Dim | SyntaxKind::Attribute
        )
    })
}

fn collect_lhs_net_slices(
    lhs: &LhsTarget,
    design: &SimDesign,
    out: &mut Vec<(SignalId, u32, u32)>,
) -> bool {
    match lhs {
        LhsTarget::Signal(sig) => {
            if let Some(decl) = design.signals.get(sig.0 as usize) {
                out.push((*sig, 0, decl.width));
                true
            } else {
                false
            }
        }
        LhsTarget::SignalSlice { sig, lo, width } => {
            out.push((*sig, *lo, *width));
            true
        }
        LhsTarget::Concat(parts) => parts
            .iter()
            .all(|part| collect_lhs_net_slices(part, design, out)),
        _ => false,
    }
}

fn default_signal_init(width: u32, signed: bool, four_state: bool, is_net: bool) -> Logic4 {
    if !four_state {
        Logic4::zero(width, signed)
    } else if is_net {
        Logic4::all_z(width, signed)
    } else {
        Logic4::all_x(width, signed)
    }
}

fn extract_net_expr_segments(
    arena: &ExprArena,
    eid: ExprId,
    elab: &ElaboratedDesign,
    sym_meta: &[Option<PackedSymMeta>],
) -> SimResult<Vec<RawNetSeg>> {
    match &arena.get(eid).kind {
        ExprKind::Symbol(sym_id) => {
            let sym = &elab.symbols[sym_id.0 as usize];
            let Some(meta) = sym_meta[sym_id.0 as usize] else {
                return Err(SimError::UnsupportedConstruct(format!(
                    "inout/alias operand '{}' must be a packed net",
                    sym.full_path
                )));
            };
            if !meta.is_net {
                return Err(SimError::UnsupportedConstruct(format!(
                    "inout/alias operand '{}' must be a net",
                    sym.full_path
                )));
            }
            Ok(vec![RawNetSeg {
                sym: *sym_id,
                lo: 0,
                width: meta.width,
            }])
        }
        ExprKind::Concat(parts) => {
            let mut out = Vec::new();
            for &p in parts {
                out.extend(extract_net_expr_segments(arena, p, elab, sym_meta)?);
            }
            Ok(out)
        }
        ExprKind::BitSelect {
            base,
            index,
            bounds,
            elem_width,
        } => {
            let base_w = arena.get(*base).ty.bit_width().unwrap_or(1);
            let idx = arena
                .get(*index)
                .cval
                .as_ref()
                .and_then(cval_to_i128)
                .ok_or_else(|| {
                    SimError::UnsupportedConstruct(
                        "inout/alias bit-select must have constant index".to_string(),
                    )
                })?;
            let bit_lo = map_bit_offset(idx, *bounds, *elem_width, base_w).ok_or_else(|| {
                SimError::Elaborate(format!(
                    "inout/alias bit-select index {idx} out of bounds {:?}",
                    *bounds
                ))
            })?;
            let base_segs = extract_net_expr_segments(arena, *base, elab, sym_meta)?;
            Ok(slice_raw_segs(&base_segs, bit_lo, *elem_width))
        }
        ExprKind::PartSelect {
            base,
            msb,
            lsb,
            bounds,
            elem_width,
        } => {
            let (left, right) = *bounds;
            let count = (msb.abs_diff(*lsb) + 1) as u32;
            let sub_lo = if left >= right {
                (lsb.min(msb) - right).max(0) as u32 * *elem_width
            } else {
                (right - msb.max(lsb)).max(0) as u32 * *elem_width
            };
            let sub_w = count * *elem_width;
            let base_w = arena.get(*base).ty.bit_width().unwrap_or(1);
            if sub_lo + sub_w > base_w {
                return Err(SimError::Elaborate(
                    "inout/alias part-select out of bounds".to_string(),
                ));
            }
            let base_segs = extract_net_expr_segments(arena, *base, elab, sym_meta)?;
            Ok(slice_raw_segs(&base_segs, sub_lo, sub_w))
        }
        other => Err(SimError::UnsupportedConstruct(format!(
            "inout/alias operand {other:?} is not a packed net, slice, or concatenation"
        ))),
    }
}

fn slice_raw_segs(segs: &[RawNetSeg], slice_lo: u32, slice_w: u32) -> Vec<RawNetSeg> {
    let slice_hi = slice_lo + slice_w;
    let mut cursor = 0u32;
    let mut rev_out = Vec::new();
    for seg in segs.iter().rev() {
        let s_lo = cursor;
        let s_hi = cursor + seg.width;
        cursor = s_hi;
        if slice_hi <= s_lo || slice_lo >= s_hi {
            continue;
        }
        let ov_lo = slice_lo.max(s_lo) - s_lo;
        let ov_hi = slice_hi.min(s_hi) - s_lo;
        rev_out.push(RawNetSeg {
            sym: seg.sym,
            lo: seg.lo + ov_lo,
            width: ov_hi - ov_lo,
        });
    }
    rev_out.reverse();
    rev_out
}

fn segs_to_bits_lsb_first(segs: &[RawNetSeg]) -> Vec<(SymbolId, u32)> {
    let mut out = Vec::new();
    for seg in segs.iter().rev() {
        for b in 0..seg.width {
            out.push((seg.sym, seg.lo + b));
        }
    }
    out
}

fn align_slice_alias_segs(
    segs_a: &[RawNetSeg],
    segs_b: &[RawNetSeg],
    edges: &mut Vec<SliceAliasEdge>,
    prefer_a_as_target: bool,
) {
    let bits_a = segs_to_bits_lsb_first(segs_a);
    let bits_b = segs_to_bits_lsb_first(segs_b);
    for (&(sa, ba), &(sb, bb)) in bits_a.iter().zip(bits_b.iter()) {
        if sa == sb && ba == bb {
            continue;
        }
        let (target_sym, target_bit, alias_sym, alias_bit) = if prefer_a_as_target || sa.0 <= sb.0 {
            (sa, ba, sb, bb)
        } else {
            (sb, bb, sa, ba)
        };
        edges.push(SliceAliasEdge {
            lhs_sym: alias_sym,
            lhs_lo: alias_bit,
            lhs_w: 1,
            rhs_segs: vec![RawNetSeg {
                sym: target_sym,
                lo: target_bit,
                width: 1,
            }],
            whole_replace: false,
        });
    }
}

fn strip_output_casts(arena: &ExprArena, mut eid: ExprId) -> ExprId {
    loop {
        match &arena.get(eid).kind {
            ExprKind::Resize { arg, .. }
            | ExprKind::CastSign { arg, .. }
            | ExprKind::CastFourState { arg, .. } => {
                eid = *arg;
            }
            _ => return eid,
        }
    }
}

fn indexed_part_select_lo(
    idx: i128,
    count: u32,
    ascending: bool,
    bounds: (i128, i128),
    elem_width: u32,
    base_w: u32,
) -> Option<u32> {
    let (left, right) = bounds;
    let span = i128::from(count.saturating_sub(1));
    let lsb_idx = if left >= right {
        if ascending {
            idx
        } else {
            idx.checked_sub(span)?
        }
    } else if ascending {
        idx.checked_add(span)?
    } else {
        idx
    };
    let rel = if left >= right {
        if lsb_idx < right || lsb_idx > left {
            return None;
        }
        u32::try_from(lsb_idx - right).ok()?
    } else {
        if lsb_idx < left || lsb_idx > right {
            return None;
        }
        u32::try_from(right - lsb_idx).ok()?
    };
    let bit_lo = rel.checked_mul(elem_width)?;
    let total_w = count.checked_mul(elem_width)?;
    (bit_lo.checked_add(total_w)? <= base_w).then_some(bit_lo)
}

fn size_gate_operand(expr: SimExpr, expr_w: u32, arr_len: u32) -> SimExpr {
    if arr_len == 1 {
        if expr_w == 1 {
            expr
        } else {
            SimExpr::Resize {
                arg: Box::new(expr),
                width: 1,
                signed: false,
            }
        }
    } else if expr_w == 1 {
        SimExpr::Replicate {
            count: arr_len,
            expr: Box::new(expr),
        }
    } else if expr_w == arr_len {
        expr
    } else {
        SimExpr::Resize {
            arg: Box::new(expr),
            width: arr_len,
            signed: false,
        }
    }
}

fn size_gate_enable(expr: SimExpr, en_w: u32, arr_len: u32) -> SimExpr {
    if arr_len == 1 {
        if en_w == 1 {
            expr
        } else {
            SimExpr::Resize {
                arg: Box::new(expr),
                width: 1,
                signed: false,
            }
        }
    } else if en_w == 1 || en_w == arr_len {
        expr
    } else if en_w > arr_len {
        SimExpr::Resize {
            arg: Box::new(expr),
            width: arr_len,
            signed: false,
        }
    } else {
        let pad = arr_len - en_w;
        let msb = SimExpr::Slice {
            base: Box::new(expr.clone()),
            lo: en_w - 1,
            width: 1,
        };
        SimExpr::Concat(vec![
            SimExpr::Replicate {
                count: pad,
                expr: Box::new(msb),
            },
            expr,
        ])
    }
}

fn i128_to_logic4(v: i128) -> Logic4 {
    if let Ok(v64) = i64::try_from(v) {
        Logic4::from_i64(64, true, v64)
    } else {
        let u = v as u128;
        let words = vec![
            u as u32,
            (u >> 32) as u32,
            (u >> 64) as u32,
            (u >> 96) as u32,
        ];
        Logic4::from_planes(128, true, words, vec![0; 4])
    }
}

fn cval_to_ascii_string(cv: &CVal) -> String {
    let byte_count = (cv.w / 8).max(1);
    let mut bytes = Vec::with_capacity(byte_count as usize);
    for i in (0..byte_count).rev() {
        let mut b = 0u8;
        for bit in 0..8 {
            if cv.bit_state(i * 8 + bit) == BitState::One {
                b |= 1 << bit;
            }
        }
        if b != 0 {
            bytes.push(b);
        }
    }
    String::from_utf8_lossy(&bytes).into_owned()
}

fn own_toks(tree: &Tree, node: NodeId) -> Vec<&str> {
    tree.node(node)
        .children
        .iter()
        .filter_map(|c| match *c {
            Child::Token(ti) if !tree.tokens[ti as usize].kind.is_trivia() => {
                Some(&*tree.tokens[ti as usize].text)
            }
            _ => None,
        })
        .collect()
}

fn bit_state_to_bit4(bs: BitState) -> Bit4 {
    match bs {
        BitState::Zero => Bit4::Zero,
        BitState::One => Bit4::One,
        BitState::X => Bit4::X,
        BitState::Z => Bit4::Z,
    }
}

fn cval_to_logic4(cv: &CVal) -> Logic4 {
    let w = cv.w.max(1);
    let mut out = Logic4::zero(w, cv.s);
    for i in 0..w {
        out.set_bit(i, bit_state_to_bit4(cv.bit_state(i)));
    }
    out
}

fn cval_to_i128(cv: &CVal) -> Option<i128> {
    cval_to_logic4(cv).to_i128()
}

fn map_unary(op: UnaryOp) -> SimUnaryOp {
    match op {
        UnaryOp::Plus => SimUnaryOp::Plus,
        UnaryOp::Neg => SimUnaryOp::Neg,
        UnaryOp::BitNot => SimUnaryOp::BitNot,
        UnaryOp::LogNot => SimUnaryOp::LogNot,
        UnaryOp::RedAnd => SimUnaryOp::RedAnd,
        UnaryOp::RedNand => SimUnaryOp::RedNand,
        UnaryOp::RedOr => SimUnaryOp::RedOr,
        UnaryOp::RedNor => SimUnaryOp::RedNor,
        UnaryOp::RedXor => SimUnaryOp::RedXor,
        UnaryOp::RedXnor => SimUnaryOp::RedXnor,
    }
}

fn map_binary(op: BinaryOp) -> SimResult<SimBinaryOp> {
    Ok(match op {
        BinaryOp::Add => SimBinaryOp::Add,
        BinaryOp::Sub => SimBinaryOp::Sub,
        BinaryOp::Mul => SimBinaryOp::Mul,
        BinaryOp::Div => SimBinaryOp::Div,
        BinaryOp::Mod => SimBinaryOp::Mod,
        BinaryOp::BitAnd => SimBinaryOp::BitAnd,
        BinaryOp::BitOr => SimBinaryOp::BitOr,
        BinaryOp::BitXor => SimBinaryOp::BitXor,
        BinaryOp::BitXnor => SimBinaryOp::BitXnor,
        BinaryOp::LogAnd => SimBinaryOp::LogAnd,
        BinaryOp::LogOr => SimBinaryOp::LogOr,
        BinaryOp::Shl => SimBinaryOp::Shl,
        BinaryOp::LShr => SimBinaryOp::LShr,
        BinaryOp::AShr => SimBinaryOp::AShr,
        BinaryOp::Eq => SimBinaryOp::Eq,
        BinaryOp::Neq => SimBinaryOp::Neq,
        BinaryOp::CaseEq => SimBinaryOp::CaseEq,
        BinaryOp::CaseNeq => SimBinaryOp::CaseNeq,
        BinaryOp::WildEq => SimBinaryOp::WildEq,
        BinaryOp::WildNeq => SimBinaryOp::WildNeq,
        BinaryOp::Lt => SimBinaryOp::Lt,
        BinaryOp::Le => SimBinaryOp::Le,
        BinaryOp::Gt => SimBinaryOp::Gt,
        BinaryOp::Ge => SimBinaryOp::Ge,
        other => {
            return Err(SimError::UnsupportedConstruct(format!(
                "binary operator {other:?} is not supported"
            )));
        }
    })
}

fn split_binary_expr(tree: &Tree, node: NodeId) -> Option<(NodeId, &str, NodeId)> {
    let mut lhs = None;
    let mut op = None;
    let mut rhs = None;
    for c in &tree.node(node).children {
        match *c {
            Child::Node(n) => {
                if tree.kind(n) == SyntaxKind::Attribute {
                    continue;
                }
                if lhs.is_none() {
                    lhs = Some(n);
                } else {
                    rhs = Some(n);
                }
            }
            Child::Token(t) => {
                if lhs.is_some() && op.is_none() {
                    op = Some(&*tree.tokens[t as usize].text);
                }
            }
        }
    }
    Some((lhs?, op?, rhs?))
}

fn first_token_text(tree: &Tree, node: NodeId) -> Option<&str> {
    let (tok, _) = tree.token_bounds(node)?;
    Some(&tree.tokens[tok as usize].text)
}

fn second_token_text(tree: &Tree, node: NodeId) -> Option<&str> {
    let toks = tree.token_range(node);
    toks.get(1).map(|&t| &*tree.tokens[t as usize].text)
}

fn first_keyword_text(tree: &Tree, node: NodeId) -> Option<&str> {
    for c in &tree.node(node).children {
        if let Child::Token(t) = *c {
            return Some(&tree.tokens[t as usize].text);
        }
    }
    None
}

fn bare_text(tree: &Tree, node: NodeId) -> String {
    let mut out = String::new();
    for ti in tree.token_range(node) {
        if !out.is_empty() {
            out.push(' ');
        }
        out.push_str(&tree.tokens[ti as usize].text);
    }
    out
}

fn is_sv_base_specifier(s: &str) -> bool {
    let Some(rest) = s.strip_prefix('\'') else {
        return false;
    };
    let rest = rest.strip_prefix(['s', 'S']).unwrap_or(rest);
    matches!(rest, "b" | "B" | "o" | "O" | "d" | "D" | "h" | "H")
}

fn readable_node_text(tree: &Tree, node: NodeId) -> String {
    const MAX_LEN: usize = 96;
    let mut out = String::new();
    let mut prev = "";
    let mut bracket_depth = 0u32;
    for ti in tree.token_range(node) {
        let Some(tok) = tree.tokens.get(ti as usize) else {
            continue;
        };
        let t: &str = &tok.text;
        if t.is_empty() {
            continue;
        }
        if !out.is_empty() {
            let tick_attaches = t.starts_with('\'')
                && prev
                    .chars()
                    .last()
                    .is_some_and(|c| c.is_ascii_alphanumeric() || matches!(c, ')' | ']'));
            let no_space_before = tick_attaches
                || (t == ":" && bracket_depth > 0)
                || matches!(
                    t,
                    "," | ";" | ")" | "]" | "}" | "." | "::" | "[" | "++" | "--"
                );
            let no_space_after = (prev == ":" && bracket_depth > 0)
                || is_sv_base_specifier(prev)
                || matches!(
                    prev,
                    "'" | "'{"
                        | "("
                        | "["
                        | "{"
                        | "."
                        | "::"
                        | "~"
                        | "!"
                        | "~&"
                        | "~|"
                        | "~^"
                        | "^~"
                );
            if !no_space_before && !no_space_after {
                out.push(' ');
            }
        }
        if t == "[" {
            bracket_depth = bracket_depth.saturating_add(1);
        } else if t == "]" {
            bracket_depth = bracket_depth.saturating_sub(1);
        }
        out.push_str(t);
        prev = t;
    }
    let trimmed = out.trim();
    if trimmed.chars().count() > MAX_LEN {
        let mut s: String = trimmed.chars().take(MAX_LEN - 3).collect();
        s.push_str("...");
        s
    } else {
        trimmed.to_string()
    }
}

fn strip_outer_parens(s: &str) -> &str {
    let mut cur = s.trim();
    while cur.starts_with('(') && cur.ends_with(')') {
        let inner = &cur[1..cur.len() - 1];
        let mut depth = 0i32;
        let mut balanced = true;
        for ch in inner.chars() {
            match ch {
                '(' => depth += 1,
                ')' => {
                    depth -= 1;
                    if depth < 0 {
                        balanced = false;
                        break;
                    }
                }
                _ => {}
            }
        }
        if balanced && depth == 0 {
            cur = inner.trim();
        } else {
            break;
        }
    }
    cur
}

fn unquote_sv_string(s: &str) -> String {
    let trimmed = s.trim();
    let inner = trimmed
        .strip_prefix('"')
        .and_then(|x| x.strip_suffix('"'))
        .unwrap_or(trimmed);
    let mut out = String::with_capacity(inner.len());
    let mut chars = inner.chars();
    while let Some(c) = chars.next() {
        if c == '\\' {
            match chars.next() {
                Some('n') => out.push('\n'),
                Some('t') => out.push('\t'),
                Some('"') => out.push('"'),
                Some('\\') | None => out.push('\\'),
                Some(other) => {
                    out.push('\\');
                    out.push(other);
                }
            }
        } else {
            out.push(c);
        }
    }
    out
}

fn is_stmt_kind(kind: SyntaxKind) -> bool {
    matches!(
        kind,
        SyntaxKind::SeqBlock
            | SyntaxKind::IfStmt
            | SyntaxKind::CaseStmt
            | SyntaxKind::LoopStmt
            | SyntaxKind::TimedStmt
            | SyntaxKind::ExprStmt
            | SyntaxKind::EmptyStmt
            | SyntaxKind::ReturnStmt
            | SyntaxKind::DataDecl
            | SyntaxKind::ParamDecl
            | SyntaxKind::TypedefDecl
            | SyntaxKind::ImportDecl
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::backend::{build_backend, BackendKind, CpuScalarBackend, ExecutionConfig};
    use crate::partition::PartitionPlan;
    use crate::scheduler::Kernel;
    use crate::trace::MemoryTraceSink;

    fn compile_src(src: &str) -> SimResult<SimDesign> {
        let inputs = FrontendInputs {
            sources: vec![("test.sv".to_string(), src.to_string())],
            ..FrontendInputs::default()
        };
        compile_to_ir(&inputs)
    }

    fn run_sv(src: &str, max_time: u64) -> SimResult<(Kernel, String)> {
        let design = compile_src(src)?;
        let plan = PartitionPlan::build(&design);
        let mut scalar = Kernel::new(design.clone(), plan, Box::new(CpuScalarBackend), true);
        let mut scalar_sink = MemoryTraceSink::default();
        let _ = scalar.run_until(max_time, &mut scalar_sink)?;
        let scalar_out = scalar.stdout().to_string();

        #[cfg(feature = "parallel")]
        {
            let plan = PartitionPlan::build(&design);
            let backend = build_backend(&ExecutionConfig {
                backend: BackendKind::CpuParallel { threads: Some(2) },
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            })?;
            let mut par = Kernel::new(design, plan, backend, true);
            let mut par_sink = MemoryTraceSink::default();
            let _ = par.run_until(max_time, &mut par_sink)?;
            assert_eq!(par.stdout(), scalar_out, "CpuParallel stdout diverged");
            assert_eq!(
                par_sink.events, scalar_sink.events,
                "CpuParallel trace diverged"
            );
        }
        let _ = (
            build_backend,
            BackendKind::CpuScalar,
            ExecutionConfig::default(),
        );
        Ok((scalar, scalar_out))
    }

    #[test]
    fn r1_wire_tri_tri0_tri1_cst_recovery_and_rejections() -> SimResult<()> {
        // Test wire/tri/tri0/tri1 resolution, comma-separated `inout tri0 a, b`,
        // split non-ANSI `tri0 s; inout s;`, and strong override without contention.
        let src = r#"
module child_ansi(inout tri0 a, b, inout tri1 c);
endmodule

module child_non_ansi(s);
  tri0 s;
  inout s;
endmodule

module top;
  wire w_undriven;
  tri  t_undriven;
  tri0 t0_undriven;
  tri1 t1_undriven;
  tri0 t0_over;
  tri1 t1_over;
  wire contend;
  wire pa, pb, pc, ps;
  logic drv_en = 0;

  child_ansi u0(.a(pa), .b(pb), .c(pc));
  child_non_ansi u1(.s(ps));

  assign t0_over = 1'b1;
  assign t1_over = 1'b0;
  assign contend = 1'b0;
  assign contend = 1'b1;

  initial begin
    #1;
    $display("u=%b/%b/%b/%b o=%b/%b c=%b p=%b/%b/%b/%b",
      w_undriven, t_undriven, t0_undriven, t1_undriven,
      t0_over, t1_over, contend, pa, pb, pc, ps);
    $finish;
  end
endmodule
"#;
        let design = compile_src(src)?;
        let sig_alpha = design
            .signal_by_path("top.pa")
            .ok_or_else(|| SimError::Runtime("missing top.pa".to_string()))?;
        let sig_beta = design
            .signal_by_path("top.pb")
            .ok_or_else(|| SimError::Runtime("missing top.pb".to_string()))?;
        let sig_gamma = design
            .signal_by_path("top.pc")
            .ok_or_else(|| SimError::Runtime("missing top.pc".to_string()))?;
        let sig_split = design
            .signal_by_path("top.ps")
            .ok_or_else(|| SimError::Runtime("missing top.ps".to_string()))?;
        assert_eq!(
            design.signals[sig_alpha.0 as usize].net_kind,
            Some(NetKind::Tri0)
        );
        assert_eq!(
            design.signals[sig_beta.0 as usize].net_kind,
            Some(NetKind::Tri0)
        );
        assert_eq!(
            design.signals[sig_gamma.0 as usize].net_kind,
            Some(NetKind::Tri1)
        );
        assert_eq!(
            design.signals[sig_split.0 as usize].net_kind,
            Some(NetKind::Tri0)
        );

        let (_, out) = run_sv(src, 20)?;
        assert_eq!(out.trim(), "u=z/z/0/1 o=1/0 c=x p=0/0/1/0");

        // Unsupported nettypes (`wand`, `wor`, `trireg`) and conflicting `tri0`+`tri1` must error.
        assert!(compile_src("module m; wand w; endmodule").is_err());
        assert!(compile_src("module m; wor w; endmodule").is_err());
        assert!(compile_src("module m; trireg w; endmodule").is_err());
        assert!(compile_src("module m(inout int x); endmodule").is_err());
        assert!(compile_src("module m(ref logic x); endmodule").is_err());
        assert!(compile_src(
            "module c(inout tri1 x); endmodule
             module t; tri0 w; c u(.x(w)); endmodule"
        )
        .is_err());
        Ok(())
    }

    #[test]
    fn r1_inout_hierarchical_aliasing_and_input_default_no_contention() -> SimResult<()> {
        let src = r#"
module leaf(
  input wire [3:0] dflt = 4'hA,
  inout wire [7:0] io
);
  logic drive = 0;
  logic [7:0] val = 8'h00;
  assign io = drive ? val : 8'hzz;
endmodule

module mid(inout wire [7:0] io);
  logic [3:0] drv = 4'h5;
  leaf u_pos(drv, io);
  leaf u_imp(.io);
endmodule

module top;
  wire [7:0] io;
  wire [3:0] dflt_in = 4'h7;
  mid u_mid(.io(io));
  leaf u_wild(.*);

  initial begin
    #1;
    $display("unconn_dflt=%h conn_dflt=%h init=%b",
      u_mid.u_imp.dflt, u_mid.u_pos.dflt, io);
    u_mid.u_pos.val = 8'hC3;
    u_mid.u_pos.drive = 1'b1;
    #1;
    $display("driven=%h leaf_sees=%h", io, u_wild.io);
    u_wild.val = 8'h5A;
    u_wild.drive = 1'b1;
    #1;
    $display("contend=%b", io);
    u_mid.u_pos.drive = 1'b0;
    #1;
    $display("released=%h", io);
    $finish;
  end
endmodule
"#;
        let design = compile_src(src)?;
        let root_io = design
            .signal_by_path("top.io")
            .ok_or_else(|| SimError::Runtime("missing top.io".to_string()))?;
        assert_eq!(design.signal_by_path("top.u_mid.io"), Some(root_io));
        assert_eq!(design.signal_by_path("top.u_mid.u_pos.io"), Some(root_io));
        assert_eq!(design.signal_by_path("top.u_mid.u_imp.io"), Some(root_io));
        assert_eq!(design.signal_by_path("top.u_wild.io"), Some(root_io));

        let scope_mentions: usize = design
            .scopes
            .iter()
            .map(|sc| sc.signals.iter().filter(|&&s| s == root_io).count())
            .sum();
        assert_eq!(
            scope_mentions, 1,
            "canonical SignalId must appear in one ScopeInfo"
        );

        let (_, out) = run_sv(src, 20)?;
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            vec![
                "unconn_dflt=a conn_dflt=5 init=zzzzzzzz",
                "driven=c3 leaf_sees=c3",
                "contend=x10xx01x",
                "released=5a",
            ]
        );
        Ok(())
    }

    #[test]
    fn r1_inout_slice_concat_net_alias_and_no_latch() -> SimResult<()> {
        let src = r#"
module sub2(inout wire [1:0] p);
  logic en = 0;
  logic [1:0] d = 2'b00;
  assign p = en ? d : 2'bzz;
endmodule

module sub4(inout wire [3:0] io);
  sub2 u_lo(.p(io[1:0]));
  sub2 u_hi(.p(io[3:2]));
endmodule

module top;
  wire [7:0] bus;
  wire [3:0] a, b;
  wire [7:0] w_cat;
  wire [3:0] hi_c, lo_c;
  alias w_cat = {hi_c, lo_c};
  alias a[1:0] = b[3:2];

  logic en_hi = 0, en_a = 0, en_cat = 0;
  assign bus[7:4] = en_hi ? 4'hA : 4'hz;
  assign a[1:0] = en_a ? 2'b10 : 2'bzz;
  assign hi_c = en_cat ? 4'hD : 4'hz;
  assign lo_c = en_cat ? 4'h2 : 4'hz;

  sub4 u_sub4(.io(bus[3:0]));

  initial begin
    #1;
    $display("t0=%b", bus);
    u_sub4.u_lo.d = 2'b11;
    u_sub4.u_lo.en = 1'b1;
    u_sub4.u_hi.d = 2'b01;
    u_sub4.u_hi.en = 1'b1;
    en_hi = 1'b1;
    en_a = 1'b1;
    en_cat = 1'b1;
    #1;
    $display("t1=%h b32=%b cat=%h", bus, b[3:2], w_cat);
    // Release drivers back to 'z -> must return to 'z without latching!
    u_sub4.u_lo.en = 1'b0;
    u_sub4.u_hi.en = 1'b0;
    en_hi = 1'b0;
    en_a = 1'b0;
    en_cat = 1'b0;
    #1;
    $display("t2=%b b32=%b cat=%b", bus, b[3:2], w_cat);
    $finish;
  end
endmodule
"#;
        let (_, out) = run_sv(src, 20)?;
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            vec![
                "t0=zzzzzzzz",
                "t1=a7 b32=10 cat=d2",
                "t2=zzzzzzzz b32=zz cat=zzzzzzzz",
            ]
        );

        // Conflicting constant initializers across `alias` must contend to `'x`.
        let conflict_src = r#"
module top;
  wire a = 1'b1;
  wire b = 1'b0;
  alias a = b;
  initial begin
    #1 $display("a=%b b=%b", a, b);
    $finish;
  end
endmodule
"#;
        let (_, cout) = run_sv(conflict_src, 10)?;
        assert_eq!(cout.trim(), "a=x b=x");
        Ok(())
    }

    #[test]
    fn r1_gate_primitives_tribuf_arrays_and_pulls() -> SimResult<()> {
        let src = r#"
module top;
  logic d = 0, en = 0;
  logic [3:0] vd = 4'b1010, ven = 4'b0000;
  wire y_b1, y_b0, y_n1, y_n0;
  wire [3:0] vbus;
  wire y_and, y_nand, y_or, y_nor, y_xor, y_xnor, y_buf, y_not;
  wire pu, pd;
  logic drv_pu = 0, drv_pd = 0, en_pu = 0, en_pd = 0;

  bufif1 g_b1(y_b1, d, en);
  bufif0 g_b0(y_b0, d, en);
  notif1 g_n1(y_n1, d, en);
  notif0 g_n0(y_n0, d, en);
  bufif1 g_vec [3:0] (vbus, vd, ven);

  and  (y_and,  vd[1], vd[3]);
  nand (y_nand, vd[1], vd[3]);
  or   (y_or,   vd[0], vd[1]);
  nor  (y_nor,  vd[0], vd[1]);
  xor  (y_xor,  vd[0], vd[1]);
  xnor (y_xnor, vd[0], vd[1]);
  buf  (y_buf,  vd[1]);
  not  (y_not,  vd[1]);

  pullup   (pu);
  pulldown (pd);
  bufif1 (pu, drv_pu, en_pu);
  bufif1 (pd, drv_pd, en_pd);

  initial begin
    d = 1'b1; en = 1'b1;
    ven = 4'b1100;
    #1;
    $display("gates=%b%b%b%b vec=%b logic=%b%b%b%b%b%b%b%b pull=%b%b",
      y_b1, y_b0, y_n1, y_n0, vbus,
      y_and, y_nand, y_or, y_nor, y_xor, y_xnor, y_buf, y_not,
      pu, pd);
    en = 1'bx;
    drv_pu = 1'b0; en_pu = 1'b1;
    drv_pd = 1'b1; en_pd = 1'b1;
    #1;
    $display("x_en=%b%b%b%b pull_over=%b%b", y_b1, y_b0, y_n1, y_n0, pu, pd);
    $finish;
  end
endmodule
"#;
        let (_, out) = run_sv(src, 20)?;
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            vec![
                "gates=1z0z vec=10zz logic=10101010 pull=10",
                "x_en=xxxx pull_over=01",
            ]
        );
        Ok(())
    }

    #[test]
    fn r2_functions_return_name_assign_recursion_pkg_and_always_star() -> SimResult<()> {
        let src = r#"
package math_pkg;
  function automatic int add_one(int x);
    return x + 1;
  endfunction
endpackage

module top;
  import math_pkg::*;
  logic [7:0] sig_in = 8'd10;
  logic [7:0] star_out;
  logic [3:0] small_io = 4'd3;
  int r1, r2, r3, r4;

  function automatic int fact(int n);
    if (n <= 1) return 1;
    return n * fact(n - 1);
  endfunction

  function [7:0] name_ret(input [7:0] a);
    name_ret = a + 8'd5;
  endfunction

  function automatic int bump_inout(inout int v, output int doubled);
    v = v + 2;
    doubled = v * 2;
    return v;
  endfunction

  function automatic int read_sig_fn();
    return sig_in + 8'd1;
  endfunction

  function automatic void side_fn(input int x);
    r4 = x * 3;
  endfunction

  always @* begin
    star_out = read_sig_fn();
  end

  function int static_sum(input int n);
    int acc = 100;
    for (int i = 0; i < n; i = i + 1) begin
      acc = acc + i;
    end
    return acc;
  endfunction

  initial begin
    r1 = fact(5);
    r2 = name_ret(8'd7);
    r3 = bump_inout(small_io, r4);
    $display("f=%0d nr=%0d io=%0d r3=%0d r4=%0d pkg=%0d st1=%0d st2=%0d",
      r1, r2, small_io, r3, r4, math_pkg::add_one(41), static_sum(3), static_sum(3));
    void'(side_fn(9));
    #1 sig_in = 8'd15;
    #1;
    $display("side=%0d star=%0d", r4, star_out);
    sig_in = 8'd25;
    #1;
    $display("star2=%0d", star_out);
    $finish;
  end
endmodule
"#;
        let (_, out) = run_sv(src, 20)?;
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            vec![
                "f=120 nr=12 io=5 r3=5 r4=10 pkg=42 st1=103 st2=106",
                "side=27 star=16",
                "star2=26",
            ]
        );
        Ok(())
    }

    #[test]
    fn r2_tasks_delays_events_static_automatic_and_writebacks() -> SimResult<()> {
        let src = r#"
module worker;
  task automatic pulse(output logic q, input int d);
    q = 1'b1;
    #(d) q = 1'b0;
  endtask
endmodule

module top;
  logic clk = 0;
  logic pulse_q = 0;
  logic [7:0] res = 0;
  int st_a, st_b, au_a, au_b;
  worker u_w();

  always #5 clk = ~clk;

  task static count_static(output int y);
    int c = 0;
    c = c + 1;
    y = c;
  endtask

  task automatic count_auto(output int y);
    int c = 0;
    c = c + 1;
    y = c;
  endtask

  task non_ansi_early;
    input [7:0] x;
    output [7:0] y;
    @(posedge clk);
    if (x == 0) begin
      y = 8'hEE;
      return;
    end
    y = x + 8'd1;
  endtask

  initial begin
    count_static(st_a);
    count_static(st_b);
    count_auto(au_a);
    count_auto(au_b);
    u_w.pulse(pulse_q, 3);
    non_ansi_early(8'd0, res);
    $display("st=%0d/%0d au=%0d/%0d pq=%b res=%h t=%0t",
      st_a, st_b, au_a, au_b, pulse_q, res, $time);
    non_ansi_early(8'd9, res);
    $display("res2=%0d t=%0t", res, $time);
    $finish;
  end
endmodule
"#;
        let (_, out) = run_sv(src, 50)?;
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            vec!["st=1/2 au=1/1 pq=0 res=ee t=5", "res2=10 t=15",]
        );
        Ok(())
    }

    #[test]
    fn r3_packed_struct_members_nested_slices_signedness_and_patterns() -> SimResult<()> {
        let src = r#"
typedef struct packed {
  logic [7:0] tag;
  logic signed [7:0] delta;
  logic [0:3] asc;
} inner_t;

typedef struct packed {
  logic [3:0] hdr;
  inner_t inner;
} outer_t;

module top;
  outer_t o = '{hdr: 4'h5, inner: '{tag: 8'hAA, delta: -8'sd12, asc: 4'b1001}};
  outer_t o2;
  logic signed [7:0] s_read;
  logic [3:0] slice_out;
  int cmp_neg;

  function automatic outer_t make_outer(input logic [3:0] h, input logic signed [7:0] d);
    outer_t tmp = '{default: 1'b0};
    tmp.hdr = h;
    tmp.inner.delta = d;
    tmp.inner.tag = 8'h3C;
    tmp.inner.asc[0:1] = 2'b11;
    return tmp;
  endfunction

  initial begin
    #1;
    s_read = o.inner.delta;
    cmp_neg = (o.inner.delta < 0) ? 1 : 0;
    slice_out = o.inner.tag[3:0];
    $display("init hdr=%h tag=%h delta=%0d cmp=%0d asc=%b sl=%h",
      o.hdr, o.inner.tag, o.inner.delta, cmp_neg, o.inner.asc, slice_out);
    o.inner.tag[7:4] = 4'hF;
    o.inner.asc[2] = 1'b1;
    o2 = make_outer(4'h9, -8'sd5);
    #1;
    $display("upd tag=%h asc=%b fn_hdr=%h fn_delta=%0d fn_asc=%b",
      o.inner.tag, o.inner.asc, o2.hdr, o2.inner.delta, o2.inner.asc);
    $finish;
  end
endmodule
"#;
        let (_, out) = run_sv(src, 20)?;
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            vec![
                "init hdr=5 tag=aa delta=-12 cmp=1 asc=1001 sl=a",
                "upd tag=fa asc=1011 fn_hdr=9 fn_delta=-5 fn_asc=1100",
            ]
        );
        Ok(())
    }

    #[test]
    fn r4_unpacked_arrays_and_readmem_hex_bin() -> SimResult<()> {
        let tmp_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("target")
            .join("frontend_test_tmp");
        std::fs::create_dir_all(&tmp_dir)?;
        let hex_path = tmp_dir.join("prog.hex");
        let bin_path = tmp_dir.join("flags.bin");
        std::fs::write(
            &hex_path,
            "// header comment\n12_34 /* block */ abcd\n@02 00ef dead\n",
        )?;
        std::fs::write(
            &bin_path,
            "1010_0101 // byte 0\nxxxx_zzzz\n0000_1111\n1111_0000\n",
        )?;

        let hex_str = hex_path.display().to_string();
        let bin_str = bin_path.display().to_string();
        let src = format!(
            r#"
typedef struct packed {{
  logic [7:0] op;
  logic signed [7:0] imm;
}} inst_t;

module top;
  logic [15:0] rom [0:3];
  logic [7:0] flags [3:0];
  logic [7:0] mat [0:1][2:0];
  logic signed [7:0] neg_idx [-2:1] = '{{8'd10, 8'd20, 8'd30, 8'd40}};
  inst_t prog [0:1];
  logic [15:0] oob_v;

  initial begin
    $readmemh("{hex_str}", rom, 0, 3);
    $readmemb("{bin_str}", flags);
    mat[0][2] = 8'h55;
    mat[1][0] = 8'h99;
    prog[0] = '{{op: 8'hA1, imm: -8'sd7}};
    prog[1].op = 8'hB2;
    prog[1].imm = 8'sd12;
    oob_v = rom[99];
    rom[99] = 16'hFFFF;
    #1;
    $display("rom=%h/%h/%h/%h oob=%b", rom[0], rom[1], rom[2], rom[3], oob_v);
    $display("flags=%b/%b/%b/%b", flags[0], flags[1], flags[2], flags[3]);
    $display("mat=%h/%h neg=%0d/%0d p=%h/%0d/%h",
      mat[0][2], mat[1][0], neg_idx[-2], neg_idx[1],
      prog[0].op, prog[0].imm, prog[1].op);
    $finish;
  end
endmodule
"#
        );
        let res = run_sv(&src, 20);
        let _ = std::fs::remove_dir_all(&tmp_dir);
        let (_, out) = res?;
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            vec![
                "rom=1234/abcd/00ef/dead oob=xxxxxxxxxxxxxxxx",
                "flags=10100101/xxxxzzzz/00001111/11110000",
                "mat=55/99 neg=10/40 p=a1/-7/b2",
            ]
        );
        Ok(())
    }

    #[test]
    fn r1_to_r4_adversarial_edge_cases() -> SimResult<()> {
        let tmp_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("target")
            .join("frontend_test_tmp2");
        std::fs::create_dir_all(&tmp_dir)?;
        let rev_hex = tmp_dir.join("rev.hex");
        std::fs::write(&rev_hex, "aa bb cc dd\n")?;
        let rev_str = rev_hex.display().to_string();

        let src = format!(
            r#"
typedef struct packed {{
  logic [3:0] hi;
  logic [3:0] lo;
}} nib_t;

module io_cat_child(inout wire [7:0] bus);
  logic en = 0;
  logic [7:0] drv = 8'h00;
  assign bus = en ? drv : 8'hzz;
endmodule

module top;
  wire [3:0] ch, cl;
  logic en_ch = 0;
  assign ch = en_ch ? 4'h9 : 4'hz;
  io_cat_child u_cat(.bus({{ch, cl}}));

  wire z_in = 1'bz;
  wire z_out;
  logic z_en = 1'b1;
  bufif1 gz(z_out, z_in, z_en);

  logic [15:0] v = 16'hABCD;
  logic [3:0] idx_sel = 4'd4;
  logic [7:0] ips_out;
  nib_t arr [0:3];
  logic [7:0] rmem [0:3];
  logic clk = 0;
  always #5 clk = ~clk;

  function automatic bit is_even(int n);
    if (n == 0) return 1'b1;
    return is_odd(n - 1);
  endfunction

  function automatic bit is_odd(int n);
    if (n == 0) return 1'b0;
    return is_even(n - 1);
  endfunction

  function automatic nib_t make_nib(input logic [3:0] a, input logic [3:0] b);
    return '{{hi: a, lo: b}};
  endfunction

  function omit_ret(input a);
    omit_ret = ~a;
  endfunction

  task automatic set_lo(inout logic [3:0] dst, input logic [3:0] val);
    dst = dst ^ val;
  endtask

  always_comb begin
    ips_out = v[idx_sel +: 8];
  end

  always_ff @(posedge clk) begin
    arr[0].hi <= 4'hE;
    arr[0].lo <= 4'h7;
  end

  initial begin
    $readmemh("{rev_str}", rmem, 3, 1);
    arr[1] = '{{hi: 4'h1, lo: 4'h2}};
    set_lo(arr[1].lo, 4'hF);
    #1;
    $display("cat0=%b/%b zout=%b mut=%b/%b fnm=%h omit=%b ips=%h rmem=%h/%h/%h",
      ch, cl, z_out, is_even(6), is_odd(6), make_nib(4'h5, 4'hA).lo,
      omit_ret(1'b0), ips_out, rmem[3], rmem[2], rmem[1]);
    u_cat.drv = 8'h34;
    u_cat.en = 1'b1;
    #1;
    $display("cat1=%h/%h", ch, cl);
    en_ch = 1'b1;
    #1;
    $display("cat_x=%b/%h", ch, cl);
    u_cat.en = 1'b0;
    en_ch = 1'b0;
    @(posedge clk);
    #1;
    $display("cat_rel=%b/%b nba=%h/%h arr1=%h/%h",
      ch, cl, arr[0].hi, arr[0].lo, arr[1].hi, arr[1].lo);
    $finish;
  end
endmodule
"#
        );
        let res = run_sv(&src, 40);
        let _ = std::fs::remove_dir_all(&tmp_dir);
        let (_, out) = res?;
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            vec![
                "cat0=zzzz/zzzz zout=x mut=1/0 fnm=a omit=1 ips=bc rmem=aa/bb/cc",
                "cat1=3/4",
                "cat_x=x0x1/4",
                "cat_rel=zzzz/zzzz nba=e/7 arr1=1/d",
            ]
        );
        Ok(())
    }

    #[test]
    fn r4_unpacked_array_decl_default_and_keyed_initializers() -> SimResult<()> {
        let src = r#"
typedef struct packed {
  logic [3:0] a;
  logic [3:0] b;
} pair_t;

module top;
  logic [7:0] a_keyed [0:3] = '{1: 8'hAA, default: 8'h55};
  logic [7:0] a_def   [0:3] = '{default: 8'h5A};
  logic [7:0] mat     [0:1][0:1] = '{0: '{0: 8'h11, default: 8'h22}, default: '{default: 8'h33}};
  pair_t      p_arr   [0:2] = '{1: '{a: 4'hA, b: 4'hB}, default: '{a: 4'h1, b: 4'h2}};

  initial begin
    #1;
    $display("keyed=%h/%h/%h/%h def=%h/%h",
      a_keyed[0], a_keyed[1], a_keyed[2], a_keyed[3], a_def[0], a_def[3]);
    $display("mat=%h/%h/%h/%h pair=%h%h/%h%h/%h%h",
      mat[0][0], mat[0][1], mat[1][0], mat[1][1],
      p_arr[0].a, p_arr[0].b, p_arr[1].a, p_arr[1].b, p_arr[2].a, p_arr[2].b);
    $finish;
  end
endmodule
"#;
        let (_, out) = run_sv(src, 20)?;
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            vec![
                "keyed=55/aa/55/55 def=5a/5a",
                "mat=11/22/33/33 pair=12/ab/12",
            ]
        );
        Ok(())
    }

    #[test]
    fn r2_static_locals_inside_automatic_subroutines_and_always_comb() -> SimResult<()> {
        let src = r#"
module top;
  logic [7:0] a = 8'd1;
  logic [31:0] y_comb;
  wire  [31:0] w_cont;

  function automatic int auto_with_static_local(input int x);
    static int cnt = 0;
    cnt = cnt + x;
    return cnt;
  endfunction

  function automatic int rec_with_static_cnt(input int n);
    static int calls = 0;
    int frame_val;
    calls = calls + 1;
    frame_val = n * 10;
    if (n <= 1) return frame_val + calls;
    return rec_with_static_cnt(n - 1) + frame_val;
  endfunction

  function automatic int comb_state_fn(input logic [7:0] v);
    static int acc = 0;
    acc = acc + int'(v);
    return acc;
  endfunction

  function static int wire_state_fn(input logic [7:0] v);
    int acc = 0;
    acc = acc + int'(v) * 2;
    return acc;
  endfunction

  task automatic task_with_static(input int inc, output int out_cnt, output int out_auto);
    static int tcnt = 10;
    int loc;
    loc = inc * 2;
    #1;
    tcnt = tcnt + inc;
    out_cnt = tcnt;
    out_auto = loc;
  endtask

  always_comb begin
    y_comb = comb_state_fn(a);
  end
  assign w_cont = wire_state_fn(a);

  int c1, c2, r1, tc1, ta1, tc2, ta2;
  initial begin
    #1;
    c1 = auto_with_static_local(3);
    c2 = auto_with_static_local(5);
    r1 = rec_with_static_cnt(3);
    $display("auto_st=%0d/%0d rec=%0d comb0=%0d wire0=%0d", c1, c2, r1, y_comb, w_cont);
    a = 8'd4;
    #1;
    $display("comb1=%0d wire1=%0d", y_comb, w_cont);
    task_with_static(2, tc1, ta1);
    task_with_static(5, tc2, ta2);
    $display("task=%0d/%0d %0d/%0d", tc1, ta1, tc2, ta2);
    $finish;
  end
endmodule
"#;
        let (_, out) = run_sv(src, 40)?;
        let lines: Vec<&str> = out.lines().collect();
        // comb0 runs at t=0 with a=1 -> 1; wire0 runs at t=0 with a=1 -> 2.
        // rec_with_static_cnt(3): calls=1 (frame 30), calls=2 (frame 20), calls=3 (frame 10+3=13) => 30+20+13 = 63.
        // At t=1 a=4 -> comb1 = 1 + 4 = 5, wire1 = 2 + 8 = 10.
        // task_with_static: tcnt starts 10 -> +2=12 (loc=4) -> +5=17 (loc=10).
        assert_eq!(
            lines,
            vec![
                "auto_st=3/8 rec=63 comb0=1 wire0=2",
                "comb1=5 wire1=10",
                "task=12/4 17/10",
            ]
        );
        Ok(())
    }

    #[test]
    fn r2_hierarchical_function_calls_in_expressions() -> SimResult<()> {
        let src = r#"
typedef struct packed {
  logic [3:0] hi;
  logic [3:0] lo;
} s_t;

module leaf;
  function automatic int fn(input int x);
    return x + 10;
  endfunction
  function automatic int g(input int x);
    return x * 2;
  endfunction
  function automatic s_t get_s(input logic [3:0] v);
    return '{hi: v, lo: v + 4'd1};
  endfunction
  task automatic bad_task(input int x);
    $display("%0d", x);
  endtask
endmodule

module mid;
  leaf s0();
  for (genvar i = 0; i < 2; i++) begin : gen_b
    function automatic int gfn(input int x);
      return x + (i + 1) * 100;
    endfunction
  end
endmodule

module top;
  mid m0();
  leaf u1();

  int v1, v2, v3, v4, v5;
  logic [3:0] f1, f2;
  s_t ps;
  logic signed [15:0] sv;

  initial begin
    v1 = m0.s0.fn(5);
    v2 = 1 + m0.s0.fn(u1.g(5)) * 2;
    v3 = $root.top.m0.s0.fn(2);
    v4 = m0.gen_b[1].gfn(7);
    f1 = (m0.s0.get_s(4'd5)).lo;
    f2 = m0.s0.get_s(4'd6).hi;
    ps = '{hi: m0.s0.fn(1), lo: m0.s0.fn(2)};
    sv = signed'(m0.s0.fn(-12));
    if (m0.s0.fn(5) == 15) begin
      v5 = 99;
    end else begin
      v5 = 0;
    end
    #1;
    $display("v=%0d/%0d/%0d/%0d/%0d f=%0d/%0d ps=%h/%h sv=%0d",
      v1, v2, v3, v4, v5, f1, f2, ps.hi, ps.lo, sv);
    $finish;
  end
endmodule
"#;
        let (_, out) = run_sv(src, 20)?;
        assert_eq!(out.trim(), "v=15/41/12/207/99 f=6/6 ps=b/c sv=-2");

        let task_in_expr = r"
module sub;
  task automatic t(input int x); endtask
endmodule
module top;
  sub s0();
  int v;
  initial v = s0.t(5);
endmodule
";
        let err = compile_src(task_in_expr).unwrap_err();
        assert!(matches!(err, SimError::UnsupportedConstruct(_)));
        Ok(())
    }

    #[test]
    fn r1_per_bit_net_kind_partial_pull_and_slice_alias_vcd_fst() -> SimResult<()> {
        let src = r#"
module top;
  wire [3:0] bus;
  pullup(bus[0]);
  pulldown(bus[3]);
  logic en = 0;
  assign bus[0] = en ? 1'b0 : 1'bz;
  assign bus[3] = en ? 1'b1 : 1'bz;

  wire [3:0] w;
  tri0 [3:0] t0;
  alias w[1:0] = t0[1:0];

  wire [3:0] wd;
  tri0 [1:0] d0;
  tri1 [1:0] d1;
  alias wd[1:0] = d0;
  alias wd[3:2] = d1;

  initial begin
    #1;
    $display("idle=%b w=%b t0=%b wd=%b", bus, w, t0, wd);
    en = 1;
    #1;
    $display("over=%b", bus);
    en = 0;
    #1;
    $display("rel=%b", bus);
    $finish;
  end
endmodule
"#;
        let (kernel, out) = run_sv(src, 20)?;
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            vec!["idle=0zz1 w=zz00 t0=0000 wd=1100", "over=1zz0", "rel=0zz1",]
        );
        // Zero synthetic slice signals leaked into top scope!
        let sig_names: Vec<&str> = kernel.design().scopes[0]
            .signals
            .iter()
            .map(|id| kernel.design().signals[id.0 as usize].name.as_str())
            .collect();
        assert_eq!(sig_names, vec!["bus", "en", "w", "t0", "wd", "d0", "d1"]);

        // Verify VcdSink emits exact declared signals without synthetic slices.
        let design = compile_src(src)?;
        let plan = PartitionPlan::build(&design);
        let mut vcd_buf = Vec::new();
        {
            let mut vcd_sink = crate::trace::VcdSink::new(&mut vcd_buf);
            let mut k = Kernel::new(
                design.clone(),
                plan.clone(),
                Box::new(CpuScalarBackend),
                true,
            );
            let _ = k.run_until(20, &mut vcd_sink)?;
        }
        let vcd_str = String::from_utf8_lossy(&vcd_buf);
        assert_eq!(vcd_str.matches("$var ").count(), 7);
        assert!(vcd_str.contains("b0zz1 !"), "vcd:\n{vcd_str}");
        assert!(vcd_str.contains("b1zz0 !"), "vcd:\n{vcd_str}");
        assert!(vcd_str.contains("b1100 %"), "vcd:\n{vcd_str}");

        // Verify FstSink round-trip with fst-reader when `fst` feature is enabled.
        #[cfg(feature = "fst")]
        {
            let mut fst_buf = std::io::Cursor::new(Vec::<u8>::new());
            {
                let mut fst_sink = crate::trace::FstSink::new(&mut fst_buf);
                let mut k = Kernel::new(design, plan, Box::new(CpuScalarBackend), true);
                let _ = k.run_until(20, &mut fst_sink)?;
            }
            fst_buf.set_position(0);
            let mut reader = fst_reader::FstReader::open_and_read_time_table(fst_buf)
                .map_err(|e| SimError::Runtime(format!("fst-reader open failed: {e}")))?;
            let mut var_handles = BTreeMap::new();
            reader
                .read_hierarchy(|item| {
                    if let fst_reader::FstHierarchyEntry::Var { name, handle, .. } = item {
                        var_handles.insert(name, handle.get_index());
                    }
                })
                .map_err(|e| SimError::Runtime(format!("fst-reader hierarchy failed: {e}")))?;
            assert_eq!(var_handles.len(), 7);
            let bus_h = var_handles["bus"];
            let w_h = var_handles["w"];
            let mut bus_vals = Vec::new();
            let mut w_vals = Vec::new();
            let filter = fst_reader::FstFilter::all();
            reader
                .read_signals(&filter, |time, handle, val| {
                    if let fst_reader::FstSignalValue::String(bytes) = val {
                        let s = String::from_utf8_lossy(bytes).into_owned();
                        if handle.get_index() == bus_h {
                            bus_vals.push((time, s));
                        } else if handle.get_index() == w_h {
                            w_vals.push((time, s));
                        }
                    }
                    Ok::<(), std::convert::Infallible>(())
                })
                .map_err(|e| SimError::Runtime(format!("fst-reader signals failed: {e}")))?;
            assert!(bus_vals.contains(&(0, "0zz1".to_string())));
            assert!(bus_vals.contains(&(1, "1zz0".to_string())));
            assert!(bus_vals.contains(&(2, "0zz1".to_string())));
            assert!(w_vals.contains(&(0, "zz00".to_string())));
        }

        // Negative checks: conflicting tri0 vs tri1 on partial alias and pullup on tri0 net.
        let bad_alias = r"
module top;
  tri0 [3:0] a;
  tri1 [3:0] b;
  alias a[1:0] = b[1:0];
endmodule
";
        assert!(matches!(
            compile_src(bad_alias),
            Err(SimError::Elaborate(_))
        ));

        let bad_pull = r"
module top;
  tri0 [3:0] bus;
  pullup(bus[0]);
endmodule
";
        assert!(matches!(compile_src(bad_pull), Err(SimError::Elaborate(_))));

        Ok(())
    }
}
