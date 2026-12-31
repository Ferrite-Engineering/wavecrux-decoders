// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// Test plugin for typed record streams (ABI 1.4): the end of a chain inside
// this repository. Built and tested by wcx_add_decoder like a real decoder.
//
// test.pcie_tlp_echo    reads `pcie.tlp` v1 (docs/streams/pcie.tlp.md) on
//                       input `tlp` (required) and `peer` (optional) and
//                       emits one transaction per record:
//                         label  "<input> seq=<seq> len=<bytes>" plus
//                                " error" when WC_RECORD_ERROR is set and
//                                " replay" when `replay` is true
//                         fields {"input", "seq", "length", "bytes" (0x hex),
//                                "replay", "note" (only when present)}
//                       `note` is an optional string field no producer of
//                       pcie.tlp declares, so it always arrives absent: the
//                       echo proves an absent optional field is handled.
//                       is_error is the record's WC_RECORD_ERROR.
//
// test.counter_source   signals clk (1) and data (8). Per rising edge, at the
//                       sample point before the edge: one transaction
//                       "V=<data hex>" and `burst` records on output `count`
//                       (`test.counter` v1: value = data, edge = the edge
//                       number from 1, tag = parameter `tag`), all at the
//                       edge time to the edge time + 1 fs. `burst` (1..65)
//                       drives drain_records' NEED_MORE_SLOTS. The class's
//                       records ceiling is 64, so `burst` 65 stops the
//                       decoder at an edge's 65th record ("more than 64
//                       records from one call; decoding stopped"): the
//                       failed-producer tests use it.
//
// test.counter_relay    reads `test.counter` v1 on input `in` (fields value
//                       and edge) and produces `test.counter` v1 on output
//                       `out`: value + 1, the same edge, tag "relay", the
//                       same times. One transaction per record, "in:<value>",
//                       is_error copied from the record. Its output declares
//                       `tag` optional (it always sets it), so the binding
//                       tests have a producer whose field is optional.
//
// test.counter_picky    reads `test.counter` v1 on four optional inputs,
//                       each declaring one field the producers do not
//                       provide as declared, for the binding refusals of
//                       the ABI header ("streams") and the open core's
//                       decoder_chain.dart streamMismatch:
//                         as_string   `value` as a string (type differs)
//                         other_unit  `edge` in unit "cycle" (unit differs)
//                         needs_tag   `tag` required (optional in the relay)
//                         needs_seq   `seq` required (no producer has it)
//                       One transaction per record, labelled with its
//                       input's name.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wavecrux_decoder.h"
#include "wcx/arena.h"
#include "wcx/decoder.h"
#include "wcx/edge.h"
#include "wcx/json_writer.h"
#include "wcx/sample.h"
#include "wcx/str.h"

// ── test.pcie_tlp_echo ──────────────────────────────────────────────────────

enum { TLP_IN_TLP, TLP_IN_PEER, TLP_IN_COUNT };
enum { TLP_F_BYTES, TLP_F_SEQ, TLP_F_REPLAY, TLP_F_NOTE, TLP_F_COUNT };

// Bytes shown in `bytes`: a 4-DW header and 4 DW of data is enough to see.
#define TLP_ECHO_MAX_SHOWN 32u

static const wcx_field_spec k_tlp_fields[TLP_F_COUNT] = {
    {"bytes", WCX_FIELD_BYTES, false, NULL},
    {"seq", WCX_FIELD_U64, false, NULL},
    {"replay", WCX_FIELD_BOOL, false, NULL},
    {"note", WCX_FIELD_STRING, true, NULL},
};

static const wcx_stream_spec k_tlp_inputs[TLP_IN_COUNT] = {
    {"tlp", "pcie.tlp", 1, k_tlp_fields, TLP_F_COUNT, false},
    {"peer", "pcie.tlp", 1, k_tlp_fields, TLP_F_COUNT, true},
};

#define TLP_FIELDS_JSON                                                                        \
    "\"fields\":[{\"name\":\"bytes\",\"type\":\"bytes\"},{\"name\":\"seq\",\"type\":\"u64\"}," \
    "{\"name\":\"replay\",\"type\":\"bool\"},"                                                 \
    "{\"name\":\"note\",\"type\":\"string\",\"optional\":true}]"

static const char k_tlp_manifest[] =
    "{\"description\":\"Test plugin: one transaction per pcie.tlp record.\","
    "\"category\":\"userPlugin\",\"parameters\":[],"
    "\"inputs\":["
    "{\"name\":\"tlp\",\"stream\":\"pcie.tlp\",\"version\":1,\"display_name\":"
    "\"TLPs\"," TLP_FIELDS_JSON "},"
    "{\"name\":\"peer\",\"stream\":\"pcie.tlp\",\"version\":1,\"optional\":true," TLP_FIELDS_JSON
    "}]}";

