// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC

#include "pcie_sink.h"

#include <stdlib.h>
#include <string.h>

#include "pcie_pipeline.h"
#include "wcx/json_writer.h"

// ── §14: the `pcie.tlp` v1 output (docs/streams/pcie.tlp.md) ───────────────

enum { F_BYTES, F_SEQ, F_LCRC_OK, F_NULLIFIED, F_REPLAY, F_TRUNCATED, F_COUNT };

static const wcx_field_spec k_tlp_fields[F_COUNT] = {
    {"bytes", WCX_FIELD_BYTES, false, NULL},  {"seq", WCX_FIELD_U64, false, NULL},
    {"lcrc_ok", WCX_FIELD_BOOL, false, NULL}, {"nullified", WCX_FIELD_BOOL, false, NULL},
    {"replay", WCX_FIELD_BOOL, false, NULL},  {"truncated", WCX_FIELD_BOOL, false, NULL},
};

const wcx_stream_spec pcie_tlp_outputs[PCIE_OUT_COUNT] = {
    {"tlp", "pcie.tlp", 1, k_tlp_fields, F_COUNT, false},
};

void pcie_tlp_bytes(const uint8_t *body, uint64_t kept, uint64_t length, bool has_lcrc,
                    pcie_tlp_rec *rec) {
    rec->bytes = NULL;
    rec->len = 0;
    const uint64_t over = has_lcrc ? 6u : 2u;
    if (body == NULL || length <= over) {
        return;
    }
    uint64_t len = length - over;
    if (len > PCIE_TLP_MAX_BYTES) {
        len = PCIE_TLP_MAX_BYTES;
        rec->truncated = true;
    }
    // The framer keeps PCIE_BODY_KEEP_MAX bytes, 2 + PCIE_TLP_MAX_BYTES + 4,
    // so the clipped TLP is always within what it kept.
    if (2u + len > kept) {
        len = kept > 2u ? kept - 2u : 0u; /* defensive: kept covers the clip */
    }
    rec->bytes = body + 2;
    rec->len = len;
}

void pcie_tlp_rec_emit(wcx_decoder *d, const pcie_tlp_rec *rec, uint64_t start_fs,
                       uint64_t end_fs) {
    if (!wcx_record_begin(d, PCIE_OUT_TLP)) {
        return;
    }
    wcx_record_bytes(d, F_BYTES, rec->bytes, (size_t)rec->len);
    wcx_record_u64(d, F_SEQ, rec->seq);
    wcx_record_bool(d, F_LCRC_OK, rec->lcrc_ok);
    wcx_record_bool(d, F_NULLIFIED, rec->nullified);
    wcx_record_bool(d, F_REPLAY, rec->replay);
    wcx_record_bool(d, F_TRUNCATED, rec->truncated);
    // §14: an error when the receiver would discard it.
    (void)wcx_record_end(d, start_fs, end_fs, !rec->lcrc_ok || rec->nullified || rec->truncated);
}

bool pcie_txbuf_init(pcie_txbuf *b, size_t cap) {
    memset(b, 0, sizeof *b);
    b->items = calloc(cap > 0 ? cap : 1u, sizeof *b->items);
    if (b->items == NULL) {
        return false; /* defensive: allocation failure */
    }
    b->cap = cap;
    return true;
}

void pcie_txbuf_free(pcie_txbuf *b) {
    free(b->items);
    memset(b, 0, sizeof *b);
}

void pcie_txbuf_push(pcie_txbuf *b, uint64_t start_fs, uint64_t end_fs, const char *label,
                     const char *fields, bool is_error) {
    if (label == NULL || fields == NULL || b->count >= b->cap) {
        b->overflow = true;
        return;
    }
    pcie_tx *t = &b->items[b->count++];
    memset(t, 0, sizeof *t);
    t->start_fs = start_fs;
    t->end_fs = end_fs;
    t->label = label;
    t->fields = fields;
    t->is_error = is_error;
}

wcx_arena *pcie_sink_arena(const pcie_sink *s) {
    return s->buf != NULL ? s->buf_arena : wcx_decoder_arena(s->d);
}

