// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// Each rejected manifest corresponds to a FormatException or failed cast in
// WaveCrux's loader (lib/services/decoders/ffi/ffi_decoder_loader_io.dart,
// _adaptDefinition lines 578-622, _decodeBindings 624-659,
// _decodeParameters 661-698, _decodeEnumLabels 705-744,
// _parameterTypeOf 746-762, _decodeCategory/_decodeTier 776-796).

#include <string.h>

#include "wcx/manifest.h"
#include "wcx/str.h"
#include "wcx/test.h"

static bool parses(const char *json) {
    wcx_manifest m;
    const bool ok = wcx_manifest_parse(&m, json, NULL);
    wcx_manifest_free(&m);
    return ok;
}

WCX_TEST(full_manifest) {
    const char *json =
        "{\"description\":\"d\",\"category\":\"bus\",\"required_tier\":\"pro\","
        "\"signals\":[{\"name\":\"clk\"},{\"name\":\"data\",\"bit_width\":8,\"description\":\"x\"}]"
        ","
        "\"optional_signals\":[{\"name\":\"valid\",\"bit_width\":null}],"
        "\"parameters\":[{\"name\":\"mode\",\"kind\":\"enumeration\",\"default\":\"a\","
        "\"enum_values\":[\"a\",\"b\"],\"enum_labels\":[\"A\",\"B\"]},"
        "{\"name\":\"n\",\"kind\":\"integer\"},{\"name\":\"f\",\"kind\":\"boolean\",\"default\":"
        "null},"
        "{\"name\":\"s\",\"kind\":\"string\",\"display_name\":\"S\"}]}";
    wcx_manifest m;
    wcx_error err = {{0}};
    WCX_REQUIRE(wcx_manifest_parse(&m, json, &err));
    WCX_CHECK_EQ_U64(m.signal_count, 3);
    WCX_CHECK_EQ_U64(m.signals[0].bit_width, 1); // absent -> 1
    WCX_CHECK_EQ_U64(m.signals[1].bit_width, 8);
    WCX_CHECK(m.signals[2].optional);
    WCX_CHECK_EQ_U64(m.signals[2].bit_width, 1); // null -> 1
    WCX_CHECK_EQ_U64(m.param_count, 4);
    WCX_CHECK_EQ_U64(m.params[0].kind, WCX_PARAM_ENUM);
    WCX_CHECK_EQ_U64(m.params[1].kind, WCX_PARAM_INT);
    WCX_CHECK_EQ_U64(m.params[2].kind, WCX_PARAM_BOOL);
    WCX_CHECK_EQ_U64(m.params[2].default_value, WCX_JSON_NONE);
    WCX_CHECK_EQ_U64(m.params[3].kind, WCX_PARAM_STRING);
    WCX_CHECK_EQ_U64(wcx_manifest_find_signal(&m, "data"), 1);
    WCX_CHECK_EQ_U64(wcx_manifest_find_signal(&m, "nope"), WCX_JSON_NONE);
    WCX_CHECK_EQ_U64(wcx_manifest_find_param(&m, "s"), 3);
    WCX_CHECK_EQ_U64(wcx_manifest_find_param(&m, "zz"), WCX_JSON_NONE);
    char name[16] = {0};
    WCX_CHECK(wcx_manifest_text(&m, m.signals[2].name, name, sizeof name));
    WCX_CHECK_STR_EQ(name, "valid");

    const wcx_signal_spec good[] = {{"clk", 1, false}, {"data", 8, false}, {"valid", 1, true}};
    WCX_CHECK(wcx_manifest_check_signals(&m, good, 3, &err));
    const wcx_signal_spec bad_width[] = {{"clk", 1, false}, {"data", 7, false}, {"valid", 1, true}};
    WCX_CHECK(!wcx_manifest_check_signals(&m, bad_width, 3, &err));
    WCX_CHECK_STR_EQ(err.msg, "decoder signal table entry 1 does not match manifest signal "
                              "\"data\" (8 bits)");
    const wcx_signal_spec bad_opt[] = {{"clk", 1, false}, {"data", 8, false}, {"valid", 1, false}};
    WCX_CHECK(!wcx_manifest_check_signals(&m, bad_opt, 3, &err));
    WCX_CHECK(!wcx_manifest_check_signals(&m, good, 2, &err));
    wcx_manifest_free(&m);
}

