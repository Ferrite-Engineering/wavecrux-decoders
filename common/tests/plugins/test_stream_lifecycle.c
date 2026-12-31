// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// The stream test plugin (stream_echo_plugin.c) through its ABI entry points,
// as WaveCrux 1.4 drives it (wavecrux_decoder.h, "streams" and the call
// order): register, create with "outputs" / "inputs", feed then
// drain_records, feed_record then drain_records, flush then drain_records,
// destroy. Expected values come from the plugin's documented behaviour (its
// header comment) and the samples and records written here, never from its
// output.

#include <stdlib.h>
#include <string.h>

#include "wavecrux_decoder.h"
#include "wcx/manifest.h"
#include "wcx/test.h"

enum { DEF_TLP, DEF_SRC, DEF_RELAY, DEF_PICKY, DEF_COUNT };

typedef struct plugin {
    WcDecoderDef defs[DEF_COUNT];
} plugin;

static bool load(plugin *p) {
    size_t n = DEF_COUNT;
    memset(p, 0, sizeof *p);
    return wavecrux_decoder_register(p->defs, &n) == WC_DECODER_OK && n == DEF_COUNT;
}

// One sample of test.counter_source: clk (signal bit 0) and data (bits
// 1..8), two encoded bits per signal bit, value in the low one.
static WcSample src_sample(uint8_t buf[32], uint64_t ts, unsigned clk, unsigned data) {
    memset(buf, 0, 32);
    const unsigned bits = (clk & 1u) | ((data & 0xFFu) << 1u);
    for (unsigned i = 0; i < 9u; i++) {
        if ((bits >> i) & 1u) {
            const unsigned pos = i * 2u;
            buf[pos / 8u] = (uint8_t)(buf[pos / 8u] | (1u << (pos % 8u)));
        }
    }
    const WcSample s = {ts, buf, 9, 0};
    return s;
}

#define SRC_CFG(extra)                                                                     \
    "{\"decoder_id\":\"test.counter_source\",\"signal_bindings\":{\"clk\":\"1\",\"data\":" \
    "\"2\"},\"parameters\":{" extra "},\"options\":{}"

static size_t feed(const WcDecoderDef *def, WcDecoderHandle h, const WcSample *s, WcTransaction *tx,
                   size_t cap) {
    size_t n = cap;
    return def->feed(h, s, tx, &n) == WC_DECODER_OK ? n : (size_t)-1;
}

static size_t drain(const WcDecoderDef *def, WcDecoderHandle h, WcRecord *out, size_t cap) {
    size_t n = cap;
    return def->streams->drain_records(h, out, &n) == WC_DECODER_OK ? n : (size_t)-1;
}

static bool string_is(const WcValue *v, const char *s) {
    const size_t len = strlen(s);
    return v->kind == WC_VALUE_STRING && v->len == len && v->ptr != NULL &&
           memcmp(v->ptr, s, len) == 0;
}

WCX_TEST(registration_sets_streams_and_manifests_parse) {
    plugin p;
    WCX_REQUIRE(load(&p));
    WCX_CHECK_EQ_U64(wavecrux_decoder_abi_version(), (1u << 16) | 4u);
    for (size_t i = 0; i < DEF_COUNT; i++) {
        WCX_REQUIRE(p.defs[i].streams != NULL);
        WCX_CHECK_EQ_U64(p.defs[i].streams->struct_size, sizeof(WcDecoderStreams));
        WCX_CHECK(p.defs[i].streams->drain_records != NULL);
        WCX_CHECK(p.defs[i].streams->feed_record != NULL);
        wcx_manifest *m = calloc(1, sizeof *m);
        WCX_REQUIRE(m != NULL);
        wcx_error err = {{0}};
        WCX_CHECK(wcx_manifest_parse(m, p.defs[i].manifest_json, &err));
        wcx_manifest_free(m);
        free(m);
    }
    WCX_CHECK_STR_EQ(p.defs[DEF_TLP].id, "test.pcie_tlp_echo");
    WCX_CHECK_STR_EQ(p.defs[DEF_SRC].id, "test.counter_source");
    WCX_CHECK_STR_EQ(p.defs[DEF_RELAY].id, "test.counter_relay");
    WCX_CHECK_STR_EQ(p.defs[DEF_PICKY].id, "test.counter_picky");
}

