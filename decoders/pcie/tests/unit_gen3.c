// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// The 8.0 GT/s decoder (SPEC.md §13) against hand-built PIPE 128b/130b
// traffic. Expected values come from docs/protocol-notes.md §10 (the Gen3
// scrambler keys, the STP token known answers, the EDS identity) and from
// hand derivations in the comments, never from the decoder's own output.
// The ordered set and token tests run with scrambling = off (SPEC §13.4: a
// test bench that drives 128b/130b unscrambled), except the TS1 test, which
// scrambles with the protocol-notes key table.

#include <stdint.h>
#include <string.h>

#include "pcie_gen3.h"
#include "pcie_test_util.h"
#include "wcx/test.h"

// ── known answers (protocol-notes.md §10.3, §10.6) ─────────────────────────

WCX_TEST(frame_crc_known_answers) {
    // The EDS token is an STP token of Length 1, seq 0: 1F 80 90 00, so
    // Length 1 has Frame CRC 1001b (byte 2's high nibble 9).
    WCX_CHECK_EQ_U64(pcie_g3_fcrc(1), 0x9u);
    // protocol-notes §10.6 STP known answers: byte 2's high nibble.
    WCX_CHECK_EQ_U64(pcie_g3_fcrc(5), 0x6u);    // 5F 00 60 00
    WCX_CHECK_EQ_U64(pcie_g3_fcrc(6), 0x2u);    // 6F 80 20 05
    WCX_CHECK_EQ_U64(pcie_g3_fcrc(7), 0xBu);    // 7F 00 B1 23
    WCX_CHECK_EQ_U64(pcie_g3_fcrc(8), 0xEu);    // 8F 00 EF FF
    WCX_CHECK_EQ_U64(pcie_g3_fcrc(1031), 0x8u); // 7F C0 80 07
    WCX_CHECK_EQ_U64(pcie_g3_fcrc(2047), 0xFu); // FF FF FA BC
    // The XOR-set form of protocol-notes §10.6 agrees for every Length.
    static const uint16_t k_sets[4] = {0x4D7u, 0x6BCu, 0x35Eu, 0x1AFu};
    unsigned bad = 0;
    for (unsigned len = 0; len < 2048u; len++) {
        unsigned want = 0;
        for (unsigned b = 0; b < 4u; b++) {
            unsigned v = len & k_sets[b];
            unsigned p = 0;
            while (v != 0) {
                p ^= v & 1u;
                v >>= 1u;
            }
            want |= p << b;
        }
        bad += pcie_g3_fcrc(len) != want ? 1u : 0u;
    }
    WCX_CHECK_EQ_U64(bad, 0);
}

// protocol-notes.md §10.3: the first 16 keys of lane 0 from its seed (the
// key table is checked in full by unit_scrambler.c).
static const uint8_t k_keys0[16] = {0x6C, 0xBD, 0x94, 0x98, 0x53, 0xC6, 0xD8, 0xCE,
                                    0x50, 0x6A, 0x75, 0xC1, 0x04, 0x4F, 0xC3, 0x07};

// ── a PIPE 3.x driver: pclk, data, datak, then the bound optional signals
// in manifest order (SPEC §2, §12.1, §13.1) ─────────────────────────────────

typedef struct g3_cfg {
    unsigned n;     // bytes per edge
    unsigned lanes; // lanes bound (data, datak, then data1/datak1)
    bool rate;
    bool startblock;
    bool syncheader;
    bool datavalid;
    bool startblock1; // lane 1's own startblock
    bool syncheader1; // lane 1's own syncheader
} g3_cfg;

typedef struct g3_word {
    uint64_t data[2];
    uint64_t data_x[2];
    unsigned rate;
    bool rate_x;
    bool sb[2];
    bool sb_x;
    unsigned sh;
    unsigned sh1;
    bool dv;
    bool dv_x;
} g3_word;

typedef struct g3_drv {
    WcDecoderDef def;
    WcDecoderHandle h;
    g3_cfg cfg;
    uint64_t t;
    uint64_t period;
    txlog log;
    uint8_t buf[64];
} g3_drv;

