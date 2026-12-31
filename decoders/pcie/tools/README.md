# PCIe fixture tools

The independent side of the PCIe decoders' golden tests
([testing standard §2-§4](../../../docs/standards/testing-standard.md)). Written
from [`../SPEC.md`](../SPEC.md) and
[`../docs/protocol-notes.md`](../docs/protocol-notes.md) only; nothing here reads
or shares code with `../src/`.

| File | Does |
|---|---|
| `generate_fixtures.py` | The fixture catalogue. Writes `../fixtures/generated/`; `--check` regenerates into a temporary directory and fails on any difference (and on stale files, on captured expected files that drift from the reference decoder, and on records files that `generate_records.py` would change); writing the fixtures also rewrites the records files; `--list` prints what each fixture proves. |
| `pcie_fixture_lib.py` | The encoder: bit-serial CRC-16, LCRC-32 and scrambler; units to PIPE symbols; x1 lane packing (byte lane j = j-th symbol); the VCD writer; a model of the WaveCrux host; and the SPEC rules that turn the encoded units into expected transactions. Section 6 adds the serial line (SPEC §11): an 8b/10b encoder with running disparity, `SerialStream` (the line plan and its faults), the transmitter that lays bits out in time, a 1-bit VCD writer, and the serial expectations. |
| `pcie_gen3_lib.py` | The 8.0 GT/s encoder (SPEC §13): the Gen3 scrambler per lane (bit-serial, checked against the characteristic recurrence and the protocol-notes §10 keys), the STP Frame CRC (division and XOR forms), ordered set and data blocks, the data stream with its framing tokens and planted faults, the PIPE 3.x layout (startblock, syncheader, datavalid, rate, skew, gaps), its VCD writer and the §13 expectations. |
| `pcie_ref_decoder.py` | A small reference decoder in the decoding direction, written separately from the SPEC with different CRC implementations (reflected CRC-16, zlib). It makes the captured fixtures' expected files and cross-checks the generator. At 8.0 GT/s (x1 to x16, the bound lanes in physical order) its LFSR runs from a precomputed byte transition and its Frame CRC is the XOR-set form. |
| `capture_check.py` | `check()`: captured expected files equal the reference decoder's output. Run directly, it cross-checks the reference decoder against every generated fixture. |
| `generate_records.py` | SPEC §14: writes `<stem>.records.json`, the expected `pcie.tlp` records, beside every Data Link Layer fixture (generated and captured) whose `.expected.json` the reference decoder reproduces exactly, from that same decode (`pcie_ref_decoder.py --records` prints them for any trace). The multi-lane 8b/10b fixtures, which the reference decoder does not model, get none and are listed. A further view of a VCD (`<stem>.rx.bindings.json`) gets `<stem>.rx.records.json`. It also writes `../fixtures/chains/`: chain files that feed the DLL decoders' records to the stream test plugin's TLP reader and that reader's expected transactions, derived from the records files ([`../fixtures/chains/README.md`](../fixtures/chains/README.md)). `--check` fails on drift; ctest runs it as `pcie.records.reproducible`. |
| `export_stimulus.py` | Writes `../stimulus/`: `$readmemh` receive stimulus for RTL testbenches, built by the same encoder, with a manifest per file. Each file is decoded back by the reference decoder before it is written; `--check` fails on drift; `--lanes 1/2/4` writes other bus widths. See [`../stimulus/README.md`](../stimulus/README.md). |
| `make_captured.py` | Rebuilds `../fixtures/captured/` from a public openCologne-PCIE checkout ([PROVENANCE](../fixtures/captured/PROVENANCE.md)). |

```
python3 decoders/pcie/tools/generate_fixtures.py          # regenerate (about 2 s)
python3 decoders/pcie/tools/generate_fixtures.py --check  # what CI runs
python3 decoders/pcie/tools/capture_check.py              # reference-decoder cross-check
python3 decoders/pcie/tools/export_stimulus.py --check    # testbench stimulus is current
```

Python 3.10+, standard library only, deterministic (payload bytes come from a
seeded LCG; the VCDs carry no `$date`).

## How an expected file is made