// clk 0 at 0 fs (data 0x11), 1 at 10 fs (data 0x22): one rising edge at 10 fs
// whose data, sampled before the edge, is 0x11 (wcx/edge.h).
WCX_TEST(source_records_follow_each_feed) {
    plugin p;
    WCX_REQUIRE(load(&p));
    const WcDecoderDef *def = &p.defs[DEF_SRC];
    WcDecoderHandle h = def->create(SRC_CFG("\"tag\":\"t\"") ",\"outputs\":{\"count\":true}}");
    WCX_REQUIRE(h != NULL);
    uint8_t buf[32];
    WcTransaction tx[4];
    WcRecord rec[4];
    WcSample s = src_sample(buf, 0, 0, 0x11);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 0);
    WCX_CHECK_EQ_U64(drain(def, h, rec, 4), 0);
    s = src_sample(buf, 10, 1, 0x22);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 1);
    WCX_CHECK_STR_EQ(tx[0].label, "V=0x11");
    WCX_REQUIRE(drain(def, h, rec, 4) == 1);
    WCX_CHECK_EQ_U64(rec[0].start_fs, 10);
    WCX_CHECK_EQ_U64(rec[0].end_fs, 11);
    WCX_CHECK_EQ_U64(rec[0].port, 0);
    WCX_CHECK_EQ_U64(rec[0].flags, 0);
    WCX_CHECK_EQ_U64(rec[0]._reserved0, 0);
    WCX_REQUIRE(rec[0].value_count == 3 && rec[0].values != NULL);
    WCX_CHECK_EQ_U64(rec[0].values[0].kind, WC_VALUE_U64);
    WCX_CHECK_EQ_U64(rec[0].values[0].u64, 0x11);
    WCX_CHECK_EQ_U64(rec[0].values[1].u64, 1); // the first edge
    WCX_CHECK(string_is(&rec[0].values[2], "t"));
    // A second drain before any other call hands over nothing new.
    WCX_CHECK_EQ_U64(drain(def, h, rec, 4), 0);
    // flush, then drain: nothing pending.
    size_t n = 4;
    WCX_CHECK_EQ_I64(def->flush(h, tx, &n), WC_DECODER_OK);
    WCX_CHECK_EQ_U64(drain(def, h, rec, 4), 0);
    def->destroy(h);
}

// burst 5 against 2 slots: NEED_MORE_SLOTS with the count, nothing written,
// then all five on the retry; the next edge's records are numbered 2.
WCX_TEST(drain_need_more_slots_keeps_the_batch) {
    plugin p;
    WCX_REQUIRE(load(&p));
    const WcDecoderDef *def = &p.defs[DEF_SRC];
    WcDecoderHandle h = def->create(SRC_CFG("\"burst\":5") ",\"outputs\":{\"count\":true}}");
    WCX_REQUIRE(h != NULL);
    uint8_t buf[32];
    WcTransaction tx[4];
    WcSample s = src_sample(buf, 0, 0, 0x05);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 0);
    s = src_sample(buf, 100, 1, 0x06);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 1);
    WcRecord small[2];
    memset(small, 0xA5, sizeof small);
    size_t n = 2;
    WCX_CHECK_EQ_I64(def->streams->drain_records(h, small, &n), WC_DECODER_NEED_MORE_SLOTS);
    WCX_CHECK_EQ_U64(n, 5);
    WCX_CHECK_EQ_U64(small[0].start_fs, 0xA5A5A5A5A5A5A5A5u); // untouched
    WcRecord big[8];
    n = 8;
    WCX_CHECK_EQ_I64(def->streams->drain_records(h, big, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 5);
    for (size_t i = 0; i < 5; i++) {
        WCX_CHECK_EQ_U64(big[i].values[0].u64, 0x05);
        WCX_CHECK_EQ_U64(big[i].values[1].u64, 1);
        WCX_CHECK(string_is(&big[i].values[2], "src")); // the default tag
    }
    s = src_sample(buf, 200, 0, 0x07);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 0);
    s = src_sample(buf, 300, 1, 0x08);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 1);
    WCX_REQUIRE(drain(def, h, big, 8) == 5);
    WCX_CHECK_EQ_U64(big[4].values[0].u64, 0x07);
    WCX_CHECK_EQ_U64(big[4].values[1].u64, 2);
    WCX_CHECK_EQ_U64(big[4].start_fs, 300);
    def->destroy(h);
}

