#!/usr/bin/env bash
# Builds the standalone receiver payload ELF (no app wrapper, no game memory, no visualizer).
# Run: cd ~/ps5-build && bash receiver-app-0.56/build-receiver-payload-0.56.sh
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(dirname -- "$here")
cd "$root"

# Main SDK: the one whose bin/prospero-clang actually runs — it compiles the C files and links.
sdk=
for candidate in "${PS5_PAYLOAD_SDK:-}" "$HOME/ps5-sdk-build/ps5-payload-sdk" "$root/.deps/native/ps5-payload-sdk" "$root/.deps/lapy/ps5-payload-sdk-v0.42" "$root/ps5-payload-sdk"; do
    if [[ -n $candidate && -x $candidate/bin/prospero-clang ]]; then sdk=$candidate; break; fi
done
if [[ -z $sdk ]]; then
    echo "BUILD FAILED: no PS5 payload SDK" >&2
    exit 1
fi

# The single C++ file (bug2_suspend_exit.cpp, needs <atomic>) is built exactly as the app build does
# (tools/build.sh): the repo wrapper tooling/prospero-clang18 driving the system clang-18, with a full SDK
# as the header root. The SDKs' own prospero-clang++ don't run standalone here, and ~/ps5-sdk-build has no
# C++ library headers, so neither can build this file; the app's method is the proven one on this machine.
CXX_WRAPPER="$root/tooling/prospero-clang18"
CXX18="${PS5_CLANG:-$(command -v clang-18 || command -v clang || true)}"
CXX_HDR_SDK=
for candidate in "$root/.deps/native/ps5-payload-sdk" "$root/.deps/lapy/ps5-payload-sdk-v0.42" "$sdk"; do
    if [[ -f $candidate/target/include/c++/v1/atomic ]]; then CXX_HDR_SDK=$candidate; break; fi
done
if [[ -z $CXX18 || ! -f $CXX_WRAPPER || -z $CXX_HDR_SDK ]]; then
    echo "BUILD FAILED: for the C++ file need clang-18 (set PS5_CLANG), $CXX_WRAPPER, and an SDK with target/include/c++/v1/atomic (.deps/native or .deps/lapy)" >&2
    exit 1
fi

CC="$sdk/bin/prospero-clang"
OUT="${PAYLOAD_OUT:-$here/payload/receiver-payload-0.57.elf}"
LOG="$here/payload/build-payload-log-0.57.txt"
OBJDIR="$here/payload/obj-0.57"
mkdir -p "$OBJDIR" "$here/payload"

rm -f "$LOG" "$OBJDIR"/*.o
echo "Building receiver payload ELF (C/link SDK: $sdk; C++ via clang-18 + headers: $CXX_HDR_SDK)..."

# C sources (excludes app-only: main.cpp, elevation.cpp, app_memory.cpp, viz*.c/cpp, audio_stems.c, app_compat.c)
# app_compat.c provides localtime_r/gmtime_r/posix_fallocate shims for the app's custom libc;
# the payload SDK's libc already has them.
C_SRCS=(
    "$here/payload/main_payload-0.56.c"
    "$here/src/receiver_unit.c"
    "$here/src/playgo_fill.c"
    "$here/src/rtl8157_unit.c"
    "$here/src/drive_bench.c"
    "$here/src/internal_bench.c"
    "$here/src/internal_bench2.c"
)

# C++ sources
CXX_SRCS=(
    "$here/src/bug2_suspend_exit.cpp"
)

# Embed assets/install-helper-9.elf so the standalone payload ELF works with zero PPSA99999 dependency.
HELPER_ELF="$here/assets/install-helper-9.elf"
HELPER_HDR="$here/payload/embedded_helper.h"
if [[ -f "$HELPER_ELF" ]]; then
    python3 -c '
import sys
data = open(sys.argv[1], "rb").read()
with open(sys.argv[2], "w") as f:
    f.write(f"static const size_t ph_embedded_helper_len = {len(data)};\n")
    f.write("static const uint8_t ph_embedded_helper[] = {\n")
    for i in range(0, len(data), 16):
        f.write("    " + ",".join(str(b) for b in data[i:i+16]) + ",\n")
    f.write("};\n")
' "$HELPER_ELF" "$HELPER_HDR"
    EMBED_FLAG=(-DRECEIVER_EMBED_HELPER=1 -I"$here/payload")
else
    EMBED_FLAG=()
fi

CFLAGS=(-O2 -Wall -Wno-unused-function -DRECEIVER_PAYLOAD=1 "${EMBED_FLAG[@]}" -I"$here/receiver" -I"$here/src")
if [[ -n "${EXTRA_CFLAGS:-}" ]]; then
    # shellcheck disable=SC2206
    CFLAGS+=($EXTRA_CFLAGS)
fi
OBJECTS=()

# Compile C files
for src in "${C_SRCS[@]}"; do
    name=$(basename "$src" .c)
    obj="$OBJDIR/${name}.o"
    echo "  CC  $name"
    "$CC" -std=c11 "${CFLAGS[@]}" -c "$src" -o "$obj" >> "$LOG" 2>&1 || {
        echo "COMPILE FAILED: $src"
        cat "$LOG"
        exit 1
    }
    OBJECTS+=("$obj")
done

# Compile C++ files
for src in "${CXX_SRCS[@]}"; do
    name=$(basename "$src" .cpp)
    obj="$OBJDIR/${name}.o"
    echo "  CXX $name"
    env PS5_PAYLOAD_SDK="$CXX_HDR_SDK" PS5_CLANG="$CXX18" USE_CCACHE=0 \
        sh "$CXX_WRAPPER" -std=c++20 -O2 -Wall -fno-exceptions -fno-rtti \
        "${CFLAGS[@]}" -c "$src" -o "$obj" >> "$LOG" 2>&1 || {
        echo "COMPILE FAILED: $src"
        cat "$LOG"
        exit 1
    }
    OBJECTS+=("$obj")
done

# Link
echo "  LINK receiver-payload-0.56.elf"
"$CC" -o "$OUT" "${OBJECTS[@]}" -lpthread >> "$LOG" 2>&1 || {
    echo "LINK FAILED"
    cat "$LOG"
    exit 1
}

echo "BUILD OK: $OUT ($(stat -c %s "$OUT") bytes)"
