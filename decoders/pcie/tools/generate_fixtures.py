#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Ferrite Engineering LLC
"""Regenerates decoders/pcie/fixtures/generated/ (and checks captured/).

    python3 decoders/pcie/tools/generate_fixtures.py           # write
    python3 decoders/pcie/tools/generate_fixtures.py --check   # CI: fail on drift
    python3 decoders/pcie/tools/generate_fixtures.py --list    # what each proves

Every fixture is built by ENCODING protocol units into PIPE symbols; its
expected transactions are computed from those units by the rules of
decoders/pcie/SPEC.md (pcie_fixture_lib.py), never by decoding. Standard
library only and deterministic: no clock, and payload bytes come from a seeded
generator.
"""

from __future__ import annotations

import argparse
import os
import sys
import tempfile
from dataclasses import dataclass, field

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import pcie_fixture_lib as L  # noqa: E402
import pcie_gen3_lib as G3  # noqa: E402
import pcie_multilane_lib as M  # noqa: E402
from pcie_fixture_lib import (COM, EDB, EIE, END, FTS, IDL, PAD, SDP, SKP, STP,  # noqa: E402
                              Clocking, Dllp, Stream, Tlp, Tx, VcdNames)

FIXTURES_DIR = os.path.join(os.path.dirname(HERE), "fixtures")
GENERATED = os.path.join(FIXTURES_DIR, "generated")
CAPTURED = os.path.join(FIXTURES_DIR, "captured")


@dataclass
class Fixture:
    name: str
    proves: str
    decoder: str
    lanes: int
    build: object
    clk: Clocking
    names: VcdNames = field(default_factory=VcdNames)
    params: dict = field(default_factory=dict)
    scrambled: bool = False


FIXTURES: list[Fixture] = []


def fixture(name: str, proves: str, kind: str, lanes: int, clk: Clocking, names: VcdNames | None = None,
            params: dict | None = None, scrambled: bool = False):
    def wrap(fn):
        FIXTURES.append(Fixture(name, proves, f"ferrite.pcie_{kind}_w{8 * lanes}", lanes, fn, clk,
                                names or VcdNames(), params or {}, scrambled))
        return fn
    return wrap


# ── building blocks ──────────────────────────────────────────────────────────

class Seq:
    def __init__(self, start: int = 0) -> None:
        self.v = start

    def __call__(self) -> int:
        v = self.v
        self.v = (self.v + 1) % 4096
        return v


ALL_DLLPS = [
    Dllp("ack", seq=12), Dllp("ack", seq=0), Dllp("ack", seq=4095), Dllp("nak", seq=5),
    Dllp("pm_enter_l1"), Dllp("pm_enter_l23"), Dllp("pm_as_request_l1"), Dllp("pm_request_ack"),
    Dllp("vendor", payload=0x123456), Dllp("vendor", payload=0x00ABCD),
    Dllp("initfc1_p", vc=0, hdr=32, data=1008), Dllp("initfc1_np", vc=0, hdr=32, data=1),
    Dllp("initfc1_cpl", vc=0, hdr=0, data=0), Dllp("initfc2_p", vc=1, hdr=255, data=4095),
    Dllp("initfc2_np", vc=2, hdr=1, data=2), Dllp("initfc2_cpl", vc=7, hdr=128, data=2048),
    Dllp("updatefc_p", vc=0, hdr=10, data=200), Dllp("updatefc_np", vc=3, hdr=3, data=0),
    Dllp("updatefc_cpl", vc=0, hdr=64, data=768),
    Dllp("reserved", byte0=0x01), Dllp("reserved", byte0=0x31), Dllp("reserved", byte0=0x48),
    Dllp("reserved", byte0=0xFF, payload=0x010203),
]


def tlp_catalogue(seq: Seq) -> list[Tlp]:
    """Every SPEC §8.2 name, plus TD/EP/TC variety and two unknown types."""
    return [
        Tlp("MRd32", seq(), length_dw=1, rng_seed=11),
        Tlp("MRd64", seq(), length_dw=4, tc=2, rng_seed=12),
        Tlp("MRdLk32", seq(), length_dw=1, rng_seed=13),
        Tlp("MRdLk64", seq(), length_dw=2, rng_seed=14),
        Tlp("MWr32", seq(), length_dw=1, rng_seed=15),
        Tlp("MWr64", seq(), length_dw=8, tc=7, rng_seed=16),
        Tlp("MWr32", seq(), length_dw=2, td=True, rng_seed=17),          # TD=1, ECRC
        Tlp("MWr32", seq(), length_dw=1, ep=True, tc=5, rng_seed=18),
        Tlp("IORd", seq(), length_dw=1, rng_seed=19),
        Tlp("IOWr", seq(), length_dw=1, rng_seed=20),
        Tlp("CfgRd0", seq(), length_dw=1, rng_seed=21),
        Tlp("CfgWr0", seq(), length_dw=1, rng_seed=22),
        Tlp("CfgRd1", seq(), length_dw=1, rng_seed=23),
        Tlp("CfgWr1", seq(), length_dw=1, td=True, rng_seed=24),
        Tlp("Msg", seq(), length_dw=1024, msg_routing=4, rng_seed=25),    # Length 0 -> 1024
        Tlp("MsgD", seq(), length_dw=1, msg_routing=0, rng_seed=26),
        Tlp("Cpl", seq(), length_dw=1, rng_seed=27),
        Tlp("CplD", seq(), length_dw=3, rng_seed=28),
        Tlp("CplLk", seq(), length_dw=1, rng_seed=29),
        Tlp("CplDLk", seq(), length_dw=1, rng_seed=30),
        Tlp("MRd64", seq(), length_dw=1, td=True, rng_seed=31),
        Tlp("Type 0x7F", seq(), length_dw=1, byte0=0x7F, rng_seed=32),     # Fmt 011, Type 11111
        Tlp("Type 0x90", seq(), length_dw=1, byte0=0x90, rng_seed=33),     # Fmt 100 (prefix)
        Tlp("Type 0x18", seq(), length_dw=1, byte0=0x18, rng_seed=34),     # Fmt 000, Type 11000
    ]


def to_lane(st: Stream, lane: int) -> None:
    """Idle symbols so that the next unit starts at byte lane `lane`."""
    n = (lane - st.pos()) % st.n
    if n:
        st.idle(n)


def end_with(st: Stream, size: int, min_idle: int = 0) -> None:
    """Idle so that a final unit of `size` symbols ends on a word boundary;
    with show_idle the idle run must be 0 or >= 2 symbols."""
    n = (-(st.pos() + size)) % st.n
    while 0 < n < min_idle:
        n += st.n
    if n:
        st.idle(n)


def walk_lanes(st: Stream, seq: Seq | None, rng0: int = 100) -> None:
    """For every starting byte lane: DLLP, TLP, DLLP back to back (no idle
    between them)."""
    seq = seq or Seq(0)
    for lane in range(st.n):
        to_lane(st, lane)
        st.dllp(Dllp("ack", seq=lane))
        st.tlp(Tlp("MWr32", seq(), length_dw=1 + (lane % 3), rng_seed=rng0 + lane))
        st.dllp(Dllp("updatefc_p", vc=0, hdr=lane + 1, data=8 * lane + 3))
        st.tlp(Tlp("MRd64", seq(), length_dw=2, rng_seed=rng0 + 50 + lane))


# ── PIPE decoder fixtures ────────────────────────────────────────────────────

