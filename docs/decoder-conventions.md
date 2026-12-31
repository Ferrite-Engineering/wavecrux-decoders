# Decoder conventions

The choices every decoder in this repository makes the same way, so that a
WaveCrux user who has used one of them can use the next without reading its
manual.

## Identity

- **Decoder id**: `<namespace>.<protocol>`, lowercase, words joined with `_`.
  `ferrite.*` is ours; a contributor picks a namespace for their organisation
  (`chilichips.pcie_tlp`). The id is permanent: saved WaveCrux sessions refer
  to it, so changing it is a major version.
- **Display name**: the protocol as an engineer would say it, no vendor prefix
  ("PCIe PIPE", not "Ferrite PCIe PIPE decoder"). WaveCrux labels the decoder
  row with this name.
- **Plugin name and description** (`wavecrux_decoder_plugin_name` /
  `_description`): the plugin name is what Settings shows on the plugin card;
  the description names the source repository and the licence.

## Signals

- **Name each input after the bare RTL signal it binds to**, lowercase, in the
  form the target projects actually use (`pclk`, `tx_data`, `tx_datak`).
  WaveCrux's auto-bind matches a decoder signal as the *suffix* of a waveform
  signal under a shared prefix and scope, so `pipe_tx_data` and
  `u_phy.tx_data` both bind `tx_data`, and a user with two links picks the
  prefix (`up_`, `dn_`) from a drop-down. Do not prefix decoder signal names.
- **Declare a bit width** for every signal. A width-parameterised bus (8 or
  16 bits) declares the widest width; the decoder reads the low bits it needs
  according to a parameter.
- **Make a signal optional only if the decoder works without it**, and state
  in the manifest description what happens when it is unbound (unbound
  `rx_valid` means "always valid").
- **Clock edges**: decoders sample on the clock's rising edge by default,
  using the values from **just before** the edge (`common/` edge helper). A
  zero-delay RTL dump changes data on the same timestamp as the clock, and the
  value a flip-flop captures is the pre-edge one. Offer a `sample_point`
  parameter (`before_edge` / `at_edge`) only if a real trace needs the other.
- **X and Z** in a sampled value never decode as data. A beat with an unknown
  bit becomes an error transaction naming the signal, once per run of
  unknown beats, not once per beat.

## Parameters

- `kind` is one of `bool`, `int`, `enum`, `string`; every parameter has a
  `default` that is right for the common case, so a user who changes nothing
  gets a useful decode.
- Enum values are short lowercase identifiers (`gen1`, `auto`), with
  `enum_labels` as an object keyed by value for the text the user sees.
- Parameter names are permanent like signal names.

## Transactions

- **One transaction per protocol unit** a user reasons about: an ordered set,
  a DLLP, a TLP. Not one per symbol.
- **Times**: `start_fs` is the first sampled edge of the unit, `end_fs` the
  last. Times are femtoseconds; WaveCrux converts to the file's units (from
  1.0.1).
- **Labels** are short enough to read in a narrow box and lead with the type:
  `TS1 L=0 N_FTS=255`, `Ack seq=12`, `UpdateFC-P H=8 D=64`. Numbers in hex
  carry `0x`; sequence numbers and credit counts are decimal.
- **Short labels**: a unit that is often narrower on screen than its label
  can carry a `short_label` field right after `type` (`UFC-NP` for
  `UpdateFC-NP VC0 H=1 D=64`, `Ack 12`). WaveCrux 1.2 draws it when the label
  does not fit, shows the full label on hover, and does not list it as a
  field.
- **`fields_json`** holds everything, including what the label leaves out.
  Keys are `snake_case`; the first key is always `type`. Numeric protocol
  fields are emitted as JSON numbers; values a user compares against a
  specification table (raw symbols, CRCs) are hex strings (`"0x5C"`), so they
  read the way the spec prints them.
- **Errors** are transactions with `is_error` set, a label that says what is
  wrong (`DLLP CRC mismatch`), and `fields_json` with `error` (a sentence),
  `expected` and `actual` where they apply. A malformed unit is reported once
  and decoding resynchronises at the next valid boundary; it never stops for
  the rest of the trace.
- **Rates are bounded**: a stuck or misbound signal must not produce one error
  per clock. Collapse a run of identical errors into the first occurrence plus
  a summary transaction with `occurrences` (WaveCrux's built-in decoders do
  the same).

## Streams

From ABI 1.4 one decoder's output can feed another: a producer declares
typed record streams under `outputs`, a reader declares `inputs` instead of
signals, and WaveCrux binds each input to one output of one other decoder
row (`include/wavecrux_decoder.h`, "streams"). The base in `common/` does the
plumbing (`wcx/decoder.h`, `wcx/stream.h`).

- **Stream names** are `<protocol>.<unit>`, lowercase, two or more
  dot-separated segments of `[a-z][a-z0-9_]*`: `pcie.tlp`, `usb.packet`.
  Port and field names are `[a-z][a-z0-9_]*`. A port is named after what it
  carries (`tlp`, `peer`), not after the stream.
- **A record is one protocol unit**, the same unit the producer already
  shows as a transaction, at the same times. Records carry the unit's
  content as data (bytes, numbers, flags), not its label.
- **Versioning.** A producer may add fields to an output in a later release
  under the same version. It never removes a field, changes a type or unit,
  or makes a field optional: that is a new `version`, which no existing
  reader binds to. A reader declares only the fields it reads, so added
  fields never break it.
- **Units** are free strings compared exactly (`"fs"`, `"byte"`); give one
  only when the number means nothing without it.
- **Errors** travel as data. A unit the producer reports as an error is still
  a record, with `WC_RECORD_ERROR` set and fields that say why; the stream's
  document says what a reader does with it.
- **Every well-known stream is documented** in `docs/streams/<stream>.md`,
  normatively for producer and reader: each field, its type and meaning, the
  error flag's rule and which decoders produce it. A change to a stream
  changes its document in the same commit.
- **Readers in an older host.** A reading decoder whose config has no
  `inputs` key is running in WaveCrux before 2.1; the base reports that as
  its one error transaction.
- **Text output of records** (the host emulator, fixtures): `bytes` values as
  `0x`-prefixed lowercase hex, other fields as JSON numbers, booleans and
  strings.

## Files in a decoder directory

```
decoders/<name>/
  README.md         what it decodes, signals, parameters, WaveCrux floor
  CHANGELOG.md      Keep a Changelog
  VERSION           semver, one line
  CMakeLists.txt    one wcx_add_decoder(...) call
  src/              decoder sources
  tests/            unit tests (unit_*.c)
  tools/            generate_fixtures.py
  fixtures/
    generated/      <case>.vcd, <case>.bindings.json, <case>.expected.json
    captured/       the same, plus PROVENANCE.md
  fuzz/             fuzz_<name>.c, regressions/
```
