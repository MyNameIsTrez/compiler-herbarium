#!/usr/bin/env bash
# Check that every relative link in the Markdown files points at something that exists.
# The repo is read through its links: the README rows, the entry READMEs, DECLINED.md and
# COMPARISONS.md all point at other files and directories, so a rename that misses one leaves
# a dead link behind.
#
# Usage: scripts/check-links.sh
set -euo pipefail
cd "$(dirname "$0")/.."

status=0
# Only relative links are checked; http(s), mailto and pure anchors are left alone. A target may
# carry an #anchor, which is dropped before the path is looked up.
while IFS= read -r link; do
    file=${link%%:*}
    rest=${link#*:}
    target=${rest#*:}
    case $target in
        http:* | https:* | mailto:* | \#* | '') continue ;;
    esac
    target=${target%%#*}
    [[ -z $target ]] && continue
    if [[ ! -e $(dirname "$file")/$target ]]; then
        echo "error: $file: $target does not exist" >&2
        status=1
    fi
done < <(grep -rnoE '\]\([^)[:space:]]+\)' --include='*.md' . |
    sed -E 's#^\./##; s#^([^:]+):([0-9]+):\]\((.*)\)$#\1:\2:\3#')

if [[ $status -eq 0 ]]; then
    echo "ok: every relative link points at an existing file"
fi
exit $status
