// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// Line references are to lib/services/decoders/ffi/ffi_decoder_loader_io.dart
// in the WaveCrux open core.

#include "wcx/manifest.h"

#include <stdlib.h>
#include <string.h>

#include "wcx/str.h"

#define NAME_CAP 256u

void wcx_manifest_free(wcx_manifest *m) {
    if (m == NULL) {
        return;
    }
    wcx_jdoc_free(&m->doc);
    free(m->text);
    memset(m, 0, sizeof *m);
}

bool wcx_manifest_text(const wcx_manifest *m, size_t tok, char *buf, size_t cap) {
    return m != NULL && wcx_jdoc_string(&m->doc, tok, buf, cap, NULL);
}

// A member that must be absent, null or a string (the loader's
// `as String?` casts, which throw on anything else).
static bool optional_string(const wcx_jdoc *d, size_t obj, const char *key) {
    const size_t tok = wcx_jdoc_member(d, obj, key);
    return tok == WCX_JSON_NONE || d->toks[tok].type == WCX_JT_NULL ||
           d->toks[tok].type == WCX_JT_STRING;
}

static size_t present(const wcx_jdoc *d, size_t obj, const char *key) {
    const size_t tok = wcx_jdoc_member(d, obj, key);
    if (tok != WCX_JSON_NONE && d->toks[tok].type == WCX_JT_NULL) {
        return WCX_JSON_NONE;
    }
    return tok;
}

static bool nonempty_name(const wcx_jdoc *d, size_t entry, size_t *name) {
    *name = wcx_jdoc_member(d, entry, "name");
    return *name != WCX_JSON_NONE && d->toks[*name].type == WCX_JT_STRING &&
           d->toks[*name].end > d->toks[*name].start;
}

// ABI 1.3 "auto_bind" lists (_decodeNameList): absent, null, or an array of
// non-empty strings.
static bool name_list(const wcx_jdoc *d, size_t obj, const char *key) {
    const size_t arr = present(d, obj, key);
    if (arr == WCX_JSON_NONE) {
        return true;
    }
    if (d->toks[arr].type != WCX_JT_ARRAY) {
        return false;
    }
    size_t e = arr + 1;
    for (uint32_t i = 0; i < d->toks[arr].size; i++, e = d->toks[e].next) {
        if (d->toks[e].type != WCX_JT_STRING || d->toks[e].end <= d->toks[e].start) {
            return false;
        }
    }
    return true;
}

// _decodeBindings (lines 624-659).
static bool parse_signals(wcx_manifest *m, const char *key, bool optional, wcx_error *err) {
    const wcx_jdoc *d = &m->doc;
    const size_t arr = present(d, 0, key);
    if (arr == WCX_JSON_NONE) {
        return true;
    }
    if (d->toks[arr].type != WCX_JT_ARRAY) {
        wcx_error_set(err, "manifest \"%s\" must be a JSON array", key);
        return false;
    }
    size_t e = arr + 1;
    for (uint32_t i = 0; i < d->toks[arr].size; i++, e = d->toks[e].next) {
        if (d->toks[e].type != WCX_JT_OBJECT) {
            wcx_error_set(err, "each manifest \"%s\" entry must be a JSON object", key);
            return false;
        }
        wcx_manifest_signal s = {0};
        s.optional = optional;
        if (!nonempty_name(d, e, &s.name)) {
            wcx_error_set(err, "a manifest \"%s\" entry is missing \"name\"", key);
            return false;
        }
        if (!optional_string(d, e, "description")) {
            wcx_error_set(err, "a manifest signal \"description\" must be a string");
            return false;
        }
        // ABI 1.3: an object whose "aliases" and "suffixes" are name lists.
        const size_t ab = present(d, e, "auto_bind");
        if (ab != WCX_JSON_NONE &&
            (d->toks[ab].type != WCX_JT_OBJECT || !name_list(d, ab, "aliases") ||
             !name_list(d, ab, "suffixes"))) {
            wcx_error_set(err, "a manifest signal \"auto_bind\" must be an object of string "
                               "arrays \"aliases\" and \"suffixes\"");
            return false;
        }
        s.auto_bind = ab;
        const size_t w = present(d, e, "bit_width");
        int64_t width = 1;
        if (w != WCX_JSON_NONE && !wcx_jdoc_int64(d, w, &width)) {
            wcx_error_set(err, "a manifest signal has a non-integer \"bit_width\"");
            return false;
        }
        if (width < 0 || width > (int64_t)WCX_MAX_SIGNAL_BITS) {
            wcx_error_set(err, "a manifest signal \"bit_width\" must be 0 to %u",
                          WCX_MAX_SIGNAL_BITS);
            return false;
        }
        s.bit_width = (uint32_t)width;
        if (m->signal_count >= WCX_MAX_SIGNALS) {
            wcx_error_set(err, "manifest declares more than %u signals", WCX_MAX_SIGNALS);
            return false;
        }
        m->signals[m->signal_count++] = s;
    }
    return true;
}