WCX_TEST(auto_bind_names) {
    const char *json = "{\"signals\":[{\"name\":\"clk\"},{\"name\":\"k\",\"auto_bind\":"
                       "{\"aliases\":[\"data_k\"],\"suffixes\":[\"_data_k\",\"_k\"]}}],"
                       "\"optional_signals\":[{\"name\":\"v\",\"auto_bind\":{\"aliases\":null}},"
                       "{\"name\":\"w\",\"auto_bind\":null}]}";
    wcx_manifest m;
    wcx_error err = {{0}};
    WCX_REQUIRE(wcx_manifest_parse(&m, json, &err));
    WCX_REQUIRE(m.signal_count == 4);
    WCX_CHECK_EQ_U64(m.signals[0].auto_bind, WCX_JSON_NONE);
    WCX_CHECK_EQ_U64(m.signals[3].auto_bind, WCX_JSON_NONE); // null -> absent
    const size_t ab = m.signals[1].auto_bind;
    WCX_REQUIRE(ab != WCX_JSON_NONE);
    const size_t suffixes = wcx_jdoc_member(&m.doc, ab, "suffixes");
    WCX_REQUIRE(suffixes != WCX_JSON_NONE);
    WCX_CHECK_EQ_U64(m.doc.toks[suffixes].size, 2);
    WCX_CHECK(wcx_jdoc_string_equals(&m.doc, suffixes + 1, "_data_k"));
    WCX_CHECK(m.signals[2].auto_bind != WCX_JSON_NONE);
    wcx_manifest_free(&m);
}

WCX_TEST(minimal_manifests) {
    WCX_CHECK(parses("{}"));
    WCX_CHECK(parses("{\"signals\":null,\"parameters\":null}"));
    WCX_CHECK(parses("{\"signals\":[{\"name\":\"a\",\"bit_width\":0}]}")); // loader accepts 0
    WCX_CHECK(parses("{\"parameters\":[{\"name\":\"e\",\"kind\":\"enum\","
                     "\"enum_labels\":{\"x\":\"X\"}}]}"));
}

static const char k_label_count_mismatch[] =
    "{\"parameters\":[{\"name\":\"p\",\"kind\":\"enum\",\"enum_values\":[\"a\"],"
    "\"enum_labels\":[\"A\",\"B\"]}]}";

WCX_TEST(rejects_what_the_loader_rejects) {
    static const char *const bad[] = {
        "[]",
        "{\"signals\":{}}",
        "{\"signals\":[1]}",
        "{\"signals\":[{}]}",
        "{\"signals\":[{\"name\":\"\"}]}",
        "{\"signals\":[{\"name\":5}]}",
        "{\"signals\":[{\"name\":\"a\",\"bit_width\":\"8\"}]}",
        "{\"signals\":[{\"name\":\"a\",\"bit_width\":1.0}]}",
        "{\"signals\":[{\"name\":\"a\",\"description\":3}]}",
        "{\"optional_signals\":\"x\"}",
        "{\"parameters\":{}}",
        "{\"parameters\":[{\"name\":\"p\"}]}",
        "{\"parameters\":[{\"name\":\"p\",\"kind\":\"float\"}]}",
        "{\"parameters\":[{\"name\":\"p\",\"kind\":7}]}",
        "{\"parameters\":[{\"kind\":\"int\"}]}",
        "{\"parameters\":[{\"name\":\"p\",\"kind\":\"enum\",\"enum_values\":\"a\"}]}",
        "{\"parameters\":[{\"name\":\"p\",\"kind\":\"enum\",\"enum_values\":[1]}]}",
        k_label_count_mismatch,
        "{\"parameters\":[{\"name\":\"p\",\"kind\":\"enum\",\"enum_labels\":[\"A\"]}]}",
        "{\"parameters\":[{\"name\":\"p\",\"kind\":\"enum\",\"enum_labels\":{\"a\":1}}]}",
        "{\"parameters\":[{\"name\":\"p\",\"kind\":\"enum\",\"enum_labels\":5}]}",
        "{\"parameters\":[{\"name\":\"p\",\"kind\":\"int\",\"display_name\":[]}]}",
        "{\"category\":1}",
        "{\"required_tier\":true}",
        "{\"description\":{}}",
        "not json",
        "{\"signals\":[{\"name\":\"a\",\"bit_width\":-1}]}",
        "{\"signals\":[{\"name\":\"a\",\"bit_width\":5000}]}",
        // ABI 1.3 auto_bind: an object of arrays of non-empty strings.
        "{\"signals\":[{\"name\":\"a\",\"auto_bind\":[]}]}",
        "{\"signals\":[{\"name\":\"a\",\"auto_bind\":\"a_k\"}]}",
        "{\"signals\":[{\"name\":\"a\",\"auto_bind\":{\"aliases\":\"x\"}}]}",
        "{\"signals\":[{\"name\":\"a\",\"auto_bind\":{\"aliases\":[1]}}]}",
        "{\"signals\":[{\"name\":\"a\",\"auto_bind\":{\"suffixes\":[\"\"]}}]}",
        "{\"optional_signals\":[{\"name\":\"a\",\"auto_bind\":{\"suffixes\":{}}}]}",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (parses(bad[i])) {
            WCX_FAIL("accepted invalid manifest #%lu: %s", (unsigned long)i, bad[i]);
        }
    }
    wcx_manifest m;
    WCX_CHECK(!wcx_manifest_parse(&m, NULL, NULL));
    wcx_manifest_free(&m);
    WCX_CHECK(!wcx_manifest_parse(NULL, "{}", NULL));
}

