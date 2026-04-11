#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"

# Tag scheme: vX.Y.Z or vX.Y.Z-rcN. Off-scheme -> 0.0.0.
# CMake needs strict X[.Y[.Z[.T]]], so rc rides the tweak slot: X.Y.Z.N.
CMAKE_VERSION="0.0.0"

if git -C "$ROOT_DIR" rev-parse --git-dir > /dev/null 2>&1; then
    TAG=$(git -C "$ROOT_DIR" describe --tags --exact-match 2>/dev/null || true)

    if [[ "$TAG" =~ ^v([0-9]+\.[0-9]+\.[0-9]+)(-rc([0-9]+))?$ ]]; then
        BASE="${BASH_REMATCH[1]}"
        RC="${BASH_REMATCH[3]:-}"
        if [[ -n "$RC" ]]; then
            CMAKE_VERSION="${BASE}.${RC}"
        else
            CMAKE_VERSION="$BASE"
        fi
    fi
fi

# Anchor to the actual version line (not the '0.0.0' literal) so re-runs on an
# already-substituted tree overwrite instead of no-op'ing.
sed -i -E "s/^project\(kickalloc VERSION [^ )]+/project(kickalloc VERSION ${CMAKE_VERSION}/" \
    "$ROOT_DIR/CMakeLists.txt"

echo "VERSION set to CMake: $CMAKE_VERSION"
