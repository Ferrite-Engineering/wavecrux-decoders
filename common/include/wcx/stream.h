// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// Typed record streams (ABI 1.4): one decoder's records feed another.
//
// A producing decoder declares named outputs, a reading decoder named
// inputs, each a stream with a name ("pcie.tlp"), a version and typed fields
// (wavecrux_decoder.h, `manifest_json` and "streams"). The host binds an
// input to one output of one other instance, drains the producer's records
// after every call and feeds them to the reader one at a time, copying and
// checking every value on the way.
//
// This header holds what both sides share and what needs no decoder handle:
//
//   * wcx_field_spec / wcx_stream_spec: a decoder's C table of its outputs
//     or inputs. The decoder base checks the table against manifest_json at
//     every create, as it does the signal table, so the two cannot drift.
//   * wcx_record_view and wcx_value_*: a record as a reading decoder sees it,
//     with accessors that check the field index and the value's kind.
//   * wcx_record_check: the checks the base applies to every record the host
//     feeds, before the decoder sees it.
//   * wcx_record_queue: the producer's record queue, which implements the
//     drain_records contract (NEED_MORE_SLOTS, lifetimes) the same way
//     wcx/emit.h does for transactions. The decoder base runs it; a decoder
//     builds records with wcx_record_begin / _u64 / ... / _end (wcx/decoder.h)
//     and never touches the queue.
//
// The queue's state machine (one per producing handle):
//
//   [EMPTY] --open/commit...--> [FILLED] --drain: fits--> [DELIVERED]
//      ^                          |  ^                          |
//      |                          |  | retry: drain again       |
//      |        drain: too big    v  |                          |
//      |                       [PENDING]                        |
//      +---- wcx_record_queue_begin() at the start of the next call
//
//   * wcx_record_queue_begin at the start of every call on the handle
//     (feed, feed_record, flush, drain_records): when the previous batch was
//     delivered the queue empties and its byte arena is reset, so the bytes
//     the host was handed stay valid until exactly this call. A pending
//     batch (the host did not retry) is kept, and new records are appended.
//   * wcx_record_queue_open / _commit add a record (_cancel drops the one
//     being built).
//   * wcx_record_queue_drain copies every record to the host's buffer, or
//     none and returns NEED_MORE_SLOTS with the count required.

#ifndef WCX_STREAM_H
#define WCX_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wavecrux_decoder.h"
#include "wcx/arena.h"
#include "wcx/error.h"
#include "wcx/export.h"

// Field types. The values are the WC_VALUE_* kinds a value of that type
// carries.
typedef enum wcx_field_type {
    WCX_FIELD_NONE = 0,   // not a known type (a manifest parse failure)
    WCX_FIELD_U64 = 1,    // WC_VALUE_U64, manifest "u64"
    WCX_FIELD_I64 = 2,    // WC_VALUE_I64, manifest "i64"
    WCX_FIELD_BOOL = 3,   // WC_VALUE_BOOL, manifest "bool"
    WCX_FIELD_BYTES = 4,  // WC_VALUE_BYTES, manifest "bytes"
    WCX_FIELD_STRING = 5, // WC_VALUE_STRING, manifest "string"
} wcx_field_type;

typedef struct wcx_field_spec {
    const char *name;    // [a-z][a-z0-9_]*
    wcx_field_type type; //
    bool optional;       // a record may leave it absent (WC_VALUE_ABSENT)
    const char *unit;    // NULL for none; compared exactly with the manifest's
} wcx_field_spec;

// One output or input, in manifest order.
typedef struct wcx_stream_spec {
    const char *name;   // the port name, [a-z][a-z0-9_]*
    const char *stream; // "pcie.tlp": two or more dot-separated lowercase segments
    // From 1 (the manifest's is 32-bit). 64 bits wide so the table, kept in
    // manifest order for positional initializers, has no interior padding:
    // clang-tidy's padding check flags a table of four or more ports otherwise.
    uint64_t version;
    const wcx_field_spec *fields;
    size_t field_count;
    bool optional; // inputs only: the input may be left unbound
} wcx_stream_spec;

// Limits. A decoder declares at most WCX_MAX_STREAM_PORTS outputs and as many
// inputs, each of at most WCX_MAX_STREAM_FIELDS fields. A BYTES or STRING
// value is at most WCX_MAX_VALUE_BYTES long: the host's kMaxStreamValueBytes.
#define WCX_MAX_STREAM_PORTS  16u
#define WCX_MAX_STREAM_FIELDS 64u
#define WCX_MAX_VALUE_BYTES   ((uint64_t)16u * 1024u * 1024u)

