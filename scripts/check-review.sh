#!/usr/bin/env bash
# Check that a distilled entry records an independent review in its FIDELITY.md.
# The row must be a Review table row whose Reviewer cell starts with "An independent review";
# the author's self review often ends with "An independent review is still open", so a plain
# grep for the phrase is not enough, and the reviewer cell has to be checked.
# Usage: scripts/check-review.sh [entry-dir]   (no argument checks every distilled entry)
set -euo pipefail
cd "$(dirname "$0")/.."

status=0
check() {
    if ! grep -Eq '^\| *[0-9]{4}-[0-9]{2}-[0-9]{2} *\| *An independent review' "$1/FIDELITY.md"; then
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