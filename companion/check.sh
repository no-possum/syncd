#!/bin/bash
# Fails unless the ARM program is there and every shipped one matches the sources.
cd "$(dirname "$0")/.." || exit 1
want=$(bash companion/hash.sh)
[[ -f companion/prebuilt/arm/synccomp.exe ]] ||
	{ echo "no ARM companion: run companion/build.sh" >&2; exit 1; }
for dir in companion/prebuilt/*/; do
	[[ $(cat "$dir/sources.sha256" 2>/dev/null) == "$want" ]] ||
		{ echo "$dir is older than the sources: rebuild it or delete it" >&2; exit 1; }
done
