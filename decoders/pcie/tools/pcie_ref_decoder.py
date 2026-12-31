#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Ferrite Engineering LLC
"""A small reference decoder for the PCIe PIPE and DLL decoders, written from
decoders/pcie/SPEC.md in the DECODING direction.

It exists for two jobs:

1. the expected output of the captured fixtures (fixtures/captured/), which
   have no encoder behind them;
2. a cross-check of the generator's own expectations (--cross-check in
   capture_check.py): two independent directions written by the same author
   catch the author's slips before the C decoders are compared at all.

It shares no code with pcie_fixture_lib.py (the encoder) and none with the
C decoders. Its CRCs are table-free reflected implementations and zlib, not
the encoder's bit-serial ones.

    python3 pcie_ref_decoder.py --vcd X.vcd --bindings X.bindings.json

The serial decoders (ferrite.pcie_serial, ferrite.pcie_serial_dll, SPEC §11)
are handled by the same entry point: runs, electrical idle, line rate, bits,
symbol alignment and 8b/10b decoding feed the same Pipeline. The 8b/10b
decode tables are built from the standard's sub-block tables (not from an
encoder) and checked against protocol-notes §9 at import.
"""

from __future__ import annotations

import argparse
import json
import sys
import zlib

K_NAMES = {0xBC: "COM", 0xFB: "STP", 0x5C: "SDP", 0xFD: "END", 0xFE: "EDB", 0xF7: "PAD",
           0x1C: "SKP", 0x3C: "FTS", 0x7C: "IDL", 0xFC: "EIE"}
COM, STP, SDP, END, EDB, PAD, SKP, FTS, IDL, EIE = (0xBC, 0xFB, 0x5C, 0xFD, 0xFE, 0xF7, 0x1C,
                                                    0x3C, 0x7C, 0xFC)

ERROR_TEXT = {  # SPEC §10.1
    "invalid_k": "Not a PCIe control symbol.",
    "unexpected_k": "A control symbol appeared outside an ordered set or packet.",
    "truncated": "The packet ended without END or EDB.",
    "unmatched_end": "END or EDB arrived with no packet open.",
    "k_in_packet": "A control symbol other than END or EDB appeared inside a packet.",
    "stray_data": "Data outside a packet or ordered set; logical idle is 0x00.",
    "unknown_os": "COM was not followed by a recognised ordered set.",
    "unknown_value": "The data or datak bus carries X or Z.",
    "dllp_length": "A DLLP is 6 symbols between SDP and END.",
    "dllp_edb": "A DLLP cannot be ended by EDB.",
    "reserved": "This DLLP type is reserved in PCIe Gen1 and Gen2.",
    "dllp_crc": "DLLP CRC-16 does not match its contents.",
    "tlp_length": "A TLP body is at least 18 symbols, and a multiple of 4 between the sequence number and the LCRC.",
    "tlp_edb": "A TLP ended by EDB must carry the inverted LCRC of a nullified TLP.",
    "tlp_lcrc": "TLP LCRC does not match its contents.",
    "tlp_length_mismatch": "The header Length field does not match the framed payload.",
    "tlp_sequence": "The sequence number is neither the next expected one nor a replay.",
}
RXSTATUS_ERROR = {4: "8b/10b decode error reported by the PHY.", 5: "Elastic buffer overflow reported by the PHY.",
                  6: "Elastic buffer underflow reported by the PHY.", 7: "Disparity error reported by the PHY."}


# ── CRCs (reflected forms; protocol-notes §6 and §7) ─────────────────────────

def crc16_reflected(data: bytes) -> int:
    c = 0xFFFF
    for b in data:
        c ^= b
        for _ in range(8):
            c = (c >> 1) ^ 0xD008 if c & 1 else c >> 1
    return c ^ 0xFFFF


def dllp_crc_ok(body6: bytes) -> bool:
    c = crc16_reflected(body6[:4])
    return bytes([c & 0xFF, c >> 8]) == body6[4:6]


def dllp_crc_of(body4: bytes) -> bytes:
    c = crc16_reflected(body4)
    return bytes([c & 0xFF, c >> 8])


def lcrc_of(data: bytes) -> bytes:
    return zlib.crc32(data).to_bytes(4, "little")


def hx(bs: bytes) -> str:
    return "0x" + bs.hex().upper()


def h2(b: int) -> str:
    return f"0x{b:02X}"


# ── VCD + host model ─────────────────────────────────────────────────────────

def read_vcd(path: str, wanted: dict[str, str]):
    """Returns (fs_per_tick, end_time, {logical: [(time, bits)]})."""
    units = {"s": 0, "ms": -3, "us": -6, "ns": -9, "ps": -12, "fs": -15}
    with open(path, encoding="utf-8") as f:
        toks = f.read().split()
    i = 0
    scope: list[str] = []
    fpt = 10 ** 6
    var_of_id: dict[str, list[tuple[str, int]]] = {}
    want_path = {}
    for logical, p in wanted.items():
        base, _, rng = p.partition("[")
        want_path[logical] = (base, ("[" + rng) if rng else None)
    while i < len(toks):
        t = toks[i]
        if t == "$timescale":
            j = i + 1
            spec = ""
            while toks[j] != "$end":
                spec += toks[j]
                j += 1
            num = "".join(c for c in spec if c.isdigit())
            unit = spec[len(num):]
            fpt = int(num) * 10 ** (units[unit] + 15)
            i = j + 1
        elif t == "$scope":
            scope.append(toks[i + 2])
            i += 4
        elif t == "$upscope":
            scope.pop()
            i += 2
        elif t == "$var":
            width = int(toks[i + 2])
            code = toks[i + 3]
            name = toks[i + 4]
            j = i + 5
            rng = ""
            while toks[j] != "$end":
                rng += toks[j]
                j += 1
            if "[" in name:
                name, _, r = name.partition("[")
                rng = "[" + r + rng
            full = ".".join(scope + [name])
            for logical, (base, r) in want_path.items():
                if full == base and (r is None or r == rng):
                    var_of_id.setdefault(code, []).append((logical, width))
            i = j + 1
        elif t == "$enddefinitions":
            i += 2
            break
        else:
            i += 1
    changes: dict[str, list[tuple[int, str]]] = {k: [] for k in wanted}
    widths = {}
    for code, lst in var_of_id.items():
        for logical, w in lst:
            widths[logical] = w
    now = 0
    end = 0
    while i < len(toks):
        t = toks[i]
        if t[0] == "#":
            now = int(t[1:])
            end = max(end, now)
            i += 1
            continue
        if t[0] == "$":
            i += 1
            continue
        if t[0] in "bB":
            val, code = t[1:], toks[i + 1]
            i += 2
        else:
            val, code = t[0], t[1:]
            i += 1
        for logical, w in var_of_id.get(code, []):
            v = val.lower()
            if len(v) < w:
                v = (v[0] if v[0] in "xz" else "0") * (w - len(v)) + v
            changes[logical].append((now, v))
    return fpt, end, changes, widths


def host_samples(changes: dict, end: int):
    stamps = sorted({t for lst in changes.values() for t, _ in lst if t < end})
    idx = {k: 0 for k in changes}
    cur: dict[str, str] = {}
    for t in stamps:
        for k, lst in changes.items():
            while idx[k] < len(lst) and lst[idx[k]][0] <= t:
                cur[k] = lst[idx[k]][1]
                idx[k] += 1
        yield t, dict(cur)


# ── the decoder ──────────────────────────────────────────────────────────────

class Lfsr:
    """Byte-parallel form of the scrambler: key = bitrev8(lfsr[15:8]),
    then 8 serial steps (protocol-notes §3, pcieVHost's byte form)."""

    def __init__(self) -> None:
        self.r = 0xFFFF

    def next_key(self) -> int:
        hi = (self.r >> 8) & 0xFF
        key = int(f"{hi:08b}"[::-1], 2)
        for _ in range(8):
            m = self.r & 0x8000
            self.r = (self.r << 1) & 0xFFFF
            if m:
                self.r ^= 0x0039
        return key


class Tx:
    __slots__ = ("start", "end", "label", "err", "fields", "rec")

    def __init__(self, start, end, label, err, fields, rec=None):
        self.start, self.end, self.label, self.err, self.fields = start, end, label, err, fields
        self.rec = rec  # SPEC §14: the `pcie.tlp` record that goes with a TLP, or None


# ── SPEC §14: `pcie.tlp` records (docs/streams/pcie.tlp.md) ──────────────────
# Written from the stream document, field by field: the TLP is what follows
# the 2-byte sequence number and precedes the 4-byte LCRC (when the packet
# was ended; a cut one has no LCRC to strip), at most the longest TLP.

TLP_MAX_BYTES = 16 + 4096 + 4   # 4-DW header, 1024 DW of data, ECRC


def tlp_rec(body: bytes, ended: bool, lcrc_ok: bool, nullified: bool, replay: bool,
            truncated: bool) -> dict:
    b0 = body[0] if len(body) > 0 else 0
    b1 = body[1] if len(body) > 1 else 0
    tlp = body[2:-4] if ended else body[2:]
    if len(tlp) > TLP_MAX_BYTES:
        tlp, truncated = tlp[:TLP_MAX_BYTES], True
    return {"bytes": tlp, "seq": ((b0 & 0xF) << 8) | b1, "lcrc_ok": lcrc_ok, "nullified": nullified,
            "replay": replay, "truncated": truncated}