WCX_TEST(too_many_signals) {
    char json[8192] = "{\"signals\":[";
    size_t used = strlen(json);
    for (unsigned i = 0; i <= WCX_MAX_SIGNALS; i++) {
        char entry[32] = {0};
        WCX_IGNORE(
            wcx_str_format(entry, sizeof entry, "%s{\"name\":\"s%u\"}", i == 0 ? "" : ",", i));
        memcpy(json + used, entry, strlen(entry) + 1u); /* keeps json terminated */
        used += strlen(entry);
    }
    memcpy(json + used, "]}", 3);
    WCX_CHECK(!parses(json));
}

// ── ABI 1.4 streams (_decodeStreamPorts, _decodeStreamFields) ────────────────

static const char k_streams_json[] =
    "{\"outputs\":[{\"name\":\"tlp\",\"stream\":\"pcie.tlp\",\"version\":1,\"fields\":["
    "{\"name\":\"bytes\",\"type\":\"bytes\"},"
    "{\"name\":\"seq\",\"type\":\"u64\",\"description\":\"d\",\"optional\":false},"
    "{\"name\":\"t\",\"type\":\"i64\",\"unit\":\"fs\"},"
    "{\"name\":\"ok\",\"type\":\"bool\",\"unit\":null,\"optional\":null},"
    "{\"name\":\"n2\",\"type\":\"string\",\"optional\":true}]},"
    "{\"name\":\"x_2\",\"stream\":\"a1.b_c.d\",\"version\":7,\"fields\":[]}],"
    "\"inputs\":null}";

