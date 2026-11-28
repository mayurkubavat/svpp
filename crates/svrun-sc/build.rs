//! Build script for `svrun-sc`: discovers SystemC >= 3.0 and compiles the C++17 FFI runtime.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

struct SystemcInstall {
    include_dirs: Vec<PathBuf>,
    lib_dirs: Vec<PathBuf>,
}

fn main() {
    println!("cargo:rustc-check-cfg=cfg(svrun_has_systemc)");

    for var in [
        "SVRUN_SC_NO_SYSTEMC",
        "SYSTEMC_HOME",
        "PKG_CONFIG_PATH",
        "PKG_CONFIG",
        "CXX",
    ] {
        println!("cargo:rerun-if-env-changed={var}");
    }
    for path in [
        "build.rs",
        "cpp/svrun_sc_runtime.hpp",
        "cpp/svrun_sc_runtime.cpp",
        "cpp/svrun_sc_ports.hpp",
        "cpp/svrun_sc_ports.cpp",
        "cpp/svrun_sc_tlm.hpp",
        "cpp/svrun_sc_tlm.cpp",
        "cpp/svrun_sc_m3_probes.cpp",
        "cpp/svrun_sc_fixture_reg.cpp",
        "cpp/svrun_sc_test_probes.cpp",
        "tests/fixtures/sig_types_probe/sc/sig_types_probe.hpp",
        "tests/fixtures/axi_lite_regbank/sc/tlm_regbank_ref.hpp",
        "tests/fixtures/dma_quantum_tlm/sc/dma_quantum_ref.hpp",
        "tests/fixtures/x_leak_guard/sc/x_sink_ref.hpp",
        "tests/fixtures/comb_alu/sc/comb_alu_ref.hpp",
        "tests/fixtures/sync_fifo/sc/sync_fifo_ref.hpp",
        "tests/fixtures/pipelined_alu/sc/pipelined_alu_ref.hpp",
        "tests/fixtures/rr_arbiter/sc/rr_arbiter_ref.hpp",
        "tests/fixtures/cdc_async_rst_multiclk/sc/cdc_pulse_sync_ref.hpp",
        "tests/fixtures/wide_crypto_delta/sc/wide_crypto_crc_ref.hpp",
    ] {
        println!("cargo:rerun-if-changed={path}");
    }

    if is_disabled_by_env() {
        return;
    }

    let Some(found) = discover_systemc() else {
        return;
    };

    let mut build = cc::Build::new();
    build
        .cpp(true)
        .std("c++17")
        .file("cpp/svrun_sc_runtime.cpp")
        .file("cpp/svrun_sc_ports.cpp")
        .file("cpp/svrun_sc_tlm.cpp")
        .file("cpp/svrun_sc_m3_probes.cpp")
        .file("cpp/svrun_sc_fixture_reg.cpp")
        .file("cpp/svrun_sc_test_probes.cpp")
        .include("cpp");
    for inc in &found.include_dirs {
        build.include(inc);
    }
    build.flag_if_supported("-Wno-unused-parameter");
    build.compile("svrun_sc_runtime");

    println!("cargo:rustc-cfg=svrun_has_systemc");
    for lib_dir in &found.lib_dirs {
        println!("cargo:rustc-link-search=native={}", lib_dir.display());
        println!("cargo:rustc-link-arg=-Wl,-rpath,{}", lib_dir.display());
    }
    println!("cargo:rustc-link-lib=dylib=systemc");
    if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("macos") {
        // Ensure ld64 retains sc_main from the static archive even for targets
        // (such as empty lib test harnesses) that do not directly call runtime FFI.
        println!("cargo:rustc-link-arg=-Wl,-u,_sc_main");
    }
    if let Some(primary) = found.lib_dirs.first() {
        println!("cargo:rpath={}", primary.display());
    }
}

fn is_disabled_by_env() -> bool {
    let Ok(val) = env::var("SVRUN_SC_NO_SYSTEMC") else {
        return false;
    };
    let trimmed = val.trim();
    trimmed == "1" || trimmed.eq_ignore_ascii_case("true")
}

fn discover_systemc() -> Option<SystemcInstall> {
    if let Ok(home) = env::var("SYSTEMC_HOME") {
        let trimmed = home.trim();
        if !trimmed.is_empty() {
            let prefix = PathBuf::from(trimmed);
            if let Some(install) = probe_prefix(&prefix) {
                return Some(install);
            }
            println!(
                "cargo:warning=svrun-sc: SYSTEMC_HOME={} does not contain SystemC >= 3.0 shared library; falling back",
                prefix.display()
            );
        }
    }

    if let Some(install) = probe_pkg_config() {
        return Some(install);
    }

    for candidate in [
        "/usr/local/systemc-3.0.0",
        "/opt/homebrew/opt/systemc",
        "/usr/local",
    ] {
        if let Some(install) = probe_prefix(Path::new(candidate)) {
            return Some(install);
        }
    }

    None
}