static void emit_now(pcie_sink *s, uint64_t start_fs, uint64_t end_fs, const char *label,
                     const char *fields, bool is_error) {
    if (s->buf != NULL) {
        pcie_txbuf_push(s->buf, start_fs, end_fs, label, fields, is_error);
        return;
    }
    (void)wcx_emit(s->d, start_fs, end_fs, label, fields, is_error);
}

void pcie_sink_emit(pcie_sink *s, uint64_t start_fs, uint64_t end_fs, const char *label,
                    const char *fields, bool is_error) {
    pcie_sink_end_run(s);
    emit_now(s, start_fs, end_fs, label, fields, is_error);
}

void pcie_sink_emit_tlp(pcie_sink *s, uint64_t start_fs, uint64_t end_fs, const char *label,
                        const char *fields, bool is_error, const pcie_tlp_rec *rec) {
    pcie_sink_end_run(s);
    if (s->buf == NULL) {
        (void)wcx_emit(s->d, start_fs, end_fs, label, fields, is_error);
        if (s->records) {
            pcie_tlp_rec_emit(s->d, rec, start_fs, end_fs);
        }
        return;
    }
    const size_t before = s->buf->count;
    pcie_txbuf_push(s->buf, start_fs, end_fs, label, fields, is_error);
    if (!s->records || s->buf->count == before) {
        return; // not producing, or the push failed (overflow: the lock follows)
    }
    pcie_tx *t = &s->buf->items[before];
    t->has_rec = true;
    t->rec = *rec;
    if (rec->len > 0) {
        // Buffered until the lock; the replay copies them into the base.
        uint8_t *copy = wcx_arena_alloc(s->rec_arena, (size_t)rec->len);
        if (copy == NULL) {
            /* defensive: the record arena holds two full buffers of the longest TLP */
            wcx_decoder_fail(s->d, "out of memory holding TLP records before the scrambling lock");
            return;
        }
        memcpy(copy, rec->bytes, (size_t)rec->len);
        t->rec.bytes = copy;
    }
}

void pcie_sink_emit_idle(pcie_sink *s, uint64_t start_fs, uint64_t end_fs, const char *label,
                         const char *fields) {
    emit_now(s, start_fs, end_fs, label, fields, false);
}

// SPEC.md §12.12: the run's error as its first occurrence reports it, with
// ` (N times)` and `occurrences` when it occurred more than once.
void pcie_sink_end_run(pcie_sink *s) {
    const pcie_err_run r = s->run;
    s->run.kind = PCIE_ERR_NONE;
    if (r.kind == PCIE_ERR_NONE) {
        return;
    }
    wcx_arena *a = pcie_sink_arena(s);
    wcx_json j;
    wcx_json_begin(&j, a);
    const char *label = NULL;
    if (r.kind == PCIE_ERR_PAD) {
        wcx_json_add_str(&j, "type", "pad_misplaced");
        wcx_json_add_u64(&j, "lane", r.key);
        wcx_json_add_str(&j, "error",
                         "PAD outside a packet is valid only as fill after END or EDB.");
        label = wcx_arena_printf(a, "PAD outside a packet (lane %u)", r.key);
    } else {
        wcx_json_add_str(&j, "type", "unknown_os");
        wcx_json_add_hex(&j, "symbol", r.key, 2);
        wcx_json_add_str(&j, "error", "COM was not followed by a recognised ordered set.");
        label = "Unknown ordered set";
    }
    if (r.count > 1u) {
        wcx_json_add_u64(&j, "occurrences", r.count);
        label = wcx_arena_printf(a, "%s (%llu times)", label != NULL ? label : "",
                                 (unsigned long long)r.count);
    }
    emit_now(s, r.start_fs, r.end_fs, label, wcx_json_end(&j), true);
}

void pcie_sink_run(pcie_sink *s, pcie_err_kind kind, unsigned key, uint64_t start_fs,
                   uint64_t end_fs) {
    pcie_err_run *r = &s->run;
    if (r->kind == kind && r->key == key) {
        r->end_fs = end_fs;
        r->count++;
        return;
    }
    pcie_sink_end_run(s);
    r->kind = kind;
    r->key = key;
    r->start_fs = start_fs;
    r->end_fs = end_fs;
    r->count = 1u;
}
