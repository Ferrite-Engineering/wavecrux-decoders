// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// --chain <file> (ABI 1.4): decoders feeding decoders, run the way WaveCrux's
// decodeAll runs a decode plan (lib/features/decoders/providers/
// active_decoders_provider.dart, lib/services/decoders/decoder_chain.dart and
// the loader's decodeRecords in lib/services/decoders/ffi/
// ffi_decoder_loader_io.dart):
//
//   - one instance at a time over the whole VCD, in the chain file's order,
//     which must already be topological (an input names an EARLIER stage);
//   - a producer is asked, in config_json "outputs", for exactly the outputs
//     a later stage reads (or --records prints), and drained after every
//     call;
//   - a reader gets each bound input's records in host order (by start_fs,
//     then end_fs, unsigned, stable in drain order), projected to the input's
//     fields by name (an optional field the output lacks arrives absent), and
//     the inputs merged by the same key, a tie going to the lower input
//     index; it is drained after every feed_record when it produces too;
//   - a reader whose bound producer failed (create returned NULL, a call or a
//     drain_records returned an error, or a record broke the contract) gets
//     nothing: WaveCrux shows it "failed" with no transactions, never a reader
//     run on part of a stream (decodeAll skips a reader whose input's
//     producer is not ok; the loader marks a run incomplete on any of these).
//
// Chain file:
//
//   {"decoders": [
//      {"id": "tx", "plugin": "libwcx_pcie.so", "decoder": "ferrite.pcie_dll_w16",
//       "signal_bindings": {"pclk": "tb.pclk", ...}, "parameters": {...}},
//      {"id": "echo", "plugin": "libwcx_stream_echo.so", "decoder": "test.pcie_tlp_echo",
//       "inputs": {"tlp": {"from": "tx", "output": "tlp"}}}],
//    "print": "echo"}
//
// A relative "plugin" is relative to the chain file's directory. An optional
// top-level "vcd" names the waveform the same way (--vcd overrides it).
// "print" names the stage whose transactions are printed (default: the last).
// Everything a chain cannot run in WaveCrux is a usage error (exit 2): an
// input that names a later or unknown stage, an output the producer does not
// declare, an output the input cannot read (the binding rules of the ABI
// header), a required input left unbound, signal bindings on a reader.

#include <stdlib.h>
#include <string.h>

#include "dart.h"
#include "host.h"
#include "wcx/str.h"
#include "wcx/tool_io.h"

#define CHAIN_MAX_BYTES  ((size_t)16u * 1024u * 1024u)
#define CHAIN_MAX_STAGES 64u
#define ID_CAP           128u
#define NAME_CAP         256u
#define PATH_CAP         4096u

typedef struct stage {
    char id[ID_CAP];
    wcxh_plugin plugin;
    wcxh_input in;
    // Per manifest input: the producing stage and its output, or SIZE_MAX.
    size_t from[WCX_MAX_STREAM_PORTS];
    size_t from_port[WCX_MAX_STREAM_PORTS];
    wcxh_run run;
    bool ran;
    bool complete; // ran to its end: every call returned OK, every record valid
} stage;

typedef struct chain {
    char *text;
    size_t len;
    wcx_jdoc doc;
    size_t entries; // the "decoders" array token
    stage *stages;
    size_t count;
    size_t print; // stage index
} chain;

// ── parsing ─────────────────────────────────────────────────────────────────

static bool string_member(const wcx_jdoc *d, size_t obj, const char *key, char *buf, size_t cap,
                          bool required, const char *where, wcx_error *err) {
    const size_t tok = wcx_jdoc_member(d, obj, key);
    if (tok == WCX_JSON_NONE && !required) {
        buf[0] = '\0';
        return true;
    }
    size_t len = 0;
    if (tok == WCX_JSON_NONE || d->toks[tok].type != WCX_JT_STRING ||
        !wcx_jdoc_string(d, tok, buf, cap, &len) || len == 0) {
        wcx_error_set(err, "%s: \"%s\" must be a non-empty string (at most %lu bytes)", where, key,
                      (unsigned long)(cap - 1u));
        return false;
    }
    return true;
}