// _parameterTypeOf (lines 746-762).
static wcx_param_kind kind_of(const wcx_jdoc *d, size_t tok) {
    static const struct {
        const char *name;
        wcx_param_kind kind;
    } kinds[] = {
        {"bool", WCX_PARAM_BOOL},     {"boolean", WCX_PARAM_BOOL}, {"int", WCX_PARAM_INT},
        {"integer", WCX_PARAM_INT},   {"enum", WCX_PARAM_ENUM},    {"enumeration", WCX_PARAM_ENUM},
        {"string", WCX_PARAM_STRING},
    };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        if (wcx_jdoc_string_equals(d, tok, kinds[i].name)) {
            return kinds[i].kind;
        }
    }
    return WCX_PARAM_NONE;
}

static bool all_strings(const wcx_jdoc *d, size_t container) {
    size_t c = container + 1;
    const bool object = d->toks[container].type == WCX_JT_OBJECT;
    for (uint32_t i = 0; i < d->toks[container].size; i++) {
        const size_t value = object ? c + 1 : c;
        if (d->toks[value].type != WCX_JT_STRING) {
            return false;
        }
        c = d->toks[value].next;
    }
    return true;
}

// enum_values and enum_labels (lines 682-744).
static bool parse_enum(const wcx_jdoc *d, size_t e, wcx_manifest_param *p, wcx_error *err) {
    p->enum_values = present(d, e, "enum_values");
    if (p->enum_values != WCX_JSON_NONE &&
        (d->toks[p->enum_values].type != WCX_JT_ARRAY || !all_strings(d, p->enum_values))) {
        wcx_error_set(err, "manifest parameter \"enum_values\" must be an array of strings");
        return false;
    }
    p->enum_labels = present(d, e, "enum_labels");
    if (p->enum_labels == WCX_JSON_NONE) {
        return true;
    }
    const wcx_jtok *labels = &d->toks[p->enum_labels];
    if (labels->type == WCX_JT_OBJECT && all_strings(d, p->enum_labels)) {
        return true;
    }
    if (labels->type == WCX_JT_ARRAY && all_strings(d, p->enum_labels) &&
        p->enum_values != WCX_JSON_NONE && labels->size == d->toks[p->enum_values].size) {
        return true;
    }
    wcx_error_set(err, "manifest parameter \"enum_labels\" must be an object of strings, or an "
                       "array with one string per enum_values entry");
    return false;
}

