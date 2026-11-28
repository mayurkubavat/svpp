#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

echo "==> [1/6] Checking formatting (cargo fmt)"
cargo fmt --all -- --check

echo "==> [2/6] Checking Clippy (-D warnings: svrun 5 features, svrun-wavedb 4 features, workspace)"
cargo clippy -p svrun --all-targets -- -D warnings
cargo clippy -p svrun --all-targets --features parallel -- -D warnings
cargo clippy -p svrun --all-targets --features mcp -- -D warnings
cargo clippy -p svrun --all-targets --features fst -- -D warnings
cargo clippy -p svrun --all-targets --all-features -- -D warnings
cargo clippy -p svrun-wavedb --all-targets -- -D warnings
cargo clippy -p svrun-wavedb --all-targets --features fst -- -D warnings
cargo clippy -p svrun-wavedb --all-targets --features serde -- -D warnings
cargo clippy -p svrun-wavedb --all-targets --all-features -- -D warnings
cargo clippy -p svrun-ai --all-targets -- -D warnings
cargo clippy -p svrun-ai --all-targets --features fst -- -D warnings
cargo clippy -p svrun-ai --all-targets --all-features -- -D warnings
if [[ ! -f apps/svrun-studio/dist/index.html ]]; then
    echo "==> Building svrun-studio frontend dist/ for Tauri assets"
    (cd apps/svrun-studio && ([ -d node_modules ] || npm ci) && npm run build)
fi
cargo clippy -p svrun-studio --all-targets -- -D warnings
cargo clippy -p svrun-studio --all-targets --all-features -- -D warnings
cargo clippy -p svrun-sc --all-targets -- -D warnings
cargo clippy -p svrun-sc --all-targets --all-features -- -D warnings
SVRUN_SC_NO_SYSTEMC=1 cargo check -p svrun-sc --all-targets
SVRUN_SC_NO_SYSTEMC=1 cargo clippy -p svrun-sc --all-targets -- -D warnings
cargo clippy -p svrun-dpi --all-targets -- -D warnings
cargo clippy -p svrun-dpi --all-targets --all-features -- -D warnings
cargo clippy -p svrun-vpi --all-targets -- -D warnings
cargo clippy -p svrun-vpi --all-targets --all-features -- -D warnings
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
# src/ir.rs may depend only on crate::value (zero downstream or svrun_wavedb deps).
if grep -En "crate::(frontend|backend|scheduler|session|trace|debug|query|mcp)|svrun_wavedb" src/ir.rs | grep -v "^[0-9]*:[[:space:]]*//"; then
    echo "ERROR: src/ir.rs violates acyclic DAG boundary!"
    exit 1
fi
# src/query.rs must not import svlang, frontend, session, or mcp.
if grep -En "crate::(frontend|session|mcp)|svlang" src/query.rs | grep -v "^[0-9]*:[[:space:]]*//"; then
    echo "ERROR: src/query.rs violates acyclic DAG boundary!"
    exit 1
fi
# crates/svrun-wavedb must have zero svrun or svlang dependencies/imports.
if grep -En "^[[:space:]]*(svrun|svlang)[[:space:]]*=" crates/svrun-wavedb/Cargo.toml ; then
    echo "ERROR: crates/svrun-wavedb/Cargo.toml must not depend on svrun or svlang!"
    exit 1
