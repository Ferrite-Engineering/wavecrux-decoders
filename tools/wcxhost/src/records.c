// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// ABI 1.4 records (--records <output>): drain_records after every call with
// the loader's retry (_drainRecords), every record checked as _copyRecord /
// _copyValue check it, and kept as a canonical line with exact femtosecond
// times. The list is put in host order (the order the host feeds a reader:
// by start_fs, then end_fs, compared unsigned, stable in drain order) before
// it is printed or compared.
//
// Canonical record line (docs/decoder-conventions.md, "Streams"):
//
//   {"start_fs":N,"end_fs":N,"error":B,"fields":{"<field>":<value>,...}}
//
// fields in the output's declared order; bytes as "0x" + lowercase hex, u64
// and i64 as JSON numbers, bool as true/false, string as a JSON string, and
// an absent optional field as null.

#include <stdlib.h>
#include <string.h>

#include "dart.h"
#include "host.h"
#include "sb.h"
#include "wcx/buf.h"
#include "wcx/str.h"

// The loader's kMaxStreamRecordSlots.
#define MAX_RECORD_SLOTS ((size_t)1048576u)

static bool put_value(wcxh_sb *sb, const wcx_manifest_field *f, const WcValue *v, char *why,
                      size_t why_cap) {
    if (v->kind == WC_VALUE_ABSENT) {
        if (!f->optional) {
            WCX_IGNORE(wcx_str_copy(why, why_cap, "a required field is absent"));
            return false;
        }
        wcxh_sb_puts(sb, "null");
        return true;
    }
    if (v->kind != (uint32_t)f->type || v->_reserved0 != 0) {
        WCX_IGNORE(wcx_str_format(why, why_cap, "a value has kind %u, not its field's type %u",
                                  (unsigned)v->kind, (unsigned)f->type));
        return false;
    }
    switch (f->type) {
        case WCX_FIELD_U64:
            wcxh_sb_u64(sb, v->u64);
            return true;
        case WCX_FIELD_I64: {
            int64_t s = 0;
            memcpy(&s, &v->u64, sizeof s);
            char buf[WCX_FMT_I64_CAP] = {0};
            wcxh_sb_put(sb, buf, wcx_fmt_i64(buf, s));
            return true;
        }
        case WCX_FIELD_BOOL:
            if (v->u64 > 1u) {
                WCX_IGNORE(wcx_str_copy(why, why_cap, "a bool is neither 0 nor 1"));
                return false;
            }
            wcxh_sb_puts(sb, v->u64 != 0 ? "true" : "false");
            return true;
        case WCX_FIELD_BYTES:
        case WCX_FIELD_STRING: {
            if (v->len > WCX_MAX_VALUE_BYTES || (v->len > 0 && v->ptr == NULL)) {
                WCX_IGNORE(wcx_str_copy(why, why_cap, "a value's length or pointer is wrong"));
                return false;
            }
            const size_t n = (size_t)v->len;
            if (f->type == WCX_FIELD_STRING) {
                if (n > 0 && !wcx_utf8_valid((const char *)v->ptr, n)) {
                    WCX_IGNORE(wcx_str_copy(why, why_cap, "a string is not UTF-8"));
                    return false;
                }
                wcxh_dart_string(sb, n > 0 ? (const char *)v->ptr : "", n);
                return true;
            }
            static const char k_hex[] = "0123456789abcdef";
            wcxh_sb_puts(sb, "\"0x");
            for (size_t i = 0; i < n; i++) {
                wcxh_sb_putc(sb, k_hex[v->ptr[i] >> 4u]);
                wcxh_sb_putc(sb, k_hex[v->ptr[i] & 0x0Fu]);
            }
            wcxh_sb_putc(sb, '"');
            return true;
        }
        case WCX_FIELD_NONE:
        default:
            WCX_IGNORE(wcx_str_copy(why, why_cap, "a field has no type"));
            return false;
    }
}

char *wcxh_record_line(const wcx_manifest *m, size_t port, const WcRecord *r, char *why,
                       size_t why_cap) {
    if (port >= m->output_count || r->port != port) {
        WCX_IGNORE(wcx_str_format(why, why_cap, "a record names output %u, not the one requested",
                                  (unsigned)r->port));
        return NULL;
    }
    const wcx_manifest_port *p = &m->outputs[port];
    if (r->value_count != p->field_count || (r->value_count > 0 && r->values == NULL) ||
        r->_reserved0 != 0) {
        WCX_IGNORE(wcx_str_format(why, why_cap,
                                  "a record has %u values (or none, or a reserved word); the "
                                  "output has %lu fields",
                                  (unsigned)r->value_count, (unsigned long)p->field_count));
        return NULL;
    }
    wcxh_sb sb = {0};
    wcxh_sb_puts(&sb, "{\"start_fs\":");
    wcxh_sb_u64(&sb, r->start_fs);
    wcxh_sb_puts(&sb, ",\"end_fs\":");
    wcxh_sb_u64(&sb, r->end_fs);
    wcxh_sb_puts(&sb, (r->flags & WC_RECORD_ERROR) != 0 ? ",\"error\":true" : ",\"error\":false");
    wcxh_sb_puts(&sb, ",\"fields\":{");
    for (size_t i = 0; i < p->field_count; i++) {
        const wcx_manifest_field *f = &m->fields[p->first_field + i];
        char name[256] = {0};
        WCX_IGNORE(wcx_manifest_text(m, f->name, name, sizeof name));
        if (i > 0) {
            wcxh_sb_putc(&sb, ',');
        }
        wcxh_dart_string(&sb, name, strlen(name));
        wcxh_sb_putc(&sb, ':');
        if (!put_value(&sb, f, &r->values[i], why, why_cap)) {
            wcxh_sb_free(&sb);
            return NULL;
        }
    }
    wcxh_sb_puts(&sb, "}}");
    return wcxh_sb_take(&sb);
}

