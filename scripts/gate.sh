#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

echo "==> [1/6] Checking formatting (cargo fmt)"
cargo fmt --all -- --check

echo "==> [2/6] Checking Clippy (-D warnings: svl 5 features, svl-wavedb 4 features, workspace)"
cargo clippy -p svl --all-targets -- -D warnings
cargo clippy -p svl --all-targets --features parallel -- -D warnings
cargo clippy -p svl --all-targets --features mcp -- -D warnings
cargo clippy -p svl --all-targets --features fst -- -D warnings
cargo clippy -p svl --all-targets --all-features -- -D warnings
cargo clippy -p svl-wavedb --all-targets -- -D warnings
cargo clippy -p svl-wavedb --all-targets --features fst -- -D warnings
cargo clippy -p svl-wavedb --all-targets --features serde -- -D warnings
cargo clippy -p svl-wavedb --all-targets --all-features -- -D warnings
cargo clippy -p svl-ai --all-targets -- -D warnings
cargo clippy -p svl-ai --all-targets --features fst -- -D warnings
cargo clippy -p svl-ai --all-targets --all-features -- -D warnings
if [[ ! -f apps/svl-studio/dist/index.html ]]; then
    echo "==> Building svl-studio frontend dist/ for Tauri assets"
    (cd apps/svl-studio && ([ -d node_modules ] || npm ci) && npm run build)
fi
cargo clippy -p svl-studio --all-targets -- -D warnings
cargo clippy -p svl-studio --all-targets --all-features -- -D warnings
cargo clippy -p svl-sc --all-targets -- -D warnings
cargo clippy -p svl-sc --all-targets --all-features -- -D warnings
SVL_SC_NO_SYSTEMC=1 cargo check -p svl-sc --all-targets
SVL_SC_NO_SYSTEMC=1 cargo clippy -p svl-sc --all-targets -- -D warnings
cargo clippy -p svl-dpi --all-targets -- -D warnings
cargo clippy -p svl-dpi --all-targets --all-features -- -D warnings
cargo clippy -p svl-vpi --all-targets -- -D warnings
cargo clippy -p svl-vpi --all-targets --all-features -- -D warnings
cargo clippy --workspace --all-targets --all-features -- -D warnings

echo "==> [3/6] Checking rustdoc (-D warnings)"
RUSTDOCFLAGS="-D warnings" cargo doc --workspace --no-deps --all-features

echo "==> [4/6] Checking strict module DAG & purity boundaries"
# Only src/frontend.rs may import svlang.
if grep -rn "svlang" src/ --exclude="frontend.rs" --exclude="lib.rs" --exclude="main.rs" | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: non-frontend module references svlang!"
    exit 1
fi
# src/error.rs, src/value.rs, and src/ui.rs must remain self-contained (zero crate:: imports).
for f in src/error.rs src/value.rs src/ui.rs; do
    if grep -n "crate::" "$f" | grep -v "^[0-9]*:[[:space:]]*//"; then
        echo "ERROR: $f must have zero internal crate dependencies!"
        exit 1
    fi
done
# src/ir.rs may depend only on crate::value (zero downstream or svl_wavedb deps).
if grep -En "crate::(frontend|backend|scheduler|session|trace|debug|query|mcp)|svl_wavedb" src/ir.rs | grep -v "^[0-9]*:[[:space:]]*//"; then
    echo "ERROR: src/ir.rs violates acyclic DAG boundary!"
    exit 1
fi
# src/query.rs must not import svlang, frontend, session, or mcp.
if grep -En "crate::(frontend|session|mcp)|svlang" src/query.rs | grep -v "^[0-9]*:[[:space:]]*//"; then
    echo "ERROR: src/query.rs violates acyclic DAG boundary!"
    exit 1
fi
# crates/svl-wavedb must have zero svl or svlang dependencies/imports.
if grep -En "^[[:space:]]*(svl|svlang)[[:space:]]*=" crates/svl-wavedb/Cargo.toml ; then
    echo "ERROR: crates/svl-wavedb/Cargo.toml must not depend on svl or svlang!"
    exit 1