// A host that answers NEED_MORE_SLOTS by feeding the next sample instead of
// retrying loses nothing: the next drain hands over both edges' records.
WCX_TEST(host_that_skips_the_drain_retry_loses_nothing) {
    plugin p;
    WCX_REQUIRE(load(&p));
    const WcDecoderDef *def = &p.defs[DEF_SRC];
    WcDecoderHandle h = def->create(SRC_CFG("\"burst\":2") ",\"outputs\":{\"count\":true}}");
    WCX_REQUIRE(h != NULL);
    uint8_t buf[32];
    WcTransaction tx[4];
    WcSample s = src_sample(buf, 0, 0, 0x01);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 0);
    s = src_sample(buf, 10, 1, 0x02);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 1);
    WcRecord one[1];
    size_t n = 1;
    WCX_CHECK_EQ_I64(def->streams->drain_records(h, one, &n), WC_DECODER_NEED_MORE_SLOTS);
    s = src_sample(buf, 20, 0, 0x03);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 0);
    s = src_sample(buf, 30, 1, 0x04);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 1);
    WcRecord all[8];
    WCX_REQUIRE(drain(def, h, all, 8) == 4);
    WCX_CHECK_EQ_U64(all[0].values[0].u64, 0x01);
    WCX_CHECK_EQ_U64(all[1].values[0].u64, 0x01);
    WCX_CHECK_EQ_U64(all[2].values[0].u64, 0x03);
    WCX_CHECK_EQ_U64(all[3].values[0].u64, 0x03);
    WCX_CHECK(string_is(&all[1].values[2], "src"));
    def->destroy(h);
}

// Without "outputs" the producer decodes as in ABI 1.3 and queues nothing.
WCX_TEST(source_without_outputs_queues_nothing) {
    plugin p;
    WCX_REQUIRE(load(&p));
    const WcDecoderDef *def = &p.defs[DEF_SRC];
    WcDecoderHandle h = def->create(SRC_CFG("\"burst\":3") "}");
    WCX_REQUIRE(h != NULL);
    uint8_t buf[32];
    WcTransaction tx[4];
    WcSample s = src_sample(buf, 0, 0, 0x01);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 0);
    s = src_sample(buf, 10, 1, 0x02);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 1);
    WCX_CHECK_STR_EQ(tx[0].label, "V=0x01");
    WcRecord rec[4];
    WCX_CHECK_EQ_U64(drain(def, h, rec, 4), 0);
    def->destroy(h);
}

static void check_one_error(wcx_test *t, const WcDecoderDef *def, const char *config,
                            const char *label) {
    WcDecoderHandle h = def->create(config);
    if (h == NULL) {
        WCX_FAIL("create returned NULL for %s", config);
        return;
    }
    WcTransaction tx[4];
    size_t n = 4;
    WCX_CHECK_EQ_I64(def->flush(h, tx, &n), WC_DECODER_OK);
    WCX_CHECK_EQ_U64(n, 1);
    if (n == 1) {
        WCX_CHECK_STR_EQ(tx[0].label, label);
        WCX_CHECK_EQ_U64(tx[0].is_error, 1);
    }
    def->destroy(h);
}