static void tlp_record(wcx_decoder *d, void *state, const wcx_record_view *r) {
    (void)state;
    wcx_arena *a = wcx_decoder_arena(d);
    const uint8_t *bytes = NULL;
    size_t len = 0;
    uint64_t seq = 0;
    bool replay = false;
    if (!wcx_value_bytes(r, TLP_F_BYTES, &bytes, &len) || !wcx_value_u64(r, TLP_F_SEQ, &seq) ||
        !wcx_value_bool(r, TLP_F_REPLAY, &replay)) {
        wcx_decoder_fail(d, "internal decoder error: a checked record lost a field");
        return;
    }
    const char *input = k_tlp_inputs[r->input < TLP_IN_COUNT ? r->input : 0].name;
    char hex[2u * TLP_ECHO_MAX_SHOWN + 3u] = "0x";
    const size_t shown = len < TLP_ECHO_MAX_SHOWN ? len : TLP_ECHO_MAX_SHOWN;
    static const char k_digits[] = "0123456789abcdef";
    for (size_t i = 0; i < shown; i++) {
        hex[2u + 2u * i] = k_digits[bytes[i] >> 4u];
        hex[3u + 2u * i] = k_digits[bytes[i] & 0x0Fu];
    }
    hex[2u + 2u * shown] = '\0';
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "input", input);
    wcx_json_add_u64(&j, "seq", seq);
    wcx_json_add_u64(&j, "length", len);
    wcx_json_add_str(&j, "bytes", hex);
    wcx_json_add_bool(&j, "replay", replay);
    const char *note = NULL;
    size_t note_len = 0;
    if (wcx_value_string(r, TLP_F_NOTE, &note, &note_len)) {
        wcx_json_add_strn(&j, "note", note, note_len);
    }
    (void)wcx_emit(d, r->start_fs, r->end_fs,
                   wcx_arena_printf(a, "%s seq=%llu len=%lu%s%s", input, (unsigned long long)seq,
                                    (unsigned long)len, r->is_error ? " error" : "",
                                    replay ? " replay" : ""),
                   wcx_json_end(&j), r->is_error);
}

static WcDecoderHandle tlp_create(const char *config_json);

static const wcx_decoder_class k_tlp_class = {
    .id = "test.pcie_tlp_echo",
    .display_name = "Test TLP echo",
    .manifest_json = k_tlp_manifest,
    .max_transactions_per_call = 1, // one per record
    .create = tlp_create,
    .inputs = k_tlp_inputs,
    .input_count = TLP_IN_COUNT,
    .on_record = tlp_record,
};

static WcDecoderHandle tlp_create(const char *config_json) {
    return wcx_decoder_create(&k_tlp_class, config_json);
}

// ── test.counter (shared by source and relay) ──────────────────────────────

enum { CNT_F_VALUE, CNT_F_EDGE, CNT_F_TAG, CNT_F_COUNT };

static const wcx_field_spec k_counter_fields[CNT_F_COUNT] = {
    {"value", WCX_FIELD_U64, false, NULL},
    {"edge", WCX_FIELD_U64, false, "edge"},
    {"tag", WCX_FIELD_STRING, false, NULL},
};

#define COUNTER_FIELDS_JSON                                   \
    "\"fields\":[{\"name\":\"value\",\"type\":\"u64\"},"      \
    "{\"name\":\"edge\",\"type\":\"u64\",\"unit\":\"edge\"}," \
    "{\"name\":\"tag\",\"type\":\"string\",\"description\":\"Free text\"}]"

// ── test.counter_source ─────────────────────────────────────────────────────

enum { SRC_SIG_CLK, SRC_SIG_DATA, SRC_SIG_COUNT };

#define SRC_MAX_RECORDS 64                    // the class's records ceiling
#define SRC_MAX_BURST   (SRC_MAX_RECORDS + 1) // one past it: the failed-producer tests
#define SRC_TAG_CAP     32

static const wcx_signal_spec k_src_signals[SRC_SIG_COUNT] = {{"clk", 1, false}, {"data", 8, false}};

static const wcx_stream_spec k_src_outputs[] = {
    {"count", "test.counter", 1, k_counter_fields, CNT_F_COUNT, false},
};

static const char k_src_manifest[] =
    "{\"description\":\"Test plugin: one test.counter record per rising clock edge.\","
    "\"signals\":[{\"name\":\"clk\"},{\"name\":\"data\",\"bit_width\":8}],"
    "\"parameters\":[{\"name\":\"burst\",\"kind\":\"int\",\"default\":1},"
    "{\"name\":\"tag\",\"kind\":\"string\",\"default\":\"src\"}],"
    "\"outputs\":[{\"name\":\"count\",\"stream\":\"test.counter\",\"version\":"
    "1," COUNTER_FIELDS_JSON "}]}";

