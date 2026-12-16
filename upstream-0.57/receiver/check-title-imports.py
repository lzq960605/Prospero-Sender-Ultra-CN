#!/usr/bin/env python3
"""Receiver app 0.43: fails the build when the app imports a call a game title doesn't have.

    python3 check-title-imports.py <llvm-pie.elf> <sdk>/target/lib <sdk>/bin/llvm-nm

A title loads libkernel.sprx; a call that only libkernel_sys.sprx has (lchflags, symlink, readlink,
statfs, getfsstat, unmount, ...) links without complaint and jumps to address 0 when it runs. 0.42's pkg
cleanup did that with lchflags() and crashed the app at the end of every install. Add such a call to
src/app_compat.c (answering ENOSYS, or done another way), or ask the install helper to do it.
"""
import os, subprocess, sys

def names(nm, path, flag):
    out = subprocess.run([nm, "-D" if flag == "defined" else "-u", *(["--defined-only"] if flag == "defined" else []), path],
                         capture_output=True, text=True).stdout
    return {line.split()[-1] for line in out.splitlines() if line.strip()}

def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    elf, libdir, nm = sys.argv[1:]
    wanted = names(nm, elf, "undefined")
    title_only = names(nm, os.path.join(libdir, "libkernel.so"), "defined")
    sys_only = names(nm, os.path.join(libdir, "libkernel_sys.so"), "defined") - title_only
    others = set()
    for lib in sorted(os.listdir(libdir)):
        if lib.endswith(".so") and not lib.startswith("libkernel"):
            others |= names(nm, os.path.join(libdir, lib), "defined")
    bad = sorted(n for n in wanted if n in sys_only and n not in others)
    if bad:
        print("TITLE IMPORT CHECK FAILED: the app imports calls only libkernel_sys has (address 0 in a title):")
        for n in bad:
            print("   " + n)
        print("see check-title-imports.py and src/app_compat.c")
        sys.exit(1)
    print(f"title import check: {len(wanted)} imports, none of them libkernel_sys-only")

main()