WCX_TEST(stream_configuration_errors_are_one_error_transaction) {
    plugin p;
    WCX_REQUIRE(load(&p));
    check_one_error(t, &p.defs[DEF_SRC], SRC_CFG("") ",\"outputs\":{\"other\":true}}",
                    "configuration requests output \"other\", which this decoder does not "
                    "declare");
    check_one_error(t, &p.defs[DEF_SRC], SRC_CFG("") ",\"outputs\":{\"count\":1}}",
                    "configuration \"outputs\" values must be true or false");
    check_one_error(t, &p.defs[DEF_SRC], SRC_CFG("") ",\"outputs\":[]}",
                    "configuration \"outputs\" must be an object");
    // A reader in a host older than ABI 1.4: no "inputs" key at all.
    check_one_error(t, &p.defs[DEF_TLP],
                    "{\"decoder_id\":\"test.pcie_tlp_echo\",\"signal_bindings\":{},"
                    "\"parameters\":{},\"options\":{}}",
                    "this decoder reads another decoder's records, which needs WaveCrux 2.1 or "
                    "later");
    check_one_error(t, &p.defs[DEF_TLP], "{\"inputs\":{\"tlp\":false,\"peer\":true}}",
                    "input \"tlp\" is required but not bound");
    check_one_error(t, &p.defs[DEF_TLP], "{\"inputs\":{\"tlp\":true,\"x\":true}}",
                    "configuration binds input \"x\", which this decoder does not declare");
}

// A producer in the error state hands over no records: drain_records returns
// WC_DECODER_ERR with *inout_count 0 after the call that returned its one
// error transaction, so the host stops it and never runs a reader on part of
// its stream.
static void check_drain_refused(wcx_test *t, const WcDecoderDef *def, WcDecoderHandle h) {
    WcRecord rec[80];
    size_t n = sizeof rec / sizeof rec[0];
    WCX_CHECK_EQ_I64(def->streams->drain_records(h, rec, &n), WC_DECODER_ERR);
    WCX_CHECK_EQ_U64(n, 0);
}

WCX_TEST(failed_producer_drains_nothing) {
    plugin p;
    WCX_REQUIRE(load(&p));
    const WcDecoderDef *def = &p.defs[DEF_SRC];
    uint8_t buf[32];
    WcTransaction tx[4];

    // A configuration error (an output the class does not declare): the first
    // feed returns the error transaction, the drain after it refuses.
    WcDecoderHandle h = def->create(SRC_CFG("") ",\"outputs\":{\"other\":true}}");
    WCX_REQUIRE(h != NULL);
    WcSample s = src_sample(buf, 0, 0, 0x01);
    WCX_REQUIRE(feed(def, h, &s, tx, 4) == 1);
    WCX_CHECK_STR_EQ(tx[0].label,
                     "configuration requests output \"other\", which this decoder does not "
                     "declare");
    WCX_CHECK_EQ_U64(tx[0].is_error, 1);
    check_drain_refused(t, def, h);
    def->destroy(h);

    // A stop mid-run: burst 65 against the class's ceiling of 64 records per
    // call. The edge's transaction and then the error transaction; the 64
    // records queued before the 65th are never handed over, at this drain or
    // after the flush.
    h = def->create(SRC_CFG("\"burst\":65") ",\"outputs\":{\"count\":true}}");
    WCX_REQUIRE(h != NULL);
    s = src_sample(buf, 0, 0, 0x01);
    WCX_CHECK_EQ_U64(feed(def, h, &s, tx, 4), 0);
    WcRecord none[4];
    WCX_CHECK_EQ_U64(drain(def, h, none, 4), 0);
    s = src_sample(buf, 10, 1, 0x02);
    WCX_REQUIRE(feed(def, h, &s, tx, 4) == 2);
    WCX_CHECK_STR_EQ(tx[0].label, "V=0x01");
    WCX_CHECK_STR_EQ(tx[1].label, "more than 64 records from one call; decoding stopped");
    WCX_CHECK_EQ_U64(tx[1].is_error, 1);
    check_drain_refused(t, def, h);
    size_t n = 4;
    WCX_CHECK_EQ_I64(def->flush(h, tx, &n), WC_DECODER_OK);
    WCX_CHECK_EQ_U64(n, 0);
    check_drain_refused(t, def, h);
    def->destroy(h);
}