# TS1/TS2 decode (PAD/PAD, link set, lane set), coalescing into ×N runs, runs ended by a SKP and by a content change.
@fixture("pipe_training_coalesce_w8_1ns", "TS1/TS2 fields and coalescing; runs end at SKP and at a changed TS",
         "pipe", 1, Clocking((1, "ns"), period=8), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.ts("ts1", None, None, n_fts=24, count=4)
    st.ts("ts1", 0, None, n_fts=24, count=2)
    st.ts("ts1", 0, 0, n_fts=24, count=2)
    st.ts("ts2", 0, 0, n_fts=24, count=8)
    st.skp()
    st.ts("ts2", 0, 0, n_fts=24, count=2)
    st.ts("ts1", 0, 0, n_fts=40, count=1)
    st.ts("ts1", 0, 0, n_fts=24, count=1)
    st.ts("ts1", 255, 31, n_fts=0, count=3)
    st.skp()


# coalesce=false: every TS/FTS/EIEOS is its own transaction, count 1, no ×1; data changes mid-cycle.
@fixture("pipe_training_nocoalesce_w16_1ps", "coalesce=false: one transaction per ordered set, count 1, no ×1",
         "pipe", 2, Clocking((1, "ps"), period=4000, change="delay", delay=1300),
         params={"scrambling": "off", "coalesce": False})
def _(st: Stream) -> None:
    st.ts("ts1", None, None, n_fts=24, count=3)
    st.ts("ts2", 3, 0, n_fts=128, rate=0x06, count=2)
    st.fts(3)
    st.eios()
    st.eieos(2)
    st.skp()
    st.ts("ts1", 3, 0, n_fts=128, rate=0x06, ctrl=0x01, count=1)
    st.skp(2)
    st.pad_idle()


# SKP OS with 1-5 SKPs, FTS ×N, EIOS, EIEOS ×N, gen2 rate bits, every training-control bit; 10 ps timescale.
@fixture("pipe_ordered_sets_w32_10ps", "SKP x1..x5, FTS/EIEOS runs, EIOS, gen1/gen2 rate ids, every training-control bit",
         "pipe", 4, Clocking((10, "ps"), period=1600, change="delay", delay=400), params={"scrambling": "off"})
def _(st: Stream) -> None:
    for n in (1, 2, 3, 4, 5):
        st.skp(n)
    st.fts(4)
    st.skp()
    st.ts("ts1", 7, 0, n_fts=255, rate=0x06, count=2)
    st.ts("ts1", 7, 0, n_fts=255, rate=0x86, count=1)
    st.ts("ts2", 7, 0, n_fts=255, rate=0x06, ctrl=0x01)
    st.ts("ts1", 7, 0, n_fts=255, rate=0x02, ctrl=0x02)
    st.ts("ts1", 7, 0, n_fts=255, rate=0x02, ctrl=0x04)
    st.ts("ts1", 7, 0, n_fts=255, rate=0x02, ctrl=0x08)
    st.ts("ts1", 7, 0, n_fts=255, rate=0x02, ctrl=0x10)
    st.ts("ts2", None, None, n_fts=1, rate=0x02, ctrl=0x1F)
    st.eios()
    st.eios()
    st.eieos(3)
    st.fts(2)
    st.pad_idle()


# show_idle=true: idle runs (one starting on the very first edge, where P_1 = 0), broken by SKP and packets; odd period at 100 fs.
@fixture("pipe_idle_show_w64_100fs", "show_idle=true idle runs, first-edge zero-duration symbols, floor(j*P/N) at an odd period",
         "pipe", 8, Clocking((100, "fs"), period=4001), params={"scrambling": "off", "show_idle": True})
def _(st: Stream) -> None:
    st.idle(11)
    st.skp()
    st.idle(5)
    st.dllp(Dllp("ack", seq=1))
    st.idle(2)
    st.tlp(Tlp("MRd32", 0, length_dw=1, rng_seed=5))
    st.idle(9)
    st.skp(2)
    st.idle(3)
    st.ts("ts1", 0, 0, count=2)
    st.idle(4)
    st.dllp(Dllp("updatefc_np", hdr=4, data=40))
    end_with(st, 4, min_idle=2)
    st.eios()


# DLLP and TLP frames starting at every byte lane of a 64-bit word, back to back; EDB frames; frames of invalid length.
@fixture("pipe_frames_lanes_w64_1ns", "frames at every byte lane, back to back; EDB frames; PIPE decoder does not check CRC or length",
         "pipe", 8, Clocking((1, "ns"), period=4), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    walk_lanes(st, Seq(10))
    st.tlp(Tlp("MWr32", 30, length_dw=1, rng_seed=7), lcrc="invert", end=EDB)
    st.tlp(Tlp("MWr32", 31, length_dw=1, rng_seed=8), lcrc="bad", end=EDB)
    st.tlp(Tlp("MWr32", 32, length_dw=1, rng_seed=9), lcrc="bad")
    st.dllp(Dllp("ack", seq=7), crc=b"\x00\x00")
    st.raw_dllp_bytes(bytes([0x00, 0x00, 0x00, 0x01, 0x02]))
    st.raw_tlp_bytes(bytes(range(1, 18)))
    st.pad_idle()


# Same frames at 32 bits with data changing between edges (testbench-with-delays style).
@fixture("pipe_frames_lanes_w32_delayed_1ps", "frames at every lane of a 32-bit word, data changing mid-cycle",
         "pipe", 4, Clocking((1, "ps"), period=16000, change="delay", delay=3000), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    walk_lanes(st, Seq(4090))
    st.pad_idle()


# sample_point=at_edge with data changing on the clock edge: each word is captured at the edge it changes on.
@fixture("pipe_at_edge_w16_1ns", "sample_point=at_edge reads the sample in which pclk rose",
         "pipe", 2, Clocking((1, "ns"), period=8, sample_point="at_edge"),
         params={"scrambling": "off", "sample_point": "at_edge"})
def _(st: Stream) -> None:
    st.ts("ts1", None, None, count=2)
    st.skp()
    st.idle(3)
    st.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    st.tlp(Tlp("CfgRd0", 1, rng_seed=3))
    st.idle(1)
    st.dllp(Dllp("ack", seq=1))
    st.pad_idle()


# scrambling=on: D symbols before the first COM discarded; TS symbols unscrambled; SKP does not advance the LFSR; descrambled idle shown.
@fixture("pipe_scrambled_on_w16_1ps", "scrambling=on: pre-COM data discarded, TS bypass, SKP inside idle, descrambled idle runs",
         "pipe", 2, Clocking((1, "ps"), period=8000), params={"scrambling": "on", "show_idle": True}, scrambled=True)
def _(st: Stream) -> None:
    st.pre_com(bytes([0x12, 0x34, 0x00, 0x56]))
    st.skp()
    st.ts("ts1", 0, 0, count=2)
    st.idle(6)
    st.skp()
    st.idle(4)
    st.dllp(Dllp("ack", seq=3))
    st.idle(2)
    st.tlp(Tlp("MWr32", 4, length_dw=2, rng_seed=44))
    st.idle(3)
    st.stray(bytes([0x11, 0x22, 0x33]))
    st.idle(3)
    st.skp(1)
    st.idle(2)
    st.dllp(Dllp("updatefc_cpl", hdr=2, data=64))
    end_with(st, 4, min_idle=2)
    st.eios()


# auto: a scrambled stream locks to on at its first valid DLLP; the earlier ordered sets come from the on buffer.
@fixture("pipe_auto_on_w32_1ns", "auto locks to on at the first packet valid only when descrambled",
         "pipe", 4, Clocking((1, "ns"), period=16), scrambled=True)
def _(st: Stream) -> None:
    st.skp()
    st.ts("ts1", 0, 0, count=4)
    st.ts("ts2", 0, 0, count=2)
    st.idle(8)
    st.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    st.idle(4)
    st.dllp(Dllp("initfc1_np", hdr=32, data=1))
    st.tlp(Tlp("MRd32", 0, rng_seed=9))
    st.idle(4)
    st.skp()
    st.pad_idle()


# auto on a plain stream: locks to off at the first valid TLP; a later packet valid only when descrambled changes nothing.
@fixture("pipe_auto_off_w8_1ps", "auto locks to off at the first valid packet (a TLP), then runs off only",
         "pipe", 1, Clocking((1, "ps"), period=4000))
def _(st: Stream) -> None:
    st.skp()
    st.ts("ts1", 0, 0, count=2)
    st.idle(3)
    st.dllp(Dllp("ack", seq=1), crc=b"\x12\x34")
    st.tlp(Tlp("MWr32", 0, rng_seed=2))
    st.idle(2)
    st.contrived_dllp(Dllp("ack", seq=0))
    st.dllp(Dllp("ack", seq=0))
    st.skp()


# auto: a TS1 with Disable Scrambling locks to off before any packet (notice spans that TS), though the next DLLP is valid only descrambled.
@fixture("pipe_auto_ds_w16_10ps", "auto: Training Control bit 3 (Disable Scrambling) locks to off: 'Scrambling: off (training sets)'",
         "pipe", 2, Clocking((10, "ps"), period=800))
def _(st: Stream) -> None:
    st.ts("ts1", 0, 0, ctrl=0x08, count=2)
    st.contrived_dllp(Dllp("ack", seq=9))
    st.skp()
    st.idle(2)
    st.dllp(Dllp("ack", seq=10))
    st.pad_idle()


# auto with no valid packet anywhere: off (undetermined) at flush, spanning the last buffered transaction (an EIOS).
@fixture("pipe_auto_undetermined_w8_1ns", "auto never locks without a valid packet: off (undetermined) spans the last transaction",
         "pipe", 1, Clocking((1, "ns"), period=4))
def _(st: Stream) -> None:
    st.ts("ts1", None, None, count=2)
    st.skp()
    st.idle(2)
    st.dllp(Dllp("ack", seq=2), crc=b"\xAA\xBB")
    st.tlp(Tlp("MRd32", 1, rng_seed=6), lcrc="bad")
    st.idle(2)
    st.eios()
    st.idle(3)


# Errors common to both decoders, seen by the PIPE decoder.
@fixture("pipe_errors_w8_1ns", "invalid K, truncation by STP/SDP/COM, END/EDB without start, K in packet, stray data, unknown OS",
         "pipe", 1, Clocking((1, "ns"), period=8), params={"scrambling": "off"})
def _(st: Stream) -> None:
    common_errors(st)


def common_errors(st: Stream) -> None:
    st.skp()
    st.idle(2)
    st.invalid_k(0x9C)
    st.idle(1)
    st.invalid_k(0xDC)
    st.truncated("tlp", bytes([0x00, 0x05, 0x40, 0x00]), by="STP")
    st.tlp(Tlp("MWr32", 5, rng_seed=51))
    st.truncated("dllp", bytes([0x00, 0x00]), by="SDP")
    st.dllp(Dllp("ack", seq=5))
    st.truncated("tlp", bytes([0x00, 0x06, 0x00, 0x00, 0x00, 0x01]), by="COM")
    st.skp()
    st.idle(2)
    st.unmatched_end(END)
    st.idle(1)
    st.unmatched_end(EDB)
    st.k_in_packet("dllp", bytes([0x00, 0x00]), PAD)
    st.dllp(Dllp("ack", seq=6))
    st.k_in_packet("tlp", bytes([0x00, 0x07, 0x00]), SKP)
    st.idle(2)
    st.stray(bytes([0x12, 0x34, 0x56]))
    st.idle(2)
    st.stray(bytes([0xA5]))
    st.dllp(Dllp("ack", seq=7))
    st.ts("ts1", 0, 0, sym6=0x00)
    st.idle(2)
    st.os_misfit([FTS, FTS], 0x00)
    st.idle(3)
    st.truncated("dllp", b"", by="SDP")
    st.dllp(Dllp("nak", seq=6))
    st.skp()
    st.pad_idle()


# X/Z on data or datak: one error per run of edges; an open packet is dropped silently.
@fixture("pipe_xz_w16_1ps", "X/Z runs (whole bus, one bit, datak only) and the silent drop of an open packet",
         "pipe", 2, Clocking((1, "ps"), period=4000), params={"scrambling": "off"})
def _(st: Stream) -> None:
    xz_body(st)


def xz_body(st: Stream) -> None:
    w = 8 * st.n
    st.skp()
    st.dllp(Dllp("ack", seq=1))
    st.pad_idle()
    to_lane(st, st.n - 3 if st.n >= 3 else 0)
    st.dropped("tlp", bytes([0x00, 0x01, 0x40])[: (-(st.pos() + 1)) % st.n or st.n])
    assert st.aligned()
    st.xz(3, data="x")
    st.idle(st.n * 2)
    st.dllp(Dllp("ack", seq=2))
    st.pad_idle()
    st.xz(1, data=0, datak="z")
    st.idle(st.n)
    st.xz(2, data=["0" * (w - 4) + "x000", "z" + "1" * (w - 1)])
    st.dllp(Dllp("ack", seq=3))
    st.pad_idle()


# rxvalid gating: gated edges contribute no symbols; an open TLP is truncated by rxvalid.
@fixture("pipe_gating_rxvalid_w32_1ns", "rxvalid=0 edges are ignored; an open TLP is reported truncated by rxvalid",
         "pipe", 4, Clocking((1, "ns"), period=16), names=VcdNames(rxvalid="rx_valid"),
         params={"scrambling": "off"})
def _(st: Stream) -> None:
    gating_body(st, "rxvalid")


def gating_body(st: Stream, sig: str) -> None:
    n = st.n
    st.skp()
    st.idle(4)
    st.dllp(Dllp("ack", seq=1))
    st.pad_idle()
    junk = [(0xFDFDFDFD_FDFDFDFD & ((1 << (8 * n)) - 1), (1 << n) - 1),
            (0x5C5C5C5C_5C5C5C5C & ((1 << (8 * n)) - 1), (1 << n) - 1)]
    st.gate(sig, 2, bus=junk)
    st.dllp(Dllp("ack", seq=2))
    t = Tlp("MWr32", 9, length_dw=4, rng_seed=77).bytes()
    body = bytes([0x00, 0x09]) + t
    cut = (-(st.pos() + 1)) % n + n          # STP + cut bytes end on a word boundary
    st.truncated("tlp", body[:cut], by=sig)
    mask = (1 << (8 * n)) - 1
    st.gate(sig, 3, bus=[(0x11223344 & mask, 0), (0, (1 << n) - 1), (0xFDFDFDFD_FDFDFDFD & mask, (1 << n) - 1)])
    st.idle(2)
    st.dllp(Dllp("ack", seq=3))
    st.pad_idle()


# txelecidle gating after an EIOS, with a DLLP truncated by txelecidle; 10 ps timescale.
@fixture("pipe_gating_txelecidle_w8_10ps", "txelecidle=1 edges are ignored; an open DLLP is truncated by txelecidle",
         "pipe", 1, Clocking((10, "ps"), period=400), names=VcdNames(data="tx_data", datak="tx_datak",
                                                                    txelecidle="tx_elec_idle"),
         params={"scrambling": "off"})
def _(st: Stream) -> None:
    txelecidle_body(st)


def txelecidle_body(st: Stream) -> None:
    st.skp()
    st.dllp(Dllp("ack", seq=4))
    st.eios()
    st.gate("txelecidle", 6, bus=[(0, 0)] * 6)
    st.fts(2)
    st.skp()
    st.idle(2)
    st.truncated("dllp", bytes([0x00, 0x00, 0x00]), by="txelecidle")
    st.gate("txelecidle", 3, bus=[(0x04, 0), (0xFD, 1), (0x00, 0)])
    st.idle(2)
    st.dllp(Dllp("ack", seq=5))
    st.skp()


# RxStatus codes 001-111 (non-zero and changed from the previous edge), with repeats that must not re-report.
@fixture("pipe_rxstatus_w16_1ns", "RxStatus 001-111 labels and is_error; equal consecutive codes report once",
         "pipe", 2, Clocking((1, "ns"), period=8, change="delay", delay=2),
         names=VcdNames(rxstatus="rx_status"), params={"scrambling": "off"})
def _(st: Stream) -> None:
    rxstatus_body(st)


def rxstatus_body(st: Stream) -> None:
    st.skp()
    st.idle(2)
    for code, hold in ((1, 2), (0, 1), (2, 1), (3, 3), (4, 1), (0, 2), (4, 1), (5, 1), (6, 1),
                       (7, 2), (1, 1), (0, 1)):
        st.rxstatus(code)
        st.idle(2 * hold)
    st.dllp(Dllp("ack", seq=1))
    st.rxstatus(0)
    st.skp()


# A Gen1 -> Gen2 speed change halves the PIPE clock period: P_k is the measured interval; odd periods at 100 fs.
@fixture("pipe_rate_change_w64_100fs", "symbol times follow the measured period across a 2:1 clock change (odd fs periods)",
         "pipe", 8, Clocking((100, "fs"), period_fn=lambda k: 40001 if k < 9 else 20001, first_edge=3),
         params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    st.ts("ts1", 0, 0, rate=0x06, count=2)
    st.ts("ts2", 0, 0, rate=0x86, count=2)
    st.idle(4)
    st.eios()
    st.ts("ts1", 0, 0, rate=0x06, count=2)        # straddles the period change
    st.dllp(Dllp("updatefc_p", hdr=1, data=1))
    st.tlp(Tlp("MRd32", 0, rng_seed=1))
    st.skp()
    st.pad_idle()


# ── DLL decoder fixtures ─────────────────────────────────────────────────────

# Every DLLP type (Ack, Nak, PM x4, vendor, InitFC1/2 and UpdateFC x P/NP/Cpl, reserved) under default auto.
@fixture("dll_dllp_types_w8_1ns", "every DLLP type incl. vendor and reserved; default auto locks off at the first DLLP",
         "dll", 1, Clocking((1, "ns"), period=4))
def _(st: Stream) -> None:
    st.skp()
    for d in ALL_DLLPS:
        st.dllp(d)
        st.idle(1)
    st.skp()


# DLLP CRC mismatches (label suffix, expected_crc, error) and wrong DLLP lengths; data changing mid-cycle.
@fixture("dll_dllp_errors_w16_1ps", "DLLP CRC mismatch fields and DLLP length errors",
         "dll", 2, Clocking((1, "ps"), period=8000, change="delay", delay=2500), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    st.dllp(Dllp("ack", seq=12), crc=b"\x00\x00")
    st.dllp(Dllp("initfc1_p", hdr=32, data=1008), crc=b"\x35\xBD")
    st.dllp(Dllp("vendor", payload=0x123456), crc=b"\xFF\xFF")
    st.dllp(Dllp("nak", seq=5))
    st.raw_dllp_bytes(bytes([0x00, 0x00, 0x00, 0x05, 0x12]))
    st.raw_dllp_bytes(bytes([0x00, 0x00, 0x00, 0x05, 0x12, 0x34, 0x56]))
    st.raw_dllp_bytes(bytes([0x10]))
    st.dllp(Dllp("pm_request_ack"), crc=b"\x01\x02")
    st.dllp(Dllp("ack", seq=13))
    st.pad_idle()


# Every TLP name in SPEC §8.2 plus TD=1/ECRC, EP, TC, Length 0 = 1024 and unknown types; sequence increments.
@fixture("dll_tlp_types_w32_1ns", "TLP names, header fields, TD/ECRC, Length 0 = 1024, unknown types",
         "dll", 4, Clocking((1, "ns"), period=16), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    seq = Seq(0)
    for i, t in enumerate(tlp_catalogue(seq)):
        st.tlp(t)
        if i % 3 == 0:
            st.dllp(Dllp("ack", seq=t.seq))
        st.idle(i % 4)
    st.pad_idle()


# TLP error paths: length mismatch, invalid framing length, nullified, EDB with bad LCRC, LCRC mismatch; 10 ps.
@fixture("dll_tlp_errors_w64_10ps", "length mismatch, tlp_length, nullified TLP, EDB with bad LCRC, LCRC mismatch",
         "dll", 8, Clocking((10, "ps"), period=400), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    st.tlp(Tlp("MWr32", 0, length_dw=2, rng_seed=1))
    st.tlp(Tlp("MWr32", 1, length_dw=4, payload_dw=2, rng_seed=2))          # too little data
    st.tlp(Tlp("MRd32", 2, length_dw=1, payload_dw=1, rng_seed=3))          # data on a read
    st.tlp(Tlp("MWr64", 3, length_dw=1, td=True, payload_dw=3, rng_seed=4))  # TD and short
    st.raw_tlp_bytes(bytes([0x00, 0x04]) + bytes(8) + bytes(4))             # 14 < 18
    st.raw_tlp_bytes(bytes([0x00, 0x04]) + bytes(11) + bytes(4))            # 17: % 4
    st.raw_tlp_bytes(bytes([0x00, 0x04]) + bytes(17) + bytes(4))            # 23: % 4
    st.tlp(Tlp("MWr32", 4, rng_seed=5), lcrc="invert", end=EDB)               # nullified
    st.tlp(Tlp("CplD", 4, length_dw=2, rng_seed=6), lcrc="bad", end=EDB)     # EDB, bad LCRC
    st.tlp(Tlp("CplD", 4, length_dw=2, rng_seed=6), lcrc="good", end=EDB)    # EDB, good LCRC
    st.tlp(Tlp("MRd64", 4, rng_seed=7), lcrc="bad")                          # LCRC mismatch
    st.tlp(Tlp("MRd64", 4, rng_seed=7))
    st.pad_idle()


# Sequence tracking: increment, wrap 4095 -> 0, replay 1 and exactly 2048 behind, error 2049 behind and ahead.
@fixture("dll_sequence_w16_1ns", "sequence tracking: wrap, replay window edge (2048 / 2049), ahead, untracked TLPs",
         "dll", 2, Clocking((1, "ns"), period=8), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    plan = [4094, 4095, 0, 1, 1, 2, 2051, 2050, 2051, 2060, 2061]
    for i, s in enumerate(plan):
        st.tlp(Tlp("MWr32", s, rng_seed=200 + i))
        if i % 4 == 3:
            st.dllp(Dllp("ack", seq=s))
    st.tlp(Tlp("MWr32", 5, rng_seed=300), lcrc="bad")             # not tracked
    st.tlp(Tlp("MWr32", 2062, rng_seed=301), lcrc="invert", end=EDB)  # not tracked
    st.tlp(Tlp("MWr32", 2062, rng_seed=302))                       # still the next one
    st.tlp(Tlp("MWr32", 2062, length_dw=2, payload_dw=1, rng_seed=303))  # length mismatch + replay
    st.tlp(Tlp("MWr32", 2063, rng_seed=304))
    st.dllp(Dllp("nak", seq=2063))
    st.tlp(Tlp("MWr32", 1015, rng_seed=305))                       # 3144 behind = 952 ahead: error
    st.tlp(Tlp("MWr32", 1016, rng_seed=306))
    st.pad_idle()


# DLLPs and TLPs starting at every byte lane of a 64-bit word, back to back; zero-delay RTL dump.
@fixture("dll_lanes_w64_1ps", "DLL framing at every byte lane, back to back (64-bit, zero-delay)",
         "dll", 8, Clocking((1, "ps"), period=4000), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    walk_lanes(st, Seq(100))
    st.pad_idle()


# The same at 32 bits with data changing mid-cycle.
@fixture("dll_lanes_w32_delayed_1ns", "DLL framing at every lane of a 32-bit word, data changing mid-cycle",
         "dll", 4, Clocking((1, "ns"), period=16, change="delay", delay=5), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    walk_lanes(st, Seq(4093))
    st.pad_idle()


# The same at 16 bits on a 100 fs timescale.
@fixture("dll_lanes_w16_100fs", "DLL framing at both lanes of a 16-bit word (100 fs ticks)",
         "dll", 2, Clocking((100, "fs"), period=80000), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    walk_lanes(st, Seq(7))
    st.pad_idle()


# scrambling=on for the DLL decoder: pre-COM data discarded, descrambled packets, SKPs between idles, stray data.
@fixture("dll_scrambled_on_w32_1ps", "scrambling=on: descrambled DLLPs and TLPs, SKP not advancing the LFSR",
         "dll", 4, Clocking((1, "ps"), period=16000), params={"scrambling": "on"}, scrambled=True)
def _(st: Stream) -> None:
    st.pre_com(bytes([0xFB, 0x00, 0x5C, 0x01, 0xFD, 0x99]))
    st.skp()
    st.ts("ts1", 0, 0, count=2)
    st.idle(5)
    st.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    st.idle(3)
    st.skp(2)
    st.idle(1)
    seq = Seq(0)
    st.tlp(Tlp("MWr64", seq(), length_dw=3, rng_seed=61))
    st.dllp(Dllp("ack", seq=0))
    st.skp()
    st.tlp(Tlp("CplD", seq(), length_dw=1, rng_seed=62))
    st.idle(2)
    st.stray(bytes([0x0F, 0xF0]))
    st.idle(2)
    st.dllp(Dllp("ack", seq=1), crc=b"\x00\x01")
    st.pad_idle()


# auto on a scrambled stream (64-bit): on wins; errors before the lock come from the on buffer.
@fixture("dll_auto_on_w64_1ns", "auto locks to on; pre-lock transactions are the on pipeline's",
         "dll", 8, Clocking((1, "ns"), period=8), scrambled=True)
def _(st: Stream) -> None:
    st.skp()
    st.ts("ts1", 0, 0, count=2)
    st.idle(5)
    st.stray(bytes([0x42]))
    st.idle(2)
    st.dllp(Dllp("ack", seq=0), crc=b"\x00\x00")
    st.idle(3)
    st.tlp(Tlp("MRd32", 0, rng_seed=81))
    st.dllp(Dllp("ack", seq=0))
    st.skp()
    st.tlp(Tlp("MRd32", 1, rng_seed=82))
    st.pad_idle()


# auto on a plain stream (16-bit, 100 fs): off wins at the first good DLLP; a later on-only-valid DLLP is a CRC mismatch.
@fixture("dll_auto_off_w16_100fs", "auto locks to off; afterwards only the off pipeline runs",
         "dll", 2, Clocking((100, "fs"), period=40000))
def _(st: Stream) -> None:
    st.skp()
    st.idle(2)
    st.dllp(Dllp("ack", seq=1), crc=b"\x99\x99")
    st.stray(bytes([0x07, 0x08]))
    st.dllp(Dllp("initfc1_cpl"))
    st.contrived_dllp(Dllp("initfc2_cpl"))
    st.tlp(Tlp("MWr32", 0, rng_seed=91))
    st.pad_idle()


# auto, scrambled stream: the descrambled-valid DLLP comes first, so on wins even though a later DLLP is valid raw.
@fixture("dll_auto_first_valid_on_w8_1ps", "auto: the first pipeline to close a valid packet wins (on first, off-valid later)",
         "dll", 1, Clocking((1, "ps"), period=2000), scrambled=True)
def _(st: Stream) -> None:
    st.skp()
    st.idle(4)
    st.dllp(Dllp("ack", seq=100))             # valid descrambled: closes first
    st.idle(2)
    st.contrived_dllp(Dllp("ack", seq=101))   # valid only raw: on already won
    st.dllp(Dllp("ack", seq=102))
    st.skp()


# auto, plain stream: the raw-valid DLLP closes before the descrambled-valid one, so off wins.
@fixture("dll_auto_first_valid_off_w32_10ps", "auto: a raw-valid DLLP before a descrambled-valid one locks off",
         "dll", 4, Clocking((10, "ps"), period=1600))
def _(st: Stream) -> None:
    st.skp()
    st.idle(4)
    st.dllp(Dllp("ack", seq=200))
    st.contrived_dllp(Dllp("ack", seq=201))
    st.dllp(Dllp("ack", seq=202))
    st.pad_idle()


# auto with only ordered sets: no transaction is ever buffered, so off (undetermined) spans the last symbol.
@fixture("dll_auto_undetermined_os_only_w32_10ps", "auto with nothing buffered: off (undetermined) spans the last symbol",
         "dll", 4, Clocking((10, "ps"), period=1600))
def _(st: Stream) -> None:
    st.ts("ts1", None, None, count=4)
    st.ts("ts2", 0, 0, count=2)
    st.skp()
    st.fts(3)
    st.eios()


# auto with bad packets only: off (undetermined) spans the last buffered transaction.
@fixture("dll_auto_undetermined_w8_1ns", "auto with only bad packets: off (undetermined) spans the last buffered error",
         "dll", 1, Clocking((1, "ns"), period=4))
def _(st: Stream) -> None:
    st.skp()
    st.dllp(Dllp("ack", seq=1), crc=b"\x01\x01")
    st.tlp(Tlp("MRd32", 0, rng_seed=12), lcrc="bad")
    st.raw_dllp_bytes(bytes([0, 0, 0]))
    st.dllp(Dllp("nak", seq=1), crc=b"\x02\x02")
    st.idle(4)
    st.skp()


# auto: Disable Scrambling in TS1 locks off; the following DLLP is valid only descrambled and so reports a CRC mismatch.
@fixture("dll_auto_ds_w16_10ps", "auto: Disable Scrambling locks to off before any packet",
         "dll", 2, Clocking((10, "ps"), period=800))
def _(st: Stream) -> None:
    st.ts("ts1", 0, 0, ctrl=0x08, count=2)
    st.contrived_dllp(Dllp("ack", seq=9))
    st.skp()
    st.idle(2)
    st.dllp(Dllp("ack", seq=10))
    st.pad_idle()


# Common errors seen by the DLL decoder (32-bit).
@fixture("dll_errors_w32_1ns", "the SPEC §6 common errors through the DLL decoder",
         "dll", 4, Clocking((1, "ns"), period=16), params={"scrambling": "off"})
def _(st: Stream) -> None:
    common_errors(st)


# X/Z on the DLL decoder, with an open TLP dropped silently (8-bit, 1 ps).
@fixture("dll_xz_w8_1ps", "X/Z runs on the DLL decoder; an open packet is dropped without a truncation error",
         "dll", 1, Clocking((1, "ps"), period=4000), params={"scrambling": "off"})
def _(st: Stream) -> None:
    xz_body(st)


# Gating on the DLL decoder: rxvalid and txelecidle both bound; packets truncated by each.
@fixture("dll_gating_w16_1ns", "rxvalid and txelecidle gating on the DLL decoder, truncating open packets",
         "dll", 2, Clocking((1, "ns"), period=8), names=VcdNames(rxvalid="rx_valid", txelecidle="tx_elec_idle"),
         params={"scrambling": "off"})
def _(st: Stream) -> None:
    gating_body(st, "rxvalid")
    txelecidle_body(st)
    st.pad_idle()


# sample_point=at_edge on the DLL decoder: 64-bit, 100 fs, odd period.
@fixture("dll_at_edge_w64_100fs", "sample_point=at_edge on the DLL decoder (64-bit, odd period at 100 fs)",
         "dll", 8, Clocking((100, "fs"), period=8001, sample_point="at_edge"),
         params={"scrambling": "off", "sample_point": "at_edge"})
def _(st: Stream) -> None:
    st.skp()
    walk_lanes(st, Seq(0))
    st.pad_idle()


# rxstatus bound on the DLL decoder: it declares the signal and ignores it.
@fixture("dll_rxstatus_ignored_w16_1ns", "the DLL decoder ignores rxstatus",
         "dll", 2, Clocking((1, "ns"), period=8, change="delay", delay=2),
         names=VcdNames(rxstatus="rx_status"), params={"scrambling": "off"})
def _(st: Stream) -> None:
    rxstatus_body(st)

# SPEC §8.3: DLLP coalescing, every rule that starts or ends a run, at 16 bits under default auto.
FC1_TRIPLET = [Dllp("initfc1_cpl", hdr=0, data=0), Dllp("initfc1_np", hdr=32, data=1),
               Dllp("initfc1_p", hdr=32, data=1008)]     # Cpl NP P, the order one real DLL sends
FC2_TRIPLET = [Dllp("initfc2_p", hdr=32, data=1008), Dllp("initfc2_np", hdr=32, data=1),
               Dllp("initfc2_cpl", hdr=0, data=0)]
UFC_P = Dllp("updatefc_p", vc=0, hdr=10, data=200)


def coalesce_body(st: Stream) -> None:
    st.skp()
    # InitFC1 Cpl NP P three times, idle between DLLPs and a SKP OS inside
    # the run; then Cpl NP, cut short by InitFC2 (two single DLLPs).
    for i in range(3):
        for d in FC1_TRIPLET:
            st.dllp(d)
            st.idle(1)
        if i == 1:
            st.skp()
    st.dllp(FC1_TRIPLET[0])
    st.dllp(FC1_TRIPLET[1])
    # InitFC2 P NP Cpl twice, then a lone InitFC2-P before a TLP.
    for _ in range(2):
        for d in FC2_TRIPLET:
            st.dllp(d)
    st.dllp(FC2_TRIPLET[0])
    st.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=41))
    # UpdateFC-P x3 across idle and a SKP OS, ended by rxvalid gating; x2 after it.
    st.dllp(UFC_P)
    st.idle(3)
    st.dllp(UFC_P)
    st.skp()
    st.dllp(UFC_P)
    st.pad_idle()
    st.gate("rxvalid", 2)
    st.dllp(UFC_P)
    st.dllp(UFC_P)
    # Ack x3, a TS1, Ack x2; X/Z; Ack x2.
    ack = Dllp("ack", seq=7)
    for _ in range(3):
        st.dllp(ack)
    st.ts("ts1", 0, 0)
    st.dllp(ack)
    st.dllp(ack)
    st.pad_idle()
    st.xz(1)
    st.dllp(ack)
    st.dllp(ack)
    # FTS, EIOS and EIEOS each end a run.
    st.dllp(UFC_P)
    st.fts(1)
    st.dllp(UFC_P)
    st.eios()
    st.dllp(UFC_P)
    st.eieos(1)
    st.dllp(UFC_P)
    # P P NP Cpl: the first P is a single, the triplet starts at the second.
    p, np_, cpl = FC1_TRIPLET[2], FC1_TRIPLET[1], FC1_TRIPLET[0]
    for d in (p, p, np_, cpl):
        st.dllp(d)
    # DLLPs that do not coalesce end a run: a CRC mismatch, a reserved type.
    st.dllp(UFC_P)
    st.dllp(UFC_P, crc=bytes([0x00, 0x00]))
    st.dllp(UFC_P)
    st.dllp(Dllp("ack", seq=8))
    st.dllp(Dllp("reserved", byte0=0x01))
    st.dllp(Dllp("ack", seq=8))
    # So do data outside a packet and a DLLP length error.
    st.dllp(UFC_P)
    st.stray(bytes([0x55]))
    st.dllp(UFC_P)
    st.raw_dllp_bytes(bytes(5))
    st.dllp(UFC_P)
    # PM, Vendor and Nak runs; three InitFC2 of two VCs make no triplet.
    for _ in range(3):
        st.dllp(Dllp("pm_enter_l1"))
    for _ in range(2):
        st.dllp(Dllp("vendor", payload=0x00ABCD))
    for _ in range(2):
        st.dllp(Dllp("nak", seq=6))
    st.dllp(Dllp("initfc2_p", vc=1, hdr=1, data=1))
    st.dllp(Dllp("initfc2_np", vc=2, hdr=1, data=1))
    st.dllp(Dllp("initfc2_cpl", vc=1, hdr=1, data=1))
    # UpdateFC-NP x2 still open at the end of the trace (flush, §10.6).
    for _ in range(2):
        st.dllp(Dllp("updatefc_np", vc=3, hdr=3, data=0))
    st.idle(2)
    st.pad_idle()


@fixture("dll_coalesce_w16_10ps", "§8.3 DLLP and InitFC triplet runs: SKP and idle inside, every kind of end, flush",
         "dll", 2, Clocking((10, "ps"), period=800), names=VcdNames(rxvalid="rx_valid"))
def _(st: Stream) -> None:
    coalesce_body(st)


# The same traffic with coalesce=false: one transaction per DLLP, no count.
@fixture("dll_nocoalesce_w8_1ns", "coalesce=false on the DLL decoder: every DLLP its own transaction",
         "dll", 1, Clocking((1, "ns"), period=4), names=VcdNames(rxvalid="rx_valid"),
         params={"scrambling": "off", "coalesce": False})
def _(st: Stream) -> None:
    coalesce_body(st)


# ── cases settled by SPEC §10 ────────────────────────────────────────────────

# Lone coalescable units with coalesce=true (FTS, EIEOS, TS1, Idle ×1 show no ×1), a sixth SKP, lone K symbols outside; ends on a SKP OS.
@fixture("pipe_lone_units_w16_1ns", "§10.3 no ×1 for lone FTS/EIEOS/Idle; §10.2 sixth SKP and lone K are unexpected_k; trailing SKP OS",
         "pipe", 2, Clocking((1, "ns"), period=8), params={"scrambling": "off", "show_idle": True})
def _(st: Stream) -> None:
    st.skp()
    st.fts(1)
    st.idle(1)
    st.eieos(1)
    st.idle(1)
    st.ts("ts1", 0, 0, count=1)
    st.idle(2)
    st.skp(6)                      # COM + 5 SKP, then the 6th SKP outside
    st.idle(1)
    for k in (PAD, IDL, FTS, EIE):
        st.unexpected_k(k)
        st.idle(1)
    st.fts(2)
    st.idle(1)
    st.dllp(Dllp("ack", seq=1))
    st.idle(1)
    end_with(st, 3)
    st.skp(2)                      # still open at the end of the trace: emitted at flush


def frame_errors(st: Stream) -> None:
    seq = Seq(40)
    st.skp()
    st.idle(2)
    st.invalid_k_in_packet("dllp", bytes([0x00, 0x00]), 0x9C)   # invalid_k only, packet dropped
    st.dllp(Dllp("ack", seq=1))
    st.k_in_packet("dllp", bytes([0x00, 0x00]), IDL)            # dropped; the rest is stray data
    st.stray(bytes([0x0F, 0x22]))
    st.unmatched_end(END)
    st.invalid_k_in_packet("tlp", bytes([0x00, 0x05, 0x40]), 0xDC)
    st.stray(bytes([0x01, 0x02]))
    st.idle(1)
    st.dllp(Dllp("ack", seq=2), end=EDB)                        # dllp_edb
    st.raw_dllp_bytes(bytes([0x10, 0x00, 0x00]), end=EDB)       # dllp_edb, any length
    st.unexpected_k(SKP)
    st.idle(2)
    st.tlp(Tlp("MWr32", seq(), length_dw=1, rng_seed=401))       # seq 40 sets next = 41
    st.tlp(Tlp("MWr32", seq(), length_dw=2, payload_dw=1, rng_seed=402), lcrc="bad")  # LCRC + length
    st.tlp(Tlp("MWr32", 47, length_dw=2, payload_dw=1, rng_seed=403))  # length + sequence error
    st.tlp(Tlp("MWr32", 47, length_dw=4, payload_dw=1, rng_seed=404))  # length + replay
    st.tlp(Tlp("MWr32", 48, rng_seed=405))
    st.idle(1)
    st.dllp(Dllp("reserved", byte0=0x02))
    t = Tlp("MRd32", 49, rng_seed=406).bytes()
    body = bytes([0x00, 49]) + t
    cut = (-(st.pos() + 1)) % st.n or st.n
    st.open_at_end("tlp", body[:cut + st.n])                     # still open at the end


# SPEC §10.1/§10.2 framing errors through the DLL decoder: invalid K in a packet, data after a dropped packet, dllp_edb, multi-problem TLPs, open packet at end.
@fixture("dll_frame_errors_w8_1ps", "invalid K in a packet, dropped-packet leftovers, dllp_edb, joined TLP errors, packet open at end of trace",
         "dll", 1, Clocking((1, "ps"), period=4000), params={"scrambling": "off"})
def _(st: Stream) -> None:
    frame_errors(st)


# The same through the PIPE decoder (32-bit, 10 ps): the frame-level errors and the end-of-trace truncation.
@fixture("pipe_frame_errors_w32_10ps", "the §10.2 framing errors through the PIPE decoder; packet open at end of trace",
         "pipe", 4, Clocking((10, "ps"), period=1600, change="delay", delay=300), params={"scrambling": "off"})
def _(st: Stream) -> None:
    frame_errors(st)


# The same through the DLL decoder at 64 bits under auto: locks off at the first good packet.
@fixture("dll_frame_errors_w64_1ns", "the §10.2 framing errors at 64 bits under default auto",
         "dll", 8, Clocking((1, "ns"), period=8))
def _(st: Stream) -> None:
    frame_errors(st)


# EIEOS in a scrambled stream: its final D10.2 bypasses the descrambler (§10.3); lone and coalesced EIEOS.
@fixture("pipe_eieos_scrambled_w32_1ps", "scrambling=on: EIEOS symbol 15 is not descrambled; lone and coalesced EIEOS",
         "pipe", 4, Clocking((1, "ps"), period=16000), params={"scrambling": "on", "show_idle": True}, scrambled=True)
def _(st: Stream) -> None:
    st.skp()
    st.eieos(2)
    st.ts("ts1", 0, 0, rate=0x06, count=2)
    st.idle(3)
    st.eieos(1)
    st.idle(5)
    st.dllp(Dllp("ack", seq=4))
    st.idle(4)
    st.eieos(1)
    st.skp()


# The DLL decoder under auto on a scrambled stream with EIEOS: a misread symbol 15 would surface as unknown_os.
@fixture("dll_eieos_scrambled_auto_w64_1ns", "auto locks on across EIEOS whose symbol 15 bypasses the descrambler",
         "dll", 8, Clocking((1, "ns"), period=8), scrambled=True)
def _(st: Stream) -> None:
    st.eieos(1)
    st.ts("ts1", 0, 0, rate=0x06, count=2)
    st.idle(4)
    st.dllp(Dllp("updatefc_p", hdr=8, data=64))
    st.eieos(2)
    st.idle(3)
    st.tlp(Tlp("MWr32", 0, rng_seed=77))
    st.eieos(1)
    st.pad_idle()


# A coalesced TS1 run still in progress at the end of the trace is emitted at flush (§10.6 step 2).
@fixture("pipe_flush_ts_run_w8_1ns", "flush emits a coalesced TS1 run in progress",
         "pipe", 1, Clocking((1, "ns"), period=4), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    st.ts("ts2", 0, 0, count=2)
    st.ts("ts1", None, None, count=5)


# auto with no valid packet and a packet open at the end: the truncation is the last buffered transaction (§10.6 steps 3 and 5).
@fixture("dll_flush_undetermined_w16_10ps", "flush order: end-of-trace truncation, then off (undetermined) spanning it",
         "dll", 2, Clocking((10, "ps"), period=800))
def _(st: Stream) -> None:
    st.skp()
    st.dllp(Dllp("ack", seq=3), crc=b"\x00\x00")
    st.idle(2)
    st.open_at_end("dllp", bytes([0x00, 0x00, 0x00]))


# §10.7: a reserved DLLP with a CRC mismatch (joined sentences); an incomplete TS cut off by the end of the trace.
@fixture("dll_reserved_crc_os_end_w32_1ns", "reserved DLLP + CRC mismatch joins both sentences; partial TS1 at end is unknown_os",
         "dll", 4, Clocking((1, "ns"), period=16), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.skp()
    st.dllp(Dllp("reserved", byte0=0x01), crc=b"\x00\x00")
    st.dllp(Dllp("reserved", byte0=0x48))
    st.dllp(Dllp("ack", seq=7))
    end_with(st, 8)
    st.os_incomplete_at_end([(PAD, True), (PAD, True), (24, False), (0x02, False), (0x00, False),
                             (0x4A, False), (0x4A, False)])       # COM + 7 of a TS1's 15


# §10.6/§10.7 through the PIPE decoder: COM FTS FTS cut off by the end of the trace; a reserved DLLP frame with a bad CRC is just a frame.
@fixture("pipe_os_incomplete_end_w16_1ps", "incomplete FTS OS at end of trace: unknown_os, symbol = last symbol received",
         "pipe", 2, Clocking((1, "ps"), period=8000, change="delay", delay=1000), params={"scrambling": "off"})
def _(st: Stream) -> None:
    st.ts("ts1", 0, 0, count=2)
    st.fts(2)
    st.dllp(Dllp("reserved", byte0=0x01), crc=b"\x00\x00")
    end_with(st, 3)
    st.os_incomplete_at_end([(FTS, True), (FTS, True)])


def com_misfits(st: Stream) -> None:
    """COM then STP/SDP/COM/END/EDB: each misfit is consumed, so what the
    packet would have held is stray data and its END has no start."""
    st.skp()
    st.idle(2)
    st.os_bad_start(STP)
    st.stray(bytes([0x0A, 0x0B, 0x0C, 0x0D, 0x0E]))
    st.unmatched_end(END)
    st.idle(2)
    st.os_bad_start(SDP)
    st.stray(bytes([0x10, 0x20, 0x30]))
    st.unmatched_end(END)
    st.idle(1)
    st.os_bad_start(COM)          # the second COM is the misfit, not a new OS
    st.idle(3)
    st.os_bad_start(END)
    st.idle(1)
    st.os_bad_start(EDB)
    st.idle(2)
    st.dllp(Dllp("ack", seq=8))   # framing is back to normal
    st.os_bad_start(COM)
    st.skp()                       # after a consumed COM, a real SKP OS
    st.idle(2)


# §5.3: COM followed by STP, SDP, COM, END or EDB is unknown_os and the misfit is consumed (PIPE, off).
@fixture("pipe_com_misfit_w8_1ns", "COM + STP/SDP/COM/END/EDB: unknown_os consumes the misfit; leftovers are stray/unmatched",
         "pipe", 1, Clocking((1, "ns"), period=8), params={"scrambling": "off"})
def _(st: Stream) -> None:
    com_misfits(st)
    st.pad_idle()


# The same through the DLL decoder under default auto (locks off at the Ack), 32-bit, 1 ps.
@fixture("dll_com_misfit_w32_1ps", "COM misfits on the DLL decoder under auto",
         "dll", 4, Clocking((1, "ps"), period=16000))
def _(st: Stream) -> None:
    com_misfits(st)
    st.pad_idle()


# ── serial line decoders (SPEC §11) ──────────────────────────────────────────

@dataclass
class SerialFixture:
    name: str
    proves: str
    decoder: str
    build: object
    timescale: tuple
    params: dict
    scrambled: bool
    names: L.SerialNames


def serial(name: str, proves: str, kind: str, timescale: tuple, params: dict | None = None,
           scrambled: bool = False, names: L.SerialNames | None = None):
    def wrap(fn):
        FIXTURES.append(SerialFixture(name, proves, f"ferrite.pcie_{kind}", fn, timescale, params or {},
                                      scrambled, names or L.SerialNames()))
        return fn
    return wrap


NS = 1_000_000          # fs
PRE = ("data", bytes([0x00, 0x00, 0x00]), 3)     # the tail of logical idle sent before the receiver locks
BAD = "0011111011"      # SPEC §11.8's example: K28 6b with the wrong 4b form (a comma, but not a COM)
BAD2 = "1110000011"
BAD3 = "0000011110"


def serial_training(st: L.SerialStream) -> None:
    st.ts("ts1", None, None, n_fts=24, count=4)
    st.ts("ts1", 0, None, count=2)
    st.ts("ts2", 0, 0, count=4)
    st.skp()
    st.fts(2)
    st.skp()


# Gen1 at a fixed rate: X before the line is active shows nothing; pre-lock bits are ignored; lock on the first COM (RD-); TS/SKP/FTS/packets at 400 ps per bit; the last symbol is decoded because a transition follows it; redundant value writes do not end a run.
@serial("serial_gen1_training_1ps", "Gen1 lock (RD- COM), pre-lock bits ignored, TS/SKP/FTS/EIOS and frames at UI 400 ps, redundant samples",
        "serial", (1, "ps"), params={"rate": "gen1", "scrambling": "off"},
        names=L.SerialNames(complement="txn", redundant=True))
def _(st: L.SerialStream) -> None:
    st.lead(("x", 2 * NS))
    st.burst("gen1", rd=-1, prelock=[PRE, ("bits", "01")])
    serial_training(st)
    st.idle(4)
    st.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    st.idle(2)
    st.tlp(Tlp("MRd32", 0, rng_seed=3))
    st.idle(3)
    st.skp(2)
    st.eios()


# Gen2 at a fixed rate, scrambled, scrambling=on with show_idle: lock on an RD+ COM (1100000101), EIEOS (K28.7 runs carry commas but no COM), descrambled idle runs and packets at 200 ps per bit.
@serial("serial_gen2_scrambled_10ps", "Gen2 lock on an RD+ COM, EIEOS, scrambling=on, show_idle, frames at UI 200 ps",
        "serial", (10, "ps"), params={"rate": "gen2", "scrambling": "on", "show_idle": True}, scrambled=True)
def _(st: L.SerialStream) -> None:
    st.burst("gen2", rd=1, prelock=[("data", bytes([0x00, 0x00]), 6)])
    st.eieos(2)
    st.ts("ts1", 0, 0, rate=0x06, count=2)
    st.ts("ts2", 0, 0, rate=0x06, count=2)
    st.idle(6)
    st.dllp(Dllp("ack", seq=3))
    st.idle(3)
    st.tlp(Tlp("MWr32", 0, length_dw=2, rng_seed=21))
    st.idle(4)
    st.skp()
    st.idle(2)
    st.eios()


# rate=auto: a Gen2 burst decided by a 299.9 ps run after a run of exactly 300 ps (not shorter, so not deciding); a Gen1 burst decided after 40 runs; a short Gen1 burst (< 40 runs, the first a run of exactly 8 ns, which is bits, not idle) decided when X/Z idle ends it; the open idle at the end spans to the last sample.
@serial("serial_rate_auto_100fs", "rate=auto: Gen2 on a run < 300 ps (300 ps exactly does not decide), Gen1 at 40 runs, Gen1 when the burst ends first; 8 ns run is bits",
        "serial", (100, "fs"), params={"rate": "auto", "scrambling": "off"})
def _(st: L.SerialStream) -> None:
    st.burst("gen2", rd=-1, prelock=[("run", "1", 5, 1_000_000), ("run", "0", 2, 300_000),
                                     ("run", "1", 3, 500_000), ("run", "0", 1, 299_900), ("bits", "1"), PRE], decide=1)
    st.ts("ts1", 0, 0, rate=0x86, count=2)
    st.skp()
    st.dllp(Dllp("ack", seq=1))
    st.eios()
    st.elec_idle(("x", 3 * NS))
    st.burst("gen1", rd=-1, prelock=[PRE], decide=2)
    st.ts("ts1", 0, 0, count=3)
    st.skp()
    st.idle(2)
    st.dllp(Dllp("ack", seq=2))
    st.eios()
    st.elec_idle(("~", 12 * NS))
    st.burst("gen1", rd=-1, prelock=[("run", "~", 20, 8 * NS), ("bits", "1")], decide=3)
    st.skp()
    st.eios()
    st.elec_idle(("x", 2 * NS), ("z", 1 * NS))


# rate=auto on the DLL decoder, scrambled, scrambling=auto: Gen1 burst (40 runs), X idle, Gen2 burst with EIEOS, level idle, then a short Gen1 burst still held at the end of the trace (flush converts it as Gen1): a code error there is EDB without start.
@serial("serial_dll_rate_auto_1ps", "rate=auto per burst on the DLL decoder; runs still held at flush are converted as Gen1; auto scrambling locks on",
        "serial_dll", (1, "ps"), params={"rate": "auto"}, scrambled=True)
def _(st: L.SerialStream) -> None:
    st.burst("gen1", rd=-1, prelock=[PRE], decide=2)
    st.skp()
    st.ts("ts1", 0, 0, rate=0x06, count=2)
    st.idle(3)
    st.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    st.tlp(Tlp("MRd32", 0, rng_seed=41))
    st.idle(2)
    st.eios()
    st.elec_idle(("x", 4 * NS))
    st.burst("gen2", rd=1, prelock=[("data", bytes([0x00]), 2)], decide=1)
    st.eieos(1)
    st.ts("ts1", 0, 0, rate=0x86, count=2)
    st.idle(2)
    st.dllp(Dllp("ack", seq=0))
    st.tlp(Tlp("MWr32", 1, rng_seed=42))
    st.eios()
    st.elec_idle(("~", 9 * NS))
    st.burst("gen1", rd=-1, prelock=[("bits", "1010")], decide=3)
    st.skp()
    st.unmatched_end(EDB)
    st.code_error(st.pos() - 1, BAD)


# 8b/10b faults through the symbol decoder: wrong-RD D0.0 with the transmitter resynced (one error) and not (a second error on the next D0.0), a wrong-RD COM on the boundary (Disparity error K28.5), a wrong-RD DLLP byte (DLLP still good), code errors in idle, as a DLLP's END, inside a DLLP body (EDB ends it, the rest is stray data and END without start), as a TLP's END and after SKP SKP; K28.4 is an invalid K symbol.
@serial("serial_8b10b_errors_1ps", "disparity errors (RD rule after them), code errors fed as EDB in idle/DLLP/TLP/SKP OS, K28.4 invalid",
        "serial", (1, "ps"), params={"rate": "gen1", "scrambling": "off"})
def _(st: L.SerialStream) -> None:
    st.burst("gen1", rd=-1, prelock=[PRE])
    st.skp()
    st.ts("ts1", 0, 0, count=2)
    st.idle(3)
    st.wrong_rd(st.pos())                 # resync: the receiver's RD rule leaves no second error
    st.idle(4)
    st.wrong_rd(st.pos(), resync=False)   # the transmitter keeps its RD: the next D0.0 is flagged too
    st.idle(4)
    st.wrong_rd(st.pos())                 # the COM of a SKP OS, on the boundary
    st.skp()
    st.idle(2)
    a = st.pos()
    st.dllp(Dllp("ack", seq=5))
    st.wrong_rd(a + 1, a + 6)
    st.idle(2)
    st.unmatched_end(EDB)
    st.code_error(st.pos() - 1, BAD)
    st.idle(2)
    u = st.dllp(Dllp("ack", seq=6), end=EDB)
    st.code_error(u.b, BAD2)
    st.idle(1)
    st.dllp_cut(Dllp("nak", seq=7), 2, BAD3)
    st.idle(2)
    u = st.tlp(Tlp("MWr32", 1, rng_seed=51), end=EDB)
    st.code_error(u.b, BAD)
    st.idle(2)
    st.skp(2)
    st.unmatched_end(EDB)
    st.code_error(st.pos() - 1, BAD2)
    st.idle(2)
    st.invalid_k(0x9C)
    st.idle(2)
    st.eios()


# The same faults through the DLL decoder at Gen2 on a scrambled stream (scrambling=on): wrong-RD bytes inside a DLLP and a TLP (both still decode; the label names the 8b/10b symbol on the wire), a TLP's END as a code error (tlp_edb), a TLP cut by a code error at a valid framing length (tlp_edb, then stray data and END without start), a DLLP's END as a code error (dllp_edb).
@serial("serial_dll_8b10b_errors_10ps", "DLL decoder: disparity errors on scrambled bytes, code errors ending TLPs and DLLPs (tlp_edb, dllp_edb)",
        "serial_dll", (10, "ps"), params={"rate": "gen2", "scrambling": "on"}, scrambled=True)
def _(st: L.SerialStream) -> None:
    st.burst("gen2", rd=1, prelock=[PRE])
    st.skp()
    st.ts("ts1", 0, 0, rate=0x06, count=2)
    st.idle(4)
    a = st.pos()
    st.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    st.wrong_rd(a + 1, a + 6)
    a = st.pos()
    st.tlp(Tlp("MWr32", 0, length_dw=2, rng_seed=61))
    st.wrong_rd(a + 8, a + 20, resync=False)
    st.idle(2)
    u = st.tlp(Tlp("MRd32", 1, rng_seed=62), end=EDB)
    st.code_error(u.b, BAD)
    st.idle(1)
    st.tlp_cut(Tlp("MWr32", 2, length_dw=4, rng_seed=63), 22, BAD2)
    st.idle(2)
    u = st.dllp(Dllp("ack", seq=0), end=EDB)
    st.code_error(u.b, BAD3)
    st.idle(2)
    st.dllp(Dllp("ack", seq=0))
    st.tlp(Tlp("MRd32", 1, rng_seed=64))
    st.skp()


# Bit slips while locked: 3 bits inserted before a COM (realign by 3, the misaligned symbol a code error overlapping the COM), 9 bits of an idle symbol deleted (by 1 bit), 9 bits inserted before a COM sent with the other RD (by 9; its form sets the RD, so no disparity error), 6 bits inserted (by 6), a DLLP's END cut to 2 bits (by 2; EDB ends the DLLP).
@serial("serial_slip_realign_10ps", "realign by 1, 2, 3, 6 and 9 bits; the overlapping code error; EDB ends a DLLP; a realign COM's form sets the RD",
        "serial", (10, "ps"), params={"rate": "gen1", "scrambling": "off"})
def _(st: L.SerialStream) -> None:
    st.burst("gen1", rd=-1, prelock=[PRE])
    st.skp()
    st.ts("ts1", 0, 0, count=2)
    st.idle(4)
    st.slip("111")
    st.skp()
    st.idle(3)
    st.dllp(Dllp("ack", seq=1))
    st.idle(2)
    st.slip(trunc=(0x00, False, 1))
    st.skp()
    st.idle(2)
    st.slip("111100001")
    st.wrong_rd(st.pos())
    st.skp()
    st.idle(2)
    st.slip("000011")
    st.skp()
    st.idle(2)
    u = st.dllp(Dllp("ack", seq=2), end=EDB)
    st.garbage(u.b, trunc=(END, True, 2))
    st.skp()
    st.idle(2)
    st.dllp(Dllp("ack", seq=3))
    st.idle(2)
    st.eios()


# Slips on the DLL decoder at Gen2, scrambled, scrambling=auto: realign by 5 in idle, by 7 and 8 right after a TLP, a TLP's END cut to 4 bits (tlp_edb, realign by 4); the descrambler resyncs at the COM and later packets are good.
@serial("serial_dll_slip_100fs", "DLL decoder: realign by 4, 5, 7 and 8 on a scrambled Gen2 stream; auto scrambling locks on",
        "serial_dll", (100, "fs"), params={"rate": "gen2"}, scrambled=True)
def _(st: L.SerialStream) -> None:
    st.burst("gen2", rd=-1, prelock=[PRE])
    st.skp()
    st.ts("ts1", 0, 0, rate=0x06, count=2)
    st.idle(3)
    st.dllp(Dllp("ack", seq=0))
    st.idle(2)
    st.slip("10110")
    st.skp()
    st.idle(2)
    st.tlp(Tlp("MWr32", 0, rng_seed=71))
    st.slip("1111001")
    st.skp()
    st.slip("00001111")
    st.skp()
    st.idle(2)
    u = st.tlp(Tlp("MRd32", 1, rng_seed=72), end=EDB)
    st.garbage(u.b, trunc=(END, True, 4))
    st.skp()
    st.idle(1)
    st.tlp(Tlp("MRd32", 1, rng_seed=73))
    st.dllp(Dllp("ack", seq=1))
    st.skp()


def elec_idle_body(st: L.SerialStream) -> None:
    st.burst("gen1", rd=-1, prelock=[PRE])
    st.skp()
    st.ts("ts1", 0, 0, count=2)
    st.idle(2)
    st.dllp(Dllp("ack", seq=1))
    st.idle(2)
    body = bytes([0x00, 0x09]) + Tlp("MWr32", 9, length_dw=2, rng_seed=81).bytes()
    st.truncated("tlp", body[:10], by="electrical idle")
    st.elec_idle(("x", 5 * NS))                                    # X: the TLP is truncated
    st.burst("gen1", rd=1, prelock=[("data", bytes([0x00]), 4)])   # relock on the other COM form
    st.skp()
    st.idle(2)
    st.dllp(Dllp("ack", seq=2))
    st.truncated("dllp", bytes([0x00, 0x00, 0x00]), by="electrical idle")
    st.elec_idle(("~", 9 * NS), ("x", 2 * NS), partial="10110")    # long run then X: one period; 5 bits dropped
    st.burst("gen1", rd=-1, prelock=[PRE])
    st.skp()
    st.idle(1)
    st.os_cut([(FTS, True), (FTS, True)])                         # COM FTS FTS, cut: unknown_os
    st.elec_idle(("z", 3 * NS), ("1", 10 * NS))                    # Z then a long run: one period
    st.burst("gen1", rd=-1, prelock=[("bits", "0"), PRE])
    st.skp()
    st.idle(1)
    st.skp(2)                                                     # a SKP OS with 2 SKPs is complete at idle
    st.elec_idle(("x", 1 * NS))
    st.burst("gen1", rd=-1, prelock=[PRE])
    st.skp()
    st.idle(3)
    st.dllp(Dllp("ack", seq=3))
    st.eios()


# Electrical idle on the symbol decoder: a long level first (not reported: nothing converted yet), X idle truncating a TLP, a long run then X (one period, partial symbol dropped, DLLP truncated), Z then a long run (one period, COM FTS FTS cut is unknown_os), X after a 2-SKP SKP OS (complete), X then Z at the end (open period spans to the last sample); every burst relocks, once on an RD+ COM.
@serial("serial_elec_idle_1ps", "electrical idle as X, Z and > 8 ns levels, back to back; truncation and cut ordered sets; relock; open idle at the end",
        "serial", (1, "ps"), params={"rate": "gen1", "scrambling": "off"})
def _(st: L.SerialStream) -> None:
    st.lead(("0", 12 * NS))
    elec_idle_body(st)
    st.elec_idle(("x", 2 * NS), ("z", 1 * NS))


# The same idle and truncation pattern through the DLL decoder (no electrical_idle or lock transactions), starting at X, ending with a plain transition.
@serial("serial_dll_elec_idle_10ps", "DLL decoder: packets truncated by electrical idle; no lock or idle transactions",
        "serial_dll", (10, "ps"), params={"rate": "gen1", "scrambling": "off"})
def _(st: L.SerialStream) -> None:
    st.lead(("x", 3 * NS))
    elec_idle_body(st)


# invert=true on an inverted line (RXN bound, or a swapped pair) at Gen2, scrambled, default scrambling=auto locking on at the first DLLP; an unbound TXN carries the true polarity.
@serial("serial_invert_gen2_1ps", "invert=true undoes an inverted line (Gen2, scrambled, scrambling=auto)",
        "serial", (1, "ps"), params={"rate": "gen2", "invert": True}, scrambled=True,
        names=L.SerialNames(complement="txn"))
def _(st: L.SerialStream) -> None:
    st.burst("gen2", rd=-1, prelock=[PRE])
    st.eieos(1)
    st.ts("ts1", 0, 0, rate=0x06, count=2)
    st.ts("ts2", 0, 0, rate=0x06, count=2)
    st.idle(4)
    st.dllp(Dllp("updatefc_p", hdr=8, data=64))
    st.tlp(Tlp("CplD", 0, length_dw=1, rng_seed=91))
    st.idle(2)
    st.skp()
    st.eios()


# invert=true on the DLL decoder at Gen1, unscrambled.
@serial("serial_dll_invert_10ps", "invert=true on the DLL decoder (Gen1, unscrambled)",
        "serial_dll", (10, "ps"), params={"rate": "gen1", "invert": True, "scrambling": "off"})
def _(st: L.SerialStream) -> None:
    st.burst("gen1", rd=1, prelock=[("data", bytes([0x00, 0x00]), 5)])
    st.skp()
    st.idle(2)
    for d in ALL_DLLPS[:6]:
        st.dllp(d)
    st.tlp(Tlp("MWr64", 0, length_dw=2, rng_seed=92))
    st.tlp(Tlp("CfgRd0", 1, rng_seed=93))
    st.idle(2)
    st.eios()


# Gen1 with every edge displaced by up to UI/2 - 1 fs (1 fs ticks), neighbours never more than UI/2 apart: run lengths round to whole bits (both rounding limits hit) and bit times use the floor formula; coalesce=false.
@serial("serial_jitter_gen1_1fs", "jitter up to UI/2 - 1 fs: bit counts by rounding, bit times by floor(i*D/n); coalesce=false",
        "serial", (1, "fs"), params={"rate": "gen1", "scrambling": "off", "coalesce": False})
def _(st: L.SerialStream) -> None:
    st.burst("gen1", rd=-1, prelock=[PRE], jitter=7)
    st.skp()
    st.ts("ts1", 0, 0, count=2)
    st.fts(2)
    st.idle(3)
    st.dllp(Dllp("ack", seq=4))
    st.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=94))
    st.idle(2)
    st.skp(4)
    st.eios()


# Gen2 jitter (edges moved by up to UI/2 - 100 fs) on the DLL decoder with rate=auto (every 1-bit run stays under 300 ps, every longer run at or above it), scrambled, scrambling=on.
@serial("serial_dll_jitter_gen2_100fs", "DLL decoder: Gen2 jitter under rate=auto, scrambled",
        "serial_dll", (100, "fs"), params={"rate": "auto", "scrambling": "on"}, scrambled=True)
def _(st: L.SerialStream) -> None:
    st.burst("gen2", rd=1, prelock=[PRE], jitter=11, decide=1)
    st.skp()
    st.ts("ts1", 0, 0, rate=0x06, count=2)
    st.idle(2)
    for d in ALL_DLLPS[8:14]:
        st.dllp(d)
    st.idle(1)
    st.tlp(Tlp("MRd64", 0, length_dw=2, rng_seed=95))
    st.tlp(Tlp("MWr32", 1, length_dw=3, rng_seed=96))
    st.skp()


def speed_change(st: L.SerialStream, level_idle: bool) -> None:
    st.burst("gen1", rd=-1, prelock=[PRE], decide=2)
    st.ts("ts1", 0, 0, rate=0x06, count=3)
    st.ts("ts2", 0, 0, rate=0x06, count=2)
    st.skp()
    st.idle(4)
    st.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    st.idle(2)
    st.tlp(Tlp("MWr32", 0, rng_seed=101))
    st.idle(2)
    st.ts("ts1", 0, 0, rate=0x86, count=2)       # Recovery: speed_change set
    st.ts("ts2", 0, 0, rate=0x86, count=2)
    st.eios()
    if level_idle:
        st.elec_idle(("~", 10 * NS))
    else:
        st.elec_idle(("x", 6 * NS))
    st.burst("gen2", rd=1, prelock=[("data", bytes([0x00]), 1)], decide=1)
    st.eieos(1)
    st.ts("ts1", 0, 0, rate=0x86, count=2)
    st.eieos(1)
    st.ts("ts2", 0, 0, rate=0x06, count=2)
    st.skp()
    st.idle(3)
    st.dllp(Dllp("ack", seq=0))
    st.tlp(Tlp("MRd32", 1, rng_seed=102))
    st.idle(2)
    st.dllp(Dllp("ack", seq=1))
    st.eios()


# Gen1 -> Gen2 speed change on the symbol decoder: training and packets at Gen1, EIOS, X idle, then EIEOS + TS at Gen2 and packets; rate=auto decides each burst, second lock at Gen2; scrambled, scrambling=auto locks on at Gen1 and stays.
@serial("serial_speed_change_1ps", "Gen1 -> electrical idle -> Gen2 with a second lock; rate=auto and scrambling=auto",
        "serial", (1, "ps"), params={"rate": "auto"}, scrambled=True)
def _(st: L.SerialStream) -> None:
    speed_change(st, level_idle=False)


# The same speed change through the DLL decoder, with the idle as a held level.
@serial("serial_dll_speed_change_10ps", "DLL decoder: Gen1 -> held-level idle -> Gen2; packets on both sides",
        "serial_dll", (10, "ps"), params={"rate": "auto"}, scrambled=True)
def _(st: L.SerialStream) -> None:
    speed_change(st, level_idle=True)


# The SPEC §6 common errors through the serial DLL decoder at Gen2 on a 100 ps timescale (2 ticks per bit, the coarsest that holds Gen2 bits).
@serial("serial_dll_common_errors_100ps", "SPEC §6 common errors via the serial DLL decoder; Gen2 on 100 ps ticks",
        "serial_dll", (100, "ps"), params={"rate": "gen2", "scrambling": "off"})
def _(st: L.SerialStream) -> None:
    st.burst("gen2", rd=-1, prelock=[PRE])
    common_errors(st)

# SPEC §8.3 on the serial DLL decoder: a disparity error between two DLLPs does not end their run; electrical idle does.
@serial("serial_dll_coalesce_10ps", "serial DLL decoder: a line-level error inside a DLLP run, electrical idle ending one",
        "serial_dll", (10, "ps"), params={"rate": "gen1", "scrambling": "off"})
def _(st: L.SerialStream) -> None:
    st.burst("gen1", rd=-1, prelock=[PRE])
    st.skp()
    st.idle(2)
    st.dllp(UFC_P)
    st.idle(1)
    st.wrong_rd(st.pos())        # the next D0.0: one disparity error, the symbol still idle
    st.idle(1)
    st.dllp(UFC_P)
    st.dllp(UFC_P)
    st.elec_idle(("x", 5 * NS))
    st.burst("gen1", rd=-1, prelock=[PRE])
    st.skp()
    st.idle(2)
    st.dllp(UFC_P)               # the same DLLP after electrical idle: a new run
    st.dllp(UFC_P)
    for d in FC1_TRIPLET * 2:
        st.dllp(d)
    st.idle(2)
    st.eios()


# The §10.2 framing errors through the serial symbol decoder, ending with a packet still open at the end of the trace.
@serial("serial_frame_errors_10ps", "§10.2 framing errors via the serial symbol decoder; packet open at end of trace",
        "serial", (10, "ps"), params={"rate": "gen1", "scrambling": "off"})
def _(st: L.SerialStream) -> None:
    st.burst("gen1", rd=-1, prelock=[PRE])
    frame_errors(st)


# ── both directions of one link (SPEC §11, two lines in one VCD) ─────────────

@dataclass
class LinkFixture:
    """Two serial lines of one x1 link in one VCD, each decoded by both serial
    decoders: four fixtures sharing the trace. A fixture binds one line; the
    other line is in the file but never bound, as when a user decodes each
    direction of a real dump with its own decoder instances."""
    name: str            # <name>_<side>_<timescale>; serial_dll_<rest> for the DLL decoder
    proves: str
    build: object        # build(down, up)
    timescale: tuple
    params: dict
    scrambled: bool
    decoder: str = "ferrite.pcie_serial + ferrite.pcie_serial_dll"


def link(name: str, proves: str, timescale: tuple, params: dict | None = None, scrambled: bool = False):
    def wrap(fn):
        FIXTURES.append(LinkFixture(name, proves, fn, timescale, params or {}, scrambled))
        return fn
    return wrap


def in_step(down: L.SerialStream, up: L.SerialStream) -> None:
    """Both lines have sent the same number of symbols, at the same rates,
    after the same idle times: symbol k starts at the same time on both."""
    assert down.pos() == up.pos(), (down.pos(), up.pos())


# A Downstream Port and an Upstream Port bringing up an x1 link (scrambled, rate=auto,
# scrambling=auto on every decoder): Polling.Active (TS1 PAD/PAD), Polling.Configuration
# (TS2 PAD/PAD), Configuration (the Downstream Port proposes Link 0 with Lane PAD, the
# Upstream Port answers PAD/PAD then echoes it; Lane 0; TS2 0/0), idle, InitFC1/InitFC2
# for P, NP and Cpl, a TLP and its Ack at 2.5 GT/s; Recovery with speed_change set on
# both sides (TS1/TS2 Data Rate 0x86), EIOS, 6 ns electrical idle, EIEOS and TS1/TS2 at
# 5.0 GT/s; then TLPs both ways with a coalesced Ack, a Nak, a replay, an Ack 300 symbol
# times after its TLP, and the Downstream Port entering L0s (EIOS, idle, FTS x4, SKP).
# Symbol k is sent at the same time on both lines until the L0s, so the time between a
# TLP on one line and an Ack on the other is a whole number of symbol times.
@link("serial_link_x1_gen2", "both lines of an x1 link: training, speed change to Gen2, Acks, Nak, replay, L0s",
      (10, "ps"), params={"rate": "auto"}, scrambled=True)
def _(down: L.SerialStream, up: L.SerialStream) -> None:
    both = (down, up)
    for st in both:
        st.lead(("x", 2 * NS))
        st.burst("gen1", rd=-1, prelock=[PRE])
    n_fts = {id(down): 24, id(up): 40}
    for st in both:                                          # Polling.Active
        st.ts("ts1", None, None, n_fts=n_fts[id(st)], rate=0x06, count=4)
    for st in both:                                          # Polling.Configuration
        st.ts("ts2", None, None, n_fts=n_fts[id(st)], rate=0x06, count=4)
    down.ts("ts1", 0, None, n_fts=24, rate=0x06, count=4)    # Configuration.Linkwidth
    up.ts("ts1", None, None, n_fts=40, rate=0x06, count=2)
    up.ts("ts1", 0, None, n_fts=40, rate=0x06, count=2)
    in_step(down, up)
    down.ts("ts1", 0, 0, n_fts=24, rate=0x06, count=4)       # Configuration.Lanenum
    up.ts("ts1", 0, None, n_fts=40, rate=0x06, count=2)
    up.ts("ts1", 0, 0, n_fts=40, rate=0x06, count=2)
    for st in both:                                          # Configuration.Complete, Idle
        st.ts("ts2", 0, 0, n_fts=n_fts[id(st)], rate=0x06, count=4)
        st.idle(6)
        st.skp()
        st.idle(2)
        credits = {"p": (32, 256), "np": (32, 0), "cpl": (0, 0)}   # (header, data); Cpl infinite
        for phase in ("initfc1", "initfc2"):
            for fc in ("p", "np", "cpl"):
                st.dllp(Dllp(f"{phase}_{fc}", hdr=credits[fc][0], data=credits[fc][1]))
    in_step(down, up)
    # L0 at 2.5 GT/s: TLP 0 down, Ack 0 up six symbol times after its END.
    down.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=201))     # 24 symbols
    down.idle(40)
    up.idle(30)
    up.dllp(Dllp("ack", seq=0))
    up.idle(26)
    in_step(down, up)
    for st in both:                                          # Recovery, speed change requested
        st.ts("ts1", 0, 0, n_fts=n_fts[id(st)], rate=0x86, count=4)
        st.ts("ts2", 0, 0, n_fts=n_fts[id(st)], rate=0x86, count=4)
        st.eios()
        st.elec_idle(("x", 6 * NS))
        st.burst("gen2", rd=1, prelock=[("data", bytes([0x00]), 1)], decide=1)
        st.eieos(1)
        st.ts("ts1", 0, 0, n_fts=n_fts[id(st)], rate=0x06, count=4)
        st.ts("ts2", 0, 0, n_fts=n_fts[id(st)], rate=0x06, count=4)
        st.idle(8)
    in_step(down, up)
    # L0 at 5.0 GT/s. Offsets from here, in symbols:
    t3 = Tlp("MWr32", 3, length_dw=1, rng_seed=204)
    down.tlp(Tlp("MWr32", 1, length_dw=1, rng_seed=202))     # 0..23
    down.tlp(Tlp("MRd32", 2, rng_seed=203))                  # 24..43
    down.idle(20)                                            # 44..63
    down.tlp(t3)                                             # 64..87
    down.idle(24)                                            # 88..111
    down.tlp(t3)                                             # 112..135, the replay
    down.idle(12)                                            # 136..147
    down.dllp(Dllp("ack", seq=0))                            # 148..155
    down.idle(20)                                            # 156..175
    up.idle(50)                                              # 0..49
    up.dllp(Dllp("ack", seq=2))                              # 50..57, covers 1 and 2
    up.idle(38)                                              # 58..95
    up.dllp(Dllp("nak", seq=2))                              # 96..103: 3 is to be replayed
    up.idle(10)                                              # 104..113
    up.tlp(Tlp("CplD", 0, length_dw=1, rng_seed=205))        # 114..137
    up.idle(6)                                               # 138..143
    up.dllp(Dllp("ack", seq=3))                              # 144..151, the replay
    up.idle(24)                                              # 152..175
    for st in both:
        st.skp()                                             # 176..179
        st.idle(8)                                           # 180..187
    in_step(down, up)
    down.tlp(Tlp("MWr32", 4, length_dw=1, rng_seed=206))     # 0..23
    down.idle(320)                                           # 24..343
    up.idle(324)                                             # 0..323
    up.dllp(Dllp("ack", seq=4))                              # 324..331, 300 symbol times after END
    up.idle(12)                                              # 332..343
    in_step(down, up)
    down.eios()                                              # L0s
    down.elec_idle(("x", 40 * NS))
    down.burst("gen2", rd=1, prelock=[("data", bytes([0x00]), 1)], decide=1)
    down.fts(4)
    down.skp()
    down.idle(4)
    down.dllp(Dllp("updatefc_p", hdr=32, data=256))          # the InitFC1-P limits again: no credit freed (§2.6.1.2)
    down.idle(4)
    up.idle(40)
    up.skp()
    up.idle(20)


def make_link(fx: LinkFixture) -> dict[str, str]:
    down = L.SerialStream(scrambled=fx.scrambled)
    up = L.SerialStream(scrambled=fx.scrambled)
    fx.build(down, up)
    fpt = L.fs_per_tick(*fx.timescale)
    sides = []
    for side, st in (("dsp", down), ("usp", up)):
        st.finish()
        sides.append((side, st, L.transmit(st, fpt), L.SerialNames(scope=("tb", side), line="txp")))
    text, paths = L.write_serial_link_vcd([(ln, nm) for _, _, ln, nm in sides], fx.timescale)
    files: dict[str, str] = {}
    suffix = f"{fx.timescale[0]}{fx.timescale[1]}"
    for (side, st, line, _), path, ident in zip(sides, paths, ("!", '"')):
        samples = L.host_line_samples(text, fpt, ident)
        dedup = [s for k, s in enumerate(samples) if k == 0 or s[1] != samples[k - 1][1]]
        assert dedup == line.changes, f"{fx.name} {side}: host samples differ from the transmitted changes"
        for decoder, prefix in (("ferrite.pcie_serial", "serial_"), ("ferrite.pcie_serial_dll", "serial_dll_")):
            stem = f"{prefix}{fx.name.removeprefix('serial_')}_{side}_{suffix}"
            txs = L.expected_serial(st, line, samples, decoder, fx.params)
            files[f"{stem}.vcd"] = text
            files[f"{stem}.bindings.json"] = L.bindings_json(decoder, {"line": path}, fx.params)
            files[f"{stem}.expected.json"] = L.canonical(txs, fpt)
    return files


# ── link-rule scenarios (PCIe Base 2.1 §4.2.4, §4.2.6, §4.2.7) ──────────────
#
# Two-line x1 links like serial_link_x1_gen2, built so that the link-layer
# rules of the PCI Express Base Specification 2.1 hold (or are broken on
# purpose) and checked here, by those rules, before anything is written:
#
#   §4.2.6.2.1  Polling.Active: at least 1024 TS1 sent, and 8 consecutive TS1
#               or TS2 received, before Polling.Configuration.
#   §4.2.6.2.2, §4.2.6.3.5, §4.2.6.4.3  Polling.Configuration,
#               Configuration.Complete and Recovery.RcvrCfg: leave after 8
#               consecutive TS2 received and 16 TS2 sent after receiving one.
#   §4.2.6.3.6, §4.2.6.4.4  Configuration.Idle and Recovery.Idle: 8 idle
#               symbols received and 16 sent after receiving one.
#   §4.2.6.4.1  Recovery.RcvrLock: 8 consecutive TS1 or TS2 received; at
#               5.0 GT/s an EIEOS before the first TS1 and after every 32 TS1.
#   §4.2.7      Clock tolerance compensation: a SKP OS every 1180 to 1538
#               Symbol Times, never inside a packet (a SKP OS that falls due
#               while a TLP is in progress follows its END).
#   §4.2.6.6.1  L0s exit (Tx_L0s.FTS): at least N_FTS FTS (the N_FTS the
#               other side advertised in its TS1/TS2), then one SKP OS.
#   §4.2.4.4    Polarity inversion: a line whose pair is swapped carries the
#               TS identifiers inverted (D10.2 -> D21.5, D5.2 -> D26.5).
#   §4.2.4.7    Lane-to-lane de-skew: the receiver tolerates 20 ns of skew at
#               2.5 GT/s and 8 ns at 5.0 GT/s (the x4 PIPE scenarios below).
#
# The decoders do not check any of these rules; the fixtures carry, through
# the ordinary SPEC expectations, the facts a link-rule analysis needs
# (TS runs with their fields, SKP and FTS positions, EIEOS, lock and idle
# times, lane offsets). Only the symbol decoder (ferrite.pcie_serial) is
# bound: the DLL decoder shows none of the ordered sets these rules are about.

SKP_MIN, SKP_MAX = 1180, 1538     # §4.2.7, Symbol Times between SKP OSs
SKP_TARGET = 1400                 # where the scheduler below puts the next one
TS_PHASES = ("polling.configuration", "configuration.complete", "recovery.rcvrcfg")
IDLE_PHASES = ("configuration.idle", "recovery.idle")


class Side:
    """One transmitter of a scenario: a SerialStream, the phase (LTSSM state)
    each unit was sent in, and the §4.2.7 SKP scheduler: the next SKP OS is
    due SKP_TARGET symbols after the last one and goes between units (idle
    is split for it); a unit that would carry the interval past the target
    is preceded by the SKP if the interval is already at least SKP_MIN + 4,
    else followed by it. `auto=False` leaves every SKP to the scenario."""

    def __init__(self, name: str, scrambled: bool, n_fts: int, offset: int = 0) -> None:
        self.name = name
        self.st = L.SerialStream(scrambled=scrambled)
        self.n_fts = n_fts
        self.offset = offset          # symbol k here is sent at symbol k + offset of the other side's time
        self.phase = "l0"
        self.auto = True
        self.ref = 0
        self.rate = "gen1"
        self.lead_fs = 0
        self.prelock_bits = 0

    def begin(self, rate: str, lead_fs: int, rd: int = -1, skp_first: bool = False) -> None:
        """The first burst, after `lead_fs` of X (electrical idle)."""
        self.rate = rate
        self.lead_fs = lead_fs
        self.st.lead(("x", lead_fs))
        self.st.burst(rate, rd=rd, prelock=[PRE])
        self.prelock_bits = 30 - PRE[2]
        self.ref = 0
        if skp_first:
            self.skp()

    def set(self, phase: str) -> None:
        self.phase = phase

    def _tag(self, n0: int) -> None:
        for u in self.st.units[n0:]:
            u.info.setdefault("phase", self.phase)

    def _run(self, fn) -> None:
        n0 = len(self.st.units)
        fn()
        self._tag(n0)

    def skp(self) -> None:
        self.ref = self.st.pos()
        self._run(lambda: self.st.skp())

    def emit(self, length: int, fn) -> None:
        """A unit (or units that must stay together) of `length` symbols."""
        p = self.st.pos()
        due = self.ref + SKP_TARGET
        if self.auto and p >= due:
            self.skp()
        elif self.auto and p + length > due:
            if p - self.ref >= SKP_MIN + 4:
                self.skp()
            else:
                self._run(fn)
                assert self.st.pos() - self.ref <= SKP_MAX, (self.name, "unit too long for the SKP schedule")
                self.skp()
                return
        p = self.st.pos()
        self._run(fn)
        assert self.st.pos() - p == length, (self.name, length, self.st.pos() - p)

    def ts(self, kind: str, link: int | None, lane: int | None, count: int, rate: int = 0x02,
           ctrl: int = 0x00) -> None:
        for _ in range(count):
            self.emit(16, lambda: self.st.ts(kind, link, lane, n_fts=self.n_fts, rate=rate, ctrl=ctrl))

    def eieos_ts1(self, link: int | None, lane: int | None, rate: int, before: int = 0) -> None:
        """`before` TS1, an EIEOS and one more TS1, kept together so that no
        SKP OS comes between the 32nd TS1 and its EIEOS, or between the EIEOS
        and the TS1 after it (§4.2.6.4.1 counts TS1s, never SKPs)."""
        def fn() -> None:
            for _ in range(before):
                self.st.ts("ts1", link, lane, n_fts=self.n_fts, rate=rate)
            self.st.eieos(1)
            self.st.ts("ts1", link, lane, n_fts=self.n_fts, rate=rate)
        self.emit(16 * (before + 2), fn)

    def idle(self, n: int) -> None:
        while n > 0:
            p = self.st.pos()
            due = self.ref + SKP_TARGET
            if self.auto and p >= due:
                self.skp()
                continue
            take = min(n, due - p) if self.auto else n
            self._run(lambda: self.st.idle(take))
            n -= take

    def dllp(self, d: Dllp) -> None:
        self.emit(8, lambda: self.st.dllp(d))

    def tlp(self, t: Tlp) -> None:
        self.emit(len(t.bytes()) + 8, lambda: self.st.tlp(t))

    def l0s(self, idle_fs: int, fts: int) -> None:
        """EIOS, electrical idle (X) for `idle_fs`, then the L0s exit: a burst
        at the same rate, `fts` FTS and one SKP OS (§4.2.6.6.1)."""
        self._run(lambda: self.st.eios())
        self.st.elec_idle(("x", idle_fs))
        self.st.burst(self.rate, rd=1, prelock=[("data", bytes([0x00]), 1)])
        self.ref = self.st.pos()
        self._run(lambda: self.st.fts(fts))
        self.skp()

    def end(self, total: int) -> None:
        """Idle up to `total` symbols."""
        assert self.st.pos() <= total, (self.name, self.st.pos(), total)
        self.idle(total - self.st.pos())


def _bursts(st: L.SerialStream) -> list[int]:
    """Symbol index of each burst's first symbol, and the stream's end."""
    return sorted(i for i, evs in st.line_ev.items() if any(e[0] == "burst" for e in evs)) + [len(st.syms)]


def link_rule_violations(down: Side, up: Side) -> list[str]:
    """The rules listed above, applied to what each side sent (its units) in
    a common time base: symbol slots of the first burst, both sides at one
    rate, side B's symbol k at slot k + B.offset. Returns one sentence per
    broken rule; a rule the scenarios must not leave open (a reading the
    specification does not settle) is asserted instead."""
    out: list[str] = []
    assert down.rate == up.rate and down.prelock_bits == up.prelock_bits
    ui = L.UI_FS[down.rate]
    assert up.lead_fs - down.lead_fs == 10 * ui * (up.offset - down.offset), "offsets must match the leads"

    def first_burst(sd: Side) -> list:
        end = _bursts(sd.st)[1]
        return [u for u in sd.st.units if u.b < end]

    def ts(sd: Side, phases: tuple, kinds: tuple) -> list:
        return [u for u in first_burst(sd) if u.kind == "ts" and u.info["kind"] in kinds
                and u.info["phase"] in phases]

    def slot(sd: Side, i: int) -> int:
        return sd.offset + i

    for me, other in ((down, up), (up, down)):
        nm = me.name
        # §4.2.6.2.1 Polling.Active
        mine = ts(me, ("polling.active",), ("ts1",))
        if mine:
            if len(mine) < 1024:
                out.append(f"{nm}: left Polling.Active after {len(mine)} TS1 sent (< 1024)")
            leave = slot(me, mine[-1].b)
            got = [v for v in ts(other, ("polling.active", "polling.configuration"), ("ts1", "ts2"))
                   if slot(other, v.b) <= leave]
            if len(got) < 8:
                out.append(f"{nm}: left Polling.Active after {len(got)} TS received (< 8)")
        # §4.2.6.2.2, §4.2.6.3.5, §4.2.6.4.3
        for ph in TS_PHASES:
            mine = ts(me, (ph,), ("ts2",))
            theirs = ts(other, (ph,), ("ts2",))
            if not mine:
                continue
            assert theirs, (nm, ph)
            leave = slot(me, mine[-1].b)
            got = sum(1 for v in theirs if slot(other, v.b) <= leave)
            if got < 8:
                out.append(f"{nm}: left {ph} after {got} TS2 received (< 8)")
            first = slot(other, theirs[0].b)
            sent = sum(1 for u in mine if slot(me, u.a) > first)
            if sent < 16:
                out.append(f"{nm}: left {ph} after {sent} TS2 sent after receiving one (< 16)")
        # §4.2.6.3.6, §4.2.6.4.4
        for ph in IDLE_PHASES:
            mine = [u for u in first_burst(me) if u.kind == "idle" and u.info["phase"] == ph]
            theirs = [u for u in first_burst(other) if u.kind == "idle" and u.info["phase"] == ph]
            if not mine:
                continue
            leave = slot(me, mine[-1].b)
            got = sum(max(0, min(slot(other, v.b), leave) - slot(other, v.a) + 1) for v in theirs)
            first = slot(other, theirs[0].a)
            sent = sum(max(0, slot(me, u.b) - max(slot(me, u.a), first + 1) + 1) for u in mine)
            if got < 8:
                out.append(f"{nm}: left {ph} after {got} idle symbols received (< 8)")
            if sent < 16:
                out.append(f"{nm}: left {ph} after {sent} idle symbols sent after receiving one (< 16)")
        # §4.2.6.4.1 Recovery.RcvrLock
        mine = ts(me, ("recovery.rcvrlock",), ("ts1",))
        if mine:
            leave = slot(me, mine[-1].b)
            got = [v for v in ts(other, ("recovery.rcvrlock", "recovery.rcvrcfg"), ("ts1", "ts2"))
                   if slot(other, v.b) <= leave]
            if len(got) < 8:
                out.append(f"{nm}: left recovery.rcvrlock after {len(got)} TS received (< 8)")
            if me.rate == "gen2":
                seq = [u for u in first_burst(me) if u.info.get("phase") in ("recovery.rcvrlock", "recovery.rcvrcfg")
                       and u.kind in ("ts", "eieos")]
                if seq[0].kind != "eieos":
                    out.append(f"{nm}: no EIEOS before the first TS1 of recovery.rcvrlock")
                run = 0
                sent = 0
                for k, u in enumerate(seq):
                    if u.kind == "eieos":
                        run = 0
                        continue
                    run += 1
                    sent += 1
                    nxt = seq[k + 1] if k + 1 < len(seq) else None
                    if u.info["phase"] == "recovery.rcvrcfg":
                        # Whether TS2s continue the count of 32 is not settled; never reach it.
                        assert run < 32, (nm, "32 TS1/TS2 since the last EIEOS in RcvrCfg (avoided)")
                    elif run == 32 and (nxt is None or nxt.kind != "eieos"):
                        out.append(f"{nm}: no EIEOS after TS1 {sent} of recovery.rcvrlock (32 since the last)")
                        run = 0
        # §4.2.7 SKP intervals, per burst
        starts = _bursts(me.st)
        for b0, b1 in zip(starts, starts[1:]):
            us = [u for u in me.st.units if b0 <= u.a < b1]
            skps = [u.a for u in us if u.kind == "skp"]
            for a0, a1 in zip(skps, skps[1:]):
                d = a1 - a0
                if SKP_MIN <= d <= SKP_MAX:
                    # Counted from the end of the earlier SKP OS it must still hold.
                    assert d >= SKP_MIN + 4, (nm, d, "SKP interval within 4 of the minimum (avoided)")
                    continue
                held = [u for u in us if u.kind == "tlp" and u.a <= a0 + SKP_MAX <= u.b and a1 == u.b + 1]
                if d > SKP_MAX and held:
                    continue
                out.append(f"{nm}: SKP interval {d} symbol times ({'< 1180' if d < SKP_MIN else '> 1538'})")
        # §4.2.6.6.1 L0s exit
        adv = [u.info["n_fts"] for u in first_burst(other) if u.kind == "ts"]
        for b0 in starts[1:-1]:
            us = [u for u in me.st.units if u.a >= b0]
            k = 0
            while us[k].kind == "fts":
                k += 1
            assert adv, (nm, "an L0s exit needs the other side's N_FTS")
            if k < adv[-1]:
                out.append(f"{nm}: L0s exit with {k} FTS (< N_FTS {adv[-1]})")
            if us[k].kind != "skp" or us[k + 1].kind == "skp":
                out.append(f"{nm}: L0s exit FTS not followed by one SKP OS")
    return out


def _inv_sub(table: dict, v: int) -> int:
    """§4.2.4.4: the sub-block a receiver decodes from the complement of
    sub-block v. Where v has two forms they are complements (same value);
    a single (balanced) form complements to another value's form."""
    forms = table[v]
    if len(forms) == 2:
        return v
    comp = "".join("1" if c == "0" else "0" for c in forms[0])
    (w,) = [x for x, fs in table.items() if comp in fs]
    return w


def inverted_byte(byte: int, k: bool) -> int:
    if k:
        x = byte & 0x1F
        assert (x == 28 or len(L.D6[x]) == 2) and all(len(f) == 2 for f in L.K4.values())
        return byte
    return (_inv_sub(L.D4, byte >> 5) << 5) | _inv_sub(L.D6, byte & 0x1F)


def inverted_view(st: L.SerialStream) -> L.SerialStream:
    """What a receiver without polarity inversion decodes from this line with
    its pair swapped: every symbol through inverted_byte (K symbols map to
    themselves). A TS becomes an unknown ordered set whose symbol 6 is the
    inverted identifier; other units keep their kind. The bursts start from
    the opposite RD, so the view, encoded, is the complement of the line;
    make_rule_link asserts that bit for bit. Unscrambled streams only."""
    assert not st.scrambled
    v = L.SerialStream(scrambled=False)
    v.lead_pieces = list(st.lead_pieces)
    for i, evs in st.line_ev.items():
        for ev in evs:
            if ev[0] == "burst":
                p: L.BurstPlan = ev[1]
                assert all(pc[0] == "data" and not any(pc[1]) for pc in p.prelock)
                v.line_ev.setdefault(i, []).append(("burst", L.BurstPlan(p.rate, -p.rd, p.prelock, p.jitter, p.decide)))
            else:
                v.line_ev.setdefault(i, []).append(ev)
    for u in st.units:
        syms = st.syms[u.a:u.b + 1]
        mapped = [(inverted_byte(s.byte, s.k), s.k) for s in syms]
        if u.kind == "ts":
            a = v._put(COM, True)
            for b, k in mapped[1:]:
                v._put(b, k, ts=True)
            ident = mapped[6][0]
            assert ident not in (L.TS1_ID, L.TS2_ID)
            v._unit("os_unknown", a, dict(symbol=ident, phase=u.info.get("phase")))
        elif u.kind == "idle":
            assert all(b == 0 for b, _ in mapped)
            v.idle(len(mapped))
        elif u.kind == "skp":
            v.skp(u.info["n"])
        elif u.kind == "dllp":
            v.dllp(u.info["dllp"], body=bytes(b for b, _ in mapped[1:-1]))
        elif u.kind == "tlp":
            v.raw_tlp_bytes(bytes(b for b, _ in mapped[1:-1]))
        else:
            raise AssertionError(f"inverted_view: {u.kind} not modelled")
    return v


@dataclass
class RuleLinkFixture:
    name: str            # <name>_<side>_<timescale>
    proves: str
    build: object        # build(down: Side, up: Side)
    timescale: tuple
    params: dict
    scrambled: bool
    violations: tuple    # what link_rule_violations must return, exactly
    invert_up: bool = False
    decoder: str = "ferrite.pcie_serial"


def rule_link(name: str, proves: str, params: dict, scrambled: bool = True, violations: tuple = (),
              invert_up: bool = False, timescale: tuple = (10, "ps")):
    def wrap(fn):
        FIXTURES.append(RuleLinkFixture(name, proves, fn, timescale, params, scrambled, violations, invert_up))
        return fn
    return wrap


def make_rule_link(fx: RuleLinkFixture) -> dict[str, str]:
    down = Side("dsp", fx.scrambled, n_fts=24)
    up = Side("usp", fx.scrambled, n_fts=40)
    fx.build(down, up)
    got = link_rule_violations(down, up)
    assert got == list(fx.violations), f"{fx.name}: link rules: {got}"
    fpt = L.fs_per_tick(*fx.timescale)
    sides = []
    for sd in (down, up):
        st = sd.st
        st.finish()
        line = L.transmit(st, fpt)
        if fx.invert_up and sd is up:
            view = inverted_view(st)
            view.finish()
            vline = L.transmit(view, fpt)
            assert vline.end_fs == line.end_fs and \
                vline.changes == [(t, L._flip(v) if v in "01" else v) for t, v in line.changes], \
                f"{fx.name}: the inverted view is not the complement of the line"
            st, line = view, vline
        sides.append((sd.name, st, line, L.SerialNames(scope=("tb", sd.name), line="txp")))
    text, paths = L.write_serial_link_vcd([(ln, nm) for _, _, ln, nm in sides], fx.timescale)
    files: dict[str, str] = {}
    suffix = f"{fx.timescale[0]}{fx.timescale[1]}"
    for (side, st, line, _), path, ident in zip(sides, paths, ("!", '"')):
        samples = L.host_line_samples(text, fpt, ident)
        dedup = [s for k, s in enumerate(samples) if k == 0 or s[1] != samples[k - 1][1]]
        assert dedup == line.changes, f"{fx.name} {side}: host samples differ from the transmitted changes"
        stem = f"{fx.name}_{side}_{suffix}"
        txs = L.expected_serial(st, line, samples, fx.decoder, fx.params)
        files[f"{stem}.vcd"] = text
        files[f"{stem}.bindings.json"] = L.bindings_json(fx.decoder, {"line": path}, fx.params)
        files[f"{stem}.expected.json"] = L.canonical(txs, fpt)
    return files


GEN1 = {"rate": "gen1", "scrambling": "on"}
GEN2 = {"rate": "gen2", "scrambling": "on"}


def both(down: Side, up: Side, fn) -> None:
    fn(down)
    fn(up)


def configure(down: Side, up: Side, complete: tuple = (18, 18)) -> None:
    """Configuration with the Downstream Port proposing Link 0, Lane 0, as in
    serial_link_x1_gen2, then Configuration.Complete (TS2 0/0, `complete`
    TS2 per side) and Configuration.Idle (32 idle symbols, or as many as keep
    the sides in step)."""
    both(down, up, lambda s: s.set("configuration.linkwidth"))
    down.ts("ts1", 0, None, 8)
    up.ts("ts1", None, None, 4)
    up.ts("ts1", 0, None, 4)
    both(down, up, lambda s: s.set("configuration.lanenum"))
    down.ts("ts1", 0, 0, 8)
    up.ts("ts1", 0, None, 4)
    up.ts("ts1", 0, 0, 4)
    both(down, up, lambda s: s.set("configuration.complete"))
    down.ts("ts2", 0, 0, complete[0])
    up.ts("ts2", 0, 0, complete[1])
    both(down, up, lambda s: s.set("configuration.idle"))
    longest = max(complete)
    down.idle(32 + 16 * (longest - complete[0]))
    up.idle(32 + 16 * (longest - complete[1]))


def dl_up(sd: Side) -> None:
    """L0: InitFC1 and InitFC2 for P, NP and Cpl."""
    sd.set("l0")
    credits = {"p": (32, 256), "np": (32, 0), "cpl": (0, 0)}
    for phase in ("initfc1", "initfc2"):
        for fc in ("p", "np", "cpl"):
            sd.dllp(Dllp(f"{phase}_{fc}", hdr=credits[fc][0], data=credits[fc][1]))


def recover(down: Side, up: Side, lock: tuple = (10, 10), cfg: tuple = (18, 18), idle: tuple = (32, 32),
            rate: int = 0x02) -> None:
    """Recovery at the current rate, no speed change: RcvrLock (TS1 0/0),
    RcvrCfg (TS2 0/0), Recovery.Idle; counts per side."""
    both(down, up, lambda s: s.set("recovery.rcvrlock"))
    down.ts("ts1", 0, 0, lock[0], rate=rate)
    up.ts("ts1", 0, 0, lock[1], rate=rate)
    both(down, up, lambda s: s.set("recovery.rcvrcfg"))
    down.ts("ts2", 0, 0, cfg[0], rate=rate)
    up.ts("ts2", 0, 0, cfg[1], rate=rate)
    both(down, up, lambda s: s.set("recovery.idle"))
    down.idle(idle[0])
    up.idle(idle[1])


def in_step_end(down: Side, up: Side, extra: int = 16) -> None:
    """Both lines end on the same symbol."""
    total = max(down.st.pos(), up.st.pos()) + extra
    down.end(total)
    up.end(total)


# (a) Conformant training at 2.5 GT/s, both sides: Polling.Active with 1024 TS1 (PAD/PAD) and SKP OSs between them,
# Polling.Configuration, Configuration (Link 0, Lane 0), Configuration.Complete and Configuration.Idle, DL init,
# a TLP and its Ack, Recovery without a speed change (RcvrLock, RcvrCfg, Idle) and L0 again. Every state is left
# as soon as its exit condition holds, plus one TS2: 18 TS2 sent where 17 are the least that give "16 TS2 sent
# after receiving one" when both sides start their TS2s together.
@rule_link("serial_link_x1_gen1_training",
           "x1 link, 2.5 GT/s, conformant: 1024 TS1 in Polling.Active; Configuration.Complete and Recovery.RcvrCfg"
           " left after 8 TS2 received and 16 sent after one received; SKP OS every 1396 symbol times",
           GEN1)
def _(down: Side, up: Side) -> None:
    for sd in (down, up):
        sd.begin("gen1", 2 * NS)
        sd.set("polling.active")
        sd.ts("ts1", None, None, 1024)
        sd.set("polling.configuration")
        sd.ts("ts2", None, None, 18)
    configure(down, up)
    both(down, up, dl_up)
    down.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=301))       # 24 symbols
    down.idle(40)
    up.idle(30)
    up.dllp(Dllp("ack", seq=0))
    up.idle(26)
    recover(down, up)
    both(down, up, lambda s: s.set("l0"))
    down.dllp(Dllp("updatefc_p", hdr=32, data=256))            # dl_up's InitFC1-P limits: no credit freed
    up.dllp(Dllp("updatefc_np", hdr=32, data=0))
    in_step_end(down, up)


# (a) negative: the same states, each left early: both sides leave Polling.Active after 64 TS1; the Downstream
# Port leaves Configuration.Complete after 10 TS2 (8 received, only 9 sent after receiving one) and
# Recovery.RcvrCfg after 9 TS2 (it enters it 4 TS1 before the Upstream Port: 5 TS2 received, 4 sent after one).
# The Upstream Port is conformant from Polling.Configuration on; each idle state is long enough for both.
@rule_link("serial_link_x1_gen1_early_exit",
           "x1 link, 2.5 GT/s, states left early: Polling.Active after 64 TS1 (both), Configuration.Complete with 9"
           " TS2 sent after one received, Recovery.RcvrCfg with 5 TS2 received (Downstream Port)",
           GEN1, violations=(
               "dsp: left Polling.Active after 64 TS1 sent (< 1024)",
               "dsp: left configuration.complete after 9 TS2 sent after receiving one (< 16)",
               "dsp: left recovery.rcvrcfg after 5 TS2 received (< 8)",
               "dsp: left recovery.rcvrcfg after 4 TS2 sent after receiving one (< 16)",
               "usp: left Polling.Active after 64 TS1 sent (< 1024)",
           ))
def _(down: Side, up: Side) -> None:
    for sd in (down, up):
        sd.begin("gen1", 2 * NS)
        sd.set("polling.active")
        sd.ts("ts1", None, None, 64)
        sd.set("polling.configuration")
        sd.ts("ts2", None, None, 18)
    configure(down, up, complete=(10, 20))
    both(down, up, dl_up)
    recover(down, up, lock=(9, 13), cfg=(9, 20), idle=(16 * 4 + 16 * 11 + 32, 32))
    both(down, up, lambda s: s.set("l0"))
    down.dllp(Dllp("updatefc_p", hdr=32, data=256))            # dl_up's InitFC1-P limits: no credit freed
    up.dllp(Dllp("updatefc_np", hdr=32, data=0))
    in_step_end(down, up)


# (b) SKP intervals at 2.5 GT/s, a trace that starts in L0. The Downstream Port's SKP OSs (scheduled by hand) come
# 1184, 1300 and 1538 symbol times apart (conformant), then 1100 (too early) and 1600 (too late, nothing in
# progress), 1300, and last one held behind a TLP that is in progress at the 1538th symbol time (allowed: it
# follows the TLP's END). The Upstream Port's are scheduled every 1384-1400 symbol times.
@rule_link("serial_link_x1_gen1_skp_interval",
           "SKP OS intervals: 1184, 1300, 1538 (conformant), 1100 (early), 1600 (late), one held behind a TLP"
           " in progress at 1538 (allowed); the Upstream Port's all conformant",
           GEN1, violations=(
               "dsp: SKP interval 1100 symbol times (< 1180)",
               "dsp: SKP interval 1600 symbol times (> 1538)",
           ))
def _(down: Side, up: Side) -> None:
    for sd in (down, up):
        sd.begin("gen1", 2 * NS, skp_first=True)
    down.auto = False

    def gap(n: int, seq: int) -> None:
        """The Downstream Port's next SKP OS starts n symbols after the last one."""
        a = down.ref
        down.idle(n // 2 - 4)
        down.dllp(Dllp("updatefc_p", hdr=8 + seq, data=64))
        down.idle(a + n - down.st.pos())
        down.skp()

    for k, n in enumerate((1184, 1300, 1538, 1100, 1600, 1300)):
        gap(n, k)
    a = down.ref
    down.idle(1500 - 4)
    t = Tlp("MWr32", 1, length_dw=16, rng_seed=311)            # 84 symbols: 1500..1583 after the last SKP OS
    down.tlp(t)
    assert down.st.pos() - 1 >= a + SKP_MAX
    down.skp()                                                  # held: right after the TLP's END
    up.idle(down.st.pos() - 40 - up.st.pos())
    up.dllp(Dllp("ack", seq=1))
    in_step_end(down, up)


def rcvrlock_gen2(down: Side, up: Side, eieos: bool, dsp_ts1: int, usp_ts1: int, cfg: tuple) -> None:
    """Recovery.RcvrLock at 5.0 GT/s after a speed change: the Downstream Port
    leaves electrical idle first; the Upstream Port's transmitter follows 576
    symbol times later. TS1 0/0 with rate id 0x06; with `eieos`, an EIEOS
    before the first TS1 and after every 32nd (§4.2.6.4.1)."""
    rate = 0x06
    for sd in (down, up):
        sd.set("recovery.rcvrlock")
    for sd, n in ((down, dsp_ts1), (up, usp_ts1)):
        if eieos:
            sd.eieos_ts1(0, 0, rate)
            left = n - 1
            while left > 32:
                sd.ts("ts1", 0, 0, 30, rate=rate)
                sd.eieos_ts1(0, 0, rate, before=1)
                left -= 32
            sd.ts("ts1", 0, 0, left, rate=rate)
        else:
            sd.ts("ts1", 0, 0, n, rate=rate)
    for sd, n in ((down, cfg[0]), (up, cfg[1])):
        sd.set("recovery.rcvrcfg")
        sd.ts("ts2", 0, 0, n, rate=rate)
    total = max(down.st.pos(), up.st.pos() + up.offset)
    for sd in (down, up):
        sd.set("recovery.idle")
        sd.idle(total + 32 - sd.offset - sd.st.pos())
        sd.set("l0")


USP_LATE = 576       # symbol times the Upstream Port's transmitter leaves electrical idle after the Downstream Port's


def gen2_tail(down: Side, up: Side) -> None:
    down.dllp(Dllp("updatefc_p", hdr=8, data=64))
    down.tlp(Tlp("MWr32", 0, length_dw=2, rng_seed=321))
    down.idle(40)
    up.dllp(Dllp("updatefc_np", hdr=4, data=0))
    up.idle(30)
    up.dllp(Dllp("ack", seq=0))
    total = max(down.st.pos(), up.st.pos() + USP_LATE) + 16
    down.end(total)
    up.end(total - USP_LATE)


# (c) Recovery.RcvrLock at 5.0 GT/s after a speed change: the Downstream Port sends EIEOS + 32 TS1 + EIEOS ... and
# leaves RcvrLock once 8 of the Upstream Port's TS1 have arrived (44 TS1); the Upstream Port starts 576 symbol
# times later, EIEOS first, and leaves after 9 TS1. RcvrCfg (TS2 0/0) and Recovery.Idle as in (a); never 32
# TS1/TS2 since the last EIEOS in RcvrCfg, so it holds whether TS2s continue the count or not.
@rule_link("serial_link_x1_gen2_rcvrlock_eieos",
           "5.0 GT/s Recovery.RcvrLock: EIEOS before the first TS1 and after every 32 TS1 (both sides);"
           " the Upstream Port 576 symbol times late; RcvrCfg and Idle conformant",
           GEN2)
def _(down: Side, up: Side) -> None:
    up.offset = USP_LATE
    down.begin("gen2", 2 * NS)
    up.begin("gen2", 2 * NS + USP_LATE * 10 * L.UI_FS["gen2"])
    rcvrlock_gen2(down, up, eieos=True, dsp_ts1=44, usp_ts1=9, cfg=(18, 18))
    gen2_tail(down, up)


# (c) negative: the same Recovery with no EIEOS at all.
@rule_link("serial_link_x1_gen2_rcvrlock_no_eieos",
           "5.0 GT/s Recovery.RcvrLock without EIEOS: none before the first TS1 (both sides), none after 32 TS1"
           " (Downstream Port)",
           GEN2, violations=(
               "dsp: no EIEOS before the first TS1 of recovery.rcvrlock",
               "dsp: no EIEOS after TS1 32 of recovery.rcvrlock (32 since the last)",
               "usp: no EIEOS before the first TS1 of recovery.rcvrlock",
           ))
def _(down: Side, up: Side) -> None:
    up.offset = USP_LATE
    down.begin("gen2", 2 * NS)
    up.begin("gen2", 2 * NS + USP_LATE * 10 * L.UI_FS["gen2"])
    rcvrlock_gen2(down, up, eieos=False, dsp_ts1=44, usp_ts1=9, cfg=(19, 18))
    gen2_tail(down, up)


def l0s_body(down: Side, up: Side, dsp_fts: int) -> None:
    """A trace that starts in L0 at 2.5 GT/s: Recovery (no speed change; its TS1/TS2 advertise N_FTS 24 from
    the Downstream Port and 40 from the Upstream Port), then each side enters L0s (EIOS, 40 ns electrical idle)
    and leaves it: FTS, one SKP OS, idle, a DLLP."""
    for sd in (down, up):
        sd.begin("gen1", 2 * NS, skp_first=True)
        sd.idle(8)
    down.dllp(Dllp("updatefc_p", hdr=8, data=64))
    up.dllp(Dllp("updatefc_np", hdr=4, data=0))
    both(down, up, lambda s: s.idle(40))
    recover(down, up)
    both(down, up, lambda s: s.set("l0"))
    down.dllp(Dllp("ack", seq=0))
    up.dllp(Dllp("ack", seq=0))
    both(down, up, lambda s: s.idle(24))
    down.l0s(40 * NS, dsp_fts)
    down.idle(8)
    down.dllp(Dllp("updatefc_p", hdr=9, data=64))
    down.idle(24)
    up.idle(200)
    up.l0s(40 * NS, 24)
    up.idle(8)
    up.dllp(Dllp("updatefc_np", hdr=5, data=0))
    up.idle(24)


# (d) L0s exit at 2.5 GT/s with at least the advertised N_FTS: the Downstream Port sends 40 FTS (the Upstream
# Port advertised 40), the Upstream Port 24 (the Downstream Port advertised 24), each then one SKP OS.
@rule_link("serial_link_x1_gen1_l0s_nfts",
           "L0s exit: FTS x N_FTS advertised by the other side (40 and 24), then one SKP OS; N_FTS from Recovery",
           GEN1)
def _(down: Side, up: Side) -> None:
    l0s_body(down, up, dsp_fts=40)


# (d) negative: the Downstream Port leaves L0s with 20 FTS where the Upstream Port advertised 40.
@rule_link("serial_link_x1_gen1_l0s_short",
           "L0s exit with too few FTS: the Downstream Port sends 20 where the Upstream Port advertised 40",
           GEN1, violations=("dsp: L0s exit with 20 FTS (< N_FTS 40)",))
def _(down: Side, up: Side) -> None:
    l0s_body(down, up, dsp_fts=20)


# (e) The Upstream Port's pair is swapped (§4.2.4.4) and the decoder runs without invert: its TS2s from
# Polling.Configuration on arrive with symbols 6-15 D26.5 (0xBA) and its TS1s with D21.5 (0xB5), so each is an
# unknown ordered set; K symbols and D0.0 (idle) read the same either way; DLLP bytes change. Unscrambled,
# scrambling=off; the Downstream Port's line is the true polarity. Conformant otherwise (from
# Polling.Configuration).
@rule_link("serial_link_x1_gen1_polarity",
           "Upstream Port line inverted, decoded without invert: TS identifiers arrive as D26.5/D21.5 (unknown"
           " ordered sets); the Downstream Port's line decodes normally",
           {"rate": "gen1", "scrambling": "off"}, scrambled=False, invert_up=True)
def _(down: Side, up: Side) -> None:
    for sd in (down, up):
        sd.begin("gen1", 2 * NS)
        sd.set("polling.configuration")
        sd.ts("ts2", None, None, 18)
    configure(down, up)
    both(down, up, dl_up)
    in_step_end(down, up)


# ── multi-lane links (SPEC §12) ──────────────────────────────────────────────
#
# Per-lane buses data/datak, data1/datak1, ... named like a PIPE dump
# (TxData, TxDataK, TxData1, ...). The transmitter (pcie_multilane_lib.Link)
# stripes the packet layer over the logical lanes and sends every ordered set
# on every lane; the expectations apply SPEC §12 to what it put on each lane.

@dataclass
class MlFixture:
    name: str
    proves: str
    decoder: str
    n: int                      # symbols per pclk edge (PIPE width / 8)
    bound: int                  # lanes bound
    build: object
    clk: Clocking
    direction: str = "tx"
    side: dict = field(default_factory=dict)   # sideband -> lanes dumped and bound
    params: dict = field(default_factory=dict)
    scrambled: bool = False
    skew: list | None = None
    hand: dict | None = None


def multilane(name: str, proves: str, kind: str, n: int, bound: int, clk: Clocking, direction: str = "tx",
              side: dict | None = None, params: dict | None = None, scrambled: bool = False,
              skew: list | None = None, hand: dict | None = None):
    def wrap(fn):
        FIXTURES.append(MlFixture(name, proves, f"ferrite.pcie_{kind}_w{8 * n}", n, bound, fn, clk, direction,
                                  side or {}, params or {}, scrambled, skew, hand))
        return fn
    return wrap


ALL4 = [0, 1, 2, 3]


def dl_init(lk: M.Link) -> None:
    """InitFC1 then InitFC2 for P, NP and Cpl (8 symbols each)."""
    for k, h, d in (("p", 32, 1008), ("np", 32, 1), ("cpl", 0, 0)):
        lk.log.dllp(Dllp(f"initfc1_{k}", hdr=h, data=d))
    for k, h, d in (("p", 32, 1008), ("np", 32, 1), ("cpl", 0, 0)):
        lk.log.dllp(Dllp(f"initfc2_{k}", hdr=h, data=d))


# 1. Striping, x2 to x16, after training.

# x2 after Polling -> Configuration -> TS2 run: DLLPs and TLPs striped over two lanes, a SKP between them.
@multilane("pipe_x2_stripe_w8_1ns", "x2 training (TS lists), link width and lock, DLLP/TLP frames striped over 2 lanes",
           "pipe", 1, 2, Clocking((1, "ns"), period=8), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(4)
    for k, h, d in (("p", 32, 1008), ("np", 32, 1), ("cpl", 0, 0)):
        lk.log.dllp(Dllp(f"initfc1_{k}", hdr=h, data=d))
    lk.idle_rows(2)
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=201))
    lk.log.tlp(Tlp("MRd32", 1, rng_seed=202))
    lk.log.dllp(Dllp("ack", seq=1))
    lk.idle_rows(2)
    lk.skp()
    lk.idle_rows(3)
    lk.log.dllp(Dllp("updatefc_p", hdr=8, data=64))
    lk.idle_rows(4)


# x4, 32-bit PIPE, data changing between edges; default auto locks off at the first DLLP; nullified TLP.
@multilane("dll_x4_stripe_w32_1ps", "x4 striping on the DLL decoder: DL init, TLPs, Ack/Nak, nullified TLP; auto locks off",
           "dll", 4, 4, Clocking((1, "ps"), period=16000, change="delay", delay=3000))
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    dl_init(lk)
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=211))
    lk.log.tlp(Tlp("MRd64", 1, length_dw=4, tc=2, rng_seed=212))
    lk.log.tlp(Tlp("CplD", 2, length_dw=3, rng_seed=213))
    lk.log.dllp(Dllp("ack", seq=2))
    lk.idle_rows(1)
    lk.skp()
    lk.idle_rows(2)
    lk.log.tlp(Tlp("MWr64", 3, length_dw=8, tc=7, rng_seed=214))
    lk.log.tlp(Tlp("MWr32", 4, length_dw=1, rng_seed=215), lcrc="invert", end=EDB)
    lk.log.dllp(Dllp("nak", seq=3))
    lk.idle_rows(3)


# x8: a packet ending on lane 3 is followed back to back by one starting on lane 4; PAD fill to the row end.
@multilane("pipe_x8_stripe_w16_10ps", "x8 striping: back-to-back starts on lane 4, PAD fill after END, no framing errors",
           "pipe", 2, 8, Clocking((10, "ps"), period=800), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))     # one full row
    lk.log.tlp(Tlp("MRd32", 0, rng_seed=221))             # 20 symbols: ends on lane 3
    lk.log.dllp(Dllp("ack", seq=0))                       # lanes 4-7, 0-3
    lk.fill()                                             # PAD on lanes 4-7
    lk.log.tlp(Tlp("MWr32", 1, length_dw=2, rng_seed=222))  # 28 symbols: ends on lane 3
    lk.log.tlp(Tlp("MRd32", 2, rng_seed=223))             # starts on lane 4, ends on lane 7
    lk.log.dllp(Dllp("updatefc_np", hdr=4, data=40))
    lk.log.tlp(Tlp("MRd32", 3, rng_seed=224))             # ends on lane 3
    lk.fill()
    lk.idle_rows(1)
    lk.skp()
    lk.idle_rows(1)
    lk.log.dllp(Dllp("ack", seq=3))
    lk.idle_rows(2)


# x16 on a 64-bit PIPE (8 rows per edge): starts on lanes 0, 4, 8, 12; PAD fill; data changing between edges.
@multilane("dll_x16_stripe_w64_1ns", "x16 striping on the DLL decoder: starts on lanes 4k, PAD fill, 8 rows per pclk edge",
           "dll", 8, 16, Clocking((1, "ns"), period=32, change="delay", delay=5))
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(1)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))     # lanes 0-7
    lk.log.dllp(Dllp("initfc1_np", hdr=32, data=1))       # lanes 8-15
    lk.log.tlp(Tlp("MRd32", 0, rng_seed=231))             # 20: ends on lane 3
    lk.log.dllp(Dllp("initfc1_cpl"))                      # lanes 4-11
    lk.log.dllp(Dllp("ack", seq=0))                       # lanes 12-15, 0-3
    lk.log.tlp(Tlp("MWr32", 1, length_dw=1, rng_seed=232))  # 24 from lane 4: ends on lane 11
    lk.fill()                                             # PAD on lanes 12-15
    lk.log.tlp(Tlp("MWr64", 2, length_dw=8, rng_seed=233))  # 56: ends on lane 7
    lk.log.dllp(Dllp("ack", seq=2))                       # lanes 8-15
    lk.skp()
    lk.log.dllp(Dllp("updatefc_p", hdr=10, data=200))
    lk.fill()                                             # PAD on lanes 8-15
    lk.idle_rows(2)


