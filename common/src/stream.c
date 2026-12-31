// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC

#include "wcx/stream.h"

#include <stdlib.h>
#include <string.h>

#include "wcx/size.h"
#include "wcx/str.h"

// ── reading ─────────────────────────────────────────────────────────────────

static const WcValue *value_of(const wcx_record_view *r, size_t field, uint32_t kind) {
    if (r == NULL || r->values == NULL || field >= r->value_count) {
        return NULL;
    }
    const WcValue *v = &r->values[field];
    return v->kind == kind ? v : NULL;
}

bool wcx_value_absent(const wcx_record_view *r, size_t field) {
    return r == NULL || r->values == NULL || field >= r->value_count ||
           r->values[field].kind == WC_VALUE_ABSENT;
}

bool wcx_value_u64(const wcx_record_view *r, size_t field, uint64_t *out) {
    const WcValue *v = value_of(r, field, WC_VALUE_U64);
    if (v == NULL || out == NULL) {
        return false;
    }
    *out = v->u64;
    return true;
}

bool wcx_value_i64(const wcx_record_view *r, size_t field, int64_t *out) {
    const WcValue *v = value_of(r, field, WC_VALUE_I64);
    if (v == NULL || out == NULL) {
        return false;
    }
    // Two's complement by definition (the header); memcpy keeps the bit
    // pattern without an implementation-defined conversion.
    memcpy(out, &v->u64, sizeof *out);
    return true;
}

bool wcx_value_bool(const wcx_record_view *r, size_t field, bool *out) {
    const WcValue *v = value_of(r, field, WC_VALUE_BOOL);
    if (v == NULL || out == NULL) {
        return false;
    }
    *out = v->u64 != 0;
    return true;
}

bool wcx_value_bytes(const wcx_record_view *r, size_t field, const uint8_t **out, size_t *len) {
    const WcValue *v = value_of(r, field, WC_VALUE_BYTES);
    if (v == NULL || out == NULL || len == NULL) {
        return false;
    }
    *out = v->ptr;
    *len = (size_t)v->len;
    return true;
}

bool wcx_value_string(const wcx_record_view *r, size_t field, const char **out, size_t *len) {
    const WcValue *v = value_of(r, field, WC_VALUE_STRING);
    if (v == NULL || out == NULL || len == NULL) {
        return false;
    }
    *out = v->len > 0 ? (const char *)v->ptr : "";
    *len = (size_t)v->len;
    return true;
}

static bool check_value(const wcx_field_spec *f, const WcValue *v, wcx_error *err) {
    const char *name = f->name != NULL ? f->name : "";
    if (v->_reserved0 != 0) {
        wcx_error_set(err, "record field \"%s\" has a non-zero reserved word", name);
        return false;
    }
    if (v->kind == WC_VALUE_ABSENT) {
        if (f->optional) {
            return true;
        }
        wcx_error_set(err, "record field \"%s\" is required but absent", name);
        return false;
    }
    if (v->kind != (uint32_t)f->type) {
        wcx_error_set(err, "record field \"%s\" has value kind %u, expected %u", name,
                      (unsigned)v->kind, (unsigned)f->type);
        return false;
    }
    switch (f->type) {
        case WCX_FIELD_BOOL:
            if (v->u64 > 1u) {
                wcx_error_set(err, "record field \"%s\" is a bool of %llu", name,
                              (unsigned long long)v->u64);
                return false;
            }
            return true;
        case WCX_FIELD_BYTES:
        case WCX_FIELD_STRING:
            if (v->len > WCX_MAX_VALUE_BYTES || v->len > (uint64_t)SIZE_MAX) {
                wcx_error_set(err, "record field \"%s\" is longer than %llu bytes", name,
                              (unsigned long long)WCX_MAX_VALUE_BYTES);
                return false;
            }
            if (v->len > 0 && v->ptr == NULL) {
                wcx_error_set(err, "record field \"%s\" has %llu bytes at NULL", name,
                              (unsigned long long)v->len);
                return false;
            }
            if (f->type == WCX_FIELD_STRING && v->len > 0 &&
                !wcx_utf8_valid((const char *)v->ptr, (size_t)v->len)) {
                wcx_error_set(err, "record field \"%s\" is not UTF-8", name);
                return false;
            }
            return true;
        case WCX_FIELD_NONE: // never a value's kind: rejected by the kind check above
        case WCX_FIELD_U64:
        case WCX_FIELD_I64:
        default:
            return true;
    }
}

