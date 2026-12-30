# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Ferrite Engineering LLC
"""Encoder side of the 8.0 GT/s (Gen3, 128b/130b) PCIe fixtures.

This module ENCODES: it builds 128b/130b blocks from protocol units (ordered
set blocks, framing tokens, DLLPs and TLPs, deliberate faults), scrambles
them per lane, lays them out on PIPE 3.x/4.x signals (data, startblock,
syncheader, datavalid, rate) and computes the transactions the decoders must
report from what it was asked to encode (decoders/pcie/SPEC.md §13).

Where SPEC §13 cuts the received signals into blocks and rounds, the model
here applies those rules to the layout this module wrote (as
pcie_multilane_lib does for §12); labels and fields always come from the
intents the units carry, never from bytes read back.

Written from decoders/pcie/SPEC.md §13 and docs/protocol-notes.md §10.
Nothing here is shared with, or derived from, the C decoders in src/.
"""

from __future__ import annotations

from dataclasses import dataclass, field

import pcie_fixture_lib as L
import pcie_multilane_lib as M
from pcie_fixture_lib import EDB, END, Dllp, Tlp, Tx, Unit, h2, hexb

# ── 1. Protocol references (protocol-notes §10) ──────────────────────────────

SEEDS = (0x1DBFBC, 0x0607BB, 0x1EC760, 0x18C0DB, 0x010F12, 0x19CFC9, 0x0277CE, 0x1BB807)
TAPS = 0x210125            # x^21 + x^16 + x^8 + x^5 + x^2 + 1 (x^23 implied)
MASK23 = (1 << 23) - 1

SH_DATA, SH_OS = 2, 1      # PIPE syncheader values (protocol-notes §10.2)

TS1_SYM0, TS2_SYM0 = 0x1E, 0x2D
SKP_SYM, SKP_END = 0xAA, 0xE1
EIOS_SYM, SDS_SYM0, SDS_FILL, FTS_SYM0 = 0x66, 0xE1, 0x55, 0x55
PAD3 = 0xF7
EDS = bytes([0x1F, 0x80, 0x90, 0x00])
EDB_TOKEN = bytes([0xC0] * 4)
# An FTS as a transmitter might send it; SPEC §13.5 reads only symbol 0.
FTS_BODY = [0x55, 0x47, 0x4E, 0xC7, 0xCC, 0xC6, 0xC9, 0x25, 0x6E, 0xEC, 0x88, 0x7F, 0x80, 0x8D,
            0x8B, 0x8E]


class G3Lfsr:
    """protocol-notes §10.3: Galois form, 23-bit register shifted left, taps
    0x210125; key bit i is bit 22 before the i-th shift."""

    def __init__(self, lane: int) -> None:
        self.seed = SEEDS[lane % 8]
        self.state = self.seed

    def reset(self) -> None:
        self.state = self.seed

    def key(self) -> int:
        k = 0
        for i in range(8):
            msb = (self.state >> 22) & 1
            k |= msb << i
            self.state = (self.state << 1) & MASK23
            if msb:
                self.state ^= TAPS
        return k


def _recurrence_bits(seed: int, n: int) -> list[int]:
    """A second formulation, used only to cross-check G3Lfsr: the output of
    an LFSR with characteristic polynomial G obeys o[t+23] = o[t+21] ^
    o[t+16] ^ o[t+8] ^ o[t+5] ^ o[t+2] ^ o[t]. The first 23 bits are bit 22
    of the register after t plain shifts with feedback, computed directly."""
    state = seed
    head = []
    for _ in range(23):
        head.append((state >> 22) & 1)
        fb = (state >> 22) & 1
        state = (state << 1) & MASK23
        if fb:
            state ^= TAPS
    o = head[:]
    while len(o) < n:
        t = len(o) - 23
        o.append(o[t + 21] ^ o[t + 16] ^ o[t + 8] ^ o[t + 5] ^ o[t + 2] ^ o[t])
    return o[:n]


def fcrc(length: int) -> int:
    """protocol-notes §10.6: Length[10:0] with Length[0] as x^10, times x^4,
    modulo x^4 + x + 1."""
    rem = 0
    for b in range(11):
        if (length >> b) & 1:
            rem |= 1 << (14 - b)
    for p in range(14, 3, -1):
        if rem & (1 << p):
            rem ^= 0x13 << (p - 4)
    return rem


def _fcrc_xor(length: int) -> int:
    """The XOR-set form of protocol-notes §10.6 (cross-check only)."""
    sets = ((10, 7, 6, 4, 2, 1, 0), (10, 9, 7, 5, 4, 3, 2), (9, 8, 6, 4, 3, 2, 1),
            (8, 7, 5, 3, 2, 1, 0))
    out = 0
    for i, s in enumerate(sets):
        v = 0
        for b in s:
            v ^= (length >> b) & 1
        out |= v << i
    return out


def stp_token(length: int, seq: int, bad_crc: bool = False) -> bytes:
    c = fcrc(length) ^ (0x5 if bad_crc else 0)
    fp = (bin(length).count("1") + bin(fcrc(length)).count("1")) & 1
    return bytes([((length & 0xF) << 4) | 0xF, (fp << 7) | (length >> 4),
                  (c << 4) | ((seq >> 8) & 0xF), seq & 0xFF])


KAT_KEYS = {
    0: "6C BD 94 98 53 C6 D8 CE 50 6A 75 C1 04 4F C3 07",
    1: "F0 57 4C 91 4C A1 AC 56 02 4F 43 92 5D 3E 0C 81",
    2: "8C 71 BC 91 EF 2F B4 32 D5 0E FE 30 6D FC 15 26",
    3: "7C 26 F0 00 A3 8E 18 64 D7 41 BD A2 30 C2 19 A7",
    4: "40 6D 0F FC AC EC 65 24 CC B8 86 55 CD 62 9F E8",
    5: "3C 4B FF FC 0F 62 7D 40 1B F9 3B F7 FD A0 86 4F",
    6: "A0 A1 27 F5 10 05 09 D8 49 DC 0D A4 A4 D1 49 C9",
    7: "9C EA D8 09 1F 67 74 98 52 25 36 53 59 71 CF 86",
}
KAT_STATE_AFTER_16 = {0: 0x425060, 1: 0x1B63A5, 2: 0x786174, 3: 0x6302D1, 4: 0x0C28AB,
                      5: 0x6F2A7A, 6: 0x3619BF, 7: 0x5933C5}
KAT_STP = [((5, 0), "5F 00 60 00"), ((6, 5), "6F 80 20 05"), ((7, 0x123), "7F 00 B1 23"),
           ((8, 4095), "8F 00 EF FF"), ((1031, 7), "7F C0 80 07"), ((2047, 0xABC), "FF FF FA BC")]


def self_check(check) -> None:
    """protocol-notes §10 known answers; `check(ok, text)` records them."""
    first = G3Lfsr(0).key()
    check(first == 0x6C, f"Gen3 lane 0 first mask 0x{first:02X} (specification appendix: 6C)")
    for lane, want in KAT_KEYS.items():
        lf = G3Lfsr(lane)
        got = " ".join(f"{lf.key():02X}" for _ in range(16))
        check(got == want, f"Gen3 keys lane {lane}: {got}")
        check(lf.state == KAT_STATE_AFTER_16[lane], f"  state after 16 = {lf.state:06X}")
        lf2 = G3Lfsr(lane)
        serial = []
        for _ in range(125):
            k = lf2.key()
            serial += [(k >> i) & 1 for i in range(8)]
        check(serial == _recurrence_bits(SEEDS[lane], 1000),
              f"  1000 key bits agree with the characteristic recurrence (lane {lane})")
    for length in range(2048):
        if fcrc(length) != _fcrc_xor(length):
            check(False, f"Frame CRC forms disagree at Length {length}")
            break
    else:
        check(True, "Frame CRC: division and XOR forms agree for every Length")
    check(stp_token(1, 0) == EDS, "STP(Length 1, seq 0) is the EDS token 1F 80 90 00")
    for (length, seq), want in KAT_STP:
        got = stp_token(length, seq).hex(" ").upper()
        check(got == want, f"STP token ({length}, {seq}) -> {got}")