typedef struct src_state {
    wcx_edge clk;
    int64_t burst;
    char tag[SRC_TAG_CAP];
    uint64_t edges;
} src_state;

static bool src_init(wcx_decoder *d, void *state) {
    src_state *st = state;
    if (!wcx_param_int(d, "burst", 1, 1, SRC_MAX_BURST, &st->burst) ||
        !wcx_param_string(d, "tag", "src", st->tag, sizeof st->tag)) {
        return false;
    }
    if (!wcx_edge_init(&st->clk, wcx_decoder_layout(d), SRC_SIG_CLK, WCX_SAMPLE_BEFORE_EDGE)) {
        wcx_decoder_fail(d, "out of memory starting the decoder");
        return false;
    }
    return true;
}

static void src_sample(wcx_decoder *d, void *state, const wcx_sample *s) {
    src_state *st = state;
    if (wcx_edge_step(&st->clk, s->timestamp_fs, s->bits) != WCX_EDGE_RISING) {
        return;
    }
    st->edges++;
    uint64_t data = 0;
    bool unknown = false;
    WCX_IGNORE(wcx_sample_read(s->layout, wcx_edge_data(&st->clk), SRC_SIG_DATA, &data, &unknown));
    char hex[WCX_FMT_HEX_CAP] = {0};
    (void)wcx_fmt_hex(hex, data, 2);
    wcx_arena *a = wcx_decoder_arena(d);
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_u64(&j, "edge", st->edges);
    (void)wcx_emit(d, s->timestamp_fs, s->timestamp_fs + 1u, wcx_arena_printf(a, "V=%s", hex),
                   wcx_json_end(&j), unknown);
    for (int64_t b = 0; b < st->burst; b++) {
        if (!wcx_record_begin(d, 0)) {
            return; // not requested
        }
        wcx_record_u64(d, CNT_F_VALUE, data);
        wcx_record_u64(d, CNT_F_EDGE, st->edges);
        wcx_record_string(d, CNT_F_TAG, st->tag);
        WCX_IGNORE(wcx_record_end(d, s->timestamp_fs, s->timestamp_fs + 1u, unknown));
    }
}

static void src_fini(wcx_decoder *d, void *state) {
    (void)d;
    src_state *st = state;
    wcx_edge_free(&st->clk);
}

static WcDecoderHandle src_create(const char *config_json);

static const wcx_decoder_class k_src_class = {
    .id = "test.counter_source",
    .display_name = "Test counter source",
    .manifest_json = k_src_manifest,
    .signals = k_src_signals,
    .signal_count = SRC_SIG_COUNT,
    .state_size = sizeof(src_state),
    .max_transactions_per_call = 1, // one per rising edge, one edge per sample
    .init = src_init,
    .on_sample = src_sample,
    .fini = src_fini,
    .create = src_create,
    .outputs = k_src_outputs,
    .output_count = 1,
    .max_records_per_call = SRC_MAX_RECORDS,
};

static WcDecoderHandle src_create(const char *config_json) {
    return wcx_decoder_create(&k_src_class, config_json);
}

// ── test.counter_relay ──────────────────────────────────────────────────────

static const wcx_field_spec k_relay_in_fields[] = {
    {"value", WCX_FIELD_U64, false, NULL},
    {"edge", WCX_FIELD_U64, false, "edge"},
};

static const wcx_stream_spec k_relay_inputs[] = {
    {"in", "test.counter", 1, k_relay_in_fields, 2, false},
};

// The source's fields, with `tag` declared optional.
static const wcx_field_spec k_relay_out_fields[CNT_F_COUNT] = {
    {"value", WCX_FIELD_U64, false, NULL},
    {"edge", WCX_FIELD_U64, false, "edge"},
    {"tag", WCX_FIELD_STRING, true, NULL},
};

static const wcx_stream_spec k_relay_outputs[] = {
    {"out", "test.counter", 1, k_relay_out_fields, CNT_F_COUNT, false},
};

static const char k_relay_manifest[] =
    "{\"description\":\"Test plugin: adds one to every test.counter value.\","
    "\"parameters\":[],"
    "\"inputs\":[{\"name\":\"in\",\"stream\":\"test.counter\",\"version\":1,"
    "\"fields\":[{\"name\":\"value\",\"type\":\"u64\"},"
    "{\"name\":\"edge\",\"type\":\"u64\",\"unit\":\"edge\"}]}],"
    "\"outputs\":[{\"name\":\"out\",\"stream\":\"test.counter\",\"version\":1,"
    "\"fields\":[{\"name\":\"value\",\"type\":\"u64\"},"
    "{\"name\":\"edge\",\"type\":\"u64\",\"unit\":\"edge\"},"
    "{\"name\":\"tag\",\"type\":\"string\",\"optional\":true}]}]}";

