// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// SPEC.md §14 and docs/streams/pcie.tlp.md: the Data Link Layer decoders'
// `pcie.tlp` records, through the plugin's ABI entry points with "outputs"
// requested, drained after every feed and flush as the host does. The TLP
// is protocol-notes.md §7's MRd32 and every LCRC is the one quoted in
// unit_dll_fe.c (worked out from the CRC-32 rule, independently of
// pcie_crc.c); the expected records follow from the stream document's field
// rules, field by field, in the comments.

#include <string.h>

#include "pcie_test_util.h"

// protocol-notes.md §7: MRd32, 1 DW, ReqID 0100, tag 0, addr 0x1000.
static const uint8_t k_mrd32[12] = {0x00, 0x00, 0x00, 0x01, 0x01, 0x00,
                                    0x00, 0x0F, 0x00, 0x00, 0x10, 0x00};
// LCRC of seq + k_mrd32 for seq 0 and 1 (unit_dll_fe.c), seq 0's inverse
// (a nullified TLP), and a corrupted one.
static const uint8_t k_lcrc0[4] = {0x9A, 0xE8, 0xF8, 0xC2};
static const uint8_t k_lcrc1[4] = {0x1F, 0x31, 0x6E, 0x1F};
static const uint8_t k_inv0[4] = {0x65, 0x17, 0x07, 0x3D};
static const uint8_t k_bad0[4] = {0x9A, 0xE8, 0xF8, 0xC3};

#define F_BYTES     0u
#define F_SEQ       1u
#define F_LCRC_OK   2u
#define F_NULLIFIED 3u
#define F_REPLAY    4u
#define F_TRUNCATED 5u

// A record copied out of the plugin (its bytes live only until the next
// call on the handle).
typedef struct rec {
    uint64_t start;
    uint64_t end;
    bool error;
    uint8_t *bytes;
    uint64_t len;
    uint64_t seq;
    bool lcrc_ok;
    bool nullified;
    bool replay;
    bool truncated;
} rec;

#define REC_CAP 16u

typedef struct rig {
    abi_drv d;
    rec r[REC_CAP];
    size_t n;
    size_t dropped;
    bool records; // "outputs" requested
    unsigned bad; // records that broke the ABI rules
} rig;

static void copy_records(rig *g, const WcRecord *out, size_t count) {
    for (size_t i = 0; i < count; i++) {
        const WcRecord *x = &out[i];
        if (x->port != 0 || x->value_count != 6 || x->values == NULL || x->_reserved0 != 0) {
            g->bad++;
            continue;
        }
        if (g->n >= REC_CAP) {
            g->dropped++;
            continue;
        }
        rec *r = &g->r[g->n++];
        memset(r, 0, sizeof *r);
        r->start = x->start_fs;
        r->end = x->end_fs;
        r->error = (x->flags & WC_RECORD_ERROR) != 0;
        const WcValue *v = x->values;
        if (v[F_BYTES].kind != WC_VALUE_BYTES || v[F_SEQ].kind != WC_VALUE_U64) {
            g->bad++;
        }
        for (unsigned f = F_LCRC_OK; f <= F_TRUNCATED; f++) {
            if (v[f].kind != WC_VALUE_BOOL || v[f].u64 > 1u) {
                g->bad++;
            }
        }
        r->len = v[F_BYTES].len;
        if (r->len > 0) {
            r->bytes = malloc((size_t)r->len);
            if (r->bytes != NULL && v[F_BYTES].ptr != NULL) {
                memcpy(r->bytes, v[F_BYTES].ptr, (size_t)r->len);
            }
        }
        r->seq = v[F_SEQ].u64;
        r->lcrc_ok = v[F_LCRC_OK].u64 != 0;
        r->nullified = v[F_NULLIFIED].u64 != 0;
        r->replay = v[F_REPLAY].u64 != 0;
        r->truncated = v[F_TRUNCATED].u64 != 0;
    }
}

// drain_records after a call, with the host's NEED_MORE_SLOTS retry (an
// initial buffer of one slot, so a call with more records retries).
static void drain(rig *g) {
    if (g->d.def.streams == NULL || g->d.def.streams->drain_records == NULL) {
        g->bad++;
        return;
    }
    size_t slots = 1;
    for (int attempt = 0; attempt < 4; attempt++) {
        WcRecord *out = calloc(slots, sizeof *out);
        if (out == NULL) {
            return;
        }
        size_t count = slots;
        const int32_t rc = g->d.def.streams->drain_records(g->d.h, out, &count);
        if (rc == WC_DECODER_OK && count > slots) {
            g->bad++; // more records reported than the buffer holds
            count = slots;
        }
        if (rc == WC_DECODER_OK) {
            copy_records(g, out, count);
        }
        free(out);
        if (rc != WC_DECODER_NEED_MORE_SLOTS) {
            return;
        }
        slots = count;
    }
}