class Pipeline:
    def __init__(self, kind: str, mode: str, coalesce: bool, show_idle: bool) -> None:
        self.kind = kind            # "pipe" or "dll"
        self.mode = mode            # "off" or "on"
        self.coalesce = coalesce
        self.show_idle = show_idle
        self.out: list[Tx] = []
        self.lfsr = Lfsr()
        self.synced = False
        self.state = "idle"
        self.os: list = []          # [(byte, k, s, d)] incl. COM
        self.os_kind = None
        self.pkt: list = []
        self.pkt_start = None
        self.pkt_kind = None
        self.run = None             # pending coalesced OS run
        self.idle_run = None
        self.stray_run = None
        self.xz_run = None
        self.next_seq = None
        self.valid_close = None     # span of a packet with good CRC just closed
        self.ds_seen = False
        self.last_sym = None
        self.stretch: list = []     # SPEC §8.3: coalescing DLLPs not yet reported (dll)

    # emission helpers
    def emit(self, tx: Tx) -> None:
        """A transaction of this pipeline: it ends a stretch of coalescing
        DLLPs first (SPEC §8.3)."""
        if self.stretch:
            self.end_stretch()
        self.out.append(tx)

    def emit_external(self, tx: Tx) -> None:
        """Edge-level and line-level transactions (SPEC §4.6, §11.8) keep
        their place but end nothing."""
        self.out.append(tx)

    def end_stretch(self) -> None:
        """SPEC §8.3: cut the stretch into units from its first DLLP (an
        InitFC triplet when the next three make one, else one DLLP), then
        report each run of identical units as one transaction."""
        st, self.stretch = self.stretch, []
        units = []
        i = 0
        while i < len(st):
            if i + 3 <= len(st) and initfc_triplet([d[0] for d in st[i:i + 3]]):
                units.append(st[i:i + 3])
                i += 3
            else:
                units.append(st[i:i + 1])
                i += 1
        runs: list = []
        for u in units:
            key = tuple(d[0] for d in u)
            if runs and runs[-1][0] == key:
                runs[-1][1].append(u)
            else:
                runs.append((key, [u]))
        for key, us in runs:
            self.out.append(dllp_run_tx(key, len(us), us[0][0][1], us[-1][-1][2]))

    def end_runs(self, keep_os_run: bool = False) -> None:
        if self.idle_run:
            a, b, n = self.idle_run
            self.idle_run = None
            if self.kind == "pipe" and self.show_idle:
                self.emit(Tx(a, b, f"Idle ×{n}" if n > 1 else "Idle", False, [("type", "idle"), ("symbols", n)]))
        if self.stray_run:
            a, b, n, first = self.stray_run
            self.stray_run = None
            self.emit(Tx(a, b, "Data outside a packet", True,
                         [("type", "stray_data"), ("symbols", n), ("first", h2(first)),
                          ("error", ERROR_TEXT["stray_data"])]))
        if not keep_os_run:
            self.end_os_run()

    def end_os_run(self) -> None:
        if self.run is None:
            return
        r = self.run
        self.run = None
        if self.kind != "pipe":
            return
        kind, ident, a, b, count = r["kind"], r["ident"], r["a"], r["b"], r["count"]
        if kind in ("ts1", "ts2"):
            syms = ident
            link = "PAD" if syms[0] == (PAD, True) else str(syms[0][0])
            lane = "PAD" if syms[1] == (PAD, True) else str(syms[1][0])
            nfts, rate, ctrl = syms[2][0], syms[3][0], syms[4][0]
            mult = f" ×{count}" if count > 1 else ""
            label = f"{kind.upper()}{mult} link={link} lane={lane} n_fts={nfts} " + \
                    ("gen2" if rate & 4 else "gen1")
            self.emit(Tx(a, b, label, False,
                         [("type", kind), ("count", count), ("link", link), ("lane", lane),
                          ("n_fts", nfts), ("rate_id", h2(rate)), ("training_control", h2(ctrl)),
                          ("hot_reset", bool(ctrl & 1)), ("disable_link", bool(ctrl & 2)),
                          ("loopback", bool(ctrl & 4)), ("disable_scrambling", bool(ctrl & 8)),
                          ("compliance_receive", bool(ctrl & 16))]))
        else:
            name = kind.upper()
            label = f"{name} ×{count}" if count > 1 else name
            self.emit(Tx(a, b, label, False, [("type", kind), ("count", count)]))

    # edge-level events
    def gate(self, reason: str) -> None:
        self.end_stretch()          # a break (SPEC §8.3)
        self.end_xz()
        if self.state == "os":      # §10.8 item 1
            o = self.os
            if self.os_kind == "skp" and len(o) > 1:
                self.os_done()
            else:
                self.end_os_run()
                self.emit(Tx(o[0][2], o[-1][3], "Unknown ordered set", True,
                             [("type", "unknown_os"), ("symbol", h2(o[-1][0])),
                              ("error", ERROR_TEXT["unknown_os"])]))
                self.state = "idle"
        self.end_runs()
        if self.state == "pkt":
            self.truncate(reason)
        self.state = "idle"
        self.os = []

    def xz_edge(self, a: int, b: int) -> None:
        self.end_stretch()
        self.end_runs()
        if self.state == "pkt":
            self.pkt = []
        self.state = "idle"
        self.os = []
        if self.xz_run:
            self.xz_run[1] = b
            self.xz_run[2] += 1
        else:
            self.xz_run = [a, b, 1]

    def end_xz(self) -> None:
        if self.xz_run:
            a, b, n = self.xz_run
            self.xz_run = None
            self.emit(Tx(a, b, "X/Z on data", True, [("type", "unknown_value"), ("edges", n),
                                                     ("error", ERROR_TEXT["unknown_value"])]))

    def truncate(self, by: str) -> None:
        a = self.pkt_start[0]
        b = self.pkt[-1][2] if self.pkt else self.pkt_start[1]
        rec = None
        if self.kind == "dll" and self.pkt_kind == "tlp":
            rec = tlp_rec(bytes(x[0] for x in self.pkt), False, False, False, False, True)
        self.emit(Tx(a, b, f"Packet truncated by {by}", True,
                     [("type", "truncated"), ("packet", self.pkt_kind), ("symbols", len(self.pkt)),
                      ("error", ERROR_TEXT["truncated"])], rec))
        self.pkt = []
        self.state = "idle"

    # symbols
    def symbol(self, byte: int, k: bool, s: int, d: int) -> None:
        self.end_xz()
        self.valid_close = None
        self.last_sym = (s, s + d)
        # descrambler bookkeeping
        # §10.3: every ordered-set symbol bypasses (TS 1-15, EIEOS 15).
        bypass = self.state == "os" and (
            self.os_kind == "ts" or (self.os_kind is None and len(self.os) == 1 and (not k or byte == PAD))
            or (self.os_kind == "eieos" and len(self.os) == 15))
        if k and byte == COM:
            self.lfsr = Lfsr()
            self.synced = True
            key = None
        elif k and byte == SKP:
            key = None
        else:
            key = self.lfsr.next_key()
        if not k and self.mode == "on":
            if not self.synced:
                return
            if not bypass:
                byte ^= key
        self.process(byte, k, s, d)

    def process(self, byte: int, k: bool, s: int, d: int) -> None:
        e = s + d
        if self.state == "os":
            if self.os_step(byte, k, s, e):
                return
        if self.state == "pkt":
            if k and byte in (END, EDB):
                self.close_packet(byte, e)
                return
            if k and byte in (STP, SDP):
                self.truncate("STP" if byte == STP else "SDP")
                self.open_packet(byte, s, e)
                return
            if k and byte == COM:
                self.truncate("COM")
                self.start_os(s, e)
                return
            if k and byte not in K_NAMES:
                self.emit(Tx(s, e, f"Invalid K symbol {h2(byte)}", True,
                             [("type", "invalid_k"), ("symbol", h2(byte)), ("error", ERROR_TEXT["invalid_k"])]))
                self.pkt = []
                self.state = "idle"
                return
            if k:
                self.emit(Tx(s, e, f"Invalid K symbol in packet {h2(byte)}", True,
                             [("type", "k_in_packet"), ("symbol", h2(byte)),
                              ("error", ERROR_TEXT["k_in_packet"])]))
                self.pkt = []
                self.state = "idle"
                return
            self.pkt.append((byte, s, e))
            return
        # outside
        if not k:
            if byte == 0:
                self.end_runs_except("idle")
                if self.idle_run:
                    self.idle_run[1] = e
                    self.idle_run[2] += 1
                else:
                    self.idle_run = [s, e, 1]
                return
            self.end_runs_except("stray")
            if self.stray_run:
                self.stray_run[1] = e
                self.stray_run[2] += 1
            else:
                self.stray_run = [s, e, 1, byte]
            return
        self.end_runs(keep_os_run=(byte == COM))
        if byte == COM:
            self.start_os(s, e)
        elif byte in (STP, SDP):
            self.end_os_run()
            self.open_packet(byte, s, e)
        elif byte in (END, EDB):
            self.end_os_run()
            self.emit(Tx(s, e, f"{K_NAMES[byte]} without start", True,
                         [("type", "unmatched_end"), ("error", ERROR_TEXT["unmatched_end"])]))
        elif byte not in K_NAMES:
            self.end_os_run()
            self.emit(Tx(s, e, f"Invalid K symbol {h2(byte)}", True,
                         [("type", "invalid_k"), ("symbol", h2(byte)), ("error", ERROR_TEXT["invalid_k"])]))
        else:
            self.end_os_run()   # a lone PAD/SKP/FTS/IDL/EIE outside (§10.2)
            self.emit(Tx(s, e, f"Unexpected K symbol {h2(byte)}", True,
                         [("type", "unexpected_k"), ("symbol", h2(byte)), ("error", ERROR_TEXT["unexpected_k"])]))

    def end_runs_except(self, keep: str) -> None:
        if keep != "idle" and self.idle_run:
            ir = self.idle_run
            self.idle_run = None
            if self.kind == "pipe" and self.show_idle:
                self.emit(Tx(ir[0], ir[1], f"Idle ×{ir[2]}" if ir[2] > 1 else "Idle", False,
                             [("type", "idle"), ("symbols", ir[2])]))
        if keep != "stray" and self.stray_run:
            a, b, n, first = self.stray_run
            self.stray_run = None
            self.emit(Tx(a, b, "Data outside a packet", True,
                         [("type", "stray_data"), ("symbols", n), ("first", h2(first)),
                          ("error", ERROR_TEXT["stray_data"])]))
        self.end_os_run()

    # ordered sets
    def start_os(self, s: int, e: int) -> None:
        self.state = "os"
        self.os = [(COM, True, s, e)]
        self.os_kind = None

    def os_step(self, byte: int, k: bool, s: int, e: int) -> bool:
        """True if the symbol was consumed by the ordered set."""
        os = self.os
        if len(os) == 1:
            if not k or byte == PAD:
                self.os_kind = "ts"
            elif byte == SKP:
                self.os_kind = "skp"
            elif byte == FTS:
                self.os_kind = "fts"
            elif byte == IDL:
                self.os_kind = "eios"
            elif byte == EIE:
                self.os_kind = "eieos"
            else:
                self.os_unknown(byte, e)
                self.state = "idle"
                return True     # §5.3: the misfit is consumed; resume at the next symbol
        kind = self.os_kind
        if kind == "skp":
            if k and byte == SKP:
                os.append((byte, k, s, e))
                if len(os) == 6:
                    self.os_done()
                return True
            self.os_done()
            return False
        os.append((byte, k, s, e))
        if kind == "ts":
            if len(os) == 16:
                self.os_done()
            return True
        need = {"fts": [FTS] * 3, "eios": [IDL] * 3, "eieos": [EIE] * 14}[kind]
        pos = len(os) - 1
        if kind == "eieos" and pos == 15:
            if not k and byte == 0x4A:
                self.os_done()
            else:
                os.pop()
                self.os_unknown(byte, e)
                self.state = "idle"
            return True
        if not (k and byte == need[pos - 1]):
            os.pop()
            self.os_unknown(byte, e)
            self.state = "idle"
            return True         # §5.3: consumed as the unknown_os symbol
        if kind != "eieos" and pos == 3:
            self.os_done()
        return True

    def os_unknown(self, sym: int, e: int) -> None:
        self.end_os_run()
        self.emit(Tx(self.os[0][2], e, "Unknown ordered set", True,
                     [("type", "unknown_os"), ("symbol", h2(sym)), ("error", ERROR_TEXT["unknown_os"])]))

    def os_done(self) -> None:
        if self.os_kind != "skp":
            self.end_stretch()      # SPEC §8.3: every ordered set but SKP ends a stretch
        os = self.os
        self.state = "idle"
        a, b = os[0][2], os[-1][3]
        kind = self.os_kind
        if kind == "ts":
            ident = tuple((x[0], x[1]) for x in os[1:16])
            sym6 = os[6][0] if not os[6][1] else None
            if sym6 == 0x4A:
                kind = "ts1"
            elif sym6 == 0x45:
                kind = "ts2"
            else:
                self.os_unknown(os[6][0], b)
                return
            if ident[4][0] & 0x08 and not self.ds_seen:
                self.ds_seen = (a, b)
            self.add_run(kind, ident, a, b)
        elif kind in ("fts", "eieos"):
            self.add_run(kind, None, a, b)
        elif kind == "skp":
            self.end_os_run()
            n = len(os) - 1
            if self.kind == "pipe":
                self.emit(Tx(a, b, "SKP" if n == 3 else f"SKP ×{n}", False,
                             [("type", "skp"), ("skp_symbols", n)]))
        elif kind == "eios":
            self.end_os_run()
            if self.kind == "pipe":
                self.emit(Tx(a, b, "EIOS", False, [("type", "eios")]))

    def add_run(self, kind, ident, a, b) -> None:
        # Anything processed between two ordered sets has already ended the
        # run (end_runs / end_os_run), so a live run is always adjacent.
        r = self.run
        if self.coalesce and r and r["kind"] == kind and r["ident"] == ident:
            r["b"] = b
            r["count"] += 1
        else:
            self.end_os_run()
            self.run = dict(kind=kind, ident=ident, a=a, b=b, count=1)
        if not self.coalesce:
            self.end_os_run()

    # packets
    def open_packet(self, byte: int, s: int, e: int) -> None:
        self.state = "pkt"
        self.pkt = []
        self.pkt_start = (s, e)
        self.pkt_kind = "tlp" if byte == STP else "dllp"

    def close_packet(self, endsym: int, e: int) -> None:
        body = bytes(x[0] for x in self.pkt)
        a = self.pkt_start[0]
        kind = self.pkt_kind
        self.state = "idle"
        self.pkt = []
        endname = "END" if endsym == END else "EDB"
        if kind == "dllp":
            valid = endsym == END and len(body) == 6 and dllp_crc_ok(body)
        else:
            valid = endsym == END and len(body) >= 6 and lcrc_of(body[:-4]) == body[-4:]
        if valid:
            self.valid_close = (a, e)
        if kind == "dllp" and endsym == EDB:
            self.emit(Tx(a, e, "DLLP ended by EDB", True,
                         [("type", "dllp_edb"), ("symbols", len(body)), ("error", ERROR_TEXT["dllp_edb"])]))
            return
        if self.kind == "pipe":
            n = len(body)
            if kind == "dllp":
                self.emit(Tx(a, e, f"DLLP frame ({n} symbols)", False,
                             [("type", "dllp_frame"), ("short_label", "DLLP"), ("symbols", n),
                              ("end", endname)]))
            else:
                tail = "" if endname == "END" else ", EDB"
                if n >= 2:
                    seq = ((body[0] & 0xF) << 8) | body[1]
                    self.emit(Tx(a, e, f"TLP frame seq={seq} ({n} symbols{tail})", False,
                                 [("type", "tlp_frame"), ("short_label", "TLP"), ("seq", seq),
                                  ("symbols", n), ("end", endname)]))
                else:
                    self.emit(Tx(a, e, f"TLP frame ({n} symbols{tail})", False,
                                 [("type", "tlp_frame"), ("short_label", "TLP"), ("symbols", n),
                                  ("end", endname)]))
            return
        if kind == "dllp":
            tx = decode_dllp(body, a, e)
            if self.coalesce and not tx.err:
                self.stretch.append((body, a, e))   # SPEC §8.3: a good DLLP of a known type
            else:
                self.emit(tx)
        else:
            self.emit(self.decode_tlp(body, endsym, a, e))

    def decode_tlp(self, body: bytes, endsym: int, a: int, e: int) -> Tx:
        n = len(body)
        if n < 18 or (n - 6) % 4:
            return Tx(a, e, f"TLP length {n} symbols is not valid", True,
                      [("type", "tlp_length"), ("symbols", n), ("error", ERROR_TEXT["tlp_length"])])
        seq = ((body[0] & 0xF) << 8) | body[1]
        tlp, lcrc = body[2:-4], body[-4:]
        good = lcrc_of(body[:-4])
        b0 = tlp[0]
        fmt, typ = b0 >> 5, b0 & 0x1F
        length = ((tlp[2] & 3) << 8) | tlp[3] or 1024
        td, ep, tc = bool(tlp[2] & 0x80), bool(tlp[2] & 0x40), (tlp[1] >> 4) & 7
        name = tlp_name(fmt, typ, b0)
        base = [("seq", seq), ("tlp", name), ("length_dw", length), ("tc", tc), ("td", td),
                ("ep", ep), ("bytes", len(tlp)), ("lcrc", hx(lcrc))]
        if endsym == EDB:
            rec = tlp_rec(body, True, lcrc == good, True, False, False)
            if lcrc == bytes(x ^ 0xFF for x in good):
                return Tx(a, e, f"Nullified TLP seq={seq} {name}", False, [("type", "tlp_nullified")] + base,
                          rec)
            return Tx(a, e, f"TLP ended by EDB seq={seq}", True,
                      [("type", "tlp_edb"), ("seq", seq), ("bytes", len(tlp)), ("error", ERROR_TEXT["tlp_edb"])],
                      rec)
        hdr = 4 if fmt & 1 else 3
        extra_dw = 4 * hdr + (4 if td else 0)
        if fmt & 2:
            length_ok = len(tlp) - extra_dw == 4 * length
        else:
            length_ok = len(tlp) == extra_dw
        label = f"TLP seq={seq} {name} len={length}"
        extra = []
        errs = []
        replay = False
        if lcrc != good:
            label += " LCRC mismatch"
            extra += [("expected_lcrc", hx(good))]
            errs.append(ERROR_TEXT["tlp_lcrc"])
        if not length_ok:
            label += " length mismatch"
            errs.append(ERROR_TEXT["tlp_length_mismatch"])
        if lcrc == good:
            if self.next_seq is None:
                self.next_seq = (seq + 1) % 4096
            elif seq == self.next_seq:
                self.next_seq = (seq + 1) % 4096
            elif 1 <= (self.next_seq - seq) % 4096 <= 2048:
                label += " (replay)"
                replay = True
            else:
                label += " sequence error"
                extra += [("expected_seq", self.next_seq)]
                errs.append(ERROR_TEXT["tlp_sequence"])
                self.next_seq = (seq + 1) % 4096
        if errs:
            extra.append(("error", " ".join(errs)))
        return Tx(a, e, label, bool(errs), [("type", "tlp")] + base + [("replay", replay)] + extra,
                  tlp_rec(body, True, lcrc == good, False, replay, False))

    def flush(self) -> None:
        """SPEC §10.6 order: open OS, runs, open packet, stray/X-Z runs."""
        if self.state == "os":
            complete = (self.os_kind == "skp" and len(self.os) > 1) or \
                (self.os_kind in ("fts", "eios") and len(self.os) == 4) or len(self.os) == 16
            if complete:
                self.os_done()
            else:
                self.end_os_run()
                o = self.os
                self.emit(Tx(o[0][2], o[-1][3], "Unknown ordered set", True,
                             [("type", "unknown_os"), ("symbol", h2(o[-1][0])), ("error", ERROR_TEXT["unknown_os"])]))
                self.state = "idle"
        self.end_os_run()
        self.end_stretch()
        if self.idle_run:
            self.end_runs_except("stray")
        if self.state == "pkt":
            self.truncate("end of trace")
        self.end_runs()
        self.end_xz()


