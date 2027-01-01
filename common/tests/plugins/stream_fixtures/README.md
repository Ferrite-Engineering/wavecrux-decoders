# Stream test plugin fixtures

Hand-derived fixtures for `test.counter_source` (`../stream_echo_plugin.c`),
run by the golden, lifecycle and records tests that `wcx_add_decoder` makes
(`stream_echo.golden.*`, `stream_echo.lifecycle.*`, `stream_echo.records.*`).

## `counter_source_burst_10ps`

The trace of `../fixtures/generated/echo_zero_delay_1ns.vcd` at a 10 ps
timescale, so one tick is 10 000 fs and a factor of 1 cannot hide a time
conversion. `clk` rises at ticks 5, 15 and 25; the data a flip-flop captures
there is the value before the edge (`wcx/edge.h`): `0x5A` (90), `0xC3` (195)
and `0x0F` (15). Parameters: `burst` 2, `tag` "t1".

- **Transactions** (`.expected.json`): one per rising edge, label
  `V=<data>`, from the edge time to one femtosecond later, so start tick
  `floor(50 000 / 10 000) = 5` and end tick `ceil(50 001 / 10 000) = 6`;
  `edge` counts from 1.
- **Records** (`.records.json`, output `count`, `test.counter` v1): two per
  edge (`burst`), each with `value` the captured data, `edge` the edge
  number and `tag` "t1", at the edge time in femtoseconds (50 000, 150 000,
  250 000) to one femtosecond later; in host order, by start then end.

## `chains/relay_three`

`wcxhost --chain` over the same trace (`wcxhost.chain.relay_three*`):
`src` (`test.counter_source`, `burst` 2, `tag` "t1") feeds `relay`
(`test.counter_relay`), which feeds `relay2` (`test.counter_relay`). The
relay adds one to each value and keeps the times, the edge and nothing else,
so:

- `relay` receives the six records above and produces six with `value`
  91, 91, 196, 196, 16, 16 (data + 1), `tag` "relay".
- `relay2` receives those and prints one transaction per record
  (`.expected.json`): label `in:<value>`, so `in:91` twice, `in:196` twice,
  `in:16` twice, at ticks 5 to 6, 15 to 16 and 25 to 26 (as above), fields
  `edge` 1, 2, 3.
- `relay2`'s records (`.records.json`, `--records relay2`): `value` data + 2
  (92, 197, 17, each twice), `edge` as above, `tag` "relay", at the source's
  femtosecond times.

A relay keeps at most one record between drains (`max_records_per_call` 1),
so the second record of each edge decodes only when the host drains the
relay after every `feed_record`, as the ABI's call order says; the
transactions test also runs with `--slots 0`, so every `feed_record` first
asks for more slots.

## Refused and failed chains

`tools/wcxhost/tests/chains/` holds chains over the same trace that WaveCrux
would refuse or show failed:

- `mismatch_type`, `mismatch_unit`, `mismatch_missing`, `mismatch_optional`
  bind one input of `test.counter_picky` each, to `src.count` or (for the
  optional case) `relay.out`, whose `tag` the relay declares optional. Each is
  a usage error carrying the open core's `streamMismatch` message
  (`lib/services/decoders/decoder_chain.dart`) for that field.
- `failed_producer_config` gives `src` `burst` 0, outside 1..65, so it fails
  at create; `failed_producer_midrun` gives it `burst` 65, one past the
  class's 64 records per call, so it stops at the first rising edge (tick 5)
  with 64 records queued. Either way `src`'s drain returns an error, `relay`
  runs on nothing and prints no transactions (`empty.expected.json`), and
  wcxhost notes that the producer did not finish.
- `violating_producer` gives `src` `breach` 2 (and `burst` 1, one record per
  edge). The records of edges 1 and 2 (`value` 90 and 195) are handed over
  as built; the record of edge 3, the third, has a `value` of kind
  `WC_VALUE_I64` where the field is `u64`, and the drain still returns
  `WC_DECODER_OK`. wcxhost counts one ABI contract violation ("a value has
  kind 2, not its field's type 1") and exits 3. `src` is incomplete even
  though no call failed, so `relay` runs on nothing: not on the two good
  records, which would print `in:90` and `in:195`. It prints no transactions
  (`empty.expected.json`), and wcxhost notes that the producer did not
  finish.
