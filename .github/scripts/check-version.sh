#!/bin/bash
# Usage: .github/scripts/check-version.sh vX.Y.Z
# Fails unless every place that states the version agrees with the tag.
set -euo pipefail
cd "$(dirname "$0")/../.."
want=${1#v}
fail=0
check() {
	[[ $2 == "$want" ]] || { echo "$1 says '$2', the tag says '$want'" >&2; fail=1; }
}
check CMakeLists.txt "$(sed -n -E 's/^project\(syncd VERSION ([0-9.]+).*/\1/p' CMakeLists.txt)"
check PKGBUILD "$(sed -n 's/^pkgver=//p' packaging/arch/PKGBUILD)"
check debian/changelog "$(sed -n -E '1s/^syncd \(([^)]+)\).*/\1/p' debian/changelog)"
grep -qE "^## ${want//./\\.} - [0-9]{4}-[0-9]{2}-[0-9]{2}$" CHANGELOG.md ||
	{ echo "CHANGELOG.md has no dated '## $want' section" >&2; fail=1; }
bash companion/check.sh || fail=1
exit $fail
