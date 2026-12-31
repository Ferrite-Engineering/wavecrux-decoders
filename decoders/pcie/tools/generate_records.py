#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Ferrite Engineering LLC
"""Expected `pcie.tlp` records (SPEC.md §14) for the Data Link Layer fixtures.

For every fixture under fixtures/generated/ and fixtures/captured/ bound to a
Data Link Layer decoder (ferrite.pcie_dll_w*, ferrite.pcie_serial_dll), the
reference decoder (pcie_ref_decoder.py: written from SPEC.md in the decoding
direction, sharing no code with the C decoders or the fixture encoder)
decodes the trace. When its transactions are exactly the fixture's
<stem>.expected.json, which for generated fixtures came from the encoder and
for captured ones was checked by hand against the anchors in PROVENANCE.md,
its records are written to <stem>.records.json: they come from the same
decode whose transactions two independent sources agree on. A fixture the
reference decoder does not reproduce (the multi-lane 8b/10b links it does
not model) gets no records file, and is listed.

The golden tests (`pcie.records.<kind>.<stem>`) then compare
`wcxhost --records tlp` with each file.

    generate_records.py           write the records files
    generate_records.py --check   fail if a file would change (CI, ctest)
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import pcie_ref_decoder as ref  # noqa: E402

FIXTURES = HERE.parent / "fixtures"
DLL_PREFIXES = ("ferrite.pcie_dll_w", "ferrite.pcie_serial_dll")


def fixtures():
    for kind in ("generated", "captured"):
        for vcd in sorted((FIXTURES / kind).glob("*.vcd")):
            stem = vcd.with_suffix("")
            bindings = stem.with_name(stem.name + ".bindings.json")
            expected = stem.with_name(stem.name + ".expected.json")
            with open(bindings, encoding="utf-8") as f:
                b = json.load(f)
            if b.get("decoder", "").startswith(DLL_PREFIXES):
                yield vcd, b, expected, stem.with_name(stem.name + ".records.json")


def run(check: bool, quiet: bool) -> list[str]:
    """Writes (or, with `check`, compares) every records file; returns the
    problems, empty when all is well. generate_fixtures.py calls it too."""
    stale = []
    skipped = []
    written = 0
    for vcd, b, expected, records in fixtures():
        fpt, txs = ref.decode(str(vcd), b)
        if ref.render(fpt, txs) != expected.read_text(encoding="utf-8"):
            skipped.append(vcd.name)
            if records.exists():
                stale.append(f"{records.name}: the reference decoder no longer reproduces "
                             f"{expected.name}")
            continue
        text = ref.render_records(txs)
        if check:
            if not records.exists() or records.read_text(encoding="utf-8") != text:
                stale.append(f"{records.name} is missing or out of date "
                             "(run decoders/pcie/tools/generate_records.py and review the diff)")
        else:
            records.write_text(text, encoding="utf-8", newline="\n")
        written += 1
    if not quiet:
        for name in skipped:
            print(f"generate_records: no records for {name} (not reproduced by the reference "
                  "decoder)")
        verb = "checked" if check else "wrote"
        print(f"generate_records: {verb} {written} records files")
    return stale


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()
    problems = run(args.check, quiet=False)
    for problem in problems:
        print(f"generate_records: {problem}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