static bool rig_open(rig *g, wcx_test *t, const char *id, unsigned lanes, const char *scrambling,
                     bool records) {
    memset(g, 0, sizeof *g);
    g->records = records;
    abi_drv *d = &g->d;
    d->def = abi_find(t, id);
    d->cfg.lanes = lanes;
    d->t = 10000;
    d->period = 8000;
    char cfg[256] = {0};
    WCX_IGNORE(wcx_str_format(cfg, sizeof cfg,
                              "{\"decoder_id\":\"%s\",\"signal_bindings\":{\"pclk\":\"0\","
                              "\"data\":\"1\",\"datak\":\"2\"},\"parameters\":{\"scrambling\":"
                              "\"%s\"}%s}",
                              id, scrambling, records ? ",\"outputs\":{\"tlp\":true}" : ""));
    if (d->def.create == NULL) {
        return false;
    }
    d->h = d->def.create(cfg);
    return d->h != NULL;
}

// One word per rising edge (abi_edge), each feed followed by a drain.
static void rig_stream(rig *g, const tsym *syms, size_t n) {
    abi_drv *d = &g->d;
    for (size_t i = 0; i < n; i += d->cfg.lanes) {
        tsym word[8];
        for (unsigned j = 0; j < d->cfg.lanes; j++) {
            word[j] = i + j < n ? syms[i + j] : (tsym)IDLE;
        }
        const abi_word w = abi_word_from(word, d->cfg.lanes);
        WcSample s = abi_pack(d->buf, &d->cfg, d->t - d->period / 2u, false, &w);
        (void)abi_call(&d->def, d->h, &s, &d->log);
        drain(g);
        s = abi_pack(d->buf, &d->cfg, d->t, true, &w);
        (void)abi_call(&d->def, d->h, &s, &d->log);
        drain(g);
        d->t += d->period;
    }
}

static void rig_flush(rig *g) {
    (void)abi_call(&g->d.def, g->d.h, NULL, &g->d.log);
    drain(g);
}

static void rig_close(rig *g) {
    for (size_t i = 0; i < g->n; i++) {
        free(g->r[i].bytes);
    }
    abi_close(&g->d);
}

// STP seq(2) tlp lcrc(4) END/EDB into syms; returns the count.
static size_t tlp_syms(tsym *syms, uint32_t seq, const uint8_t *tlp, size_t n, const uint8_t *lcrc,
                       bool edb) {
    size_t k = 0;
    syms[k++] = (tsym)KS(0xFB);
    syms[k++] = (tsym)DS((seq >> 8u) & 0x0Fu);
    syms[k++] = (tsym)DS(seq & 0xFFu);
    for (size_t i = 0; i < n; i++) {
        syms[k++] = (tsym)DS(tlp[i]);
    }
    for (unsigned i = 0; i < 4u; i++) {
        syms[k++] = (tsym)DS(lcrc[i]);
    }
    syms[k++] = edb ? (tsym)KS(0xFE) : (tsym)KS(0xFD);
    return k;
}

static bool bytes_are(const rec *r, const uint8_t *want, size_t n) {
    return r->len == n && (n == 0 || (r->bytes != NULL && memcmp(r->bytes, want, n) == 0));
}

