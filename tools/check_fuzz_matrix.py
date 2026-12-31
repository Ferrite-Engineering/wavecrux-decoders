#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Ferrite Engineering LLC
"""Fail if a CMake fuzz target is missing from the CI fuzz matrix, or the
matrix names a target CMake does not build.

A fuzz target is a wcx_add_decoder() with FUZZ_TARGET and without
FUZZ_SMOKE_ONLY; its timed-campaign binary is fuzz_<NAME>.  The matrix is the
`target: [...]` list of the `fuzz` job in .github/workflows/ci.yml.  With
`--bin-dir <dir>` (after a build) the matrix is also compared with the built
fuzz_* binaries, which is the authoritative list.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


def _calls(text: str):
    """Yield the argument text of every wcx_add_decoder( ... ) call.

    `#` comments are dropped line by line, and the end of the call is found by
    counting parentheses, so a ")" in an argument or comment cannot end it
    early and two calls cannot merge."""
    text = "\n".join(re.sub(r"#.*", "", ln) for ln in text.splitlines())
    for m in re.finditer(r"\bwcx_add_decoder\s*\(", text):
        depth, i = 1, m.end()
        while i < len(text) and depth:
            depth += {"(": 1, ")": -1}.get(text[i], 0)
            i += 1
        yield text[m.end():i - 1]


def cmake_targets(root: pathlib.Path) -> set[str]:
    found: set[str] = set()
    for path in root.rglob("CMakeLists.txt"):
        if "build" in path.relative_to(root).parts or "third_party" in path.parts:
            continue
        for body in _calls(path.read_text(encoding="utf-8")):
            name = re.search(r"\bNAME\s+(\w+)", body)
            if name and "FUZZ_TARGET" in body and "FUZZ_SMOKE_ONLY" not in body:
                found.add(f"fuzz_{name.group(1)}")
    return found


def built_targets(bin_dir: pathlib.Path) -> set[str]:
    """The built timed-campaign binaries: the build is the source of truth."""
    return {p.name for p in bin_dir.glob("fuzz_*") if p.is_file()}


def matrix_targets(root: pathlib.Path) -> set[str]:
    text = (root / ".github/workflows/ci.yml").read_text(encoding="utf-8")
    job = re.search(r"^  fuzz:\n(.*?)(?=^  \S)", text, re.S | re.M)
    if not job:
        sys.exit("check_fuzz_matrix: no `fuzz` job in ci.yml")
    lst = re.search(r"^\s+target:\s*\[(.*?)\]", job.group(1), re.M)
    if not lst:
        sys.exit("check_fuzz_matrix: the fuzz job has no `target: [...]` matrix")
    return {t.strip() for t in lst.group(1).split(",") if t.strip()}


def main() -> int:
    args = sys.argv[1:]
    bin_dir = None
    if "--bin-dir" in args:
        i = args.index("--bin-dir")
        bin_dir = pathlib.Path(args[i + 1])
        del args[i:i + 2]
    root = pathlib.Path(args[0]).resolve() if args else ROOT
    mx = matrix_targets(root)
    cm = cmake_targets(root)
    ok = True
    sources = {"CMake": cm}
    if bin_dir is not None:
        built = built_targets(bin_dir)
        if not built:
            sys.exit(f"check_fuzz_matrix: no fuzz_* binaries in {bin_dir}")
        sources["the build"] = built
    for label, found in sources.items():
        for t in sorted(found - mx):
            print(f"check_fuzz_matrix: {t} is built by {label} but is not a fuzz matrix leg")
            ok = False
        for t in sorted(mx - found):
            print(f"check_fuzz_matrix: matrix leg {t} has no fuzz target in {label}")
            ok = False
    if ok:
        print("check_fuzz_matrix: ok (" + ", ".join(sorted(mx)) + ")")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