static WcSample g3_pack(g3_drv *d, uint64_t ts, bool pclk, const g3_word *w) {
    memset(d->buf, 0, sizeof d->buf);
    uint32_t bit = 0;
    const g3_cfg *c = &d->cfg;
    abi_put(d->buf, &bit, pclk ? 1u : 0u, 0, 1);
    abi_put(d->buf, &bit, w->data[0], w->data_x[0], 8u * c->n);
    abi_put(d->buf, &bit, 0, 0, c->n);
    if (c->lanes > 1u) {
        abi_put(d->buf, &bit, w->data[1], w->data_x[1], 8u * c->n);
        abi_put(d->buf, &bit, 0, 0, c->n);
    }
    if (c->rate) {
        abi_put(d->buf, &bit, w->rate, w->rate_x ? 3u : 0u, 2);
    }
    if (c->startblock) {
        abi_put(d->buf, &bit, w->sb[0] ? 1u : 0u, w->sb_x ? 1u : 0u, 1);
    }
    if (c->syncheader) {
        abi_put(d->buf, &bit, w->sh, 0, 2);
    }
    if (c->datavalid) {
        abi_put(d->buf, &bit, w->dv ? 1u : 0u, w->dv_x ? 1u : 0u, 1);
    }
    if (c->startblock1) {
        abi_put(d->buf, &bit, w->sb[1] ? 1u : 0u, 0, 1);
    }
    if (c->syncheader1) {
        abi_put(d->buf, &bit, w->sh1, 0, 2);
    }
    WcSample s;
    memset(&s, 0, sizeof s);
    s.timestamp_fs = ts;
    s.bits_ptr = d->buf;
    s.bit_width = bit;
    return s;
}

static bool g3_open(g3_drv *d, wcx_test *t, const char *id, const g3_cfg *cfg, const char *params) {
    memset(d, 0, sizeof *d);
    d->def = abi_find(t, id);
    d->cfg = *cfg;
    d->t = 1000000;
    d->period = 1000000;
    char json[768] = {0};
    WCX_IGNORE(wcx_str_format(
        json, sizeof json,
        "{\"signal_bindings\":{\"pclk\":\"c\",\"data\":\"d\",\"datak\":\"k\"%s%s%s%s%s%s%s},"
        "\"parameters\":%s}",
        cfg->lanes > 1u ? ",\"data1\":\"d1\",\"datak1\":\"k1\"" : "",
        cfg->rate ? ",\"rate\":\"r\"" : "", cfg->startblock ? ",\"startblock\":\"s\"" : "",
        cfg->syncheader ? ",\"syncheader\":\"h\"" : "",
        cfg->datavalid ? ",\"datavalid\":\"v\"" : "",
        cfg->startblock1 ? ",\"startblock1\":\"s1\"" : "",
        cfg->syncheader1 ? ",\"syncheader1\":\"h1\"" : "", params != NULL ? params : "{}"));
    if (d->def.create == NULL) {
        return false;
    }
    d->h = d->def.create(json);
    return d->h != NULL;
}

static void g3_edge(g3_drv *d, const g3_word *w) {
    WcSample s = g3_pack(d, d->t - d->period / 2u, false, w);
    (void)abi_call(&d->def, d->h, &s, &d->log);
    s = g3_pack(d, d->t, true, w);
    (void)abi_call(&d->def, d->h, &s, &d->log);
    d->t += d->period;
}

// One block of `n` symbols on lane 0 (and the same on lane 1 when two lanes
// are bound), `per` symbols per edge, startblock on the first edge.
static void g3_block(g3_drv *d, unsigned sh, const uint8_t *sym, unsigned n) {
    const unsigned per = d->cfg.n;
    for (unsigned i = 0; i < n; i += per) {
        g3_word w;
        memset(&w, 0, sizeof w);
        w.dv = true;
        w.rate = 2;
        w.sb[0] = w.sb[1] = i == 0;
        w.sh = sh;
        w.sh1 = sh;
        for (unsigned j = 0; j < per && i + j < n; j++) {
            w.data[0] |= (uint64_t)sym[i + j] << (8u * j);
        }
        w.data[1] = w.data[0];
        g3_edge(d, &w);
    }
}

static void g3_close(g3_drv *d) {
    if (d->h != NULL) {
        d->def.destroy(d->h);
        d->h = NULL;
    }
    txlog_free(&d->log);
}

static const uint8_t k_eieos[16] = {0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF,
                                    0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF};
static const uint8_t k_sds[16] = {0xE1, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
                                  0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55};
static const uint8_t k_eios[16] = {0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
                                   0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66};

static const g3_cfg k_x1 = {1, 1, false, true, true, false, false, false};

WCX_TEST(ts1_equalization_fields_scrambled) {
    // After an EIEOS the lane 0 LFSR is at its seed, so the TS1 that
    // follows is scrambled by the first 16 keys of the table above: symbol 0
    // and (here, no DC balance) nothing else bypasses; symbols 14-15 are
    // scrambled too and not read.
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &k_x1, "{\"line_rate\":\"gen3\"}"));
    g3_block(&d, 1, k_eieos, 16);
    // TS1: Link 0, Lane 0, N_FTS 128, rate 0x0E, control 0; symbol 6 = EC 1,
    // preset 7 (0x39); FS 24 (0x18), LF 8; symbol 9 = post 0, reject 0,
    // parity = XOR of all bits of 0x39, 0x18, 0x08, 0x00 = 4+2+1 ones = 1.
    uint8_t plain[16] = {0x1E, 0x00, 0x00, 0x80, 0x0E, 0x00, 0x39, 0x18,
                         0x08, 0x80, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A};
    uint8_t wire[16];
    for (unsigned i = 0; i < 16u; i++) {
        wire[i] = i == 0 ? plain[0] : (uint8_t)(plain[i] ^ k_keys0[i]);
    }
    g3_block(&d, 1, wire, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    const size_t i = txlog_find(&d.log, "TS1");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK_STR_EQ(d.log.items[i].label, "TS1 link=0 lane=0 n_fts=128 gen3 EC=1");
    WCX_CHECK(strstr(d.log.items[i].fields, "\"ec\":1,\"reset_eieos_interval\":false,"
                                            "\"tx_preset\":7,\"use_preset\":false,\"fs\":24,"
                                            "\"lf\":8,\"post_cursor\":0,\"reject_coefficients\":"
                                            "false,\"parity_ok\":true") != NULL);
    WCX_CHECK(txlog_find(&d.log, "EIEOS") != SIZE_MAX);
    g3_close(&d);
}