def run_self_check() -> list[str]:
    lines: list[str] = []
    fails: list[str] = []

    def check(ok: bool, text: str) -> None:
        (lines if ok else fails).append(("OK   " if ok else "FAIL ") + text)

    self_check(check)
    if fails:
        raise SystemExit("Gen3 protocol self-check FAILED:\n" + "\n".join(fails + lines))
    return lines


# ── 2. Blocks ────────────────────────────────────────────────────────────────

@dataclass
class LaneBlock:
    """One lane's block as the transmitter sends it."""
    sh: int
    kind: str                   # data ts1 ts2 skp eieos eios sds fts unknown
    plain: list                 # what the receiver must see (descrambled)
    wire: list = field(default_factory=list)
    info: dict = field(default_factory=dict)
    dc: tuple | None = None     # TS1/TS2: symbols 14/15 sent unscrambled for DC balance


@dataclass
class LinkBlock:
    lanes: list                 # LaneBlock per logical lane
    kind: str                   # data, or the reference ordered set
    stream_a: int = -1          # data: first stream byte
    info: dict = field(default_factory=dict)


def ts_plain(kind: str, link: int | None, lane: int | None, n_fts: int, rate: int, ctrl: int,
             ec: int = 0, reset_eieos: bool = False, preset: int = 0, use_preset: bool = False,
             c7: int = 0, c8: int = 0, post: int = 0, reject: bool = False,
             bad_parity: bool = False, symbol6: int = 0) -> list:
    """protocol-notes §10.4."""
    lk = PAD3 if link is None else link
    ln = PAD3 if lane is None else lane
    if kind == "ts1":
        s6 = (ec & 3) | (int(reset_eieos) << 2) | ((preset & 0xF) << 3) | (int(use_preset) << 7)
        s7, s8 = c7 & 0x3F, c8 & 0x3F
        s9 = (post & 0x3F) | (int(reject) << 6)
        par = 0
        for v in (s6, s7, s8, s9 & 0x7F):
            par ^= bin(v).count("1") & 1
        if bad_parity:
            par ^= 1
        s9 |= par << 7
        return [TS1_SYM0, lk, ln, n_fts, rate, ctrl, s6, s7, s8, s9] + [0x4A] * 6
    return [TS2_SYM0, lk, ln, n_fts, rate, ctrl, symbol6] + [0x45] * 9


class LaneTx:
    """One logical lane's transmitter: its scrambler and data parity."""

    def __init__(self, logical: int, scrambled: bool) -> None:
        self.lfsr = G3Lfsr(logical)
        self.scrambled = scrambled
        self.parity = 0
        self.prev_data = False

    def send(self, b: LaneBlock) -> None:
        """protocol-notes §10.3."""
        p = b.plain
        if b.kind == "skp":
            st = self.lfsr.state
            m = b.info["n_aa"]
            hi = (self.parity if self.prev_data else ((st >> 22) & 1) ^ 1) << 7
            b.plain = [SKP_SYM] * m + [SKP_END, hi | ((st >> 16) & 0x7F), (st >> 8) & 0xFF, st & 0xFF]
            b.info["lfsr"] = st
            b.wire = list(b.plain)
            self.parity = 0
            self.prev_data = False
            return
        if b.kind == "unknown" and p[0] == SKP_SYM:
            # A SKP damaged on the wire: it was sent as a SKP, so it does
            # not advance the scrambler (SPEC §13.4: a block whose symbol 0
            # is 0xAA, also when it turns out unknown).
            b.wire = list(p)
            return
        keys = [self.lfsr.key() for _ in range(16)]
        if not self.scrambled:
            keys = [0] * 16
        if b.kind == "data":
            b.wire = [p[i] ^ keys[i] for i in range(16)]
            for v in b.wire:
                self.parity ^= bin(v).count("1") & 1
        elif b.kind in ("ts1", "ts2"):
            b.wire = [p[0]] + [p[i] ^ keys[i] for i in range(1, 14)]
            if b.dc is not None:
                b.wire += list(b.dc)
            else:
                b.wire += [p[14] ^ keys[14], p[15] ^ keys[15]]
        else:
            b.wire = list(p)
        if b.kind == "eieos":
            self.lfsr.reset()
        if b.kind == "sds":
            self.parity = 0
        self.prev_data = b.kind == "data"


# ── 3. The link transmitter and its data stream ──────────────────────────────

class Stream3:
    """The data stream before striping: bytes and the units they carry."""

    def __init__(self) -> None:
        self.bytes: list[int] = []
        self.units: list[Unit] = []

    def pos(self) -> int:
        return len(self.bytes)

    def _unit(self, kind: str, data: bytes, info: dict | None = None) -> Unit:
        a = len(self.bytes)
        self.bytes += list(data)
        u = Unit(kind, a, len(self.bytes) - 1, dict(info or {}))
        self.units.append(u)
        return u

    def idl(self, n: int) -> None:
        if n > 0:
            self._unit("idle", bytes(n), {"n": n})

    def dllp(self, d: Dllp, crc: bytes | None = None) -> Unit:
        b4 = d.bytes4()
        good = L.dllp_crc_wire(b4)
        c = good if crc is None else crc
        return self._unit("dllp", bytes([0xF0, 0xAC]) + b4 + c,
                          {"dllp": d, "crc": c, "good_crc": good, "end": END, "body": b4 + c})

    def tlp(self, t: Tlp, lcrc: str = "good") -> Unit:
        body = t.bytes()
        assert len(body) % 4 == 0
        length = len(body) // 4 + 2
        seqb = bytes([(t.seq >> 8) & 0x0F, t.seq & 0xFF])
        good = L.lcrc_wire(seqb + body)
        lc = {"good": good, "invert": bytes(x ^ 0xFF for x in good),
              "bad": bytes([good[0] ^ 0x01]) + good[1:]}[lcrc]
        data = stp_token(length, t.seq) + body + lc
        info = {"tlp": t, "nbytes": len(body), "lcrc": lc, "good_lcrc": good, "lcrc_mode": lcrc,
                "end": END, "length": length, "body": seqb + body + lc}
        if lcrc == "invert":
            data += EDB_TOKEN
            info["end"] = EDB
        return self._unit("tlp", data, info)

    def tlp_cut(self, t: Tlp, sent: int) -> Unit:
        """The first `sent` symbols of a framed TLP (STP included); whatever
        follows ends it."""
        body = t.bytes()
        length = len(body) // 4 + 2
        seqb = bytes([(t.seq >> 8) & 0x0F, t.seq & 0xFF])
        data = (stp_token(length, t.seq) + body + L.lcrc_wire(seqb + body))[:sent]
        assert 4 < sent < 4 * length
        return self._unit("tlp_cut", data, {"symbols": 2 + sent - 4})

    def bad(self, data: bytes, reason: str, info: dict | None = None) -> Unit:
        """Symbols that make a framing error of `reason` at their first symbol."""
        i = {"reason": reason}
        i.update(info or {})
        return self._unit("ferr", data, i)

    # The framing faults of SPEC §13.9, each with the span and fields the
    # error must carry.
    def bad_token(self, byte: int) -> None:
        self.bad(bytes([byte]), "token", {"symbol": byte, "span": 1, "fields": [("symbol", h2(byte))]})

    def bad_sdp(self, second: int) -> None:
        self.bad(bytes([0xF0, second]), "sdp", {"symbol": second, "span": 2,
                                                  "fields": [("symbol", h2(second))]})

    def bad_stp_crc(self, length: int, seq: int) -> None:
        tok = stp_token(length, seq, bad_crc=True)
        assert fcrc(length) != (tok[2] >> 4)
        self.bad(tok, "stp_crc", {"span": 4, "fields": [("symbol", h2(tok[0]))]})

    def short_stp(self, length: int, seq: int) -> None:
        assert length < 5
        self.bad(stp_token(length, seq), "stp_length", {"length": length, "span": 4,
                                                         "fields": [("length", length)]})

    def edb_alone(self) -> None:
        self.bad(bytes([0xC0]), "edb", {"where": "alone", "symbol": 0xC0, "span": 1,
                                         "fields": [("symbol", "0xC0")]})

    def tlp_bad_edb(self, t: Tlp, second: int) -> None:
        """A TLP followed by 0xC0 and then `second`: the TLP is not reported."""
        assert second != 0xC0
        body = t.bytes()
        length = len(body) // 4 + 2
        seqb = bytes([(t.seq >> 8) & 0x0F, t.seq & 0xFF])
        self._unit("tlp_lost", stp_token(length, t.seq) + body + L.lcrc_wire(seqb + body))
        self.bad(bytes([0xC0, second]), "edb", {"where": "malformed", "symbol": second, "span": 2,
                                                 "fields": [("symbol", h2(second))]})

    def tlp_edb_cut(self, t: Tlp, edb_sent: int) -> None:
        """A TLP with its LCRC inverted and the first `edb_sent` symbols of
        its EDB; whatever follows cuts the EDB. SPEC §13.11: the TLP is
        dropped without an error of its own."""
        assert 0 < edb_sent < 4
        body = t.bytes()
        length = len(body) // 4 + 2
        seqb = bytes([(t.seq >> 8) & 0x0F, t.seq & 0xFF])
        lc = bytes(x ^ 0xFF for x in L.lcrc_wire(seqb + body))
        self._unit("tlp_lost", stp_token(length, t.seq) + body + lc + EDB_TOKEN[:edb_sent])

    def eds_early(self) -> None:
        self.bad(EDS, "eds_position", {"span": 4, "fields": []})

    def eds(self) -> None:
        self._unit("eds", EDS)