# 2. Skew.

# Lanes delayed by 1, 0, 8 and 4 symbols (max_skew 8): one lock with those offsets; lane 0's filler is withheld data.
@multilane("pipe_x4_skew_w16_1ps", "fixed per-lane skew up to max_skew: lock with offsets 1,0,8,4; rows pair by item, not index",
           "pipe", 2, 4, Clocking((1, "ps"), period=8000, change="delay", delay=2500), params={"scrambling": "off"},
           skew=[1, 0, 8, 4])
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=241))
    lk.idle_rows(1)
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(10)


# After lock, lane 3 runs 9 symbols ahead (> max_skew 8): loss at the row, then no round ever completes again.
@multilane("pipe_x4_skew_over_w8_10ps", "skew beyond max_skew: lane_skew at the row, no re-lock, data after it withheld as an error run",
           "pipe", 1, 4, Clocking((10, "ps"), period=400), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.idle_rows(2)
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(10)
    lk.lane_drop(3, 9)
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=1))
    lk.idle_rows(22)
    lk.skp()
    lk.idle_rows(12)


# 3. SKP counts per lane.

# Lane 2's elastic buffer removes a SKP (RxStatus 010) then adds one (001): SKP x3,3,2,3 and x3,3,4,3; the COM offsets
# move and return, but SKP add/remove is silent: no new lanes_aligned.
@multilane("pipe_x4_skp_counts_w32_1ns", "per-lane SKP counts in the label; SKP add/remove emits no lanes_aligned; RxStatus per lane with (lane 2)",
           "pipe", 4, 4, Clocking((1, "ns"), period=16), direction="rx", side={"rxstatus": ALL4},
           params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(4)
    lk.log.dllp(Dllp("ack", seq=0))
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=251))
    lk.rxstatus(2, 2)
    lk.skp([3, 3, 2, 3])
    lk.idle_rows(5)            # lane 2 is on an edge boundary again
    lk.rxstatus(2, 0)
    lk.log.dllp(Dllp("ack", seq=1))
    lk.idle_rows(2)
    lk.rxstatus(2, 1)
    lk.skp([3, 3, 4, 3])
    lk.idle_rows(3)
    lk.rxstatus(2, 0)
    lk.log.tlp(Tlp("MRd32", 1, rng_seed=252))
    lk.idle_rows(3)
    lk.skp()
    lk.idle_rows(4)