static bool is_absolute(const char *p) {
    return p[0] == '/' || p[0] == '\\' ||
           (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':');
}

// `rel` against the chain file's directory, unless it is absolute.
static bool resolve_path(const char *chain_path, const char *rel, char *out, size_t cap) {
    if (is_absolute(rel)) {
        return wcx_str_copy(out, cap, rel);
    }
    const char *slash = strrchr(chain_path, '/');
    const char *bslash = strrchr(chain_path, '\\');
    if (bslash != NULL && (slash == NULL || bslash > slash)) {
        slash = bslash;
    }
    if (slash == NULL) {
        return wcx_str_copy(out, cap, rel);
    }
    return wcx_str_format(out, cap, "%.*s/%s", (int)(slash - chain_path), chain_path, rel);
}

static size_t find_stage(const chain *c, const char *id, size_t before) {
    for (size_t i = 0; i < before; i++) {
        if (strcmp(c->stages[i].id, id) == 0) {
            return i;
        }
    }
    return SIZE_MAX;
}

static bool read_chain(chain *c, const char *path, wcx_error *err) {
    wcx_error inner = {{0}};
    if (!wcx_tool_read_file(path, CHAIN_MAX_BYTES, &c->text, &c->len, err)) {
        return false;
    }
    if (!wcx_jdoc_parse(&c->doc, c->text, c->len, 1000000u, &inner) ||
        c->doc.toks[0].type != WCX_JT_OBJECT) {
        wcx_error_set(err, "%s: not a JSON object (%s)", path, inner.msg);
        return false;
    }
    c->entries = wcx_jdoc_member(&c->doc, 0, "decoders");
    if (c->entries == WCX_JSON_NONE || c->doc.toks[c->entries].type != WCX_JT_ARRAY ||
        c->doc.toks[c->entries].size == 0 || c->doc.toks[c->entries].size > CHAIN_MAX_STAGES) {
        wcx_error_set(err, "%s: \"decoders\" must be an array of 1 to %u stages", path,
                      CHAIN_MAX_STAGES);
        return false;
    }
    c->count = c->doc.toks[c->entries].size;
    c->stages = calloc(c->count, sizeof *c->stages);
    if (c->stages == NULL) {
        wcx_error_set(err, "out of memory");
        return false;
    }
    for (size_t i = 0; i < c->count; i++) {
        for (size_t k = 0; k < WCX_MAX_STREAM_PORTS; k++) {
            c->stages[i].from[k] = SIZE_MAX;
            c->stages[i].from_port[k] = SIZE_MAX;
        }
    }
    return true;
}

// ── stages ──────────────────────────────────────────────────────────────────

static size_t find_port(const wcx_manifest *m, const wcx_manifest_port *ports, size_t n,
                        const char *name) {
    for (size_t i = 0; i < n; i++) {
        if (wcx_jdoc_string_equals(&m->doc, ports[i].name, name)) {
            return i;
        }
    }
    return SIZE_MAX;
}

static const char *type_name(wcx_field_type t) {
    switch (t) {
        case WCX_FIELD_U64:
            return "u64";
        case WCX_FIELD_I64:
            return "i64";
        case WCX_FIELD_BOOL:
            return "bool";
        case WCX_FIELD_BYTES:
            return "bytes";
        case WCX_FIELD_STRING:
            return "string";
        case WCX_FIELD_NONE:
        default:
            return "none";
    }
}

// The output field of `out` named like input field `inf`, or SIZE_MAX.
static size_t output_field(const wcx_manifest *om, const wcx_manifest_port *out,
                           const wcx_manifest *im, const wcx_manifest_field *inf) {
    char name[NAME_CAP] = {0};
    WCX_IGNORE(wcx_manifest_text(im, inf->name, name, sizeof name));
    for (size_t j = 0; j < out->field_count; j++) {
        if (wcx_jdoc_string_equals(&om->doc, om->fields[out->first_field + j].name, name)) {
            return j;
        }
    }
    return SIZE_MAX;
}