// A record on each of test.counter_picky's inputs is one transaction labelled
// with the input (its documented behaviour).
WCX_TEST(picky_reader_labels_its_input) {
    plugin p;
    WCX_REQUIRE(load(&p));
    const WcDecoderDef *def = &p.defs[DEF_PICKY];
    WcDecoderHandle h = def->create("{\"inputs\":{\"as_string\":false,\"other_unit\":false,"
                                    "\"needs_tag\":true,\"needs_seq\":false}}");
    WCX_REQUIRE(h != NULL);
    WcValue v = {WC_VALUE_STRING, 0, 0, (const uint8_t *)"t", 1};
    const WcRecord r = {5, 6, &v, 1, 2, 0, 0};
    WcTransaction tx[2];
    size_t n = 2;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &r, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "needs_tag");
    WCX_CHECK_EQ_U64(tx[0].start_fs, 5);
    WCX_CHECK_EQ_U64(tx[0].end_fs, 6);
    def->destroy(h);
}

// A pcie.tlp record: bytes, seq, replay, and the optional note absent.
typedef struct tlp_rec {
    WcValue v[4];
    WcRecord r;
} tlp_rec;

static void make_tlp(tlp_rec *x, uint32_t port, uint64_t start, uint64_t end, const uint8_t *bytes,
                     size_t len, uint64_t seq, bool replay, bool error) {
    memset(x, 0, sizeof *x);
    x->v[0].kind = WC_VALUE_BYTES;
    x->v[0].ptr = bytes;
    x->v[0].len = len;
    x->v[1].kind = WC_VALUE_U64;
    x->v[1].u64 = seq;
    x->v[2].kind = WC_VALUE_BOOL;
    x->v[2].u64 = replay ? 1u : 0u;
    x->v[3].kind = WC_VALUE_ABSENT;
    x->r.start_fs = start;
    x->r.end_fs = end;
    x->r.values = x->v;
    x->r.value_count = 4;
    x->r.port = port;
    x->r.flags = error ? WC_RECORD_ERROR : 0u;
}

static const char k_tlp_cfg[] = "{\"decoder_id\":\"test.pcie_tlp_echo\",\"signal_bindings\":{},"
                                "\"parameters\":{},\"options\":{},"
                                "\"inputs\":{\"tlp\":true,\"peer\":true}}";

// An MRd32 header (Fmt 000, Type 00000, Length 1) is 12 bytes: 00 00 00 01 ...
WCX_TEST(tlp_echo_labels_each_record) {
    plugin p;
    WCX_REQUIRE(load(&p));
    const WcDecoderDef *def = &p.defs[DEF_TLP];
    WcDecoderHandle h = def->create(k_tlp_cfg);
    WCX_REQUIRE(h != NULL);
    static const uint8_t mrd[12] = {0x00, 0x00, 0x00, 0x01, 0x01, 0x00,
                                    0x00, 0x0F, 0x00, 0x00, 0x10, 0x00};
    tlp_rec a;
    make_tlp(&a, 0, 1000, 2000, mrd, sizeof mrd, 7, false, false);
    WcTransaction tx[2];
    size_t n = 2;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &a.r, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "tlp seq=7 len=12");
    WCX_CHECK_STR_EQ(tx[0].fields_json,
                     "{\"input\":\"tlp\",\"seq\":7,\"length\":12,"
                     "\"bytes\":\"0x000000010100000f00001000\",\"replay\":false}");
    WCX_CHECK_EQ_U64(tx[0].start_fs, 1000);
    WCX_CHECK_EQ_U64(tx[0].end_fs, 2000);
    WCX_CHECK_EQ_U64(tx[0].is_error, 0);
    // The peer direction, an errored replay, at the same start: host order
    // allows equal starts.
    make_tlp(&a, 1, 1000, 2500, mrd, 4, 4095, true, true);
    n = 2;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &a.r, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "peer seq=4095 len=4 error replay");
    WCX_CHECK_EQ_U64(tx[0].is_error, 1);
    // An empty TLP body is legal for the stream (a truncated record).
    make_tlp(&a, 0, 3000, 3000, NULL, 0, 0, false, true);
    n = 2;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &a.r, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "tlp seq=0 len=0 error");
    n = 2;
    WCX_CHECK_EQ_I64(def->flush(h, tx, &n), WC_DECODER_OK);
    WCX_CHECK_EQ_U64(n, 0);
    def->destroy(h);
}

