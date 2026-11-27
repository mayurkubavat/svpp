//! `svlang` front-end adapter: lowers IEEE 1800-2023 SystemVerilog into [`SimDesign`].
//!
//! # Architectural Boundary
//!
//! **This is the ONLY module in `svrun` permitted to import `svlang`.**
//! Every downstream module (`value`, `ir`, `partition`, `backend`, `scheduler`,
//! `trace`, `debug`, `session`) operates solely on `svrun`'s own IR types.

use std::collections::BTreeMap;
use std::path::PathBuf;

use svlang::syntax::Child;
use svlang::{
    BinaryOp, BitState, CVal, Compilation, Driver, ElabItem, ElabItemKind, ElaboratedDesign,
    ExprArena, ExprBinder, ExprId, ExprKind, InstanceId, LocalBinding, LocalId, NodeId, PortDir,
    RtlType, Severity, SymbolId, SymbolKind, SyntaxKind, Tree, UnaryOp,
};

use crate::error::{SimError, SimResult};
use crate::ir::{
    CaseKind, DisplayKind, EdgeKind, ExecDomain, FormatArg, LhsTarget, LocalSlot, ProcessDecl,
    ProcessId, ProcessKind, ScopeId, ScopeInfo, SensitivityItem, SignalDecl, SignalId, SimBinaryOp,
    SimDesign, SimExpr, SimUnaryOp, Stmt,
};
use crate::value::{Bit4, Logic4};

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
    design: SimDesign,
    inst_to_scope: BTreeMap<InstanceId, ScopeId>,
    sym_to_signal: BTreeMap<SymbolId, SignalId>,
    next_local_slot: u32,
}

impl<'a> IrLowerer<'a> {
    fn new(trees: &'a [Tree], elab: &'a ElaboratedDesign) -> Self {
        let top = elab
            .tops
            .first()
            .and_then(|id| elab.instances.get(id.0 as usize))
            .map(|inst| inst.definition.clone())
            .unwrap_or_default();
        Self {
            trees,
            elab,
            design: SimDesign {
                top,
                ..SimDesign::default()
            },
            inst_to_scope: BTreeMap::new(),
            sym_to_signal: BTreeMap::new(),
            next_local_slot: 0,
        }
    }

    fn finish(self) -> SimDesign {
        self.design
    }