// Edges every 8000 fs from 10000, one symbol per edge on an 8-bit bus:
// symbol i of the stream (after the idle word at 10000) spans
// [18000 + 8000 i, 26000 + 8000 i) (SPEC.md §4.2), so a 20-symbol TLP
// starting at symbol s spans [18000 + 8000 s, 18000 + 8000 (s + 20)).
WCX_TEST(each_tlp_form_is_one_record) {
    rig g;
    WCX_REQUIRE(rig_open(&g, t, "ferrite.pcie_dll_w8", 1, "off", true));
    tsym idle[1] = {IDLE};
    rig_stream(&g, idle, 1);
    tsym s[64];
    size_t k = 0;
    k += tlp_syms(s + k, 0, k_mrd32, 12, k_lcrc0, false); // 0..19:   good, seq 0
    k += tlp_syms(s + k, 0, k_mrd32, 12, k_lcrc0, false); // 20..39:  seq 0 again: a replay
    k += tlp_syms(s + k, 1, k_mrd32, 12, k_bad0, false);  // 40..59:  wrong LCRC
    rig_stream(&g, s, k);
    k = 0;
    k += tlp_syms(s + k, 0, k_mrd32, 12, k_inv0, true);  // 60..79:  nullified
    k += tlp_syms(s + k, 0, k_mrd32, 12, k_lcrc0, true); // 80..99:  EDB, not inverted
    rig_stream(&g, s, k);
    // 100..107: STP, seq 1 (00 01), five TLP bytes; the next STP truncates
    // it (SPEC.md §5.4).
    static const tsym cut[8] = {KS(0xFB), DS(0x00), DS(0x01), DS(0x00),
                                DS(0x00), DS(0x00), DS(0x01), DS(0x01)};
    rig_stream(&g, cut, 8);
    // That STP opens a 17-symbol body (tlp_length, SPEC.md §8.2); then a
    // DLLP: no records for either.
    tsym short_body[19] = {KS(0xFB)};
    for (unsigned i = 1; i <= 17u; i++) {
        short_body[i] = (tsym)DS(0x00);
    }
    short_body[18] = (tsym)KS(0xFD);
    rig_stream(&g, short_body, 19);
    static const tsym dllp[8] = {KS(0x5C), DS(0x40), DS(0x08), DS(0x03),
                                 DS(0xF0), DS(0x35), DS(0xBC), KS(0xFD)};
    rig_stream(&g, dllp, 8);
    rig_flush(&g);
    WCX_CHECK_EQ_U64(g.bad, 0);
    WCX_CHECK_EQ_U64(g.dropped, 0);
    WCX_REQUIRE(g.n == 6);
    // Good: the TLP bytes, seq 0, LCRC matched; no error.
    WCX_CHECK(bytes_are(&g.r[0], k_mrd32, 12));
    WCX_CHECK_EQ_U64(g.r[0].seq, 0);
    WCX_CHECK(g.r[0].lcrc_ok && !g.r[0].nullified && !g.r[0].replay && !g.r[0].truncated);
    WCX_CHECK(!g.r[0].error);
    WCX_CHECK_EQ_U64(g.r[0].start, 18000);
    WCX_CHECK_EQ_U64(g.r[0].end, 18000 + 8000u * 20u);
    // Replay: seq 0 when 1 is next is one behind (SPEC.md §8.2): replay set,
    // not an error (the stream document: a duplicate, not a discard).
    WCX_CHECK(g.r[1].replay && g.r[1].lcrc_ok && !g.r[1].error);
    WCX_CHECK_EQ_U64(g.r[1].start, 18000 + 8000u * 20u);
    // Wrong LCRC: lcrc_ok false, an error; replay is never judged for it.
    WCX_CHECK_EQ_U64(g.r[2].seq, 1);
    WCX_CHECK(!g.r[2].lcrc_ok && !g.r[2].replay && g.r[2].error);
    WCX_CHECK(bytes_are(&g.r[2], k_mrd32, 12));
    // Nullified: ended by EDB, its LCRC the inverse, so lcrc_ok false.
    WCX_CHECK(g.r[3].nullified && !g.r[3].lcrc_ok && g.r[3].error);
    WCX_CHECK(bytes_are(&g.r[3], k_mrd32, 12));
    // EDB with the LCRC of its contents: nullified and lcrc_ok both set.
    WCX_CHECK(g.r[4].nullified && g.r[4].lcrc_ok && g.r[4].error);
    // Truncated: the five bytes after the sequence number, seq 1.
    static const uint8_t five[5] = {0x00, 0x00, 0x00, 0x01, 0x01};
    WCX_CHECK(bytes_are(&g.r[5], five, 5));
    WCX_CHECK_EQ_U64(g.r[5].seq, 1);
    WCX_CHECK(g.r[5].truncated && !g.r[5].lcrc_ok && g.r[5].error);
    WCX_CHECK_EQ_U64(g.r[5].start, 18000 + 8000u * 100u);
    // Every record has its TLP transaction at the same times.
    for (size_t i = 0; i < g.n; i++) {
        bool found = false;
        for (size_t j = 0; j < g.d.log.n && !found; j++) {
            found = g.d.log.items[j].start == g.r[i].start && g.d.log.items[j].end == g.r[i].end;
        }
        WCX_CHECK(found);
    }
    rig_close(&g);
}

// Without "outputs" the decoder queues nothing and its transactions are
// the same as with it.
WCX_TEST(records_change_no_transaction) {
    rig with;
    rig without;
    WCX_REQUIRE(rig_open(&with, t, "ferrite.pcie_dll_w16", 2, "off", true));
    WCX_REQUIRE(rig_open(&without, t, "ferrite.pcie_dll_w16", 2, "off", false));
    tsym s[64];
    size_t k = tlp_syms(s, 0, k_mrd32, 12, k_lcrc0, false);
    k += tlp_syms(s + k, 1, k_mrd32, 12, k_lcrc1, false);
    rig_stream(&with, s, k);
    rig_stream(&without, s, k);
    rig_flush(&with);
    rig_flush(&without);
    WCX_CHECK_EQ_U64(with.n, 2);
    WCX_CHECK_EQ_U64(without.n, 0);
    WCX_CHECK_EQ_U64(without.bad, 0);
    WCX_REQUIRE(with.d.log.n == without.d.log.n);
    for (size_t i = 0; i < with.d.log.n; i++) {
        WCX_CHECK_STR_EQ(with.d.log.items[i].label, without.d.log.items[i].label);
        WCX_CHECK_STR_EQ(with.d.log.items[i].fields, without.d.log.items[i].fields);
        WCX_CHECK_EQ_U64(with.d.log.items[i].start, without.d.log.items[i].start);
    }
    WCX_CHECK_EQ_U64(with.r[1].seq, 1);
    rig_close(&with);
    rig_close(&without);
}