// NEED_MORE_SLOTS on feed_record: the retry with the same record delivers
// the one transaction and does not decode it twice (the next record's
// transaction is its own, not a repeat).
WCX_TEST(feed_record_need_more_slots_retry) {
    plugin p;
    WCX_REQUIRE(load(&p));
    const WcDecoderDef *def = &p.defs[DEF_TLP];
    WcDecoderHandle h = def->create(k_tlp_cfg);
    WCX_REQUIRE(h != NULL);
    static const uint8_t b[4] = {0x40, 0x00, 0x00, 0x01};
    tlp_rec a;
    make_tlp(&a, 0, 10, 20, b, sizeof b, 1, false, false);
    size_t n = 0;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &a.r, NULL, &n), WC_DECODER_NEED_MORE_SLOTS);
    WCX_CHECK_EQ_U64(n, 1);
    WcTransaction tx[2];
    n = 1;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &a.r, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "tlp seq=1 len=4");
    make_tlp(&a, 0, 30, 40, b, sizeof b, 2, false, false);
    n = 2;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &a.r, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "tlp seq=2 len=4");
    def->destroy(h);
}

// Each broken record from a host is one error transaction, then silence.
static void check_bad_record(wcx_test *t, const char *config, const tlp_rec *bad,
                             const char *label) {
    plugin p;
    if (!load(&p)) {
        WCX_FAIL("register failed");
        return;
    }
    const WcDecoderDef *def = &p.defs[DEF_TLP];
    WcDecoderHandle h = def->create(config);
    if (h == NULL) {
        WCX_FAIL("create returned NULL");
        return;
    }
    WcTransaction tx[2];
    size_t n = 2;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &bad->r, tx, &n), WC_DECODER_OK);
    WCX_CHECK_EQ_U64(n, 1);
    if (n == 1) {
        WCX_CHECK_STR_EQ(tx[0].label, label);
        WCX_CHECK_EQ_U64(tx[0].is_error, 1);
    }
    n = 2;
    WCX_CHECK_EQ_I64(def->flush(h, tx, &n), WC_DECODER_OK);
    WCX_CHECK_EQ_U64(n, 0);
    def->destroy(h);
}