static void unit_text(const wcx_manifest *m, size_t tok, char *buf, size_t cap) {
    if (tok == WCX_JSON_NONE || !wcx_manifest_text(m, tok, buf, cap)) {
        WCX_IGNORE(wcx_str_copy(buf, cap, "none"));
    }
}

// decoder_chain.dart streamMismatch: the first reason input `in` cannot read
// output `out`, in the input's field order; false when it can.
static bool stream_mismatch(const wcx_manifest *im, const wcx_manifest_port *in,
                            const wcx_manifest *om, const wcx_manifest_port *out, char *why,
                            size_t cap) {
    char is[NAME_CAP] = {0};
    char os[NAME_CAP] = {0};
    WCX_IGNORE(wcx_manifest_text(im, in->stream, is, sizeof is));
    WCX_IGNORE(wcx_manifest_text(om, out->stream, os, sizeof os));
    if (strcmp(is, os) != 0 || in->version != out->version) {
        WCX_IGNORE(wcx_str_format(why, cap,
                                  "the output is stream `%s` version %u; the input reads `%s` "
                                  "version %u",
                                  os, (unsigned)out->version, is, (unsigned)in->version));
        return true;
    }
    for (size_t f = 0; f < in->field_count; f++) {
        const wcx_manifest_field *inf = &im->fields[in->first_field + f];
        char name[NAME_CAP] = {0};
        WCX_IGNORE(wcx_manifest_text(im, inf->name, name, sizeof name));
        const size_t j = output_field(om, out, im, inf);
        const wcx_manifest_field *of = j != SIZE_MAX ? &om->fields[out->first_field + j] : NULL;
        if (of != NULL) {
            char iu[NAME_CAP] = {0};
            char ou[NAME_CAP] = {0};
            unit_text(im, inf->unit, iu, sizeof iu);
            unit_text(om, of->unit, ou, sizeof ou);
            if (of->type != inf->type) {
                WCX_IGNORE(wcx_str_format(why, cap,
                                          "field `%s` is `%s` in the output, `%s` in the input",
                                          name, type_name(of->type), type_name(inf->type)));
                return true;
            }
            if (strcmp(iu, ou) != 0) {
                WCX_IGNORE(wcx_str_format(why, cap,
                                          "field `%s` has unit `%s` in the output, `%s` in the "
                                          "input",
                                          name, ou, iu));
                return true;
            }
        }
        if (!inf->optional && of == NULL) {
            WCX_IGNORE(wcx_str_format(why, cap, "field `%s` is missing from the output", name));
            return true;
        }
        if (!inf->optional && of->optional) {
            WCX_IGNORE(wcx_str_format(why, cap,
                                      "field `%s` is optional in the output but required by the "
                                      "input",
                                      name));
            return true;
        }
    }
    return false;
}