# 4. Reversed lanes.

REV_DLLP1 = Dllp("initfc1_p", hdr=32, data=1008)
REV_DLLP2 = Dllp("ack", seq=5)


def reversed_body(lk: M.Link) -> None:
    M.train(lk, order=[3, 2, 1, 0])
    lk.idle_rows(4)
    lk.log.dllp(REV_DLLP1)
    lk.idle_rows(2)
    lk.skp()
    lk.idle_rows(2)
    lk.log.dllp(REV_DLLP2)
    lk.idle_rows(4)


def _rev_rows(V: Stream, d: Dllp, idle_before: int, idle_after: int) -> None:
    """lane_order=physical on a reversed x4: each fed row is the transmitter's
    row backwards. [SDP b0 b1 b2][b3 c0 c1 END] arrives as [b2 b1 b0 SDP]
    [END c1 c0 b3]: data, a DLLP with an empty body started on lane 3, data."""
    b = d.bytes4() + L.dllp_crc_wire(d.bytes4())
    head, tail = [b[2], b[1], b[0]], [b[5], b[4], b[3]]
    lead = 0
    while head and head[0] == 0:     # leading zeros are logical idle
        head.pop(0)
        lead += 1
    V.idle(idle_before + lead)
    if head:
        V.stray(bytes(head))
    u = V.raw_dllp_bytes(b"")
    u.info["wrong_lane"] = True
    V.stray(bytes(tail))
    V.idle(idle_after)


