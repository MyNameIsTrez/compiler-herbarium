#!/usr/bin/env bash
# Check that a distilled entry records an independent review in its FIDELITY.md.
# The review row is the second row of the Review table, below the author's self review.
# Usage: scripts/check-review.sh [entry-dir]   (no argument checks every distilled entry)
set -euo pipefail
cd "$(dirname "$0")/.."

status=0
check() {
    if ! grep -q 'An independent review' "$1/FIDELITY.md"; then
        echo "error: ${1%/}/FIDELITY.md has no independent review row" >&2
        status=1
    fi
}

if (($# > 0)); then
    check "$1"
else
    for dir in distilled/*/; do
        check "$dir"
    done
fi
((status == 0)) && echo "ok: every distilled entry has an independent review"
exit $status