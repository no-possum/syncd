#!/bin/bash
# Usage: companion/build.sh
# Builds the ARM companion into companion/prebuilt/arm/, which is what packages
# ship. Uses the CeGCC at $CEGCC if set, otherwise Docker or Podman with a
# CeGCC image (untried on hardware).
set -euo pipefail
cd "$(dirname "$0")/.."
IMAGE=${CEGCC_IMAGE:-paliantech/cegcc:v9.3.0-ce.2}
out=companion/prebuilt/arm
mkdir -p companion/build "$out"

# Your own CeGCC builds as `make` does. The image's defaults are for newer CE.
wce=
[[ -n ${CEGCC:-} ]] || wce=-D_WIN32_WCE=0x300
build="set -e
	arm-mingw32ce-windres synccomp.rc -O coff -o build/res.o
	arm-mingw32ce-gcc -O2 -Wall -DUNICODE -D_UNICODE $wce \
		-o build/synccomp.exe src/synccomp.c build/res.o -lwinsock -lcoredll
	arm-mingw32ce-strip build/synccomp.exe"
if [[ -n ${CEGCC:-} ]]; then
	(cd companion && PATH="$CEGCC/bin:$PATH" sh -c "$build")
else
	engine=$(command -v docker || command -v podman) ||
		{ echo "set CEGCC=/path/to/cegcc, or install docker or podman" >&2; exit 1; }
	"$engine" run --rm -v "$PWD/companion:/w" -w /w "$IMAGE" sh -c "$build"
fi
cp companion/build/synccomp.exe "$out/synccomp.exe"
bash companion/hash.sh > "$out/sources.sha256"
echo "Built $out/synccomp.exe. Try it on a device before committing it."