// ── the data stream, unscrambled (SPEC §13.4 scrambling = off) ─────────────

#define OFF_GEN3 "{\"line_rate\":\"gen3\",\"scrambling\":\"off\"}"

// Lays `bytes` (n of them) into data blocks of 16, padded with IDL; with
// `eds` the last four symbols of the last block are EDS.
static void g3_data(g3_drv *d, const uint8_t *bytes, unsigned n, bool eds) {
    uint8_t blk[16];
    unsigned at = 0;
    for (;;) {
        memset(blk, 0, sizeof blk);
        unsigned k = 0;
        while (k < 16u && at < n) {
            blk[k++] = bytes[at++];
        }
        const bool last = at >= n && (!eds || k <= 12u);
        if (last && eds) {
            blk[12] = 0x1F;
            blk[13] = 0x80;
            blk[14] = 0x90;
            blk[15] = 0x00;
        }
        g3_block(d, 2, blk, 16);
        if (last) {
            return;
        }
    }
}

// protocol-notes.md §6 and §7 known answers: the DLLP Ack seq=0 (00 00 00 00,
// CRC B3 62) and a 3-DW MRd32 with sequence number 0, whose LCRC over
// 0000 00000001 0100000F 00001000 is 9A E8 F8 C2. At 8.0 GT/s the TLP is
// framed by STP(Length 5, seq 0) = 5F 00 60 00 (§10.6) and the LCRC covers
// the sequence number with its 4 zero bits, so the same bytes must check.
static const uint8_t k_traffic[] = {
    0x00,                                                                   // IDL
    0xF0, 0xAC, 0x00, 0x00, 0x00, 0x00, 0xB3, 0x62,                         // SDP + Ack 0
    0x5F, 0x00, 0x60, 0x00,                                                 // STP
    0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x0F, 0x00, 0x00, 0x10, 0x00, // MRd32
    0x9A, 0xE8, 0xF8, 0xC2,                                                 // LCRC
};

WCX_TEST(packets_decode_through_the_dll_rules) {
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_dll_w8", &k_x1, OFF_GEN3));
    g3_block(&d, 1, k_eieos, 16);
    g3_block(&d, 1, k_sds, 16);
    g3_data(&d, k_traffic, sizeof k_traffic, true);
    g3_block(&d, 1, k_eios, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    WCX_CHECK(txlog_find(&d.log, "Ack seq=0") != SIZE_MAX);
    const size_t i = txlog_find(&d.log, "TLP seq=0 MRd32 len=1");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK(!d.log.items[i].is_error);
    WCX_CHECK_STR_EQ(d.log.items[i].label, "TLP seq=0 MRd32 len=1");
    for (size_t k = 0; k < d.log.n; k++) {
        WCX_CHECK(!d.log.items[k].is_error);
    }
    g3_close(&d);
}

WCX_TEST(pipe_frames_end_by_length) {
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &k_x1, OFF_GEN3));
    g3_block(&d, 1, k_eieos, 16);
    g3_block(&d, 1, k_sds, 16);
    g3_data(&d, k_traffic, sizeof k_traffic, true);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    const size_t i = txlog_find(&d.log, "TLP frame");
    WCX_REQUIRE(i != SIZE_MAX);
    // Body = 2 sequence bytes + 12 TLP bytes + 4 LCRC = 4 * 5 - 2 = 18.
    WCX_CHECK_STR_EQ(d.log.items[i].label, "TLP frame seq=0 (18 symbols)");
    WCX_CHECK(strstr(d.log.items[i].fields, "\"end\":\"length\"") != NULL);
    WCX_CHECK(txlog_find(&d.log, "DLLP frame (6 symbols)") != SIZE_MAX);
    WCX_CHECK(txlog_find(&d.log, "SDS") != SIZE_MAX);
    g3_close(&d);
}