fi
if grep -En "(^|[[:space:]:])(svl::|use[[:space:]]+svl|extern[[:space:]]+crate[[:space:]]+svl|svlang)" crates/svl-wavedb/src/*.rs | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: crates/svl-wavedb/src/*.rs must not import svl or svlang!"
    exit 1
fi
# svl core and svl-wavedb must have zero HTTP or LLM-SDK dependencies/imports.
if grep -Ein "(reqwest|ureq|hyper|isahc|surf|attohttpc|async_openai|async-openai|ollama_rs|ollama-rs|langchain|TcpStream|std::net::)" Cargo.toml crates/svl-wavedb/Cargo.toml src/*.rs crates/svl-wavedb/src/*.rs | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: svl core / svl-wavedb must have zero HTTP or LLM-SDK dependencies!"
    exit 1
fi
# svl core and svl-wavedb must remain strictly unsafe-free and independent of svl-sc.
if ! grep -q '^unsafe_code = "forbid"' Cargo.toml || ! grep -q '^unsafe_code = "forbid"' crates/svl-wavedb/Cargo.toml; then
    echo "ERROR: Cargo.toml and crates/svl-wavedb/Cargo.toml must keep unsafe_code = \"forbid\"!"
    exit 1
fi
if grep -rnE "(^|[^[:alnum:]_])unsafe([^[:alnum:]_]|$)" src/ crates/svl-wavedb/src/ | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: unsafe code found in src/ or crates/svl-wavedb/src/!"
    exit 1
fi
if grep -En "^[[:space:]]*svl[-_]sc[[:space:]]*=" Cargo.toml crates/svl-wavedb/Cargo.toml ; then
    echo "ERROR: Cargo.toml and crates/svl-wavedb/Cargo.toml must not depend on svl-sc!"
    exit 1
fi
if grep -En "svl[-_]sc" crates/svl-wavedb/Cargo.toml src/*.rs crates/svl-wavedb/src/*.rs | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: default svl / svl-wavedb must have zero dependency on svl-sc!"
    exit 1
fi
if grep -rnE "(^|[^[:alnum:]_])unsafe([^[:alnum:]_]|$)" crates/svl-sc/src/ --exclude="ffi.rs" | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: unsafe code in crates/svl-sc must live strictly inside src/ffi.rs!"
    exit 1
fi
if grep -En "^[[:space:]]*svl[-_](dpi|vpi)[[:space:]]*=" Cargo.toml crates/svl-wavedb/Cargo.toml ; then
    echo "ERROR: Cargo.toml and crates/svl-wavedb/Cargo.toml must not depend on svl-dpi or svl-vpi!"
    exit 1
fi
if grep -En "svl[-_](dpi|vpi)" crates/svl-wavedb/Cargo.toml src/*.rs crates/svl-wavedb/src/*.rs | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: default svl / svl-wavedb must have zero dependency on svl-dpi or svl-vpi!"
    exit 1
fi
if grep -rnE "(^|[^[:alnum:]_])unsafe([^[:alnum:]_]|$)" crates/svl-dpi/src/ --exclude="ffi.rs" | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: unsafe code in crates/svl-dpi must live strictly inside src/ffi.rs!"
    exit 1
fi
if grep -rnE "(^|[^[:alnum:]_])unsafe([^[:alnum:]_]|$)" crates/svl-vpi/src/ --exclude="ffi.rs" | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: unsafe code in crates/svl-vpi must live strictly inside src/ffi.rs!"
    exit 1
fi
echo "Module DAG & purity boundaries clean."

echo "==> [5/6] Running tests (svl 5 features, svl-wavedb 4 features, workspace)"
cargo test -p svl
cargo test -p svl --features parallel
cargo test -p svl --features mcp
cargo test -p svl --features fst
cargo test -p svl --all-features
cargo test -p svl-wavedb
cargo test -p svl-wavedb --features fst
cargo test -p svl-wavedb --features serde
cargo test -p svl-wavedb --all-features
cargo test -p svl-ai
cargo test -p svl-ai --features fst
cargo test -p svl-ai --all-features
cargo test -p svl-studio --all-features
cargo test -p svl-sc
cargo test -p svl-sc --all-features
SVL_SC_NO_SYSTEMC=1 cargo test -p svl -p svl-wavedb -p svl-sc
cargo test -p svl-dpi --all-features
cargo test -p svl-vpi --all-features
cargo test --workspace --all-features

echo "==> [6/6] Checking crates.io package manifests"
cargo package -p svl --list --allow-dirty
cargo package -p svl-wavedb --list --allow-dirty

echo "svl gate: ALL CHECKS PASSED"