def tlp_name(fmt: int, typ: int, b0: int) -> str:
    table = {(0, 0): "MRd32", (1, 0): "MRd64", (0, 1): "MRdLk32", (1, 1): "MRdLk64",
             (2, 0): "MWr32", (3, 0): "MWr64", (0, 2): "IORd", (2, 2): "IOWr",
             (0, 4): "CfgRd0", (2, 4): "CfgWr0", (0, 5): "CfgRd1", (2, 5): "CfgWr1",
             (0, 10): "Cpl", (2, 10): "CplD", (0, 11): "CplLk", (2, 11): "CplDLk"}
    if (fmt, typ) in table:
        return table[(fmt, typ)]
    if typ >> 3 == 0b10 and fmt in (1, 3):
        return "Msg" if fmt == 1 else "MsgD"
    return f"Type {h2(b0)}"


def decode_dllp(body: bytes, a: int, e: int) -> Tx:
    if len(body) != 6:
        return Tx(a, e, f"DLLP length {len(body)}, expected 6", True,
                  [("type", "dllp_length"), ("symbols", len(body)), ("error", ERROR_TEXT["dllp_length"])])
    b0, b1, b2, b3 = body[:4]
    err = False
    fc = {0x4: ("InitFC1-P", "initfc1_p"), 0x5: ("InitFC1-NP", "initfc1_np"), 0x6: ("InitFC1-Cpl", "initfc1_cpl"),
          0xC: ("InitFC2-P", "initfc2_p"), 0xD: ("InitFC2-NP", "initfc2_np"), 0xE: ("InitFC2-Cpl", "initfc2_cpl"),
          0x8: ("UpdateFC-P", "updatefc_p"), 0x9: ("UpdateFC-NP", "updatefc_np"),
          0xA: ("UpdateFC-Cpl", "updatefc_cpl")}
    pm = {0x20: ("PM_Enter_L1", "pm_enter_l1"), 0x21: ("PM_Enter_L23", "pm_enter_l23"),
          0x23: ("PM_Active_State_Request_L1", "pm_as_request_l1"), 0x24: ("PM_Request_Ack", "pm_request_ack")}
    # Short forms (SPEC §9.1): the flow-control name with InitFC/UpdateFC
    # abbreviated, the PM DLLPs by their state.
    pm_short = {0x20: "PM L1", 0x21: "PM L23", 0x23: "PM ASL1", 0x24: "PM Ack"}
    if b0 in (0x00, 0x10):
        seq = ((b2 & 0xF) << 8) | b3
        name = "Ack" if b0 == 0 else "Nak"
        label, typ, f = (f"{name} seq={seq}", "ack" if b0 == 0 else "nak", [("seq", seq)])
        short = f"{name} {seq}"
    elif b0 in pm:
        label, typ, f = pm[b0][0], pm[b0][1], []
        short = pm_short[b0]
    elif b0 == 0x30:
        p = hx(body[1:4])
        label, typ, f = f"Vendor {p}", "vendor", [("payload", p)]
        short = "Vendor"
    elif (b0 >> 4) in fc and not b0 & 0x08:
        vc, hdr, data = b0 & 7, ((b1 & 0x3F) << 2) | (b2 >> 6), ((b2 & 0xF) << 8) | b3
        name, typ = fc[b0 >> 4]
        label, f = f"{name} VC{vc} H={hdr} D={data}", [("vc", vc), ("hdr_fc", hdr), ("data_fc", data)]
        short = name.replace("InitFC", "IFC").replace("UpdateFC", "UFC")
    else:
        label, typ, f, err = f"Reserved DLLP {h2(b0)}", "reserved", [("byte0", h2(b0))], True
        short = "Rsvd"
    fields = [("type", typ), ("short_label", short)] + f + [("crc", hx(body[4:6]))]
    if not dllp_crc_ok(body):
        label += " CRC mismatch"
        err = True
        text = ERROR_TEXT["dllp_crc"]
        if typ == "reserved":
            text = ERROR_TEXT["reserved"] + " " + text
        fields += [("expected_crc", hx(dllp_crc_of(body[:4]))), ("error", text)]
    elif typ == "reserved":
        fields += [("error", ERROR_TEXT["reserved"])]
    return Tx(a, e, label, err, fields)


INITFC = {0x4: (1, "P"), 0x5: (1, "NP"), 0x6: (1, "Cpl"), 0xC: (2, "P"), 0xD: (2, "NP"), 0xE: (2, "Cpl")}


def initfc_triplet(bodies: list) -> bool:
    """SPEC §8.3: InitFC1-P, -NP and -Cpl (or the three InitFC2) in any
    order, one VC."""
    seen = []
    for b in bodies:
        if b[0] & 0x08 or (b[0] >> 4) not in INITFC:
            return False
        level, slot = INITFC[b[0] >> 4]
        seen.append((level, b[0] & 7, slot))
    return len({(lv, vc) for lv, vc, _ in seen}) == 1 and sorted(sl for _, _, sl in seen) == ["Cpl", "NP", "P"]


