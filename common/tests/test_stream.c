// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// wcx/stream.h: the reader's accessors, the record checks (the host's
// _copyValue rules, wavecrux_decoder.h "streams") and the producer's queue
// against the drain_records contract.

#include <string.h>

#include "wcx/stream.h"
#include "wcx/test.h"

static const wcx_field_spec k_fields[] = {
    {"u", WCX_FIELD_U64, false, NULL},    {"i", WCX_FIELD_I64, false, NULL},
    {"b", WCX_FIELD_BOOL, false, NULL},   {"by", WCX_FIELD_BYTES, false, NULL},
    {"s", WCX_FIELD_STRING, false, NULL}, {"opt", WCX_FIELD_U64, true, NULL},
};
static const wcx_stream_spec k_in = {"in", "t.s", 1, k_fields, 6, false};

typedef struct rec6 {
    WcValue v[6];
    WcRecord r;
} rec6;

static void make(rec6 *x) {
    static const uint8_t bytes[3] = {0xDE, 0xAD, 0x01};
    memset(x, 0, sizeof *x);
    x->v[0].kind = WC_VALUE_U64;
    x->v[0].u64 = UINT64_MAX;
    x->v[1].kind = WC_VALUE_I64;
    x->v[1].u64 = UINT64_MAX; // -1 in two's complement
    x->v[2].kind = WC_VALUE_BOOL;
    x->v[2].u64 = 1;
    x->v[3].kind = WC_VALUE_BYTES;
    x->v[3].ptr = bytes;
    x->v[3].len = 3;
    x->v[4].kind = WC_VALUE_STRING;
    x->v[4].ptr = (const uint8_t *)"h\xC3\xA9";
    x->v[4].len = 3;
    x->v[5].kind = WC_VALUE_ABSENT;
    x->r.values = x->v;
    x->r.value_count = 6;
}

WCX_TEST(accessors_check_kind_and_index) {
    rec6 x;
    make(&x);
    const wcx_record_view r = {1, 2, 0, false, x.v, 6};
    uint64_t u = 0;
    int64_t i = 0;
    bool b = false;
    const uint8_t *by = NULL;
    const char *s = NULL;
    size_t len = 0;
    WCX_CHECK(wcx_value_u64(&r, 0, &u));
    WCX_CHECK_EQ_U64(u, UINT64_MAX);
    WCX_CHECK(wcx_value_i64(&r, 1, &i));
    WCX_CHECK_EQ_I64(i, -1);
    WCX_CHECK(wcx_value_bool(&r, 2, &b));
    WCX_CHECK(b);
    WCX_CHECK(wcx_value_bytes(&r, 3, &by, &len));
    WCX_CHECK_EQ_U64(len, 3);
    WCX_CHECK_EQ_U64(by[1], 0xAD);
    WCX_CHECK(wcx_value_string(&r, 4, &s, &len));
    WCX_CHECK_EQ_U64(len, 3);
    WCX_CHECK(wcx_value_absent(&r, 5));
    WCX_CHECK(!wcx_value_absent(&r, 0));
    WCX_CHECK(wcx_value_absent(&r, 6)); // out of range counts as absent
    // Wrong kind, absent and out of range leave the output untouched.
    u = 7;
    WCX_CHECK(!wcx_value_u64(&r, 1, &u));
    WCX_CHECK(!wcx_value_u64(&r, 5, &u));
    WCX_CHECK(!wcx_value_u64(&r, 6, &u));
    WCX_CHECK_EQ_U64(u, 7);
    WCX_CHECK(!wcx_value_i64(&r, 0, &i));
    WCX_CHECK(!wcx_value_bool(&r, 0, &b));
    WCX_CHECK(!wcx_value_bytes(&r, 4, &by, &len));
    WCX_CHECK(!wcx_value_string(&r, 3, &s, &len));
    WCX_CHECK(!wcx_value_u64(NULL, 0, &u));
    WCX_CHECK(!wcx_value_u64(&r, 0, NULL));
    WCX_CHECK(wcx_value_absent(NULL, 0));
    // An empty string reads as "" even with a NULL pointer.
    x.v[4].ptr = NULL;
    x.v[4].len = 0;
    WCX_CHECK(wcx_value_string(&r, 4, &s, &len));
    WCX_CHECK_STR_EQ(s, "");
    WCX_CHECK_EQ_U64(len, 0);
}