class G3Link:
    """The transmitter of an x`width` link at 8.0 GT/s."""

    def __init__(self, width: int, scrambled: bool = True) -> None:
        self.w = width
        self.tx = [LaneTx(l, scrambled) for l in range(width)]
        self.blocks: list[LinkBlock] = []
        self.stream = Stream3()
        self.cut = 0              # stream bytes already placed in blocks

    def _send(self, lanes: list, kind: str, info: dict | None = None) -> LinkBlock:
        for l, b in enumerate(lanes):
            self.tx[l].send(b)
        lb = LinkBlock(lanes, kind, info=dict(info or {}))
        self.blocks.append(lb)
        return lb

    def os(self, kind: str, per_lane=None, dc: tuple | None = None, **kw) -> LinkBlock:
        """One ordered set block on every lane. `per_lane(l)` may return a
        dict overriding kw (or another kind via 'kind') for logical lane l."""
        lanes = []
        for l in range(self.w):
            k = dict(kw)
            kd = kind
            if per_lane is not None:
                over = per_lane(l) or {}
                kd = over.pop("kind", kind)
                k.update(over)
            lanes.append(self._lane_os(kd, l, k, dc))
        return self._send(lanes, lanes[0].kind, {"kw": kw})

    def _lane_os(self, kind: str, l: int, k: dict, dc) -> LaneBlock:
        if kind in ("ts1", "ts2"):
            kk = dict(k)
            kk.setdefault("lane", l)
            kk.setdefault("link", 0)
            plain = ts_plain(kind, kk.pop("link"), kk.pop("lane"), kk.pop("n_fts", 128),
                             kk.pop("rate", 0x0E), kk.pop("ctrl", 0), **kk)
            return LaneBlock(SH_OS, kind, plain, dc=dc, info={"plain": plain})
        if kind == "skp":
            return LaneBlock(SH_OS, "skp", [], info={"n_aa": k.get("n_aa", 12)})
        if kind == "eieos":
            return LaneBlock(SH_OS, "eieos", [0x00, 0xFF] * 8)
        if kind == "eios":
            return LaneBlock(SH_OS, "eios", [EIOS_SYM] * 16)
        if kind == "sds":
            return LaneBlock(SH_OS, "sds", [SDS_SYM0] + [SDS_FILL] * 15)
        if kind == "fts":
            return LaneBlock(SH_OS, "fts", list(FTS_BODY))
        if kind == "unknown":
            plain = list(k["symbols"])
            assert len(plain) == 16
            return LaneBlock(SH_OS, "unknown", plain)
        raise ValueError(kind)

    def bad_sync(self, sh: int, lanes: tuple = (0,)) -> LinkBlock:
        """A data-shaped block whose sync header on `lanes` is `sh` (0 or 3)."""
        assert sh in (0, 3)
        out = []
        for l in range(self.w):
            b = LaneBlock(sh if l in lanes else SH_DATA, "data", [0] * 16)
            b.info["bad_sh"] = l in lanes
            out.append(b)
        return self._send(out, "bad_sync", {"sh": sh, "lanes": lanes})

    def data(self, eds: bool = True, os_next: str | None = None) -> None:
        """Places the stream bytes not yet placed into data blocks, padded with
        IDL; with `eds`, the last block ends with EDS."""
        st = self.stream
        per = 16 * self.w
        if eds:
            room = (-(st.pos() - self.cut)) % per
            if room < 4:
                st.idl(room)
                room = per
            st.idl(room - 4)
            st.eds()
        else:
            st.idl((-(st.pos() - self.cut)) % per)
        while self.cut < st.pos():
            chunk = st.bytes[self.cut:self.cut + per]
            lanes = []
            for l in range(self.w):
                plain = [chunk[s * self.w + l] for s in range(16)]
                lanes.append(LaneBlock(SH_DATA, "data", plain))
            lb = self._send(lanes, "data")
            lb.stream_a = self.cut
            self.cut += per

    def preroll(self, data_blocks: int) -> None:
        """Advances every lane's scrambler as if `data_blocks` data blocks had
        been sent before the trace starts (a trace that begins in L0)."""
        for t in self.tx:
            for _ in range(16 * data_blocks):
                t.lfsr.key()


# ── 4. Layout on PIPE signals ────────────────────────────────────────────────

@dataclass
class LEdge:
    """One lane at one edge."""
    data: object = 0            # int, or an 8N-bit string with x
    sb: object = 0
    sh: int = 0
    dv: int = 1
    rxvalid: int = 1
    txelecidle: int = 0
    block: int | None = None    # link block index whose symbols this edge carries
    sym0: int = 0               # first symbol index within that block
    gap: str | None = None      # rxvalid, txelecidle, unknown


@dataclass
class Plan:
    """What a fixture lays out: per-lane extras before link block j."""
    skew: dict = field(default_factory=dict)        # logical lane -> leading idle edges
    dv_every: int = 0                               # one datavalid=0 edge after every k blocks
    before: dict = field(default_factory=dict)      # (logical lane | None, j) -> list of events
    tail: int = 2                                   # idle edges after the last block