# Lane# 3,2,1,0 on physical lanes 0-3: lane_order=auto de-stripes by Lane#: Lane order 3,2,1,0, packets intact.
@multilane("pipe_x4_reversed_w16_10ps", "reversed Lane# in TS1/TS2: Lane order 3,2,1,0, link lanes 3,2,1,0, packets decode",
           "pipe", 2, 4, Clocking((10, "ps"), period=800, change="delay", delay=300), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    reversed_body(lk)


# The same trace with lane_order=physical: rows de-striped backwards: data, SDP on lane 3, empty DLLPs.
@multilane("pipe_x4_reversed_physical_w16_10ps", "the same reversed trace with lane_order=physical: no lane_order, rows read backwards",
           "pipe", 2, 4, Clocking((10, "ps"), period=800, change="delay", delay=300),
           params={"scrambling": "off", "lane_order": "physical"},
           hand={0: lambda V: _rev_rows(V, REV_DLLP1, 16, 8), 1: lambda V: _rev_rows(V, REV_DLLP2, 8, 16)})
def _(lk: M.Link) -> None:
    reversed_body(lk)


# A SKP right after the last TS2 of a reversed link: the TS2 run still ends there (rule 1 skips SKP),
# so the link keeps Lane order 3,2,1,0 and packets decode; not a link "from SKP" in physical order.
def ts2_then_skp_body(lk: M.Link) -> None:
    M.train(lk, order=[3, 2, 1, 0])
    lk.skp()
    lk.idle_rows(4)
    lk.log.dllp(REV_DLLP1)
    lk.idle_rows(2)
    lk.skp()
    lk.idle_rows(2)
    lk.log.dllp(REV_DLLP2)
    lk.idle_rows(4)


@multilane("pipe_x4_ts2_then_skp_w16_10ps", "SKP right after the last TS2: rule 1 looks past it, Lane order 3,2,1,0 holds, packets decode",
           "pipe", 2, 4, Clocking((10, "ps"), period=800), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    ts2_then_skp_body(lk)


# The same with max_skew 0: the round settles while the SKP is still arriving, so it waits for what follows it.
@multilane("pipe_x4_ts2_then_skp_skew0_w16_10ps", "SKP after the last TS2 at max_skew 0: the TS2 round waits past the SKP, same result",
           "pipe", 2, 4, Clocking((10, "ps"), period=800), params={"scrambling": "off", "max_skew": 0})
def _(lk: M.Link) -> None:
    ts2_then_skp_body(lk)


# §12.5 rule 1 looks past at most 16 SKP OSs after the last TS2. A reversed link, n SKPs, then training
# again in physical order: below the cap the first TS2 run is not over (a TS1 follows), and the SKPs after a
# TS2 do not decide (rule 2 is off once a TS1/TS2 was seen), so only the second run decides; at the cap the first run ends there and decides Lane order 3,2,1,0, then the second goes physical.
def ts2_skp_cap_body(lk: M.Link, n: int) -> None:
    M.train(lk, order=[3, 2, 1, 0])
    for _ in range(n):
        lk.skp()
    M.train(lk)
    lk.idle_rows(4)
    lk.log.dllp(REV_DLLP1)
    lk.idle_rows(4)


@multilane("pipe_x4_ts2_skp_below_cap_w16_10ps", "15 SKP OSs after the last TS2: rule 1 looks past them, the TS2 run goes on; SKP does not decide after a TS2, the second run does",
           "pipe", 2, 4, Clocking((10, "ps"), period=800), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    ts2_skp_cap_body(lk, M.TS2_SKP_LOOKAHEAD - 1)


@multilane("pipe_x4_ts2_skp_at_cap_w16_10ps", "16 SKP OSs after the last TS2: the TS2 run ends at the cap, Lane order 3,2,1,0, then physical",
           "pipe", 2, 4, Clocking((10, "ps"), period=800), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    ts2_skp_cap_body(lk, M.TS2_SKP_LOOKAHEAD)


# Polling TS2s (Link#/Lane# PAD) with a SKP between them, as in a captured x4 trace (#8): the SKP does not
# decide the link (rule 2 is off after a TS1/TS2). Configuration then numbers only lanes 0-1, reversed:
# the first link is x2, Lane order 1,0, with no x4 "from SKP" before it.
@multilane("pipe_x4_polling_skp_w16_10ps", "SKP between Polling TS2s (PAD Link#/Lane#) does not decide; Configuration gives x2, Lane order 1,0",
           "pipe", 2, 4, Clocking((10, "ps"), period=800), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    lk.ts("ts1", None, None, count=2)
    lk.ts("ts2", None, None, count=2)
    lk.skp()
    lk.ts("ts2", None, None, count=2)
    M.train(lk, order=[1, 0], polling=0)
    lk.idle_rows(4)
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(4)


# 300 SKP OSs after the last TS2 (more than a lane queue holds): the run ends at the cap, no internal error,
# the TS2 run row and the packets decode.
@multilane("pipe_x4_ts2_skp_flood_w16_10ps", "300 SKP OSs after the last TS2: the run ends at the cap, no lane queue overflow, packets decode",
           "pipe", 2, 4, Clocking((10, "ps"), period=800), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk, order=[3, 2, 1, 0])
    for _ in range(300):
        lk.skp()
    lk.idle_rows(4)
    lk.log.dllp(REV_DLLP1)
    lk.idle_rows(4)


# Lane 2 stuck on PAD in idle rows (show_idle on): one run per stretch, not one error per row; Idle does not end it,
# the DLLP does; PAD on lane 1 is a run of its own.
@multilane("pipe_x4_pad_stuck_w16_1ns", "PAD stuck on one lane: pad_misplaced runs with (N times) and occurrences; Idle does not end a run",
           "pipe", 2, 4, Clocking((1, "ns"), period=8), params={"scrambling": "off", "show_idle": True})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    for _ in range(12):
        lk.at(2)
        lk.pad_misplaced()
        lk.row_end()
    lk.log.dllp(Dllp("ack", seq=0))
    for _ in range(3):
        lk.at(2)
        lk.pad_misplaced()
        lk.row_end()
    lk.at(1)
    lk.pad_misplaced()
    lk.row_end()
    lk.idle_rows(2)
    lk.skp()
    lk.idle_rows(2)


# Lane 2 stuck on COM for 10 rounds: as the only lane present it is the reference, so each COM COM is an Unknown
# ordered set: one run, after one lane_skew; the next SKP re-locks and the DLLP decodes.
@multilane("dll_x4_com_stuck_w8_1ns", "COM stuck on one lane: one unknown_os run with occurrences, not one error per round",
           "dll", 1, 4, Clocking((1, "ns"), period=4), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.idle_rows(2)
    for _ in range(10):
        lk.os([M.Os("unknown", raw=((COM, True), (COM, True))) if p == 2 else [(0x00, False), (0x00, False)]
               for p in range(4)])
    lk.idle_rows(10)            # more than max_skew: the last COM COM does not pair with the SKP
    lk.skp()
    lk.idle_rows(2)
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(4)


# 5. A lane loses an ordered set; a lane gated mid-packet.

# Lane 2's SKP COM arrives as EDB (decode error): loss at that row; the other lanes are at their SKP (the norm), so
# lane_skew names lane 2 and spans its EDB; data withheld from that row until the next SKP re-locks.
@multilane("pipe_x4_os_loss_w8_1ps", "a lane misses one SKP OS: lane_skew (lane 2) at the row, error unaligned run, re-lock at the next SKP",
           "pipe", 1, 4, Clocking((1, "ps"), period=4000), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.idle_rows(2)
    lk.skp(per={2: [(EDB, True), (SKP, True), (SKP, True), (SKP, True)]})
    lk.idle_rows(3)
    lk.log.dllp(Dllp("ack", seq=0))     # withheld
    lk.idle_rows(2)
    lk.skp()
    lk.log.dllp(Dllp("updatefc_p", hdr=8, data=64))
    lk.idle_rows(3)


# RxValid1 drops for two edges inside a TLP: loss at that row, the open TLP is truncated by the next COM.
@multilane("dll_x4_lane_gated_w16_1ns", "one lane gated mid-packet: lane_skew spanning its gap, TLP truncated by COM, re-lock",
           "dll", 2, 4, Clocking((1, "ns"), period=8), direction="rx", side={"rxvalid": ALL4})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.lane_gap(1, "rxvalid", 2, after_rows=2)
    lk.log.tlp(Tlp("MWr32", 0, length_dw=4, rng_seed=261))
    lk.idle_rows(2)
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(2)


# 6. Framing on a row.

# x8: STP on lane 2 and SDP on lane 6 (still framed), PAD in an idle row and PAD opening a row: pad_misplaced.
@multilane("pipe_x8_framing_w16_1ps", "framing_lane (STP lane 2, SDP lane 6) with the frames still decoded; pad_misplaced; PAD fill",
           "pipe", 2, 8, Clocking((1, "ps"), period=8000, change="delay", delay=1000), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.tlp(Tlp("MRd32", 0, rng_seed=271))             # ends on lane 3
    lk.log.dllp(Dllp("ack", seq=0))                       # lane 4: allowed
    lk.fill()
    lk.at(2)
    lk.log.tlp(Tlp("MWr32", 1, length_dw=1, rng_seed=272)).info["wrong_lane"] = True   # ends on lane 1
    lk.fill()
    lk.at(6)
    lk.log.dllp(Dllp("ack", seq=1)).info["wrong_lane"] = True                          # ends on lane 5
    lk.fill()
    lk.at(5)
    lk.pad_misplaced()                                    # PAD in an idle row
    lk.row_end()
    lk.log.dllp(Dllp("updatefc_p", hdr=8, data=64))       # a full row
    lk.pad_misplaced()                                    # PAD opening the next row
    lk.row_end()
    lk.skp()
    lk.idle_rows(2)


# x4 on the DLL decoder: SDP on lane 2, STP on lane 1 (decoded, framing_lane each), PAD fill after them, a misplaced PAD.
@multilane("dll_x4_framing_w8_10ps", "framing_lane and pad_misplaced on the DLL decoder (x4); auto locks off",
           "dll", 1, 4, Clocking((10, "ps"), period=400))
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.at(2)
    lk.log.dllp(Dllp("ack", seq=0)).info["wrong_lane"] = True   # ends on lane 1
    lk.fill()
    lk.at(3)
    lk.pad_misplaced()
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=281))
    lk.at(1)
    lk.log.tlp(Tlp("MRd32", 1, rng_seed=282)).info["wrong_lane"] = True     # ends on lane 0
    lk.fill()
    lk.idle_rows(1)
    lk.skp()
    lk.idle_rows(2)


# SPEC §8.3 on x4: triplets over rows, a SKP inside a run; PAD fill does not end a run, framing_lane and pad_misplaced do.
@multilane("dll_x4_coalesce_w8_10ps", "DLLP coalescing on x4: SKP and PAD fill inside a run; framing_lane, pad_misplaced end one",
           "dll", 1, 4, Clocking((10, "ps"), period=400))
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    for _ in range(3):
        for d in FC1_TRIPLET:
            lk.log.dllp(d)
    lk.skp()
    for _ in range(2):
        for d in FC2_TRIPLET:
            lk.log.dllp(d)
    lk.log.dllp(UFC_P)
    lk.log.dllp(UFC_P)
    lk.at(2)
    lk.log.dllp(UFC_P).info["wrong_lane"] = True     # SDP on lane 2: a new run starts here
    lk.fill()
    lk.log.dllp(UFC_P)
    lk.at(3)
    lk.pad_misplaced()
    lk.log.dllp(UFC_P)
    lk.log.dllp(UFC_P)
    lk.idle_rows(1)
    lk.skp()
    lk.idle_rows(2)


# 7. Scrambling.

# scrambling=on: every lane has its own LFSR (reset by its COM, SKP does not advance it); TS symbols bypass.
@multilane("dll_x4_scrambled_on_w16_1ps", "scrambling=on: per-lane descramblers, SKP not advancing them, TS bypass",
           "dll", 2, 4, Clocking((1, "ps"), period=8000, change="delay", delay=2000),
           params={"scrambling": "on"}, scrambled=True)
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(4)
    dl_init(lk)
    lk.log.tlp(Tlp("MWr32", 0, length_dw=2, rng_seed=291))
    lk.idle_rows(1)
    lk.skp()
    lk.idle_rows(3)
    lk.log.tlp(Tlp("MRd32", 1, rng_seed=292))
    lk.log.dllp(Dllp("ack", seq=1))
    lk.idle_rows(2)


# auto on a scrambled x8: locks on at the first DLLP; lane-level transactions before it come out of both buffers.
@multilane("pipe_x8_auto_on_w32_1ns", "auto locks on (per-lane descrambling) on x8; lane-level transactions before the lock kept",
           "pipe", 4, 8, Clocking((1, "ns"), period=16), scrambled=True)
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.log.tlp(Tlp("MRd32", 0, rng_seed=301))
    lk.log.dllp(Dllp("ack", seq=0))
    lk.fill()
    lk.skp()
    lk.idle_rows(1)
    lk.log.tlp(Tlp("MWr32", 1, length_dw=1, rng_seed=302))
    lk.idle_rows(2)


# 8. An x4 binding trains narrower.

# Lanes 2-3 go to electrical idle (TxElecIdle2/3) after Polling: Link width x2 (4 bound), '-' in the lists.
@multilane("pipe_x4_to_x2_elecidle_w16_1ns", "x4 bound, x2 trained: unused lanes in electrical idle, '-' entries, link x2",
           "pipe", 2, 4, Clocking((1, "ns"), period=8, change="delay", delay=3), side={"txelecidle": ALL4},
           params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    lk.ts("ts1", None, None, count=2)
    lk.die(2, "txelecidle")
    lk.die(3, "txelecidle")
    M.train(lk, order=[0, 1], polling=0)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=311))
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(2)


# Lanes 1-3 carry X for the whole trace: an x1 link on lane 0; X on lanes other than the reference makes no X/Z row.
@multilane("dll_x4_to_x1_xz_w8_1ps", "x4 bound, x1 trained, lanes 1-3 X: x1 link, packets decode, no X/Z transaction",
           "dll", 1, 4, Clocking((1, "ps"), period=4000, change="delay", delay=1000))
def _(lk: M.Link) -> None:
    for p in (1, 2, 3):
        lk.die(p, "unknown")
    M.train(lk, order=[0])
    lk.idle_rows(3)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.log.tlp(Tlp("MRd32", 0, rng_seed=321))
    lk.idle_rows(1)
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(3)


# Lanes 2-3 answer Configuration with PAD Link#/Lane#: TS2 links=0,0,PAD,PAD lanes=0,1,PAD,PAD, link x2.
@multilane("pipe_x4_to_x2_pad_w32_10ps", "x4 bound, x2 trained: lanes 2-3 PAD in TS1/TS2, then ignored (their SKPs shown as -)",
           "pipe", 4, 4, Clocking((10, "ps"), period=1600), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk, order=[0, 1])
    lk.idle_rows(4)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=331))
    lk.idle_rows(2)
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(4)


# Trained x2 (lanes 2-3 PAD), then link down and retrained on all four lanes: the second TS2 run widens the link to x4.
@multilane("pipe_x4_retrain_x2_to_x4_w16_1ns", "x4 bound, trained x2 then retrained x4: a later TS2 run widens the link",
           "pipe", 2, 4, Clocking((1, "ns"), period=8), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk, order=[0, 1])
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.idle_rows(2)
    lk.skp()
    lk.idle_rows(2)
    M.train(lk, order=[0, 1, 2, 3], polling=1)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_np", hdr=32, data=1))
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=335))
    lk.idle_rows(2)


# The same retrain seen by the Data Link Layer decoder: packets on both sides of it decode.
@multilane("dll_x4_retrain_x2_to_x4_w8_10ps", "x4 bound, trained x2 then x4: packets decode at x2, then at x4",
           "dll", 1, 4, Clocking((10, "ps"), period=400, change="delay", delay=100), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk, order=[0, 1])
    lk.idle_rows(2)
    lk.log.dllp(Dllp("ack", seq=7))
    lk.log.tlp(Tlp("MRd32", 0, rng_seed=336))
    lk.idle_rows(2)
    M.train(lk, order=[0, 1, 2, 3], polling=1)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("updatefc_p", hdr=8, data=64))
    lk.log.tlp(Tlp("MWr32", 1, length_dw=1, rng_seed=337))
    lk.idle_rows(2)


