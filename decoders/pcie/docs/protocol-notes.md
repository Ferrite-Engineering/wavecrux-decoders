# PCIe protocol notes (Gen1/Gen2, 8b/10b; Gen3, 128b/130b in §10)

The protocol facts both the decoders and the fixture generator rely on, with
known-answer vectors. Every CRC and scrambler vector here was verified by
three independent implementations: a bit-serial reference written from the
specification, a table-free reflected C version, and the parallel XOR
equations in openCologne-PCIE's DLL RTL (hard-coded InitFC CRCs and the live
LCRCs of five TLPs in its testbench). Source paths in parentheses refer to the
openCologne-PCIE and openPCIE repositories and to the pcieVHost model they
vendor; they are citations, not dependencies.

## 1. K-codes (byte = (y << 5) | x for Kx.y; computed and checked against pcieVHost `pci_express.h:36-48`)

| Name | Code | Byte | Use |
|---|---|---|---|
| COM | K28.5 | 0xBC | starts every ordered set; resets the scrambler |
| STP | K27.7 | 0xFB | start of TLP |
| SDP | K28.2 | 0x5C | start of DLLP |
| END | K29.7 | 0xFD | end of a good TLP/DLLP |
| EDB | K30.7 | 0xFE | end of a nullified TLP. A PIPE PHY also substitutes 0xFE for an 8b/10b decode error. |
| PAD | K23.7 | 0xF7 | link/lane number "not assigned" in TS1/TS2; framing pad on wide links |
| SKP | K28.0 | 0x1C | SKP OS; never advances the LFSR |
| FTS | K28.1 | 0x3C | FTS OS |
| IDL | K28.3 | 0x7C | EIOS |
| EIE | K28.7 | 0xFC | EIEOS (5.0 GT/s) |
| reserved | K28.4 0x9C, K28.6 0xDC | | flag as an error |
| TS1 identifier | D10.2 | 0x4A | inverted 0xB5 means RX polarity inversion |
| TS2 identifier | D5.2 | 0x45 | inverted 0xBA |

## 2. Ordered sets (8b/10b, per lane)

| OS | Length | Symbols |
|---|---|---|
| TS1 | 16 | 0 COM; 1 Link# (0-255 or PAD); 2 Lane# (0-31 or PAD); 3 N_FTS (0-255); 4 Data Rate Identifier; 5 Training Control; 6-15 0x4A |
| TS2 | 16 | the same, with 6-15 = 0x45 |
| SKP OS | 4 sent (receiver sees 2-6) | COM + 3 SKP. An elastic buffer adds or removes whole SKPs (RxStatus 001/010). The transmit interval is 1180-1538 symbol times. |
| FTS OS | 4 | COM + 3 FTS (N_FTS of them leaving L0s) |
| EIOS | 4 | COM + 3 IDL. A receiver may accept COM + 2 of 3 IDL. |
| EIEOS | 16 | COM + 14 EIE + D10.2 (Gen2 only, before TS1 sequences at 5 GT/s) |
| Compliance | 4, repeating | K28.5, D21.5, K28.5, D10.2. Not scrambled. |
| Logical Idle | n | D0.0 (0x00) data symbols, scrambled, between packets |

**Data Rate Identifier** (symbol 4): bit 0 reserved; bit 1 = 2.5 GT/s
supported (always 1); bit 2 = 5.0 GT/s supported; bits 5:3 reserved (bit 3 =
8 GT/s in 3.0+); bit 6 = Autonomous Change (US port) / Selectable
De-emphasis; bit 7 = speed_change. So Gen1-only = 0x02 and Gen2-capable =
0x06 (`pci_express.h:60-61`).
**Training Control** (symbol 5): bit 0 Hot Reset, bit 1 Disable Link, bit 2
Loopback, bit 3 Disable Scrambling, bit 4 Compliance Receive (2.0+), bits 7:5
reserved (`pci_express.h:63-67`).
A Gen3-capable device may put equalisation info in TS1/TS2 symbols 6-9 at
Gen1/2 rates. Decode it as "not 4A/45" plus a warning, not as a framing
error.

**Recognising TS1 vs TS2**: after COM, if the next symbol is PAD or data,
it is a TS; symbol 6 then classifies it. The other OSs are recognised by
`COM` followed by a K symbol: SKP, FTS, IDL or EIE.