def layout_lanes(lk: G3Link, n: int, plan: Plan) -> list[list[LEdge]]:
    """Per logical lane, the edges of the 8.0 GT/s part (the caller puts
    logical lane l on its physical lane). Events before block j: ('gap', kind, edges), ('garbage', edges),
    ('short', edges) (a block start carrying `edges`*n symbols, then cut),
    ('hold', edges) (datavalid 0)."""
    lanes: list[list[LEdge]] = []
    for l in range(lk.w):
        out: list[LEdge] = []
        for _ in range(plan.skew.get(l, 0)):
            out.append(LEdge(dv=0))
        for j, blk in enumerate(lk.blocks):
            drop = None
            for ev in plan.before.get((None, j), []) + plan.before.get((l, j), []):
                kind = ev[0]
                if kind == "drop":
                    drop = ev[1]
                elif kind == "gap":
                    for _ in range(ev[2]):
                        e = LEdge(gap=ev[1], dv=1)
                        if ev[1] == "rxvalid":
                            e.rxvalid = 0
                        elif ev[1] == "txelecidle":
                            e.txelecidle = 1
                        else:
                            e.data = "x" * (8 * n)
                        out.append(e)
                elif kind == "garbage":
                    for g in range(ev[1]):
                        out.append(LEdge(data=sum((0x11 * (g + 1) & 0xFF) << (8 * i) for i in range(n))))
                elif kind == "short":
                    for g in range(ev[1]):
                        out.append(LEdge(data=sum(0x3C << (8 * i) for i in range(n)), sb=int(g == 0),
                                         sh=SH_OS))
                elif kind == "hold":
                    for _ in range(ev[1]):
                        out.append(LEdge(dv=0))
                else:
                    raise ValueError(kind)
            lb = blk.lanes[l]
            wire = lb.wire
            assert len(wire) % n == 0, "a block must fill whole edges"
            if drop is not None:
                # the lane is gated for the whole block: it never arrives
                for _ in range(len(wire) // n):
                    e = LEdge(gap=drop, rxvalid=0 if drop == "rxvalid" else 1)
                    out.append(e)
                continue
            for k in range(0, len(wire), n):
                word = 0
                for i in range(n):
                    word |= wire[k + i] << (8 * i)
                out.append(LEdge(data=word, sb=int(k == 0), sh=lb.sh, block=j, sym0=k))
            if plan.dv_every and (j + 1) % plan.dv_every == 0:
                out.append(LEdge(dv=0))
        for _ in range(plan.tail):
            out.append(LEdge(dv=0))
        lanes.append(out)
    m = max(len(x) for x in lanes)
    for x in lanes:
        while len(x) < m:
            x.append(LEdge(dv=0))
    return lanes


@dataclass
class TraceEdge:
    rate: int
    g1: object = None           # pcie_fixture_lib.Edge for an x1 8b/10b edge
    lanes: list | None = None   # LEdge per physical lane for an 8.0 GT/s edge
    ml: tuple | None = None     # (pcie_multilane_lib.Layout, edge) for a multi-lane 8b/10b edge
    t: int = 0
    tfs: int = 0
    pfs: int = 0


def assign_times(edges: list[TraceEdge], clk: L.Clocking) -> None:
    periods = clk.periods(len(edges))
    t0 = clk.first_edge if clk.first_edge is not None else periods[0]
    fpt = L.fs_per_tick(*clk.timescale)
    t = t0
    for k, e in enumerate(edges):
        if k:
            t += periods[k - 1]
        e.t = t
        e.tfs = t * fpt
        e.pfs = 0 if k == 0 else periods[k - 1] * fpt
        if e.g1 is not None:
            e.g1.t, e.g1.tfs, e.g1.pfs = e.t, e.tfs, e.pfs


# ── 5. VCD writer and host model ─────────────────────────────────────────────

@dataclass
class Names3:
    scope: tuple = ("tb", "dut")
    prefix: str = "rx_"
    rate: bool = True
    datavalid: bool = True
    lane_sideband: bool = False   # bind startblock<l>/syncheader<l>/datavalid<l> for l > 0
    rxvalid: bool = False
    txelecidle: bool = False


def _sig_list(lanes: int, n: int, names: Names3) -> list:
    """(logical binding name, vcd leaf, width)."""
    p = names.prefix
    out = [("pclk", "pclk", 1), ("data", p + "data", 8 * n), ("datak", p + "datak", n)]
    if names.rxvalid:
        out.append(("rxvalid", p + "valid", 1))
    if names.txelecidle:
        out.append(("txelecidle", "tx_elecidle", 1))
    for l in range(1, lanes):
        out += [(f"data{l}", f"{p}data{l}", 8 * n), (f"datak{l}", f"{p}datak{l}", n)]
        if names.rxvalid:
            out.append((f"rxvalid{l}", f"{p}valid{l}", 1))
    if names.rate:
        out.append(("rate", "rate", 2))
    out += [("startblock", p + "startblock", 1), ("syncheader", p + "syncheader", 2)]
    if names.datavalid:
        out.append(("datavalid", p + "datavalid", 1))
    if names.lane_sideband:
        for l in range(1, lanes):
            out += [(f"startblock{l}", f"{p}startblock{l}", 1),
                    (f"syncheader{l}", f"{p}syncheader{l}", 2)]
            if names.datavalid:
                out.append((f"datavalid{l}", f"{p}datavalid{l}", 1))
    return out


def edge_values(e: TraceEdge, lanes: int, n: int, names: Names3) -> dict:
    """What every signal carries for this edge."""
    v: dict = {}
    if e.ml is not None:
        lay, k = e.ml
        for l in range(lanes):
            sfx = "" if l == 0 else str(l)
            lv = M.lane_values(lay, l, k)
            v["data" + sfx], v["datak" + sfx], v["rxvalid" + sfx] = lv["data"], lv["datak"], lv["rxvalid"]
            v["startblock" + sfx], v["syncheader" + sfx], v["datavalid" + sfx] = 0, 0, 1
        v["txelecidle"] = M.lane_values(lay, 0, k)["txelecidle"]
    elif e.g1 is not None:
        v["data"], v["datak"] = e.g1.data, e.g1.datak
        v["rxvalid"], v["txelecidle"] = e.g1.rxvalid, e.g1.txelecidle
        for l in range(1, lanes):
            v[f"data{l}"], v[f"datak{l}"], v[f"rxvalid{l}"] = 0, 0, 1
        for l in range(lanes):
            sfx = "" if l == 0 else str(l)
            v["startblock" + sfx], v["syncheader" + sfx], v["datavalid" + sfx] = 0, 0, 1
    else:
        for l, le in enumerate(e.lanes):
            sfx = "" if l == 0 else str(l)
            v["data" + sfx] = le.data
            v["datak" + sfx] = 0
            v["rxvalid" + sfx] = le.rxvalid
            v["startblock" + sfx] = le.sb
            v["syncheader" + sfx] = le.sh
            v["datavalid" + sfx] = le.dv
        v["txelecidle"] = e.lanes[0].txelecidle
    v["rate"] = e.rate
    return v


def write_vcd3(edges: list[TraceEdge], lanes: int, n: int, clk: L.Clocking,
               names: Names3) -> tuple[L.VcdTrace, list]:
    """Zero-delay layout: each edge's values change at the previous rising
    edge (SPEC §4.1 before_edge)."""
    assert clk.change == "zero" and clk.sample_point == "before_edge"
    sigs = _sig_list(lanes, n, names)
    periods = clk.periods(len(edges))
    end_time = edges[-1].t + periods[-1]
    ids = {lg: (chr(33 + i) if i < 94 else chr(33 + i // 94) + chr(33 + i % 94))
           for i, (lg, _, _) in enumerate(sigs)}
    events: dict[int, dict[str, str]] = {}

    def put(t: int, lg: str, w: int, val: object) -> None:
        events.setdefault(t, {})[lg] = L._bits(val, w)

    init = {"pclk": 0}
    for lg, _, w in sigs:
        put(0, lg, w, 1 if lg.startswith("rxvalid") or lg.startswith("datavalid") else init.get(lg, 0))
    for k, e in enumerate(edges):
        put(e.t, "pclk", 1, 1)
        put(e.t + periods[k] // 2, "pclk", 1, 0)
        t = 0 if k == 0 else edges[k - 1].t
        vals = edge_values(e, lanes, n, names)
        for lg, _, w in sigs:
            if lg in vals:
                put(t, lg, w, vals[lg])
    tr = L.VcdTrace()
    tr.end_time = end_time
    tr.edge_times = [e.t for e in edges]
    out = ["$version wavecrux-decoders decoders/pcie/tools/generate_fixtures.py $end\n",
           f"$timescale {clk.timescale[0]}{clk.timescale[1]} $end\n"]
    for sc in names.scope:
        out.append(f"$scope module {sc} $end\n")
    for lg, leaf, w in sigs:
        rng = f" [{w - 1}:0]" if w > 1 else ""
        out.append(f"$var {'wire' if lg == 'pclk' else 'reg'} {w} {ids[lg]} {leaf}{rng} $end\n")
        tr.paths[lg] = ".".join(names.scope + (leaf,))
    for _ in names.scope:
        out.append("$upscope $end\n")
    out.append("$enddefinitions $end\n")
    last: dict[str, str] = {}
    for t in sorted(events):
        lines = []
        for lg, _, w in sigs:
            if lg not in events[t]:
                continue
            val = events[t][lg]
            if last.get(lg) == val:
                continue
            last[lg] = val
            tr.changes.setdefault(lg, []).append((t, val))
            lines.append(f"{val}{ids[lg]}\n" if w == 1 else f"b{val} {ids[lg]}\n")
        if not lines:
            continue
        out.append(f"#{t}\n")
        if t == 0:
            out += ["$dumpvars\n"] + lines + ["$end\n"]
        else:
            out += lines
    out.append(f"#{end_time}\n")
    tr.text = "".join(out)
    return tr, sigs


def check_host(edges: list[TraceEdge], tr: L.VcdTrace, sigs: list, lanes: int, n: int,
               names: Names3, name: str) -> None:
    """The host model sees exactly the planned values at every edge."""
    bound = [lg for lg, _, _ in sigs]
    seen = L.host_edges(tr, bound, "before_edge")
    assert len(seen) == len(edges), (name, len(seen), len(edges))
    widths = {lg: w for lg, _, w in sigs}
    for k, (t, vals) in enumerate(seen):
        assert t == edges[k].t, (name, k)
        want = edge_values(edges[k], lanes, n, names)
        for lg in bound[1:]:
            if lg in want:
                assert vals.get(lg) == L._bits(want[lg], widths[lg]), (name, k, lg)


# ── 6. Expected transactions (SPEC §13) ──────────────────────────────────────

FERR_TEXT = {
    "sync_header": "A block's sync header is 01 (ordered set) or 10 (data).",
    "sync_header_lanes": "Every lane of a link sends the same kind of block at once.",
    "token": "A data stream holds only IDL, SDP, STP, EDB and EDS tokens and the packets they start.",
    "sdp": "The SDP token is 0xF0 followed by 0xAC.",
    "stp_crc": "The STP token's Frame CRC and Frame Parity do not match its Length.",
    "stp_length": "An STP token's Length counts at least 5 DW: the token, a 3-DW header and the LCRC.",
    "edb": "EDB is four 0xC0 symbols right after a TLP.",
    "eds_position": "EDS takes the last four symbols of a data block.",
    "os_without_eds": "An ordered set block inside a data stream must follow an EDS token.",
    "data_after_eds": "After EDS the next block is an ordered set block.",
}
UNKNOWN_OS_TEXT = "The block is not a recognised 8.0 GT/s ordered set."
TRUNC_TEXT = "The packet ended before the length its token gives."
BLOCK_SHORT_TEXT = "A new block started before the previous one had all its symbols."
NO_BLOCK_TEXT = "Symbols arrived with no block open (startblock was not set)."
SKEW_TEXT = "The lane did not line up with the other lanes of the link."
MISMATCH_TEXT = "The lanes of one link sent different ordered sets."
OS_NAME = {"ts1": "TS1", "ts2": "TS2", "skp": "SKP", "fts": "FTS", "eios": "EIOS",
           "eieos": "EIEOS", "sds": "SDS", "unknown": "unknown"}
RATE_TEXT = {0: "2.5 GT/s", 1: "5.0 GT/s", 2: "8.0 GT/s", 3: "16.0 GT/s"}


@dataclass
class RxBlock:
    """A block one lane's receiver assembled (SPEC §13.3): the link block
    it carries, its index and its symbols' times."""
    lane: int
    j: int
    index: int
    times: list


def ferr_unit_label(reason: str, info: dict) -> str:
    """SPEC §13.9 labels for the stream faults a fixture plants."""
    if reason == "token":
        return f"Framing error: {h2(info['symbol'])} is not a framing token"
    if reason == "sdp":
        return f"Framing error: SDP second symbol {h2(info['symbol'])}"
    if reason == "stp_crc":
        return "Framing error: STP frame CRC or parity"
    if reason == "stp_length":
        return f"Framing error: STP length {info['length']} DW"
    if reason == "edb":
        return "Framing error: EDB not after a TLP" if info["where"] == "alone" else \
            "Framing error: malformed EDB"
    if reason == "eds_position":
        return "Framing error: EDS not at the end of a block"
    raise ValueError(reason)


class Expect3:
    """SPEC §13 over a laid-out trace. `edges` is the whole trace, `lk` the
    transmitter of its 8.0 GT/s period, `order` the physical lane of each of
    its logical lanes (§13.7: the link the 8b/10b lane layer decided; in
    physical order when it decided none). Lanes are logical here; labels and
    fields carry physical numbers (§12.12)."""

    def __init__(self, edges: list[TraceEdge], lk: G3Link | None, n: int, decoder: str,
                 params: dict, rate_bound: bool, bound: int, order: list | None = None) -> None:
        self.edges = edges
        self.lk = lk
        self.order = list(order) if order is not None else list(range(lk.w if lk is not None else 1))
        assert lk is None or len(self.order) == lk.w
        self.n = n
        self.pipe = decoder.startswith("ferrite.pcie_pipe")
        self.params = params
        self.coalesce = params.get("coalesce", True)
        self.show_idle = params.get("show_idle", False)
        self.max_skew = params.get("max_skew", 8)
        self.scr_off = params.get("scrambling", "auto") == "off"
        self.rate_bound = rate_bound
        self.bound = bound
        self.out: list[Tx] = []        # pipeline transactions
        self.side: list[Tx] = []       # lane- and edge-level transactions
        self.seqs = L.SeqTracker()
        self.times: dict[int, tuple[int, int]] = {}
        self._pend: dict | None = None
        self._idle: list | None = None
        self._stretch: list[Unit] = []
        self._nd: list | None = None

    # SPEC §4.2 times; units index self.times by stream byte
    def span(self, a: int, b: int) -> tuple[int, int]:
        return self.times[a][0], self.times[b][1]

    def sym_time(self, k: int, j: int) -> tuple[int, int]:
        e = self.edges[k]
        s = e.tfs + (j * e.pfs) // self.n
        return s, s + e.pfs // self.n

    def edge_span(self, k: int) -> tuple[int, int]:
        e = self.edges[k]
        return e.tfs, e.tfs + ((self.n - 1) * e.pfs) // self.n + e.pfs // self.n

    # ── rate transactions (SPEC §13.2) ──
    def rate_txs(self) -> None:
        if not (self.pipe and self.rate_bound):
            return
        last = None
        for k, e in enumerate(self.edges):
            if e.rate != last:
                s, en = self.edge_span(k)
                label = f"Rate {RATE_TEXT[e.rate]}" + (" (not decoded)" if e.rate == 3 else "")
                self.side.append(Tx(s, en, label, False, [("type", "rate"), ("rate", RATE_TEXT[e.rate]),
                                                           ("code", e.rate)]))
                last = e.rate

    # ── runs that end at the next pipeline transaction ──
    def flush_pend(self) -> None:
        p = self._pend
        if p is None:
            return
        self._pend = None
        if p["kind"] in ("eieos", "fts"):
            name = OS_NAME[p["kind"]]
            n = p["count"]
            self.out.append(Tx(p["s"], p["e"], f"{name} ×{n}" if n > 1 else name, False,
                               [("type", p["kind"]), ("count", n)]))
        else:
            self.out.append(self.ts_tx(p, p["count"]))

    def flush_idle(self) -> None:
        r = self._idle
        if r is None:
            return
        self._idle = None
        if self.pipe and self.show_idle:
            n, s, e = r
            self.out.append(Tx(s, e, f"Idle ×{n}" if n > 1 else "Idle", False,
                               [("type", "idle"), ("symbols", n)]))

    def flush_stretch(self) -> None:
        if not self.pipe and self._stretch:
            self.out.extend(L.dllp_runs(self._stretch, self))
        self._stretch = []

    def flush_nd(self) -> None:
        r = self._nd
        if r is None:
            return
        self._nd = None
        reason, cnt, s, e = r
        label = "Data not decoded (no data stream)" if reason == "no_stream" else \
            "Not decoded (scrambler not synchronised)"
        self.out.append(Tx(s, e, label, False, [("type", "not_decoded"), ("reason", reason),
                                                ("blocks", cnt)]))

    def before_tx(self, keep_stretch: bool = False) -> None:
        """Every pipeline transaction ends the runs in progress first."""
        self.flush_nd()
        self.flush_idle()
        self.flush_pend()
        if not keep_stretch:
            self.flush_stretch()

    def add_nd(self, reason: str, s: int, e: int) -> None:
        if self._nd is not None and self._nd[0] != reason:
            self.flush_nd()
        if self._nd is None:
            self.flush_idle()
            self.flush_pend()
            self.flush_stretch()
            self._nd = [reason, 0, s, e]
        self._nd[1] += 1
        self._nd[3] = e

    def emit(self, tx: Tx) -> None:
        self.before_tx()
        self.out.append(tx)

    # ── per-lane block assembly (SPEC §13.3) ──
    def lane_blocks(self, l: int, k0: int, k1: int) -> list[RxBlock]:
        out: list[RxBlock] = []
        cur: list | None = None       # [j, index, times]
        started = False
        nb: list | None = None        # [symbols, start, end]
        multi = self.bound > 1
        p = self.order[l]
        suffix = f" (lane {p})" if multi else ""

        def end_nb() -> None:
            nonlocal nb
            if nb is not None:
                c, s, e = nb
                f = [("type", "no_block"), ("symbols", c)] + ([("lane", p)] if multi else [])
                self.side.append(Tx(s, e, f"Symbols outside a block ({c} symbols){suffix}", True,
                                    f + [("error", NO_BLOCK_TEXT)]))
                nb = None

        for k in range(k0, k1):
            le = self.edges[k].lanes[p]
            if le.gap is not None:
                cur = None
                started = False
                end_nb()
                continue
            if not le.dv:
                continue
            times = [self.sym_time(k, i) for i in range(self.n)]
            if le.sb:
                end_nb()
                if cur is not None:
                    c = len(cur[2])
                    f = [("type", "block_short"), ("symbols", c)] + ([("lane", p)] if multi else [])
                    self.side.append(Tx(cur[2][0][0], cur[2][-1][1], f"Block cut short ({c} symbols){suffix}",
                                        True, f + [("error", BLOCK_SHORT_TEXT)]))
                started = True
                cur = [le.block, k * self.n, list(times)]
            elif cur is not None:
                cur[2].extend(times)
            else:
                if started:
                    if nb is None:
                        nb = [0, times[0][0], 0]
                    nb[0] += self.n
                    nb[2] = times[-1][1]
                continue
            if cur[0] is not None and len(cur[2]) == len(self.lk.blocks[cur[0]].lanes[l].wire):
                out.append(RxBlock(l, cur[0], cur[1], cur[2]))
                cur = None
        end_nb()
        return out

    def rounds(self, k0: int, k1: int) -> list[tuple]:
        """SPEC §13.7 rounds and §13.11 common breaks, in order."""
        w = self.lk.w
        per_lane = [self.lane_blocks(l, k0, k1) for l in range(w)]
        breaks = []
        k = k0
        while k < k1:
            if all(self.edges[k].lanes[p].gap is not None for p in self.order):
                k2 = k
                while k2 + 1 < k1 and all(self.edges[k2 + 1].lanes[p].gap is not None for p in self.order):
                    k2 += 1
                breaks.append((k, k2, self.edges[k].lanes[self.order[0]].gap))
                k = k2 + 1
            else:
                k += 1
        heads = [0] * w
        rounds = []
        while True:
            avail = [l for l in range(w) if heads[l] < len(per_lane[l])]
            if not avail:
                break
            c = min(per_lane[l][heads[l]].index for l in avail)
            members = {}
            for l in avail:
                b = per_lane[l][heads[l]]
                if b.index <= c + self.max_skew:
                    members[l] = b
                    heads[l] += 1
            rounds.append(members)
        ev: list[tuple] = []
        bi = 0
        for r in rounds:
            first = min(b.times[-1][1] for b in r.values())
            while bi < len(breaks) and self.edges[breaks[bi][0]].tfs < first:
                ev.append(("break", breaks[bi]))
                bi += 1
            ev.append(("round", r))
        ev += [("break", b) for b in breaks[bi:]]
        return ev

    # ── the whole trace ──
    def run(self, segments: list[tuple]) -> list[Tx]:
        """`segments`: ('g1', txs) results of the 8b/10b engine and
        ('g3', k0, k1, end_reason) periods, in trace order."""
        self.rate_txs()
        for seg in segments:
            if seg[0] == "g1":
                self.out.extend(seg[1])
            else:
                self.period(seg[1], seg[2], seg[3])
        return self.out + self.side

    def period(self, k0: int, k1: int, end_reason: str) -> None:
        lk = self.lk
        w = lk.w
        synced = [self.scr_off] * w
        aligned = False
        last_offs = None
        skp_retake = False
        skew_reported = False
        state = "none"
        open_pkt: list | None = None      # [unit, start, end]
        units = lk.stream.units
        ui = 0
        last_hi = 0                       # end of the last data round read
        in_round = False                  # reading a data round's tokens
        mm_last: dict = {}

        def partial() -> None:
            """A packet whose first symbols were read but whose round ended
            the stream (§13.11): it is open."""
            nonlocal open_pkt, ui
            if in_round or open_pkt is not None or ui >= len(units) or state != "stream":
                return
            u = units[ui]
            if u.a >= last_hi or u.kind not in ("tlp", "dllp"):
                return
            ui += 1
            head = 4 if u.kind == "tlp" else 2
            got = last_hi - u.a - head
            if got < 0:
                return                    # its token was not complete: dropped (§13.11)
            sym = (2 + got) if u.kind == "tlp" else got
            pu = Unit(u.kind, u.a, last_hi - 1, {"symbols": sym, "packet": u.kind})
            s, e = self.span(u.a, last_hi - 1)
            open_pkt = [pu, s, e]

        def truncate(by: str) -> None:
            nonlocal open_pkt
            partial()
            if open_pkt is None:
                return
            u, s, e = open_pkt
            open_pkt = None
            if by == "unknown":
                return
            self.emit(Tx(s, e, f"Packet truncated by {by}", True,
                         [("type", "truncated"), ("packet", u.info.get("packet", "tlp")),
                          ("symbols", u.info["symbols"]), ("error", TRUNC_TEXT)]))

        def framing(reason: str, fields: list, s: int, e: int, label: str) -> None:
            nonlocal state
            truncate("framing error")
            self.emit(Tx(s, e, label, True, [("type", "framing_error"), ("reason", reason)] + fields +
                         [("error", FERR_TEXT[reason])]))
            state = "none"

        def do_break(reason: str) -> None:
            nonlocal state
            self.flush_nd()
            truncate(reason)
            self.flush_idle()
            self.flush_pend()
            self.flush_stretch()
            state = "none"

        def skip(blk: LinkBlock) -> None:
            nonlocal ui
            hi = blk.stream_a + 16 * w
            while ui < len(units) and units[ui].a < hi:
                ui += 1

        def resync(blk: LinkBlock, present: list) -> None:
            for l in present:
                if blk.lanes[l].kind in ("eieos", "skp"):
                    synced[l] = True

        for kind, item in self.rounds(k0, k1):
            if kind == "break":
                ka, kb, gk = item
                if gk == "unknown":
                    s, _ = self.edge_span(ka)
                    _, e = self.edge_span(kb)
                    f = [("type", "unknown_value"), ("edges", kb - ka + 1)] + \
                        ([("lane", self.order[0])] if self.bound > 1 else [])
                    self.side.append(Tx(s, e, "X/Z on data", True, f + [("error", L.ERROR_TEXT["unknown_value"])]))
                do_break(gk)
                aligned = False
                continue
            members: dict = item
            present = sorted(members)
            ref = present[0]
            rb = members[ref]
            blk = lk.blocks[rb.j]
            span_all = (min(b.times[0][0] for b in members.values()),
                        max(b.times[-1][1] for b in members.values()))
            if w > 1:
                if len(present) == w:
                    base = min(b.index for b in members.values())
                    offs = [members[l].index - base for l in range(w)]
                    if skp_retake and aligned:
                        last_offs = offs
                    elif not aligned or offs != last_offs:
                        if self.pipe:
                            o = ",".join(map(str, offs))
                            self.side.append(Tx(span_all[0], span_all[1], f"Lanes aligned x{w} (offsets {o})",
                                                False, [("type", "lanes_aligned"), ("width", w), ("offsets", o)]))
                        aligned = True
                        skew_reported = False
                        last_offs = offs
                    skp_retake = all(blk.lanes[l].kind == "skp" for l in range(w))
                else:
                    absent = self.order[[l for l in range(w) if l not in members][0]]
                    if aligned or not skew_reported:
                        self.side.append(Tx(span_all[0], span_all[1], f"Lanes not aligned (lane {absent})", True,
                                            [("type", "lane_skew"), ("lane", absent), ("error", SKEW_TEXT)]))
                        skew_reported = True
                    if aligned:
                        aligned = False
                        do_break("unknown")
                    resync(blk, present)
                    if blk.kind == "data":
                        skip(blk)
                    continue
            # a complete round (SPEC §13.7)
            bad = [l for l in range(w) if blk.lanes[l].sh in (0, 3)]
            if bad:
                l = bad[0]
                shs = "0b" + format(blk.lanes[l].sh, "02b")
                p = self.order[l]
                f = [("sync_header", shs)] + ([("lane", p)] if self.bound > 1 else [])
                framing("sync_header", f, members[l].times[0][0], members[l].times[-1][1],
                        f"Framing error: sync header {shs}" + (f" (lane {p})" if self.bound > 1 else ""))
                resync(blk, present)
                if blk.stream_a >= 0:
                    skip(blk)
                continue
            if blk.kind != "data":
                os_kind = blk.lanes[ref].kind
                if self.pipe and w > 1:
                    for l in present[1:]:
                        got = blk.lanes[l].kind
                        diff = None if got == os_kind else (OS_NAME[os_kind], OS_NAME[got])
                        if diff is not None and mm_last.get(l) != diff:
                            b = members[l]
                            p, pr = self.order[l], self.order[ref]
                            self.side.append(Tx(b.times[0][0], b.times[-1][1],
                                                f"Lane {p} differs: {diff[1]}, lane {pr} {diff[0]}", True,
                                                [("type", "lane_mismatch"), ("lane", p), ("expected", diff[0]),
                                                 ("got", diff[1]), ("error", MISMATCH_TEXT)]))
                        mm_last[l] = diff
                if state == "stream":
                    framing("os_without_eds", [], rb.times[0][0], rb.times[-1][1],
                            "Framing error: ordered set block without EDS")
                state = {"sds": "stream", "skp": "join"}.get(os_kind, "none")
                if os_kind in ("ts1", "ts2") and not synced[ref]:
                    self.add_nd("unsynced", rb.times[0][0], rb.times[-1][1])
                else:
                    self.os_round(blk, members, rb, os_kind)
                resync(blk, present)
                continue
            # a data round (SPEC §13.8)
            if not all(synced):
                self.add_nd("unsynced", span_all[0], span_all[1])
                state = "none"
                skip(blk)
                continue
            if state == "eds":
                framing("data_after_eds", [], rb.times[0][0], rb.times[-1][1], "Framing error: data block after EDS")
                skip(blk)
                continue
            if state == "none":
                self.add_nd("no_stream", span_all[0], span_all[1])
                skip(blk)
                continue
            state = "stream"
            for s in range(16):
                st0 = min(members[l].times[s][0] for l in range(w))
                en0 = max(members[l].times[s][1] for l in range(w))
                for l in range(w):
                    self.times[blk.stream_a + s * w + l] = (st0, en0)
            hi = blk.stream_a + 16 * w
            last_hi = hi
            in_round = True
            while ui < len(units) and units[ui].b < hi:
                u = units[ui]
                ui += 1
                if state != "stream":
                    continue                      # after a framing error the round is not read
                if u.kind == "idle":
                    s, e = self.span(u.a, u.b)
                    self.flush_nd()
                    self.flush_pend()
                    if self._idle is not None:
                        self._idle = [self._idle[0] + u.info["n"], self._idle[1], e]
                    else:
                        self._idle = [u.info["n"], s, e]
                    continue
                if u.kind == "eds":
                    assert u.b == hi - 1
                    self.flush_idle()
                    self.flush_pend()
                    state = "eds"
                    continue
                if u.kind == "ferr":
                    s, e = self.span(u.a, u.a + u.info.get("span", 1) - 1)
                    framing(u.info["reason"], u.info.get("fields", []), s, e,
                            ferr_unit_label(u.info["reason"], u.info))
                    continue
                if u.kind == "tlp_cut":
                    self.flush_idle()
                    self.flush_pend()
                    s, e = self.span(u.a, u.b)
                    open_pkt = [u, s, e]
                    continue
                if u.kind == "tlp_lost":
                    self.flush_idle()
                    self.flush_pend()
                    continue
                self.packet(u)
            in_round = False
            if state != "stream":
                # the rest of the round after a framing error, and anything
                # that started in it, is not read
                while ui < len(units) and units[ui].a < hi:
                    ui += 1
        do_break(end_reason)

    def packet(self, u: Unit) -> None:
        s, e = self.span(u.a, u.b)
        if u.kind == "dllp":
            if self.pipe:
                self.emit(Tx(s, e, "DLLP frame (6 symbols)", False,
                             [("type", "dllp_frame"), ("short_label", "DLLP"), ("symbols", 6), ("end", "length")]))
            elif self.coalesce and L.coalesces(u):
                self.before_tx(keep_stretch=True)
                self._stretch.append(u)
            else:
                self.emit(L.dllp_tx(u, self))
            return
        assert u.kind == "tlp", u.kind
        if self.pipe:
            t: Tlp = u.info["tlp"]
            n = 4 * u.info["length"] - 2
            nul = u.info["end"] == EDB
            self.emit(Tx(s, e, f"TLP frame seq={t.seq} ({n} symbols" + (", EDB)" if nul else ")"), False,
                         [("type", "tlp_frame"), ("short_label", "TLP"), ("seq", t.seq), ("symbols", n),
                          ("end", "EDB" if nul else "length")]))
        else:
            self.emit(L.tlp_tx(u, self, self.seqs))

    # ── ordered set rounds (SPEC §13.5, §13.6, §13.10) ──
    def os_round(self, blk: LinkBlock, members: dict, rb: RxBlock, os_kind: str) -> None:
        lb = blk.lanes[rb.lane]
        s, e = rb.times[0][0], rb.times[-1][1]
        if os_kind == "unknown":
            self.emit(Tx(s, e, "Unknown ordered set", True,
                         [("type", "unknown_os"), ("symbol", h2(lb.plain[0])), ("error", UNKNOWN_OS_TEXT)]))
            return
        if not self.pipe:
            # §13.10: SKP does not end a stretch; the others do.
            if os_kind != "skp":
                self.before_tx()
            else:
                self.flush_nd()
            return
        if os_kind in ("ts1", "ts2", "eieos", "fts"):
            key = (os_kind, tuple(lb.plain[:14]) if os_kind in ("ts1", "ts2") else None,
                   self._lists(blk, members) if os_kind in ("ts1", "ts2") else None)
            self.flush_nd()
            self.flush_idle()
            if self.coalesce and self._pend is not None and self._pend["key"] == key:
                self._pend["count"] += 1
                self._pend["e"] = e
                return
            self.flush_pend()
            self._pend = dict(key=key, kind=os_kind, count=1, s=s, e=e, blk=blk, members=dict(members),
                              ref=rb.lane)
            if not self.coalesce:
                self.flush_pend()
            return
        if os_kind == "skp":
            self.emit(self.skp_tx(blk, members, rb, s, e))
        elif os_kind == "eios":
            self.emit(Tx(s, e, "EIOS", False, [("type", "eios")]))
        else:
            self.emit(Tx(s, e, "SDS", False, [("type", "sds")]))

    def _logical(self, p: int) -> int | None:
        """The logical lane physical lane p carries, None outside the link."""
        return self.order.index(p) if p in self.order else None

    def _entry(self, blk: LinkBlock, members: dict, p: int, pos: int) -> str:
        l = self._logical(p)
        if l is None or l not in members or blk.lanes[l].kind not in ("ts1", "ts2"):
            return "-"
        v = blk.lanes[l].plain[pos]
        return "PAD" if v == PAD3 else str(v)

    def _lists(self, blk: LinkBlock, members: dict) -> tuple | None:
        """§12.9: one entry per bound lane, in physical order."""
        if self.bound <= 1:
            return None
        return (tuple(self._entry(blk, members, p, 1) for p in range(self.bound)),
                tuple(self._entry(blk, members, p, 2) for p in range(self.bound)))

    def ts_tx(self, p: dict, count: int) -> Tx:
        blk, members, ref, kind = p["blk"], p["members"], p["ref"], p["kind"]
        q = blk.lanes[ref].plain
        rate, ctrl = q[4], q[5]
        gen = "gen3" if rate & 0x08 else ("gen2" if rate & 0x04 else "gen1")
        mult = f" ×{count}" if count > 1 else ""

        def num(v: int) -> str:
            return "PAD" if v == PAD3 else str(v)

        fields: list = [("type", kind), ("count", count)]
        if self.bound > 1:
            links, lanes = self._lists(blk, members)
            shown = [x for x in links if x != "-"]
            link_lbl = f"link={shown[0]}" if len(set(shown)) == 1 else f"links={','.join(links)}"
            lane_lbl = f"lanes={','.join(lanes)}"
            fields += [("links", ",".join(links)), ("lanes", ",".join(lanes))]
        else:
            link_lbl, lane_lbl = f"link={num(q[1])}", f"lane={num(q[2])}"
            fields += [("link", num(q[1])), ("lane", num(q[2]))]
        fields += [("n_fts", q[3]), ("rate_id", h2(rate)), ("training_control", h2(ctrl)),
                   ("hot_reset", bool(ctrl & 1)), ("disable_link", bool(ctrl & 2)),
                   ("loopback", bool(ctrl & 4)), ("disable_scrambling", bool(ctrl & 8)),
                   ("compliance_receive", bool(ctrl & 16))]
        label = f"{'TS1' if kind == 'ts1' else 'TS2'}{mult} {link_lbl} {lane_lbl} n_fts={q[3]} {gen}"
        if kind == "ts1":
            s6, s7, s8, s9 = q[6], q[7], q[8], q[9]
            ec = s6 & 3
            fields += [("ec", ec), ("reset_eieos_interval", bool(s6 & 4)), ("tx_preset", (s6 >> 3) & 0xF),
                       ("use_preset", bool(s6 & 0x80))]
            fields += [("fs", s7 & 0x3F), ("lf", s8 & 0x3F)] if ec == 1 else \
                [("pre_cursor", s7 & 0x3F), ("cursor", s8 & 0x3F)]
            par = 0
            for v in (s6, s7, s8, s9 & 0x7F):
                par ^= bin(v).count("1") & 1
            fields += [("post_cursor", s9 & 0x3F), ("reject_coefficients", bool(s9 & 0x40)),
                       ("parity_ok", par == (s9 >> 7))]
            label += f" EC={ec}"
        else:
            fields.append(("symbol6", h2(q[6])))
        return Tx(p["s"], p["e"], label, False, fields)

    def skp_tx(self, blk: LinkBlock, members: dict, rb: RxBlock, s: int, e: int) -> Tx:
        lb = blk.lanes[rb.lane]
        lfsr = f"0x{lb.info['lfsr']:06X}"
        if self.bound > 1:
            lg = [self._logical(p) for p in range(self.bound)]
            counts = [str(blk.lanes[l].info["n_aa"]) if (l is not None and l in members and
                                                        blk.lanes[l].kind == "skp") else "-"
                      for l in lg]
            shown = [c for c in counts if c != "-"]
            label = "SKP" if all(c == "12" for c in shown) else f"SKP ×{','.join(counts)}"
            return Tx(s, e, label, False, [("type", "skp"), ("skp_symbols", ",".join(counts)), ("lfsr", lfsr)])
        m = lb.info["n_aa"]
        return Tx(s, e, "SKP" if m == 12 else f"SKP ×{m}", False,
                  [("type", "skp"), ("skp_symbols", m), ("lfsr", lfsr)])