static void relay_record(wcx_decoder *d, void *state, const wcx_record_view *r) {
    (void)state;
    uint64_t value = 0;
    uint64_t edge = 0;
    if (!wcx_value_u64(r, 0, &value) || !wcx_value_u64(r, 1, &edge)) {
        wcx_decoder_fail(d, "internal decoder error: a checked record lost a field");
        return;
    }
    wcx_arena *a = wcx_decoder_arena(d);
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_u64(&j, "edge", edge);
    (void)wcx_emit(d, r->start_fs, r->end_fs,
                   wcx_arena_printf(a, "in:%llu", (unsigned long long)value), wcx_json_end(&j),
                   r->is_error);
    if (wcx_record_begin(d, 0)) {
        wcx_record_u64(d, CNT_F_VALUE, value + 1u);
        wcx_record_u64(d, CNT_F_EDGE, edge);
        wcx_record_string(d, CNT_F_TAG, "relay");
        WCX_IGNORE(wcx_record_end(d, r->start_fs, r->end_fs, r->is_error));
    }
}

static WcDecoderHandle relay_create(const char *config_json);

static const wcx_decoder_class k_relay_class = {
    .id = "test.counter_relay",
    .display_name = "Test counter relay",
    .manifest_json = k_relay_manifest,
    .max_transactions_per_call = 1, // one per record
    .create = relay_create,
    .outputs = k_relay_outputs,
    .output_count = 1,
    .inputs = k_relay_inputs,
    .input_count = 1,
    .on_record = relay_record,
    .max_records_per_call = 1, // one per record
};

static WcDecoderHandle relay_create(const char *config_json) {
    return wcx_decoder_create(&k_relay_class, config_json);
}

// ── test.counter_picky ──────────────────────────────────────────────────────

static const wcx_field_spec k_picky_as_string[] = {{"value", WCX_FIELD_STRING, false, NULL}};
static const wcx_field_spec k_picky_other_unit[] = {{"edge", WCX_FIELD_U64, false, "cycle"}};
static const wcx_field_spec k_picky_needs_tag[] = {{"tag", WCX_FIELD_STRING, false, NULL}};
static const wcx_field_spec k_picky_needs_seq[] = {{"seq", WCX_FIELD_U64, false, NULL}};

static const wcx_stream_spec k_picky_inputs[] = {
    {"as_string", "test.counter", 1, k_picky_as_string, 1, true},
    {"other_unit", "test.counter", 1, k_picky_other_unit, 1, true},
    {"needs_tag", "test.counter", 1, k_picky_needs_tag, 1, true},
    {"needs_seq", "test.counter", 1, k_picky_needs_seq, 1, true},
};

#define PICKY_PORT "\"stream\":\"test.counter\",\"version\":1,\"optional\":true,\"fields\":"

static const char k_picky_manifest[] =
    "{\"description\":\"Test plugin: inputs no test.counter producer can feed.\","
    "\"parameters\":[],\"inputs\":["
    "{\"name\":\"as_string\"," PICKY_PORT "[{\"name\":\"value\",\"type\":\"string\"}]},"
    "{\"name\":\"other_unit\"," PICKY_PORT
    "[{\"name\":\"edge\",\"type\":\"u64\",\"unit\":\"cycle\"}]},"
    "{\"name\":\"needs_tag\"," PICKY_PORT "[{\"name\":\"tag\",\"type\":\"string\"}]},"
    "{\"name\":\"needs_seq\"," PICKY_PORT "[{\"name\":\"seq\",\"type\":\"u64\"}]}]}";

static void picky_record(wcx_decoder *d, void *state, const wcx_record_view *r) {
    (void)state;
    const size_t n = sizeof k_picky_inputs / sizeof k_picky_inputs[0];
    (void)wcx_emit(d, r->start_fs, r->end_fs, k_picky_inputs[r->input < n ? r->input : 0].name,
                   "{}", r->is_error);
}

static WcDecoderHandle picky_create(const char *config_json);

static const wcx_decoder_class k_picky_class = {
    .id = "test.counter_picky",
    .display_name = "Test picky counter reader",
    .manifest_json = k_picky_manifest,
    .max_transactions_per_call = 1, // one per record
    .create = picky_create,
    .inputs = k_picky_inputs,
    .input_count = sizeof k_picky_inputs / sizeof k_picky_inputs[0],
    .on_record = picky_record,
};

static WcDecoderHandle picky_create(const char *config_json) {
    return wcx_decoder_create(&k_picky_class, config_json);
}

// ── entry points ────────────────────────────────────────────────────────────

static const wcx_decoder_class *const k_classes[] = {&k_tlp_class, &k_src_class, &k_relay_class,
                                                     &k_picky_class};

WCX_PLUGIN("WaveCrux decoders stream test plugin", "Test fixture; not for use in WaveCrux.",
           k_classes)