fn probe_prefix(prefix: &Path) -> Option<SystemcInstall> {
    let inc_dir = prefix.join("include");
    if !has_systemc_3_headers(&inc_dir) {
        return None;
    }

    let lib_name = shared_lib_name();
    for subdir in candidate_lib_subdirs() {
        let lib_dir = prefix.join(subdir);
        if lib_dir.join(lib_name).is_file() {
            return Some(SystemcInstall {
                include_dirs: vec![inc_dir],
                lib_dirs: vec![lib_dir],
            });
        }
    }

    None
}

fn probe_pkg_config() -> Option<SystemcInstall> {
    let pkg_config = env::var("PKG_CONFIG").unwrap_or_else(|_| "pkg-config".to_string());
    let version_ok = Command::new(&pkg_config)
        .args(["--atleast-version=3.0.0", "systemc"])
        .status()
        .is_ok_and(|status| status.success());
    if !version_ok {
        return None;
    }

    let cflags_out = Command::new(&pkg_config)
        .args(["--cflags", "systemc"])
        .output()
        .ok()?;
    if !cflags_out.status.success() {
        return None;
    }
    let libs_out = Command::new(&pkg_config)
        .args(["--libs", "systemc"])
        .output()
        .ok()?;
    if !libs_out.status.success() {
        return None;
    }

    let cflags = String::from_utf8_lossy(&cflags_out.stdout);
    let libs = String::from_utf8_lossy(&libs_out.stdout);

    let include_dirs = parse_flag_paths(&cflags, "-I");
    let raw_lib_dirs = parse_flag_paths(&libs, "-L");

    if !include_dirs.iter().any(|dir| has_systemc_3_headers(dir)) {
        return None;
    }

    let lib_name = shared_lib_name();
    let lib_dirs: Vec<PathBuf> = raw_lib_dirs
        .into_iter()
        .filter(|dir| dir.join(lib_name).is_file())
        .collect();
    if lib_dirs.is_empty() {
        return None;
    }

    Some(SystemcInstall {
        include_dirs,
        lib_dirs,
    })
}

fn parse_flag_paths(flags: &str, prefix: &str) -> Vec<PathBuf> {
    let mut dirs = Vec::new();
    let mut tokens = flags.split_whitespace();
    while let Some(tok) = tokens.next() {
        if let Some(rest) = tok.strip_prefix(prefix) {
            if rest.is_empty() {
                if let Some(next_tok) = tokens.next() {
                    dirs.push(PathBuf::from(next_tok));
                }
            } else {
                dirs.push(PathBuf::from(rest));
            }
        }
    }
    dirs
}

fn has_systemc_3_headers(inc_dir: &Path) -> bool {
    let has_entry = inc_dir.join("systemc.h").is_file() || inc_dir.join("systemc").is_file();
    if !has_entry {
        return false;
    }
    let ver_path = inc_dir.join("sysc/kernel/sc_ver.h");
    let Ok(contents) = fs::read_to_string(ver_path) else {
        return false;
    };
    parse_sc_version_major(&contents).is_some_and(|major| major >= 3)
}

fn parse_sc_version_major(contents: &str) -> Option<u32> {
    for line in contents.lines() {
        let trimmed = line.trim();
        let Some(rest) = trimmed.strip_prefix("#define") else {
            continue;
        };
        let mut parts = rest.split_whitespace();
        if parts.next() == Some("SC_VERSION_MAJOR") {
            if let Some(val_str) = parts.next() {
                if let Ok(major) = val_str.parse::<u32>() {
                    return Some(major);
                }
            }
        }
    }
    None
}

const fn shared_lib_name() -> &'static str {
    if cfg!(target_os = "macos") {
        "libsystemc.dylib"
    } else {
        "libsystemc.so"
    }
}

const fn candidate_lib_subdirs() -> &'static [&'static str] {
    if cfg!(target_os = "macos") {
        &["lib", "lib-macosarm64", "lib-macosx64", "lib64"]
    } else {
        &[
            "lib",
            "lib64",
            "lib-linux64",
            "lib-linux",
            "lib-linuxaarch64",
        ]
    }
}