def dllp_run_tx(key: tuple, n: int, a: int, e: int) -> Tx:
    """One run of SPEC §8.3: `n` copies of the unit `key` (one DLLP body, or
    a triplet's three)."""
    times = f" ×{n}" if n > 1 else ""
    count = [("count", n)] if n > 1 else []
    if len(key) == 1:
        tx = decode_dllp(key[0], a, e)
        name, _, rest = tx.label.partition(" ")
        label = name + times + (" " + rest if rest else "")
        f = tx.fields
        assert f[1][0] == "short_label"
        fields = f[:1] + [("short_label", f[1][1] + times)] + count + f[2:]
        return Tx(a, e, label, False, fields)
    level = INITFC[key[0][0] >> 4][0]
    vc = key[0][0] & 7
    by = {INITFC[b[0] >> 4][1]: b for b in key}
    cred = {}
    for slot, b in by.items():
        cred[slot] = (((b[1] & 0x3F) << 2) | (b[2] >> 6), ((b[2] & 0xF) << 8) | b[3])
    parts = ", ".join(f"{sl} H={cred[sl][0]} D={cred[sl][1]}" for sl in ("P", "NP", "Cpl"))
    fields = [("type", f"initfc{level}"), ("short_label", f"IFC{level}{times}")] + count + [("vc", vc)]
    for sl in ("P", "NP", "Cpl"):
        fields += [(f"{sl.lower()}_hdr_fc", cred[sl][0]), (f"{sl.lower()}_data_fc", cred[sl][1])]
    fields.append(("crc", ",".join(hx(by[sl][4:6]) for sl in ("P", "NP", "Cpl"))))
    return Tx(a, e, f"InitFC{level}{times} VC{vc} {parts}", False, fields)


class Scrambler:
    """SPEC §5.5: the scrambling-mode lock, shared by the PIPE and serial
    paths. Owns the `off` and `on` pipelines and the buffered output."""

    CEILING = 4096

    def __init__(self, kind: str, mode: str, coalesce: bool, show_idle: bool) -> None:
        mk = lambda m: Pipeline(kind, m, coalesce, show_idle)  # noqa: E731
        self.pipes = {"off": mk("off"), "on": mk("on")} if mode == "auto" else {mode: mk(mode)}
        self.locked = None if mode == "auto" else mode
        self.final: list[Tx] = []

    def _lock(self, view: str, span, why: str = "detected") -> None:
        self.locked = view
        self.final.extend(self.pipes[view].out)
        self.pipes[view].out = []
        if span is not None:
            self.final.append(Tx(span[0], span[1], f"Scrambling: {view} ({why})", False,
                                 [("type", "scrambling_detected"), ("mode", view)]))
        for k in list(self.pipes):
            if k != view:
                del self.pipes[k]

    def _undetermined(self) -> None:
        off = self.pipes["off"]
        if off.out:
            last = off.out[-1]
            span = (last.start, last.end)
        else:
            span = off.last_sym or (0, 0)
        self._lock("off", span, "undetermined")

    def poll(self) -> None:
        if self.locked is not None:
            return
        off, on = self.pipes["off"], self.pipes["on"]
        if off.ds_seen:
            self._lock("off", off.ds_seen, "training sets")
        elif off.valid_close or on.valid_close:
            v = "off" if off.valid_close else "on"
            self._lock(v, self.pipes[v].valid_close)
        elif len(off.out) >= self.CEILING:
            self._undetermined()

    def symbol(self, byte: int, k: bool, s: int, d: int) -> None:
        for pl in self.pipes.values():
            pl.symbol(byte, k, s, d)
        self.poll()

    def emit(self, tx: Tx) -> None:
        for pl in self.pipes.values():
            pl.emit_external(tx)
        self.poll()

    def gate(self, reason: str) -> None:
        for pl in self.pipes.values():
            pl.gate(reason)
        self.poll()

    def xz_edge(self, a: int, b: int) -> None:
        for pl in self.pipes.values():
            pl.xz_edge(a, b)
        self.poll()

    def flush(self) -> None:
        for pl in self.pipes.values():
            pl.flush()

    def finish(self) -> list[Tx]:
        if self.locked is None:
            self._undetermined()
        else:
            self.final.extend(self.pipes[self.locked].out)
        return self.final


SERIAL_IDS = {"ferrite.pcie_serial": "pipe", "ferrite.pcie_serial_dll": "dll"}


def _flag(v) -> bool:
    if isinstance(v, str):
        return v.strip().lower() == "true"
    return bool(v)