fi
if grep -En "(^|[[:space:]:])(svrun::|use[[:space:]]+svrun|extern[[:space:]]+crate[[:space:]]+svrun|svlang)" crates/svrun-wavedb/src/*.rs | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: crates/svrun-wavedb/src/*.rs must not import svrun or svlang!"
    exit 1
fi
# svrun core and svrun-wavedb must have zero HTTP or LLM-SDK dependencies/imports.
if grep -Ein "(reqwest|ureq|hyper|isahc|surf|attohttpc|async_openai|async-openai|ollama_rs|ollama-rs|langchain|TcpStream|std::net::)" Cargo.toml crates/svrun-wavedb/Cargo.toml src/*.rs crates/svrun-wavedb/src/*.rs | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: svrun core / svrun-wavedb must have zero HTTP or LLM-SDK dependencies!"
    exit 1
fi
# svrun core and svrun-wavedb must remain strictly unsafe-free and independent of svrun-sc.
if ! grep -q '^unsafe_code = "forbid"' Cargo.toml || ! grep -q '^unsafe_code = "forbid"' crates/svrun-wavedb/Cargo.toml; then
    echo "ERROR: Cargo.toml and crates/svrun-wavedb/Cargo.toml must keep unsafe_code = \"forbid\"!"
    exit 1
fi
if grep -rnE "(^|[^[:alnum:]_])unsafe([^[:alnum:]_]|$)" src/ crates/svrun-wavedb/src/ | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: unsafe code found in src/ or crates/svrun-wavedb/src/!"
    exit 1
fi
if grep -En "^[[:space:]]*svrun[-_]sc[[:space:]]*=" Cargo.toml crates/svrun-wavedb/Cargo.toml ; then
    echo "ERROR: Cargo.toml and crates/svrun-wavedb/Cargo.toml must not depend on svrun-sc!"
    exit 1
fi
if grep -En "svrun[-_]sc" crates/svrun-wavedb/Cargo.toml src/*.rs crates/svrun-wavedb/src/*.rs | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: default svrun / svrun-wavedb must have zero dependency on svrun-sc!"
    exit 1
fi
if grep -rnE "(^|[^[:alnum:]_])unsafe([^[:alnum:]_]|$)" crates/svrun-sc/src/ --exclude="ffi.rs" | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: unsafe code in crates/svrun-sc must live strictly inside src/ffi.rs!"
    exit 1
fi
if grep -En "^[[:space:]]*svrun[-_](dpi|vpi)[[:space:]]*=" Cargo.toml crates/svrun-wavedb/Cargo.toml ; then
    echo "ERROR: Cargo.toml and crates/svrun-wavedb/Cargo.toml must not depend on svrun-dpi or svrun-vpi!"
    exit 1
fi
if grep -En "svrun[-_](dpi|vpi)" crates/svrun-wavedb/Cargo.toml src/*.rs crates/svrun-wavedb/src/*.rs | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: default svrun / svrun-wavedb must have zero dependency on svrun-dpi or svrun-vpi!"
    exit 1
fi
if grep -rnE "(^|[^[:alnum:]_])unsafe([^[:alnum:]_]|$)" crates/svrun-dpi/src/ --exclude="ffi.rs" | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: unsafe code in crates/svrun-dpi must live strictly inside src/ffi.rs!"
    exit 1
fi
if grep -rnE "(^|[^[:alnum:]_])unsafe([^[:alnum:]_]|$)" crates/svrun-vpi/src/ --exclude="ffi.rs" | grep -v "^[^:]*:[0-9]*:[[:space:]]*//" ; then
    echo "ERROR: unsafe code in crates/svrun-vpi must live strictly inside src/ffi.rs!"
    exit 1
fi
echo "Module DAG & purity boundaries clean."

echo "==> [5/6] Running tests (svrun 5 features, svrun-wavedb 4 features, workspace)"
cargo test -p svrun
cargo test -p svrun --features parallel
cargo test -p svrun --features mcp
cargo test -p svrun --features fst
cargo test -p svrun --all-features
cargo test -p svrun-wavedb
cargo test -p svrun-wavedb --features fst
cargo test -p svrun-wavedb --features serde
cargo test -p svrun-wavedb --all-features
cargo test -p svrun-ai
cargo test -p svrun-ai --features fst
cargo test -p svrun-ai --all-features
cargo test -p svrun-studio --all-features
cargo test -p svrun-sc
cargo test -p svrun-sc --all-features
SVRUN_SC_NO_SYSTEMC=1 cargo test -p svrun -p svrun-wavedb -p svrun-sc
cargo test -p svrun-dpi --all-features
cargo test -p svrun-vpi --all-features
cargo test --workspace --all-features

echo "==> [6/6] Checking crates.io package manifests"
cargo package -p svrun --list --allow-dirty
cargo package -p svrun-wavedb --list --allow-dirty

echo "svrun gate: ALL CHECKS PASSED"