// Defaults when a class leaves a limit at 0 (wcx/decoder.h).
#define WCX_DEFAULT_MAX_RECORDS  64u
#define WCX_DEFAULT_RECORD_ARENA ((size_t)256u * 1024u)
#define WCX_DEFAULT_RECORD_BLOCK ((size_t)16u * 1024u)
#define WCX_RECORD_ARENA_CEILING ((size_t)64u * 1024u * 1024u)

// ── reading ─────────────────────────────────────────────────────────────────

// One record as a reading decoder sees it: already checked against the
// input's fields (wcx_record_check), values in the INPUT's field order. Valid
// during on_record only.
typedef struct wcx_record_view {
    uint64_t start_fs;
    uint64_t end_fs;
    size_t input;  // index into the class's inputs
    bool is_error; // WC_RECORD_ERROR
    const WcValue *values;
    size_t value_count;
} wcx_record_view;

// True when field `field` is absent (an optional field the producer left out
// or does not declare) or out of range.
bool wcx_value_absent(const wcx_record_view *r, size_t field);

// The value of field `field`. Each returns false, leaving *out untouched,
// when the index is out of range or the value is absent or of another kind.
WCX_NODISCARD bool wcx_value_u64(const wcx_record_view *r, size_t field, uint64_t *out);
WCX_NODISCARD bool wcx_value_i64(const wcx_record_view *r, size_t field, int64_t *out);
WCX_NODISCARD bool wcx_value_bool(const wcx_record_view *r, size_t field, bool *out);
// The bytes, and their count. *out may be NULL when *len is 0.
WCX_NODISCARD bool wcx_value_bytes(const wcx_record_view *r, size_t field, const uint8_t **out,
                                   size_t *len);
// UTF-8 text, NUL-terminated by the host; *len excludes the NUL.
WCX_NODISCARD bool wcx_value_string(const wcx_record_view *r, size_t field, const char **out,
                                    size_t *len);

// Checks a record the host passes to feed_record against input `in`: value
// count, kinds (the field's type, or WC_VALUE_ABSENT for an optional field),
// a BOOL of 0 or 1, a length of at most WCX_MAX_VALUE_BYTES with a pointer
// when it is not 0, strict UTF-8 text, zero reserved fields. False with a
// sentence in `err` otherwise.
WCX_NODISCARD bool wcx_record_check(const wcx_stream_spec *in, const WcRecord *rec, wcx_error *err);

// ── producing: the queue the decoder base runs ─────────────────────────────

typedef struct wcx_record_queue {
    WcRecord *items;   // `ceiling` slots, allocated once
    WcValue *values;   // `ceiling` * `max_fields` values, allocated once
    size_t max_fields; // the widest output's field count
    size_t count;      // committed records
    size_t ceiling;
    wcx_arena arena; // BYTES and STRING values of queued records
    bool pending;    // the last drain returned NEED_MORE_SLOTS
    bool delivered;  // the last drain delivered the batch; cleared by begin
    bool open;       // a record is being built in items[count]
} wcx_record_queue;

// Allocates a queue for up to `ceiling` (>= 1) records per call, each of at
// most `max_fields` (<= WCX_MAX_STREAM_FIELDS) values, their bytes in an
// arena of at most `arena_max` bytes taken in blocks of `arena_block`.
WCX_NODISCARD bool wcx_record_queue_init(wcx_record_queue *q, size_t ceiling, size_t max_fields,
                                         size_t arena_block, size_t arena_max);
void wcx_record_queue_free(wcx_record_queue *q);

// Starts a call on the handle (see the state machine above).
void wcx_record_queue_begin(wcx_record_queue *q);

// Opens a record on output `port` with `field_count` values, all
// WC_VALUE_ABSENT. NULL when the queue holds `ceiling` records, a record is
// already open, or field_count exceeds max_fields.
WCX_NODISCARD WcValue *wcx_record_queue_open(wcx_record_queue *q, uint32_t port,
                                             size_t field_count);

// Copies `len` bytes into the queue's arena for a value of the open record.
// NULL when the arena is full. A zero length gives a valid empty pointer.
WCX_NODISCARD const uint8_t *wcx_record_queue_copy(wcx_record_queue *q, const void *bytes,
                                                   size_t len);

// Commits the open record.
void wcx_record_queue_commit(wcx_record_queue *q, uint64_t start_fs, uint64_t end_fs,
                             uint32_t flags);

// Drops the open record (its bytes are reclaimed at the next reset).
void wcx_record_queue_cancel(wcx_record_queue *q);

// The drain_records contract: copies the committed records to `out`
// (capacity *inout_count) and returns WC_DECODER_OK with *inout_count = the
// number written, or writes nothing, sets *inout_count to the number required
// and returns WC_DECODER_NEED_MORE_SLOTS. WC_DECODER_ERR when inout_count is
// NULL.
int32_t wcx_record_queue_drain(wcx_record_queue *q, WcRecord *out, size_t *inout_count);

#endif // WCX_STREAM_H
