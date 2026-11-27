#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

echo "==> [1/6] Checking formatting (cargo fmt)"
cargo fmt --all -- --check

echo "==> [2/6] Checking Clippy (-D warnings: default, parallel, mcp, fst, all-features)"
cargo clippy --all-targets -- -D warnings
cargo clippy --all-targets --features parallel -- -D warnings
cargo clippy --all-targets --features mcp -- -D warnings
cargo clippy --all-targets --features fst -- -D warnings
cargo clippy --all-targets --all-features -- -D warnings

echo "==> [3/6] Checking rustdoc (-D warnings)"
RUSTDOCFLAGS="-D warnings" cargo doc --no-deps --all-features

echo "==> [4/6] Checking strict module DAG boundaries"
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
# src/ir.rs may depend only on crate::value.
if grep -En "crate::(frontend|backend|scheduler|session|trace|debug|query|mcp)" src/ir.rs | grep -v "^[0-9]*:[[:space:]]*//"; then
    echo "ERROR: src/ir.rs violates acyclic DAG boundary!"
    exit 1
fi
# src/query.rs must not import frontend or session or mcp.
if grep -En "crate::(frontend|session|mcp)" src/query.rs | grep -v "^[0-9]*:[[:space:]]*//"; then
    echo "ERROR: src/query.rs violates acyclic DAG boundary!"
    exit 1
fi
echo "Module DAG boundaries clean."

echo "==> [5/6] Running tests (default, mcp, fst, and --all-features)"
cargo test
cargo test --features mcp
cargo test --features fst
cargo test --all-features

echo "==> [6/6] Checking crates.io package manifest"
cargo package --list --allow-dirty

echo "svrun gate: ALL CHECKS PASSED"