## 3. Gen1/2 scrambler

- Polynomial G(x) = x^16 + x^5 + x^4 + x^3 + 1, Galois form (taps mask
  0x0039 on a left-shifting 16-bit register). **Seed 0xFFFF**.
- **COM resets the LFSR.** The symbol after COM uses the freshly seeded
  state, so its key is 0xFF.
- The LFSR advances 8 bits for **every symbol except SKP**: data, other K
  symbols, and TS symbols all advance it.
- **K symbols are never scrambled.** **TS1/TS2 data symbols (1-15) are not
  scrambled, but they do advance the LFSR.** The compliance pattern is not
  scrambled. Everything else that is D, including logical idle and packet
  bytes, is XORed with the key.
- Key bit 0 (the first transmitted bit) is the LFSR MSB before each shift.
  Equivalently, in pcieVHost's byte-parallel form, `key = bitrev8(lfsr[15:8])`
  (`pcievhost/src/codec.c:166-181,198`).
- Multi-lane: one LFSR per lane, all identical. Out of scope.
- Disabled when TS Training Control bit 3 is set. Simulation models do not
  always set it when they run unscrambled (pcieVHost never does), which is
  why the decoders can detect the mode from CRC results instead.

**Known answer** (keys for the first 32 symbols after a COM, i.e. what 32
scrambled 0x00 idles look like on the wire). Computed by a bit-serial
reference written from the rules above and cross-checked over 20,000 random
symbols, with COM and SKP mixed in, against a re-expression of pcieVHost's
byte-parallel update (0 mismatches). The fixture generator
(`../tools/`) reproduces these keys as its first self-check:

```
FF 17 C0 14 B2 E7 02 82 72 6E 28 A6 BE 6D BF 8D
BE 40 A7 E6 2C D3 E2 B2 07 02 77 2A CD 34 BE E0
```

## 4. Packet framing

| Packet | Wire symbols | Minimum |
|---|---|---|
| TLP | STP, `{0000b, seq[11:8]}`, `seq[7:0]`, TLP bytes (3 or 4 DW header + payload + optional ECRC DW), LCRC x4, END | 20 symbols (3-DW header, no data) |
| Nullified TLP | same, but the **LCRC is bitwise inverted** and the packet ends with **EDB** | |
| DLLP | SDP, 4 DLLP bytes, CRC x2, END | exactly 8 symbols |

- The sequence number is 12 bits, modulo 4096. The 4 reserved bits must be 0
  and are included in the LCRC.
- On x1 there is no alignment rule. STP or SDP may follow END in the very
  next symbol, and packets may start at any byte of a multi-byte PIPE word.
  The fixture packs DLLPs back to back.
- The TLP byte count between seq and LCRC must be a multiple of 4. The
  header Length field gives the payload DWs. TD (byte 2 bit 7) means a
  4-byte ECRC precedes the LCRC.
- ECRC (out of scope, but note it if the decoder ever checks it): same CRC-32
  over the TLP header and data, with variant bits forced to 1 (Type bit 0 and
  EP); pcieVHost `CalcEcrc` (`pcie_utils.c:1238-1263`).

## 5. DLLP types and fields (Gen1/2; no scaled flow control)

| Byte 0 | Type | Bytes 1-3 |
|---|---|---|
| `0000 0000` | Ack | b1 reserved; b2[3:0] = AckNak_Seq_Num[11:8]; b3 = seq[7:0] |
| `0001 0000` | Nak | same. Nak carries the last good seq (NEXT_RCV_SEQ - 1). |
| `0010 0000` | PM_Enter_L1 | reserved |
| `0010 0001` | PM_Enter_L23 | reserved |
| `0010 0011` | PM_Active_State_Request_L1 | reserved |
| `0010 0100` | PM_Request_Ack | reserved |
| `0011 0000` | Vendor-specific | vendor defined |
| `0100 0vvv` | InitFC1-P | FC layout below |
| `0101 0vvv` | InitFC1-NP | |
| `0110 0vvv` | InitFC1-Cpl | |
| `1100 0vvv` | InitFC2-P | |
| `1101 0vvv` | InitFC2-NP | |
| `1110 0vvv` | InitFC2-Cpl | |
| `1000 0vvv` | UpdateFC-P | |
| `1001 0vvv` | UpdateFC-NP | |
| `1010 0vvv` | UpdateFC-Cpl | |
| anything else | reserved for Gen1/2 (later specs: 0x01 MR_Init, 0x02 Data_Link_Feature, 0x31 NOP, 0x22 which pcieVHost calls PM_REQ_L0S at `pci_express.h:105`) | flag as reserved |

