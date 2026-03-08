#!/usr/bin/env bash
set -euo pipefail

echo "=== GHC Fastboot Benchmark ==="
echo ""

# Build
nix develop -c cabal build bench-minimal bench-mini-fzf bench-minimal-frozen 2>/dev/null

MINIMAL=$(nix develop -c cabal list-bin bench-minimal 2>/dev/null)
MINIFZF=$(nix develop -c cabal list-bin bench-mini-fzf 2>/dev/null)
FROZEN=$(nix develop -c cabal list-bin bench-minimal-frozen 2>/dev/null)

# Pre-create the snapshot for bench-minimal-frozen
# First run creates the snapshot file
rm -f /tmp/bench-frozen.snap
"$FROZEN" > /dev/null 2>&1

echo "--- hyperfine comparison ---"
hyperfine -N --warmup 10 --min-runs 50 \
    -n 'true'           "$(type -P true)" \
    -n 'haskell-minimal' "$MINIMAL" \
    -n 'haskell-mini-fzf' "$MINIFZF" \
    -n 'haskell-frozen'  "$FROZEN"