# 9. A lane drops out during Configuration.

# Lane 3 goes idle mid-Configuration; TS2 numbers lanes 0-2: x3 is no link width, so x2 and lane 2 is cut (lane_skew).
@multilane("pipe_x4_lane_dropout_w16_10ps", "lane 3 drops out in Configuration: TS2 on 3 lanes gives x2, lane_skew for the cut lane 2",
           "pipe", 2, 4, Clocking((10, "ps"), period=800, change="delay", delay=200), side={"txelecidle": ALL4},
           params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    lk.ts("ts1", None, None, count=2)
    lk.ts("ts1", 0, None, count=1)
    lk.die(3, "txelecidle")
    lk.order = [0, 1, 2]                 # Lane# 0-2 on the lanes left
    lk.ts("ts1", "link", "order", count=2)
    lk.ts("ts2", "link", "order", count=3)
    lk.set_link([0, 1])
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.log.tlp(Tlp("MRd32", 0, rng_seed=341))
    lk.skp()
    lk.idle_rows(3)


# 10. Link#/Lane# differing across lanes.

# Configuration assigns Link# to lanes 0-1 first, then all; Lane# 0-1 first: links=0,0,PAD,PAD and no lane_mismatch.
@multilane("pipe_x4_config_lists_w8_1ns", "Link#/Lane# that differ across lanes: links=/lanes= lists, never a lane_mismatch",
           "pipe", 1, 4, Clocking((1, "ns"), period=8), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    lk.ts("ts1", None, None, count=2)
    lk.ts("ts1", [0, 0, None, None], None, count=1)
    lk.ts("ts1", 0, None, count=1)
    lk.ts("ts1", 0, [0, 1, None, None], count=1)
    lk.ts("ts1", 0, "order", count=2)
    lk.ts("ts2", 0, [0, 1, None, None], count=1)
    lk.ts("ts2", 0, "order", count=3)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.skp()
    lk.idle_rows(2)


# 11. A trace that starts in L0.

# No TS2: the packets before the first SKP are one non-error unaligned run; the first SKP decides the link.
@multilane("pipe_x4_l0_start_w32_10ps", "trace starting in L0: 'Packet data before lane alignment', Link width x4 (4 bound, from SKP)",
           "pipe", 4, 4, Clocking((10, "ps"), period=1600, change="delay", delay=500))
def _(lk: M.Link) -> None:
    lk.idle_rows(2)
    lk.log.dllp(Dllp("ack", seq=7))
    lk.log.tlp(Tlp("MWr32", 8, length_dw=1, rng_seed=351))
    lk.idle_rows(1)
    lk.skp()
    lk.idle_rows(2)
    lk.log.dllp(Dllp("updatefc_p", hdr=8, data=64))
    lk.log.tlp(Tlp("MRd32", 9, rng_seed=352))
    lk.skp()
    lk.idle_rows(3)


# The capture starts inside lane 3's first SKP OS (its COM fell before the trace): the first SKP has 3 lanes, so a
# provisional x2 (lane 2 cut by the width rule); the next SKP, on all 4 lanes, widens the link to x4.
@multilane("pipe_x4_l0_partial_skp_w16_1ns", "L0 start inside lane 3's first SKP: provisional x2 from SKP, widened to x4 at the next SKP",
           "pipe", 2, 4, Clocking((1, "ns"), period=8), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    lk.skp(per={3: [(SKP, True)] * 3})
    lk.idle_rows(12)                     # idle only while the link is the provisional x2; > max_skew apart
    lk.skp()
    lk.idle_rows(2)
    lk.log.dllp(Dllp("updatefc_p", hdr=8, data=64))
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=371))
    lk.skp()
    lk.idle_rows(3)


# X on lane 2 for one edge inside a TLP: loss at that row (lane 2 named), a break of kind unknown drops the TLP silently.
@multilane("pipe_x4_loss_mid_packet_w32_10ps", "loss mid-packet: lane_skew (lane 2), the open TLP dropped by the loss's unknown break, re-lock",
           "pipe", 4, 4, Clocking((10, "ps"), period=1600, change="delay", delay=400), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(4)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.lane_gap(2, "unknown", 1, after_rows=2)
    lk.log.tlp(Tlp("MWr32", 0, length_dw=4, rng_seed=381))
    lk.idle_rows(2)
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(2)


# x12: starts on lanes 0, 4 and 8, PAD fill.
@multilane("dll_x12_stripe_w16_1ps", "x12 striping: starts on lanes 0, 4 and 8, PAD fill, no framing errors",
           "dll", 2, 12, Clocking((1, "ps"), period=8000, change="delay", delay=1500))
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(1)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))     # lanes 0-7
    lk.log.tlp(Tlp("MRd32", 0, rng_seed=391))             # from lane 8: ends on lane 3
    lk.log.dllp(Dllp("ack", seq=0))                       # lanes 4-11
    lk.log.tlp(Tlp("MWr32", 1, length_dw=1, rng_seed=392))  # two full rows
    lk.log.dllp(Dllp("updatefc_p", hdr=8, data=64))       # lanes 0-7
    lk.fill()                                             # PAD on lanes 8-11
    lk.skp()
    lk.idle_rows(2)


# max_skew=0: zero skew locks; then lane 3 runs one symbol ahead and no round pairs it again.
@multilane("pipe_x4_max_skew0_w8_1ns", "max_skew=0: lock at zero skew; one symbol of skew is a loss with no re-lock",
           "pipe", 1, 4, Clocking((1, "ns"), period=4), params={"scrambling": "off", "max_skew": 0})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.idle_rows(2)
    lk.lane_drop(3, 1)
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(3)


# max_skew=64: lanes delayed 0, 20, 40 and 64 symbols still pair TS by TS and lock with those offsets.
@multilane("pipe_x4_max_skew64_w64_1ps", "max_skew=64: skews 0,20,40,64 lock with those offsets; rows pair by item",
           "pipe", 8, 4, Clocking((1, "ps"), period=32000), params={"scrambling": "off", "max_skew": 64},
           skew=[0, 20, 40, 64])
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.log.tlp(Tlp("MRd32", 0, rng_seed=401))
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(72)


# Trained reversed, then retrained with physical Lane#: link_width and Lane order 0,1,2,3 (back to physical).
@multilane("pipe_x4_reorder_w16_1ps", "lane_order back to physical: reversed link retrained with Lane# 0-3 emits Lane order 0,1,2,3",
           "pipe", 2, 4, Clocking((1, "ps"), period=8000), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk, order=[3, 2, 1, 0])
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.idle_rows(2)
    M.train(lk, order=[0, 1, 2, 3], polling=0)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("ack", seq=0))
    lk.skp()
    lk.idle_rows(2)


# Coalescing compares the round's symbols 1-15 and the lists only: lane 3's Lane# alone splits a TS1 run;
# lane 2's N_FTS (not in the lists) does not split the TS2 run, it is one lane_mismatch.
@multilane("pipe_x4_coalesce_lists_w8_10ps", "coalescing with per-lane lists: a list change splits a run, another lane's N_FTS does not",
           "pipe", 1, 4, Clocking((10, "ps"), period=400), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    lk.ts("ts1", None, None, count=2)
    lk.ts("ts1", 0, "order", count=2)
    lk.ts("ts1", 0, [0, 1, 2, None], count=2)
    lk.ts("ts2", 0, "order", count=4, per={2: dict(n_fts=40)})
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.skp()
    lk.idle_rows(2)


# Width cut: TS2 numbers lanes 0-2 and lane 3 answers PAD: x3 is no link width, so x2 and lane_skew for lane 2.
@multilane("dll_x4_width_cut_w32_1ns", "width rule on the DLL decoder: TS2 on 3 of 4 lanes gives x2 and lane_skew (lane 2)",
           "dll", 4, 4, Clocking((1, "ns"), period=16, change="delay", delay=4))
def _(lk: M.Link) -> None:
    lk.ts("ts1", None, None, count=2)
    lk.order = [0, 1, 2]                 # Lane# 0-2; lane 3 keeps PAD
    lk.ts("ts1", "link", None, count=1)
    lk.ts("ts1", "link", "order", count=2)
    lk.ts("ts2", "link", "order", count=3)
    lk.set_link([0, 1])
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=411))
    lk.skp()
    lk.idle_rows(2)