FC layout: b0 = `type[7:4] | 0 | VC[2:0]`; b1 = `rsvd[7:6] | HdrFC[7:2]`;
b2 = `HdrFC[1:0] | rsvd[5:4] | DataFC[11:8]`; b3 = `DataFC[7:0]`. HdrFC is 8
bits and DataFC 12 bits; a value of 0 in InitFC means infinite credits. This
matches `send_DLLP.v:135-139` and `4.dll/README.md:102-121`. InitFC1 and
InitFC2 sets are resent at least every 34 us until their exit condition
(README:80-87).

## 6. DLLP CRC-16 (exact)

- Polynomial **0x100B** (x^16 + x^12 + x^3 + x + 1). **Init 0xFFFF.**
- It covers the 4 DLLP bytes in wire order (type first). Each byte is fed
  **bit 0 first** into an MSB-first register: `fb = C[15] ^ d; C <<= 1; if
  fb: C ^= 0x100B`.
- Wire output: CRC byte 1 (symbol after the 4 bytes) = `bitrev8(~C[15:8])`,
  CRC byte 2 = `bitrev8(~C[7:0])`. Sources: pcieVHost `CalcDllpCrc`
  (`pcie_utils.c:1214-1228`), openCologne `crc_gen.v:44-53`.
- **The same thing in reflected form, which is how a C decoder should write
  it:** poly 0xD008, init 0xFFFF, LSB-first, xorout 0xFFFF; the result's
  **low byte goes first on the wire**.
- Receiver check: run the reflected CRC over all 6 bytes and expect the
  constant residue **0xAA90** (verified for Ack, Nak and InitFC2-Cpl).

| DLLP (wire bytes) | CRC on wire | Source |
|---|---|---|
| 40 08 03 F0 (InitFC1-P VC0 Hdr 32 Data 1008) | **35 BC** | RTL `send_DLLP.v:142` |
| 50 08 00 01 (InitFC1-NP Hdr 32 Data 1) | **B1 F6** | RTL `:143` |
| 60 00 00 00 (InitFC1-Cpl 0/0) | **D8 92** | RTL `:144` |
| C0 08 03 F0 (InitFC2-P) | **4F C3** | RTL `:146` |
| D0 08 00 01 (InitFC2-NP) | **CB 89** | RTL `:147` |
| E0 00 00 00 (InitFC2-Cpl) | **A2 ED** | RTL `:148` |
| 00 00 00 00 (Ack seq 0) | **B3 62** | computed |
| 00 00 0F FF (Ack seq 4095) | **25 A8** | computed |
| 10 00 00 05 (Nak seq 5) | **7D 70** | computed |
| 80 02 80 C8 (UpdateFC-P Hdr 10 Data 200) | **EC F8** | computed; also seen in the captured openCologne fixture |

## 7. TLP LCRC-32 (exact)

- Polynomial **0x04C11DB7**, **init 0xFFFFFFFF**. It covers the **2
  sequence-number bytes** (`{0000, seq[11:8]}`, `seq[7:0]`) and then every
  TLP byte. STP is excluded. Bits are fed bit 0 first. Wire bytes, in order:
  `bitrev8(~C[31:24]), bitrev8(~C[23:16]), bitrev8(~C[15:8]), bitrev8(~C[7:0])`
  (`pcie_utils.c:1273-1290`, `retry_buffer.v:106-126`).
- **This is bit-for-bit IEEE 802.3 CRC-32** (zlib `crc32`: reflected
  0xEDB88320, init and xorout 0xFFFFFFFF), **sent least-significant byte
  first**. Verified against `zlib.crc32` on three inputs, including
  "123456789" giving CBF43926 on the wire as 26 39 F4 CB.
- Good-TLP residue: CRC-32 over seq + TLP + the 4 received LCRC bytes is
  **0x2144DF1C** (that is, ~0xDEBB20E3).
- **Nullified**: the LCRC bytes are the bitwise NOT of the correct ones, and
  the packet ends with EDB.