// scrambling auto (SPEC.md §5.5): a TLP with a wrong LCRC locks nothing, so
// it and its record wait in the buffers; the good TLP that follows locks to
// `off` and both records come out, in order, in that call's drain.
WCX_TEST(records_wait_for_the_scrambling_lock) {
    rig g;
    WCX_REQUIRE(rig_open(&g, t, "ferrite.pcie_dll_w8", 1, "auto", true));
    tsym s[64];
    size_t k = tlp_syms(s, 0, k_mrd32, 12, k_bad0, false);
    rig_stream(&g, s, k);
    WCX_CHECK_EQ_U64(g.n, 0); // still undecided
    k = tlp_syms(s, 0, k_mrd32, 12, k_lcrc0, false);
    rig_stream(&g, s, k);
    rig_flush(&g);
    WCX_CHECK_EQ_U64(g.bad, 0);
    WCX_REQUIRE(g.n == 2);
    WCX_CHECK(!g.r[0].lcrc_ok && g.r[0].error);
    WCX_CHECK(bytes_are(&g.r[0], k_mrd32, 12));
    WCX_CHECK(g.r[1].lcrc_ok && !g.r[1].error);
    WCX_CHECK(bytes_are(&g.r[1], k_mrd32, 12));
    WCX_CHECK(g.r[0].start < g.r[1].start);
    WCX_CHECK(txlog_find(&g.d.log, "Scrambling: off (detected)") != SIZE_MAX);
    rig_close(&g);
}

// A body longer than the longest TLP (SPEC.md §14): 4120 TLP bytes between
// the sequence number and the LCRC. The record keeps the first 4116 and is
// flagged truncated; the LCRC (arbitrary here) does not match.
WCX_TEST(a_tlp_longer_than_the_longest_is_cut) {
    rig g;
    WCX_REQUIRE(rig_open(&g, t, "ferrite.pcie_dll_w64", 8, "off", true));
    enum { TLP_BYTES = 4120 };
    tsym *s = calloc(TLP_BYTES + 8u, sizeof *s);
    uint8_t *tlp = malloc(TLP_BYTES);
    if (s == NULL || tlp == NULL) {
        free(s);
        free(tlp);
        rig_close(&g);
        WCX_FAIL("out of memory");
        return;
    }
    for (size_t i = 0; i < TLP_BYTES; i++) {
        tlp[i] = (uint8_t)(i * 7u + 1u);
    }
    const size_t k = tlp_syms(s, 3, tlp, TLP_BYTES, k_bad0, false);
    rig_stream(&g, s, k);
    rig_flush(&g);
    WCX_CHECK_EQ_U64(g.bad, 0);
    WCX_CHECK_EQ_U64(g.n, 1);
    if (g.n == 1) {
        WCX_CHECK(bytes_are(&g.r[0], tlp, 4116));
        WCX_CHECK(g.r[0].truncated && !g.r[0].lcrc_ok && g.r[0].error);
        WCX_CHECK_EQ_U64(g.r[0].seq, 3);
    }
    free(s);
    free(tlp);
    rig_close(&g);
}

// The PIPE decoders declare no output: a config asking for one is refused,
// as the base refuses any output a class does not declare.
WCX_TEST(pipe_decoders_have_no_output) {
    rig g;
    WCX_REQUIRE(rig_open(&g, t, "ferrite.pcie_pipe_w8", 1, "off", true));
    rig_flush(&g);
    WCX_REQUIRE(g.d.log.n == 1);
    WCX_CHECK_STR_EQ(g.d.log.items[0].label,
                     "configuration requests output \"tlp\", which this decoder does not declare");
    WCX_CHECK_EQ_U64(g.n, 0);
    rig_close(&g);
}

int main(void) {
    wcx_test t = WCX_TEST_INIT;
    WCX_RUN(&t, each_tlp_form_is_one_record);
    WCX_RUN(&t, records_change_no_transaction);
    WCX_RUN(&t, records_wait_for_the_scrambling_lock);
    WCX_RUN(&t, a_tlp_longer_than_the_longest_is_cut);
    WCX_RUN(&t, pipe_decoders_have_no_output);
    return wcx_test_finish(&t);
}