// Binds the reader's "inputs" object: each to an output of an earlier stage
// that it can read.
static bool bind_inputs(chain *c, size_t si, size_t entry, wcx_error *err) {
    stage *st = &c->stages[si];
    const wcx_jdoc *d = &c->doc;
    const wcx_manifest *im = &st->in.manifest;
    const size_t inputs = wcx_jdoc_member(d, entry, "inputs");
    if (inputs != WCX_JSON_NONE && d->toks[inputs].type != WCX_JT_OBJECT) {
        wcx_error_set(err, "stage %s: \"inputs\" must be an object", st->id);
        return false;
    }
    if (!st->in.reader) {
        if (inputs != WCX_JSON_NONE && d->toks[inputs].size > 0) {
            wcx_error_set(err,
                          "stage %s: decoder %s reads signals, not records; it takes no inputs",
                          st->id, st->in.def->id);
            return false;
        }
        return true;
    }
    size_t k = inputs + 1u;
    const uint32_t n = inputs != WCX_JSON_NONE ? d->toks[inputs].size : 0u;
    for (uint32_t i = 0; i < n; i++, k = d->toks[k + 1u].next) {
        char name[NAME_CAP] = {0};
        char where[NAME_CAP + ID_CAP + 32u] = {0};
        WCX_IGNORE(wcx_jdoc_string(d, k, name, sizeof name, NULL));
        WCX_IGNORE(wcx_str_format(where, sizeof where, "stage %s, input %s", st->id, name));
        const size_t port = find_port(im, im->inputs, im->input_count, name);
        if (port == SIZE_MAX) {
            wcx_error_set(err, "%s: decoder %s has no input of that name", where, st->in.def->id);
            return false;
        }
        const size_t ref = k + 1u;
        char from[ID_CAP] = {0};
        char output[NAME_CAP] = {0};
        if (d->toks[ref].type != WCX_JT_OBJECT ||
            !string_member(d, ref, "from", from, sizeof from, true, where, err) ||
            !string_member(d, ref, "output", output, sizeof output, true, where, err)) {
            if (d->toks[ref].type != WCX_JT_OBJECT) {
                wcx_error_set(err, "%s: must be {\"from\": <stage id>, \"output\": <name>}", where);
            }
            return false;
        }
        const size_t ps = find_stage(c, from, si);
        if (ps == SIZE_MAX) {
            wcx_error_set(err,
                          "%s: reads from \"%s\", which is not an earlier stage (list producers "
                          "before their readers)",
                          where, from);
            return false;
        }
        stage *prod = &c->stages[ps];
        const wcx_manifest *om = &prod->in.manifest;
        const size_t oport = find_port(om, om->outputs, om->output_count, output);
        if (oport == SIZE_MAX) {
            wcx_error_set(err, "%s: decoder %s (stage %s) declares no output \"%s\"", where,
                          prod->in.def->id, from, output);
            return false;
        }
        char why[512] = {0};
        if (stream_mismatch(im, &im->inputs[port], om, &om->outputs[oport], why, sizeof why)) {
            wcx_error_set(err, "%s cannot read %s.%s: %s", where, from, output, why);
            return false;
        }
        st->from[port] = ps;
        st->from_port[port] = oport;
        st->in.in_bound[port] = true;
        prod->in.out_req[oport] = true;
    }
    for (size_t port = 0; port < im->input_count; port++) {
        if (!im->inputs[port].optional && !st->in.in_bound[port]) {
            char name[NAME_CAP] = {0};
            WCX_IGNORE(wcx_manifest_text(im, im->inputs[port].name, name, sizeof name));
            wcx_error_set(err,
                          "stage %s: required input %s is not bound (WaveCrux shows it unbound "
                          "and runs nothing)",
                          st->id, name);
            return false;
        }
    }
    return true;
}

static bool build_stage(chain *c, size_t si, size_t entry, const wcxh_chain_opts *o,
                        uint64_t *fs_per_tick, wcx_error *err) {
    stage *st = &c->stages[si];
    const wcx_jdoc *d = &c->doc;
    char where[512] = {0};
    WCX_IGNORE(wcx_str_format(where, sizeof where, "%.400s: stage %lu", o->chain_path,
                              (unsigned long)si + 1u));
    char plugin[PATH_CAP] = {0};
    char path[PATH_CAP] = {0};
    if (d->toks[entry].type != WCX_JT_OBJECT) {
        wcx_error_set(err, "%s must be an object", where);
        return false;
    }
    if (!string_member(d, entry, "id", st->id, sizeof st->id, true, where, err) ||
        !string_member(d, entry, "plugin", plugin, sizeof plugin, true, where, err)) {
        return false;
    }
    if (find_stage(c, st->id, si) != SIZE_MAX) {
        wcx_error_set(err, "%s: id \"%s\" is used twice", where, st->id);
        return false;
    }
    if (!resolve_path(o->chain_path, plugin, path, sizeof path)) {
        wcx_error_set(err, "stage %s: the plugin path is too long", st->id);
        return false;
    }
    if (!wcxh_plugin_load(&st->plugin, path, err)) {
        return false;
    }
    wcxh_setup s;
    memset(&s, 0, sizeof s);
    s.bindings_text = c->text + d->toks[entry].start;
    s.bindings_len = (size_t)(d->toks[entry].end - d->toks[entry].start);
    s.bindings_name = st->id;
    s.vcd_path = o->vcd_path;
    // A reader has no VCD of its own: it takes the chain's time base, from
    // the first producer (so the first stage must read signals).
    s.fs_per_tick = *fs_per_tick;
    wcx_error inner = {{0}};
    if (!wcxh_input_build(&st->in, &st->plugin, &s, &inner)) {
        wcx_error_set(err, "stage %s: %s%s", st->id, inner.msg,
                      *fs_per_tick == 0 && strstr(inner.msg, "run it in a chain") != NULL
                          ? " (the first stage must read signals)"
                          : "");
        return false;
    }
    if (!st->in.reader && *fs_per_tick == 0) {
        *fs_per_tick = st->in.fs_per_tick;
    }
    return bind_inputs(c, si, entry, err);
}