1. **Self-check first.** Every run starts by reproducing every known answer
   in protocol-notes (scrambler keys after COM, the ten DLLP CRCs, the LCRC
   vectors including the nullified form, both CRC residues, bit-serial LCRC
   against zlib over 200 inputs, the seventeen 8b/10b codes of §9 at both
   disparities), and checks that no 10-bit code maps to two symbols across
   both RD tables, that every code has disparity 0 or ±2, and that the comma
   occurs only inside K28.1, K28.5 and K28.7. Any failure stops the run.
2. **Encode.** A fixture is a list of units (`Stream` methods: `ts`, `skp`,
   `fts`, `eios`, `eieos`, `idle`, `dllp`, `tlp`, and deliberate errors such
   as `truncated`, `k_in_packet`, `stray`, `gate`, `xz`). Each unit records
   its symbol range and its intent (an `Ack seq=12`, an `MWr32` with
   Length 1). `finish()` scrambles D symbols outside TS1/TS2 when the
   stream is scrambled, and checks that units cover every symbol once.
3. **Lay out and write.** Symbols are packed N per edge; gated and X/Z edges
   are inserted at word boundaries. The VCD writer emits each edge's word
   either on the previous rising edge (zero-delay RTL), `delay` ticks after
   it (testbench with delays), or on the edge itself (`at_edge`).
4. **Prove the layout.** `host_edges()` models the host (one sample per
   change time of a bound signal, unchanged signals read as zeros, the last
   `#time` is not fed) and SPEC §4.1 (rising edge between consecutive
   samples; values from the previous sample for `before_edge`). The run
   asserts that the model captures exactly the planned word at exactly the
   planned time on every edge.
5. **Expect.** Transactions come from the units' intents and the SPEC's
   rules (labels, field order, coalescing, idle runs, sequence tracking,
   auto-scrambling lock, flush order). Times follow SPEC §4.2 over all rising edges.
   Ticks are `floor(start / fs_per_tick)` and `ceil(end / fs_per_tick)`,
   written in the canonical `wcxhost` form, sorted by start, end, label,
   isError, fields.

The scrambler view is used only for assertions: for every packet the
generator computes whether its CRC holds in the `off` and the `on` pipeline,
so it knows which pipeline auto-detection must lock to and that the loser
cannot lock first.

## Serial line fixtures (SPEC §11)

The `serial_*` fixtures bind one 1-bit signal, `{"line": "tb.dut.txp"}`, to
`ferrite.pcie_serial` or `ferrite.pcie_serial_dll`. They reuse the stream
builder and the PIPE/DLL expectation engines; only the layer underneath
changes:

1. **Encode the stream** exactly as for PIPE (1 lane; scrambled or not), with
   a line plan on top (`SerialStream`): `burst(rate, rd, prelock, jitter)`
   starts a burst whose first symbol is the lock COM, `elec_idle(...)` sends
   X, Z or a level held longer than 8 ns (optionally after a partial
   symbol), and the faults are marks on symbols: `code_error` (an EDB the
   transmitter replaces with an invalid code group, so the pipeline intent
   is EDB), `wrong_rd` (encode with the opposite RD, then continue from the
   receiver's RD or keep the transmitter's), `slip`/`garbage` (1-9 bits in
   place of a symbol right before a COM: inserted bits, or the head of a
   symbol whose tail was deleted), plus `dllp_cut`/`tlp_cut` for a code
   error inside a packet body and `os_cut` for an ordered set cut by idle.
2. **Transmit.** `transmit()` 8b/10b-encodes each symbol with running
   disparity (wire order a b c d e i f g h j), lays the bits out at the
   burst's UI (400 000 fs Gen1, 200 000 fs Gen2) and, with `jitter`, moves
   every edge by up to UI/2 - 1 tick while keeping neighbours less than UI/2
   apart so each run still rounds to its bit count. The last symbol is
   always followed by a transition or X, because the run still open at the
   end of the trace is never decoded. `write_serial_vcd()` writes the line
   (inverted when the fixture sets `invert`), optionally with an unbound
   complement and redundant same-value writes.
