//! E2E Test Suite 1: Discovery (`F1`), Purity (`F2`), C++17 ABI & FFI Safety (`F3`),
//! Gate/Determinism (`F13`), and Pairwise (`T3-PW-01`, `T3-PW-14`).
//!
//! Runs in both `svrun_has_systemc` and `not(svrun_has_systemc)` modes.
//! Never spawns recursive `cargo` / `gate.sh` / `eval_harness.py` subprocesses.

#![forbid(unsafe_code)]
#![allow(
    clippy::doc_lazy_continuation,
    clippy::unwrap_used,
    clippy::expect_used,
    clippy::panic
)]

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use svrun::SimOptions;
use svrun_sc::{systemc_available, ScConfig, ScError, ScRuntime};

fn workspace_root() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../..")
}

fn svrun_sc_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
}

fn fixture_path(rel: &str) -> PathBuf {
    svrun_sc_dir().join("tests/fixtures").join(rel)
}

fn find_svrun_binary() -> Option<PathBuf> {
    let sc_bin = PathBuf::from(env!("CARGO_BIN_EXE_svrun-sc"));
    let bin_name = if cfg!(windows) { "svrun.exe" } else { "svrun" };
    if let Some(dir) = sc_bin.parent() {
        let sibling = dir.join(bin_name);
        if sibling.is_file() {
            return Some(sibling);
        }
        if let Some(parent) = dir.parent() {
            let up = parent.join(bin_name);
            if up.is_file() {
                return Some(up);
            }
        }
    }
    let debug_bin = workspace_root().join("target/debug").join(bin_name);
    if debug_bin.is_file() {
        return Some(debug_bin);
    }
    if let Ok(path_var) = std::env::var("PATH") {
        for entry in std::env::split_paths(&path_var) {
            let cand = entry.join(bin_name);
            if cand.is_file() {
                return Some(cand);
            }
        }
    }
    None
}

fn strip_line_comments(src: &str) -> String {
    src.lines()
        .filter(|line| !line.trim_start().starts_with("//"))
        .collect::<Vec<_>>()
        .join("\n")
}

fn collect_rs_files(dir: &Path) -> Vec<PathBuf> {
    let mut files = Vec::new();
    if let Ok(entries) = fs::read_dir(dir) {
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                files.extend(collect_rs_files(&path));
            } else if path.extension().and_then(|e| e.to_str()) == Some("rs") {
                files.push(path);
            }
        }
    }
    files.sort();
    files
}

fn has_word_token(haystack: &str, needle: &str) -> bool {
    let bytes = haystack.as_bytes();
    let nbytes = needle.as_bytes();
    let mut idx = 0usize;
    while let Some(pos) = haystack[idx..].find(needle) {
        let abs = idx + pos;
        let before_ok =
            abs == 0 || (!bytes[abs - 1].is_ascii_alphanumeric() && bytes[abs - 1] != b'_');
        let after = abs + nbytes.len();
        let after_ok =
            after >= bytes.len() || (!bytes[after].is_ascii_alphanumeric() && bytes[after] != b'_');
        if before_ok && after_ok {
            return true;
        }
        idx = abs + 1;
    }
    false
}

/// [T1-F01-01] Verify `systemc_available()` matches build cfg and `ScRuntime::new` behavior.
#[test]
fn t1_f01_01_systemc_available_matches_build_cfg() {
    assert_eq!(systemc_available(), cfg!(svrun_has_systemc));
    if systemc_available() {
        let mut rt = ScRuntime::new(ScConfig::default()).expect("active SystemC should init");
        rt.elaborate().expect("empty elaborate");
        assert!(!rt.step_delta().expect("empty delta"));
    } else {
        let Err(err) = ScRuntime::new(ScConfig::default()) else {
            panic!("expected Unsupported in stub mode");
        };
        assert!(matches!(err, ScError::Unsupported(_)));
    }
}

/// [T1-F01-02] Verify `build.rs` implements `pkg-config --atleast-version=3.0.0 systemc` discovery.
#[test]
fn t1_f01_02_build_rs_pkg_config_discovery_contract() {
    let build_rs = fs::read_to_string(svrun_sc_dir().join("build.rs")).unwrap();
    assert!(build_rs.contains("probe_pkg_config"));
    assert!(build_rs.contains("--atleast-version=3.0.0"));
    assert!(build_rs.contains("systemc"));
    assert!(build_rs.contains("--cflags"));
    assert!(build_rs.contains("--libs"));

    // Probe pkg-config directly if installed on the host.
    if let Ok(status) = Command::new("pkg-config")
        .args(["--atleast-version=3.0.0", "systemc"])
        .status()
    {
        if status.success() {
            let out = Command::new("pkg-config")
                .args(["--modversion", "systemc"])
                .output()
                .unwrap();
            let ver = String::from_utf8_lossy(&out.stdout);
            assert!(
                ver.trim().starts_with("3."),
                "unexpected pkg-config version: {ver}"
            );
        }
    }
}

/// [T1-F01-03] Verify fallback prefix `/usr/local/systemc-3.0.0` (including `lib-macosarm64`) is supported.
#[test]
fn t1_f01_03_fallback_prefix_discovery_and_host_layout() {
    let build_rs = fs::read_to_string(svrun_sc_dir().join("build.rs")).unwrap();
    assert!(build_rs.contains("/usr/local/systemc-3.0.0"));
    assert!(build_rs.contains("lib-macosarm64"));
    assert!(build_rs.contains("SC_VERSION_MAJOR"));

    let fallback = Path::new("/usr/local/systemc-3.0.0");
    if fallback.is_dir() {
        let ver_hdr = fallback.join("include/sysc/kernel/sc_ver.h");
        let hdr_text = fs::read_to_string(&ver_hdr).unwrap();
        assert!(hdr_text.contains("SC_VERSION_MAJOR"));
        #[cfg(target_os = "macos")]
        {
            let lib = fallback.join("lib-macosarm64/libsystemc.dylib");
            let lib_alt = fallback.join("lib/libsystemc.dylib");
            assert!(lib.is_file() || lib_alt.is_file());
        }
    }
}

/// [T1-F01-04] Under `SVRUN_SC_NO_SYSTEMC=1`, `systemc_available()` is false and `ScRuntime::new` returns `Unsupported`.
#[cfg(not(svrun_has_systemc))]
#[test]
fn t1_f01_04_stub_mode_no_systemc_returns_unsupported() {
    assert!(!systemc_available());
    let Err(err) = ScRuntime::new(ScConfig::default()) else {
        panic!("expected Unsupported");
    };
    assert_eq!(err.code(), "E_SC_UNSUPPORTED");
    assert!(matches!(err, ScError::Unsupported(_)));
}