// One data block after SDS holding `bytes`, then EIOS; returns the label of
// the first framing error.
static void expect_framing(wcx_test *t, const uint8_t *bytes, unsigned n, bool eds,
                           const char *label) {
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &k_x1, OFF_GEN3));
    g3_block(&d, 1, k_eieos, 16);
    g3_block(&d, 1, k_sds, 16);
    g3_data(&d, bytes, n, eds);
    g3_block(&d, 1, k_eios, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    const size_t i = txlog_find(&d.log, "Framing error");
    if (i == SIZE_MAX) {
        WCX_FAIL("no framing error, expected \"%s\"", label);
    } else {
        WCX_CHECK_STR_EQ(d.log.items[i].label, label);
        WCX_CHECK(d.log.items[i].is_error);
    }
    g3_close(&d);
}

WCX_TEST(framing_errors_at_tokens) {
    static const uint8_t token[] = {0x00, 0x12};
    expect_framing(t, token, sizeof token, true, "Framing error: 0x12 is not a framing token");
    static const uint8_t sdp[] = {0xF0, 0x13};
    expect_framing(t, sdp, sizeof sdp, true, "Framing error: SDP second symbol 0x13");
    // Length 5 has Frame CRC 6 (5F 00 60 00); 5 in its place fails.
    static const uint8_t crc[] = {0x5F, 0x00, 0x50, 0x00};
    expect_framing(t, crc, sizeof crc, true, "Framing error: STP frame CRC or parity");
    // Length 5 with the parity bit flipped (5F 80 60 00) fails too.
    static const uint8_t par[] = {0x5F, 0x80, 0x60, 0x00};
    expect_framing(t, par, sizeof par, true, "Framing error: STP frame CRC or parity");
    // Length 3 (L1 = L0 = 1): FCRC[0] = L1^L0 = 0, FCRC[1] = 0, FCRC[2] = L1 =
    // 1, FCRC[3] = L1^L0 = 0, so 0100b; parity = 0 (two ones) ^ 1 = 1:
    // 3F 80 40 00. A valid token, too short for a TLP.
    static const uint8_t len3[] = {0x3F, 0x80, 0x40, 0x00};
    expect_framing(t, len3, sizeof len3, true, "Framing error: STP length 3 DW");
    static const uint8_t edb[] = {0x00, 0xC0, 0xC0, 0xC0, 0xC0};
    expect_framing(t, edb, sizeof edb, true, "Framing error: EDB not after a TLP");
    uint8_t bad_edb[sizeof k_traffic + 2u];
    memcpy(bad_edb, k_traffic, sizeof k_traffic);
    bad_edb[sizeof k_traffic] = 0xC0;
    bad_edb[sizeof k_traffic + 1u] = 0x33;
    expect_framing(t, bad_edb, sizeof bad_edb, true, "Framing error: malformed EDB");
    static const uint8_t eds[] = {0x00, 0x1F, 0x80, 0x90, 0x00};
    expect_framing(t, eds, sizeof eds, false, "Framing error: EDS not at the end of a block");
    // No EDS before the EIOS.
    static const uint8_t idle[] = {0x00};
    expect_framing(t, idle, sizeof idle, false, "Framing error: ordered set block without EDS");
}

WCX_TEST(nullified_tlp_and_truncation) {
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_dll_w8", &k_x1, OFF_GEN3));
    g3_block(&d, 1, k_eieos, 16);
    g3_block(&d, 1, k_sds, 16);
    // The MRd32 with its LCRC inverted (65 17 07 3D, protocol-notes §7) and
    // EDB: a nullified TLP. Then an STP and 9 more symbols, cut by an EIOS
    // with no EDS: truncated with 2 + 9 body symbols.
    uint8_t s[64];
    memset(s, 0, sizeof s);
    memcpy(s, k_traffic + 9, sizeof k_traffic - 9u);
    static const uint8_t inv[4] = {0x65, 0x17, 0x07, 0x3D};
    memcpy(s + sizeof k_traffic - 9u - 4u, inv, 4);
    unsigned n = sizeof k_traffic - 9u;
    for (unsigned k = 0; k < 4u; k++) {
        s[n++] = 0xC0;
    }
    static const uint8_t cut[13] = {0x6F, 0x80, 0x20, 0x05, 0x40, 0x00, 0x00,
                                    0x01, 0x01, 0x00, 0x00, 0x0F, 0x00}; // STP(6, 5) + 9
    // Place the cut TLP so that it ends exactly at the end of a block.
    while ((n + 13u) % 16u != 0) {
        s[n++] = 0x00;
    }
    memcpy(s + n, cut, sizeof cut);
    n += 13u;
    g3_data(&d, s, n, false);
    g3_block(&d, 1, k_eios, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    WCX_CHECK(txlog_find(&d.log, "Nullified TLP seq=0 MRd32") != SIZE_MAX);
    const size_t i = txlog_find(&d.log, "Packet truncated by framing error");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK(strstr(d.log.items[i].fields, "\"symbols\":11") != NULL);
    WCX_CHECK(strstr(d.log.items[i].fields, "before the length its token gives") != NULL);
    WCX_CHECK(txlog_find(&d.log, "Framing error: ordered set block without EDS") != SIZE_MAX);
    g3_close(&d);
}

WCX_TEST(data_after_eds_and_no_stream) {
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &k_x1, OFF_GEN3));
    g3_block(&d, 1, k_eieos, 16);
    static const uint8_t z[16] = {0};
    g3_block(&d, 2, z, 16); // no SDS yet: not decoded
    g3_block(&d, 2, z, 16);
    g3_block(&d, 1, k_sds, 16);
    g3_data(&d, z, 1, true);
    g3_block(&d, 2, z, 16); // right after EDS
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    const size_t i = txlog_find(&d.log, "Data not decoded (no data stream)");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK(strstr(d.log.items[i].fields, "\"blocks\":2") != NULL);
    WCX_CHECK(txlog_find(&d.log, "Framing error: data block after EDS") != SIZE_MAX);
    g3_close(&d);
}