// --records <id> and "print".
static bool pick_outputs(chain *c, const wcxh_chain_opts *o, wcxh_chain_out *out, wcx_error *err) {
    char print[ID_CAP] = {0};
    if (!string_member(&c->doc, 0, "print", print, sizeof print, false, o->chain_path, err)) {
        return false;
    }
    c->print = c->count - 1u;
    if (print[0] != '\0') {
        c->print = find_stage(c, print, c->count);
        if (c->print == SIZE_MAX) {
            wcx_error_set(err, "%s: \"print\" names no stage \"%s\"", o->chain_path, print);
            return false;
        }
    }
    out->record_port = SIZE_MAX;
    if (o->records_stage == NULL) {
        return true;
    }
    c->print = find_stage(c, o->records_stage, c->count);
    if (c->print == SIZE_MAX) {
        wcx_error_set(err, "--records: the chain has no stage \"%s\"", o->records_stage);
        return false;
    }
    wcxh_input *in = &c->stages[c->print].in;
    if (in->manifest.output_count != 1) {
        wcx_error_set(err, "--records %s: decoder %s declares %lu outputs; --records needs one",
                      o->records_stage, in->def->id, (unsigned long)in->manifest.output_count);
        return false;
    }
    in->out_req[0] = true;
    in->record_port = 0;
    out->records = true;
    out->record_port = 0;
    return true;
}

// ── running ─────────────────────────────────────────────────────────────────

static void stage_notes(const stage *st) {
    const wcxh_run *r = &st->run;
    if (!r->created) {
        wcx_tool_printf(stderr, "wcxhost: note: stage %s: create returned NULL\n", st->id);
    }
    if (r->stop_rc != WC_DECODER_OK) {
        wcx_tool_printf(stderr, "wcxhost: note: stage %s: %s returned %d\n", st->id, r->stop_call,
                        (int)r->stop_rc);
    }
    if (r->warnings > 0) {
        wcx_tool_printf(stderr, "wcxhost: warning (%u): stage %s: %s\n", r->warnings, st->id,
                        r->warning);
    }
    if (r->violations > 0) {
        wcx_tool_printf(stderr, "wcxhost: ABI contract violation (%u): stage %s: %s\n",
                        r->violations, st->id, r->violation);
    }
}

// One record on its way to a reader.
typedef struct fed {
    wcxh_order_key key;
    WcRecord rec;
} fed;

static int cmp_fed(const void *pa, const void *pb) {
    const fed *a = pa;
    const fed *b = pb;
    return wcxh_compare_host_order(&a->key, &b->key);
}

// The records a reader is fed, and the values they point at.
typedef struct feed_buf {
    fed *items;
    size_t count;
    size_t cap;
    WcValue *values;
    size_t used;
    size_t values_cap;
} feed_buf;

