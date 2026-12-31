// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// The host emulator's core: everything WaveCrux's
// _PluginProtocolDecoder.decode() does (lib/services/decoders/ffi/
// ffi_decoder_loader_io.dart lines 902-1125), split into
//
//   input.c      the inputs decode() is given: the instance configuration
//                (decoder_config_dialog.dart seeding + _serializeConfig),
//                the timeline (_collectTimestamps) and the time base
//                (_fsPerTick);
//   session.c    the create / feed... / flush / destroy loop with the
//                loader's NEED_MORE_SLOTS handling and string copying
//                (_drainTransactions);
//   output.c     canonical JSON output, expected-file parsing, fuzz seeds;
//   lifecycle.c  the --lifecycle contract checks;
//   records.c    ABI 1.4 records: drain_records, the checks, canonical lines;
//   chain.c      ABI 1.4 --chain: decoders feeding decoders, as decodeAll
//                runs a decode plan (lib/services/decoders/decoder_chain.dart).

#ifndef WCXH_HOST_H
#define WCXH_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "plugin.h"
#include "vcd.h"
#include "wavecrux_decoder.h"
#include "wcx/error.h"
#include "wcx/export.h"
#include "wcx/manifest.h"

// ── input ───────────────────────────────────────────────────────────────────

typedef struct wcxh_param_override {
    const char *name;
    const char *value; // text from --param name=value, typed by the parameter's kind
} wcxh_param_override;

typedef struct wcxh_setup {
    const char *decoder_id; // --decoder; the bindings file's "decoder" wins
    const char *vcd_path;   // ignored for a reading decoder
    const char *bindings_path;
    // Instead of bindings_path: a bindings object in memory (a --chain entry),
    // named in messages by bindings_name.
    const char *bindings_text;
    size_t bindings_len;
    const char *bindings_name;
    const wcxh_param_override *params;
    size_t param_count;
    const char *records_output; // --records: the output whose records are printed
    // A reading decoder (--chain only): the time base of the chain's VCD;
    // zero outside a chain, where a reading decoder is refused.
    uint64_t fs_per_tick;
} wcxh_setup;

typedef struct wcxh_input {
    const WcDecoderDef *def;
    size_t def_index; // position in register order
    wcx_manifest manifest;
    char *vcd_text;
    size_t vcd_len;
    wcxh_vcd vcd;
    bool bound[WCX_MAX_SIGNALS];               // per manifest signal
    size_t vcd_sig[WCX_MAX_SIGNALS];           // its signal in vcd.sigs, when bound
    char *binding_ref[WCX_MAX_SIGNALS];        // its signal_bindings value, when bound
    char *param_json[WCX_MANIFEST_MAX_PARAMS]; // compact JSON value per parameter
    uint32_t bits_per_sample;
    uint64_t fs_per_tick;
    uint64_t *timeline; // ticks, ascending, unique
    size_t timeline_count;
    char *config_json; // what WaveCrux passes to create
    // ABI 1.4: the outputs requested in config_json "outputs" (drained after
    // every call), whether any is, and the one --records prints.
    bool out_req[WCX_MAX_STREAM_PORTS];
    bool records;
    size_t record_port; // SIZE_MAX: none printed
    // ABI 1.4: a reading decoder (it declares inputs; --chain only). It has no
    // signals and no timeline; config_json "inputs" says which are bound.
    bool reader;
    bool in_bound[WCX_MAX_STREAM_PORTS];
} wcxh_input;

// A producer reads the VCD; a decoder that declares inputs is a reader and
// needs s->fs_per_tick (it runs only in a chain).
WCX_NODISCARD bool wcxh_input_build(wcxh_input *in, const wcxh_plugin *p, const wcxh_setup *s,
                                    wcx_error *err);
// Rebuilds config_json after out_req or in_bound changed; false when out of
// memory.
WCX_NODISCARD bool wcxh_input_refresh_config(wcxh_input *in);
void wcxh_input_free(wcxh_input *in);