// ── blocks (SPEC §13.3) ────────────────────────────────────────────────────

static const g3_cfg k_x1_dv = {1, 1, false, true, true, true, false, false};

WCX_TEST(block_faults) {
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &k_x1_dv, OFF_GEN3));
    g3_word w;
    memset(&w, 0, sizeof w);
    w.data[0] = 0x77; // before any block: discarded silently
    w.dv = true;
    g3_edge(&d, &w);
    g3_block(&d, 1, k_eieos, 16);
    for (unsigned i = 0; i < 3u; i++) {
        g3_edge(&d, &w); // after a block, no startblock: symbols outside a block
    }
    w.dv = false; // a datavalid gap is neither symbols nor a gap
    g3_edge(&d, &w);
    w.dv = true;
    w.sb[0] = true;
    w.sh = 1;
    w.data[0] = 0x66;
    g3_edge(&d, &w); // a block of 2 symbols, cut by the next startblock
    w.sb[0] = false;
    g3_edge(&d, &w);
    // 21 SKP symbols and no 0xE1: an unknown ordered set (of 21).
    uint8_t skp[21];
    memset(skp, 0xAA, sizeof skp);
    g3_block(&d, 1, skp, 21);
    // 0xAA then a symbol neither 0xAA nor 0xE1: unknown, 16 symbols.
    uint8_t odd[16];
    memset(odd, 0xAA, sizeof odd);
    odd[3] = 0x12;
    g3_block(&d, 1, odd, 16);
    // A sync header of 11.
    static const uint8_t z[16] = {0};
    g3_block(&d, 3, z, 16);
    // X on startblock: an unknown gap, reported as X/Z on data.
    memset(&w, 0, sizeof w);
    w.dv = true;
    w.sb_x = true;
    g3_edge(&d, &w);
    g3_block(&d, 1, k_eios, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    size_t i = txlog_find(&d.log, "Symbols outside a block");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK_STR_EQ(d.log.items[i].label, "Symbols outside a block (3 symbols)");
    i = txlog_find(&d.log, "Block cut short");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK_STR_EQ(d.log.items[i].label, "Block cut short (2 symbols)");
    size_t unknown = 0;
    for (size_t k = 0; k < d.log.n; k++) {
        unknown += strcmp(d.log.items[k].label, "Unknown ordered set") == 0 ? 1u : 0u;
    }
    WCX_CHECK_EQ_U64(unknown, 2);
    WCX_CHECK(txlog_find(&d.log, "Framing error: sync header 0b11") != SIZE_MAX);
    i = txlog_find(&d.log, "X/Z on data");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK(strstr(d.log.items[i].fields, "\"edges\":1") != NULL);
    WCX_CHECK(txlog_find(&d.log, "EIOS") != SIZE_MAX);
    g3_close(&d);
}

WCX_TEST(lanes_disagree_on_the_sync_header) {
    static const g3_cfg x2 = {1, 2, false, true, true, false, false, true};
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &x2, OFF_GEN3));
    g3_block(&d, 1, k_eieos, 16);
    // Lane 1 says data where lane 0 says ordered set.
    for (unsigned i = 0; i < 16u; i++) {
        g3_word w;
        memset(&w, 0, sizeof w);
        w.dv = true;
        w.sb[0] = w.sb[1] = i == 0;
        w.sh = 1;
        w.sh1 = 2;
        w.data[0] = w.data[1] = 0x66;
        g3_edge(&d, &w);
    }
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    const size_t i = txlog_find(&d.log, "Framing error: lane 1 sync header differs");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK(strstr(d.log.items[i].fields, "\"sync_header\":\"0b10\",\"lane\":1") != NULL);
    WCX_CHECK(txlog_find(&d.log, "Lanes aligned x2 (offsets 0,0)") != SIZE_MAX);
    g3_close(&d);
}

