# wcxhost

`wcxhost` is a command-line host for WaveCrux decoder plugins. It loads a
plugin library exactly as WaveCrux does, decodes a VCD through it and prints
the transactions as JSON, so a decode can be looked at, or checked against a
known-good list, without the WaveCrux GUI: in CI, for example.

## Where to get it

Every release archive carries `tools/wcxhost` (`tools/wcxhost.exe` on
Windows), built, tested and signed by the same CI run, from the same commit,
as the plugin library next to it:

| Platform | Binary | Runs on |
|---|---|---|
| macOS | universal (arm64 + x86_64), Developer ID signed, hardened runtime, notarized | macOS 12.0 or later |
| Linux | x86-64 | glibc 2.35 or later |
| Windows | x64, Authenticode signed, static CRT | Windows 10 or later |

It loads any plugin built against the WaveCrux decoder ABI, not only the one
it shipped with. On macOS it is signed with library validation turned off, so
it also loads plugins you build yourself, which WaveCrux's notarized build
does not.

To build it from source instead, build this repository
(`cmake --preset release && cmake --build --preset release`); the binary is
`build/release/bin/wcxhost`.

## Running it

From the folder you unpacked a release into (the PCIe plugin on Linux, here):

```
tools/wcxhost --plugin ./libwcx_pcie.so --decoder ferrite.pcie_pipe_w16 \
    --vcd tb.vcd --bindings tb.bindings.json --sort
```

The library is `libwcx_<plugin>.dylib` on macOS and `wcx_<plugin>.dll` on
Windows. `--list` prints the decoders a plugin registers:

```
tools/wcxhost --plugin ./libwcx_pcie.so --list
```

The bindings file says which VCD signal each decoder signal reads, and sets
parameters; anything not given gets its default, as in WaveCrux:

```json
{
  "decoder": "ferrite.pcie_pipe_w16",
  "signal_bindings": {"pclk": "tb.pclk", "data": "tb.data", "datak": "tb.datak"},
  "parameters": {"scrambling": "off"}
}
```

A signal path is its scopes and name joined with `.`. `--param name=value`
overrides one parameter on the command line.

## Checking a decode in CI

Save a list you have checked by hand, then compare every later run with it:

```
tools/wcxhost --plugin ./libwcx_pcie.so --vcd tb.vcd --bindings tb.bindings.json \
    --sort --out expected.json
tools/wcxhost --plugin ./libwcx_pcie.so --vcd tb.vcd --bindings tb.bindings.json \
    --sort --check expected.json
```

`--check` prints the first transaction that differs, expected and actual.
`--sort` compares in time order rather than the order the decoder emitted
transactions in, so the check does not depend on how a decoder orders
transactions that overlap.

Exit status: 0 success; 1 the output differs from `--check`; 2 bad usage or
input; 3 the plugin broke the ABI contract.

## Records another decoder reads

A decoder that produces a record stream for other decoders (WaveCrux 2.1 and
later), such as the PCIe Data Link Layer decoders' `tlp` output, prints its
records instead of its transactions with `--records <output>`:

```
tools/wcxhost --plugin ./libwcx_pcie.so --vcd tb.vcd --bindings tb.bindings.json \
    --records tlp
```

One line per record, in time order, with exact femtosecond times and the
TLP bytes in hex. `--check` compares with a saved list the same way.

## Decoders feeding decoders

`--chain <file>` runs several decoders over one VCD the way WaveCrux 2.1 runs
a decoder that reads another's records: a TLP decoder bound to the TX and RX
Data Link Layer decoders of one link, for example. The chain file lists the
decoders in order, producers before the decoders that read them; each entry
holds what a bindings file holds, plus an `id`, the `plugin` library and, for
a decoder that reads records, its `inputs`:

```json
{
  "vcd": "tb.vcd",
  "decoders": [
    {"id": "tx", "plugin": "./libwcx_pcie.so", "decoder": "ferrite.pcie_dll_w16",
     "signal_bindings": {"pclk": "tb.pclk", "data": "tb.TxData", "datak": "tb.TxDataK"}},
    {"id": "rx", "plugin": "./libwcx_pcie.so", "decoder": "ferrite.pcie_dll_w16",
     "signal_bindings": {"pclk": "tb.pclk", "data": "tb.RxData", "datak": "tb.RxDataK"}},
    {"id": "tlps", "plugin": "./libmy_tlp_decoder.so", "decoder": "my.tlp",
     "inputs": {"tlp": {"from": "tx", "output": "tlp"},
                "peer": {"from": "rx", "output": "tlp"}}}
  ],
  "print": "tlps"
}
```

```
tools/wcxhost --chain chain.json --sort
tools/wcxhost --chain chain.json --records tx
```

It prints the `print` decoder's transactions (the last decoder's when there
is no `print`), or with `--records <id>` that decoder's records; `--check`
and `--out` work as above. Paths in the file are relative to it, and `--vcd`
overrides its `vcd`. A chain WaveCrux could not run, such as an input that
reads a decoder listed after it or a stream the input cannot read, stops with
exit status 2 and says why. When a producer fails (its create returns NULL,
for example on a bad parameter; a `feed`, `flush` or `drain_records` call
returns an error; or a record it hands over breaks the ABI contract, which
also ends wcxhost with exit status 3), its readers run on nothing and print no
transactions, as WaveCrux shows them failed, and wcxhost notes which producer
did not finish.

The complete option list (`--lifecycle`, `--slots`, `--fuzz-seed`, `--records`, `--chain`) and the
exact file formats are in the repository's
[build system notes](https://github.com/Ferrite-Engineering/wavecrux-decoders/blob/main/cmake/README.md#wcxhost).