// _decodeParameters (lines 661-698).
static bool parse_params(wcx_manifest *m, wcx_error *err) {
    const wcx_jdoc *d = &m->doc;
    const size_t arr = present(d, 0, "parameters");
    if (arr == WCX_JSON_NONE) {
        return true;
    }
    if (d->toks[arr].type != WCX_JT_ARRAY) {
        wcx_error_set(err, "manifest \"parameters\" must be a JSON array");
        return false;
    }
    size_t e = arr + 1;
    for (uint32_t i = 0; i < d->toks[arr].size; i++, e = d->toks[e].next) {
        wcx_manifest_param p = {0};
        if (d->toks[e].type != WCX_JT_OBJECT || !nonempty_name(d, e, &p.name)) {
            wcx_error_set(err, "each manifest parameter must be an object with a \"name\"");
            return false;
        }
        const size_t kind = wcx_jdoc_member(d, e, "kind");
        p.kind = kind != WCX_JSON_NONE ? kind_of(d, kind) : WCX_PARAM_NONE;
        if (p.kind == WCX_PARAM_NONE) {
            wcx_error_set(err, "a manifest parameter has a missing or unknown \"kind\"");
            return false;
        }
        if (!optional_string(d, e, "description") || !optional_string(d, e, "display_name")) {
            wcx_error_set(err, "manifest parameter \"description\" and \"display_name\" must be "
                               "strings");
            return false;
        }
        if (!parse_enum(d, e, &p, err)) {
            return false;
        }
        p.default_value = present(d, e, "default");
        if (m->param_count >= WCX_MANIFEST_MAX_PARAMS) {
            wcx_error_set(err, "manifest declares more than %u parameters",
                          WCX_MANIFEST_MAX_PARAMS);
            return false;
        }
        m->params[m->param_count++] = p;
    }
    return true;
}

// ── ABI 1.4 streams (_decodeStreamPorts, _decodeStreamFields) ────────────────