3. **Prove the layout.** `host_line_samples()` reads the VCD back as the host
   feeds it (one sample per written time, the final `#time` not fed) and the
   run asserts it equals the planned changes. `recover()` applies SPEC
   §11.2-§11.5 to those samples (runs, electrical idle, the per-burst
   `rate=auto` decision, `n = max(1, floor((D + UI/2) / UI))`, bit times by
   `floor(i·D/n)`) and the run asserts it yields exactly the transmitted bits
   at the intended rate (and, where a burst says `decide=`, by the intended
   §11.4 rule). `align()` asserts that the transmitted bits hold no COM
   pattern except where a COM was sent, then applies §11.6 from the COM
   positions the transmitter chose: lock, symbols on the boundary, and
   realign by k.
4. **Expect.** Line-level transactions come from that intent: lock, realign
   (spanning the COM), code errors (the receiver's misaligned group after a
   slip spans its own slot, which overlaps the COM), disparity errors (the RD
   follows §11.7, so a transmitter that keeps its own RD produces a second
   error at the next RD-dependent symbol) and electrical-idle periods. The
   pipeline transactions are the PIPE (`pcie_serial`) or DLL
   (`pcie_serial_dll`) engines' over the same units, timed by the recovered
   bit times; `auto` scrambling selection is the same code.

### Both directions of one link

`serial_link_x1_gen2_{dsp,usp}_10ps` and `serial_dll_link_x1_gen2_{dsp,usp}_10ps`
are one x1 link: a Downstream Port line (`tb.dsp.txp`) and an Upstream Port
line (`tb.usp.txp`) in the same VCD, written by `write_serial_link_vcd()`. Each
of the four fixtures binds one line to one serial decoder; the other line is in
the file and never bound, as when a user decodes each direction of a dump with
its own decoder instances. The four `.vcd` files are the same trace.

The two streams are built side by side and `in_step()` asserts, at each sync
point, that both have sent the same number of symbols at the same rates after
the same idle times, so symbol k starts at the same time on both lines. The
traffic follows the link-training and Ack/Nak sequences of the PCI Express
Base Specification (Polling, Configuration with the Downstream Port proposing
the Link number, InitFC1/InitFC2, Recovery with a speed change to 5.0 GT/s,
Acks covering several TLPs, a Nak and the replay it requests, L0s); the
decoders' expectations come from the same engines as every other serial
fixture. The comments in the builder give each packet's symbol offsets, so
the time from a TLP on one line to an Ack on the other can be read off in
symbol times.

### Link-rule scenarios

The `serial_link_x1_gen1_*` and `serial_link_x1_gen2_rcvrlock_*` fixtures
are two-line links built for a link-rule analysis: the rules of the PCI
Express Base Specification 2.1 that sit above the decoders (TS counts at
each LTSSM exit, the SKP interval, EIEOS at 5.0 GT/s, the FTS count at an
L0s exit, polarity). The decoders do not check these rules; the fixtures
carry the facts such an analysis reads, through the ordinary expectations
of the symbol decoder (`ferrite.pcie_serial`, the only one bound: the DLL
decoder shows no ordered sets). Each fixture is one VCD per side
(`_dsp_`/`_usp_`), the same trace.

Each side is a `Side` in the generator: a `SerialStream`, the state each
unit was sent in, and a SKP scheduler (§4.2.7: the next SKP OS goes
between units, as close to 1400 symbol times after the last one as the
units allow; idle is split for it). Before anything is
written, `link_rule_violations()` applies the rules to what both sides sent,
in one time base (symbol slots; the Upstream Port's symbol k at slot k +
its offset), and the fixture asserts the exact list it expects: empty for
a conformant scenario, the deliberate violations for a negative one. The
rules, with their sections:

