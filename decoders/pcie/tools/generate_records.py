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
not model) gets no records file, and is listed. A fixture with more than one
view of its VCD (<stem>.<variant>.bindings.json, such as a link's RX
direction) gets <stem>.<variant>.records.json the same way.

The golden tests (`pcie.records.<kind>.<stem>[.<variant>]`) then compare
`wcxhost --records tlp` with each file.

It also writes fixtures/chains/ (README.md there): for each chain below, the
chain file `wcxhost --chain` runs (the DLL decoders bound exactly as the
fixture's bindings files bind them, feeding the stream test plugin's
`test.pcie_tlp_echo`) and the echo's expected transactions. Those come from
the records files above and from the echo's documented behaviour
(common/tests/plugins/stream_echo_plugin.c) and the host order in the ABI
header, never from running a decoder.

    generate_records.py           write the records and chain files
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
CHAINS_DIR = FIXTURES / "chains"
DLL_PREFIXES = ("ferrite.pcie_dll_w", "ferrite.pcie_serial_dll")

# Chain name -> (kind, fixture stem, [(stage id, view, echo input)]): the
# view is "" for <stem>.bindings.json or a variant name.
CHAINS = {
    "link_two_dirs_echo": ("generated", "dll_link_two_dirs_w16_10ps",
                           [("tx", "", "tlp"), ("rx", "rx", "peer")]),
    "opencologne_dll_echo": ("captured", "opencologne_dll_tb_w64_100fs",
                             [("dll", "", "tlp")]),
}

# test.pcie_tlp_echo: its inputs in manifest order, and the bytes it shows.
ECHO_INPUTS = ("tlp", "peer")
ECHO_MAX_SHOWN = 32


def views(stem: pathlib.Path):
    """(view, bindings path) for <stem>.bindings.json and each variant."""
    yield "", stem.with_name(stem.name + ".bindings.json")
    for b in sorted(stem.parent.glob(stem.name + ".*.bindings.json")):
        yield b.name[len(stem.name) + 1:-len(".bindings.json")], b


def fixtures():
    for kind in ("generated", "captured"):
        for vcd in sorted((FIXTURES / kind).glob("*.vcd")):
            stem = vcd.with_suffix("")
            for view, bindings in views(stem):
                name = stem.name + (f".{view}" if view else "")
                with open(bindings, encoding="utf-8") as f:
                    b = json.load(f)
                if b.get("decoder", "").startswith(DLL_PREFIXES):
                    yield (vcd, b, stem.with_name(name + ".expected.json"),
                           stem.with_name(name + ".records.json"))


def _dart_string(s: str) -> str:
    # The fields here are ASCII without quotes or backslashes.
    return '"' + s + '"'


def echo_expected(fpt: int, inputs: list[tuple[str, str]]) -> str:
    """test.pcie_tlp_echo's transactions for records files bound to its
    inputs: one per record in host order (start_fs, end_fs unsigned, a tie to
    the lower input index, stable within an input), label
    "<input> seq=<seq> len=<bytes>" plus " error" and " replay", fields
    input, seq, length, bytes (0x hex, first 32 bytes), replay; times rounded
    to ticks (start down, end up), as the host rounds every transaction."""
    rows = []
    for name, text in inputs:
        idx = ECHO_INPUTS.index(name)
        for pos, r in enumerate(json.loads(text)):
            rows.append(((r["start_fs"], r["end_fs"], idx, pos), name, r))
    rows.sort(key=lambda row: row[0])
    lines = []
    for (start, end, _, _), name, r in rows:
        f = r["fields"]
        data = bytes.fromhex(f["bytes"][2:])
        label = f"{name} seq={f['seq']} len={len(data)}"
        label += " error" if r["error"] else ""
        label += " replay" if f["replay"] else ""
        fields = [("input", name), ("seq", str(f["seq"])), ("length", str(len(data))),
                  ("bytes", "0x" + data[:ECHO_MAX_SHOWN].hex()),
                  ("replay", "true" if f["replay"] else "false")]
        body = ",".join(f"{_dart_string(k)}:{_dart_string(v)}" for k, v in fields)
        lines.append(f'{{"startTime":{start // fpt},"endTime":{-(-end // fpt)},'
                     f'"label":{_dart_string(label)},"isError":{"true" if r["error"] else "false"},'
                     f'"fields":{{{body}}}}}')
    if not lines:
        return "[\n]\n"
    return "[\n" + ",\n".join(lines) + "\n]\n"


def chain_file(kind: str, stem: str, stages: list) -> str:
    decoders = []
    for sid, view, _ in stages:
        name = stem + (f".{view}" if view else "")
        with open(FIXTURES / kind / f"{name}.bindings.json", encoding="utf-8") as f:
            b = json.load(f)
        entry = {"id": sid, "plugin": "@wcx_pcie@", "decoder": b["decoder"],
                 "signal_bindings": b["signal_bindings"]}
        if b.get("parameters"):
            entry["parameters"] = b["parameters"]
        decoders.append(entry)
    decoders.append({"id": "echo", "plugin": "@wcx_stream_echo@", "decoder": "test.pcie_tlp_echo",
                     "inputs": {inp: {"from": sid, "output": "tlp"} for sid, _, inp in stages}})
    obj = {"vcd": f"../{kind}/{stem}.vcd", "decoders": decoders, "print": "echo"}
    return json.dumps(obj, indent=2, ensure_ascii=False) + "\n"


def compare_or_write(path: pathlib.Path, text: str, check: bool, stale: list[str], hint: str) -> None:
    if check:
        if not path.exists() or path.read_text(encoding="utf-8") != text:
            stale.append(f"{path.name} is missing or out of date ({hint})")
    else:
        path.write_text(text, encoding="utf-8", newline="\n")


def run(check: bool, quiet: bool) -> list[str]:
    """Writes (or, with `check`, compares) every records and chain file;
    returns the problems, empty when all is well. generate_fixtures.py calls
    it too."""
    stale = []
    skipped = []
    written = 0
    made: dict[str, tuple[int, str]] = {}   # records file name -> (fs per tick, text)
    hint = "run decoders/pcie/tools/generate_records.py and review the diff"
    for vcd, b, expected, records in fixtures():
        fpt, txs = ref.decode(str(vcd), b)
        if ref.render(fpt, txs) != expected.read_text(encoding="utf-8"):
            skipped.append(expected.name[:-len(".expected.json")])
            if records.exists():
                stale.append(f"{records.name}: the reference decoder no longer reproduces "
                             f"{expected.name}")
            continue
        text = ref.render_records(txs)
        made[records.name] = (fpt, text)
        compare_or_write(records, text, check, stale, hint)
        written += 1
    chains = 0
    for name, (kind, stem, stages) in CHAINS.items():
        inputs = []
        fpts = set()
        for _, view, inp in stages:
            rec = stem + (f".{view}" if view else "") + ".records.json"
            if rec not in made:
                stale.append(f"chain {name}: no records for {rec}")
                break
            fpts.add(made[rec][0])
            inputs.append((inp, made[rec][1]))
        else:
            assert len(fpts) == 1, name
            compare_or_write(CHAINS_DIR / f"{name}.chain.json", chain_file(kind, stem, stages),
                             check, stale, hint)
            compare_or_write(CHAINS_DIR / f"{name}.expected.json",
                             echo_expected(fpts.pop(), inputs), check, stale, hint)
            chains += 1
    if not quiet:
        for name in skipped:
            print(f"generate_records: no records for {name} (not reproduced by the reference "
                  "decoder)")
        verb = "checked" if check else "wrote"
        print(f"generate_records: {verb} {written} records files and {chains} chains")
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