| Input (seq bytes + TLP) | LCRC on wire |
|---|---|
| ASCII "123456789" (CRC catalogue check) | 26 39 F4 CB |
| `00 00` + MRd32 `00 00 00 01 01 00 00 0F 00 00 10 00` (seq 0, 1 DW, ReqID 0100, tag 0, addr 0x1000) | **9A E8 F8 C2** (nullified: 65 17 07 3D + EDB) |
| the five TLPs in the captured openCologne fixture (`../fixtures/captured/`) | all verify |

**How this was verified.** Three independent implementations agree on every
vector in this section:

1. a bit-serial reference written from the rules above;
2. a table-free reflected C implementation;
3. the parallel XOR equations in openCologne-PCIE's DLL RTL, both its
   hard-coded InitFC CRCs and the live LCRCs of the five TLPs its testbench
   produces.

pcieVHost's CRC code (`pcicrc32.c`) uses the same algorithm as (1), and the
TLP LCRC equals `zlib.crc32` on every input tried, including the catalogue
check string. The fixture generator in `../tools/` recomputes all of them
before it writes a fixture, and the decoders' unit tests assert them.

Pitfalls this rules out: feeding bytes MSB first, forgetting the final
inversion, putting CRC[7:0] first for the DLLP, excluding the seq bytes from
the LCRC, and including STP/SDP in either CRC.

## 8. Lanes

A link of w lanes (x1, x2, x4, x8, x12, x16 or x32) stripes packet symbols
round-robin: symbol i of the byte stream goes to logical lane i mod w
(PCIe Base 2.1 §4.2.2). Each lane carries its own copy of every ordered
set, sent on all lanes at the same time, and its own scrambler, reset by its
own COM. Facts the decoders rely on (SPEC.md §12):

- **Start lane.** x1, x2, x4: STP and SDP on logical lane 0. x8 and wider:
  on a lane 4k. Every packet is a multiple of 4 symbols, so on x2/x4 END or
  EDB falls on lane w-1.
- **PAD fill** (x8+): when a packet ends before lane w-1 and nothing starts
  after it in that symbol time, the rest of the row is PAD.
- **Logical idle** and ordered sets are sent on all lanes; an ordered set
  always starts a new row.
- **Skew.** A receiver deskews up to 20 ns at 2.5 GT/s (5 symbols) and 8 ns
  at 5.0 GT/s (4 symbols), using the ordered sets.
- **SKP.** Elastic buffers add or remove SKP symbols per lane, so SKP
  ordered sets may differ in length between lanes.
- **Training.** Link# and Lane# are assigned in Configuration; lanes outside
  the link carry PAD or go to electrical idle. A link can train narrower
  than its port, and Lane# can be reversed.

## 9. 8b/10b on the serial line (for the serial decoders)

**Bit order.** A byte is `HGFEDCBA` (A = bit 0). The 5b/6b sub-block
encodes `EDCBA` (x = byte & 0x1F) into `abcdei`; the 3b/4b sub-block
encodes `HGF` (y = byte >> 5) into `fghj`. The ten bits go on the wire in
the order `a b c d e i f g h j`. Every code below is written in wire order,
first bit on the left. A symbol is named Dx.y or Kx.y.

**Running disparity (RD).** Each sub-block is chosen by the RD in force
when it starts: the 6-bit sub-block by the RD before the symbol, the 4-bit
sub-block by the RD after the 6-bit one. A sub-block with more ones than
zeros (or more zeros than ones) flips the RD; a balanced one keeps it,
including the two balanced-but-paired forms `111000`/`000111` (D.7) and
`1100`/`0011` (D.x.3, K.x.3).

**5b/6b** (RD- form / RD+ form; one entry = both):

| x | code | x | code | x | code | x | code |
|---|---|---|---|---|---|---|---|
| 0 | 100111 / 011000 | 8 | 111001 / 000110 | 16 | 011011 / 100100 | 24 | 110011 / 001100 |
| 1 | 011101 / 100010 | 9 | 100101 | 17 | 100011 | 25 | 100110 |
| 2 | 101101 / 010010 | 10 | 010101 | 18 | 010011 | 26 | 010110 |
| 3 | 110001 | 11 | 110100 | 19 | 110010 | 27 | 110110 / 001001 |
| 4 | 110101 / 001010 | 12 | 001101 | 20 | 001011 | 28 | 001110 |
| 5 | 101001 | 13 | 101100 | 21 | 101010 | 29 | 101110 / 010001 |
| 6 | 011001 | 14 | 011100 | 22 | 011010 | 30 | 011110 / 100001 |
| 7 | 111000 / 000111 | 15 | 010111 / 101000 | 23 | 111010 / 000101 | 31 | 101011 / 010100 |