bool wcx_record_check(const wcx_stream_spec *in, const WcRecord *rec, wcx_error *err) {
    if (in == NULL || rec == NULL) {
        wcx_error_set(err, "the host passed no record");
        return false;
    }
    if (rec->_reserved0 != 0) {
        wcx_error_set(err, "the record has a non-zero reserved word");
        return false;
    }
    if (rec->value_count != in->field_count) {
        wcx_error_set(err, "a record on input \"%s\" has %u values; the input reads %lu fields",
                      in->name != NULL ? in->name : "", (unsigned)rec->value_count,
                      (unsigned long)in->field_count);
        return false;
    }
    if (rec->value_count > 0 && rec->values == NULL) {
        wcx_error_set(err, "a record on input \"%s\" has its values at NULL",
                      in->name != NULL ? in->name : "");
        return false;
    }
    for (size_t i = 0; i < in->field_count; i++) {
        if (!check_value(&in->fields[i], &rec->values[i], err)) {
            return false;
        }
    }
    return true;
}

// ── the producer's queue ────────────────────────────────────────────────────

bool wcx_record_queue_init(wcx_record_queue *q, size_t ceiling, size_t max_fields,
                           size_t arena_block, size_t arena_max) {
    if (q == NULL) {
        return false;
    }
    memset(q, 0, sizeof *q);
    size_t nvalues = 0;
    if (ceiling == 0 || max_fields > WCX_MAX_STREAM_FIELDS || arena_block == 0 ||
        arena_block > arena_max ||
        !wcx_size_mul(ceiling, max_fields > 0 ? max_fields : 1u, &nvalues)) {
        return false;
    }
    q->items = calloc(ceiling, sizeof *q->items);
    q->values = calloc(nvalues, sizeof *q->values);
    if (q->items == NULL || q->values == NULL ||
        !wcx_arena_init(&q->arena, arena_block, arena_max)) {
        wcx_record_queue_free(q);
        return false;
    }
    q->ceiling = ceiling;
    q->max_fields = max_fields;
    return true;
}

void wcx_record_queue_free(wcx_record_queue *q) {
    if (q == NULL) {
        return;
    }
    free(q->items);
    free(q->values);
    wcx_arena_free(&q->arena);
    memset(q, 0, sizeof *q);
}

void wcx_record_queue_begin(wcx_record_queue *q) {
    if (q == NULL || q->items == NULL) {
        return;
    }
    q->open = false;
    if (q->delivered) {
        q->count = 0;
        q->delivered = false;
        wcx_arena_reset(&q->arena);
    }
}

WcValue *wcx_record_queue_open(wcx_record_queue *q, uint32_t port, size_t field_count) {
    if (q == NULL || q->items == NULL || q->open || q->count >= q->ceiling ||
        field_count > q->max_fields) {
        return NULL;
    }
    // Values are placed per slot, so a pending batch the host never retried
    // keeps its values when new records are appended after it.
    WcValue *values = &q->values[q->count * (q->max_fields > 0 ? q->max_fields : 1u)];
    memset(values, 0, field_count * sizeof *values);
    WcRecord *r = &q->items[q->count];
    memset(r, 0, sizeof *r);
    r->port = port;
    r->values = field_count > 0 ? values : NULL;
    r->value_count = (uint32_t)field_count;
    q->open = true;
    return values;
}

const uint8_t *wcx_record_queue_copy(wcx_record_queue *q, const void *bytes, size_t len) {
    if (q == NULL || !q->open || (len > 0 && bytes == NULL)) {
        return NULL;
    }
    uint8_t *dst = wcx_arena_alloc(&q->arena, len > 0 ? len : 1u);
    if (dst != NULL && len > 0) {
        memcpy(dst, bytes, len);
    }
    return dst;
}

void wcx_record_queue_commit(wcx_record_queue *q, uint64_t start_fs, uint64_t end_fs,
                             uint32_t flags) {
    if (q == NULL || !q->open) {
        return;
    }
    WcRecord *r = &q->items[q->count];
    r->start_fs = start_fs;
    r->end_fs = end_fs;
    r->flags = flags;
    q->count++;
    q->open = false;
}

void wcx_record_queue_cancel(wcx_record_queue *q) {
    if (q != NULL) {
        q->open = false;
    }
}

int32_t wcx_record_queue_drain(wcx_record_queue *q, WcRecord *out, size_t *inout_count) {
    if (q == NULL || inout_count == NULL) {
        return WC_DECODER_ERR;
    }
    if (q->count > *inout_count || (q->count > 0 && out == NULL)) {
        *inout_count = q->count;
        q->pending = true;
        return WC_DECODER_NEED_MORE_SLOTS;
    }
    if (q->count > 0) {
        memcpy(out, q->items, q->count * sizeof *q->items);
    }
    *inout_count = q->count;
    q->pending = false;
    q->delivered = true;
    return WC_DECODER_OK;
}