| Rule | Section | Fixtures |
|---|---|---|
| At least 1024 TS1 sent, and 8 TS1/TS2 received, before leaving Polling.Active | §4.2.6.2.1 | `training` (1024), `early_exit` (64, both sides) |
| Leave Polling.Configuration, Configuration.Complete and Recovery.RcvrCfg after 8 consecutive TS2 received and 16 TS2 sent after receiving one | §4.2.6.2.2, §4.2.6.3.5, §4.2.6.4.3 | `training` (18 TS2 each, together), `early_exit` (Downstream Port: 9 sent after one received in Configuration.Complete; 5 received and 4 sent in Recovery.RcvrCfg) |
| Leave Configuration.Idle and Recovery.Idle after 8 idle symbols received and 16 sent after receiving one | §4.2.6.3.6, §4.2.6.4.4 | every scenario with those states |
| Leave Recovery.RcvrLock after 8 TS1/TS2 received; at 5.0 GT/s an EIEOS before the first TS1 and after every 32 TS1 | §4.2.6.4.1 | `rcvrlock_eieos` (the Upstream Port 576 symbol times late), `rcvrlock_no_eieos` |
| A SKP OS every 1180 to 1538 symbol times; one that falls due inside a TLP follows its END | §4.2.7 | `skp_interval` (1184, 1300, 1538; 1100 and 1600 broken; one held behind a TLP), every other scenario conformant |
| An L0s exit sends at least the N_FTS the other side advertised, then one SKP OS | §4.2.6.6.1 | `l0s_nfts` (40 and 24), `l0s_short` (20 where 40 was advertised) |
| A swapped pair inverts the TS identifiers (D10.2 to D21.5, D5.2 to D26.5) | §4.2.4.4 | `polarity` |

Readings the scenarios take, chosen so that every common way of counting
gives the same verdict:

1. **Times are symbol slots.** "Received" means the last symbol of the set
   has arrived (no propagation delay on a line); "sent after receiving one"
   counts the TS2s that start after the first received TS2's last symbol.
   With both sides starting their TS2s together, 17 is the least that gives
   16; conformant states send 18.
2. **SKP OSs are transparent** to the counts (a TS run split by a SKP OS is
   still consecutive) and are measured from COM to COM. A conformant
   interval is never within 4 of 1180, so it holds when measured from the
   end of the earlier SKP OS too; the broken ones are 80 below and 62
   above the limits.
3. **EIEOS at 5.0 GT/s.** No SKP OS comes between the 32nd TS1 and its
   EIEOS, or between an EIEOS and the TS1 after it. Recovery.RcvrCfg never
   reaches 32 TS1/TS2 since the last EIEOS, so the fixtures hold whether
   TS2s continue that count or not.
4. **L0s at 2.5 GT/s only**, where the exit is the FTSs and one SKP OS (no
   EIE symbols); N_FTS is the value in the other side's last TS1/TS2.
5. **Polarity.** The Upstream Port's line in `polarity` is the complement
   of what it sends; the decoder runs without `invert`. `inverted_view()`
   gives what that receiver decodes (each 8b/10b sub-block with a single,
   balanced form becomes the value whose form is its complement; every K
   symbol and D0.0 are unchanged), the generator asserts that this view,
   encoded from the opposite running disparity, is the complement of the
   line bit for bit, and the expectations come from the view: each TS is an
   unknown ordered set with `symbol` 0xBA (TS2) or 0xB5 (TS1).

### Both directions of an x4 link (PIPE)

`pipe_x4_link_skew_gen{1,2}_{down,up}_w16_10ps` are both directions of an
x4 link in one VCD, each where lane-to-lane skew exists: at the receiving
port's PIPE interface. `down` is what the Downstream Port sends, as the
Upstream Port's `RxData*`/`RxDataK*` (`tb.usp.*`); `up` is the reverse
(`tb.dsp.*`). Each port has its own `pclk`; 16-bit PIPE at 125 MHz for
2.5 GT/s and 250 MHz for 5.0 GT/s, so a symbol time is 4 ns or 2 ns. The
trace starts in L0 (the link comes from SKP, SPEC §12.5 rule 2) and the
`lanes_aligned` offsets carry the skew: 4 symbols down and 6 up at 2.5 GT/s
(16 ns within, 24 ns beyond the 20 ns a receiver must tolerate, §4.2.4.7),
3 down and 5 up at 5.0 GT/s (6 ns within, 10 ns beyond 8 ns). The decoder's
`max_skew` (8) covers all four, so each direction aligns and decodes.

Readings the serial expectations take where §11 is silent:

1. **`disparity_error`**: the name (`D12.3`) and `symbol` are the 8b/10b
   symbol as received, before descrambling; `code` (in both error types) is
   the ten bits after `invert`, in wire order.