def decode(vcd: str, bindings: dict) -> tuple[int, list[Tx]]:
    decoder = bindings["decoder"]
    if decoder in SERIAL_IDS:
        return decode_serial(vcd, bindings)
    if _g3_bindings(bindings):
        return decode_g3(vcd, bindings)
    kind = "pipe" if decoder.startswith("ferrite.pcie_pipe") else "dll"
    n = int(decoder.rsplit("_w", 1)[1]) // 8
    params = {"scrambling": "auto", "sample_point": "before_edge", "coalesce": True, "show_idle": False}
    params.update(bindings.get("parameters", {}))
    sb = bindings["signal_bindings"]
    fpt, end, changes, _ = read_vcd(vcd, sb)
    width = {"pclk": 1, "data": 8 * n, "datak": n, "rxvalid": 1, "txelecidle": 1, "rxstatus": 3}

    def val(sample: dict, sig: str) -> str:
        v = sample.get(sig)
        w = width[sig]
        if v is None:
            return "0" * w
        if len(v) > w:
            v = v[-w:]
        return v

    scr = Scrambler(kind, params["scrambling"], params["coalesce"], params["show_idle"])
    prev = None
    prev_t = None
    prev_rx = 0
    for t, sample in host_samples(changes, end):
        if prev is not None and val(prev, "pclk") == "0" and val(sample, "pclk") == "1":
            src = prev if params["sample_point"] == "before_edge" else sample
            tfs = t * fpt
            p = 0 if prev_t is None else tfs - prev_t
            prev_t = tfs
            gated = None
            if "rxvalid" in sb and val(src, "rxvalid") == "0":
                gated = "rxvalid"
            elif "txelecidle" in sb and val(src, "txelecidle") == "1":
                gated = "txelecidle"
            d, dk = val(src, "data"), val(src, "datak")
            span_e = (tfs, tfs + ((n - 1) * p) // n + p // n)
            if kind == "pipe" and "rxstatus" in sb:
                code = int(val(src, "rxstatus").replace("x", "0").replace("z", "0"), 2)
                if gated is None and code and code != prev_rx:
                    names = {1: "SKP added", 2: "SKP removed", 3: "receiver detected", 4: "8b/10b decode error",
                             5: "elastic buffer overflow", 6: "elastic buffer underflow", 7: "disparity error"}
                    fl = [("type", "rxstatus"), ("code", "0b" + format(code, "03b"))]
                    if code >= 4:
                        fl.append(("error", RXSTATUS_ERROR[code]))
                    scr.emit(Tx(span_e[0], span_e[1], f"RxStatus: {names[code]}", code >= 4, fl))
                prev_rx = code
            if gated:
                scr.gate(gated)
            elif any(c in "xz" for c in d + dk):
                scr.xz_edge(*span_e)
            else:
                dv, kv = int(d, 2), int(dk, 2)
                for j in range(n):
                    scr.symbol((dv >> (8 * j)) & 0xFF, bool((kv >> j) & 1), tfs + (j * p) // n, p // n)
        prev = sample
    scr.flush()
    return fpt, scr.finish()


# ── 8b/10b decode tables (protocol-notes §9, SPEC §11.7) ─────────────────────
# Built from the sub-block tables of the standard, in the decoding direction:
# a code group is split into its 6-bit and 4-bit sub-blocks, each looked up
# under the running disparity in force at its start, with sub-block disparity
# tracking the RD. There is no encoder here; the known answers are asserted.

_X6 = ("100111/011000 011101/100010 101101/010010 110001 110101/001010 101001 011001 111000/000111 "
       "111001/000110 100101 010101 110100 001101 101100 011100 010111/101000 011011/100100 100011 "
       "010011 110010 001011 101010 011010 111010/000101 110011/001100 100110 010110 110110/001001 "
       "001110 101110/010001 011110/100001 101011/010100").split()
_Y4_D = "1011/0100 1001 0101 1100/0011 1101/0010 1010 0110 1110/0001".split()
_Y4_K = "1011/0100 0110/1001 1010/0101 1100/0011 1101/0010 0101/1010 1001/0110 0111/1000".split()
_Y4_D7_ALT = "0111/1000"
_K7_X = (23, 27, 29, 30)
_ALT_NEG_X = (17, 18, 20)     # D.x.7 uses the alternate form after a negative 6b RD
_ALT_POS_X = (11, 13, 14)     # ... or after a positive one


def _other(rd: str) -> str:
    return "+" if rd == "-" else "-"


def _forms(entry: str) -> tuple[str, str]:
    """(form used when the RD is negative, form used when it is positive)."""
    if "/" in entry:
        a, b = entry.split("/")
        assert b == "".join("1" if c == "0" else "0" for c in a), entry
        return a, b
    return entry, entry


def _build_8b10b():
    assert len(_X6) == 32 and len(_Y4_D) == 8 and len(_Y4_K) == 8
    s6 = {"-": {}, "+": {}}
    for x, entry in enumerate(_X6):
        neg, pos = _forms(entry)
        if "/" not in entry:
            assert neg.count("1") == 3, entry          # a lone form is balanced
        else:
            assert neg.count("1") in (3, 4), entry     # the RD- form never reduces ones below 3
        for rd, code in (("-", neg), ("+", pos)):
            assert code not in s6[rd], (x, code)
            s6[rd][code] = ("D", x)
    for rd, code in (("-", "001111"), ("+", "110000")):
        assert code not in s6[rd]
        s6[rd][code] = ("K", 28)
    d4 = {"-": {}, "+": {}}
    k4 = {"-": {}, "+": {}}
    for y in range(8):
        for tab, ent in ((d4, _Y4_D[y]), (k4, _Y4_K[y])):
            neg, pos = _forms(ent)
            for rd, code in (("-", neg), ("+", pos)):
                assert code not in tab[rd], (y, code)
                tab[rd][code] = y
    alt_n, alt_p = _forms(_Y4_D7_ALT)
    alt = {"-": alt_n, "+": alt_p}

    def step(rd: str, code: str) -> str:
        """RD after a sub-block (more ones: positive; fewer: negative)."""
        d = 2 * code.count("1") - len(code)
        if d > 0:
            assert rd == "-", (rd, code)
            return "+"
        if d < 0:
            assert rd == "+", (rd, code)
            return "-"
        return rd

    def decode10(code: str, rd: str):
        sub = s6[rd].get(code[:6])
        if sub is None:
            return None
        mid = step(rd, code[:6])
        c4, kind, x = code[6:], sub[0], sub[1]
        y = None
        is_k = False
        if kind == "K":
            y = k4[mid].get(c4)
            is_k = True
        else:
            alt_here = (mid == "-" and x in _ALT_NEG_X) or (mid == "+" and x in _ALT_POS_X)
            y = d4[mid].get(c4)
            if y == 7 and alt_here:
                y = None
            if y is None and c4 == alt[mid] and alt_here:
                y = 7
            if y is None and x in _K7_X and k4[mid].get(c4) == 7:
                y, is_k = 7, True
        if y is None:
            return None
        return (y << 5) | x, is_k, step(mid, c4)

    dec = {"-": {}, "+": {}}
    for rd in "-+":
        for n in range(1024):
            code = format(n, "010b")
            r = decode10(code, rd)
            if r is not None:
                dec[rd][code] = r
    return dec


DEC8B10B = _build_8b10b()


def _selfcheck_8b10b() -> None:
    # protocol-notes §9 known answers: (byte, is_k, code at RD-, RD after, code at RD+, RD after)
    known = [
        (0xBC, True, "0011111010", "+", "1100000101", "-"),
        (0x1C, True, "0011110100", "-", "1100001011", "+"),
        (0x3C, True, "0011111001", "+", "1100000110", "-"),
        (0x5C, True, "0011110101", "+", "1100001010", "-"),
        (0x7C, True, "0011110011", "+", "1100001100", "-"),
        (0xFC, True, "0011111000", "-", "1100000111", "+"),
        (0xF7, True, "1110101000", "-", "0001010111", "+"),
        (0xFB, True, "1101101000", "-", "0010010111", "+"),
        (0xFD, True, "1011101000", "-", "0100010111", "+"),
        (0xFE, True, "0111101000", "-", "1000010111", "+"),
        (0x00, False, "1001110100", "-", "0110001011", "+"),
        (0x4A, False, "0101010101", "-", "0101010101", "+"),
        (0x45, False, "1010010101", "-", "1010010101", "+"),
        (0xB5, False, "1010101010", "-", "1010101010", "+"),
        (0xE7, False, "1110001110", "+", "0001110001", "-"),
        (0xF1, False, "1000110111", "+", "1000110001", "-"),
        (0xEB, False, "1101001110", "+", "1101001000", "-"),
    ]
    for byte, k, cn, rn, cp, rp in known:
        assert DEC8B10B["-"].get(cn) == (byte, k, rn), (hex(byte), cn, DEC8B10B["-"].get(cn))
        assert DEC8B10B["+"].get(cp) == (byte, k, rp), (hex(byte), cp, DEC8B10B["+"].get(cp))
    # structure: 256 D + 12 K symbols reachable at each RD; no code means two symbols
    for rd in "-+":
        syms = {(b, k) for b, k, _ in DEC8B10B[rd].values()}
        assert len(syms) == 268, (rd, len(syms))
        assert sum(1 for _, k in syms if k) == 12
    for code, r in DEC8B10B["-"].items():
        if code in DEC8B10B["+"]:
            assert DEC8B10B["+"][code][:2] == r[:2], code


_selfcheck_8b10b()


def symbol_name(byte: int, k: bool) -> str:
    return f"{'K' if k else 'D'}{byte & 0x1F}.{byte >> 5}"


# ── the serial line (SPEC §11) ───────────────────────────────────────────────

UI_FS = {"gen1": 400_000, "gen2": 200_000}
IDLE_RUN_FS = 8_000_000     # a run longer than this is electrical idle
GEN2_RUN_FS = 300_000       # a run shorter than this means Gen2
RATE_HOLD_RUNS = 40
COM_NEG, COM_POS = "0011111010", "1100000101"


class SerialLine:
    """§11.2-§11.8: from change-time samples of one line to pipeline symbols."""

    def __init__(self, scr: Scrambler, kind: str, rate: str) -> None:
        self.scr = scr
        self.pipe = kind == "pipe"          # lock / idle transactions are pcie_serial only
        self.fixed = None if rate == "auto" else rate
        self.run = None                     # (t_a, level) of the open run
        self.idle = None                    # {"start", "end" (tentative or None), "reported"}
        self.any_converted = False
        self.last_t = None
        self._reset_burst()

    def _reset_burst(self) -> None:
        self.rate = self.fixed
        self.held: list = []
        self.locked = False
        self.hist: list = []
        self.buf: list = []
        self.rd = None

    # runs and idle
    def sample(self, t: int, level) -> None:
        self.last_t = t
        if level is None:
            if self.run is not None:
                ta, lv = self.run
                self.run = None
                self._finish_run(ta, t, lv)
            self._begin_idle(t)
            return
        if self.run is not None:
            ta, lv = self.run
            if lv == level:
                return
            self._finish_run(ta, t, lv)
        self.run = (t, level)
        if self.idle is not None:
            self.idle["end"] = t            # ends here unless this run is itself idle

    def _begin_idle(self, t: int) -> None:
        if self.idle is None:
            self._end_burst()
            self.scr.gate("electrical idle")
            self.idle = {"start": t, "end": None, "reported": self.any_converted}
        else:
            self.idle["end"] = None

    def _emit_idle(self, end: int) -> None:
        idle, self.idle = self.idle, None
        if idle["reported"] and self.pipe:
            self.scr.emit(Tx(idle["start"], end, "Electrical idle", False, [("type", "electrical_idle")]))

    def _finish_run(self, ta: int, tb: int, level: int) -> None:
        d = tb - ta
        if d > IDLE_RUN_FS:
            self._begin_idle(ta)
            return
        if self.idle is not None:
            self._emit_idle(self.idle["end"] if self.idle["end"] is not None else ta)
        self.any_converted = True
        if self.rate is None:               # rate=auto, undecided: hold (§11.4)
            self.held.append((ta, d, level))
            if d < GEN2_RUN_FS:
                self.rate = "gen2"
            elif len(self.held) >= RATE_HOLD_RUNS:
                self.rate = "gen1"
            if self.rate is not None:
                self._flush_held()
        else:
            self._bits(ta, d, level)

    def _flush_held(self) -> None:
        held, self.held = self.held, []
        for ta, d, lv in held:
            self._bits(ta, d, lv)

    def _end_burst(self) -> None:
        if self.held:
            self.rate = "gen1"
            self._flush_held()
        self._reset_burst()

    # bits (§11.5)
    def _bits(self, ta: int, d: int, level: int) -> None:
        ui = UI_FS[self.rate]
        n = max(1, (2 * d + ui) // (2 * ui))
        for i in range(n):
            self._bit(level, ta + (i * d) // n, ta + ((i + 1) * d) // n)

    # alignment (§11.6)
    def _bit(self, b: int, s: int, e: int) -> None:
        self.hist.append((b, s, e))
        if len(self.hist) > 10:
            del self.hist[0]
        comma = len(self.hist) == 10 and "".join(str(x[0]) for x in self.hist) in (COM_NEG, COM_POS)
        if not self.locked:
            if comma:
                self.locked = True
                self.buf = []
                g = self.rate
                if self.pipe:
                    self.scr.emit(Tx(self.hist[0][1], self.hist[-1][2],
                                     f"Symbol lock ({'Gen1, 2.5' if g == 'gen1' else 'Gen2, 5.0'} GT/s)", False,
                                     [("type", "symbol_lock"), ("rate", g)]))
                self._decode(list(self.hist), forced=self._com_rd())
            return
        self.buf.append((b, s, e))
        k = len(self.buf)
        if k == 10:
            bits, self.buf = self.buf, []
            self._decode(bits)
        elif comma:
            bits = list(self.hist)
            self.buf = []
            self.scr.emit(Tx(bits[0][1], bits[-1][2], f"Symbol lock moved by {k} bit{'s' if k != 1 else ''}",
                             True, [("type", "realign"), ("shift", k),
                                    ("error", "A COM arrived off the symbol boundary; symbol alignment moved to it.")]))
            self._decode(bits, forced=self._com_rd())

    def _com_rd(self) -> str:
        return "-" if "".join(str(x[0]) for x in self.hist) == COM_NEG else "+"

    # 8b/10b (§11.7)
    def _decode(self, bits: list, forced: str | None = None) -> None:
        code = "".join(str(x[0]) for x in bits)
        s, e = bits[0][1], bits[-1][2]
        rd = forced or self.rd
        r = DEC8B10B[rd].get(code)
        if r is None:
            r2 = DEC8B10B[_other(rd)].get(code)
            if r2 is None:
                self.scr.emit(Tx(s, e, "8b/10b code error", True,
                                 [("type", "code_error"), ("code", code),
                                  ("error", "Not a valid 8b/10b code group.")]))
                self.rd = rd
                self.scr.symbol(EDB, True, s, e - s)
                return
            self.scr.emit(Tx(s, e, f"Disparity error {symbol_name(r2[0], r2[1])}", True,
                             [("type", "disparity_error"), ("code", code), ("symbol", h2(r2[0])),
                              ("error", "The code group is valid only for the other running disparity.")]))
            r = r2
        self.rd = r[2]
        self.scr.symbol(r[0], r[1], s, e - s)

    # end of trace (§11.9)
    def finish_pre(self) -> None:
        if self.held:
            self.rate = "gen1"
            self._flush_held()

    def finish_post(self) -> None:
        if self.idle is not None:
            self._emit_idle(self.idle["end"] if self.idle["end"] is not None else self.last_t)


def decode_serial(vcd: str, bindings: dict) -> tuple[int, list[Tx]]:
    kind = SERIAL_IDS[bindings["decoder"]]
    params = {"rate": "auto", "invert": False, "scrambling": "auto", "coalesce": True, "show_idle": False}
    params.update(bindings.get("parameters", {}))
    invert, coalesce, show_idle = _flag(params["invert"]), _flag(params["coalesce"]), _flag(params["show_idle"])
    fpt, end, changes, _ = read_vcd(vcd, {"line": bindings["signal_bindings"]["line"]})
    scr = Scrambler(kind, params["scrambling"], coalesce, show_idle)
    line = SerialLine(scr, kind, params["rate"])
    for t, sample in host_samples(changes, end):
        v = sample.get("line", "x")[-1]
        level = None if v in "xz" else (int(v) ^ (1 if invert else 0))
        line.sample(t * fpt, level)
    line.finish_pre()
    scr.flush()
    line.finish_post()
    return fpt, scr.finish()


# ── 8.0 GT/s, x1 (SPEC §13) ──────────────────────────────────────────────────
# A decoding-direction reading of SPEC §13 for one lane. The LFSR here runs
# a byte at a time from a precomputed 8-step transition (not the encoder's
# bit loop), and the Frame CRC is the XOR-set form of protocol-notes §10.6.

G3_SEEDS = (0x1DBFBC, 0x0607BB, 0x1EC760, 0x18C0DB, 0x010F12, 0x19CFC9, 0x0277CE, 0x1BB807)
G3_FERR = {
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


def _g3_step_tables():
    """For each 23-bit state, the key byte and the next state are linear in
    the state: build them from the images of the 23 unit states."""
    keys, nexts = [], []
    for bit in range(23):
        s = 1 << bit
        k = 0
        for i in range(8):
            out = (s >> 22) & 1
            k |= out << i
            s = ((s << 1) & 0x7FFFFF) ^ (0x210125 if out else 0)
        keys.append(k)
        nexts.append(s)
    return keys, nexts


_G3_KEYS, _G3_NEXT = _g3_step_tables()


def g3_key(state: int) -> tuple[int, int]:
    """(key byte, next state) for one symbol."""
    k = 0
    nxt = 0
    bit = 0
    while state:
        if state & 1:
            k ^= _G3_KEYS[bit]
            nxt ^= _G3_NEXT[bit]
        state >>= 1
        bit += 1
    return k, nxt


def g3_fcrc(length: int) -> int:
    sets = (0x4D7, 0x6BC, 0x35E, 0x1AF)
    return sum((bin(length & m).count("1") & 1) << i for i, m in enumerate(sets))


G3_OS_NAMES = {"ts1": "TS1", "ts2": "TS2", "skp": "SKP", "fts": "FTS", "eios": "EIOS", "eieos": "EIEOS",
               "sds": "SDS", "unknown": "unknown"}


class G3Lane:
    """One lane of the link at 8.0 GT/s: block assembly (SPEC §13.3) and the
    lane's own descrambler (§13.4). Complete blocks wait in `q` for the
    link's rounds (§13.7)."""

    def __init__(self, ref: "G3Ref", phys: int, logical: int) -> None:
        self.ref = ref
        self.phys = phys
        self.seed = G3_SEEDS[logical % 8]
        self.lfsr = self.seed
        self.synced = ref.scr_off
        self.cur = None             # [sh, syms, times, want, e1, index, misfit]
        self.started = False
        self.nb = None              # [count, start, end]
        self.q: list = []           # complete blocks, oldest first

    def suffix(self) -> str:
        return f" (lane {self.phys})" if self.ref.bound > 1 else ""

    def lane_field(self) -> list:
        return [("lane", self.phys)] if self.ref.bound > 1 else []

    def end_nb(self) -> None:
        if self.nb is not None:
            c, a, b = self.nb
            self.nb = None
            self.ref.side(Tx(a, b, f"Symbols outside a block ({c} symbols){self.suffix()}", True,
                             [("type", "no_block"), ("symbols", c)] + self.lane_field() +
                             [("error", "Symbols arrived with no block open (startblock was not set).")]))

    def edge(self, gap: str | None, dv: bool, sb: bool, sh: int, data: int, n: int, k: int, tfs: int,
             p: int) -> None:
        if gap is not None:
            self.cur = None
            self.started = False
            self.end_nb()
            return
        if not dv:
            return
        if sb:
            self.end_nb()
            if self.cur is not None:
                c = len(self.cur[1])
                self.ref.side(Tx(self.cur[2][0][0], self.cur[2][-1][1],
                                 f"Block cut short ({c} symbols){self.suffix()}", True,
                                 [("type", "block_short"), ("symbols", c)] + self.lane_field() +
                                 [("error", "A new block started before the previous one had all its symbols.")]))
            self.cur = [sh, [], [], 16, False, k * n, False]
            self.started = True
        for j in range(n):
            st = tfs + (j * p) // n
            b = (data >> (8 * j)) & 0xFF
            if self.cur is None:
                if self.started:
                    if self.nb is None:
                        self.nb = [0, st, 0]
                    self.nb[0] += 1
                    self.nb[2] = st + p // n
                continue
            c = self.cur
            c[1].append(b)
            c[2].append((st, st + p // n))
            m = len(c[1])
            if c[0] == 1 and c[1][0] == 0xAA:
                if m == 1:
                    c[3] = 21
                elif c[4] or c[6]:
                    pass                # §13.3: complete as decided; a 0xE1 after a misfit is no SKP
                elif b == 0xE1:
                    c[4] = True
                    c[3] = m + 3
                elif b != 0xAA:
                    c[6] = True
                    c[3] = max(16, m)
            if m >= c[3]:
                self.cur = None
                self.q.append(self.descramble(c))
                if self.ref.w == 1:
                    self.ref.rounds(0, True)     # x1: every block is its own round, at once

    def descramble(self, c: list) -> dict:
        sh, syms, times, _, e1, index, _ = c
        was_synced = self.synced
        p = list(syms)
        if sh != 1:
            for i in range(16):
                key, self.lfsr = g3_key(self.lfsr)
                if sh == 2 and not self.ref.scr_off:
                    p[i] ^= key
            kind = "data"
        elif syms[0] == 0xAA:
            kind = "unknown"
            if e1:
                m = syms.index(0xE1)
                kind = "skp"
                lfsr = ((syms[m + 1] & 0x7F) << 16) | (syms[m + 2] << 8) | syms[m + 3]
                if not self.synced:
                    self.lfsr, self.synced = lfsr, True
        else:
            keys = []
            for _ in range(16):
                key, self.lfsr = g3_key(self.lfsr)
                keys.append(key)
            if syms[0] in (0x1E, 0x2D) and not self.ref.scr_off:
                for i in range(1, 14):
                    p[i] ^= keys[i]
            kind = G3Ref.classify(p, was_synced)
            if kind == "eieos":
                self.lfsr, self.synced = self.seed, True
        return {"sh": sh, "kind": kind, "p": p, "times": times, "index": index, "synced": was_synced}


class G3Ref:
    """The link at 8.0 GT/s (SPEC §13), emitting into the winning 8b/10b
    pipeline `pl` (its stretch, sequence tracking and output). The link is
    every bound lane in physical order (§13.7 when no link was decided: this
    reference decoder has no 8b/10b lane layer)."""

    def __init__(self, pl: Pipeline, scr_off: bool, show_idle: bool, coalesce: bool, bound: int = 1,
                 max_skew: int = 8) -> None:
        self.pl = pl
        self.scr_off = scr_off
        self.show_idle = show_idle
        self.coalesce = coalesce
        self.bound = bound
        self.w = bound
        self.max_skew = max_skew
        self.begin()

    def begin(self) -> None:
        self.lanes = [G3Lane(self, l, l) for l in range(self.w)]
        self.aligned = False
        self.last_offs = None
        self.skp_retake = False
        self.skew_reported = False
        self.mm_last: dict = {}
        self.state = "none"
        self.tok = []               # symbols of the token or packet being read: (byte, s, e)
        self.tok_kind = None        # None, "sdp", "dllp", "stp", "tlp", "peek", "edb"
        self.need = 0
        self.idle = None
        self.nd = None              # [reason, count, start, end]
        self.osrun = None           # [key, kind, count, start, end, fields-maker]
        self.xz = None

    # output
    def side(self, tx: Tx) -> None:
        self.pl.emit_external(tx)

    def end_osrun(self) -> None:
        if self.osrun is None:
            return
        key, kind, count, s, e, make = self.osrun
        self.osrun = None
        self.pl.emit(make(count, s, e))

    def end_idle(self) -> None:
        if self.idle is None:
            return
        n, s, e = self.idle
        self.idle = None
        self.end_osrun()
        if self.pl.kind == "pipe" and self.show_idle:
            self.pl.emit(Tx(s, e, f"Idle ×{n}" if n > 1 else "Idle", False, [("type", "idle"), ("symbols", n)]))

    def out(self, tx: Tx) -> None:
        """A pipeline transaction: it ends the runs in progress."""
        self.end_osrun()
        self.pl.emit(tx)

    def end_nd(self) -> None:
        if self.nd is None:
            return
        reason, cnt, s, e = self.nd
        self.nd = None
        label = "Data not decoded (no data stream)" if reason == "no_stream" else \
            "Not decoded (scrambler not synchronised)"
        self.out(Tx(s, e, label, False, [("type", "not_decoded"), ("reason", reason), ("blocks", cnt)]))

    def add_nd(self, reason: str, s: int, e: int) -> None:
        if self.nd is not None and self.nd[0] != reason:
            self.end_nd()
        if self.nd is None:
            self.end_idle()
            self.nd = [reason, 0, s, e]
        self.nd[1] += 1
        self.nd[3] = e

    def framing(self, reason: str, extra: list, s: int, e: int, label: str) -> None:
        self.end_idle()
        self.out(Tx(s, e, label, True, [("type", "framing_error"), ("reason", reason)] + extra +
                    [("error", G3_FERR[reason])]))
        self.state = "none"
        self.tok, self.tok_kind = [], None

    # the stream
    def close(self, why: str | None) -> None:
        """The stream stops: a held TLP is reported; an open packet is
        truncated by `why` (None: dropped)."""
        if self.tok_kind == "peek":
            self.packet(False)
        elif self.tok_kind in ("dllp", "tlp") and why is not None:
            body_n = len(self.tok) - (2 if self.tok_kind == "dllp" else 4)
            sym = body_n if self.tok_kind == "dllp" else body_n + 2
            rec = None
            if self.tok_kind == "tlp" and self.pl.kind == "dll":
                stp = [b for b, _, _ in self.tok[:4]]
                body = bytes([stp[2] & 0xF, stp[3]]) + bytes(b for b, _, _ in self.tok[4:])
                rec = tlp_rec(body, False, False, False, False, True)
            self.out(Tx(self.tok[0][1], self.tok[-1][2], f"Packet truncated by {why}", True,
                        [("type", "truncated"), ("packet", "dllp" if self.tok_kind == "dllp" else "tlp"),
                         ("symbols", sym), ("error", "The packet ended before the length its token gives.")],
                        rec))
        self.tok, self.tok_kind = [], None

    def packet(self, edb: bool, end_e: int | None = None) -> None:
        pl = self.pl
        toks = self.tok
        kind = self.tok_kind
        a = toks[0][1]
        if kind == "dllp":
            body = bytes(b for b, _, _ in toks[2:])
            e = toks[-1][2]
            self.tok, self.tok_kind = [], None
            if pl.kind == "pipe":
                self.out(Tx(a, e, "DLLP frame (6 symbols)", False,
                            [("type", "dllp_frame"), ("short_label", "DLLP"), ("symbols", 6), ("end", "length")]))
                return
            tx = decode_dllp(body, a, e)
            self.end_osrun()
            if self.coalesce and not tx.err:
                pl.stretch.append((body, a, e))
            else:
                pl.emit(tx)
            return
        stp = [b for b, _, _ in toks[:4]]
        seq = ((stp[2] & 0xF) << 8) | stp[3]
        body = bytes([stp[2] & 0xF, stp[3]]) + bytes(b for b, _, _ in toks[4:self.tlp_end])
        e = end_e if end_e is not None else toks[self.tlp_end - 1][2]
        self.tok, self.tok_kind = [], None
        if pl.kind == "pipe":
            n = len(body)
            self.out(Tx(a, e, f"TLP frame seq={seq} ({n} symbols" + (", EDB)" if edb else ")"), False,
                        [("type", "tlp_frame"), ("short_label", "TLP"), ("seq", seq), ("symbols", n),
                         ("end", "EDB" if edb else "length")]))
            return
        self.out(pl.decode_tlp(body, EDB if edb else END, a, e))

    def symbol(self, b: int, s: int, e: int, last: bool) -> None:
        k = self.tok_kind
        if k == "peek":
            if b == 0xC0:
                self.tok.append((b, s, e))
                self.tok_kind = "edb"
                return
            self.packet(False)
        elif k == "edb":
            if b != 0xC0:
                first = self.tok[self.tlp_end][1]
                self.framing("edb", [("symbol", h2(b))], first, e, "Framing error: malformed EDB")
                return
            self.tok.append((b, s, e))
            if len(self.tok) - self.tlp_end == 4:
                self.packet(True, e)
            return
        elif k == "sdp":
            if b != 0xAC:
                self.framing("sdp", [("symbol", h2(b))], self.tok[0][1], e, f"Framing error: SDP second symbol {h2(b)}")
                return
            self.tok.append((b, s, e))
            self.tok_kind = "dllp"
            return
        elif k == "dllp":
            self.tok.append((b, s, e))
            if len(self.tok) == 8:
                self.packet(False)
            return
        elif k == "stp":
            self.tok.append((b, s, e))
            if len(self.tok) == 4:
                self.stp_done(last)
            return
        elif k == "tlp":
            self.tok.append((b, s, e))
            if len(self.tok) == self.tlp_end:
                self.tok_kind = "peek"
            return
        # a token starts
        if b == 0x00:
            if self.idle is None:
                self.idle = [0, s, e]
            self.idle[0] += 1
            self.idle[2] = e
            return
        self.end_idle()
        if b == 0xF0:
            self.tok, self.tok_kind = [(b, s, e)], "sdp"
        elif b & 0x0F == 0x0F:
            self.tok, self.tok_kind = [(b, s, e)], "stp"
        elif b == 0xC0:
            self.framing("edb", [("symbol", "0xC0")], s, e, "Framing error: EDB not after a TLP")
        else:
            self.framing("token", [("symbol", h2(b))], s, e, f"Framing error: {h2(b)} is not a framing token")

    def stp_done(self, last: bool) -> None:
        t = [b for b, _, _ in self.tok]
        s, e = self.tok[0][1], self.tok[-1][2]
        if t == [0x1F, 0x80, 0x90, 0x00]:
            self.tok, self.tok_kind = [], None
            if not last:
                self.framing("eds_position", [], s, e, "Framing error: EDS not at the end of a block")
            else:
                self.state = "eds"
            return
        length = (t[0] >> 4) | ((t[1] & 0x7F) << 4)
        fc = t[2] >> 4
        par = (bin(length).count("1") + bin(fc).count("1")) & 1
        if fc != g3_fcrc(length) or par != t[1] >> 7:
            self.framing("stp_crc", [("symbol", h2(t[0]))], s, e, "Framing error: STP frame CRC or parity")
            return
        if length < 5:
            self.framing("stp_length", [("length", length)], s, e, f"Framing error: STP length {length} DW")
            return
        self.tlp_end = 4 * length
        self.tok_kind = "tlp"

    def stream_break(self, why: str | None) -> None:
        self.end_nd()
        self.close(why)
        self.end_idle()
        self.end_osrun()
        self.pl.end_stretch()
        self.state = "none"

    # rounds (SPEC §13.7)
    def rounds(self, nxt: int, final: bool) -> None:
        """Forms every round the lanes can make; `nxt` is the next symbol
        index, `final` at the end of the period or trace (no lane pending)."""
        top = self.max_skew
        while True:
            have = [ln for ln in self.lanes if ln.q]
            if not have:
                return
            c = min(ln.q[0]["index"] for ln in have)
            if self.w > 1 and not final:
                for ln in self.lanes:
                    if ln.cur is not None and ln.cur[5] <= c + top:
                        return
                    if ln.cur is None and nxt <= c + top:
                        return
            members = {l: ln.q.pop(0) for l, ln in enumerate(self.lanes) if ln.q and ln.q[0]["index"] <= c + top}
            self.round(members)

    def lists(self, members: dict) -> tuple | None:
        """§12.9 links and lanes: one entry per bound lane, physical order."""
        if self.bound <= 1:
            return None
        by_phys = {ln.phys: l for l, ln in enumerate(self.lanes)}

        def entry(p: int, pos: int) -> str:
            l = by_phys.get(p)
            if l is None or l not in members or members[l]["kind"] not in ("ts1", "ts2"):
                return "-"
            v = members[l]["p"][pos]
            return "PAD" if v == 0xF7 else str(v)

        return (tuple(entry(p, 1) for p in range(self.bound)), tuple(entry(p, 2) for p in range(self.bound)))

    def skp_counts(self, members: dict) -> list:
        by_phys = {ln.phys: l for l, ln in enumerate(self.lanes)}
        out = []
        for p in range(self.bound):
            l = by_phys.get(p)
            if l is None or l not in members or members[l]["kind"] != "skp":
                out.append("-")
            else:
                out.append(str(members[l]["p"].index(0xE1)))
        return out

    def round(self, members: dict) -> None:
        w = self.w
        present = sorted(members)
        ref = present[0]
        rb = members[ref]
        s_all = min(b["times"][0][0] for b in members.values())
        e_all = max(b["times"][-1][1] for b in members.values())
        if w > 1:
            if len(present) == w:
                base = min(b["index"] for b in members.values())
                offs = [members[l]["index"] - base for l in range(w)]
                if self.skp_retake and self.aligned:
                    self.last_offs = offs
                elif not self.aligned or offs != self.last_offs:
                    if self.pl.kind == "pipe":
                        o = ",".join(map(str, offs))
                        self.side(Tx(s_all, e_all, f"Lanes aligned x{w} (offsets {o})", False,
                                     [("type", "lanes_aligned"), ("width", w), ("offsets", o)]))
                    self.aligned = True
                    self.skew_reported = False
                    self.last_offs = offs
                self.skp_retake = all(b["kind"] == "skp" for b in members.values())
            else:
                absent = self.lanes[next(l for l in range(w) if l not in members)].phys
                if self.aligned or not self.skew_reported:
                    self.side(Tx(s_all, e_all, f"Lanes not aligned (lane {absent})", True,
                                 [("type", "lane_skew"), ("lane", absent),
                                  ("error", "The lane did not line up with the other lanes of the link.")]))
                    self.skew_reported = True
                if self.aligned:
                    self.aligned = False
                    self.stream_break(None)
                return
        for l in present:
            b = members[l]
            sh = b["sh"]
            if sh in (0, 3) or sh != rb["sh"]:
                ln = self.lanes[l]
                shs = "0b" + format(sh, "02b")
                s0, e0 = b["times"][0][0], b["times"][-1][1]
                self.end_nd()
                self.close("framing error")
                if sh in (0, 3):
                    self.framing("sync_header", [("sync_header", shs)] + ln.lane_field(), s0, e0,
                                 f"Framing error: sync header {shs}{ln.suffix()}")
                else:
                    self.framing("sync_header_lanes", [("sync_header", shs), ("lane", ln.phys)], s0, e0,
                                 f"Framing error: lane {ln.phys} sync header differs")
                return
        kind = rb["kind"]
        p = rb["p"]
        s0, e0 = rb["times"][0][0], rb["times"][-1][1]
        if kind != "data":
            if self.pl.kind == "pipe" and w > 1:
                for l in present[1:]:
                    got = members[l]["kind"]
                    diff = None if got == kind else (G3_OS_NAMES[kind], G3_OS_NAMES[got])
                    if diff is not None and self.mm_last.get(l) != diff:
                        b = members[l]
                        ph, rph = self.lanes[l].phys, self.lanes[ref].phys
                        self.side(Tx(b["times"][0][0], b["times"][-1][1],
                                     f"Lane {ph} differs: {diff[1]}, lane {rph} {diff[0]}", True,
                                     [("type", "lane_mismatch"), ("lane", ph), ("expected", diff[0]),
                                      ("got", diff[1]), ("error", "The lanes of one link sent different ordered sets.")]))
                    self.mm_last[l] = diff
            if self.state == "stream":
                self.end_nd()
                self.close("framing error")
                self.framing("os_without_eds", [], s0, e0, "Framing error: ordered set block without EDS")
            self.state = {"sds": "stream", "skp": "join"}.get(kind, "none")
            if kind in ("ts1", "ts2") and not rb["synced"]:
                self.add_nd("unsynced", s0, e0)
                return
            self.end_nd()
            self.end_idle()
            self.os_block(kind, p, s0, e0, members)
            return
        if not all(b["synced"] for b in members.values()):
            self.add_nd("unsynced", s_all, e_all)
            self.close(None)
            self.state = "none"
            return
        if self.state == "eds":
            self.end_nd()
            self.close("framing error")
            self.framing("data_after_eds", [], s0, e0, "Framing error: data block after EDS")
            return
        if self.state == "none":
            self.add_nd("no_stream", s_all, e_all)
            return
        self.state = "stream"
        self.end_nd()
        for i in range(16):
            st = min(members[l]["times"][i][0] for l in range(w))
            en = max(members[l]["times"][i][1] for l in range(w))
            for l in range(w):
                if self.state != "stream":
                    return
                self.symbol(members[l]["p"][i], st, en, i == 15 and l == w - 1)

    @staticmethod
    def classify(p: list, synced: bool) -> str:
        if p[0] == 0x1E:
            return "ts1" if (not synced or p[10:14] == [0x4A] * 4) else "unknown"
        if p[0] == 0x2D:
            return "ts2" if (not synced or p[10:14] == [0x45] * 4) else "unknown"
        if p[0] == 0x00:
            return "eieos" if p[:16] == [0x00, 0xFF] * 8 else "unknown"
        if p[0] == 0x66:
            return "eios" if p[:16] == [0x66] * 16 else "unknown"
        if p[0] == 0xE1:
            return "sds" if p[1:16] == [0x55] * 15 else "unknown"
        if p[0] == 0x55:
            return "fts"
        return "unknown"

    def os_block(self, kind: str, p: list, s: int, e: int, members: dict) -> None:
        pl = self.pl
        lists = self.lists(members) if kind in ("ts1", "ts2") else None
        if kind == "unknown":
            self.out(Tx(s, e, "Unknown ordered set", True,
                        [("type", "unknown_os"), ("symbol", h2(p[0])),
                         ("error", "The block is not a recognised 8.0 GT/s ordered set.")]))
            return
        if pl.kind != "pipe":
            if kind != "skp":
                pl.end_stretch()
            return
        if kind in ("ts1", "ts2", "eieos", "fts"):
            key = (kind, tuple(p[:14]) if kind in ("ts1", "ts2") else None, lists)
            if self.coalesce and self.osrun is not None and self.osrun[0] == key:
                self.osrun[2] += 1
                self.osrun[4] = e
                return
            self.end_osrun()
            q = list(p)
            if kind in ("eieos", "fts"):
                name = kind.upper()

                def make(n, a, b, name=name, kind=kind):
                    return Tx(a, b, f"{name} ×{n}" if n > 1 else name, False, [("type", kind), ("count", n)])
            else:
                def make(n, a, b, q=q, kind=kind, lists=lists):
                    return self.ts_tx(kind, q, n, a, b, lists)
            self.osrun = [key, kind, 1, s, e, make]
            if not self.coalesce:
                self.end_osrun()
            return
        if kind == "skp":
            m = p.index(0xE1)
            lfsr = ((p[m + 1] & 0x7F) << 16) | (p[m + 2] << 8) | p[m + 3]
            if self.bound > 1:
                counts = self.skp_counts(members)
                label = "SKP" if all(c == "12" for c in counts if c != "-") else f"SKP ×{','.join(counts)}"
                self.out(Tx(s, e, label, False, [("type", "skp"), ("skp_symbols", ",".join(counts)),
                                                 ("lfsr", f"0x{lfsr:06X}")]))
                return
            self.out(Tx(s, e, "SKP" if m == 12 else f"SKP ×{m}", False,
                        [("type", "skp"), ("skp_symbols", m), ("lfsr", f"0x{lfsr:06X}")]))
        elif kind == "eios":
            self.out(Tx(s, e, "EIOS", False, [("type", "eios")]))
        else:
            self.out(Tx(s, e, "SDS", False, [("type", "sds")]))

    @staticmethod
    def ts_tx(kind: str, p: list, n: int, s: int, e: int, lists: tuple | None = None) -> Tx:
        num = lambda v: "PAD" if v == 0xF7 else str(v)  # noqa: E731
        rate, ctrl = p[4], p[5]
        gen = "gen3" if rate & 8 else "gen2" if rate & 4 else "gen1"
        if lists is None:
            ll = f"link={num(p[1])} lane={num(p[2])}"
            lf = [("link", num(p[1])), ("lane", num(p[2]))]
        else:
            links, lanes = lists
            shown = {x for x in links if x != "-"}
            ll = (f"link={shown.pop()}" if len(shown) == 1 else f"links={','.join(links)}") + \
                f" lanes={','.join(lanes)}"
            lf = [("links", ",".join(links)), ("lanes", ",".join(lanes))]
        label = f"{kind.upper()}{' ×' + str(n) if n > 1 else ''} {ll} n_fts={p[3]} {gen}"
        f = [("type", kind), ("count", n)] + lf + [("n_fts", p[3]),
             ("rate_id", h2(rate)), ("training_control", h2(ctrl)), ("hot_reset", bool(ctrl & 1)),
             ("disable_link", bool(ctrl & 2)), ("loopback", bool(ctrl & 4)),
             ("disable_scrambling", bool(ctrl & 8)), ("compliance_receive", bool(ctrl & 16))]
        if kind == "ts2":
            return Tx(s, e, label, False, f + [("symbol6", h2(p[6]))])
        ec = p[6] & 3
        f += [("ec", ec), ("reset_eieos_interval", bool(p[6] & 4)), ("tx_preset", (p[6] >> 3) & 15),
              ("use_preset", bool(p[6] & 0x80)), ("fs" if ec == 1 else "pre_cursor", p[7] & 63),
              ("lf" if ec == 1 else "cursor", p[8] & 63), ("post_cursor", p[9] & 63),
              ("reject_coefficients", bool(p[9] & 64)),
              ("parity_ok", bin(p[6] | (p[7] << 8) | (p[8] << 16) | ((p[9] & 0x7F) << 24)).count("1") % 2
               == p[9] >> 7)]
        return Tx(s, e, label + f" EC={ec}", False, f)

    # edges
    def end_xz(self) -> None:
        if self.xz is not None:
            a, b, n = self.xz
            self.xz = None
            self.side(Tx(a, b, "X/Z on data", True, [("type", "unknown_value"), ("edges", n)] +
                         self.lanes[0].lane_field() + [("error", ERROR_TEXT["unknown_value"])]))

    def edge(self, ins: list, n: int, k: int, tfs: int, p: int) -> None:
        """One edge of rate 2: `ins` holds (gap, datavalid, startblock,
        syncheader, data) per link lane, in logical order."""
        span = (tfs, tfs + ((n - 1) * p) // n + p // n)
        all_gap = all(x[0] is not None for x in ins)
        if not all_gap:
            self.end_xz()
        for ln, (gap, dv, sb, sh, data) in zip(self.lanes, ins):
            ln.edge(gap, dv, sb, sh, data, n, k, tfs, p)
        self.rounds((k + 1) * n, False)
        if not all_gap:
            return
        # §13.11: every link lane in a gap is a break, of the reference lane's kind.
        gap = ins[0][0]
        if gap == "unknown":
            if self.xz is None:
                self.xz = [span[0], span[1], 0]
            self.xz[1] = span[1]
            self.xz[2] += 1
        else:
            self.end_xz()
        self.stream_break(None if gap == "unknown" else gap)
        self.aligned = False

    def end(self, why: str) -> None:
        """§13.11 end of the period or trace: the no_block runs, the rounds
        the lanes can still make, the break, the not_decoded and X/Z runs."""
        for ln in self.lanes:
            ln.cur = None
            ln.end_nb()
        self.rounds(0, True)
        self.stream_break(why)
        self.end_nd()
        self.end_xz()


def _g3_bindings(bindings: dict) -> bool:
    sb = bindings["signal_bindings"]
    return ("rate" in sb or "startblock" in sb or
            str(bindings.get("parameters", {}).get("line_rate", "auto")) == "gen3")


def decode_g3(vcd: str, bindings: dict) -> tuple[int, list[Tx]]:
    """SPEC §13: 8b/10b edges as decode() reads them (x1 only), 8.0 GT/s
    edges through G3Ref (x1 to x16, the bound lanes in physical order), rate
    changes as §13.2 says."""
    decoder = bindings["decoder"]
    kind = "pipe" if decoder.startswith("ferrite.pcie_pipe") else "dll"
    n = int(decoder.rsplit("_w", 1)[1]) // 8
    params = {"scrambling": "auto", "sample_point": "before_edge", "coalesce": True, "show_idle": False,
              "line_rate": "auto", "max_skew": 8}
    params.update(bindings.get("parameters", {}))
    coalesce, show_idle = _flag(params["coalesce"]), _flag(params["show_idle"])
    sb = bindings["signal_bindings"]
    bound = 1
    while f"data{bound}" in sb:
        bound += 1
    fpt, end, changes, _ = read_vcd(vcd, sb)
    width = {"pclk": 1, "data": 8 * n, "datak": n, "rxvalid": 1, "txelecidle": 1, "rxstatus": 3, "rate": 2,
             "startblock": 1, "syncheader": 2, "datavalid": 1}

    def val(sample: dict, sig: str) -> str:
        v = sample.get(sig)
        w = width[sig.rstrip("0123456789")]
        if v is None:
            return "0" * w
        return v[-w:] if len(v) > w else v

    def lane_sig(base: str, l: int, own_only: bool) -> str | None:
        """Lane l's signal (§13.1, §12.1): its own when bound, else lane 0's
        for startblock/syncheader/datavalid; None when neither is bound."""
        name = base if l == 0 else f"{base}{l}"
        if name in sb:
            return name
        if own_only or l == 0 or base not in sb:
            return None
        return base

    def lane_in(src: dict, l: int) -> tuple:
        gap = None
        rv, ti = lane_sig("rxvalid", l, True), lane_sig("txelecidle", l, True)
        if rv is not None and val(src, rv) == "0":
            gap = "rxvalid"
        elif ti is not None and val(src, ti) == "1":
            gap = "txelecidle"
        d = val(src, "data" if l == 0 else f"data{l}")
        s_b, s_h, s_d = lane_sig("startblock", l, False), lane_sig("syncheader", l, False), \
            lane_sig("datavalid", l, False)
        sbv = val(src, s_b) if s_b else "0"
        dvv = val(src, s_d) if s_d else "1"
        shv = val(src, s_h) if s_h else "00"
        if gap is None and (any(c in "xz" for c in d + sbv + dvv) or
                            (sbv == "1" and any(c in "xz" for c in shv))):
            gap = "unknown"
        clean = lambda s: int(s.replace("x", "0").replace("z", "0"), 2)  # noqa: E731
        return gap, dvv == "1", sbv == "1", clean(shv), clean(d)

    scr = Scrambler(kind, params["scrambling"], coalesce, show_idle)
    g3: G3Ref | None = None
    prev_rate = None
    last_known = None
    prev = None
    prev_t = None
    k = -1                          # §12.2: every rising edge counts
    for t, sample in host_samples(changes, end):
        if prev is not None and val(prev, "pclk") == "0" and val(sample, "pclk") == "1":
            k += 1
            src = prev if params["sample_point"] == "before_edge" else sample
            tfs = t * fpt
            p = 0 if prev_t is None else tfs - prev_t
            prev_t = tfs
            span_e = (tfs, tfs + ((n - 1) * p) // n + p // n)
            if params["line_rate"] == "gen3":
                rate = 2
            elif "rate" in sb:
                rv = val(src, "rate")
                if any(c in "xz" for c in rv):
                    rate = prev_rate if prev_rate is not None else 0
                else:
                    rate = int(rv, 2)
                    if kind == "pipe" and rate != last_known:
                        names = {0: "2.5 GT/s", 1: "5.0 GT/s", 2: "8.0 GT/s", 3: "16.0 GT/s"}
                        scr.emit(Tx(span_e[0], span_e[1],
                                    f"Rate {names[rate]}" + (" (not decoded)" if rate == 3 else ""), False,
                                    [("type", "rate"), ("rate", names[rate]), ("code", rate)]))
                    last_known = rate
            else:
                rate = 0
            if rate >= 2:
                if prev_rate is None or prev_rate < 2:
                    scr.gate("rate change")
                    if scr.locked is None:
                        off = scr.pipes["off"]
                        span = (off.out[-1].start, off.out[-1].end) if off.out else (off.last_sym or (tfs, tfs))
                        scr._lock("off", span, "undetermined")
                    g3 = G3Ref(scr.pipes[scr.locked], params["scrambling"] == "off", show_idle, coalesce, bound,
                               int(params["max_skew"]))
                elif prev_rate == 2 and rate == 3:
                    g3.end("rate change")
                elif prev_rate == 3 and rate == 2:
                    g3.begin()
                prev_rate = rate
                if rate == 2:
                    g3.edge([lane_in(src, l) for l in range(bound)], n, k, tfs, p)
                prev = sample
                continue
            if prev_rate == 2:
                g3.end("rate change")
            if bound > 1:
                raise NotImplementedError("8b/10b edges on a multi-lane binding (no lane layer here)")
            prev_rate = rate
            gated = None
            if "rxvalid" in sb and val(src, "rxvalid") == "0":
                gated = "rxvalid"
            elif "txelecidle" in sb and val(src, "txelecidle") == "1":
                gated = "txelecidle"
            d, dk = val(src, "data"), val(src, "datak")
            if gated:
                scr.gate(gated)
            elif any(c in "xz" for c in d + dk):
                scr.xz_edge(*span_e)
            else:
                dv, kv = int(d, 2), int(dk, 2)
                for j in range(n):
                    scr.symbol((dv >> (8 * j)) & 0xFF, bool((kv >> j) & 1), tfs + (j * p) // n, p // n)
        prev = sample
    if prev_rate == 2:
        g3.end("end of trace")
    scr.flush()
    return fpt, scr.finish()


def dart_string(s: str) -> str:
    esc = {'"': '\\"', "\\": "\\\\", "\b": "\\b", "\t": "\\t", "\n": "\\n", "\f": "\\f", "\r": "\\r"}
    return '"' + "".join(esc.get(c, f"\\u{ord(c):04x}" if ord(c) < 0x20 else c) for c in s) + '"'


def render(fpt: int, txs: list[Tx]) -> str:
    def sv(v):
        return ("true" if v else "false") if isinstance(v, bool) else str(v)
    rows = []
    for t in txs:
        f = "{" + ",".join(f"{dart_string(k)}:{dart_string(sv(v))}" for k, v in t.fields) + "}"
        rows.append((t.start // fpt, -(-t.end // fpt), t.label, t.err, f))
    rows.sort(key=lambda r: (r[0], r[1], r[2].encode(), r[3], r[4].encode()))
    if not rows:
        return "[\n]\n"
    return "[\n" + ",\n".join(
        f'{{"startTime":{a},"endTime":{b},"label":{dart_string(c)},"isError":{"true" if d else "false"},'
        f'"fields":{e}}}' for a, b, c, d, e in rows) + "\n]\n"


REC_FIELDS = ("bytes", "seq", "lcrc_ok", "nullified", "replay", "truncated")


def render_records(txs: list[Tx]) -> str:
    """SPEC §14: the records in host order (start, then end, stable), one
    canonical line each (docs/decoder-conventions.md "Streams"; the form
    `wcxhost --records` prints): exact femtosecond times, bytes as 0x hex."""
    rows = []
    for t in txs:
        r = t.rec
        if r is None:
            continue
        err = (not r["lcrc_ok"]) or r["nullified"] or r["truncated"]
        vals = []
        for k in REC_FIELDS:
            v = r[k]
            if isinstance(v, bool):
                s = "true" if v else "false"
            elif isinstance(v, bytes):
                s = '"0x' + v.hex() + '"'
            else:
                s = str(v)
            vals.append(f'"{k}":{s}')
        rows.append((t.start, t.end, f'{{"start_fs":{t.start},"end_fs":{t.end},'
                                     f'"error":{"true" if err else "false"},"fields":{{{",".join(vals)}}}}}'))
    rows.sort(key=lambda row: (row[0], row[1]))   # stable: emission order breaks ties
    if not rows:
        return "[\n]\n"
    return "[\n" + ",\n".join(row[2] for row in rows) + "\n]\n"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vcd", required=True)
    ap.add_argument("--bindings", required=True)
    ap.add_argument("--records", action="store_true", help="print the pcie.tlp records (SPEC §14)")
    args = ap.parse_args()
    with open(args.bindings, encoding="utf-8") as f:
        b = json.load(f)
    fpt, txs = decode(args.vcd, b)
    sys.stdout.write(render_records(txs) if args.records else render(fpt, txs))
    return 0


if __name__ == "__main__":
    sys.exit(main())