WCX_TEST(broken_records_are_contained) {
    static const uint8_t b[4] = {1, 2, 3, 4};
    tlp_rec x;
    make_tlp(&x, 0, 1, 2, b, 4, 1, false, false);
    x.v[1].kind = WC_VALUE_I64;
    check_bad_record(t, k_tlp_cfg, &x, "record field \"seq\" has value kind 2, expected 1");
    make_tlp(&x, 0, 1, 2, b, 4, 1, false, false);
    x.v[0].kind = WC_VALUE_ABSENT;
    check_bad_record(t, k_tlp_cfg, &x, "record field \"bytes\" is required but absent");
    make_tlp(&x, 0, 1, 2, b, 4, 1, false, false);
    x.v[2].u64 = 2;
    check_bad_record(t, k_tlp_cfg, &x, "record field \"replay\" is a bool of 2");
    make_tlp(&x, 0, 1, 2, NULL, 4, 1, false, false);
    check_bad_record(t, k_tlp_cfg, &x, "record field \"bytes\" has 4 bytes at NULL");
    make_tlp(&x, 0, 1, 2, b, 4, 1, false, false);
    x.v[3].kind = WC_VALUE_STRING;
    x.v[3].ptr = (const uint8_t *)"\xC3\x28";
    x.v[3].len = 2;
    check_bad_record(t, k_tlp_cfg, &x, "record field \"note\" is not UTF-8");
    make_tlp(&x, 0, 1, 2, b, 4, 1, false, false);
    x.r.value_count = 3;
    check_bad_record(t, k_tlp_cfg, &x,
                     "a record on input \"tlp\" has 3 values; the input reads 4 fields");
    make_tlp(&x, 2, 1, 2, b, 4, 1, false, false);
    check_bad_record(t, k_tlp_cfg, &x, "the host fed a record on input 2, which is not bound");
    make_tlp(&x, 1, 1, 2, b, 4, 1, false, false);
    check_bad_record(t, "{\"inputs\":{\"tlp\":true,\"peer\":false}}", &x,
                     "the host fed a record on input 1, which is not bound");
    make_tlp(&x, 0, 1, 2, b, 4, 1, false, false);
    x.r._reserved0 = 1;
    check_bad_record(t, k_tlp_cfg, &x, "the record has a non-zero reserved word");
}

WCX_TEST(record_order_and_misuse) {
    plugin p;
    WCX_REQUIRE(load(&p));
    const WcDecoderDef *def = &p.defs[DEF_TLP];
    WcDecoderHandle h = def->create(k_tlp_cfg);
    WCX_REQUIRE(h != NULL);
    static const uint8_t b[4] = {1, 2, 3, 4};
    tlp_rec x;
    make_tlp(&x, 0, 100, 200, b, 4, 1, false, false);
    WcTransaction tx[2];
    size_t n = 2;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &x.r, tx, &n), WC_DECODER_OK);
    WCX_CHECK_EQ_U64(n, 1);
    // Same start, earlier end: out of host order.
    make_tlp(&x, 0, 100, 150, b, 4, 2, false, false);
    n = 2;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &x.r, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "record times went backwards (100 fs after 100 fs)");
    def->destroy(h);

    // feed() on a reading decoder.
    h = def->create(k_tlp_cfg);
    WCX_REQUIRE(h != NULL);
    uint8_t buf[32] = {0};
    const WcSample s = {0, buf, 0, 0};
    n = 2;
    WCX_CHECK_EQ_I64(def->feed(h, &s, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "the host fed signal samples to a decoder that reads records");
    def->destroy(h);

    // feed_record on a signal decoder; a NULL record; a record after flush.
    const WcDecoderDef *src = &p.defs[DEF_SRC];
    h = src->create(SRC_CFG("") "}");
    WCX_REQUIRE(h != NULL);
    n = 2;
    WCX_CHECK_EQ_I64(src->streams->feed_record(h, &x.r, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "the host fed a record to a decoder that reads signals");
    src->destroy(h);
    h = def->create(k_tlp_cfg);
    WCX_REQUIRE(h != NULL);
    n = 2;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, NULL, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "the host passed no record");
    def->destroy(h);
    h = def->create(k_tlp_cfg);
    WCX_REQUIRE(h != NULL);
    n = 2;
    WCX_CHECK_EQ_I64(def->flush(h, tx, &n), WC_DECODER_OK);
    n = 2;
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &x.r, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "the host fed a record after flush");
    WCX_CHECK_EQ_I64(def->streams->feed_record(NULL, &x.r, tx, &n), WC_DECODER_ERR);
    WCX_CHECK_EQ_I64(def->streams->feed_record(h, &x.r, tx, NULL), WC_DECODER_ERR);
    WCX_CHECK_EQ_I64(def->streams->drain_records(NULL, NULL, &n), WC_DECODER_ERR);
    WCX_CHECK_EQ_I64(def->streams->drain_records(h, NULL, NULL), WC_DECODER_ERR);
    def->destroy(h);
}