K28 uses `001111 / 110000`. K23, K27, K29 and K30 use the 6-bit codes of
D23, D27, D29 and D30.

**3b/4b** (RD- form / RD+ form, by the RD after the 6-bit sub-block):

| y | D.x.y | K.x.y |
|---|---|---|
| 0 | 1011 / 0100 | 1011 / 0100 |
| 1 | 1001 | 0110 / 1001 |
| 2 | 0101 | 1010 / 0101 |
| 3 | 1100 / 0011 | 1100 / 0011 |
| 4 | 1101 / 0010 | 1101 / 0010 |
| 5 | 1010 | 0101 / 1010 |
| 6 | 0110 | 1001 / 0110 |
| 7 | 1110 / 0001 (primary), 0111 / 1000 (alternate) | 0111 / 1000 |

D.x.7 uses the alternate form when the RD after the 6-bit sub-block is
negative and x is 17, 18 or 20, or when it is positive and x is 11, 13 or
14; otherwise the primary form. This keeps a run of five equal bits out of
data.

The twelve valid K symbols are K28.0-K28.7, K23.7, K27.7, K29.7 and K30.7.
PCIe uses ten of them (section 1); K28.4 and K28.6 decode, and are then
invalid K symbols to PCIe.

**Known answers** (symbol, RD before, code, RD after). Computed from the
tables above and checked against pcieVHost's encoder
(`pcievhost/src/codec.c`, `Encode()`) for all 268 symbols at both
disparities:

| Symbol | RD- → code | RD+ → code |
|---|---|---|
| K28.5 COM | 0011111010 → + | 1100000101 → - |
| K28.0 SKP | 0011110100 → - | 1100001011 → + |
| K28.1 FTS | 0011111001 → + | 1100000110 → - |
| K28.2 SDP | 0011110101 → + | 1100001010 → - |
| K28.3 IDL | 0011110011 → + | 1100001100 → - |
| K28.7 EIE | 0011111000 → - | 1100000111 → + |
| K23.7 PAD | 1110101000 → - | 0001010111 → + |
| K27.7 STP | 1101101000 → - | 0010010111 → + |
| K29.7 END | 1011101000 → - | 0100010111 → + |
| K30.7 EDB | 0111101000 → - | 1000010111 → + |
| D0.0 | 1001110100 → - | 0110001011 → + |
| D10.2 TS1 id | 0101010101 → - | 0101010101 → + |
| D5.2 TS2 id | 1010010101 → - | 1010010101 → + |
| D21.5 | 1010101010 → - | 1010101010 → + |
| D7.7 | 1110001110 → + | 0001110001 → - |
| D17.7 | 1000110111 → + | 1000110001 → - |
| D11.7 | 1101001110 → + | 1101001000 → - |

**The comma.** `0011111` and `1100000` occur in valid 8b/10b only inside
K28.1, K28.5 and K28.7 (and across a K28.7 followed by certain symbols), so
a receiver aligns symbol boundaries on them. PCIe receivers align on COM
(K28.5); its two forms are the first two rows above. The exception is real:
K28.7 for RD- followed by D20.y forms the full COM pattern `1100000101`
across the boundary, which would realign a receiver wrongly. PCIe never
sends that pair (EIE is followed only by EIE or D10.2 in an EIEOS).

**Polarity.** An inverted differential pair delivers every bit inverted.
COM inverts into COM of the other disparity, so alignment still works, but
data does not: D10.2 inverts to D21.5, which is how a receiver notices
(TS1 identifier 0x4A arriving as 0xB5).

**Line rates.** 2.5 GT/s (Gen1): one bit every 400 ps. 5.0 GT/s (Gen2):
200 ps. A waveform needs a timescale of 100 ps or finer for Gen2 bits to
land on whole ticks; 1 ps or 10 ps is normal for SerDes models.

