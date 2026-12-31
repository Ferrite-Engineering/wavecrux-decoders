# Stream `pcie.tlp`, version 1

The Transaction Layer Packets a PCI Express link carries, as the Data Link
Layer delivers them: one record per TLP, in the typed record streams of the
WaveCrux decoder plugin ABI 1.4 (`include/wavecrux_decoder.h`, "streams").
This document is normative for producers and readers.

Producers in this repository: the Data Link Layer decoders of `decoders/pcie`
(`ferrite.pcie_dll_w8`, `_w16`, `_w32`, `_w64` and `ferrite.pcie_serial_dll`),
output `tlp` (`decoders/pcie/SPEC.md` §14). A reader binds one input to that
output of one decoder row; a decoder that pairs requests with completions
declares a second, optional input for the opposite direction (another row of
the same decoder bound to the other lanes).

## Fields

In this order:

| Field | Type | Meaning |
|---|---|---|
| `bytes` | bytes | The TLP as transmitted above the Data Link Layer: header, data payload and ECRC when TD is set. Byte 0 is the first header byte on the wire (Fmt and Type). No sequence number, no LCRC |
| `seq` | u64 | The sequence number, 0 to 4095 |
| `lcrc_ok` | bool | The LCRC equals the CRC of the sequence number and the TLP |
| `nullified` | bool | The TLP ended with EDB instead of END |
| `replay` | bool | A retransmission: the sequence number is one already seen (at most 2048 behind the next expected one), with a good LCRC |
| `truncated` | bool | The TLP was cut off before its end, or was longer than the longest TLP |

No field is optional and none has a unit.

## The error flag

`WC_RECORD_ERROR` is set when `lcrc_ok` is false, or `nullified` or
`truncated` is true: the receiver discards such a TLP. A reader:

- does not pair, count or decode an errored record as a delivered TLP (it
  may show it, flagged);
- treats a record with `replay` set as a duplicate of the earlier record with
  the same `seq`, not as a new request or completion.

A correctly nullified TLP carries the inverse of its LCRC, so it has
`nullified` true and `lcrc_ok` false.

## Which TLPs become records

- Every TLP whose body (between STP and END or EDB, at 8.0 GT/s the length
  its token gives) holds a sequence number, at least a 3-DW header and an
  LCRC, a multiple of 4 bytes between them.
- A TLP cut off by STP, SDP, COM, gating, a rate change, a framing error or
  the end of the trace: `truncated` true, `bytes` what arrived after the
  sequence number (no LCRC is stripped, since none was received), `seq` from
  the bytes received (a missing byte reads as 0), `lcrc_ok` false.
- A TLP longer than the longest TLP, 4116 bytes (a 4-DW header, 1024 DW of
  data and an ECRC): `bytes` holds its first 4116 and `truncated` is true.
- A body too short or of the wrong length to hold a TLP (the producer's
  `tlp_length` error) is no record: it carries no TLP to read. Nor is a DLLP.

## Times

A record's `start_fs` and `end_fs` are the TLP's on the wire, from its STP to
its END (or the last symbol received): the same times as the producer's TLP
transaction, in femtoseconds, never rounded between decoders.

## Versioning

A later release may add fields under version 1; a reader names only the
fields it reads. Removing a field, changing a type or making a field optional
is version 2.