// A three-stage chain by hand: source -> relay -> relay. Each relay adds one,
// so data 0x10 reaches the end as 0x12, with the source's times; the relay
// is drained after every feed_record (the ABI call order).
WCX_TEST(chain_of_three_by_hand) {
    plugin p;
    WCX_REQUIRE(load(&p));
    const WcDecoderDef *src = &p.defs[DEF_SRC];
    const WcDecoderDef *relay = &p.defs[DEF_RELAY];
    WcDecoderHandle hs = src->create(SRC_CFG("") ",\"outputs\":{\"count\":true}}");
    const char relay_cfg[] = "{\"inputs\":{\"in\":true},\"outputs\":{\"out\":true}}";
    WcDecoderHandle h1 = relay->create(relay_cfg);
    WcDecoderHandle h2 = relay->create("{\"inputs\":{\"in\":true}}");
    WCX_REQUIRE(hs != NULL && h1 != NULL && h2 != NULL);
    uint8_t buf[32];
    WcTransaction tx[2];
    WcSample s = src_sample(buf, 1000, 0, 0x10);
    WCX_CHECK_EQ_U64(feed(src, hs, &s, tx, 2), 0);
    s = src_sample(buf, 2000, 1, 0x00);
    WCX_CHECK_EQ_U64(feed(src, hs, &s, tx, 2), 1);
    WcRecord r0[2];
    WCX_REQUIRE(drain(src, hs, r0, 2) == 1);
    // The source's record carries three fields; the relay's input reads two
    // (value, edge), so the host projects it by name.
    const WcValue projected[2] = {r0[0].values[0], r0[0].values[1]};
    WcRecord in1 = r0[0];
    in1.values = projected;
    in1.value_count = 2;
    size_t n = 2;
    WCX_CHECK_EQ_I64(relay->streams->feed_record(h1, &in1, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "in:16");
    WcRecord r1[2];
    WCX_REQUIRE(drain(relay, h1, r1, 2) == 1);
    WCX_CHECK_EQ_U64(r1[0].values[0].u64, 0x11);
    WCX_CHECK(string_is(&r1[0].values[2], "relay"));
    const WcValue projected2[2] = {r1[0].values[0], r1[0].values[1]};
    WcRecord in2 = r1[0];
    in2.values = projected2;
    in2.value_count = 2;
    n = 2;
    WCX_CHECK_EQ_I64(relay->streams->feed_record(h2, &in2, tx, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 1);
    WCX_CHECK_STR_EQ(tx[0].label, "in:17");
    WCX_CHECK_EQ_U64(tx[0].start_fs, 2000);
    WCX_CHECK_EQ_U64(tx[0].end_fs, 2001);
    // The last relay has no reader: "outputs" absent, so it queues nothing.
    WcRecord r2[2];
    WCX_CHECK_EQ_U64(drain(relay, h2, r2, 2), 0);
    src->destroy(hs);
    relay->destroy(h1);
    relay->destroy(h2);
}

int main(void) {
    wcx_test t = WCX_TEST_INIT;
    WCX_RUN(&t, registration_sets_streams_and_manifests_parse);
    WCX_RUN(&t, source_records_follow_each_feed);
    WCX_RUN(&t, drain_need_more_slots_keeps_the_batch);
    WCX_RUN(&t, host_that_skips_the_drain_retry_loses_nothing);
    WCX_RUN(&t, source_without_outputs_queues_nothing);
    WCX_RUN(&t, stream_configuration_errors_are_one_error_transaction);
    WCX_RUN(&t, failed_producer_drains_nothing);
    WCX_RUN(&t, picky_reader_labels_its_input);
    WCX_RUN(&t, tlp_echo_labels_each_record);
    WCX_RUN(&t, feed_record_need_more_slots_retry);
    WCX_RUN(&t, broken_records_are_contained);
    WCX_RUN(&t, record_order_and_misuse);
    WCX_RUN(&t, chain_of_three_by_hand);
    return wcx_test_finish(&t);
}