## 10. 8.0 GT/s (Gen3, 128b/130b) at the PIPE interface

Sources: the PCI Express Base Specification 3.0 (§4.2.2, Physical Layer
128b/130b encoding) and the PHY Interface for PCI Express (PIPE)
specification 3.0 and 4.x, which Intel publishes openly. Facts that a
public, Apache-2.0 Gen3 implementation also exercises against real
hardware are marked **(hw)**: the soft-pcie-root project on GitHub, whose
Gen3 x1 to x4 root port enumerates and runs an NVMe drive at
8.0 GT/s (`experiments/gen3/`: `gen3_scrambler.sv`, `gen3_stp.sv`,
`gen3_training_tx.sv`, `gen3_recovery_tx.sv`, `gen3_tx_schedule.sv`,
`gen3_stream_buffered_rx.sv`). They are citations, not dependencies; no
code is taken from them. Readings no public source settles are marked
**(reading)** and are listed in SPEC.md §13 as out of scope or as not
checked.

### 10.1 PIPE signals (PIPE 3.0 and 4.x)

| Signal | Width | Meaning |
|---|---|---|
| Rate | 2 | 0 = 2.5, 1 = 5.0, 2 = 8.0 GT/s; PIPE 4.x adds 3 = 16.0 GT/s |
| TxStartBlock / RxStartBlock | 1 per lane | Only at 8.0 GT/s and above: set on the clock that carries the first byte of a 130-bit block. A block always starts on byte lane 0 of the data bus. |
| TxSyncHeader / RxSyncHeader | 2 per lane | The block's sync header, valid with StartBlock. Bit 0 is transmitted first. |
| TxDataValid / RxDataValid | 1 per lane | 0: ignore the data bus on this clock. The 2 sync header bits of each block are carried outside the data bus, so the parallel clock runs slightly faster than the data; the MAC (Tx) and PHY (Rx) skip one clock every 4 blocks at 8-bit width, every 8 at 16-bit, every 16 at 32-bit. |
| TxDataK / RxDataK | 1 per byte | Not used at 8.0 GT/s (no K symbols in 128b/130b). |
| RxValid | 1 per lane | At 8.0 GT/s: block alignment acquired. |

The 8b/10b signals (Rate 0 and 1) are unchanged: a PHY may keep
StartBlock, SyncHeader and DataValid static there. A MAC scrambles and
descrambles at 8.0 GT/s, so TxData and RxData are scrambled.

### 10.2 Blocks

A block is a 2-bit sync header and 16 symbols (130 bits), on each lane at
once. Sync header `10` (bit 0 = 0, bit 1 = 1; PIPE value 2) is a **data
block**, `01` (PIPE value 1) an **ordered set block**; `00` and `11` are
invalid **(hw: data 2'b10, ordered sets 2'b01)**. A SKP ordered set block
is the only block of another length: 8 to 24 symbols as received (16 as
sent), since an elastic buffer adds or removes 4 SKP symbols at a time.

On a link of w lanes the data stream is striped symbol by symbol: stream
symbol i goes to logical lane i mod w, as symbol i div w of that lane's
current data block. A data block of the link carries 16·w stream symbols.

### 10.3 Scrambler

- G(x) = x^23 + x^21 + x^16 + x^8 + x^5 + x^2 + 1, Galois form: a 23-bit
  register shifted left; when the bit shifted out of bit 22 is 1 the
  register is XORed with 0x210125 (bits 21, 16, 8, 5, 2, 0). Key bit i of a
  symbol is bit 22 before the i-th shift; byte bit 0 is transmitted first
  **(hw)**.
- One LFSR per lane, seeded by the lane's (logical) Lane number mod 8; lanes
  8 to 15 repeat lanes 0 to 7 **(hw for lanes 0 to 3; all eight in the
  pcie5_phy project on GitHub, `rtl/TX .v`)**:

  | Lane | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
  |---|---|---|---|---|---|---|---|---|
  | Seed | 1DBFBC | 0607BB | 1EC760 | 18C0DB | 010F12 | 19CFC9 | 0277CE | 1BB807 |

- The LFSR advances for every symbol of every block except the symbols of a
  SKP ordered set; sync header bits never advance it.