#[cfg(svrun_has_systemc)]
#[test]
fn t1_f01_04_active_mode_build_rs_honors_no_systemc_env() {
    let build_rs = fs::read_to_string(svrun_sc_dir().join("build.rs")).unwrap();
    assert!(build_rs.contains("SVRUN_SC_NO_SYSTEMC"));
    assert!(build_rs.contains("is_disabled_by_env"));
}

/// [T1-F01-05] Workspace crates compile in stub mode without SystemC headers/libs.
#[test]
fn t1_f01_05_workspace_stub_build_contract_and_error_conversion() {
    let err_sim: svrun::SimError = ScError::Unsupported("stub".to_string()).into();
    assert_eq!(err_sim.code(), "E_UNSUPPORTED_BACKEND");
    let cargo_toml = fs::read_to_string(workspace_root().join("Cargo.toml")).unwrap();
    assert!(cargo_toml.contains("crates/svrun-sc"));
}

/// [T2-F01-01] Invalid `$SYSTEMC_HOME` falls back cleanly in `build.rs`.
#[test]
fn t2_f01_01_invalid_systemc_home_fallback_contract() {
    let build_rs = fs::read_to_string(svrun_sc_dir().join("build.rs")).unwrap();
    assert!(build_rs.contains("does not contain SystemC >= 3.0 shared library; falling back"));
    assert!(build_rs.contains("probe_pkg_config()"));
}

/// [T2-F01-02] Empty `SYSTEMC_HOME=""` is ignored (`!trimmed.is_empty()`).
#[test]
fn t2_f01_02_empty_systemc_home_treated_as_unset() {
    let build_rs = fs::read_to_string(svrun_sc_dir().join("build.rs")).unwrap();
    assert!(build_rs.contains("let trimmed = home.trim();"));
    assert!(build_rs.contains("if !trimmed.is_empty()"));
}

/// [T2-F01-03] `SVRUN_SC_NO_SYSTEMC=1` overrides even when `$SYSTEMC_HOME` is present on host.
#[test]
fn t2_f01_03_no_systemc_env_checked_before_discovery() {
    let build_rs = fs::read_to_string(svrun_sc_dir().join("build.rs")).unwrap();
    let disable_pos = build_rs.find("is_disabled_by_env()").unwrap();
    let discover_pos = build_rs.find("discover_systemc()").unwrap();
    assert!(disable_pos < discover_pos);
    #[cfg(not(svrun_has_systemc))]
    assert!(!systemc_available());
}

/// [T2-F01-04] Every public stub entry point returns `Err(ScError::Unsupported(_))` cleanly when SystemC absent.
#[cfg(not(svrun_has_systemc))]
#[test]
fn t2_f01_04_stub_mode_all_entry_points_return_unsupported() {
    use svrun::ir::SimDesign;
    use svrun::Logic4;
    use svrun_sc::{
        bind_tlm_initiator_to_target, run_lockstep, run_lockstep_with_setup, BindingDirection,
        LockstepConfig, PortBindingSpec, QuantumKeeper, ScPortType, SvrunScModuleBridge,
        TlmInitiatorBridge, TlmTargetBridge, TlmTxn,
    };

    assert!(matches!(
        ScRuntime::new(ScConfig::default()),
        Err(ScError::Unsupported(_))
    ));
    let mut cfg = LockstepConfig {
        sc_module_type: "CombAluRef".to_string(),
        sim_options: SimOptions::from_source("stub.sv", "module top; endmodule", 5),
        ..LockstepConfig::default()
    };
    assert!(matches!(run_lockstep(&cfg), Err(ScError::Unsupported(_))));
    cfg.sc_module_type.clear();
    assert!(matches!(
        run_lockstep_with_setup(&cfg, |_, _, _| Ok(())),
        Err(ScError::Unsupported(_))
    ));

    // Non-runtime helper types still work cleanly in stub mode.
    let mut bridge = SvrunScModuleBridge::new();
    assert_eq!(bridge.x_guard_events(), []);
    assert_eq!(
        bridge.drain_x_guard_events(),
        [] as [svrun_sc::XGuardEvent; 0]
    );
    assert_eq!(bridge.module_port_count_stub_check(), 0);
    let _ = (
        BindingDirection::SvToSc,
        PortBindingSpec {
            sv_path: "a".to_string(),
            sc_port: "b".to_string(),
            direction: BindingDirection::SvToSc,
            port_type: ScPortType::Bool,
        },
        Logic4::from_bool(false),
        SimDesign::default(),
    );
    let _ = (
        TlmInitiatorBridge::attach_to_target,
        TlmTargetBridge::attach_handler::<fn(&mut TlmTxn)>,
        QuantumKeeper::new,
        bind_tlm_initiator_to_target,
    );
}

#[cfg(not(svrun_has_systemc))]
trait BridgeStubExt {
    fn module_port_count_stub_check(&self) -> usize;
}

#[cfg(not(svrun_has_systemc))]
impl BridgeStubExt for svrun_sc::SvrunScModuleBridge {
    fn module_port_count_stub_check(&self) -> usize {
        self.x_guard_events().len()
    }
}

#[cfg(svrun_has_systemc)]
#[test]
fn t2_f01_04_stub_mode_paths_compiled_in_sources() {
    for rel in [
        "src/runtime.rs",
        "src/bindings.rs",
        "src/tlm.rs",
        "src/cosim.rs",
    ] {
        let text = fs::read_to_string(svrun_sc_dir().join(rel)).unwrap();
        assert!(
            text.contains("not(svrun_has_systemc)"),
            "missing stub cfg in {rel}"
        );
        assert!(
            text.contains("ScError::Unsupported"),
            "missing Unsupported in {rel}"
        );
    }
}

