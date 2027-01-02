#!/bin/bash
# Builds the PS Vita prototype: build-vita/ctr3d.vpk (and eboot.bin). See docs/vita.md.
# Needs VitaSDK (default ~/vitasdk) with vitaGL, vitashark and mathneon (vdpm).
# On Windows it runs itself in WSL, where the SDK lives. JOBS (default 4) keeps the PC usable.
#   ./build-vita.sh             debug configuration (CTR_INTERNAL on)
#   ./build-vita.sh --release   production configuration
set -euo pipefail
cd "$(dirname "$0")"

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        VERSION=${CTR_VERSION:-$(sh platform/n3ds/tools/version.sh)}
        # Several consoles only play together with the same commit on all of them.
        # CTR_VERSION and CTR_BUILD_ID override them (a test against a console that has another build).
        ID=$(git rev-parse --short=12 HEAD)
        git diff --quiet HEAD || ID="$ID-dirty-$(date -u +%Y%m%d%H%M%S)"
        ID=${CTR_BUILD_ID:-$ID}
        exec wsl.exe -e bash -lc 'cd "$(wslpath "$1")" && export CTR_VERSION="$2" CTR_BUILD_ID="$3" && shift 3 && exec ./build-vita.sh "$@"' \
            _ "$(cygpath -m "$PWD")" "$VERSION" "$ID" "$@"
        ;;
esac

export VITASDK=${VITASDK:-$HOME/vitasdk}
export PATH=$VITASDK/bin:$PATH
INTERNAL=ON
NAME=debug
if [ "${1:-}" = "--release" ]; then
    INTERNAL=OFF
    NAME=release
fi

# Built in the Linux file system: /mnt drives make every object much slower to write.
BUILD_DIR=${VITA_BUILD_DIR:-$HOME/.cache/ctr3d-vita/$NAME}
cmake -S . -B "$BUILD_DIR" -G "Unix Makefiles" \
    -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DCTR_INTERNAL=$INTERNAL -DCTR_VERSION="${CTR_VERSION:-}" -DCTR_BUILD_ID="${CTR_BUILD_ID:-}" \
    -DCMAKE_C_FLAGS_RELEASE="${VITA_OPT:--O2} -DNDEBUG"
nice cmake --build "$BUILD_DIR" --parallel "${JOBS:-4}"

OUT=build-vita
mkdir -p "$OUT"
cp "$BUILD_DIR/ctr3d.vpk" "$OUT/ctr3d-$NAME.vpk"
cp "$BUILD_DIR/eboot.bin" "$OUT/eboot-$NAME.bin"
echo "$OUT/ctr3d-$NAME.vpk"