- Data block symbols are all scrambled. TS1/TS2: symbol 0 is not scrambled,
  symbols 1 to 13 are, symbols 14 and 15 are scrambled unless the
  transmitter uses them for DC balance (then they are sent unscrambled as
  0x20 or 0xDF, and 0x08 or 0xF7) **(hw)**. All other ordered sets are not
  scrambled.
- The LFSR is reset to the seed after the last symbol of an EIEOS **(hw)**.

**Known answer**: the first scrambling byte of lane 0 from its seed is 0x6C,
the first entry of the specification's appendix table of LFSR states and
masks (state 1DBFBC, mask 6C; soft-pcie-root's `check_scrambler.py` tests
its RTL against that table). The first 16 keys per seed, from the
bit-serial reference above (reproduced by the generator's self-check and by
`tests/unit_scrambler.c` with a second implementation):

```
lane 0  6C BD 94 98 53 C6 D8 CE 50 6A 75 C1 04 4F C3 07   then state 425060
lane 1  F0 57 4C 91 4C A1 AC 56 02 4F 43 92 5D 3E 0C 81   then state 1B63A5
lane 2  8C 71 BC 91 EF 2F B4 32 D5 0E FE 30 6D FC 15 26   then state 786174
lane 3  7C 26 F0 00 A3 8E 18 64 D7 41 BD A2 30 C2 19 A7   then state 6302D1
lane 4  40 6D 0F FC AC EC 65 24 CC B8 86 55 CD 62 9F E8   then state 0C28AB
lane 5  3C 4B FF FC 0F 62 7D 40 1B F9 3B F7 FD A0 86 4F   then state 6F2A7A
lane 6  A0 A1 27 F5 10 05 09 D8 49 DC 0D A4 A4 D1 49 C9   then state 3619BF
lane 7  9C EA D8 09 1F 67 74 98 52 25 36 53 59 71 CF 86   then state 5933C5
```

### 10.4 Ordered set blocks (16 symbols unless noted)

| OS | Symbol 0 | Rest |
|---|---|---|
| TS1 | 0x1E | 1 Link# (0xF7 = PAD), 2 Lane# (0xF7 = PAD), 3 N_FTS, 4 Data Rate Identifier, 5 Training Control, 6 to 9 equalization (below), 10 to 13 0x4A, 14 and 15 0x4A or DC balance **(hw)** |
| TS2 | 0x2D | 1 to 5 as TS1, 6 a TS2 control byte **(reading: not decoded, shown raw)**, 7 to 13 0x45, 14 and 15 0x45 or DC balance **(hw: 7 to 15 are 0x45 as sent)** |
| SKP | 0xAA | 0xAA repeated (12 as sent), then SKP_END 0xE1, then 3 symbols of LFSR state (§10.5) **(hw)** |
| EIEOS | 0x00 | 0x00 and 0xFF alternating: even symbols 0x00, odd 0xFF **(hw)** |
| EIOS | 0x66 | 0x66 ×15 **(hw)** |
| SDS | 0xE1 | 0x55 ×15 **(hw)** |
| FTS | 0x55 | 15 more fixed symbols **(reading: only symbol 0 is used to recognise it)** |

TS1 symbols 6 to 9 **(hw for the layout and the parity)**:

| Symbol | Bits |
|---|---|
| 6 | 1:0 EC (Equalization Control: the phase of Recovery.Equalization, 0 to 3); 2 Reset EIEOS Interval Count; 6:3 Transmitter Preset; 7 Use Preset |
| 7 | 5:0 FS when EC = 1, otherwise the pre-cursor coefficient |
| 8 | 5:0 LF when EC = 1, otherwise the cursor coefficient |
| 9 | 5:0 post-cursor coefficient; 6 Reject Coefficient Values; 7 parity: even parity over symbols 6, 7, 8 and bits 6:0 of symbol 9 (the XOR of those 31 bits) |

Data Rate Identifier at 8.0 GT/s: bit 1 = 2.5, bit 2 = 5.0, bit 3 = 8.0 GT/s
supported; a Gen3-capable device sends 0x0E **(hw)**.

### 10.5 SKP ordered set LFSR field