bool wcxh_reclist_add(wcxh_reclist *l, uint64_t start_fs, uint64_t end_fs, char *line) {
    if (!wcx_buf_reserve((void **)&l->items, &l->cap, sizeof *l->items, l->count + 1u,
                         SIZE_MAX / sizeof *l->items)) {
        free(line);
        return false;
    }
    wcxh_rec *r = &l->items[l->count];
    r->start_fs = start_fs;
    r->end_fs = end_fs;
    r->order = l->count;
    r->line = line;
    l->count++;
    return true;
}

void wcxh_reclist_free(wcxh_reclist *l) {
    if (l == NULL) {
        return;
    }
    for (size_t i = 0; i < l->count; i++) {
        free(l->items[i].line);
    }
    free(l->items);
    memset(l, 0, sizeof *l);
}

static int cmp_u64(uint64_t a, uint64_t b) {
    return a < b ? -1 : (a > b ? 1 : 0);
}

// Host order; `order` (drain order) makes qsort stable.
static int cmp_rec(const void *pa, const void *pb) {
    const wcxh_rec *a = pa;
    const wcxh_rec *b = pb;
    int c = cmp_u64(a->start_fs, b->start_fs);
    if (c == 0) {
        c = cmp_u64(a->end_fs, b->end_fs);
    }
    return c != 0 ? c : cmp_u64((uint64_t)a->order, (uint64_t)b->order);
}

void wcxh_reclist_sort(wcxh_reclist *l) {
    if (l->count > 1) {
        qsort(l->items, l->count, sizeof *l->items, cmp_rec);
    }
}

char *wcxh_reclist_format(const wcxh_reclist *l) {
    wcxh_sb sb = {0};
    wcxh_sb_puts(&sb, "[\n");
    for (size_t i = 0; i < l->count; i++) {
        wcxh_sb_puts(&sb, l->items[i].line);
        wcxh_sb_puts(&sb, i + 1u < l->count ? ",\n" : "\n");
    }
    wcxh_sb_puts(&sb, "]\n");
    return wcxh_sb_take(&sb);
}

bool wcxh_drain_records(const wcx_manifest *m, size_t port, const WcDecoderDef *def,
                        WcDecoderHandle h, size_t *slots, wcxh_reclist *out, char *why,
                        size_t why_cap) {
    if (def->streams == NULL || def->streams->drain_records == NULL) {
        WCX_IGNORE(wcx_str_copy(why, why_cap, "the decoder has no drain_records"));
        return false;
    }
    for (;;) {
        WcRecord *buf = calloc(*slots > 0 ? *slots : 1u, sizeof *buf);
        if (buf == NULL) {
            WCX_IGNORE(wcx_str_copy(why, why_cap, "out of memory"));
            return false;
        }
        size_t count = *slots;
        const int32_t rc = def->streams->drain_records(h, buf, &count);
        if (rc == WC_DECODER_NEED_MORE_SLOTS) {
            free(buf);
            // _drainRecords: the count asked for, or double when it asks for
            // no more than it had, up to kMaxStreamRecordSlots.
            const size_t next = count <= *slots ? (*slots > 0 ? *slots * 2u : 1u) : count;
            if (next > MAX_RECORD_SLOTS) {
                WCX_IGNORE(
                    wcx_str_copy(why, why_cap, "drain_records asked for more than 1048576 slots"));
                return false;
            }
            *slots = next;
            continue;
        }
        bool ok = rc == WC_DECODER_OK;
        if (!ok) {
            WCX_IGNORE(wcx_str_format(why, why_cap, "drain_records returned %d", (int)rc));
        } else if (count > *slots) {
            ok = false;
            WCX_IGNORE(wcx_str_format(why, why_cap, "drain_records reported %lu in a buffer of %lu",
                                      (unsigned long)count, (unsigned long)*slots));
        }
        for (size_t i = 0; ok && i < count; i++) {
            char *line = wcxh_record_line(m, port, &buf[i], why, why_cap);
            ok = line != NULL && wcxh_reclist_add(out, buf[i].start_fs, buf[i].end_fs, line);
        }
        free(buf);
        return ok;
    }
}