WCX_TEST(stream_ports_parse) {
    wcx_manifest m;
    wcx_error err = {{0}};
    WCX_REQUIRE(wcx_manifest_parse(&m, k_streams_json, &err));
    WCX_REQUIRE(m.output_count == 2);
    WCX_CHECK_EQ_U64(m.input_count, 0);
    WCX_CHECK_EQ_U64(m.outputs[0].version, 1);
    WCX_CHECK_EQ_U64(m.outputs[0].field_count, 5);
    WCX_CHECK_EQ_U64(m.outputs[1].field_count, 0);
    WCX_CHECK_EQ_U64(m.outputs[1].version, 7);
    WCX_CHECK_EQ_U64(m.fields[0].type, WCX_FIELD_BYTES);
    WCX_CHECK_EQ_U64(m.fields[2].type, WCX_FIELD_I64);
    WCX_CHECK(wcx_jdoc_string_equals(&m.doc, m.fields[2].unit, "fs"));
    WCX_CHECK_EQ_U64(m.fields[3].unit, WCX_JSON_NONE); // null -> none
    WCX_CHECK(!m.fields[3].optional);                  // null -> false
    WCX_CHECK(m.fields[4].optional);

    static const wcx_field_spec fields[] = {
        {"bytes", WCX_FIELD_BYTES, false, NULL}, {"seq", WCX_FIELD_U64, false, NULL},
        {"t", WCX_FIELD_I64, false, "fs"},       {"ok", WCX_FIELD_BOOL, false, NULL},
        {"n2", WCX_FIELD_STRING, true, NULL},
    };
    wcx_stream_spec outs[] = {{"tlp", "pcie.tlp", 1, fields, 5, false},
                              {"x_2", "a1.b_c.d", 7, NULL, 0, false}};
    WCX_CHECK(wcx_manifest_check_streams(&m, outs, 2, NULL, 0, &err));
    // Every mismatch is refused: count, name, stream, version, a field's
    // name, type, unit (either way) and optional flag.
    WCX_CHECK(!wcx_manifest_check_streams(&m, outs, 1, NULL, 0, &err));
    WCX_CHECK_STR_EQ(err.msg, "decoder outputs table has 1 entries but its manifest declares 2");
    outs[1].name = "x_3";
    WCX_CHECK(!wcx_manifest_check_streams(&m, outs, 2, NULL, 0, &err));
    WCX_CHECK_STR_EQ(err.msg,
                     "decoder outputs table entry 1 does not match manifest entry \"x_2\"");
    outs[1].name = "x_2";
    outs[1].stream = "a1.b_c";
    WCX_CHECK(!wcx_manifest_check_streams(&m, outs, 2, NULL, 0, &err));
    outs[1].stream = "a1.b_c.d";
    outs[1].version = 8;
    WCX_CHECK(!wcx_manifest_check_streams(&m, outs, 2, NULL, 0, &err));
    outs[1].version = 7;
    // One field changed at a time: name, type, unit (both ways), optional.
    for (unsigned change = 0; change < 6u; change++) {
        wcx_field_spec changed[5];
        memcpy(changed, fields, sizeof changed);
        switch (change) {
            case 0:
                changed[1].name = "sequence";
                break;
            case 1:
                changed[1].type = WCX_FIELD_I64;
                break;
            case 2:
                changed[2].unit = "ps";
                break;
            case 3:
                changed[2].unit = NULL;
                break;
            case 4:
                changed[0].unit = "byte";
                break;
            default:
                changed[4].optional = false;
                break;
        }
        const wcx_stream_spec one[] = {{"tlp", "pcie.tlp", 1, changed, 5, false}, outs[1]};
        if (wcx_manifest_check_streams(&m, one, 2, NULL, 0, &err)) {
            WCX_FAIL("field change %u was accepted", change);
        }
    }
    WCX_CHECK(wcx_manifest_check_streams(&m, outs, 2, NULL, 0, &err));
    // An inputs table the manifest does not have.
    WCX_CHECK(!wcx_manifest_check_streams(&m, outs, 2, outs, 1, &err));
    WCX_CHECK_STR_EQ(err.msg, "decoder inputs table has 1 entries but its manifest declares 0");
    WCX_CHECK(!wcx_manifest_check_streams(NULL, outs, 2, NULL, 0, &err));
    wcx_manifest_free(&m);
}

WCX_TEST(stream_inputs_parse) {
    const char *json = "{\"parameters\":[],\"inputs\":["
                       "{\"name\":\"tlp\",\"stream\":\"pcie.tlp\",\"version\":1,"
                       "\"display_name\":\"TLPs\",\"fields\":[{\"name\":\"bytes\",\"type\":"
                       "\"bytes\"}]},"
                       "{\"name\":\"peer\",\"stream\":\"pcie.tlp\",\"version\":1,\"optional\":true,"
                       "\"fields\":[{\"name\":\"bytes\",\"type\":\"bytes\"}]}]}";
    wcx_manifest m;
    wcx_error err = {{0}};
    WCX_REQUIRE(wcx_manifest_parse(&m, json, &err));
    WCX_REQUIRE(m.input_count == 2);
    WCX_CHECK(!m.inputs[0].optional);
    WCX_CHECK(m.inputs[1].optional);
    WCX_CHECK_EQ_U64(m.inputs[1].first_field, 1);
    static const wcx_field_spec f[] = {{"bytes", WCX_FIELD_BYTES, false, NULL}};
    wcx_stream_spec in[] = {{"tlp", "pcie.tlp", 1, f, 1, false},
                            {"peer", "pcie.tlp", 1, f, 1, true}};
    WCX_CHECK(wcx_manifest_check_streams(&m, NULL, 0, in, 2, &err));
    in[1].optional = false;
    WCX_CHECK(!wcx_manifest_check_streams(&m, NULL, 0, in, 2, &err));
    WCX_CHECK_STR_EQ(err.msg,
                     "decoder inputs table entry 1 does not match manifest entry \"peer\"");
    wcx_manifest_free(&m);
}