    fn lower_all(&mut self) -> SimResult<()> {
        // Pass 1: allocate scopes and signals for every elaborated instance.
        for inst in &self.elab.instances {
            let scope_id = ScopeId(self.design.scopes.len() as u32);
            self.inst_to_scope.insert(inst.id, scope_id);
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

        // Allocate signals for all packed ports, variables, and nets.
        for sym in &self.elab.symbols {
            let is_net = match &sym.kind {
                SymbolKind::Param { .. } | SymbolKind::Genvar => continue,
                SymbolKind::Port { is_net, .. } => *is_net,
                SymbolKind::Net { .. } => true,
                SymbolKind::Var => false,
            };
            let Some((width, signed, four_state)) = sym.ty.integral_shape() else {
                continue;
            };
            let Some(&scope_id) = self.inst_to_scope.get(&sym.instance) else {
                continue;
            };
            let init = if let Some(cv) = &sym.cval {
                let converted = cval_to_logic4(cv).resize(width, cv.s).with_signed(signed);
                if four_state {
                    converted
                } else {
                    converted.to_two_state()
                }
            } else if !four_state {
                Logic4::zero(width, signed)
            } else if is_net {
                Logic4::all_z(width, signed)
            } else {
                Logic4::all_x(width, signed)
            };

            let sig_id = SignalId(self.design.signals.len() as u32);
            self.sym_to_signal.insert(sym.id, sig_id);
            self.design
                .signal_by_path
                .insert(sym.full_path.clone(), sig_id);
            self.design.scopes[scope_id.0 as usize].signals.push(sig_id);
            self.design.signals.push(SignalDecl {
                id: sig_id,
                name: sym.rel_path.clone(),
                full_path: sym.full_path.clone(),
                scope: scope_id,
                width,
                signed,
                four_state,
                is_net,
                init,
            });
        }

        // Pass 2: lower dynamic declaration initializers (e.g. `wire y = a & b;`).
        for sym in &self.elab.symbols {
            let Some(&sig_id) = self.sym_to_signal.get(&sym.id) else {
                continue;
            };
            let Some((tree_idx, init_node)) = sym.init_node else {
                continue;
            };
            if sym.cval.is_some() {
                continue;
            }
            let scope_id = self.inst_to_scope[&sym.instance];
            let expr = self.bind_and_lower_assigned_expr(
                sym.instance,
                &sym.init_scope_prefix,
                &[],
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
            let body = Stmt::Assign {
                lhs: LhsTarget::Signal(sig_id),
                rhs: expr,
                nonblocking: false,
            };
            self.push_process(
                scope_id,
                format!("{}.init#{}", sym.full_path, self.design.processes.len()),
                kind,
                body,
            );
        }

        // Pass 3: lower module port connections (`input` parent->child, `output` child->parent).
        for inst in &self.elab.instances {
            let Some(parent_id) = inst.parent else {
                continue;
            };
            let parent_scope = self.inst_to_scope[&parent_id];
            let mut port_idx = 0usize;
            for conn in &inst.port_conns {
                if conn.wildcard {
                    continue;
                }
                let formal_sym_id = if let Some(pname) = &conn.port_name {
                    inst.ports
                        .iter()
                        .copied()
                        .find(|&sid| self.elab.symbols[sid.0 as usize].name == *pname)
                } else {
                    let s = inst.ports.get(port_idx).copied();
                    port_idx += 1;
                    s
                };
                let Some(formal_sym_id) = formal_sym_id else {
                    continue;
                };
                let Some(&child_sig) = self.sym_to_signal.get(&formal_sym_id) else {
                    continue;
                };
                let formal_sym = &self.elab.symbols[formal_sym_id.0 as usize];
                let SymbolKind::Port { dir, .. } = formal_sym.kind else {
                    continue;
                };

                let actual_expr_node = if let Some((ti, en)) = conn.expr {
                    Some((ti, en))
                } else if conn.implicit_named {
                    None
                } else {
                    continue;
                };

                match dir {
                    PortDir::Input => {
                        let rhs = if let Some((ti, en)) = actual_expr_node {
                            self.bind_and_lower_assigned_expr(
                                parent_id,
                                &conn.scope_prefix,
                                &conn.gen_consts,
                                &BTreeMap::new(),
                                ti,
                                en,
                                &formal_sym.ty,
                            )?
                        } else if let Some(psym) = self.elab.instances[parent_id.0 as usize]
                            .resolve_lexical(&conn.scope_prefix, &formal_sym.name)
                        {
                            let Some(&psig) = self.sym_to_signal.get(&psym) else {
                                continue;
                            };
                            SimExpr::Signal(psig)
                        } else {
                            continue;
                        };
                        let body = Stmt::Assign {
                            lhs: LhsTarget::Signal(child_sig),
                            rhs,
                            nonblocking: false,
                        };
                        self.push_process(
                            parent_scope,
                            format!("{}.port_in.{}", inst.path, formal_sym.name),
                            ProcessKind::ContinuousAssign,
                            body,
                        );
                    }
                    PortDir::Output => {
                        let lhs = if let Some((ti, en)) = actual_expr_node {
                            self.lower_lhs_node(
                                parent_id,
                                &conn.scope_prefix,
                                &conn.gen_consts,
                                &BTreeMap::new(),
                                ti,
                                en,
                            )?
                        } else if let Some(psym) = self.elab.instances[parent_id.0 as usize]
                            .resolve_lexical(&conn.scope_prefix, &formal_sym.name)
                        {
                            let Some(&psig) = self.sym_to_signal.get(&psym) else {
                                continue;
                            };
                            LhsTarget::Signal(psig)
                        } else {
                            continue;
                        };
                        let body = Stmt::Assign {
                            lhs,
                            rhs: SimExpr::Signal(child_sig),
                            nonblocking: false,
                        };
                        self.push_process(
                            parent_scope,
                            format!("{}.port_out.{}", inst.path, formal_sym.name),
                            ProcessKind::ContinuousAssign,
                            body,
                        );
                    }
                    PortDir::Inout | PortDir::Ref => {
                        return Err(SimError::UnsupportedConstruct(format!(
                            "{} port '{}.{}' is planned for v0.2.0",
                            dir.as_str(),
                            inst.path,
                            formal_sym.name
                        )));
                    }
                }
            }
        }

        // Pass 4: lower active module items (`assign`, `initial`, `always*`).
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
                    _ => {}
                }
            }
        }