// _fillRecord: record `r` of an output, projected to input `in`'s fields
// through `map` (an output field index per input field, SIZE_MAX for one the
// output lacks: absent). The bytes stay the producer run's copy.
static void project_record(feed_buf *b, const wcxh_rec *r, const wcx_manifest_port *in,
                           const size_t *map, size_t port, size_t pos) {
    if (b->count >= b->cap || in->field_count > b->values_cap - b->used) {
        return; // cannot happen: the buffers were sized from the same lists
    }
    fed *e = &b->items[b->count++];
    WcValue *values = &b->values[b->used];
    b->used += in->field_count;
    const wcxh_order_key key = {r->start_fs, r->end_fs, port, pos};
    e->key = key;
    e->rec.start_fs = r->start_fs;
    e->rec.end_fs = r->end_fs;
    e->rec.port = (uint32_t)port;
    e->rec.flags = r->is_error ? WC_RECORD_ERROR : 0u;
    e->rec.value_count = (uint32_t)in->field_count;
    e->rec.values = in->field_count > 0 ? values : NULL;
    for (size_t f = 0; f < in->field_count; f++) {
        if (map[f] == SIZE_MAX || map[f] >= r->value_count) {
            values[f].kind = WC_VALUE_ABSENT;
            continue;
        }
        const wcxh_value *src = &r->values[map[f]];
        values[f].kind = src->kind;
        values[f].u64 = src->u64;
        values[f].ptr = src->ptr;
        values[f].len = src->len;
    }
}

// Every record of the output bound to input `port`, in its host order.
static void project_input(const chain *c, const stage *st, size_t port, feed_buf *b) {
    const wcx_manifest *im = &st->in.manifest;
    const stage *prod = &c->stages[st->from[port]];
    const wcx_manifest *om = &prod->in.manifest;
    const wcx_manifest_port *out = &om->outputs[st->from_port[port]];
    const wcx_manifest_port *in = &im->inputs[port];
    size_t map[WCX_MAX_STREAM_FIELDS] = {0};
    for (size_t f = 0; f < in->field_count && f < WCX_MAX_STREAM_FIELDS; f++) {
        map[f] = output_field(om, out, im, &im->fields[in->first_field + f]);
    }
    size_t pos = 0;
    for (size_t i = 0; i < prod->run.rec.count; i++) {
        if (prod->run.rec.items[i].port == st->from_port[port]) {
            project_record(b, &prod->run.rec.items[i], in, map, port, pos++);
        }
    }
}

// The reader's records: each bound input's records (already in host order)
// projected to its fields by name, then merged into host order.
static bool feed_reader(const chain *c, stage *st, size_t slots, wcx_error *err) {
    const wcx_manifest *im = &st->in.manifest;
    feed_buf b;
    memset(&b, 0, sizeof b);
    for (size_t port = 0; port < im->input_count; port++) {
        if (st->from[port] != SIZE_MAX) {
            const size_t n =
                wcxh_reclist_count(&c->stages[st->from[port]].run.rec, st->from_port[port]);
            b.cap += n;
            b.values_cap += n * im->inputs[port].field_count;
        }
    }
    b.items = calloc(b.cap > 0 ? b.cap : 1u, sizeof *b.items);
    b.values = calloc(b.values_cap > 0 ? b.values_cap : 1u, sizeof *b.values);
    const size_t recs_cap = b.cap > 0 ? b.cap : 1u;
    WcRecord *recs = calloc(recs_cap, sizeof *recs);
    if (b.items == NULL || b.values == NULL || recs == NULL) {
        free(b.items);
        free(b.values);
        free(recs);
        wcx_error_set(err, "out of memory");
        return false;
    }
    for (size_t port = 0; port < im->input_count; port++) {
        if (st->from[port] != SIZE_MAX) {
            project_input(c, st, port, &b);
        }
    }
    if (b.count > 1) {
        qsort(b.items, b.count, sizeof *b.items, cmp_fed);
    }
    const fed *items = b.items;
    for (size_t i = 0; i < b.count && i < recs_cap; i++) {
        recs[i] = items[i].rec;
    }
    const wcxh_feed feed = {recs, b.count};
    wcxh_run_opts ro;
    wcxh_run_opts_default(&ro);
    ro.slots = slots;
    wcxh_run_records(&st->in, &feed, &ro, &st->run);
    free(recs);
    free(b.values);
    free(b.items);
    return true;
}

