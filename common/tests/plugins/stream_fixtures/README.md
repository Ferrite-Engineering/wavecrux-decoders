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