// A variation of the configuration, for the lifecycle tests.
typedef struct wcxh_config_variant {
    size_t param;            // replace this parameter's value (SIZE_MAX: none)
    const char *param_value; // raw text written in its place
    bool drop_bindings;
    const char *decoder_id; // raw text replacing the decoder_id value (NULL: keep)
} wcxh_config_variant;

// The configuration, optionally varied; malloc'd (NULL on failure).
char *wcxh_build_config(const wcxh_input *in, const wcxh_config_variant *v);

// ── a decode run ────────────────────────────────────────────────────────────

typedef struct wcxh_tx {
    uint64_t start; // ticks (floor of start_fs)
    uint64_t end;   // ticks (ceil of end_fs)
    char *label;
    char *fields; // canonical fields object
    bool is_error;
} wcxh_tx;

typedef struct wcxh_txlist {
    wcxh_tx *items;
    size_t count;
    size_t cap;
} wcxh_txlist;

typedef struct wcxh_run_opts {
    size_t slots;        // slots offered on the first call (WaveCrux: 16)
    bool reset_slots;    // offer `slots` again on every call, not just the first
    bool fresh_bits;     // a new bits buffer for every feed, freed right after it
    bool strict;         // soft contract breaches (non-object fields_json, ...) are violations
    const char *config;  // instead of in->config_json
    bool null_config;    // pass NULL to create
    size_t max_samples;  // feed at most this many samples
    bool override_width; // claim `width` in every WcSample (buffer sized to match)
    uint32_t width;
    bool skip_flush;
} wcxh_run_opts;

void wcxh_run_opts_default(wcxh_run_opts *o);

// ABI 1.4: one value of a record, copied out of the plugin.
typedef struct wcxh_value {
    uint32_t kind; // WC_VALUE_*
    uint64_t u64;  // U64, I64, BOOL
    uint8_t *ptr;  // BYTES, STRING: a copy with a NUL after it (malloc'd); NULL otherwise
    size_t len;
} wcxh_value;

// ABI 1.4: one record, with its times for host order, its values (for a
// reader in a chain) and its canonical line (records.c).
typedef struct wcxh_rec {
    uint64_t start_fs;
    uint64_t end_fs;
    size_t order; // drain order, for a stable sort
    uint32_t port;
    bool is_error;
    wcxh_value *values; // the output's fields, in its declared order
    size_t value_count;
    char *line;
} wcxh_rec;

typedef struct wcxh_reclist {
    wcxh_rec *items;
    size_t count;
    size_t cap;
} wcxh_reclist;

typedef struct wcxh_run {
    wcxh_txlist tx;
    wcxh_reclist rec; // when the input requests records
    bool created;
    int32_t stop_rc;       // WC_DECODER_OK unless a call failed
    const char *stop_call; // "feed" or "flush"
    size_t calls;
    size_t need_more; // NEED_MORE_SLOTS responses
    unsigned violations;
    char violation[512]; // the first one
    unsigned warnings;
    char warning[512]; // the first one
} wcxh_run;

void wcxh_run_decode(const wcxh_input *in, const wcxh_run_opts *o, wcxh_run *r);

// ABI 1.4: the records a reading decoder is fed, already in host order
// (values in the INPUT's field order, port = the input's index); the memory
// belongs to the caller.
typedef struct wcxh_feed {
    const WcRecord *records;
    size_t count;
} wcxh_feed;

// A reading decoder's run (the loader's decodeRecords): create; for each
// record feed_record with the NEED_MORE_SLOTS retry, then drain_records when
// an output is requested; flush and drain; destroy.
void wcxh_run_records(const wcxh_input *in, const wcxh_feed *feed, const wcxh_run_opts *o,
                      wcxh_run *r);

// ── chain (ABI 1.4, --chain <file>; chain.c) ────────────────────────────────

typedef struct wcxh_chain_opts {
    const char *chain_path;
    const char *vcd_path;
    const char *records_stage; // --records <id>: print that stage's records
    size_t slots;              // --slots, for every stage
} wcxh_chain_opts;