// [a-z][a-z0-9_]*, decoded from string token `tok` into buf.
static bool port_name(const wcx_jdoc *d, size_t tok, char buf[NAME_CAP]) {
    size_t len = 0;
    if (tok == WCX_JSON_NONE || d->toks[tok].type != WCX_JT_STRING ||
        !wcx_jdoc_string(d, tok, buf, NAME_CAP, &len) || len == 0 || buf[0] < 'a' || buf[0] > 'z') {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        const char c = buf[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

// [a-z][a-z0-9_]*(\.[a-z][a-z0-9_]*)+
static bool stream_name(const wcx_jdoc *d, size_t tok) {
    char buf[NAME_CAP] = {0};
    size_t len = 0;
    if (tok == WCX_JSON_NONE || d->toks[tok].type != WCX_JT_STRING ||
        !wcx_jdoc_string(d, tok, buf, sizeof buf, &len) || len == 0) {
        return false;
    }
    unsigned segments = 0;
    bool at_start = true;
    for (size_t i = 0; i < len; i++) {
        const char c = buf[i];
        if (at_start) {
            if (c < 'a' || c > 'z') {
                return false;
            }
            at_start = false;
            segments++;
        } else if (c == '.') {
            at_start = true;
        } else if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return !at_start && segments >= 2u;
}

static wcx_field_type field_type_of(const wcx_jdoc *d, size_t tok) {
    static const struct {
        const char *name;
        wcx_field_type type;
    } types[] = {
        {"u64", WCX_FIELD_U64},     {"i64", WCX_FIELD_I64},       {"bool", WCX_FIELD_BOOL},
        {"bytes", WCX_FIELD_BYTES}, {"string", WCX_FIELD_STRING},
    };
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) {
        if (wcx_jdoc_string_equals(d, tok, types[i].name)) {
            return types[i].type;
        }
    }
    return WCX_FIELD_NONE;
}

// A member that must be absent, null or true/false; *out gets its value.
static bool optional_bool(const wcx_jdoc *d, size_t obj, const char *key, bool *out) {
    const size_t tok = present(d, obj, key);
    *out = false;
    if (tok == WCX_JSON_NONE) {
        return true;
    }
    if (d->toks[tok].type == WCX_JT_TRUE) {
        *out = true;
        return true;
    }
    return d->toks[tok].type == WCX_JT_FALSE;
}

static bool parse_fields(wcx_manifest *m, size_t arr, const char *key, const char *port,
                         wcx_manifest_port *p, wcx_error *err) {
    const wcx_jdoc *d = &m->doc;
    if (arr == WCX_JSON_NONE || d->toks[arr].type != WCX_JT_ARRAY) {
        wcx_error_set(err, "%s \"%s\": fields must be an array", key, port);
        return false;
    }
    p->first_field = m->field_total;
    size_t e = arr + 1;
    for (uint32_t i = 0; i < d->toks[arr].size; i++, e = d->toks[e].next) {
        char name[NAME_CAP] = {0};
        if (d->toks[e].type != WCX_JT_OBJECT) {
            wcx_error_set(err, "%s \"%s\": each field must be a JSON object", key, port);
            return false;
        }
        wcx_manifest_field f = {0};
        f.name = wcx_jdoc_member(d, e, "name");
        if (!port_name(d, f.name, name)) {
            wcx_error_set(err, "%s \"%s\": a field name is not [a-z][a-z0-9_]*", key, port);
            return false;
        }
        for (size_t k = p->first_field; k < m->field_total; k++) {
            if (wcx_jdoc_string_equals(d, m->fields[k].name, name)) {
                wcx_error_set(err, "%s \"%s\": two fields named \"%s\"", key, port, name);
                return false;
            }
        }
        const size_t type = wcx_jdoc_member(d, e, "type");
        f.type = type != WCX_JSON_NONE ? field_type_of(d, type) : WCX_FIELD_NONE;
        if (f.type == WCX_FIELD_NONE) {
            wcx_error_set(err, "%s \"%s\": field \"%s\" has an unknown type", key, port, name);
            return false;
        }
        f.unit = present(d, e, "unit");
        if ((f.unit != WCX_JSON_NONE && d->toks[f.unit].type != WCX_JT_STRING) ||
            !optional_bool(d, e, "optional", &f.optional) ||
            !optional_string(d, e, "description")) {
            wcx_error_set(err,
                          "%s \"%s\": field \"%s\" unit and description must be strings and "
                          "optional true or false",
                          key, port, name);
            return false;
        }
        if (m->field_total >= WCX_MANIFEST_MAX_FIELDS ||
            m->field_total - p->first_field >= WCX_MAX_STREAM_FIELDS) {
            wcx_error_set(err,
                          "manifest declares too many stream fields (at most %u per port, "
                          "%u in all)",
                          WCX_MAX_STREAM_FIELDS, WCX_MANIFEST_MAX_FIELDS);
            return false;
        }
        m->fields[m->field_total++] = f;
    }
    p->field_count = m->field_total - p->first_field;
    return true;
}

static bool parse_ports(wcx_manifest *m, const char *key, bool inputs, wcx_error *err) {
    const wcx_jdoc *d = &m->doc;
    const size_t arr = present(d, 0, key);
    if (arr == WCX_JSON_NONE) {
        return true;
    }
    if (d->toks[arr].type != WCX_JT_ARRAY) {
        wcx_error_set(err, "%s must be a JSON array", key);
        return false;
    }
    wcx_manifest_port *ports = inputs ? m->inputs : m->outputs;
    size_t *count = inputs ? &m->input_count : &m->output_count;
    size_t e = arr + 1;
    for (uint32_t i = 0; i < d->toks[arr].size; i++, e = d->toks[e].next) {
        char name[NAME_CAP] = {0};
        if (d->toks[e].type != WCX_JT_OBJECT) {
            wcx_error_set(err, "each entry of %s must be a JSON object", key);
            return false;
        }
        wcx_manifest_port p = {0};
        p.name = wcx_jdoc_member(d, e, "name");
        if (!port_name(d, p.name, name)) {
            wcx_error_set(err, "%s entry has a name that is not [a-z][a-z0-9_]*", key);
            return false;
        }
        for (size_t k = 0; k < *count; k++) {
            if (wcx_jdoc_string_equals(d, ports[k].name, name)) {
                wcx_error_set(err, "%s has two entries named \"%s\"", key, name);
                return false;
            }
        }
        p.stream = wcx_jdoc_member(d, e, "stream");
        if (!stream_name(d, p.stream)) {
            wcx_error_set(err,
                          "%s \"%s\": stream must be two or more dot-separated lowercase "
                          "segments",
                          key, name);
            return false;
        }
        const size_t ver = wcx_jdoc_member(d, e, "version");
        int64_t version = 0;
        if (ver == WCX_JSON_NONE || !wcx_jdoc_int64(d, ver, &version) || version < 1 ||
            version > (int64_t)UINT32_MAX) {
            wcx_error_set(err, "%s \"%s\": version must be an integer from 1", key, name);
            return false;
        }
        p.version = (uint32_t)version;
        if (inputs && (!optional_bool(d, e, "optional", &p.optional) ||
                       !optional_string(d, e, "display_name"))) {
            wcx_error_set(err,
                          "input \"%s\": optional must be true or false and display_name a "
                          "string",
                          name);
            return false;
        }
        if (*count >= WCX_MAX_STREAM_PORTS) {
            wcx_error_set(err, "manifest declares more than %u %s", WCX_MAX_STREAM_PORTS, key);
            return false;
        }
        if (!parse_fields(m, wcx_jdoc_member(d, e, "fields"), key, name, &p, err)) {
            return false;
        }
        ports[(*count)++] = p;
    }
    return true;
}

bool wcx_manifest_parse(wcx_manifest *m, const char *json, wcx_error *err) {
    if (m == NULL) {
        return false;
    }
    memset(m, 0, sizeof *m);
    if (json == NULL) {
        wcx_error_set(err, "manifest_json is NULL");
        return false;
    }
    const size_t len = wcx_str_len(json, (size_t)WCX_MANIFEST_MAX_BYTES + 1u);
    if (len > WCX_MANIFEST_MAX_BYTES) {
        wcx_error_set(err, "manifest is larger than %lu bytes",
                      (unsigned long)WCX_MANIFEST_MAX_BYTES);
        return false;
    }
    m->text = malloc(len + 1u);
    if (m->text == NULL) {
        wcx_error_set(err, "out of memory reading the manifest");
        return false;
    }
    memcpy(m->text, json, len + 1u);
    wcx_error inner = {{0}};
    if (!wcx_jdoc_parse(&m->doc, m->text, len, WCX_MANIFEST_MAX_TOKENS, &inner)) {
        wcx_error_set(err, "manifest is not valid JSON (%s)", inner.msg);
        return false;
    }
    const wcx_jdoc *d = &m->doc;
    if (d->toks[0].type != WCX_JT_OBJECT) {
        wcx_error_set(err, "manifest top-level value must be a JSON object");
        return false;
    }
    if (!optional_string(d, 0, "description") || !optional_string(d, 0, "category") ||
        !optional_string(d, 0, "required_tier")) {
        wcx_error_set(err, "manifest \"description\", \"category\" and \"required_tier\" must be "
                           "strings");
        return false;
    }
    // Required bindings first, then optional (line 605: attachBindings).
    if (!parse_signals(m, "signals", false, err) ||
        !parse_signals(m, "optional_signals", true, err) || !parse_params(m, err) ||
        !parse_ports(m, "outputs", false, err) || !parse_ports(m, "inputs", true, err)) {
        return false;
    }
    if (m->input_count > 0 && m->signal_count > 0) {
        wcx_error_set(err, "a decoder that declares inputs declares no signals");
        return false;
    }
    return true;
}

size_t wcx_manifest_find_signal(const wcx_manifest *m, const char *name) {
    if (m == NULL || name == NULL) {
        return WCX_JSON_NONE;
    }
    for (size_t i = 0; i < m->signal_count; i++) {
        if (wcx_jdoc_string_equals(&m->doc, m->signals[i].name, name)) {
            return i;
        }
    }
    return WCX_JSON_NONE;
}

size_t wcx_manifest_find_param(const wcx_manifest *m, const char *name) {
    if (m == NULL || name == NULL) {
        return WCX_JSON_NONE;
    }
    for (size_t i = 0; i < m->param_count; i++) {
        if (wcx_jdoc_string_equals(&m->doc, m->params[i].name, name)) {
            return i;
        }
    }
    return WCX_JSON_NONE;
}

bool wcx_manifest_check_signals(const wcx_manifest *m, const wcx_signal_spec *specs, size_t n,
                                wcx_error *err) {
    if (m == NULL || (n > 0 && specs == NULL)) {
        return false;
    }
    if (m->signal_count != n) {
        wcx_error_set(err, "decoder signal table has %lu signals but its manifest declares %lu",
                      (unsigned long)n, (unsigned long)m->signal_count);
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        const wcx_manifest_signal *s = &m->signals[i];
        char name[NAME_CAP] = {0};
        WCX_IGNORE(wcx_manifest_text(m, s->name, name, sizeof name));
        if (specs[i].name == NULL || !wcx_jdoc_string_equals(&m->doc, s->name, specs[i].name) ||
            specs[i].bit_width != s->bit_width || specs[i].optional != s->optional) {
            wcx_error_set(err,
                          "decoder signal table entry %lu does not match manifest signal \"%s\" "
                          "(%lu bits%s)",
                          (unsigned long)i, name, (unsigned long)s->bit_width,
                          s->optional ? ", optional" : "");
            return false;
        }
    }
    return true;
}

// A unit token equals a C unit: both absent, or the same text.
static bool unit_equals(const wcx_manifest *m, size_t tok, const char *unit) {
    if (tok == WCX_JSON_NONE || unit == NULL) {
        return tok == WCX_JSON_NONE && unit == NULL;
    }
    return wcx_jdoc_string_equals(&m->doc, tok, unit);
}

static bool check_ports(const wcx_manifest *m, const wcx_manifest_port *ports, size_t count,
                        const wcx_stream_spec *specs, size_t n, const char *key, wcx_error *err) {
    if (count != n || (n > 0 && specs == NULL)) {
        wcx_error_set(err, "decoder %s table has %lu entries but its manifest declares %lu", key,
                      (unsigned long)n, (unsigned long)count);
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        const wcx_manifest_port *p = &ports[i];
        const wcx_stream_spec *s = &specs[i];
        char name[NAME_CAP] = {0};
        WCX_IGNORE(wcx_manifest_text(m, p->name, name, sizeof name));
        bool ok = s->name != NULL && s->stream != NULL &&
                  wcx_jdoc_string_equals(&m->doc, p->name, s->name) &&
                  wcx_jdoc_string_equals(&m->doc, p->stream, s->stream) &&
                  s->version == p->version && s->optional == p->optional &&
                  s->field_count == p->field_count && (s->field_count == 0 || s->fields != NULL);
        for (size_t f = 0; ok && f < p->field_count; f++) {
            const wcx_manifest_field *mf = &m->fields[p->first_field + f];
            const wcx_field_spec *cf = &s->fields[f];
            ok = cf->name != NULL && wcx_jdoc_string_equals(&m->doc, mf->name, cf->name) &&
                 cf->type == mf->type && cf->optional == mf->optional &&
                 unit_equals(m, mf->unit, cf->unit);
        }
        if (!ok) {
            wcx_error_set(err, "decoder %s table entry %lu does not match manifest entry \"%s\"",
                          key, (unsigned long)i, name);
            return false;
        }
    }
    return true;
}

bool wcx_manifest_check_streams(const wcx_manifest *m, const wcx_stream_spec *outputs,
                                size_t output_count, const wcx_stream_spec *inputs,
                                size_t input_count, wcx_error *err) {
    if (m == NULL) {
        return false;
    }
    return check_ports(m, m->outputs, m->output_count, outputs, output_count, "outputs", err) &&
           check_ports(m, m->inputs, m->input_count, inputs, input_count, "inputs", err);
}