2. **A misaligned group during a slip** is the boundary symbol "decoded
   normally" before the realign; the fixtures choose slips whose group is
   invalid, so it is a code error fed as EDB. A realign does not break the
   pipeline: the dropped k bits are simply never fed.
3. **A lock or realign COM** is never a disparity error, whatever its form
   (one fixture realigns on a COM sent with the opposite RD); a COM on the
   boundary is checked like any symbol (`Disparity error K28.5`).
4. **Electrical idle**: a run of exactly 8 ns is bits; a run of exactly
   300 ps does not decide Gen2. "Some run converted before it" means any bit
   run earlier in the trace, pre-lock bits included. An idle still open at
   the end spans to the last sample fed, so the fixtures end such a trace
   with X then Z. The break is gating's: a stray run ends, a SKP OS with at
   least one SKP is complete, any other ordered set is `unknown_os` with its
   last symbol.
5. **Code error inside a TLP**: cut at a valid framing length, so the DLL
   decoder reports `tlp_edb` (`bytes` = body - 6); the order of the length
   check and the EDB rule for TLPs is not specified, so it is not exercised.
   Inside a DLLP, `dllp_edb` wins over length (§10.8 item 7).
6. **Still avoided**: a coalesced ordered-set run or an idle run on both
   sides of an electrical idle (asserted), a line-level error between two
   coalescable ordered sets or inside a `show_idle` idle run, a code error inside a TS,
   a slip whose misaligned group is a valid code, a trace ending in a held
   level after X, and `auto` scrambling that never locks (the order of
   line-level transactions in the undetermined buffer is not modelled; the
   generator refuses it).

DLLP runs (SPEC §8.3) are modelled across breaks: the DLL engine ends a
stretch of coalescing DLLPs at every break the stream lays out (gating, X/Z,
electrical idle, and on a multi-lane link a loss of alignment), so
`serial_dll_coalesce_10ps` sends the same DLLP on both sides of an electrical
idle, and a disparity error inside a run.

## Multi-lane fixtures (SPEC §12)

The `pipe_x*`/`dll_x*` fixtures come from `pcie_multilane_lib.py`. `Link` is
the transmitter: a packet layer (an x1 `Stream`) striped over the logical
lanes, a copy of every ordered set per lane (own Link#/Lane#, SKP count,
N_FTS), one scrambler per lane, skew, dropped or corrupted symbols, lane
gaps, common breaks and dead lanes. `Layout` puts each lane on its own bus
(`TxData`, `TxDataK`, `TxData1`, ... bound as `data`, `datak`, `data1`, ...)
and cuts it into §12.3 items from what was sent. `LaneModel` applies
§12.4-§12.13; what it feeds the pipeline maps back to the transmitter's
units, and the x1 engines apply with the §12.9 lists and §12.10 framing on
top. The reference decoder has no §12 lane layer, so `capture_check.py`
skips these.

## 8.0 GT/s fixtures (SPEC §13)

The `*_gen3_*` fixtures come from `pcie_gen3_lib.py`. `G3Link` is the
transmitter: one scrambler per logical lane (protocol-notes §10.3), ordered
set blocks built from their fields (`os("ts1", ec=1, c7=24, c8=8)`, per-lane
overrides for a lane that sends something else), and a data stream
(`Stream3`) of IDL, SDP/DLLP, STP/TLP (nullified ones with EDB) and EDS,
striped over the lanes and padded with IDL into whole data blocks. Faults
are planted as stream units that carry the framing error they must cause
(`bad_token`, `bad_sdp`, `bad_stp_crc`, `short_stp`, `edb_alone`,
`tlp_bad_edb`, `eds_early`, `tlp_cut`) or as layout events (`gap`, `drop`,
`garbage`, `short`). A fixture may start with an x1 8b/10b `Stream` and end
with another, at Rate 0 around the 8.0 GT/s period, or start with a
multi-lane 8b/10b `pcie_multilane_lib.Link` whose trained link (its logical
order, `G3Build.order`) the 8.0 GT/s lanes then follow (§13.7): logical lane
L, with scrambler seed L, leaves on physical lane `order[L]`.

