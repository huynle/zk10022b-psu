#!/bin/sh
# Publication check: fail if the tree carries private hosts, local paths, internal identifiers or private keys.
#
#   scripts/check_public.sh [dir]      (default: the repository root)
#
# In a git work tree it checks the tracked files plus untracked files that are not git-ignored (so a local, ignored
# firmware/include/secrets.h or device_core.local.ini is not checked); elsewhere every regular file. Binary files are skipped.
# Exit 0 = clean, 1 = findings (printed as file:line:text), 2 = usage error. Also run by `pio test -e native` (test_public).
set -u

dir="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
[ -d "$dir" ] || { echo "check_public: not a directory: $dir" >&2; exit 2; }
cd "$dir" || exit 2

# One extended regex per line; matched case-insensitively.
patterns='10\.1\.
/Users/
(^|[^a-z0-9_])ses_[a-z0-9]
baruch
(^|[^a-z0-9_])brain([^a-z0-9_]|$)
huynle/infra
adr 0[0-9]
e8:3d:c1
aeronet
-----begin [a-z ]*private key-----
~/pio-venv
~/fw-release
~/projects/'

self="scripts/check_public.sh"
list=$(mktemp) || exit 2
trap 'rm -f "$list" "$list.pat"' EXIT
if git rev-parse --is-inside-work-tree >/dev/null 2>&1 && [ "$(git rev-parse --show-toplevel)" = "$(pwd -P)" ]; then
    git ls-files -z --cached --others --exclude-standard > "$list"
else
    find . -type f -not -path './.git/*' | sed 's#^\./##' | tr '\n' '\0' > "$list"
fi

found=0
printf '%s\n' "$patterns" > "$list.pat"
out=$(tr '\0' '\n' < "$list" | grep -v -x -F "$self" | grep -v -x -F ".gitleaks.toml" |
      while IFS= read -r f; do [ -f "$f" ] && printf '%s\0' "$f"; done |
      xargs -0 grep -n -I -i -E -f "$list.pat" -- /dev/null 2>/dev/null)
if [ -n "$out" ]; then
    printf '%s\n' "$out" >&2
    echo "check_public: private content found (see above)" >&2
    found=1
fi
exit "$found"