After SKP_END (0xE1, symbol m): symbol m+1 bit 7 is the data parity of the
data blocks since the last SDS or SKP when the block before was a data
block, otherwise the inverse of LFSR[22]; bits 6:0 are LFSR[22:16]. Symbol
m+2 is LFSR[15:8], symbol m+3 LFSR[7:0] **(hw)**. The value is the lane's
LFSR state at the SKP, which a SKP does not advance, so it is the state
that scrambles the lane's next symbol: a receiver that lost its scrambler
can take it from there. The data parity bit is not used by the decoders.

### 10.6 Framing tokens (data blocks, after descrambling)

| Token | Symbols | Layout |
|---|---|---|
| IDL | 1 | 0x00 |
| SDP | 2 | 0xF0 0xAC, then the 6-byte DLLP (4 bytes and CRC-16 as at 2.5 GT/s) **(hw)** |
| STP | 4 | symbol 0: bits 3:0 = 1111b, bits 7:4 = Length[3:0]; symbol 1: bits 6:0 = Length[10:4], bit 7 = Frame Parity; symbol 2: bits 3:0 = seq[11:8], bits 7:4 = Frame CRC[3:0]; symbol 3: seq[7:0] **(hw)** |
| EDB | 4 | 0xC0 0xC0 0xC0 0xC0, right after a nullified TLP **(hw)** |
| EDS | 4 | 0x1F 0x80 0x90 0x00, the last four symbols of a data block **(hw)** |

- **Length** counts DW of the whole packet: the STP token, the TLP and the
  LCRC. A TLP with a 3-DW header and no data has Length 5.
- **Frame CRC**: Length[10:0] as a polynomial with Length[0] the highest
  term (x^10), times x^4, modulo x^4 + x + 1; the 4-bit remainder, bit 0
  the x^0 term **(hw)**. As XOR sets: FCRC[0] = L10^L7^L6^L4^L2^L1^L0,
  FCRC[1] = L10^L9^L7^L5^L4^L3^L2, FCRC[2] = L9^L8^L6^L4^L3^L2^L1,
  FCRC[3] = L8^L7^L5^L3^L2^L1^L0.
- **Frame Parity**: the XOR of Length[10:0] and FCRC[3:0] (even parity over
  the 16 bits with the parity bit).
- The EDS token is exactly an STP token with Length 1 and sequence number 0,
  which gives a known answer for the bit placement: Length 1 has FCRC 1001b
  and parity 1, so the bytes are 1F 80 90 00.
- **LCRC** is computed as at 2.5 GT/s over `{0000b, seq[11:8]}`, `seq[7:0]`
  and the TLP: the Data Link Layer does not change with the rate; the 4 bits
  the STP token puts the Frame CRC in count as zero **(hw)**.
- STP tokens, known answers (Length, seq → bytes): (5, 0) → 5F 00 60 00;
  (6, 5) → 6F 80 20 05; (7, 0x123) → 7F 00 B1 23; (8, 4095) → 8F 00 EF FF;
  (1031, 7) → 7F C0 80 07; (2047, 0xABC) → FF FF FA BC.

### 10.7 Data stream rules (receiver)

- A data stream starts with the first data block after an SDS ordered set
  block. It is interrupted by SKP ordered sets, each preceded by an EDS
  token in the last DW of the data block before it, and resumes with the
  next data block, which starts with a token. It ends with an EDS followed by
  an EIOS or EIEOS block, or at a framing error.
- **Framing errors** (the receiver discards the stream and goes to
  Recovery): an invalid sync header; an ordered set block in a stream not
  preceded by EDS; a data block right after EDS; a symbol where a token must
  start that is not one; an STP whose Frame CRC or parity fails; an SDP whose
  second symbol is not 0xAC; EDB not right after a TLP or not four 0xC0;
  EDS not in the last DW of a data block **(hw for the token checks)**.
- TLPs and DLLPs may continue from one data block into the next.

### 10.8 Rate changes and equalization

A link always trains at 2.5 GT/s and changes rate through Recovery: both
sides go to electrical idle (EIOS), the PIPE Rate changes, and at 8.0 GT/s
Recovery.RcvrLock starts with EIEOS then TS1. The EC field of TS1 tells the
equalization phase (Recovery.Equalization Phase 0 to 3); TS1s with EC = 1
carry FS and LF; later phases request presets or coefficients, which the
other side accepts or rejects (Reject Coefficient Values). The link then
goes through Recovery.RcvrCfg (TS2), sends SDS, and the data stream starts
(Recovery.Idle sends IDL).