# L0 start, lanes 2-3 12 symbols late (> max_skew 8): the first SKP gives x2 from SKP; lanes 2-3's own first SKP
# opens no round and is dropped (only link lanes open rounds, §12.4). 600 idle rows later the lanes have caught up
# and a SKP on all four lanes at one index widens the link to x4; packets then decode at x4.
@multilane("pipe_x4_l0_widen_late_skp_w32_10ps", "provisional x2 from SKP; late outside SKPs open no round; a later 4-lane SKP widens to x4",
           "pipe", 4, 4, Clocking((10, "ps"), period=1600), params={"scrambling": "off"}, skew=[0, 0, 12, 12])
def _(lk: M.Link) -> None:
    lk.idle_rows(2)
    lk.skp()
    lk.idle_rows(600)                    # idle only while the link is the provisional x2
    lk.lane_drop(2, 12)
    lk.lane_drop(3, 12)
    lk.skp()
    lk.idle_rows(1)
    lk.log.dllp(Dllp("updatefc_p", hdr=8, data=64))
    lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=431))
    lk.log.dllp(Dllp("ack", seq=0))
    lk.skp()
    lk.idle_rows(3)                      # end on an edge boundary


# L0 start with lane 0 (the reference lane) the latest by 6 (max_skew 8): 5 filler symbols, then X for one edge right
# before its first SKP. Its filler and that gap come before the round opened by lanes 1-3 (§12.7); offsets 6,0,0,0.
@multilane("pipe_x4_l0_ref_late_w8_1ps", "L0 start, reference lane 6 late: its gap before its SKP reaches the pipeline before the round",
           "pipe", 1, 4, Clocking((1, "ps"), period=4000, change="delay", delay=700), skew=[5, 0, 0, 0])
def _(lk: M.Link) -> None:
    lk.idle_rows(2)
    lk.log.dllp(Dllp("ack", seq=3))
    lk.idle_rows(1)
    lk.lane_pause(0, "unknown", 1)
    lk.skp()
    lk.idle_rows(2)
    lk.log.dllp(Dllp("updatefc_p", hdr=8, data=64))
    lk.log.tlp(Tlp("MRd32", 4, rng_seed=421))
    lk.idle_rows(8)


# lane_mismatch: N_FTS on lane 2, training control on lane 1, a TS1 among TS2s on lane 1, rate id on lane 3; each once.
@multilane("pipe_x4_lane_mismatch_w16_1ps", "lane_mismatch for N_FTS, training control, type and rate id, each reported once",
           "pipe", 2, 4, Clocking((1, "ps"), period=8000), params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    lk.ts("ts1", None, None, count=3, per={2: dict(n_fts=40)})
    lk.ts("ts1", "link", None, count=1, per={1: dict(ctrl=0x01)})
    lk.ts("ts1", "link", "order", count=2)
    lk.ts("ts2", "link", "order", count=1, per={1: dict(kind="ts1")})
    lk.ts("ts2", "link", "order", count=3, per={3: dict(rate=0x06)})
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    lk.skp()
    lk.idle_rows(2)


# Common breaks: every lane's RxValid low together truncates a TLP; X on every lane drops a DLLP; both re-lock at a SKP.
@multilane("pipe_x4_common_break_w16_1ns", "common break (all lanes gated, then all X): truncated by rxvalid, X/Z (lane 0), re-lock",
           "pipe", 2, 4, Clocking((1, "ns"), period=8, change="delay", delay=2), direction="rx",
           side={"rxvalid": ALL4}, params={"scrambling": "off"})
def _(lk: M.Link) -> None:
    M.train(lk)
    lk.idle_rows(2)
    lk.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    t = Tlp("MWr32", 0, length_dw=4, rng_seed=361).bytes()
    lk.log.truncated("tlp", (bytes([0x00, 0x00]) + t)[:15], by="rxvalid")    # STP + 15 = 4 rows = 2 edges
    lk.brk("rxvalid", 3)
    lk.idle_rows(2)
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=0))
    lk.idle_rows(1)
    lk.log.dropped("dllp", bytes([0x00, 0x00, 0x00]))                          # SDP + 3 = 1 row
    lk.brk("unknown", 2)
    lk.idle_rows(2)
    lk.skp()
    lk.log.dllp(Dllp("ack", seq=1))
    lk.idle_rows(2)


# Both directions of an x4 link (§4.2.4.7 lane-to-lane de-skew), each dumped where lane skew exists: at the
# receiving port's PIPE interface. "down" is what the Downstream Port sends, as the Upstream Port's RxData/RxDataK
# (tb.usp.*); "up" the reverse (tb.dsp.*). Each port has its own pclk in the same VCD. A receiver must tolerate
# 20 ns of lane-to-lane skew at 2.5 GT/s (5 symbol times of 4 ns) and 8 ns at 5.0 GT/s (4 of 2 ns); the
# decoder's max_skew (8 symbols) covers both, so it aligns every case and reports the offsets in lanes_aligned.

@dataclass
class MlLinkFixture:
    name: str                   # <name>_<down|up>_w<8n>_<timescale>
    proves: str
    n: int
    clk: Clocking
    skew: dict                  # "down"/"up" -> per-lane skew in symbols
    build: object               # build(lk, direction)
    params: dict = field(default_factory=dict)
    decoder: str = "ferrite.pcie_pipe"


def ml_link(name: str, proves: str, n: int, clk: Clocking, skew: dict, params: dict | None = None):
    def wrap(fn):
        FIXTURES.append(MlLinkFixture(name, proves, n, clk, skew, fn, params or {}, f"ferrite.pcie_pipe_w{8 * n}"))
        return fn
    return wrap


def make_ml_link(fx: MlLinkFixture) -> dict[str, str]:
    decoder = fx.decoder
    names = M.vcd_names(4, "rx", {})
    built = []
    base = 0
    for direction, rx_port in (("down", "usp"), ("up", "dsp")):
        lk = M.Link(4, fx.n, False, fx.skew[direction])
        fx.build(lk, direction)
        lay = lk.finish()
        tr = M.write_vcd(lay, fx.clk, names, scope=("tb", rx_port), id_base=base)
        base += len(names)
        M.check_host(lay, tr, fx.clk, names, f"{fx.name} {direction}")
        built.append((direction, lk, lay, tr))
    assert built[0][2].count == built[1][2].count, "both directions must end on the same edge"
    text = M.merge_vcds([tr.text for _, _, _, tr in built])
    fpt = L.fs_per_tick(*fx.clk.timescale)
    suffix = f"{fx.clk.timescale[0]}{fx.clk.timescale[1]}"
    files: dict[str, str] = {}
    for direction, lk, lay, tr in built:
        _, tfs, pfs = M.edge_times(fx.clk, lay.count)
        txs = M.expected(lk, lay, tfs, pfs, decoder, fx.params, [], None)
        stem = f"{fx.name}_{direction}_w{8 * fx.n}_{suffix}"
        paths = {s: tr.paths[s] for s, _ in names}
        files[f"{stem}.vcd"] = text
        files[f"{stem}.bindings.json"] = L.bindings_json(decoder, paths, fx.params)
        files[f"{stem}.expected.json"] = L.canonical(txs, fpt)
    return files


def skew_link_body(lk: M.Link, direction: str) -> None:
    """A trace that starts in L0 (the link from SKP, §12.5 rule 2): SKP OSs 1400 symbol times apart (§4.2.7),
    flow control, TLPs one way and Acks the other, all on 4 lanes."""
    lk.idle_rows(2)
    lk.skp()
    lk.idle_rows(4)
    if direction == "down":
        lk.log.dllp(Dllp("updatefc_p", hdr=8, data=64))
        lk.log.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=501))      # 24 symbols, 6 rows
        lk.log.tlp(Tlp("MRd32", 1, rng_seed=502))                   # 20 symbols, 5 rows
        lk.idle_rows(1400 - 4 - 4 - 2 - 6 - 5)
    else:
        lk.idle_rows(6)
        lk.log.dllp(Dllp("updatefc_np", hdr=4, data=0))
        lk.log.dllp(Dllp("ack", seq=1))
        lk.idle_rows(1400 - 4 - 4 - 6 - 2 - 2)
    lk.skp()
    lk.idle_rows(4)
    lk.log.dllp(Dllp("updatefc_p" if direction == "down" else "updatefc_np", hdr=9, data=64))
    lk.idle_rows(8)


# 2.5 GT/s, 16-bit PIPE at 125 MHz (8 ns per edge, 4 ns per symbol): the Downstream Port's lanes arrive with skew up
# to 4 symbols (16 ns, within 20 ns), the Upstream Port's up to 6 (24 ns, beyond).
@ml_link("pipe_x4_link_skew_gen1",
         "x4, 2.5 GT/s, both directions at the receivers' PIPE: down skew 4 symbols (16 ns, within 20 ns),"
         " up skew 6 (24 ns, beyond); offsets in lanes_aligned",
         2, Clocking((10, "ps"), period=800), {"down": [0, 2, 4, 1], "up": [0, 6, 3, 1]},
         params={"scrambling": "off"})
def _(lk: M.Link, direction: str) -> None:
    skew_link_body(lk, direction)


# 5.0 GT/s, 16-bit PIPE at 250 MHz (4 ns per edge, 2 ns per symbol): down skew up to 3 symbols (6 ns, within 8 ns),
# up skew up to 5 (10 ns, beyond).
@ml_link("pipe_x4_link_skew_gen2",
         "x4, 5.0 GT/s, both directions at the receivers' PIPE: down skew 3 symbols (6 ns, within 8 ns),"
         " up skew 5 (10 ns, beyond); offsets in lanes_aligned",
         2, Clocking((10, "ps"), period=400), {"down": [0, 1, 3, 2], "up": [0, 5, 2, 1]},
         params={"scrambling": "off"})
def _(lk: M.Link, direction: str) -> None:
    skew_link_body(lk, direction)


def make_ml(fx: MlFixture) -> dict[str, str]:
    lk = M.Link(fx.bound, fx.n, fx.scrambled, fx.skew)
    fx.build(lk)
    lay = lk.finish()
    names = M.vcd_names(fx.bound, fx.direction, fx.side)
    for p in range(fx.bound):
        for e in lay.edges[p]:
            if e.kind == "gap" and e.gap != "unknown":
                assert p in fx.side.get(e.gap, []), f"lane {p} gated by unbound {e.gap}{p}"
            if e.rxstatus:
                assert p in fx.side.get("rxstatus", []), f"rxstatus{p} not bound"
    tr = M.write_vcd(lay, fx.clk, names)
    M.check_host(lay, tr, fx.clk, names, fx.name)
    _, tfs, pfs = M.edge_times(fx.clk, lay.count)
    txs = M.expected(lk, lay, tfs, pfs, fx.decoder, fx.params, fx.side.get("rxstatus", []), fx.hand)
    paths = {s: tr.paths[s] for s, _ in names}
    fpt = L.fs_per_tick(*fx.clk.timescale)
    return {f"{fx.name}.vcd": tr.text,
            f"{fx.name}.bindings.json": L.bindings_json(fx.decoder, paths, fx.params),
            f"{fx.name}.expected.json": L.canonical(txs, fpt)}


# ── 8.0 GT/s, 128b/130b (SPEC §13) ───────────────────────────────────────────

@dataclass
class G3Build:
    link: G3.G3Link
    plan: G3.Plan = field(default_factory=G3.Plan)
    pre: Stream | None = None       # x1 8b/10b symbols before 8.0 GT/s
    post: Stream | None = None      # and after
    pre_rate: int = 0
    pre_scrambling: str | None = None   # the 8b/10b side's settled mode, if not params'
    pre_ml: M.Link | None = None    # multi-lane 8b/10b before 8.0 GT/s (instead of `pre`)
    order: list | None = None       # physical lane of each logical lane at 8.0 GT/s (SPEC §13.7)


@dataclass
class G3Fixture:
    name: str
    proves: str
    decoder: str
    n: int
    lanes: int
    build: object
    clk: Clocking
    names: G3.Names3 = field(default_factory=G3.Names3)
    params: dict = field(default_factory=dict)


def gen3(name: str, proves: str, kind: str, n: int, lanes: int, clk: Clocking,
         names: G3.Names3 | None = None, params: dict | None = None):
    def wrap(fn):
        FIXTURES.append(G3Fixture(name, proves, f"ferrite.pcie_{kind}_w{8 * n}", n, lanes, fn, clk,
                                  names or G3.Names3(), params or {}))
        return fn
    return wrap


def make_gen3(fx: G3Fixture) -> dict[str, str]:
    b: G3Build = fx.build(fx)
    edges: list[G3.TraceEdge] = []
    g1_pre = g1_post = None
    ml_lay = None
    assert b.pre is None or b.pre_ml is None
    if b.pre is not None:
        b.pre.finish()
        g1_pre = L.build_edges(b.pre)
        edges += [G3.TraceEdge(b.pre_rate, g1=e) for e in g1_pre]
    if b.pre_ml is not None:
        assert b.pre_ml.B == fx.lanes
        ml_lay = b.pre_ml.finish()
        edges += [G3.TraceEdge(b.pre_rate, ml=(ml_lay, k)) for k in range(ml_lay.count)]
    k0 = len(edges)
    g3 = G3.layout_lanes(b.link, fx.n, b.plan)
    if not fx.names.datavalid:
        # The decoder cannot see a datavalid it is not given.
        assert all(e.dv for lane in g3 for e in lane), f"{fx.name}: datavalid 0 but not bound"
    order = b.order if b.order is not None else list(range(b.link.w))
    assert sorted(order) == list(range(b.link.w)), "the 8.0 GT/s link covers the bound lanes"
    for k in range(len(g3[0])):
        edges.append(G3.TraceEdge(2, lanes=[g3[order.index(p)][k] for p in range(b.link.w)]))
    k1 = len(edges)
    if b.post is not None:
        b.post.finish()
        g1_post = L.build_edges(b.post)
        edges += [G3.TraceEdge(0, g1=e) for e in g1_post]
    G3.assign_times(edges, fx.clk)
    tr, sigs = G3.write_vcd3(edges, fx.lanes, fx.n, fx.clk, fx.names)
    G3.check_host(edges, tr, sigs, fx.lanes, fx.n, fx.names, fx.name)

    ex = G3.Expect3(edges, b.link, fx.n, fx.decoder, fx.params, fx.names.rate, fx.lanes, order)
    segments: list[tuple] = []
    mode = fx.params.get("scrambling", "auto")
    if g1_pre is not None:
        p1 = dict(fx.params)
        p1["scrambling"] = b.pre_scrambling or mode
        txs = L.expected(b.pre, g1_pre, fx.decoder, p1)
        segments.append(("g1", txs))
    if ml_lay is not None:
        # SPEC §13.2 step 1: the lane layer is emptied as at the end of the
        # trace (§12.13), which is where the multi-lane model ends it. Its
        # auto mode is not modelled across the change (M.expected asserts
        # it never locks undetermined).
        assert mode != "auto"
        tfs = [e.tfs for e in edges[:k0]]
        pfs = [e.pfs for e in edges[:k0]]
        segments.append(("g1", M.expected(b.pre_ml, ml_lay, tfs, pfs, fx.decoder, fx.params, [])))
    if mode == "auto" and b.pre_scrambling is not None:
        # SPEC §13.2 step 2: the undetermined notice spans the Rate 8.0 GT/s
        # transaction of the first 8.0 GT/s edge.
        assert fx.names.rate
        s, e = ex.edge_span(k0)
        segments.append(("g1", [Tx(s, e, "Scrambling: off (undetermined)", False,
                                   [("type", "scrambling_detected"), ("mode", "off")])]))
    elif mode == "auto" and g1_pre is None:
        s = edges[k0].tfs
        if fx.names.rate:
            s, e = ex.edge_span(k0)
        else:
            e = s
        segments.append(("g1", [Tx(s, e, "Scrambling: off (undetermined)", False,
                                   [("type", "scrambling_detected"), ("mode", "off")])]))
    segments.append(("g3", k0, k1, "rate change" if b.post is not None else "end of trace"))
    if g1_post is not None:
        p2 = dict(fx.params)
        p2["scrambling"] = "off" if mode == "auto" else mode
        segments.append(("g1", L.expected(b.post, g1_post, fx.decoder, p2)))
    txs = ex.run(segments)
    paths = {lg: tr.paths[lg] for lg, _, _ in sigs}
    fpt = L.fs_per_tick(*fx.clk.timescale)
    return {f"{fx.name}.vcd": tr.text,
            f"{fx.name}.bindings.json": L.bindings_json(fx.decoder, paths, fx.params),
            f"{fx.name}.expected.json": L.canonical(txs, fpt)}


def g3_training(lk: G3.G3Link, eq: bool = True) -> None:
    """Recovery at 8.0 GT/s (protocol-notes §10.8): EIEOS, TS1 through the
    equalization phases, TS2, SDS."""
    lk.os("eieos")
    lk.os("ts1", ec=0, preset=4)
    lk.os("ts1", ec=0, preset=4)
    if eq:
        lk.os("eieos")
        for _ in range(3):
            lk.os("ts1", ec=1, preset=7, c7=24, c8=8)            # phase 1: FS 24, LF 8
        lk.os("ts1", ec=2, preset=5, use_preset=True)           # phase 2: request preset 5
        lk.os("ts1", ec=2, preset=5, use_preset=True)
        lk.os("ts1", ec=3, c7=3, c8=17, post=4, reject=True)    # phase 3: coefficients rejected
        lk.os("ts1", ec=3, c7=3, c8=17, post=4, reject=True, bad_parity=True)
        # Symbols 14/15 used for DC balance are not read (SPEC §13.5): this
        # coalesces with the next one.
        lk.os("ts1", ec=0, preset=4, dc=(0x20, 0x08))
        lk.os("ts1", ec=0, preset=4)
    for _ in range(4):
        lk.os("ts2", symbol6=0x00)
    lk.os("sds")


def g3_dl_traffic(st: "G3.Stream3", seq: Seq) -> None:
    st.idl(5)
    for d in (Dllp("initfc1_p", vc=0, hdr=32, data=1008), Dllp("initfc1_np", vc=0, hdr=32, data=1),
              Dllp("initfc1_cpl", vc=0, hdr=0, data=0)):
        st.dllp(d)
    st.idl(3)
    st.tlp(Tlp("MWr32", seq(), length_dw=1, rng_seed=201))
    st.dllp(Dllp("ack", seq=7))
    st.tlp(Tlp("MRd64", seq(), length_dw=4, tc=2, rng_seed=202))
    st.tlp(Tlp("CplD", seq(), length_dw=3, rng_seed=203), lcrc="invert")   # nullified, EDB
    st.idl(1)


@gen3("pipe_gen3_x1_training_w16_1ps",
      "Gen1 x1 then Recovery to 8.0 GT/s: rate transactions, TS1 equalization phases (EC, FS/LF, presets, "
      "coefficients, reject, parity), DC balance ignored, TS2, SDS, frames, SKP 12 and 8, back to 2.5 GT/s",
      "pipe", 2, 1, Clocking((1, "ps"), period=2000),
      params={"scrambling": "on"})
def _(fx: G3Fixture) -> G3Build:
    pre = Stream(2, scrambled=True)
    for _ in range(4):
        pre.ts("ts1", link=0, lane=0, n_fts=128, rate=0x0E)
    for _ in range(4):
        pre.ts("ts2", link=0, lane=0, n_fts=128, rate=0x0E)
    pre.idle(16)
    pre.eios()
    lk = G3.G3Link(1)
    g3_training(lk)
    seq = Seq(0)
    g3_dl_traffic(lk.stream, seq)
    lk.data()
    lk.os("skp")
    # A TLP that runs from one data block into the next.
    lk.stream.idl(9)
    lk.stream.tlp(Tlp("MWr64", seq(), length_dw=6, rng_seed=204))
    lk.data()
    lk.os("skp", n_aa=8)
    lk.stream.dllp(Dllp("updatefc_p", vc=0, hdr=10, data=200))
    lk.data()
    lk.os("eios")
    post = Stream(2, scrambled=True)
    for _ in range(2):
        post.ts("ts1", link=0, lane=0, n_fts=128, rate=0x0E)
    return G3Build(lk, G3.Plan(dv_every=8), pre=pre, post=post)


@gen3("dll_gen3_x1_w32_10ps",
      "line_rate=gen3 on the DLL decoder: auto locks off at the first edge, InitFC triplets and DLLP runs "
      "coalesce, TLP checks (LCRC, nullified, sequence), a SKP does not end a run, EIOS does",
      "dll", 4, 1, Clocking((10, "ps"), period=400),
      names=G3.Names3(rate=False), params={"line_rate": "gen3"})
def _(fx: G3Fixture) -> G3Build:
    lk = G3.G3Link(1)
    g3_training(lk, eq=False)
    st = lk.stream
    seq = Seq(4090)
    st.idl(2)
    for _ in range(2):
        for d in (Dllp("initfc1_p", vc=0, hdr=32, data=1008), Dllp("initfc1_np", vc=0, hdr=32, data=1),
                  Dllp("initfc1_cpl", vc=0, hdr=0, data=0)):
            st.dllp(d)
    for d in (Dllp("initfc2_np", vc=0, hdr=32, data=1), Dllp("initfc2_p", vc=0, hdr=32, data=1008),
              Dllp("initfc2_cpl", vc=0, hdr=0, data=0)):
        st.dllp(d)
    for _ in range(3):
        st.dllp(Dllp("updatefc_p", vc=0, hdr=10, data=200))
    lk.data()
    lk.os("skp")
    st.dllp(Dllp("updatefc_p", vc=0, hdr=10, data=200))        # the run goes on across the SKP
    st.tlp(Tlp("MWr32", seq(), length_dw=1, rng_seed=211))
    st.tlp(Tlp("MRd32", seq(), length_dw=1, rng_seed=212))
    st.tlp(Tlp("MWr32", seq(), length_dw=2, rng_seed=213), lcrc="bad")
    st.tlp(Tlp("CplD", seq(), length_dw=1, rng_seed=214), lcrc="invert")
    st.tlp(Tlp("MWr32", 4090, length_dw=1, rng_seed=215))       # a replay
    st.tlp(Tlp("MWr32", 100, length_dw=1, rng_seed=216))        # a sequence error
    st.dllp(Dllp("ack", seq=99))
    st.dllp(Dllp("ack", seq=99))
    st.dllp(Dllp("nak", seq=5), crc=b"\x00\x00")
    lk.data()
    lk.os("eios")
    return G3Build(lk, G3.Plan(dv_every=16))


@gen3("pipe_gen3_framing_x1_w8_1ns",
      "framing errors (token, SDP, STP frame CRC, STP length, EDB alone and malformed, EDS position, "
      "ordered set without EDS with a TLP open and with an EDB cut, data after EDS, sync header), "
      "no-stream runs, rejoin "
      "at SKP, unknown OS, block cut short, symbols outside a block",
      "pipe", 1, 1, Clocking((1, "ns"), period=8),
      names=G3.Names3(rate=False), params={"line_rate": "gen3", "scrambling": "on", "show_idle": True})
def _(fx: G3Fixture) -> G3Build:
    lk = G3.G3Link(1)
    st = lk.stream
    seq = Seq(0)
    g3_training(lk, eq=False)
    st.idl(2)
    st.bad_token(0x12)                    # not a framing token
    lk.data()
    lk.data()                             # no data stream: not decoded
    lk.os("skp")                          # join
    st.idl(3)
    st.bad_sdp(0x13)
    lk.data()
    lk.os("skp")
    st.bad_stp_crc(6, 5)
    lk.data()
    lk.os("skp")
    st.short_stp(3, 9)
    lk.data()
    lk.os("skp")
    st.idl(4)
    st.edb_alone()
    lk.data()
    lk.os("skp")
    st.tlp_bad_edb(Tlp("MWr32", seq(), length_dw=1, rng_seed=221), 0x33)
    lk.data()
    lk.os("skp")
    st.idl(2)
    st.eds_early()
    lk.data()
    lk.os("skp")
    st.idl(10)
    # A nullified TLP whose EDB is cut after two symbols by the end of the
    # block: the OS without EDS drops it with no error of its own (§13.11).
    st.tlp_edb_cut(Tlp("MRd32", 0x5A5, length_dw=1, rng_seed=224), 2)
    lk.data(eds=False)
    lk.os("skp")
    st.idl(6)
    st.tlp_cut(Tlp("MRd32", seq(), length_dw=1, rng_seed=222), 10)   # ends the block: the OS cuts it
    lk.data(eds=False)
    lk.os("unknown", symbols=[0x99] + [0] * 15)
    lk.os("sds")
    st.tlp(Tlp("MWr32", seq(), length_dw=1, rng_seed=223))
    lk.data()                             # ends with EDS
    lk.stream.idl(1)
    lk.data(eds=False)                    # a data block right after EDS
    lk.os("sds")
    st.idl(2)
    lk.data(eds=False)
    lk.bad_sync(3)                        # in a stream
    lk.os("skp")
    lk.os("eios")
    plan = G3.Plan(before={(None, len(lk.blocks) - 1): [("short", 3)],
                           (None, len(lk.blocks) - 2): [("garbage", 5)]})
    return G3Build(lk, plan)


@gen3("pipe_gen3_midstream_x1_w16_10ps",
      "a trace that starts in L0 at 8.0 GT/s: not decoded until a SKP syncs the scrambler (a SKP damaged "
      "before its 0xE1 does not), join after it, "
      "auto locks off at the first edge, a TLP cut by rxvalid and one dropped by X/Z, coalesced EIEOS",
      "pipe", 2, 1, Clocking((10, "ps"), period=200),
      names=G3.Names3(rxvalid=True))