        Ok(())
    }

    fn push_process(&mut self, scope: ScopeId, name: String, kind: ProcessKind, body: Stmt) {
        let mut reads = Vec::new();
        let mut writes = Vec::new();
        body.collect_io(&mut reads, &mut writes);
        reads.sort_unstable();
        reads.dedup();
        writes.sort_unstable();
        writes.dedup();

        let is_dataflow = matches!(
            kind,
            ProcessKind::ContinuousAssign | ProcessKind::AlwaysComb | ProcessKind::AlwaysLatch
        ) && !body.has_behavioral_effects();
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
        self.design.processes.push(ProcessDecl {
            id,
            name,
            scope,
            kind,
            domain,
            sensitivity,
            reads,
            writes,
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
        for child in tree.children(item.node) {
            if tree.kind(child) == SyntaxKind::BinaryExpr {
                if let Some((lhs_node, op, rhs_node)) = split_binary_expr(tree, child) {
                    if op == "=" {
                        let lhs = self.lower_lhs_node(
                            inst_id,
                            &item.scope_prefix,
                            &item.gen_consts,
                            &BTreeMap::new(),
                            item.tree,
                            lhs_node,
                        )?;
                        let lhs_ty = self.infer_lhs_type(&lhs);
                        let rhs = self.bind_and_lower_assigned_expr(
                            inst_id,
                            &item.scope_prefix,
                            &item.gen_consts,
                            &BTreeMap::new(),
                            item.tree,
                            rhs_node,
                            &lhs_ty,
                        )?;
                        let idx = self.design.processes.len();
                        let path = &self.elab.instances[inst_id.0 as usize].path;
                        self.push_process(
                            scope_id,
                            format!("{path}.assign#{idx}"),
                            ProcessKind::ContinuousAssign,
                            Stmt::Assign {
                                lhs,
                                rhs,
                                nonblocking: false,
                            },
                        );
                    }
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
                // `final` blocks are deferred to a future iteration.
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
        let body = self.lower_stmt(
            inst_id,
            &item.scope_prefix,
            &item.gen_consts,
            &mut locals,
            item.tree,
            body_node,
        )?;

        let idx = self.design.processes.len();
        let path = &self.elab.instances[inst_id.0 as usize].path;
        self.push_process(scope_id, format!("{path}.{kw}#{idx}"), kind, body);
        Ok(())
    }

    fn lower_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let tree = &self.trees[tree_idx];
        match tree.kind(node) {
            SyntaxKind::EmptyStmt => Ok(Stmt::Noop),
            SyntaxKind::SeqBlock | SyntaxKind::Body => {
                let mut saved = locals.clone();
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
                        &mut saved,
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
            SyntaxKind::DataDecl => {
                self.lower_local_decl(inst_id, scope_prefix, gen_consts, locals, tree_idx, node)
            }
            SyntaxKind::TimedStmt => {
                self.lower_timed_stmt(inst_id, scope_prefix, gen_consts, locals, tree_idx, node)
            }
            SyntaxKind::ExprStmt => {
                let inner = tree
                    .children(node)
                    .find(|&c| tree.kind(c) != SyntaxKind::Attribute);
                let Some(inner) = inner else {
                    return Ok(Stmt::Noop);
                };
                self.lower_expr_stmt(inst_id, scope_prefix, gen_consts, locals, tree_idx, inner)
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
                    tree_idx,
                    cond_node,
                )?;
                let then_branch = Box::new(self.lower_stmt(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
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
                            tree_idx,
                            n,
                        )?)),
                        None => None,
                    }
                } else {
                    None
                };
                Ok(Stmt::If {
                    cond,
                    then_branch,
                    else_branch,
                })
            }
            SyntaxKind::CaseStmt => {
                self.lower_case_stmt(inst_id, scope_prefix, gen_consts, locals, tree_idx, node)
            }
            SyntaxKind::LoopStmt => {
                self.lower_loop_stmt(inst_id, scope_prefix, gen_consts, locals, tree_idx, node)
            }
            other => Err(SimError::UnsupportedConstruct(format!(
                "statement kind {other:?} is not yet implemented in svrun 0.1.0"
            ))),
        }
    }

    fn lower_local_decl(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let tree = &self.trees[tree_idx];
        let dtype_text = tree
            .child(node, SyntaxKind::DataType)
            .map(|dt| bare_text(tree, dt))
            .unwrap_or_default();
        let (width, signed, four_state) = parse_simple_local_type(&dtype_text);
        let ty = RtlType::Integral {
            width,
            signed,
            four_state,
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
            let init_node = tree
                .children(decl)
                .find(|&c| !matches!(tree.kind(c), SyntaxKind::Name | SyntaxKind::Dim));
            let init = match init_node {
                Some(en) => Some(self.bind_and_lower_assigned_expr(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    tree_idx,
                    en,
                    &ty,
                )?),
                None => None,
            };
            let slot = LocalSlot(self.next_local_slot);
            self.next_local_slot += 1;
            locals.insert(
                name,
                LocalInfo {
                    slot,
                    ty: ty.clone(),
                },
            );
            stmts.push(Stmt::LocalDecl {
                slot,
                width,
                signed,
                four_state,
                init,
            });
        }

        Ok(if stmts.len() == 1 {
            stmts.into_iter().next().unwrap_or(Stmt::Noop)
        } else {
            Stmt::Block(stmts)
        })
    }

    fn lower_timed_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let tree = &self.trees[tree_idx];
        let mut children = tree
            .children(node)
            .filter(|&c| !matches!(tree.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel));
        let tc_node = children.next().ok_or_else(|| {
            SimError::UnsupportedConstruct("missing timing control in timed statement".to_string())
        })?;
        let body_node = children.next();

        let body = match body_node {
            Some(bn) => self.lower_stmt(inst_id, scope_prefix, gen_consts, locals, tree_idx, bn)?,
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
                    tree_idx,
                    dn,
                )?
            } else {
                // Bare literal token `#5` directly under TimingControl.
                let num_text = second_token_text(tree, tc_node).unwrap_or("0");
                let parsed = num_text.trim().parse::<u64>().unwrap_or(0);
                SimExpr::Const(Logic4::from_u64(64, false, parsed))
            };
            return Ok(Stmt::Delay {
                ticks,
                body: Box::new(body),
            });
        }

        if first_tok == "@" {
            let mut events = Vec::new();
            let tc_text = bare_text(tree, tc_node);
            if tc_text.contains('*') && tree.child(tc_node, SyntaxKind::EventExpr).is_none() {
                // `@*` / `@(*)` implicit combinational sensitivity: every signal read in `body`.
                let mut reads = Vec::new();
                let mut writes = Vec::new();
                body.collect_io(&mut reads, &mut writes);
                reads.sort_unstable();
                reads.dedup();
                for sig in reads {
                    events.push(SensitivityItem {
                        signal: sig,
                        edge: EdgeKind::Any,
                    });
                }
                return Ok(Stmt::EventWait {
                    events,
                    body: Box::new(body),
                });
            }

            let mut ev_nodes: Vec<NodeId> = tree
                .children(tc_node)
                .filter(|&c| tree.kind(c) == SyntaxKind::EventExpr)
                .collect();
            if ev_nodes.is_empty() {
                // Handle `@(clk)` where the event expression isn't wrapped in `EventExpr`.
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
            return Ok(Stmt::EventWait {
                events,
                body: Box::new(body),
            });
        }

        Err(SimError::UnsupportedConstruct(format!(
            "timing control '{first_tok}' is not yet supported in svrun 0.1.0"
        )))
    }

    fn lower_expr_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let tree = &self.trees[tree_idx];
        match tree.kind(node) {
            SyntaxKind::BinaryExpr => {
                if let Some((lhs_node, op, rhs_node)) = split_binary_expr(tree, node) {
                    let nonblocking = match op {
                        "<=" => true,
                        "=" => false,
                        "+=" | "-=" | "&=" | "|=" | "^=" => {
                            let lhs = self.lower_lhs_node(
                                inst_id,
                                scope_prefix,
                                gen_consts,
                                locals,
                                tree_idx,
                                lhs_node,
                            )?;
                            let lhs_ty = self.infer_lhs_type(&lhs);
                            let lhs_read = self.bind_and_lower_assigned_expr(
                                inst_id,
                                scope_prefix,
                                gen_consts,
                                locals,
                                tree_idx,
                                lhs_node,
                                &lhs_ty,
                            )?;
                            let rhs_val = self.bind_and_lower_assigned_expr(
                                inst_id,
                                scope_prefix,
                                gen_consts,
                                locals,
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
                            return Ok(Stmt::Assign {
                                lhs,
                                rhs: SimExpr::Binary {
                                    op: bin,
                                    lhs: Box::new(lhs_read),
                                    rhs: Box::new(rhs_val),
                                },
                                nonblocking: false,
                            });
                        }
                        other => {
                            return Err(SimError::UnsupportedConstruct(format!(
                                "assignment operator '{other}'"
                            )));
                        }
                    };
                    let lhs = self.lower_lhs_node(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        tree_idx,
                        lhs_node,
                    )?;
                    let lhs_ty = self.infer_lhs_type(&lhs);
                    let rhs = self.bind_and_lower_assigned_expr(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        tree_idx,
                        rhs_node,
                        &lhs_ty,
                    )?;
                    return Ok(Stmt::Assign {
                        lhs,
                        rhs,
                        nonblocking,
                    });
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
                    let lhs = self.lower_lhs_node(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
                        tree_idx,
                        target_node,
                    )?;
                    let lhs_ty = self.infer_lhs_type(&lhs);
                    let cur = self.bind_and_lower_assigned_expr(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        locals,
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
                    return Ok(Stmt::Assign {
                        lhs,
                        rhs: SimExpr::Binary {
                            op,
                            lhs: Box::new(cur),
                            rhs: Box::new(one),
                        },
                        nonblocking: false,
                    });
                }
                Ok(Stmt::Noop)
            }
            SyntaxKind::CallExpr | SyntaxKind::NameExpr => {
                self.lower_sys_call_stmt(inst_id, scope_prefix, gen_consts, locals, tree_idx, node)
            }
            other => Err(SimError::UnsupportedConstruct(format!(
                "expression statement {other:?}"
            ))),
        }
    }

    fn lower_sys_call_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let tree = &self.trees[tree_idx];
        let callee = if tree.kind(node) == SyntaxKind::CallExpr {
            tree.children(node)
                .next()
                .map(|c| bare_text(tree, c).trim().to_string())
                .unwrap_or_default()
        } else {
            bare_text(tree, node).trim().to_string()
        };

        let arg_nodes: Vec<NodeId> = tree
            .child(node, SyntaxKind::ArgList)
            .map(|al| {
                tree.children(al)
                    .filter(|&a| tree.kind(a) == SyntaxKind::Arg)
                    .filter_map(|a| tree.children(a).next())
                    .collect()
            })
            .unwrap_or_default();

        match callee.as_str() {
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
                            tree_idx,
                            an,
                        )?;
                        args.push(FormatArg::Expr(expr));
                    }
                }
                Ok(Stmt::Display { kind, args })
            }
            other => Err(SimError::UnsupportedConstruct(format!(
                "system task or call '{other}' is not yet supported in svrun 0.1.0"
            ))),
        }
    }

    fn lower_case_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let tree = &self.trees[tree_idx];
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

        // First non-attribute child is the discriminant expression; subsequent children alternate
        // case-item patterns and statements separated by `:`.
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
            tree_idx,
            disc_node,
        )?;

        let mut arms: Vec<(Vec<SimExpr>, Stmt)> = Vec::new();
        let mut default: Option<Box<Stmt>> = None;
        let mut pending_pats: Vec<NodeId> = Vec::new();
        let mut seen_default = false;
        let mut expect_body = false;

        for c in child_iter {
            match *c {
                Child::Token(ti) => {
                    let txt = &*tree.tokens[ti as usize].text;
                    if txt == "default" {
                        seen_default = true;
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
                            tree_idx,
                            n,
                        )?;
                        if seen_default {
                            default = Some(Box::new(body));
                            seen_default = false;
                        } else {
                            let mut pat_exprs = Vec::with_capacity(pending_pats.len());
                            for pn in pending_pats.drain(..) {
                                pat_exprs.push(self.bind_and_lower_self_expr(
                                    inst_id,
                                    scope_prefix,
                                    gen_consts,
                                    locals,
                                    tree_idx,
                                    pn,
                                )?);
                            }
                            arms.push((pat_exprs, body));
                        }
                        expect_body = false;
                    } else {
                        pending_pats.push(n);
                    }
                }
            }
        }

        Ok(Stmt::Case {
            kind,
            expr,
            arms,
            default,
        })
    }

    fn lower_loop_stmt(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &mut BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<Stmt> {
        let tree = &self.trees[tree_idx];
        let kw = first_keyword_text(tree, node).unwrap_or("");
        let nodes: Vec<NodeId> = tree
            .children(node)
            .filter(|&c| !matches!(tree.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel))
            .collect();

        match kw {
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
                    tree_idx,
                    nodes[0],
                )?;
                let body = self.lower_stmt(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    tree_idx,
                    nodes[1],
                )?;
                Ok(Stmt::Repeat {
                    count,
                    body: Box::new(body),
                })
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
                    tree_idx,
                    nodes[0],
                )?;
                let body = self.lower_stmt(
                    inst_id,
                    scope_prefix,
                    gen_consts,
                    locals,
                    tree_idx,
                    nodes[1],
                )?;
                Ok(Stmt::While {
                    cond,
                    body: Box::new(body),
                })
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
                    tree_idx,
                    body_node,
                )?;
                Ok(Stmt::While {
                    cond: SimExpr::Const(Logic4::from_bool(true)),
                    body: Box::new(body),
                })
            }
            "for" => {
                // Split tokens inside `for ( init ; cond ; step ) body`.
                let mut loop_locals = locals.clone();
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

                let init = match init_node {
                    Some(n) if tree.kind(n) == SyntaxKind::DataDecl => {
                        Some(Box::new(self.lower_local_decl(
                            inst_id,
                            scope_prefix,
                            gen_consts,
                            &mut loop_locals,
                            tree_idx,
                            n,
                        )?))
                    }
                    Some(n) => Some(Box::new(self.lower_expr_stmt(
                        inst_id,
                        scope_prefix,
                        gen_consts,
                        &loop_locals,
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
                        tree_idx,
                        n,
                    )?),
                    None => Box::new(Stmt::Noop),
                };
                Ok(Stmt::For {
                    init,
                    cond,
                    step,
                    body,
                })
            }
            other => Err(SimError::UnsupportedConstruct(format!(
                "loop kind '{other}' is not yet supported in svrun 0.1.0"
            ))),
        }
    }

    fn lower_lhs_node(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<LhsTarget> {
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(
            self.trees,
            self.elab,
            inst_id,
            scope_prefix,
            gen_consts,
            &mut arena,
        );
        for (name, info) in locals {
            binder.insert_local(
                name.clone(),
                LocalBinding {
                    id: LocalId(info.slot.0),
                    ty: info.ty.clone(),
                    packed_bounds: None,
                    cval: None,
                },
            );
        }
        let Some(eid) = binder.bind_self(tree_idx, node) else {
            let msg = binder
                .diags
                .into_iter()
                .map(|d| d.message)
                .collect::<Vec<_>>()
                .join("; ");
            return Err(SimError::UnsupportedConstruct(format!(
                "failed to bind assignment LHS: {msg}"
            )));
        };
        self.bound_expr_to_lhs(&arena, eid)
    }

    fn bound_expr_to_lhs(&self, arena: &ExprArena, id: ExprId) -> SimResult<LhsTarget> {
        match &arena.get(id).kind {
            ExprKind::Symbol(sym_id) => {
                let sig = self.sym_to_signal.get(sym_id).copied().ok_or_else(|| {
                    SimError::UnsupportedConstruct(format!(
                        "LHS symbol '{}' is not a packed integral signal",
                        self.elab.symbols[sym_id.0 as usize].full_path
                    ))
                })?;
                Ok(LhsTarget::Signal(sig))
            }
            ExprKind::Local(lid) => Ok(LhsTarget::Local(LocalSlot(lid.0))),
            ExprKind::Concat(parts) => {
                let mut out = Vec::with_capacity(parts.len());
                for &p in parts {
                    out.push(self.bound_expr_to_lhs(arena, p)?);
                }
                Ok(LhsTarget::Concat(out))
            }
            ExprKind::BitSelect {
                base,
                index,
                bounds,
                elem_width,
            } => {
                let LhsTarget::Signal(sig) = self.bound_expr_to_lhs(arena, *base)? else {
                    return Err(SimError::UnsupportedConstruct(
                        "nested bit-select LHS target".to_string(),
                    ));
                };
                let idx = arena
                    .get(*index)
                    .cval
                    .as_ref()
                    .and_then(cval_to_i128)
                    .ok_or_else(|| {
                        SimError::UnsupportedConstruct(
                            "dynamic bit-select LHS is planned for v0.2.0".to_string(),
                        )
                    })?;
                let (left, right) = *bounds;
                let lo = if left >= right {
                    (idx - right).max(0) as u32 * *elem_width
                } else {
                    (right - idx).max(0) as u32 * *elem_width
                };
                Ok(LhsTarget::SignalSlice {
                    sig,
                    lo,
                    width: *elem_width,
                })
            }
            ExprKind::PartSelect {
                base,
                msb,
                lsb,
                bounds,
                elem_width,
            } => {
                let LhsTarget::Signal(sig) = self.bound_expr_to_lhs(arena, *base)? else {
                    return Err(SimError::UnsupportedConstruct(
                        "nested part-select LHS target".to_string(),
                    ));
                };
                let (left, right) = *bounds;
                let count = (msb.abs_diff(*lsb) + 1) as u32;
                let lo = if left >= right {
                    (lsb.min(msb) - right).max(0) as u32 * *elem_width
                } else {
                    (right - msb.max(lsb)).max(0) as u32 * *elem_width
                };
                Ok(LhsTarget::SignalSlice {
                    sig,
                    lo,
                    width: count * *elem_width,
                })
            }
            other => Err(SimError::UnsupportedConstruct(format!(
                "assignment LHS kind {other:?} is not yet supported in svrun 0.1.0"
            ))),
        }
    }

    fn infer_lhs_type(&self, lhs: &LhsTarget) -> RtlType {
        match lhs {
            LhsTarget::Signal(sig) => {
                let d = &self.design.signals[sig.0 as usize];
                RtlType::Integral {
                    width: d.width,
                    signed: d.signed,
                    four_state: d.four_state,
                }
            }
            LhsTarget::SignalSlice { width, .. } => RtlType::Integral {
                width: *width,
                signed: false,
                four_state: true,
            },
            LhsTarget::Local(_) => RtlType::Integral {
                width: 32,
                signed: true,
                four_state: false,
            },
            LhsTarget::Concat(parts) => {
                let w: u32 = parts
                    .iter()
                    .map(|p| self.infer_lhs_type(p).bit_width().unwrap_or(1))
                    .sum();
                RtlType::Integral {
                    width: w.max(1),
                    signed: false,
                    four_state: true,
                }
            }
        }
    }

    fn bind_and_lower_self_expr(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<SimExpr> {
        let raw = bare_text(&self.trees[tree_idx], node);
        if raw.trim() == "$time" || raw.trim() == "$stime" {
            return Ok(SimExpr::SysTime);
        }
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(
            self.trees,
            self.elab,
            inst_id,
            scope_prefix,
            gen_consts,
            &mut arena,
        );
        for (name, info) in locals {
            binder.insert_local(
                name.clone(),
                LocalBinding {
                    id: LocalId(info.slot.0),
                    ty: info.ty.clone(),
                    packed_bounds: None,
                    cval: None,
                },
            );
        }
        let Some(eid) = binder.bind_self(tree_idx, node) else {
            let msg = binder
                .diags
                .into_iter()
                .map(|d| d.message)
                .collect::<Vec<_>>()
                .join("; ");
            return Err(SimError::UnsupportedConstruct(format!(
                "expression binding failed: {msg}"
            )));
        };
        self.lower_bound_expr(&arena, eid)
    }

    fn bind_and_lower_cond_expr(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
    ) -> SimResult<SimExpr> {
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(
            self.trees,
            self.elab,
            inst_id,
            scope_prefix,
            gen_consts,
            &mut arena,
        );
        for (name, info) in locals {
            binder.insert_local(
                name.clone(),
                LocalBinding {
                    id: LocalId(info.slot.0),
                    ty: info.ty.clone(),
                    packed_bounds: None,
                    cval: None,
                },
            );
        }
        let Some(eid) = binder.bind_condition(tree_idx, node) else {
            let msg = binder
                .diags
                .into_iter()
                .map(|d| d.message)
                .collect::<Vec<_>>()
                .join("; ");
            return Err(SimError::UnsupportedConstruct(format!(
                "condition binding failed: {msg}"
            )));
        };
        self.lower_bound_expr(&arena, eid)
    }

    #[allow(clippy::too_many_arguments)]
    fn bind_and_lower_assigned_expr(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        locals: &BTreeMap<String, LocalInfo>,
        tree_idx: usize,
        node: NodeId,
        lhs_ty: &RtlType,
    ) -> SimResult<SimExpr> {
        let raw = bare_text(&self.trees[tree_idx], node);
        if raw.trim() == "$time" || raw.trim() == "$stime" {
            return Ok(SimExpr::SysTime);
        }
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(
            self.trees,
            self.elab,
            inst_id,
            scope_prefix,
            gen_consts,
            &mut arena,
        );
        for (name, info) in locals {
            binder.insert_local(
                name.clone(),
                LocalBinding {
                    id: LocalId(info.slot.0),
                    ty: info.ty.clone(),
                    packed_bounds: None,
                    cval: None,
                },
            );
        }
        let Some(eid) = binder.bind_assigned(tree_idx, node, lhs_ty) else {
            let msg = binder
                .diags
                .into_iter()
                .map(|d| d.message)
                .collect::<Vec<_>>()
                .join("; ");
            return Err(SimError::UnsupportedConstruct(format!(
                "assigned expression binding failed: {msg}"
            )));
        };
        self.lower_bound_expr(&arena, eid)
    }

    fn lower_bound_expr(&self, arena: &ExprArena, id: ExprId) -> SimResult<SimExpr> {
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
                let sig = self.sym_to_signal.get(sym_id).copied().ok_or_else(|| {
                    SimError::UnsupportedConstruct(format!(
                        "symbol '{}' cannot be lowered to a scalar/packed signal",
                        sym.full_path
                    ))
                })?;
                Ok(SimExpr::Signal(sig))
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
            } => Ok(SimExpr::Cond {
                cond: Box::new(self.lower_bound_expr(arena, *cond)?),
                then_val: Box::new(self.lower_bound_expr(arena, *then_val)?),
                else_val: Box::new(self.lower_bound_expr(arena, *else_val)?),
            }),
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
                    "expression kind {other:?} is not yet supported in svrun 0.1.0"
                )))
            }
        }
    }
}

#[derive(Clone, Debug)]
struct LocalInfo {
    slot: LocalSlot,
    ty: RtlType,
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
                "binary operator {other:?} is not yet supported in svrun 0.1.0"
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

fn parse_simple_local_type(text: &str) -> (u32, bool, bool) {
    let t = text.trim();
    if t.contains("integer") {
        (32, true, true)
    } else if t.contains("int") {
        (32, true, false)
    } else if t.contains("shortint") {
        (16, true, false)
    } else if t.contains("longint") {
        (64, true, false)
    } else if t.contains("byte") {
        (8, true, false)
    } else if t.contains("bit") {
        (1, t.contains("signed") && !t.contains("unsigned"), false)
    } else {
        (32, t.contains("signed"), true)
    }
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
    )
}