`layout_lanes()` puts each lane's blocks on its own PIPE signals (startblock
on a block's first edge, syncheader with it, a datavalid gap after every k
blocks, leading idle edges for skew); `write_vcd3()` writes them zero-delay
and `check_host()` asserts the host model reads back exactly that layout.
`Expect3` applies §13 to what was laid out: block assembly per lane (§13.3),
rounds and alignment (§13.7), the stream states (§13.8) over the units, the
framing errors and runs; labels and fields come from the units' intents.
Lanes are logical inside `Expect3`; lane numbers in labels and fields, and
the §12.9 lists, are physical (§12.12). The 8b/10b parts use the ordinary
engines (a multi-lane one `pcie_multilane_lib.expected`, which empties the
lane layer at its end as §13.2 step 1 says), and the auto-scrambling notice
at the rate change spans the `Rate 8.0 GT/s` transaction (§13.2).

Scenarios: Gen1 training and Recovery to 8.0 GT/s through the equalization
phases and back (`pipe_gen3_x1_training`), the DLL decoder with InitFC
triplets, DLLP runs across a SKP and the TLP checks (`dll_gen3_x1`), every
framing error and the no-stream runs (`pipe_gen3_framing_x1`), a trace that
starts in L0 and syncs from a SKP with rxvalid and X/Z breaks
(`pipe_gen3_midstream_x1`), the auto-scrambling lock at the rate change
(`pipe_gen3_auto_lock_x1`), x4 with per-lane signals and skew and a short SKP
on one lane (`pipe_gen3_x4_skew`), x8 with a lane mismatch and a lost block
(`pipe_gen3_x8_loss`), x2 at 64 bits without coalescing
(`pipe_gen3_x2_nocoalesce`), and x4 trained reversed at 2.5 GT/s then
carried into 8.0 GT/s, where the descramblers must seed by logical lane
(`pipe_gen3_x4_reversed`). The reference decoder reads back the x1 ones and
the multi-lane ones with `line_rate=gen3` (`capture_check.py`); it has no
§12 lane layer, so it skips a multi-lane fixture with 8b/10b edges.

## SPEC readings the expectations depend on

SPEC.md §10 settles the questions the first comparison raised: the exact
`error` sentences and their position (last field, one joined sentence for a
TLP with several problems), K symbols inside and outside packets
(`k_in_packet` drops the packet, `invalid_k` inside a packet, `unexpected_k`,
`dllp_edb`), ordered-set scrambler bypass (EIEOS symbol 15 included), `×N`
only when N > 1, the `Scrambling: off (training sets)` notice, times across
gated and X/Z edges, and the flush order. The generator follows §10; the
fixtures under "cases settled by SPEC §10" in `generate_fixtures.py` exercise
each of them.

Readings still taken by the generator where §10 is silent:

1. **`dllp_edb` in the PIPE decoder.** §10.2 is in the shared framing rules,
   so the PIPE decoder also reports `DLLP ended by EDB` (and no
   `DLLP frame`) for a DLLP ended by EDB.
2. **A TLP cannot have LCRC and sequence problems together**: §8.2 tracks
   sequence numbers only for good-LCRC TLPs. The multi-problem fixtures use
   LCRC + length and length + sequence (and length + replay).
3. **Unknown ordered sets.** A TS-shaped set with symbol 6 neither 0x4A nor
   0x45 spans COM through symbol 15. A set broken by a misfit D symbol spans
   COM through the misfit; fixtures use only 0x00 misfits in unscrambled
   streams, so whether the misfit is re-processed or descrambled never shows.
4. **The Disable Scrambling notice** spans the first TS ordered set that
   carried the bit (16 symbols), not the coalesced run it belongs to.
5. **Still avoided:** a reserved DLLP with a CRC mismatch (two sentences,
   join not specified for DLLPs), an incomplete ordered set at end of trace
   (§10.6 gives no `symbol` for it), invalid K and gating changes on
   scrambled streams, rxstatus changing on a gated edge, two gating signals
   on one edge.

## Adding a fixture

Add a builder function decorated with `@fixture(...)` in
`generate_fixtures.py`, with a one-line comment saying what it proves, run
the generator, and review the new `.expected.json` line by line against the
SPEC before committing (testing standard §2). Then run `capture_check.py`;
a disagreement with the reference decoder means one of the two has a bug.