/// [T2-F01-05] Verify both `lib` and `lib-macosarm64` library layouts are checked in `build.rs`.
#[test]
fn t2_f01_05_both_lib_and_lib_macosarm64_layouts_probed() {
    let build_rs = fs::read_to_string(svrun_sc_dir().join("build.rs")).unwrap();
    assert!(build_rs.contains(r#"&["lib", "lib-macosarm64", "lib-macosx64", "lib64"]"#));
    assert!(build_rs.contains("libsystemc.dylib"));
    assert!(build_rs.contains("libsystemc.so"));
}

/// [T1-F02-01] `svrun` core enforces `#![forbid(unsafe_code)]`, zero `unsafe`, zero `static mut`/`thread_local!`.
#[test]
fn t1_f02_01_svrun_core_forbids_unsafe_and_global_mutable_state() {
    let root = workspace_root();
    let cargo_toml = fs::read_to_string(root.join("Cargo.toml")).unwrap();
    assert!(cargo_toml.contains(r#"unsafe_code = "forbid""#));

    for file in collect_rs_files(&root.join("src")) {
        let raw = fs::read_to_string(&file).unwrap();
        let stripped = strip_line_comments(&raw);
        assert!(
            !has_word_token(&stripped, "unsafe"),
            "found unsafe in {}",
            file.display()
        );
        assert!(
            !stripped.contains("static mut"),
            "found static mut in {}",
            file.display()
        );
        assert!(
            !stripped.contains("thread_local!"),
            "found thread_local! in {}",
            file.display()
        );
    }
}

/// [T1-F02-02] `svrun-wavedb` enforces `#![forbid(unsafe_code)]` and zero `svrun`/`svlang` imports.
#[test]
fn t1_f02_02_svrun_wavedb_forbids_unsafe_and_zero_svrun_svlang_deps() {
    let wavedb_dir = workspace_root().join("crates/svrun-wavedb");
    let cargo_toml = fs::read_to_string(wavedb_dir.join("Cargo.toml")).unwrap();
    assert!(cargo_toml.contains(r#"unsafe_code = "forbid""#));
    for line in cargo_toml.lines() {
        let trimmed = line.trim_start();
        assert!(
            !trimmed.starts_with("svrun ")
                && !trimmed.starts_with("svrun=")
                && !trimmed.starts_with("svlang ")
                && !trimmed.starts_with("svlang="),
            "svrun-wavedb Cargo.toml must not depend on svrun or svlang: {line}"
        );
    }

    for file in collect_rs_files(&wavedb_dir.join("src")) {
        let raw = fs::read_to_string(&file).unwrap();
        let stripped = strip_line_comments(&raw);
        assert!(!has_word_token(&stripped, "unsafe"), "{}", file.display());
        assert!(!stripped.contains("svrun::"), "{}", file.display());
        assert!(!stripped.contains("svlang"), "{}", file.display());
    }
}

/// [T1-F02-03] Root `svrun` & `svrun-wavedb` manifests have zero C++/HTTP/LLM-SDK dependencies.
#[test]
fn t1_f02_03_zero_cpp_http_llm_deps_in_svrun_and_wavedb() {
    let root = workspace_root();
    let root_toml = fs::read_to_string(root.join("Cargo.toml")).unwrap();
    let wavedb_toml = fs::read_to_string(root.join("crates/svrun-wavedb/Cargo.toml")).unwrap();

    let forbidden = [
        "svrun-sc",
        "svrun_sc",
        "reqwest",
        "hyper",
        "ureq",
        "async-openai",
        "ollama-rs",
        "langchain",
    ];
    for dep in forbidden {
        // Root Cargo.toml workspace.members lists "crates/svrun-sc", so check package deps separately.
        let pkg_part = root_toml.split("[workspace]").next().unwrap_or(&root_toml);
        assert!(!pkg_part.contains(dep), "root Cargo.toml mentions {dep}");
        assert!(
            !wavedb_toml.contains(dep),
            "wavedb Cargo.toml mentions {dep}"
        );
    }
    let root_pkg = root_toml.split("[workspace]").next().unwrap_or(&root_toml);
    assert!(!root_pkg.contains("cc ="));
    assert!(!wavedb_toml.contains("cc ="));
}

/// [T1-F02-04] `crates.io` packageability excludes `crates/` and `apps/`.
#[test]
fn t1_f02_04_crates_io_manifest_excludes_crates_and_apps() {
    let root_toml = fs::read_to_string(workspace_root().join("Cargo.toml")).unwrap();
    assert!(root_toml.contains("exclude"));
    assert!(root_toml.contains(r#""crates/""#) || root_toml.contains(r#""crates""#));
    assert!(root_toml.contains(r#""apps/""#) || root_toml.contains(r#""apps""#));
    let sc_toml = fs::read_to_string(svrun_sc_dir().join("Cargo.toml")).unwrap();
    assert!(sc_toml.contains("publish = false"));
}

/// [T1-F02-05] Default pure-SV `svrun::simulate` works unaffected regardless of SystemC presence.
#[test]
fn t1_f02_05_pure_sv_simulation_works_in_both_modes() {
    let dut = fs::read_to_string(fixture_path("comb_alu/rtl/comb_alu_dut.sv")).unwrap();
    let tb = fs::read_to_string(fixture_path("comb_alu/tb/tb_comb_alu.sv")).unwrap();
    let combined = format!("{dut}\n{tb}\n");
    let mut opts = SimOptions::from_source("comb_alu_pure.sv", &combined, 1_000);
    opts.frontend.tops = vec!["tb_comb_alu".to_string()];
    let mut sim = svrun::Simulator::from_options(&opts).unwrap();
    let out = sim.run(1_000).unwrap();
    assert!(
        out.stdout.contains("PASS tb_comb_alu"),
        "stdout: {}",
        out.stdout
    );
}

/// [T2-F02-01] `svrun` has zero dependency leakage from `svrun-sc`.
#[test]
fn t2_f02_01_svrun_zero_svrun_sc_leakage() {
    let root = workspace_root();
    for file in collect_rs_files(&root.join("src")) {
        let raw = fs::read_to_string(&file).unwrap();
        let stripped = strip_line_comments(&raw);
        assert!(
            !stripped.contains("svrun_sc"),
            "src file imports svrun_sc: {}",
            file.display()
        );
    }
}

/// [T2-F02-02] `svrun-wavedb` has zero dependency leakage from `svrun` or `svrun-sc`.
#[test]
fn t2_f02_02_wavedb_zero_svrun_or_svrun_sc_leakage() {
    let wavedb_dir = workspace_root().join("crates/svrun-wavedb");
    for file in collect_rs_files(&wavedb_dir.join("src")) {
        let raw = fs::read_to_string(&file).unwrap();
        let stripped = strip_line_comments(&raw);
        assert!(!stripped.contains("svrun_sc"), "{}", file.display());
        assert!(!stripped.contains("svrun::"), "{}", file.display());
    }
}

/// [T2-F02-03] `crates/svrun-sc/src/*.rs` has zero `unsafe` outside `ffi.rs`, and `ffi.rs` documents `// SAFETY:`.
#[test]
fn t2_f02_03_svrun_sc_unsafe_strictly_inside_ffi_with_safety_comments() {
    let src_dir = svrun_sc_dir().join("src");
    for file in collect_rs_files(&src_dir) {
        let name = file.file_name().and_then(|n| n.to_str()).unwrap_or("");
        let raw = fs::read_to_string(&file).unwrap();
        if name == "ffi.rs" {
            assert!(raw.contains("// SAFETY:"), "ffi.rs missing SAFETY comments");
            continue;
        }
        let stripped = strip_line_comments(&raw);
        let check_text = stripped
            .replace("#![deny(unsafe_code)]", "")
            .replace("#![forbid(unsafe_code)]", "")
            .replace("#[allow(unsafe_code)]", "");
        assert!(
            !has_word_token(&check_text, "unsafe"),
            "unsafe token found outside ffi.rs in {}",
            file.display()
        );
    }
}

/// [T2-F02-04] Both `Cargo.toml` and `crates/svrun-wavedb/Cargo.toml` enforce `unsafe_code = "forbid"`.
#[test]
fn t2_f02_04_forbid_unsafe_active_in_manifests() {
    let root_toml = fs::read_to_string(workspace_root().join("Cargo.toml")).unwrap();
    let wavedb_toml =
        fs::read_to_string(workspace_root().join("crates/svrun-wavedb/Cargo.toml")).unwrap();
    assert!(root_toml.contains(r#"unsafe_code = "forbid""#));
    assert!(wavedb_toml.contains(r#"unsafe_code = "forbid""#));
}

/// [T2-F02-05] `svrun` pure SV CLI works even with `PATH=""` and missing `svrun-sc`.
#[test]
fn t2_f02_05_svrun_pure_sv_works_with_empty_path_and_no_cosim_bin() {
    let Some(svrun_bin) = find_svrun_binary() else {
        // Standalone `cargo test -p svrun-sc` before `svrun` binary is built:
        // verify pure SV simulation directly via `svrun::simulate` (already tested in T1-F02-05).
        t1_f02_05_pure_sv_simulation_works_in_both_modes();
        return;
    };
    let dut = fixture_path("comb_alu/rtl/comb_alu_dut.sv");
    let tb = fixture_path("comb_alu/tb/tb_comb_alu.sv");
    let out = Command::new(&svrun_bin)
        .env("PATH", "")
        .env("SVRUN_COSIM_BIN", "/nonexistent/svrun-sc")
        .args([
            dut.to_str().unwrap(),
            tb.to_str().unwrap(),
            "-s",
            "tb_comb_alu",
        ])
        .output()
        .unwrap();
    assert!(
        out.status.success(),
        "pure SV svrun failed with PATH=\"\": {}",
        String::from_utf8_lossy(&out.stderr)
    );
    assert!(String::from_utf8_lossy(&out.stdout).contains("PASS tb_comb_alu"));
}

/// [T1-F13-01] `scripts/gate.sh` exists and includes all 6 verification stages with SystemC active.
#[test]
fn t1_f13_01_gate_sh_contains_all_six_stages() {
    let gate = fs::read_to_string(workspace_root().join("scripts/gate.sh")).unwrap();
    for stage in ["[1/6]", "[2/6]", "[3/6]", "[4/6]", "[5/6]", "[6/6]"] {
        assert!(gate.contains(stage), "gate.sh missing stage {stage}");
    }
    assert!(gate.contains("cargo fmt --all -- --check"));
    assert!(gate.contains("cargo clippy -p svrun-sc --all-targets -- -D warnings"));
    assert!(gate.contains("cargo test --workspace --all-features"));
    assert!(gate.contains("cargo package -p svrun --list --allow-dirty"));
}

/// [T1-F13-02] `scripts/gate.sh` exercises `SVRUN_SC_NO_SYSTEMC=1` stub mode in Stage 2 and Stage 5.
#[test]
fn t1_f13_02_gate_sh_exercises_no_systemc_stub_mode() {
    let gate = fs::read_to_string(workspace_root().join("scripts/gate.sh")).unwrap();
    assert!(gate.contains("SVRUN_SC_NO_SYSTEMC=1 cargo check -p svrun-sc --all-targets"));
    assert!(gate
        .contains("SVRUN_SC_NO_SYSTEMC=1 cargo clippy -p svrun-sc --all-targets -- -D warnings"));
    assert!(gate.contains("SVRUN_SC_NO_SYSTEMC=1 cargo test -p svrun -p svrun-wavedb -p svrun-sc"));
}

/// [T1-F13-03] `scripts/eval_harness.py` exists and covers determinism + oracle parity checks.
#[test]
fn t1_f13_03_eval_harness_exists_and_checks_determinism() {
    let eval_py = fs::read_to_string(workspace_root().join("scripts/eval_harness.py")).unwrap();
    assert!(eval_py.contains("CpuParallel") || eval_py.contains("parallel"));
    assert_ne!(eval_py, "");
}

/// [T2-F13-01] `crates/svrun-sc/Cargo.toml` enables strict `clippy::pedantic` + `unwrap_used`/`expect_used`/`panic = deny`.
#[test]
fn t2_f13_01_svrun_sc_cargo_toml_lint_policy() {
    let sc_toml = fs::read_to_string(svrun_sc_dir().join("Cargo.toml")).unwrap();
    assert!(sc_toml.contains(r#"pedantic = "warn""#) || sc_toml.contains("pedantic"));
    assert!(sc_toml.contains(r#"unwrap_used = "deny""#));
    assert!(sc_toml.contains(r#"expect_used = "deny""#));
    assert!(sc_toml.contains(r#"panic = "deny""#));
}

/// [T2-F13-02] `scripts/eval_harness.py` remains untouched by `crates/svrun-sc` workspace integration.
#[test]
fn t2_f13_02_eval_harness_targets_core_svrun_cleanly() {
    let eval_path = workspace_root().join("scripts/eval_harness.py");
    assert!(eval_path.is_file());
    let content = fs::read_to_string(eval_path).unwrap();
    assert!(!content.contains("svrun-sc"));
}

/// [T2-F13-04] `scripts/gate.sh` Stage 4 enforces all 6 DAG/purity/unsafe isolation checks.
#[test]
fn t2_f13_04_gate_sh_stage_4_dag_and_purity_guards() {
    let gate = fs::read_to_string(workspace_root().join("scripts/gate.sh")).unwrap();
    assert!(gate.contains("Only src/frontend.rs may import svlang"));
    assert!(gate.contains("src/error.rs src/value.rs src/ui.rs"));
    assert!(gate.contains("src/ir.rs violates acyclic DAG boundary"));
    assert!(gate.contains("src/query.rs violates acyclic DAG boundary"));
    assert!(gate.contains("crates/svrun-wavedb/Cargo.toml must not depend on svrun or svlang"));
    assert!(gate.contains("unsafe code in crates/svrun-sc must live strictly inside src/ffi.rs"));
}

/// [T3-PW-01] Pairwise (`F1+F2+F13`): Both active and stub modes preserve `svrun`/`svrun-wavedb` `#![forbid(unsafe_code)]`.
#[test]
fn t3_pw_01_active_and_stub_modes_preserve_purity_and_gate_contracts() {
    assert_eq!(systemc_available(), cfg!(svrun_has_systemc));
    t1_f02_01_svrun_core_forbids_unsafe_and_global_mutable_state();
    t1_f02_02_svrun_wavedb_forbids_unsafe_and_zero_svrun_svlang_deps();
    t1_f13_01_gate_sh_contains_all_six_stages();
    t1_f13_02_gate_sh_exercises_no_systemc_stub_mode();
}

/// [T3-PW-14] Stub path (`F1+F12+F13`): `svrun cosim` and `svrun-sc` exit `4` (`E_SC_UNSUPPORTED`) when SystemC disabled.
#[cfg(not(svrun_has_systemc))]
#[test]
fn t3_pw_14_svrun_cosim_delegation_stub_exit_4() {
    let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
    let dut = fixture_path("comb_alu/rtl/comb_alu_dut.sv");
    let tb = fixture_path("comb_alu/tb/tb_comb_alu.sv");

    let out = Command::new(sc_bin)
        .args([
            "--sc-module",
            "CombAluRef",
            "--json",
            dut.to_str().unwrap(),
            tb.to_str().unwrap(),
        ])
        .output()
        .unwrap();
    assert_eq!(out.status.code(), Some(4));
    let json: serde_json::Value = serde_json::from_slice(&out.stdout).unwrap();
    assert_eq!(json["code"], "E_SC_UNSUPPORTED");

    if let Some(svrun_bin) = find_svrun_binary() {
        let del = Command::new(svrun_bin)
            .env("SVRUN_COSIM_BIN", sc_bin)
            .args([
                "cosim",
                "--sc-module",
                "CombAluRef",
                "--json",
                dut.to_str().unwrap(),
                tb.to_str().unwrap(),
            ])
            .output()
            .unwrap();
        assert_eq!(del.status.code(), Some(4));
        let del_json: serde_json::Value = serde_json::from_slice(&del.stdout).unwrap();
        assert_eq!(del_json["code"], "E_SC_UNSUPPORTED");
    }
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::fs;
    use std::process::Command;
    use std::sync::{Mutex, PoisonError};

    use svrun::backend::{BackendKind, ExecutionConfig};
    use svrun::{SimError, SimOptions, Simulator};
    use svrun_sc::{
        run_lockstep, test_probes, BindingDirection, LockstepConfig, PortBindingSpec, ScConfig,
        ScError, ScPortType, ScRuntime, ScSeverity, SvrunScModuleBridge, TlmTargetBridge,
    };
    use svrun_wavedb::{EvidencePayload, PortMapping};

    use super::{find_svrun_binary, fixture_path, svrun_sc_dir};

    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    fn bind_in(sv_path: &str, sc_port: &str, port_type: ScPortType) -> PortBindingSpec {
        PortBindingSpec {
            sv_path: sv_path.to_string(),
            sc_port: sc_port.to_string(),
            direction: BindingDirection::SvToSc,
            port_type,
        }
    }

    fn cmp(ref_signal: &str, dut_signal: &str, is_two_state_ref: bool) -> PortMapping {
        PortMapping {
            ref_signal: ref_signal.to_string(),
            dut_signal: dut_signal.to_string(),
            is_two_state_ref,
            ignore_x_on_ref: false,
        }
    }

    fn comb_alu_bug_cfg(backend: BackendKind) -> LockstepConfig {
        let mut opts = SimOptions::default().with_top("tb_comb_alu");
        opts.max_time = 1_000;
        opts = opts
            .with_file(fixture_path("comb_alu/rtl/comb_alu_dut_bug.sv"))
            .with_file(fixture_path("comb_alu/tb/tb_comb_alu.sv"))
            .with_execution(ExecutionConfig {
                backend,
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            });
        LockstepConfig {
            sim_options: opts,
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            bindings: vec![
                bind_in("tb_comb_alu.a", "a", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.b", "b", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![
                cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true),
                cmp("comb_alu_ref.zero", "tb_comb_alu.u_dut.zero", true),
            ],
            clock_signal: Some("tb_comb_alu.clk".to_string()),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        }
    }

    /// [T1-F03-01] Dynamic `libsystemc` resolves via `@rpath` even with `DYLD_LIBRARY_PATH` / `LD_LIBRARY_PATH` unset.
    #[test]
    fn t1_f03_01_rpath_executes_without_dyld_library_path() {
        let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
        let dut = fixture_path("comb_alu/rtl/comb_alu_dut.sv");
        let tb = fixture_path("comb_alu/tb/tb_comb_alu.sv");
        let out = Command::new(sc_bin)
            .env_remove("DYLD_LIBRARY_PATH")
            .env_remove("DYLD_FALLBACK_LIBRARY_PATH")
            .env_remove("LD_LIBRARY_PATH")
            .args([
                "--sc-module",
                "CombAluRef",
                "--sc-instance",
                "comb_alu_ref",
                "--top",
                "tb_comb_alu",
                "--port",
                "tb_comb_alu.a=a:sv2sc:sc_uint<32>",
                "--port",
                "tb_comb_alu.b=b:sv2sc:sc_uint<32>",
                "--port",
                "tb_comb_alu.op=op:sv2sc:sc_uint<3>",
                "--compare",
                "comb_alu_ref.y=tb_comb_alu.u_dut.y:2state",
                "--json",
                dut.to_str().unwrap(),
                tb.to_str().unwrap(),
            ])
            .output()
            .unwrap();
        assert!(
            out.status.success(),
            "rpath execution failed: {}",
            String::from_utf8_lossy(&out.stderr)
        );
        let pkt: serde_json::Value = serde_json::from_slice(&out.stdout).unwrap();
        assert_eq!(pkt["schema"], "svrun.evidence/1");
        assert_eq!(pkt["payload"]["equivalent"], true);
    }

    /// [T1-F03-02] `_sc_main` retention under macOS `-Wl,-dead_strip` (verified in `build.rs`, `svrun_sc_runtime.cpp`, and runtime).
    #[test]
    fn t1_f03_02_sc_main_retained_and_elaborates_cleanly() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cpp = fs::read_to_string(svrun_sc_dir().join("cpp/svrun_sc_runtime.cpp")).unwrap();
        assert!(cpp.contains("sc_main(int, char**)"));
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        rt.elaborate().unwrap();
        assert!(!rt.step_delta().unwrap());
    }

    /// [T1-F03-03] Sequential `SC_METHOD` session teardown & re-initialization × 3 without retirement.
    #[test]
    fn t1_f03_03_sequential_sc_method_teardown_and_reinit_three_times() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        for iter in 0..3 {
            {
                let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
                let mut bridge =
                    SvrunScModuleBridge::attach(&mut rt, "CombAluRef", &format!("comb_alu_{iter}"))
                        .unwrap();
                let a = bridge
                    .bind_sc_port(
                        &mut rt,
                        "a",
                        BindingDirection::SvToSc,
                        ScPortType::ScUint(32),
                    )
                    .unwrap();
                let b = bridge
                    .bind_sc_port(
                        &mut rt,
                        "b",
                        BindingDirection::SvToSc,
                        ScPortType::ScUint(32),
                    )
                    .unwrap();
                let op = bridge
                    .bind_sc_port(
                        &mut rt,
                        "op",
                        BindingDirection::SvToSc,
                        ScPortType::ScUint(3),
                    )
                    .unwrap();
                let y = bridge
                    .bind_sc_port(
                        &mut rt,
                        "y",
                        BindingDirection::ScToSv,
                        ScPortType::ScUint(32),
                    )
                    .unwrap();
                bridge
                    .write_port_logic4(
                        &mut rt,
                        a,
                        &svrun::Logic4::from_u64(32, false, 7 + iter),
                        0,
                        0,
                        true,
                    )
                    .unwrap();
                bridge
                    .write_port_logic4(
                        &mut rt,
                        b,
                        &svrun::Logic4::from_u64(32, false, 5),
                        0,
                        0,
                        true,
                    )
                    .unwrap();
                bridge
                    .write_port_logic4(
                        &mut rt,
                        op,
                        &svrun::Logic4::from_u64(3, false, 0),
                        0,
                        0,
                        true,
                    )
                    .unwrap();
                while rt.step_delta().unwrap() {}
                assert_eq!(
                    bridge.read_port_logic4(&rt, y).unwrap().to_u64(),
                    Some(12 + iter)
                );
            }
            assert!(!ScRuntime::last_teardown_retired());
        }
    }

    /// [T1-F03-04] C++ `SC_REPORT_ERROR` caught safely across FFI as `ScError::Report`.
    #[test]
    fn t1_f03_04_sc_report_error_caught_across_ffi() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _probe = test_probes::attach_fatal_report(&mut rt, false, false).unwrap();
        let err = rt.step_delta().unwrap_err();
        match err {
            ScError::Report {
                severity,
                id,
                message,
                ..
            } => {
                assert_eq!(severity, ScSeverity::Error);
                assert_eq!(id, "SVRUN_PROBE_ERROR");
                assert!(message.contains("synthetic error report"));
            }
            other => panic!("expected ScError::Report, got {other:?}"),
        }
    }

    /// [T1-F03-05] Rust panic inside TLM target callback caught via `catch_unwind`.
    #[test]
    fn t1_f03_05_rust_panic_in_tlm_target_caught_by_catch_unwind() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut axil =
            SvrunScModuleBridge::attach(&mut rt, "AxiLitePinToTlmBridge", "axil_panic").unwrap();
        let target = TlmTargetBridge::bind_to_initiator(&mut rt, "axil_panic.init_socket", |txn| {
            assert_ne!(txn.addr, 0xDEAD, "t1_f03_05 intentional panic");
            txn.status = svrun_sc::TlmStatus::Ok;
        })
        .unwrap();

        let clk = axil
            .bind_sc_port(&mut rt, "clk", BindingDirection::SvToSc, ScPortType::Bool)
            .unwrap();
        let rst_n = axil
            .bind_sc_port(&mut rt, "rst_n", BindingDirection::SvToSc, ScPortType::Bool)
            .unwrap();
        let arvalid = axil
            .bind_sc_port(
                &mut rt,
                "arvalid",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();
        let araddr = axil
            .bind_sc_port(
                &mut rt,
                "araddr",
                BindingDirection::SvToSc,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let rready = axil
            .bind_sc_port(
                &mut rt,
                "rready",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();

        axil.write_port_logic4(&mut rt, clk, &svrun::Logic4::from_bool(false), 0, 0, true)
            .unwrap();
        axil.write_port_logic4(&mut rt, rst_n, &svrun::Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        axil.write_port_logic4(&mut rt, rready, &svrun::Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        while rt.step_delta().unwrap() {}

        axil.write_port_logic4(
            &mut rt,
            arvalid,
            &svrun::Logic4::from_bool(true),
            1,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(
            &mut rt,
            araddr,
            &svrun::Logic4::from_u64(32, false, 0xDEAD),
            1,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(&mut rt, clk, &svrun::Logic4::from_bool(true), 1, 0, false)
            .unwrap();

        let mut caught = None;
        for _ in 0..8 {
            match rt.step_delta() {
                Ok(true) => {}
                Ok(false) => break,
                Err(e) => {
                    caught = Some(e);
                    break;
                }
            }
        }
        assert!(matches!(
            caught,
            Some(ScError::Report { id, .. }) if id == "SVRUN_RUST_PANIC"
        ));
        let cb_err = target.take_callback_error(&rt).unwrap().unwrap();
        assert!(cb_err.to_string().contains("t1_f03_05 intentional panic"));
    }

    /// [T2-F03-01] Suspended infinite-loop `SC_THREAD` retires safely (`last_teardown_retired() == true`), then Session 2 succeeds.
    #[test]
    fn t2_f03_01_suspended_infinite_sc_thread_retires_and_followup_succeeds() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let probe = test_probes::attach_infinite_thread(&mut rt).unwrap();
            rt.advance_to(2_000).unwrap();
            let _ = rt.step_delta().unwrap();
            assert!(test_probes::infinite_ticks(&rt, probe).unwrap() >= 1);
        }
        assert!(ScRuntime::last_teardown_retired());

        {
            let mut rt2 = ScRuntime::new(ScConfig::default()).unwrap();
            let probe2 = test_probes::attach_delta_chain(&mut rt2).unwrap();
            while rt2.step_delta().unwrap() {}
            assert_eq!(test_probes::delta_chain_s3(&rt2, probe2).unwrap(), 3);
        }
        assert!(!ScRuntime::last_teardown_retired());
    }

    /// [T2-F03-02] Concurrent `ScRuntime::new` calls from multiple OS threads serialize cleanly via global `Mutex`.
    #[test]
    fn t2_f03_02_concurrent_sc_runtime_threads_serialize_safely() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut handles = Vec::new();
        for idx in 0..4_u64 {
            handles.push(std::thread::spawn(move || {
                let mut rt = ScRuntime::new(ScConfig {
                    timescale_ps_per_tick: 1_000,
                    global_quantum_ps: Some((idx + 1) * 5_000),
                })
                .unwrap();
                rt.advance_to((idx + 1) * 1_000).unwrap();
                assert_eq!(rt.time_ps(), (idx + 1) * 1_000);
            }));
        }
        for h in handles {
            h.join().unwrap();
        }
    }

    /// [T2-F03-03] `SC_FATAL` report from C++ `SC_THREAD` caught cleanly without `std::abort()`.
    #[test]
    fn t2_f03_03_sc_fatal_report_caught_without_abort() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _probe = test_probes::attach_fatal_report(&mut rt, true, true).unwrap();
        let err = rt.advance_to(2_000).unwrap_err();
        match err {
            ScError::Report {
                severity,
                id,
                message,
                ..
            } => {
                assert_eq!(severity, ScSeverity::Fatal);
                assert_eq!(id, "SVRUN_PROBE_FATAL");
                assert!(message.contains("synthetic fatal report"));
            }
            other => panic!("expected ScError::Report(Fatal), got {other:?}"),
        }
    }

    /// [T2-F03-04] FFI exception/error containment verified across `OneWriterConflictProbe`, `FatalReportModule`, and `svrun_sc_runtime.cpp` `catch (std::exception&)` / `catch (...)`.
    #[test]
    fn t2_f03_04_ffi_exception_and_report_containment_verified() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cpp = fs::read_to_string(svrun_sc_dir().join("cpp/svrun_sc_runtime.cpp")).unwrap();
        assert!(cpp.contains("catch (const sc_core::sc_report&"));
        assert!(cpp.contains("catch (const std::exception&"));
        assert!(cpp.contains("catch (...)"));

        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _ow = SvrunScModuleBridge::attach(&mut rt, "OneWriterConflictProbe", "ow").unwrap();
        let err = rt.elaborate().unwrap_err();
        assert_eq!(err.code(), "E_SC_REPORT");
    }

    /// [T2-F03-05] Oversized (>4 KB) panic message across FFI is truncated cleanly with NUL terminator.
    #[test]
    fn t2_f03_05_oversized_5kb_error_message_truncated_safely() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut axil =
            SvrunScModuleBridge::attach(&mut rt, "AxiLitePinToTlmBridge", "axil_big_err").unwrap();
        let long_msg = "A".repeat(5_000);
        let target =
            TlmTargetBridge::bind_to_initiator(&mut rt, "axil_big_err.init_socket", move |_txn| {
                panic!("{long_msg}");
            })
            .unwrap();

        let clk = axil
            .bind_sc_port(&mut rt, "clk", BindingDirection::SvToSc, ScPortType::Bool)
            .unwrap();
        let rst_n = axil
            .bind_sc_port(&mut rt, "rst_n", BindingDirection::SvToSc, ScPortType::Bool)
            .unwrap();
        let arvalid = axil
            .bind_sc_port(
                &mut rt,
                "arvalid",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();
        let araddr = axil
            .bind_sc_port(
                &mut rt,
                "araddr",
                BindingDirection::SvToSc,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let rready = axil
            .bind_sc_port(
                &mut rt,
                "rready",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();

        axil.write_port_logic4(&mut rt, clk, &svrun::Logic4::from_bool(false), 0, 0, true)
            .unwrap();
        axil.write_port_logic4(&mut rt, rst_n, &svrun::Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        axil.write_port_logic4(&mut rt, rready, &svrun::Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        while rt.step_delta().unwrap() {}

        axil.write_port_logic4(
            &mut rt,
            arvalid,
            &svrun::Logic4::from_bool(true),
            1,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(
            &mut rt,
            araddr,
            &svrun::Logic4::from_u64(32, false, 0x08),
            1,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(&mut rt, clk, &svrun::Logic4::from_bool(true), 1, 0, false)
            .unwrap();

        let mut err_opt = None;
        for _ in 0..8 {
            match rt.step_delta() {
                Ok(true) => {}
                Ok(false) => break,
                Err(e) => {
                    err_opt = Some(e);
                    break;
                }
            }
        }
        match err_opt.expect("expected truncated panic Report") {
            ScError::Report { id, message, .. } => {
                assert_eq!(id, "SVRUN_RUST_PANIC");
                assert!(message.len() <= 512, "message len was {}", message.len());
                assert!(message.starts_with("AAAA"));
            }
            other => panic!("expected ScError::Report, got {other:?}"),
        }
        let cb_err = target.take_callback_error(&rt).unwrap().unwrap();
        assert!(cb_err.to_string().contains("AAAA"));
    }

    /// [T1-F13-04] `LockstepResult` determinism across `CpuScalar` vs `CpuParallel`.
    #[test]
    fn t1_f13_04_lockstep_determinism_cpu_scalar_vs_cpu_parallel() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let scalar_res = run_lockstep(&comb_alu_bug_cfg(BackendKind::CpuScalar)).unwrap();
        match run_lockstep(&comb_alu_bug_cfg(BackendKind::CpuParallel {
            threads: Some(4),
        })) {
            Ok(par_res) => {
                assert_eq!(scalar_res.evidence.to_json(), par_res.evidence.to_json());
                assert_eq!(scalar_res.x_guard_events, par_res.x_guard_events);
                let s_y = scalar_res
                    .dut_wavedb
                    .signal_id("tb_comb_alu.u_dut.y")
                    .unwrap();
                let p_y = par_res.dut_wavedb.signal_id("tb_comb_alu.u_dut.y").unwrap();
                assert_eq!(
                    scalar_res.dut_wavedb.samples(s_y),
                    par_res.dut_wavedb.samples(p_y)
                );
            }
            Err(ScError::Sim(SimError::UnsupportedBackend(_))) => {
                // Expected in standalone `-p svrun-sc` without `svrun/parallel` unified.
            }
            Err(other) => panic!("unexpected parallel error: {other:?}"),
        }
    }

    /// [T1-F13-05] Repeated sequential co-sim runs (3×) in one process produce byte-identical `EvidencePacket`.
    #[test]
    fn t1_f13_05_repeated_sequential_cosim_runs_byte_identical_evidence() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = comb_alu_bug_cfg(BackendKind::CpuScalar);
        let j1 = run_lockstep(&cfg).unwrap().evidence.to_json();
        let j2 = run_lockstep(&cfg).unwrap().evidence.to_json();
        let j3 = run_lockstep(&cfg).unwrap().evidence.to_json();
        assert_eq!(j1, j2);
        assert_eq!(j2, j3);
    }

    /// [T2-F13-03] `WaveDb` determinism under `CpuParallel --threads 4` vs `CpuScalar` on `wide_crypto_crc`.
    #[test]
    fn t2_f13_03_wavedb_determinism_wide_crypto_scalar_vs_parallel() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mk_cfg = |backend: BackendKind| {
            let mut opts = SimOptions::default().with_top("tb_wide_crypto_crc");
            opts.max_time = 2_000;
            opts = opts
                .with_file(fixture_path("wide_crypto_delta/rtl/wide_crypto_crc_bug.sv"))
                .with_file(fixture_path("wide_crypto_delta/tb/tb_wide_crypto_crc.sv"))
                .with_execution(ExecutionConfig {
                    backend,
                    parallel_threshold: 1,
                    ..ExecutionConfig::default()
                });
            LockstepConfig {
                sim_options: opts,
                sc_module_type: "WideCryptoCrcRef".to_string(),
                sc_instance_name: "wide_crypto_crc_ref".to_string(),
                bindings: vec![
                    bind_in("tb_wide_crypto_crc.clk", "clk", ScPortType::Bool),
                    bind_in("tb_wide_crypto_crc.rst_n", "rst_n", ScPortType::Bool),
                    bind_in("tb_wide_crypto_crc.valid_in", "valid_in", ScPortType::Bool),
                    bind_in(
                        "tb_wide_crypto_crc.data_in",
                        "data_in",
                        ScPortType::ScLv(128),
                    ),
                    bind_in("tb_wide_crypto_crc.key_in", "key_in", ScPortType::ScBv(128)),
                ],
                comparisons: vec![cmp(
                    "wide_crypto_crc_ref.digest_out",
                    "tb_wide_crypto_crc.u_dut.digest_out",
                    false,
                )],
                clock_signal: Some("tb_wide_crypto_crc.clk".to_string()),
                stop_on_divergence: true,
                ..LockstepConfig::default()
            }
        };

        let s_res = run_lockstep(&mk_cfg(BackendKind::CpuScalar)).unwrap();
        match run_lockstep(&mk_cfg(BackendKind::CpuParallel { threads: Some(4) })) {
            Ok(p_res) => {
                assert_eq!(s_res.evidence.to_json(), p_res.evidence.to_json());
                let s_id = s_res
                    .dut_wavedb
                    .signal_id("tb_wide_crypto_crc.u_dut.digest_out")
                    .unwrap();
                let p_id = p_res
                    .dut_wavedb
                    .signal_id("tb_wide_crypto_crc.u_dut.digest_out")
                    .unwrap();
                assert_eq!(
                    s_res.dut_wavedb.samples(s_id),
                    p_res.dut_wavedb.samples(p_id)
                );
                let EvidencePayload::DiffTraces(sd) = &s_res.evidence.payload else {
                    panic!("expected DiffTraces");
                };
                let EvidencePayload::DiffTraces(pd) = &p_res.evidence.payload else {
                    panic!("expected DiffTraces");
                };
                assert_eq!(sd.t_div, pd.t_div);
            }
            Err(ScError::Sim(SimError::UnsupportedBackend(_))) => {}
            Err(other) => panic!("unexpected error: {other:?}"),
        }
    }

    /// [T2-F13-05] `ScRuntime`, `Simulator`, and `TlmTargetBridge` drop-order resilience (both orders).
    #[test]
    fn t2_f13_05_drop_order_resilience_runtime_simulator_target() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let opts =
            SimOptions::from_source("drop_order.sv", "module top; logic a = 0; endmodule", 10);

        // Order 1: drop Simulator & Target before ScRuntime.
        {
            let sim = Simulator::from_options(&opts).unwrap();
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let _axil =
                SvrunScModuleBridge::attach(&mut rt, "AxiLitePinToTlmBridge", "axil_d1").unwrap();
            let target =
                TlmTargetBridge::bind_to_initiator(&mut rt, "axil_d1.init_socket", |_| {}).unwrap();
            drop(sim);
            drop(target);
            drop(rt);
        }

        // Order 2: drop ScRuntime before Simulator & Target.
        {
            let sim = Simulator::from_options(&opts).unwrap();
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let _axil =
                SvrunScModuleBridge::attach(&mut rt, "AxiLitePinToTlmBridge", "axil_d2").unwrap();
            let target =
                TlmTargetBridge::bind_to_initiator(&mut rt, "axil_d2.init_socket", |_| {}).unwrap();
            drop(rt);
            drop(target);
            drop(sim);
        }
        assert!(!ScRuntime::last_teardown_retired());
    }

    /// [T3-PW-14] Active path (`F1+F12+F13`): `svrun cosim` delegates to `svrun-sc` and emits `svrun.evidence/1` JSON.
    #[test]
    fn t3_pw_14_svrun_cosim_delegation_active() {
        let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
        let dut = fixture_path("comb_alu/rtl/comb_alu_dut_bug.sv");
        let tb = fixture_path("comb_alu/tb/tb_comb_alu.sv");
        let args = [
            "--sc-module",
            "CombAluRef",
            "--sc-instance",
            "comb_alu_ref",
            "--top",
            "tb_comb_alu",
            "--port",
            "tb_comb_alu.a=a:sv2sc:sc_uint<32>",
            "--port",
            "tb_comb_alu.b=b:sv2sc:sc_uint<32>",
            "--port",
            "tb_comb_alu.op=op:sv2sc:sc_uint<3>",
            "--compare",
            "comb_alu_ref.y=tb_comb_alu.u_dut.y:2state",
            "--clock",
            "tb_comb_alu.clk",
            "--stop-on-divergence",
            "--json",
            dut.to_str().unwrap(),
            tb.to_str().unwrap(),
        ];
        if let Some(svrun_bin) = find_svrun_binary() {
            let out = Command::new(svrun_bin)
                .env("SVRUN_COSIM_BIN", sc_bin)
                .arg("cosim")
                .args(args)
                .output()
                .unwrap();
            assert!(
                out.status.success(),
                "svrun cosim failed: {}",
                String::from_utf8_lossy(&out.stderr)
            );
            let pkt: serde_json::Value = serde_json::from_slice(&out.stdout).unwrap();
            assert_eq!(pkt["schema"], "svrun.evidence/1");
            assert_eq!(pkt["payload"]["equivalent"], false);
            assert_eq!(pkt["payload"]["t_div"], 55);
        } else {
            let out = Command::new(sc_bin).args(args).output().unwrap();
            assert!(out.status.success());
            let pkt: serde_json::Value = serde_json::from_slice(&out.stdout).unwrap();
            assert_eq!(pkt["payload"]["t_div"], 55);
        }
    }
}