WCX_TEST(x2_faults_fts_and_pad) {
    static const g3_cfg x2 = {1, 2, false, true, true, false, true, false};
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &x2, OFF_GEN3));
    g3_block(&d, 1, k_eieos, 16);
    // An FTS on both lanes (only symbol 0, 0x55, is read).
    static const uint8_t fts[16] = {0x55, 0x47, 0x4E, 0xC7, 0xCC, 0xC6, 0xC9, 0x25,
                                    0x6E, 0xEC, 0x88, 0x7F, 0x80, 0x8D, 0x8B, 0x8E};
    g3_block(&d, 1, fts, 16);
    // A TS1 with Link# and Lane# PAD (0xF7) on lane 0 while lane 1 sends an
    // FTS: lane_mismatch, and the lists show lane 1 as "-".
    static const uint8_t ts1[16] = {0x1E, 0xF7, 0xF7, 0x40, 0x0E, 0x00, 0x00, 0x00,
                                    0x00, 0x00, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A};
    for (unsigned i = 0; i < 16u; i++) {
        g3_word w;
        memset(&w, 0, sizeof w);
        w.sb[0] = w.sb[1] = i == 0;
        w.sh = 1;
        w.data[0] = ts1[i];
        w.data[1] = fts[i];
        g3_edge(&d, &w);
    }
    // Lane 1 sends symbols with no block open; then lane 0 is X for one
    // edge: X/Z on data (lane 0), and the next round misses lane 0's block.
    g3_word w;
    memset(&w, 0, sizeof w);
    w.data[1] = 0x99;
    g3_edge(&d, &w);
    memset(&w, 0, sizeof w);
    w.data_x[0] = 0xFF;
    g3_edge(&d, &w);
    g3_block(&d, 1, k_eios, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    WCX_CHECK(txlog_find(&d.log, "FTS") != SIZE_MAX);
    size_t i = txlog_find(&d.log, "TS1 link=PAD lanes=PAD,- n_fts=64 gen3 EC=0");
    WCX_CHECK(i != SIZE_MAX);
    WCX_CHECK(txlog_find(&d.log, "Lane 1 differs: FTS, lane 0 TS1") != SIZE_MAX);
    // Lane 0 had one symbol outside a block before its X edge; lane 1 two
    // (the 0x99 edge and the X edge, on which lane 1 is not X).
    WCX_CHECK(txlog_find(&d.log, "Symbols outside a block (1 symbols) (lane 0)") != SIZE_MAX);
    WCX_CHECK(txlog_find(&d.log, "Symbols outside a block (2 symbols) (lane 1)") != SIZE_MAX);
    i = txlog_find(&d.log, "X/Z on data");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK(strstr(d.log.items[i].fields, "\"edges\":1,\"lane\":0") != NULL);
    g3_close(&d);
}

WCX_TEST(ordered_set_checks) {
    // Each block below starts like an ordered set but fails its check
    // (SPEC §13.5): an unknown ordered set with symbol 0, not the set.
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &k_x1, OFF_GEN3));
    static const uint8_t ts1[16] = {0x1E, 0, 0,    0,    0x0E, 0,    0,    0,
                                    0,    0, 0x4A, 0x4A, 0x4B, 0x4A, 0x4A, 0x4A}; // symbol 12
    static const uint8_t ts2[16] = {0x2D, 0,    0,    0,    0x0E, 0,    0,    0x45,
                                    0x45, 0x45, 0x45, 0x4A, 0x45, 0x45, 0x45, 0x45}; // symbol 11
    static const uint8_t eieos[16] = {0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF,
                                      0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFE};
    static const uint8_t eios[16] = {0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
                                     0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x67, 0x66};
    static const uint8_t sds[16] = {0xE1, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
                                    0x55, 0x55, 0x55, 0x54, 0x55, 0x55, 0x55, 0x55};
    static const uint8_t other[16] = {0x99};
    g3_block(&d, 1, ts1, 16);
    g3_block(&d, 1, ts2, 16);
    g3_block(&d, 1, eieos, 16);
    g3_block(&d, 1, eios, 16);
    g3_block(&d, 1, sds, 16);
    g3_block(&d, 1, other, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    static const char *const k_sym[6] = {"0x1E", "0x2D", "0x00", "0x66", "0xE1", "0x99"};
    size_t seen = 0;
    for (size_t k = 0; k < d.log.n; k++) {
        WCX_CHECK_STR_EQ(d.log.items[k].label, "Unknown ordered set");
        if (seen < 6u) {
            char want[32] = {0};
            WCX_IGNORE(wcx_str_format(want, sizeof want, "\"symbol\":\"%s\"", k_sym[seen]));
            WCX_CHECK(strstr(d.log.items[k].fields, want) != NULL);
        }
        seen++;
    }
    WCX_CHECK_EQ_U64(seen, 6);
    g3_close(&d);
}