typedef struct wcxh_chain_out {
    wcxh_run run; // the printed stage's run
    bool records; // print its records (of record_port) instead of its transactions
    size_t record_port;
    unsigned violations; // ABI contract violations, every stage together
} wcxh_chain_out;

// Runs every stage of the chain over the VCD, in the chain file's order, as
// WaveCrux's decodeAll runs a decode plan; fills `out` with the printed
// stage. Notes and violations go to stderr. True on success; false with
// `err` for bad usage or input (exit 2).
WCX_NODISCARD bool wcxh_chain_run(const wcxh_chain_opts *o, wcxh_chain_out *out, wcx_error *err);
void wcxh_chain_out_free(wcxh_chain_out *out);

// Two instances fed alternately, sample by sample (no shared state allowed).
void wcxh_run_pair(const wcxh_input *in, const wcxh_run_opts *o, wcxh_run *a, wcxh_run *b);

void wcxh_run_free(wcxh_run *r);
void wcxh_txlist_free(wcxh_txlist *l);

// ── output ──────────────────────────────────────────────────────────────────

// One transaction as its canonical line (malloc'd).
char *wcxh_tx_line(const wcxh_tx *tx);

// The whole list: "[\n" + one line per transaction joined by ",\n" + "\n]\n".
char *wcxh_format(const wcxh_txlist *l);

// Index of the first difference, or SIZE_MAX when equal.
size_t wcxh_first_difference(const wcxh_txlist *a, const wcxh_txlist *b);

// Canonical order for an order-insensitive comparison (--sort): by
// startTime, then endTime, label, isError, fields. Two lists with the same
// transactions in a different order sort to identical lists.
void wcxh_txlist_sort(wcxh_txlist *l);

// Parses an expected file into canonical transactions.
WCX_NODISCARD bool wcxh_parse_expected(const char *text, size_t len, wcxh_txlist *out,
                                       wcx_error *err);

// Writes the input as a seed for the shared fuzz driver.
WCX_NODISCARD bool wcxh_write_fuzz_seed(const wcxh_input *in, const char *path, wcx_error *err);

// ── records (ABI 1.4) ───────────────────────────────────────────────────────

// The canonical line of record `r` of output `port` (malloc'd), or NULL with
// the broken rule in `why`.
char *wcxh_record_line(const wcx_manifest *m, size_t port, const WcRecord *r, char *why,
                       size_t why_cap);

// drain_records with the loader's retry, starting from *slots (kept between
// calls); every record checked (its port must be one of the `requested`
// outputs, an array of m->output_count flags) and appended with a copy of its
// values. False with `why` when the instance must stop: *stop_rc is the code
// drain_records returned when it was not OK (the plugin stopped itself, as
// the loader's drain_records-error), else WC_DECODER_OK and the records broke
// the contract.
WCX_NODISCARD bool wcxh_drain_records(const wcx_manifest *m, const bool *requested,
                                      const WcDecoderDef *def, WcDecoderHandle h, size_t *slots,
                                      wcxh_reclist *out, int32_t *stop_rc, char *why,
                                      size_t why_cap);

// Appends `r` (already checked) with a copy of its values; takes `line`.
WCX_NODISCARD bool wcxh_reclist_add(wcxh_reclist *l, const WcRecord *src, char *line);
// Host order: by start_fs, then end_fs (unsigned), stable in drain order.
void wcxh_reclist_sort(wcxh_reclist *l);
// "[\n" + one line per record of output `port` (SIZE_MAX: every record)
// joined by ",\n" + "\n]\n" (malloc'd).
char *wcxh_reclist_format(const wcxh_reclist *l, size_t port);
// The number of records of output `port`.
size_t wcxh_reclist_count(const wcxh_reclist *l, size_t port);
void wcxh_reclist_free(wcxh_reclist *l);

// ── lifecycle ───────────────────────────────────────────────────────────────

// Runs the ABI contract checks; prints one line per check to `log`.
// Returns the number of failed checks.
unsigned wcxh_lifecycle(const wcxh_input *in, FILE *log);

#endif // WCXH_HOST_H
