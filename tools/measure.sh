#!/usr/bin/env bash
set -euo pipefail

echo "=== Baseline Boot Time Measurements ==="
echo ""

MEASURE="./tools/measure"

# Build measure tool
gcc -O2 -o "$MEASURE" tools/measure.c

# Build Haskell benchmarks
nix develop -c cabal build bench-minimal bench-mini-fzf 2>/dev/null

MINIMAL=$(nix develop -c cabal list-bin bench-minimal 2>/dev/null)
MINIFZF=$(nix develop -c cabal list-bin bench-mini-fzf 2>/dev/null)

echo "--- bench-minimal (10 runs) ---"
for i in $(seq 1 10); do
    $MEASURE "$MINIMAL"
done

echo ""
echo "--- bench-mini-fzf (10 runs) ---"
for i in $(seq 1 10); do
    $MEASURE "$MINIFZF"
done

echo ""
echo "--- hyperfine comparison ---"
hyperfine -N --warmup 5 \
    "$MINIMAL" \
    "$MINIFZF" \
    "$(type -P true)"