WCX_TEST(tlp_at_the_end_of_a_stream_is_not_nullified) {
    // A TLP whose LCRC is the last symbol of a data block, and then an
    // ordered set block with no EDS: the TLP is reported (not nullified),
    // then the framing error.
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_dll_w8", &k_x1, OFF_GEN3));
    g3_block(&d, 1, k_eieos, 16);
    g3_block(&d, 1, k_sds, 16);
    uint8_t s[32];
    memset(s, 0, sizeof s);
    memcpy(s + 12, k_traffic + 9, sizeof k_traffic - 9u); // 20 symbols, ending at 32
    g3_data(&d, s, sizeof s, false);
    g3_block(&d, 1, k_eios, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    WCX_CHECK(txlog_find(&d.log, "TLP seq=0 MRd32 len=1") != SIZE_MAX);
    WCX_CHECK(txlog_find(&d.log, "Framing error: ordered set block without EDS") != SIZE_MAX);
    g3_close(&d);
}

WCX_TEST(tlp_cut_inside_its_edb_is_dropped) {
    // SPEC §13.11: a TLP cut inside the EDB that follows it is dropped
    // without an error of its own. The MRd32 (20 symbols from its STP) ends
    // at symbol 29 of the second data block; 0xC0 0xC0 take symbols 30 and
    // 31; then an ordered set block with no EDS cuts the EDB. The only
    // error is the framing error, and no frame or truncation is reported.
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &k_x1, OFF_GEN3));
    g3_block(&d, 1, k_eieos, 16);
    g3_block(&d, 1, k_sds, 16);
    uint8_t s[32];
    memset(s, 0, sizeof s);
    memcpy(s + 10, k_traffic + 9, sizeof k_traffic - 9u);
    s[30] = 0xC0;
    s[31] = 0xC0;
    g3_data(&d, s, sizeof s, false);
    g3_block(&d, 1, k_eios, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    WCX_CHECK(txlog_find(&d.log, "Packet truncated") == SIZE_MAX);
    WCX_CHECK(txlog_find(&d.log, "TLP frame") == SIZE_MAX);
    size_t errors = 0;
    for (size_t k = 0; k < d.log.n; k++) {
        if (d.log.items[k].is_error) {
            WCX_CHECK_STR_EQ(d.log.items[k].label, "Framing error: ordered set block without EDS");
            errors++;
        }
    }
    WCX_CHECK_EQ_U64(errors, 1);
    g3_close(&d);
}