static bool run_stage(chain *c, size_t si, size_t slots, wcx_error *err) {
    stage *st = &c->stages[si];
    if (st->in.reader) {
        const wcx_manifest *im = &st->in.manifest;
        for (size_t port = 0; port < im->input_count; port++) {
            const size_t ps = st->from[port];
            if (ps != SIZE_MAX && !c->stages[ps].complete) {
                char name[NAME_CAP] = {0};
                WCX_IGNORE(wcx_manifest_text(im, im->inputs[port].name, name, sizeof name));
                wcx_tool_printf(stderr,
                                "wcxhost: note: stage %s: input %s's producer %s did not finish; "
                                "WaveCrux shows it failed with no transactions\n",
                                st->id, name, c->stages[ps].id);
                st->complete = false;
                return true;
            }
        }
        if (!feed_reader(c, st, slots, err)) {
            return false;
        }
    } else {
        wcxh_run_opts ro;
        wcxh_run_opts_default(&ro);
        ro.slots = slots;
        wcxh_run_decode(&st->in, &ro, &st->run);
    }
    st->ran = true;
    wcxh_reclist_sort(&st->run.rec);
    st->complete = st->run.created && st->run.stop_rc == WC_DECODER_OK && st->run.violations == 0;
    stage_notes(st);
    return true;
}

static void free_chain(chain *c) {
    for (size_t i = 0; c->stages != NULL && i < c->count; i++) {
        wcxh_run_free(&c->stages[i].run);
        wcxh_input_free(&c->stages[i].in);
        wcxh_plugin_unload(&c->stages[i].plugin);
    }
    free(c->stages);
    wcx_jdoc_free(&c->doc);
    free(c->text);
    memset(c, 0, sizeof *c);
}

bool wcxh_chain_run(const wcxh_chain_opts *o, wcxh_chain_out *out, wcx_error *err) {
    memset(out, 0, sizeof *out);
    out->record_port = SIZE_MAX;
    chain c;
    memset(&c, 0, sizeof c);
    bool ok = read_chain(&c, o->chain_path, err);
    // The VCD: --vcd, else the chain file's "vcd" (relative to the file).
    wcxh_chain_opts opts = *o;
    char vcd[PATH_CAP] = {0};
    if (ok && opts.vcd_path == NULL) {
        char vcd_rel[PATH_CAP] = {0};
        ok = string_member(&c.doc, 0, "vcd", vcd_rel, sizeof vcd_rel, false, o->chain_path, err);
        if (ok && vcd_rel[0] == '\0') {
            wcx_error_set(err, "%s names no \"vcd\"; give one with --vcd", o->chain_path);
            ok = false;
        }
        if (ok && !resolve_path(o->chain_path, vcd_rel, vcd, sizeof vcd)) {
            wcx_error_set(err, "%s: the \"vcd\" path is too long", o->chain_path);
            ok = false;
        }
        opts.vcd_path = vcd;
    }
    uint64_t fs_per_tick = 0;
    size_t entry = c.entries + 1u;
    for (size_t i = 0; ok && i < c.count; i++, entry = c.doc.toks[entry].next) {
        ok = build_stage(&c, i, entry, &opts, &fs_per_tick, err);
    }
    ok = ok && pick_outputs(&c, &opts, out, err);
    for (size_t i = 0; ok && i < c.count; i++) {
        if (!wcxh_input_refresh_config(&c.stages[i].in)) {
            wcx_error_set(err, "out of memory");
            ok = false;
        }
    }
    for (size_t i = 0; ok && i < c.count; i++) {
        ok = run_stage(&c, i, o->slots, err);
        out->violations += c.stages[i].run.violations;
    }
    if (ok) {
        // The printed stage's run moves to the caller.
        out->run = c.stages[c.print].run;
        memset(&c.stages[c.print].run, 0, sizeof c.stages[c.print].run);
    }
    free_chain(&c);
    return ok;
}

void wcxh_chain_out_free(wcxh_chain_out *out) {
    if (out != NULL) {
        wcxh_run_free(&out->run);
        memset(out, 0, sizeof *out);
    }
}