WCX_TEST(record_check_follows_the_host) {
    rec6 x;
    wcx_error err = {{0}};
    make(&x);
    WCX_CHECK(wcx_record_check(&k_in, &x.r, &err));
    // An optional field may be absent; a present one is checked like any.
    x.v[5].kind = WC_VALUE_U64;
    WCX_CHECK(wcx_record_check(&k_in, &x.r, &err));
    x.v[5].kind = WC_VALUE_BOOL;
    WCX_CHECK(!wcx_record_check(&k_in, &x.r, &err));
    WCX_CHECK_STR_EQ(err.msg, "record field \"opt\" has value kind 3, expected 1");
    make(&x);
    x.v[3].len = WCX_MAX_VALUE_BYTES + 1u;
    WCX_CHECK(!wcx_record_check(&k_in, &x.r, &err));
    WCX_CHECK_STR_EQ(err.msg, "record field \"by\" is longer than 16777216 bytes");
    make(&x);
    x.v[3].len = WCX_MAX_VALUE_BYTES; // the limit itself is allowed
    x.v[3].ptr = (const uint8_t *)&x; // never read for BYTES
    WCX_CHECK(wcx_record_check(&k_in, &x.r, &err));
    make(&x);
    x.v[0]._reserved0 = 1;
    WCX_CHECK(!wcx_record_check(&k_in, &x.r, &err));
    WCX_CHECK_STR_EQ(err.msg, "record field \"u\" has a non-zero reserved word");
    make(&x);
    x.r.values = NULL;
    WCX_CHECK(!wcx_record_check(&k_in, &x.r, &err));
    WCX_CHECK_STR_EQ(err.msg, "a record on input \"in\" has its values at NULL");
    WCX_CHECK(!wcx_record_check(NULL, &x.r, &err));
    WCX_CHECK(!wcx_record_check(&k_in, NULL, &err));
    WCX_CHECK_STR_EQ(err.msg, "the host passed no record");
}

static const char k_text[] = "abc";