WCX_TEST(stream_ports_reject_what_the_loader_rejects) {
#define PORT(body) "{\"outputs\":[" body "]}"
#define F_OK       "\"fields\":[{\"name\":\"a\",\"type\":\"u64\"}]"
    static const char *const bad[] = {
        "{\"outputs\":{}}",
        "{\"inputs\":\"x\"}",
        PORT("1"),
        PORT("{\"stream\":\"a.b\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"\",\"stream\":\"a.b\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"Tlp\",\"stream\":\"a.b\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"1x\",\"stream\":\"a.b\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"a-b\",\"stream\":\"a.b\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1," F_OK "},"
             "{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"ab\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\".a.b\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"a..b\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.B\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.1b\",\"version\":1," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":5,\"version\":1," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\"," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":0," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1.0," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":\"1\"," F_OK "}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":{}}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":[1]}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":[{\"type\":\"u64\"}]}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":[{\"name\":\"A\","
             "\"type\":\"u64\"}]}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":[{\"name\":\"a\","
             "\"type\":\"u64\"},{\"name\":\"a\",\"type\":\"bool\"}]}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":[{\"name\":\"a\","
             "\"type\":\"f64\"}]}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":[{\"name\":\"a\"}]}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":[{\"name\":\"a\","
             "\"type\":\"u64\",\"unit\":1}]}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":[{\"name\":\"a\","
             "\"type\":\"u64\",\"optional\":\"yes\"}]}"),
        PORT("{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":[{\"name\":\"a\","
             "\"type\":\"u64\",\"description\":2}]}"),
        "{\"inputs\":[{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"optional\":1," F_OK "}]}",
        "{\"inputs\":[{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"display_name\":[]," F_OK
        "}]}",
        // A decoder that declares inputs declares no signals.
        "{\"signals\":[{\"name\":\"clk\"}],\"inputs\":[{\"name\":\"t\",\"stream\":\"a.b\","
        "\"version\":1," F_OK "}]}",
        "{\"optional_signals\":[{\"name\":\"v\"}],\"inputs\":[{\"name\":\"t\",\"stream\":\"a.b\","
        "\"version\":1," F_OK "}]}",
    };
#undef PORT
#undef F_OK
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (parses(bad[i])) {
            WCX_FAIL("accepted invalid manifest #%lu: %s", (unsigned long)i, bad[i]);
        }
    }
    // An output and an input may share a name: the lists are separate.
    WCX_CHECK(parses("{\"outputs\":[{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,\"fields\":"
                     "[]}],\"inputs\":[{\"name\":\"t\",\"stream\":\"a.b\",\"version\":1,"
                     "\"fields\":[]}]}"));
}

WCX_TEST(too_many_ports) {
    char json[4096] = "{\"outputs\":[";
    size_t used = strlen(json);
    for (unsigned i = 0; i <= WCX_MAX_STREAM_PORTS; i++) {
        char entry[96] = {0};
        WCX_IGNORE(wcx_str_format(entry, sizeof entry,
                                  "%s{\"name\":\"o%u\",\"stream\":\"a.b\",\"version\":1,"
                                  "\"fields\":[]}",
                                  i == 0 ? "" : ",", i));
        memcpy(json + used, entry, strlen(entry) + 1u); /* keeps json terminated */
        used += strlen(entry);
    }
    memcpy(json + used, "]}", 3);
    WCX_CHECK(!parses(json));
}

int main(void) {
    wcx_test t = WCX_TEST_INIT;
    WCX_RUN(&t, full_manifest);
    WCX_RUN(&t, minimal_manifests);
    WCX_RUN(&t, auto_bind_names);
    WCX_RUN(&t, rejects_what_the_loader_rejects);
    WCX_RUN(&t, too_many_signals);
    WCX_RUN(&t, stream_ports_parse);
    WCX_RUN(&t, stream_inputs_parse);
    WCX_RUN(&t, stream_ports_reject_what_the_loader_rejects);
    WCX_RUN(&t, too_many_ports);
    return wcx_test_finish(&t);
}
