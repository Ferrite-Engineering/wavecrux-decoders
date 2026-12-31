# Chain fixtures

The Data Link Layer decoders feeding a TLP reader, as WaveCrux runs them
when a TLP decoder is bound to a DLL row (SPEC.md §14). The reader is the
stream test plugin's `test.pcie_tlp_echo`
(`common/tests/plugins/stream_echo_plugin.c`): input `tlp` (required) and
`peer` (optional), both `pcie.tlp` v1, one transaction per record.

Every file here is written by `../../tools/generate_records.py` (and checked
by its `--check`, which ctest runs as `pcie.records.reproducible`); the
golden tests `pcie.chain.<name>` run `wcxhost --chain <name>.chain.json
--check <name>.expected.json` in emission order, which for the reader is the
host order of its records.

| Chain | Stages | Proves |
|---|---|---|
| `link_two_dirs_echo` | `tx` and `rx`: `ferrite.pcie_dll_w16` on the TX and RX directions of `../generated/dll_link_two_dirs_w16_10ps.vcd`; `echo` with `tlp` from `tx`, `peer` from `rx` | two producers on one VCD, one reader with two inputs; the first TLPs of the two directions start and end together, so the `tlp` record goes first (a tie goes to the lower input); error records (nullified, LCRC mismatch) and a replay reach the reader flagged |
| `opencologne_dll_echo` | `dll`: `ferrite.pcie_dll_w64` on the captured openCologne trace (`../captured/opencologne_dll_tb_w64_100fs.vcd`); `echo` with `tlp` only | a real capture through the chain at a 100 fs timescale, with the optional input left unbound |

## Where the expectations come from

- **The stages** are bound exactly as the fixtures' own bindings files bind
  them (`<stem>.bindings.json`, `<stem>.rx.bindings.json`).
- **The records** each reader input receives are the fixtures'
  `<stem>[.rx].records.json`: the reference decoder's records, written only
  when its transactions equal the fixture's `.expected.json`, which came
  from the encoder (generated) or was checked by hand against PROVENANCE.md
  (captured). No C decoder output is involved.
- **The reader's transactions** follow from those records by the echo's
  documented rules (label `<input> seq=<seq> len=<bytes>` plus ` error` and
  ` replay`; fields `input`, `seq`, `length`, `bytes` as `0x` hex of the
  first 32 bytes, `replay`; `isError` the record's error flag) and the host
  order of the ABI header (by `start_fs`, then `end_fs`, unsigned, a tie to
  the lower input index, stable within an input), with times rounded to
  ticks as for every transaction (start down, end up).

In a chain file, `"@wcx_pcie@"` and `"@wcx_stream_echo@"` name the plugins
this build makes; `wcx_add_chain_test` (`cmake/README.md`) runs a copy with
their paths.