def _(fx: G3Fixture) -> G3Build:
    lk = G3.G3Link(1)
    lk.preroll(37)
    st = lk.stream
    seq = Seq(300)
    st.idl(7)
    st.tlp(Tlp("MWr32", seq(), length_dw=4, rng_seed=231))
    lk.data()
    # A SKP damaged before its 0xE1 (§13.3): an unknown ordered set of 16
    # symbols; its later 0xE1 and "LFSR" do not sync the descrambler (§13.4).
    lk.os("unknown", symbols=[0xAA, 0xAA, 0x12, 0xE1, 0x61, 0x00, 0x00] + [0] * 9)
    lk.os("skp")                          # syncs the descrambler, then join
    st.dllp(Dllp("ack", seq=299))
    st.tlp(Tlp("MRd32", seq(), length_dw=1, rng_seed=232))
    st.idl(9)
    first_cut = len(lk.blocks)
    st.tlp(Tlp("MWr32", seq(), length_dw=8, rng_seed=233))   # runs into the next block: rxvalid cuts it
    lk.data()
    lk.os("skp")
    st.idl(1)
    xz_at = len(lk.blocks)
    st.tlp(Tlp("MWr64", seq(), length_dw=8, rng_seed=234))   # dropped by X/Z
    lk.data()
    lk.os("skp")
    st.dllp(Dllp("updatefc_np", vc=0, hdr=3, data=0))
    lk.data()
    lk.os("eieos")
    lk.os("eieos")
    lk.os("eios")
    plan = G3.Plan(dv_every=8, before={(None, first_cut + 1): [("gap", "rxvalid", 3)],
                                       (None, xz_at + 1): [("gap", "unknown", 2)]})
    return G3Build(lk, plan)


@gen3("pipe_gen3_auto_lock_x1_w8_1ns",
      "auto scrambling undecided at 2.5 GT/s locks off at the rate change, spanning Rate 8.0 GT/s; "
      "unscrambled 8b/10b training before it",
      "pipe", 1, 1, Clocking((1, "ns"), period=8))
def _(fx: G3Fixture) -> G3Build:
    pre = Stream(1, scrambled=False)
    for _ in range(3):
        pre.ts("ts1", link=None, lane=None, n_fts=64, rate=0x0E)
    pre.eios()
    lk = G3.G3Link(1)
    lk.os("eieos")
    lk.os("ts1", link=None, lane=None, n_fts=64, ec=0, preset=1)
    lk.os("eios")
    return G3Build(lk, pre=pre, pre_scrambling="off")


@gen3("pipe_gen3_x4_skew_w16_1ps",
      "x4 at 8.0 GT/s with per-lane startblock/syncheader/datavalid and skew 0,2,4,2: lock with those "
      "offsets, TS lists, striped frames, a SKP 4 symbols short on lane 2 moves its offset silently",
      "pipe", 2, 4, Clocking((1, "ps"), period=2000),
      names=G3.Names3(rate=False, lane_sideband=True), params={"line_rate": "gen3", "scrambling": "on"})
def _(fx: G3Fixture) -> G3Build:
    lk = G3.G3Link(4)
    g3_training(lk, eq=False)
    st = lk.stream
    seq = Seq(10)
    g3_dl_traffic(st, seq)
    st.tlp(Tlp("MWr32", seq(), length_dw=16, rng_seed=241))
    lk.data()
    lk.os("skp", per_lane=lambda l: {"n_aa": 8} if l == 2 else None)
    st.dllp(Dllp("updatefc_cpl", vc=0, hdr=64, data=768))
    st.tlp(Tlp("CplD", seq(), length_dw=2, rng_seed=242))
    lk.data()
    lk.os("skp")
    st.idl(4)
    lk.data()
    lk.os("eios")
    return G3Build(lk, G3.Plan(skew={1: 1, 2: 2, 3: 1}, dv_every=8))


@gen3("pipe_gen3_x8_loss_w32_10ps",
      "x8 at 8.0 GT/s: lane_mismatch (lane 5 sends EIEOS for a TS1), a block lost on lane 6 is lane_skew "
      "(lane 6) and a break, re-lock, data striped over 8 lanes",
      "pipe", 4, 8, Clocking((10, "ps"), period=400),
      names=G3.Names3(rate=False, rxvalid=True), params={"line_rate": "gen3", "scrambling": "on"})
def _(fx: G3Fixture) -> G3Build:
    lk = G3.G3Link(8)
    lk.os("eieos")
    lk.os("ts1", ec=0, preset=4)
    lk.os("ts1", ec=0, preset=4, per_lane=lambda l: {"kind": "eieos"} if l == 5 else None)
    lk.os("ts1", ec=0, preset=4)
    lk.os("ts2")
    lk.os("ts2")
    lk.os("sds")
    st = lk.stream
    seq = Seq(50)
    g3_dl_traffic(st, seq)
    lk.data()
    lost = len(lk.blocks)
    lk.os("skp")                          # lane 6 loses this one
    lk.os("eieos")
    lk.os("ts1", ec=0, preset=4)
    lk.os("ts2")
    lk.os("sds")
    st.tlp(Tlp("MRd64", seq(), length_dw=1, rng_seed=251))
    st.dllp(Dllp("ack", seq=51))
    lk.data()
    lk.os("eios")
    return G3Build(lk, G3.Plan(dv_every=16, before={(6, lost): [("drop", "rxvalid")]}))


@gen3("pipe_gen3_x2_nocoalesce_w64_100fs",
      "x2 at 64 bits (two edges per block): coalesce=false, show_idle, FTS recognised by symbol 0, "
      "PAD Link#/Lane# (0xF7) in the lists, idle runs across data blocks",
      "pipe", 8, 2, Clocking((100, "fs"), period=20000),
      names=G3.Names3(rate=False, datavalid=False),
      params={"line_rate": "gen3", "scrambling": "on", "coalesce": False, "show_idle": True})
def _(fx: G3Fixture) -> G3Build:
    lk = G3.G3Link(2)
    lk.os("eieos")
    lk.os("eieos")
    lk.os("fts")
    lk.os("fts")
    lk.os("ts1", link=None, lane=None, n_fts=32, ec=0, preset=2)
    lk.os("ts1", link=None, lane=None, n_fts=32, ec=0, preset=2)
    lk.os("ts2", n_fts=32)
    lk.os("sds")
    st = lk.stream
    st.idl(5)
    st.dllp(Dllp("pm_enter_l1"))
    st.idl(40)                             # an idle run across two data blocks
    st.tlp(Tlp("MWr32", 77, length_dw=2, rng_seed=261))
    lk.data()
    lk.os("skp")
    st.idl(3)
    lk.data()
    lk.os("eios")
    return G3Build(lk, G3.Plan(tail=0))   # datavalid is not bound: no idle edges


@gen3("pipe_gen3_x4_reversed_w16_1ps",
      "x4 trained reversed at 2.5 GT/s (Lane order 3,2,1,0), then Recovery to 8.0 GT/s: descrambler seeds by "
      "logical lane, offsets in logical order, TS and SKP lists and lane numbers physical, data de-striped "
      "in logical order",
      "pipe", 2, 4, Clocking((1, "ps"), period=2000),
      names=G3.Names3(lane_sideband=True), params={"scrambling": "on"})
def _(fx: G3Fixture) -> G3Build:
    order = [3, 2, 1, 0]                  # logical lane L on physical lane order[L]
    pre = M.Link(4, fx.n, scrambled=True)
    M.train(pre, order=order)
    pre.idle_rows(4)
    pre.log.dllp(Dllp("initfc1_p", hdr=32, data=1008))
    pre.idle_rows(2)
    pre.skp()
    pre.idle_rows(2)
    pre.simple_os("eios")
    # 8.0 GT/s: logical lane L (scrambler seed L, Lane# L) leaves on
    # physical lane 3 - L, where the receiver's lane layer put it.
    lk = G3.G3Link(4)
    lk.os("eieos")
    lk.os("ts1", ec=0, preset=4)
    lk.os("ts1", ec=0, preset=4, per_lane=lambda l: {"kind": "eieos"} if l == 1 else None)
    lk.os("ts1", ec=0, preset=4)
    lk.os("ts2")
    lk.os("ts2")
    lk.os("sds")
    st = lk.stream
    seq = Seq(20)
    g3_dl_traffic(st, seq)
    st.tlp(Tlp("MWr32", seq(), length_dw=12, rng_seed=271))
    lk.data()
    lk.os("skp", per_lane=lambda l: {"n_aa": 8} if l == 2 else None)
    st.dllp(Dllp("updatefc_np", vc=0, hdr=4, data=40))
    st.tlp(Tlp("MRd32", seq(), length_dw=1, rng_seed=272))
    lk.data()
    lk.os("eios")
    # Logical lane 3 (physical lane 0) one edge late: offsets 0,0,0,2.
    return G3Build(lk, G3.Plan(skew={3: 1}, dv_every=8), pre_ml=pre, order=order)


# ── both directions of one link in one VCD (SPEC §14) ───────────────────────
#
# A TLP reader binds a link's two Data Link Layer decoders, one per direction
# (`tlp` and `peer`), from one waveform. The fixture is two transmitters on one
# pclk: <stem>.bindings.json binds the TX direction (TxData/TxDataK), and
# <stem>.rx.bindings.json the RX direction (RxData/RxDataK), each with its own
# .expected.json computed from its own units, as for every DLL fixture.

@dataclass
class TwoDirFixture:
    name: str
    proves: str
    decoder: str
    lanes: int
    build: object       # fn(tx: Stream, rx: Stream)
    clk: Clocking
    params: dict = field(default_factory=dict)


TWO_DIR_SIDES = (("", VcdNames(scope=("tb",), data="TxData", datak="TxDataK")),
                 ("rx", VcdNames(scope=("tb",), data="RxData", datak="RxDataK")))


def two_dirs(name: str, proves: str, lanes: int, clk: Clocking, params: dict | None = None):
    def wrap(fn):
        FIXTURES.append(TwoDirFixture(name, proves, f"ferrite.pcie_dll_w{8 * lanes}", lanes, fn, clk,
                                      params or {}))
        return fn
    return wrap


# TX sends requests and RX answers. The first TLP of each direction starts and
# ends at the same time (a reader's two inputs tie: the lower input goes
# first); then a nullified TLP, a replay and a CplD whose LCRC is wrong.
@two_dirs("dll_link_two_dirs_w16_10ps",
          "a link's TX and RX in one VCD; tied first TLPs, nullified, replay and LCRC-error records",
          2, Clocking((10, "ps"), period=800), params={"scrambling": "off"})
def _(tx: Stream, rx: Stream) -> None:
    for st in (tx, rx):
        st.skp()
    tx.tlp(Tlp("MRd32", 0, length_dw=1, rng_seed=401))
    rx.tlp(Tlp("MRd32", 0, length_dw=1, rng_seed=501))          # same length: tied with TX's
    tx.tlp(Tlp("MWr32", 1, length_dw=2, rng_seed=402))
    rx.dllp(Dllp("ack", seq=0))
    rx.tlp(Tlp("CplD", 1, length_dw=1, rng_seed=502))
    tx.tlp(Tlp("MRd64", 2, length_dw=4, rng_seed=403))
    tx.dllp(Dllp("ack", seq=1))
    rx.tlp(Tlp("CplD", 2, length_dw=4, rng_seed=503), lcrc="bad")  # TX drops it
    tx.tlp(Tlp("MWr32", 3, rng_seed=404), lcrc="invert", end=EDB)   # nullified
    tx.tlp(Tlp("MWr32", 3, rng_seed=405))
    rx.dllp(Dllp("nak", seq=1))
    rx.tlp(Tlp("CplD", 2, length_dw=4, rng_seed=503))               # resent after the Nak
    tx.tlp(Tlp("MWr32", 3, rng_seed=405))                           # replay of seq 3
    rx.dllp(Dllp("ack", seq=3))
    tx.dllp(Dllp("ack", seq=2))


def merge_two_dirs(fx: TwoDirFixture, traces: list) -> str:
    """One VCD from the two sides' traces: pclk once, then each side's data
    and datak, written from the traces' own change lists."""
    sigs = [("pclk", traces[0], "pclk", 1)]
    for (_, names), tr in zip(TWO_DIR_SIDES, traces):
        sigs.append((names.data, tr, "data", 8 * fx.lanes))
        sigs.append((names.datak, tr, "datak", fx.lanes))
    ids = {nm: chr(33 + i) for i, (nm, _, _, _) in enumerate(sigs)}
    events: dict[int, list[str]] = {}
    for nm, tr, logical, w in sigs:
        for t, v in tr.changes[logical]:
            events.setdefault(t, []).append(f"{v}{ids[nm]}\n" if w == 1 else f"b{v} {ids[nm]}\n")
    out = ["$version wavecrux-decoders decoders/pcie/tools/generate_fixtures.py $end\n",
           f"$timescale {fx.clk.timescale[0]}{fx.clk.timescale[1]} $end\n", "$scope module tb $end\n"]
    for nm, _, logical, w in sigs:
        rng = f" [{w - 1}:0]" if w > 1 else ""
        out.append(f"$var {'wire' if logical == 'pclk' else 'reg'} {w} {ids[nm]} {nm}{rng} $end\n")
    out += ["$upscope $end\n", "$enddefinitions $end\n"]
    for t in sorted(events):
        out.append(f"#{t}\n")
        if t == 0:
            out += ["$dumpvars\n"] + events[t] + ["$end\n"]
        else:
            out += events[t]
    out.append(f"#{traces[0].end_time}\n")
    return "".join(out)


def make_two_dirs(fx: TwoDirFixture) -> dict[str, str]:
    sides = [Stream(fx.lanes), Stream(fx.lanes)]
    fx.build(*sides)
    total = max(st.pos() for st in sides)
    for st in sides:
        if st.pos() < total:
            st.idle(total - st.pos())   # equal lengths: one clock for both
        st.pad_idle()
        st.finish()
    edges = [L.build_edges(st) for st in sides]
    assert len(edges[0]) == len(edges[1]), (fx.name, len(edges[0]), len(edges[1]))
    traces = [L.write_vcd(e, fx.lanes, fx.clk, names) for e, (_, names) in zip(edges, TWO_DIR_SIDES)]
    assert traces[0].changes["pclk"] == traces[1].changes["pclk"], fx.name
    assert traces[0].end_time == traces[1].end_time, fx.name
    fpt = L.fs_per_tick(*fx.clk.timescale)
    files = {f"{fx.name}.vcd": merge_two_dirs(fx, traces)}
    bound = ["pclk", "data", "datak"]
    for (suffix, _), st, es, tr in zip(TWO_DIR_SIDES, sides, edges, traces):
        # The host model must see exactly the words this side's encoder laid out.
        seen = L.host_edges(tr, bound, fx.clk.sample_point)
        assert len(seen) == len(es), (fx.name, suffix, len(seen), len(es))
        for k, (t, vals) in enumerate(seen):
            assert t == es[k].t, (fx.name, suffix, k)
            assert vals["data"] == L._bits(es[k].data, 8 * fx.lanes), (fx.name, suffix, k)
            assert vals["datak"] == L._bits(es[k].datak, fx.lanes), (fx.name, suffix, k)
        stem = fx.name + (f".{suffix}" if suffix else "")
        txs = L.expected(st, es, fx.decoder, fx.params, rxstatus_bound=False)
        files[f"{stem}.bindings.json"] = L.bindings_json(fx.decoder, {s: tr.paths[s] for s in bound},
                                                         fx.params)
        files[f"{stem}.expected.json"] = L.canonical(txs, fpt)
    return files


def g3_link_side(dsp: bool) -> G3Build:
    """One transmitter of a two-sided x1 link (the Downstream Port when `dsp`,
    else the Upstream Port), both laid out block for block alike so the two
    traces share one time base: InitFC and a Recovery with speed_change at
    2.5 GT/s (Data Rate Identifier 0x8E), Recovery.Speed into 8.0 GT/s,
    equalization (the Downstream Port in Phases 1 to 3, the Upstream Port in
    Phase 0 then 1 to 3, by the TS1 EC field; protocol-notes §10.8), TS2, SDS,
    a TLP from the Downstream Port and the Upstream Port's Ack, SKPs, then a
    Recovery that asks for a change down (0x86: 2.5 and 5.0 GT/s and
    speed_change) and Recovery.RcvrLock back at 2.5 GT/s. The Downstream
    Port's first Link-numbered TS1 comes two symbols before the Upstream
    Port's, so it proposed the Link number."""
    pre = Stream(2, scrambled=True)
    pre.skp()                    # a COM first: the descrambler locks on it (SPEC §5.2)
    pre.idle(4 if dsp else 6)
    for d in (Dllp("initfc1_p", vc=0, hdr=32, data=1008), Dllp("initfc1_np", vc=0, hdr=32, data=1),
              Dllp("initfc1_cpl", vc=0, hdr=0, data=0), Dllp("initfc2_p", vc=0, hdr=32, data=1008),
              Dllp("initfc2_np", vc=0, hdr=32, data=1), Dllp("initfc2_cpl", vc=0, hdr=0, data=0)):
        pre.dllp(d)
    pre.idle(8)
    pre.ts("ts1", link=0, lane=0, n_fts=128, rate=0x8E, count=4)
    pre.ts("ts2", link=0, lane=0, n_fts=128, rate=0x8E, count=4)
    pre.idle(16 if dsp else 14)
    pre.eios()
    lk = G3.G3Link(1)
    lk.os("eieos")
    if dsp:
        for _ in range(4):
            lk.os("ts1", ec=1, preset=7, c7=24, c8=8)        # Phase 1: FS 24, LF 8
    else:
        for _ in range(3):
            lk.os("ts1", ec=0, preset=4)                     # Phase 0
        lk.os("ts1", ec=1, preset=7, c7=24, c8=8)
    for _ in range(2):
        lk.os("ts1", ec=2, preset=5, use_preset=True)       # Phase 2
    for _ in range(2):
        lk.os("ts1", ec=3, c7=3, c8=17, post=4)             # Phase 3
    for _ in range(2):
        lk.os("ts1", ec=0, preset=4)                         # Recovery.RcvrLock
    for _ in range(4):
        lk.os("ts2")
    lk.os("sds")
    st = lk.stream
    if dsp:
        st.idl(4)
        st.tlp(Tlp("MWr32", 0, length_dw=1, rng_seed=301))
        st.idl(16)
    else:
        st.idl(36)
        st.dllp(Dllp("ack", seq=0))
    lk.data()                                                # 3 data blocks each
    lk.os("skp")
    if dsp:
        st.idl(10)
        st.dllp(Dllp("updatefc_np", vc=0, hdr=32, data=1))
    else:
        st.idl(18)
    lk.data()                                                # 2 data blocks each
    lk.os("skp")
    for _ in range(2):
        lk.os("ts1", ec=0, preset=4, rate=0x86)
    for _ in range(2):
        lk.os("ts2", rate=0x86)
    lk.os("eios")
    post = Stream(2, scrambled=True)
    post.ts("ts1", link=0, lane=0, n_fts=128, rate=0x06, count=2)
    return G3Build(lk, G3.Plan(dv_every=8), pre=pre, post=post)


for _side in ("dsp", "usp"):
    for _kind in ("pipe", "dll"):
        gen3(f"{_kind}_gen3_link_x1_{_side}_w16_1ps",
             f"Two-sided x1 link, the {'Downstream' if _side == 'dsp' else 'Upstream'} Port's line ({_kind} "
             "decoder): 2.5 GT/s InitFC and Recovery, Recovery.Speed into 8.0 GT/s, equalization phases, a TLP "
             "and its Ack, SKPs, a speed change back to 2.5 GT/s (the PCIe link analysis's 8.0 GT/s inputs)",
             _kind, 2, 1, Clocking((1, "ps"), period=2000),
             params={"scrambling": "on"})(lambda fx, _d=(_side == "dsp"): g3_link_side(_d))


def make(fx: Fixture) -> dict[str, str]:
    if isinstance(fx, G3Fixture):
        return make_gen3(fx)
    if isinstance(fx, TwoDirFixture):
        return make_two_dirs(fx)
    return make_8b10b(fx)


# ── generation ───────────────────────────────────────────────────────────────

def make_serial(fx: SerialFixture) -> dict[str, str]:
    st = L.SerialStream(scrambled=fx.scrambled)
    fx.build(st)
    st.finish()
    fpt = L.fs_per_tick(*fx.timescale)
    line = L.transmit(st, fpt)
    invert = fx.params.get("invert", False)
    text, path = L.write_serial_vcd(line, fx.timescale, invert, fx.names)
    # The host model must see exactly the changes the transmitter laid out.
    samples = L.host_line_samples(text, fpt)
    dedup = [s for k, s in enumerate(samples) if k == 0 or s[1] != samples[k - 1][1]]
    vcd_v = [(t, L._flip(v) if invert and v in "01" else v) for t, v in line.changes]
    assert dedup == vcd_v, f"{fx.name}: host samples differ from the transmitted changes"
    txs = L.expected_serial(st, line, samples, fx.decoder, fx.params)
    return {f"{fx.name}.vcd": text,
            f"{fx.name}.bindings.json": L.bindings_json(fx.decoder, {"line": path}, fx.params),
            f"{fx.name}.expected.json": L.canonical(txs, fpt)}


def make_8b10b(fx: Fixture) -> dict[str, str]:
    if isinstance(fx, SerialFixture):
        return make_serial(fx)
    if isinstance(fx, LinkFixture):
        return make_link(fx)
    if isinstance(fx, RuleLinkFixture):
        return make_rule_link(fx)
    if isinstance(fx, MlLinkFixture):
        return make_ml_link(fx)
    if isinstance(fx, MlFixture):
        return make_ml(fx)
    st = Stream(fx.lanes, scrambled=fx.scrambled)
    fx.build(st)
    st.finish()
    edges = L.build_edges(st)
    tr = L.write_vcd(edges, fx.lanes, fx.clk, fx.names)
    bound = ["pclk", "data", "datak"] + [s for s in ("rxvalid", "txelecidle", "rxstatus")
                                         if getattr(fx.names, s)]
    for e in edges:
        if e.kind == "gate":
            sig = "rxvalid" if e.rxvalid == 0 else "txelecidle"
            assert sig in bound, f"{fx.name}: gating by unbound {sig}"
    # The host model must see exactly the words the encoder laid out.
    seen = L.host_edges(tr, bound, fx.clk.sample_point)
    assert len(seen) == len(edges), (fx.name, len(seen), len(edges))
    for k, (t, vals) in enumerate(seen):
        e = edges[k]
        assert t == e.t, (fx.name, k, t, e.t)
        want = {"data": L._bits(e.data, 8 * fx.lanes), "datak": L._bits(e.datak, fx.lanes),
                "rxvalid": L._bits(e.rxvalid, 1), "txelecidle": L._bits(e.txelecidle, 1),
                "rxstatus": L._bits(e.rxstatus, 3)}
        for s in bound[1:]:
            assert vals.get(s) == want[s], (fx.name, k, s, vals.get(s), want[s])
    txs = L.expected(st, edges, fx.decoder, fx.params, rxstatus_bound="rxstatus" in bound)
    paths = {s: tr.paths[s] for s in bound}
    fpt = L.fs_per_tick(*fx.clk.timescale)
    return {f"{fx.name}.vcd": tr.text,
            f"{fx.name}.bindings.json": L.bindings_json(fx.decoder, paths, fx.params),
            f"{fx.name}.expected.json": L.canonical(txs, fpt)}


def generate(out_dir: str, quiet: bool = False) -> dict[str, str]:
    os.makedirs(out_dir, exist_ok=True)
    names = set()
    files: dict[str, str] = {}
    for fx in FIXTURES:
        assert fx.name not in names, fx.name
        names.add(fx.name)
        try:
            made = make(fx)
        except AssertionError as e:
            raise SystemExit(f"{fx.name}: construction check failed: {e!r}") from e
        for fname, text in made.items():
            files[fname] = text
            with open(os.path.join(out_dir, fname), "w", encoding="utf-8", newline="\n") as f:
                f.write(text)
    return files


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--check", action="store_true", help="regenerate into a temp dir; fail if anything would change")
    ap.add_argument("--list", action="store_true", help="list the fixtures and what each proves")
    ap.add_argument("--out", default=GENERATED, help="output directory (default: fixtures/generated)")
    args = ap.parse_args()
    print(f"protocol self-check: {len(L.self_check())} known answers OK")
    print(f"Gen3 self-check: {len(G3.run_self_check())} known answers OK")
    if args.list:
        for fx in FIXTURES:
            print(f"{fx.name:42s} {fx.decoder:22s} {fx.proves}")
        return 0
    if args.check:
        with tempfile.TemporaryDirectory() as tmp:
            files = generate(tmp)
            bad = []
            for fname, text in sorted(files.items()):
                p = os.path.join(GENERATED, fname)
                try:
                    with open(p, encoding="utf-8", newline="") as f:
                        if f.read() != text:
                            bad.append(f"changed: {fname}")
                except FileNotFoundError:
                    bad.append(f"missing: {fname}")
            if os.path.isdir(GENERATED):
                for fname in sorted(os.listdir(GENERATED)):
                    # <stem>.records.json (SPEC §14) are generate_records.py's, checked below.
                    if fname not in files and not fname.endswith(".records.json"):
                        bad.append(f"stale (not generated any more): {fname}")
        import capture_check  # noqa: E402  (captured fixture: expected vs the reference decoder)
        bad += capture_check.check()
        import generate_records  # noqa: E402  (SPEC §14: expected records vs the reference decoder)
        bad += generate_records.run(check=True, quiet=True)
        if bad:
            print("fixtures are out of date:\n  " + "\n  ".join(bad))
            return 1
        print(f"--check: {len(files)} generated files and the captured fixtures are up to date")
        return 0
    files = generate(args.out)
    print(f"wrote {len(files)} files ({len(FIXTURES)} fixtures) to {args.out}")
    if os.path.abspath(args.out) == os.path.abspath(GENERATED):
        import generate_records  # noqa: E402  (SPEC §14: the records follow the fixtures)
        return 1 if generate_records.run(check=False, quiet=False) else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