WCX_TEST(queue_drain_contract) {
    wcx_record_queue q;
    WCX_REQUIRE(wcx_record_queue_init(&q, 2, 2, 64, 256));
    wcx_record_queue_begin(&q);
    WcValue *v = wcx_record_queue_open(&q, 1, 2);
    WCX_REQUIRE(v != NULL);
    WCX_CHECK_EQ_U64(v[0].kind, WC_VALUE_ABSENT);
    WCX_CHECK(wcx_record_queue_open(&q, 1, 2) == NULL); // one open at a time
    v[0].kind = WC_VALUE_STRING;
    v[0].ptr = wcx_record_queue_copy(&q, k_text, 3);
    v[0].len = 3;
    WCX_REQUIRE(v[0].ptr != NULL);
    WCX_CHECK(v[0].ptr != (const uint8_t *)k_text); // a copy
    WCX_CHECK(wcx_record_queue_copy(&q, NULL, 0) != NULL);
    WCX_CHECK(wcx_record_queue_copy(&q, NULL, 2) == NULL);
    wcx_record_queue_commit(&q, 5, 6, WC_RECORD_ERROR);
    // Opening with more fields than the queue was sized for fails.
    WCX_CHECK(wcx_record_queue_open(&q, 0, 3) == NULL);
    WCX_REQUIRE(wcx_record_queue_open(&q, 0, 0) != NULL);
    wcx_record_queue_commit(&q, 7, 8, 0);
    WCX_CHECK(wcx_record_queue_open(&q, 0, 0) == NULL); // full at the ceiling
    WcRecord out[2];
    size_t n = 1;
    WCX_CHECK_EQ_I64(wcx_record_queue_drain(&q, out, &n), WC_DECODER_NEED_MORE_SLOTS);
    WCX_CHECK_EQ_U64(n, 2);
    // The retry (begin keeps a pending batch) delivers both.
    wcx_record_queue_begin(&q);
    n = 2;
    WCX_CHECK_EQ_I64(wcx_record_queue_drain(&q, out, &n), WC_DECODER_OK);
    WCX_REQUIRE(n == 2);
    WCX_CHECK_EQ_U64(out[0].port, 1);
    WCX_CHECK_EQ_U64(out[0].flags, WC_RECORD_ERROR);
    WCX_CHECK_EQ_U64(out[0].start_fs, 5);
    WCX_CHECK_MEM_EQ(out[0].values[0].ptr, "abc", 3);
    WCX_CHECK(out[1].values == NULL && out[1].value_count == 0);
    // The delivered batch stays valid until the next call begins.
    WCX_CHECK_MEM_EQ(out[0].values[0].ptr, "abc", 3);
    wcx_record_queue_begin(&q);
    n = 2;
    WCX_CHECK_EQ_I64(wcx_record_queue_drain(&q, out, &n), WC_DECODER_OK);
    WCX_CHECK_EQ_U64(n, 0);
    // A cancelled record is not delivered.
    WCX_REQUIRE(wcx_record_queue_open(&q, 0, 1) != NULL);
    wcx_record_queue_cancel(&q);
    n = 2;
    WCX_CHECK_EQ_I64(wcx_record_queue_drain(&q, NULL, &n), WC_DECODER_OK);
    WCX_CHECK_EQ_U64(n, 0);
    WCX_CHECK_EQ_I64(wcx_record_queue_drain(&q, out, NULL), WC_DECODER_ERR);
    WCX_CHECK_EQ_I64(wcx_record_queue_drain(NULL, out, &n), WC_DECODER_ERR);
    wcx_record_queue_free(&q);
    wcx_record_queue_free(&q); // twice is safe
    wcx_record_queue_free(NULL);
}

WCX_TEST(queue_arena_is_bounded) {
    wcx_record_queue q;
    WCX_REQUIRE(wcx_record_queue_init(&q, 4, 1, 32, 32));
    wcx_record_queue_begin(&q);
    WCX_REQUIRE(wcx_record_queue_open(&q, 0, 1) != NULL);
    uint8_t big[64] = {0};
    WCX_CHECK(wcx_record_queue_copy(&q, big, sizeof big) == NULL);
    WCX_CHECK(wcx_record_queue_copy(&q, big, 16) != NULL);
    wcx_record_queue_free(&q);
}

WCX_TEST(queue_init_rejects_bad_sizes) {
    wcx_record_queue q;
    WCX_CHECK(!wcx_record_queue_init(&q, 0, 1, 16, 16));
    WCX_CHECK(!wcx_record_queue_init(&q, 1, WCX_MAX_STREAM_FIELDS + 1u, 16, 16));
    WCX_CHECK(!wcx_record_queue_init(&q, 1, 1, 0, 16));
    WCX_CHECK(!wcx_record_queue_init(&q, 1, 1, 32, 16));
    WCX_CHECK(!wcx_record_queue_init(&q, SIZE_MAX, 2, 16, 16));
    WCX_CHECK(!wcx_record_queue_init(NULL, 1, 1, 16, 16));
    // Operations on an uninitialised (zeroed) queue do nothing.
    memset(&q, 0, sizeof q);
    wcx_record_queue_begin(&q);
    WCX_CHECK(wcx_record_queue_open(&q, 0, 0) == NULL);
    wcx_record_queue_commit(&q, 0, 0, 0);
    wcx_record_queue_cancel(NULL);
    WCX_CHECK(wcx_record_queue_copy(NULL, "x", 1) == NULL);
}

int main(void) {
    wcx_test t = WCX_TEST_INIT;
    WCX_RUN(&t, accessors_check_kind_and_index);
    WCX_RUN(&t, record_check_follows_the_host);
    WCX_RUN(&t, queue_drain_contract);
    WCX_RUN(&t, queue_arena_is_bounded);
    WCX_RUN(&t, queue_init_rejects_bad_sizes);
    return wcx_test_finish(&t);
}