WCX_TEST(skp_misfit_before_e1_is_unknown) {
    // SPEC §13.3: a block starting 0xAA is complete at 16 symbols, as an
    // unknown ordered set, when a symbol other than 0xAA or 0xE1 comes
    // before 0xE1; a later 0xE1 does not make it a SKP. AA AA 12 E1 00 x12
    // on an unsynchronised lane: one 16-symbol Unknown ordered set, no
    // symbols left outside a block, and no LFSR taken from it (§13.4), so
    // the TS1 that follows is still not decoded.
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &k_x1, "{\"line_rate\":\"gen3\"}"));
    uint8_t odd[16];
    memset(odd, 0, sizeof odd);
    odd[0] = 0xAA;
    odd[1] = 0xAA;
    odd[2] = 0x12;
    odd[3] = 0xE1;
    g3_block(&d, 1, odd, 16);
    static const uint8_t ts1[16] = {0x1E, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    g3_block(&d, 1, ts1, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    WCX_CHECK(txlog_find(&d.log, "SKP") == SIZE_MAX);
    WCX_CHECK(txlog_find(&d.log, "Symbols outside a block") == SIZE_MAX);
    size_t unknown = 0;
    for (size_t k = 0; k < d.log.n; k++) {
        if (strcmp(d.log.items[k].label, "Unknown ordered set") == 0) {
            WCX_CHECK(strstr(d.log.items[k].fields, "\"symbol\":\"0xAA\"") != NULL);
            unknown++;
        }
    }
    WCX_CHECK_EQ_U64(unknown, 1);
    const size_t i = txlog_find(&d.log, "Not decoded (scrambler not synchronised)");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK(strstr(d.log.items[i].fields, "\"blocks\":1") != NULL);
    g3_close(&d);
}

WCX_TEST(dll_x2_has_no_alignment_transactions) {
    static const g3_cfg x2 = {1, 2, false, true, true, false, false, false};
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_dll_w8", &x2, OFF_GEN3));
    g3_block(&d, 1, k_eieos, 16);
    g3_block(&d, 1, k_eios, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    // Ordered sets produce nothing in the DLL decoder, and lanes_aligned is
    // the PIPE decoder's (§12.12); scrambling = off needs no notice.
    WCX_CHECK_EQ_U64(d.log.n, 0);
    g3_close(&d);
}

// ── configuration and rate (SPEC §13.1, §13.2) ─────────────────────────────

// A configuration error is reported once, as an error transaction, and
// nothing is decoded (the base's behaviour for a failed init).
static void expect_config_error(wcx_test *t, const g3_cfg *cfg, const char *params,
                                const char *message) {
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", cfg, params));
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    WCX_REQUIRE(d.log.n == 1u);
    WCX_CHECK(d.log.items[0].is_error);
    WCX_CHECK(strstr(d.log.items[0].label, message) != NULL);
    g3_close(&d);
}

WCX_TEST(configuration_errors) {
    static const g3_cfg no_sb = {1, 1, false, false, true, false, false, false};
    expect_config_error(t, &no_sb, "{\"line_rate\":\"gen3\"}",
                        "line_rate gen3 needs startblock and syncheader bound");
    static const g3_cfg lone = {1, 1, false, true, true, false, true, false};
    expect_config_error(t, &lone, "{}", "startblock1 is bound but data1 is not");
}

WCX_TEST(rate_changes) {
    // rate bound, startblock and syncheader not: 8.0 GT/s edges are a
    // not_decoded run; 16.0 GT/s is announced and skipped; X/Z on rate keeps
    // the previous rate.
    static const g3_cfg rate_only = {1, 1, true, false, false, false, false, false};
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_pipe_w8", &rate_only, "{\"scrambling\":\"off\"}"));
    g3_word w;
    memset(&w, 0, sizeof w);
    w.rate = 0;
    g3_edge(&d, &w);
    w.rate = 2;
    for (unsigned i = 0; i < 3u; i++) {
        g3_edge(&d, &w);
    }
    w.rate_x = true;
    g3_edge(&d, &w); // still 8.0 GT/s: a fourth skipped edge
    w.rate_x = false;
    w.rate = 3;
    g3_edge(&d, &w);
    w.rate = 2;
    g3_edge(&d, &w);
    w.rate = 1;
    g3_edge(&d, &w);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    static const char *const k_want[] = {"Rate 2.5 GT/s", "Rate 8.0 GT/s",
                                         "Rate 16.0 GT/s (not decoded)", "Rate 8.0 GT/s",
                                         "Rate 5.0 GT/s"};
    size_t seen = 0;
    for (size_t k = 0; k < d.log.n; k++) {
        if (strncmp(d.log.items[k].label, "Rate ", 5) == 0) {
            if (seen < 5u) {
                WCX_CHECK_STR_EQ(d.log.items[k].label, k_want[seen]);
            }
            seen++;
        }
    }
    WCX_CHECK_EQ_U64(seen, 5);
    const size_t i = txlog_find(&d.log, "8.0 GT/s not decoded");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK(strstr(d.log.items[i].fields, "\"reason\":\"signals\",\"edges\":4") != NULL);
    g3_close(&d);
}

WCX_TEST(ts_before_the_scrambler_syncs) {
    // scrambling on, no EIEOS yet: a TS1 cannot be descrambled.
    g3_drv d;
    WCX_REQUIRE(g3_open(&d, t, "ferrite.pcie_dll_w8", &k_x1, "{\"line_rate\":\"gen3\"}"));
    static const uint8_t ts1[16] = {0x1E, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    g3_block(&d, 1, ts1, 16);
    g3_block(&d, 1, ts1, 16);
    (void)abi_call(&d.def, d.h, NULL, &d.log);
    const size_t i = txlog_find(&d.log, "Not decoded (scrambler not synchronised)");
    WCX_REQUIRE(i != SIZE_MAX);
    WCX_CHECK(strstr(d.log.items[i].fields, "\"blocks\":2") != NULL);
    g3_close(&d);
}

int main(void) {
    wcx_test t = WCX_TEST_INIT;
    WCX_RUN(&t, frame_crc_known_answers);
    WCX_RUN(&t, ts1_equalization_fields_scrambled);
    WCX_RUN(&t, packets_decode_through_the_dll_rules);
    WCX_RUN(&t, pipe_frames_end_by_length);
    WCX_RUN(&t, framing_errors_at_tokens);
    WCX_RUN(&t, nullified_tlp_and_truncation);
    WCX_RUN(&t, data_after_eds_and_no_stream);
    WCX_RUN(&t, block_faults);
    WCX_RUN(&t, lanes_disagree_on_the_sync_header);
    WCX_RUN(&t, x2_faults_fts_and_pad);
    WCX_RUN(&t, ordered_set_checks);
    WCX_RUN(&t, tlp_at_the_end_of_a_stream_is_not_nullified);
    WCX_RUN(&t, tlp_cut_inside_its_edb_is_dropped);
    WCX_RUN(&t, skp_misfit_before_e1_is_unknown);
    WCX_RUN(&t, dll_x2_has_no_alignment_transactions);
    WCX_RUN(&t, configuration_errors);
    WCX_RUN(&t, rate_changes);
    WCX_RUN(&t, ts_before_the_scrambler_syncs);
    return wcx_test_finish(&t);
}
