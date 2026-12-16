#!/usr/bin/env bash
# Builds Prospero Receiver App 0.56 (title PPSA99999) in WSL Ubuntu, with the
# toolchain this tree (gpu-test-native) already uses. Run:
#   cd ~/ps5-build && bash receiver-app-0.56/build-receiver-app-0.56.sh
# Result: <build-root>\prospero-receiver-app-0.56\PPSA99999\ (the folder for /data/homebrew)
#         <build-root>\prospero-receiver-app-0.56\PPSA99999-receiver-app-0.56.zip
# Log:    <build-root>\receiver-app-0.56\build-log-0.56.txt
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(dirname -- "$here")
rel=$(basename -- "$here")
cd "$root"

export APP_SOURCE_DIR="$rel/src"
export APP_PARAM="$rel/sce_sys/param.json"
export APP_SCE_SYS="$rel/sce_sys"
# 0.24: install helper 5 (nocache mount, BYFSID unmount, force delete). Built with the PS5 payload SDK.
sdk=
for candidate in "${PS5_PAYLOAD_SDK:-}" "$HOME/ps5-sdk-build/ps5-payload-sdk" "$root/.deps/lapy/ps5-payload-sdk-v0.42"; do
    if [[ -n $candidate && -x $candidate/bin/prospero-clang ]]; then sdk=$candidate; break; fi
done
if [[ -z $sdk ]]; then
    echo "BUILD FAILED: no PS5 payload SDK (looked in ~/ps5-sdk-build/ps5-payload-sdk and $root/.deps/lapy)"
    exit 1
fi
mkdir -p "$here/assets"
rm -f "$here/assets/install-helper-8.elf" "$here/assets/install-helper-9.elf"
if ! "$sdk/bin/prospero-clang" -O2 -Wall -o "$here/assets/install-helper-9.elf" "$here/helper/install_helper.c" -lpthread \
        > "$here/build-helper-log-0.56.txt" 2>&1; then
    cat "$here/build-helper-log-0.56.txt"
    echo
    echo "BUILD FAILED: the install helper (log: $here/build-helper-log-0.56.txt)"
    exit 1
fi
echo "install helper: $here/assets/install-helper-9.elf ($(stat -c %s "$here/assets/install-helper-9.elf") bytes, SDK $sdk)"
# At the app's top level, beside lapy.elf: a ShadowMountPlus title doesn't see /app0/assets (0.16)
export APP_ASSETS=
export APP_ROOT_FILES="$rel/assets/install-helper-9.elf"
export APP_LAPY_HELPER=1
export APP_INCLUDE_PATHS="$rel/receiver"
export APP_WRAP_SYMBOLS="malloc free calloc realloc posix_memalign getenv"

set +e
bash tools/build.sh Folder > "$here/build-log-0.56.txt" 2>&1
status=$?
set -e
tail -n 25 "$here/build-log-0.56.txt"
if [[ $status -ne 0 ]]; then
    echo
    echo "BUILD FAILED (exit $status). The whole log: $here/build-log-0.56.txt"
    exit "$status"
fi

# 0.43: a call a title doesn't have (libkernel_sys only) links and then jumps to address 0: found here
sdk_native="$root/.deps/native/ps5-payload-sdk"
if ! python3 "$here/check-title-imports.py" "$root/build/llvm-pie.elf" "$sdk_native/target/lib" "$sdk_native/bin/llvm-nm"; then
    echo "BUILD FAILED: the title import check"
    exit 1
fi

out=$(dirname -- "$root")/prospero-receiver-app-0.57
mkdir -p "$out"
rm -rf "$out/PPSA99999"
cp -r "$root/dist/PPSA99999" "$out/"

# The five music stems (Datapede's 128 BPM track) go into the app folder, and the zip is made
# from the finished folder, so the zip has them too (0.42's zip was made before they were added).
music_src="${MUSIC_STEMS_DIR:-$here/assets/music}"
shopt -s nullglob
mp3s=("$music_src"/*.mp3)
shopt -u nullglob
if (( ${#mp3s[@]} > 0 )); then
    mkdir -p "$out/PPSA99999/music"
    cp "${mp3s[@]}" "$out/PPSA99999/music/"
    echo "music: ${#mp3s[@]} stems from $music_src"
else
    echo "music: NO stems in $music_src (set MUSIC_STEMS_DIR=, or put the five .mp3 files there): Datapede is silent"
fi
rm -f "$out/PPSA99999-receiver-app-0.57.zip"
(cd "$out/PPSA99999" && zip -qr "../PPSA99999-receiver-app-0.57.zip" .)
echo
echo "BUILD OK: $out/PPSA99999"

# With "deploy" as its argument: the folder goes to the PS5 over FTP (the FTP server payload on
# port 2121, address from this tree's .env), so no receiver has to be running. Close the app
# on the PS5 first: its files are replaced.
if [[ ${1:-} == deploy ]]; then
    host=$(grep -E '^PS5_HOST=' "$root/.env" 2>/dev/null | cut -d= -f2 || true)
    port=$(grep -E '^FTP_PORT=' "$root/.env" 2>/dev/null | cut -d= -f2 || true)
    python3 - "${host:-192.168.1.55}" "${port:-2121}" "$out/PPSA99999" <<'PY'
import ftplib, pathlib, sys
host, port, folder = sys.argv[1], int(sys.argv[2]), pathlib.Path(sys.argv[3])
try:
    ftp = ftplib.FTP()
    ftp.connect(host, port, timeout=8)
    ftp.login("anonymous", "codex")
except Exception as error:
    raise SystemExit(f"\nNOT DEPLOYED: the PS5's FTP server at {host}:{port} did not answer ({error}).\n"
                     f"Copy {folder} to /data/homebrew/PPSA99999 another way.")
remote = "/data/homebrew/PPSA99999"
files = sorted(p for p in folder.rglob("*") if p.is_file())
last = [p for p in files if p.name in ("eboot.bin", "param.json")]
files = [p for p in files if p not in last] + last
made = set()
for path in files:
    target = remote + "/" + path.relative_to(folder).as_posix()
    parent = target.rsplit("/", 1)[0]
    parts, at = parent.strip("/").split("/"), ""
    for part in parts:
        at += "/" + part
        if at not in made:
            made.add(at)
            try:
                ftp.mkd(at)
            except ftplib.all_errors:
                pass
    # Sent beside the file and then renamed over it: a file of an app that is running can't be
    # written into ("Text file busy"), but it can be replaced. The running app keeps the old one.
    with open(path, "rb") as source:
        ftp.storbinary("STOR " + target + ".upload", source)
    try:
        ftp.rename(target + ".upload", target)
    except ftplib.all_errors:
        try:
            ftp.delete(target)
        except ftplib.all_errors:
            pass
        ftp.rename(target + ".upload", target)
    print("  sent", target)
ftp.quit()
print(f"\nDEPLOYED to {host}:{remote}. Close the app on the PS5 if it is open, then start \"Prospero Receiver App 0.56\".")
PY
fi
