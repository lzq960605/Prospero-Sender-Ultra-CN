#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Makes lane_names.h: every name the lane files (usb_link.c, ax_link.c,
rtl_link.c) declare at file scope -- functions, variables, types, struct
tags, enum constants -- as `#define name LANE_RENAME(name)`, so each of the
three copies mux_receiver.c includes gets its own (name_1, name_2, name_3).

The names come from clang's AST of mux_receiver.c compiled with
-DLANE_NAMES_GEN (copy 1 only, unrenamed), in each build the receiver has:
the PS5 (needs the payload SDK's headers), the PC stubs and the tap tests.
Run it after adding a file-scope name to a lane: python3 lane_names.py"""
from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
LANES = ("usb_link.c", "ax_link.c", "rtl_link.c", "ncm_link.c")
KEEP = {"rtk_logf"}          # rtl8157_hw.c's, one for all copies (mux_receiver.c)
KINDS = {"FunctionDecl", "VarDecl", "TypedefDecl", "RecordDecl", "EnumDecl", "EnumConstantDecl"}


def builds() -> list[list[str]]:
    out = [[], ["-DMUX_TAP_TEST", "-DRTL_TAP_TEST"]]
    sdk = os.environ.get("PS5_PAYLOAD_SDK", "/opt/ps5-payload-sdk")
    clang = Path(sdk, "bin/prospero-clang")
    if clang.exists():
        out.append([str(clang)])
    return out


def names(flags: list[str]) -> tuple[set, set]:
    """(names declared in the lanes, names declared anywhere else)"""
    cmd = [flags[0]] if flags and flags[0].endswith("clang") else ["clang"]
    cmd += [f for f in flags if not f.endswith("clang")]
    cmd += ["-fsyntax-only", "-w", "-DLANE_NAMES_GEN", "-Xclang", "-ast-dump=json", "mux_receiver.c"]
    run = subprocess.run(cmd, cwd=HERE, capture_output=True, text=True)
    if run.returncode:
        sys.exit(f"{' '.join(cmd)}:\n{run.stderr[-3000:]}")
    tree = json.loads(run.stdout)
    lane, other = set(), set()
    current = ""

    def where(node):
        nonlocal current
        for key in ("loc", "range"):
            loc = node.get(key) or {}
            if key == "range":
                loc = loc.get("begin") or {}
            loc = loc.get("expansionLoc", loc)
            if "file" in loc:
                current = loc["file"]
                break
        return current

    def visit(node, in_lane):
        kind = node.get("kind")
        name = node.get("name")
        if kind in KINDS and name and not node.get("isImplicit"):
            (lane if in_lane else other).add(name)
        if kind == "FieldDecl" and name:
            other.add(("field", name))
        for child in node.get("inner", []):
            if child.get("kind") in ("EnumConstantDecl", "FieldDecl", "RecordDecl", "EnumDecl"):
                visit(child, in_lane)

    def track(node):
        """clang names a location's file only when it changes from the last one it printed"""
        for key in ("loc", "range"):
            loc = node.get(key) or {}
            for part in ((loc.get("begin"), loc.get("end")) if key == "range" else (loc,)):
                part = part or {}
                for spot in (part.get("spellingLoc"), part.get("expansionLoc"), part):
                    if spot and "file" in spot:
                        nonlocal_set(spot["file"])
        for child in node.get("inner", []):
            track(child)

    state = {"file": ""}

    def nonlocal_set(file):
        state["file"] = file

    for node in tree.get("inner", []):
        loc = node.get("loc") or {}
        loc = loc.get("expansionLoc", loc)
        if "file" in loc:
            state["file"] = loc["file"]
        file = state["file"]
        visit(node, Path(file).name in LANES)
        track(node)
    return lane, other


def main() -> None:
    lane, other = set(), set()
    for flags in builds():
        a, b = names(flags)
        lane |= a
        other |= b
    clash = sorted(n for n in lane if n in other)
    fields = sorted(n for n in lane if ("field", n) in other)
    lane -= KEEP
    lane -= set(clash)
    if fields:
        print("warning: lane names that are also struct fields (renamed there too):", ", ".join(fields))
    if clash:
        print("left alone (declared outside the lanes as well):", ", ".join(clash))
    lines = ["/* Made by lane_names.py: the lanes' file-scope names, one set per copy",
             " * (mux_receiver.c includes each lane three times). Don't edit. */"]
    lines += [f"#define {n} LANE_RENAME({n})" for n in sorted(lane)]
    (HERE / "lane_names.h").write_text("\n".join(lines) + "\n")
    print(f"lane_names.h: {len(lane)} names")


if __name__ == "__main__":
    main()
