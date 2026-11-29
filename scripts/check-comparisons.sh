#!/usr/bin/env bash
# Check that every dump and stage that COMPARISONS.md names exists.
#
# A row links one entry. Each `dumps/...` path in that row must exist under the entry, and
# each `stage_*` name must occur in one of the row's dumps, so a renamed dump or stage
# does not leave a stale pointer in the comparison tables.
#
# Usage: scripts/check-comparisons.sh
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"

status=0
while IFS= read -r line; do
    [[ $line == '| ['* ]] || continue
    [[ $line =~ \]\(distilled/([a-z0-9-]+)/\) ]] || continue
    entry=${BASH_REMATCH[1]}

    dumps=()
    while IFS= read -r dump; do
        dumps+=("$dump")
    done < <(grep -oE '`dumps/[^`]+`' <<<"$line" | tr -d '`')
    if ((${#dumps[@]} == 0)); then
        echo "error: the COMPARISONS.md row for distilled/$entry names no dump" >&2
        status=1
        continue
    fi
    for dump in "${dumps[@]}"; do
        if [[ ! -f distilled/$entry/$dump ]]; then
            echo "error: COMPARISONS.md names distilled/$entry/$dump, which does not exist" >&2
            status=1
        fi
    done

    while IFS= read -r stage; do
        found=0
        for dump in "${dumps[@]}"; do
            if grep -qF "$stage" "distilled/$entry/$dump" 2>/dev/null; then
                found=1
                break
            fi
        done
        if ((!found)) && grep -qF "$stage" "distilled/$entry/FIDELITY.md"; then
            found=1
        fi
        if ((!found)); then
            echo "error: COMPARISONS.md names $stage for distilled/$entry, but its dumps and FIDELITY.md do not have it" >&2
            status=1
        fi
    done < <(grep -oE '`stage_[a-z0-9_]+`' <<<"$line" | tr -d '`' | sort -u)
done <COMPARISONS.md

if ((status == 0)); then
    echo "ok: every dump and stage named in COMPARISONS.md exists"
fi
exit $status