// wavecrux_decoder.h — C-ABI header for the WaveCrux user-contributed
// decoder plugin system.
//
// A "decoder plugin" is a native shared library (.so / .dylib / .dll) built
// against this header. It declares one or more protocol decoders that the
// WaveCrux loader discovers at startup, registers into the
// `DecoderRegistry`, and feeds raw signal samples to.
//
// This file is the binding contract between WaveCrux and any plugin author.
// Compatible plugins can be written in any language that emits a stable C
// ABI (C, C++, Rust, Zig, …). Authors compile against this header and ship
// the resulting library.
//
// Status: Experimental, ABI version 1.4. This contract follows the
// versioning policy described in `CONTRIBUTING.md` ("Contributing a decoder
// plugin"). The short version:
//
//   * MAJOR version: incompatible changes (struct layout, semantics).
//     The loader rejects plugins built against a different MAJOR version.
//   * MINOR version: backward-compatible additions (new trailing struct
//     fields, new optional callbacks). New trailing fields default to
//     zero / NULL when an older plugin is loaded by a newer host. Plugins
//     compiled against an older minor version continue to work without
//     recompilation.
//
// Threading model
// ---------------
// The loader invokes `wavecrux_decoder_register`, `create`, `feed`, `flush`,
// and `destroy` single-threaded **per plugin handle**. Different plugins
// may be invoked concurrently on different threads. A plugin must not
// assume that all its handles share a thread.
//
// Lifetime and memory ownership
// -----------------------------
// All `const char*` strings stored in `WcDecoderDef` (id, display_name,
// manifest_json) are **borrowed by the loader** for the lifetime of the
// plugin's shared library — i.e. until the loader unloads the library at
// app shutdown or via "Reload plugins". The plugin owns these strings and
// must keep them valid for that entire window. Static string literals in
// the plugin's `.rodata` section are the simplest way to satisfy this
// requirement.
//
// Per-call output (transactions returned via `feed` / `flush`) follows a
// different rule. The plugin **owns** every `WcTransaction` it returns
// until the next call (or `destroy`) on the same handle, at which point
// the loader must have copied the transaction's strings out. In practice
// this means: the plugin can reuse a single buffer to emit transactions
// across calls, as long as it does not free or overwrite the previous
// batch before the loader has consumed it.
//
// The loader treats `WcDecoderDef` callbacks as opaque function pointers.
// It will never try to free, copy, or otherwise manipulate the callback
// addresses themselves.
//
// Forward compatibility
// ---------------------
// The host always reads exactly as many trailing struct fields as its own
// MINOR version defines. When an older plugin (compiled against an earlier
// MINOR version) returns a smaller struct, the host fills the missing
// trailing fields with zero. New optional callbacks added in a MINOR bump
// must therefore tolerate being NULL.
//
// Conversely, a newer plugin loaded by an older host: the host only reads
// the prefix of the struct it knows about; trailing fields the plugin
// added are silently ignored. Any feature the host doesn't know about is
// inert.
//
// MAJOR version bumps are rare and accompanied by a migration guide.

#ifndef WAVECRUX_DECODER_H
#define WAVECRUX_DECODER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ── ABI version ────────────────────────────────────────────────────────────
//
// Plugins must publish the ABI version they were built against via the
// `wavecrux_decoder_abi_version` entry point. The loader rejects plugins
// whose MAJOR component does not match the host's MAJOR.

#define WAVECRUX_DECODER_ABI_MAJOR 1
#define WAVECRUX_DECODER_ABI_MINOR 4

// The combined version word: (MAJOR << 16) | MINOR. Returned by
// `wavecrux_decoder_abi_version`. Use the helper macros
// `WAVECRUX_DECODER_ABI_GET_MAJOR(v)` / `_MINOR(v)` to decode.
#define WAVECRUX_DECODER_ABI_VERSION \
    ((((uint32_t)WAVECRUX_DECODER_ABI_MAJOR) << 16) | \
     ((uint32_t)WAVECRUX_DECODER_ABI_MINOR))

#define WAVECRUX_DECODER_ABI_GET_MAJOR(v) (((uint32_t)(v) >> 16) & 0xFFFFu)
#define WAVECRUX_DECODER_ABI_GET_MINOR(v) ((uint32_t)(v) & 0xFFFFu)

// ── return codes ──────────────────────────────────────────────────────────
//
// Used by `wavecrux_decoder_register` and the lifecycle callbacks. The
// loader treats any non-zero value from a callback as a fatal error for
// the affected handle (it will not be invoked further); the registration
// entry point reports success with 0 and an out-of-buffer condition with
// `WC_DECODER_NEED_MORE_SLOTS`.

#define WC_DECODER_OK                  0
#define WC_DECODER_ERR                 1
#define WC_DECODER_NEED_MORE_SLOTS     2

// ── opaque types ──────────────────────────────────────────────────────────

// Per-decoder-instance handle returned by `WcDecoderCreateFn`. The
// loader treats this as an opaque pointer; only the plugin's own
// callbacks dereference it.
typedef void* WcDecoderHandle;

// ── value types crossing the FFI boundary ──────────────────────────────────

// One sample of bit-level signal data.
//
// `bits_ptr` points to a packed-LSB-first bit array of length `bit_width`.
// `bit_width` is the sum of the bound signals' widths, packed in manifest
// declaration order. A signal whose manifest entry names a `width_param`
// (ABI 1.2) is packed at that parameter's configured width, so a plugin
// reads the same parameter from `config_json` to find each signal's offset.
// Each byte holds up to 8 bits; the trailing high bits of the final byte
// are unspecified for `bit_width` not divisible by 8 — plugins must mask
// them when reading. Special values (0/1/x/z) for VCD-style 4-state data
// are encoded by the loader using two bits per signal bit (low bit =
// value, high bit = "unknown"), but plugin authors can treat the buffer
// as opaque and only consume what their decoder needs.
//
// The pointer is valid only for the duration of the `feed` call. The
// loader may reuse the buffer after the call returns.
typedef struct WcSample {
    uint64_t       timestamp_fs;  // Sample timestamp, femtoseconds.
    const uint8_t* bits_ptr;      // Packed bit data, LSB-first.
    uint32_t       bit_width;     // Number of valid bits.
    uint32_t       _reserved0;    // Pad to 8-byte alignment; must be zero.
} WcSample;

// One decoded transaction emitted by the plugin.
//
// `label` is a short user-facing label (e.g. "MWr32 [0x1000] DW=0xDEAD").
// `fields_json` is a UTF-8 JSON object string describing structured
// fields — the same shape the open-core decoders emit through
// `DecodedTransaction.fields`. Both strings are owned by the plugin and
// must remain valid until the next call on the same handle.
//
// ABI 1.3 reserves one `fields_json` key, `short_label`: an abbreviated
// label (e.g. "UFC-NP" for "UpdateFC-NP VC0 H=0x01 D=0x040") the waveform
// lane draws when the block is too narrow for `label`. The full `label` is
// shown on hover and in the transaction table, and `short_label` is not
// listed as a field. An older host shows it as an ordinary field.
typedef struct WcTransaction {
    uint64_t    start_fs;     // Transaction start time, femtoseconds.
    uint64_t    end_fs;       // Transaction end time, femtoseconds.
    const char* label;        // Short display label, UTF-8 NUL-terminated.
    const char* fields_json;  // Structured fields, UTF-8 JSON object.
    uint32_t    is_error;     // Non-zero if this transaction is a flagged
                              // protocol violation.
    uint32_t    _reserved0;   // Pad to 8-byte alignment; must be zero.
} WcTransaction;

// ── streams (ABI 1.4) ─────────────────────────────────────────────────────
//
// A decoder may produce typed record streams for other decoders to read, and
// a decoder may read records instead of signals: a Data Link Layer decoder
// produces one record per TLP and a TLP decoder reads them. The manifest
// declares the streams ("outputs" and "inputs", see `manifest_json`); the
// callbacks are in `WcDecoderStreams`, reached from `WcDecoderDef.streams`.
//
// The host runs a chain one instance at a time over the whole decode range:
// every record an upstream instance produces, through its flush, is collected
// before the first record reaches a downstream instance. The host copies and
// checks every record; a reading decoder never sees another plugin's memory.

// Value kinds. A value's kind must be its field's declared type, or
// WC_VALUE_ABSENT for a field declared "optional".
#define WC_VALUE_ABSENT 0u  // no value
#define WC_VALUE_U64    1u  // `u64`: unsigned 64-bit                ("u64")
#define WC_VALUE_I64    2u  // `u64`: two's complement signed 64-bit ("i64")
#define WC_VALUE_BOOL   3u  // `u64`: 0 or 1                         ("bool")
#define WC_VALUE_BYTES  4u  // `ptr`, `len`: raw bytes               ("bytes")
#define WC_VALUE_STRING 5u  // `ptr`, `len`: UTF-8, no NUL needed    ("string")

// `WcRecord.flags`: the record is a protocol error (for example a packet
// whose CRC failed). It is still delivered; the stream's documentation says
// what a reader does with it.
#define WC_RECORD_ERROR 1u

typedef struct WcValue {
    uint32_t       kind;        // WC_VALUE_*
    uint32_t       _reserved0;  // must be zero
    uint64_t       u64;         // U64, I64, BOOL
    const uint8_t* ptr;         // BYTES, STRING; may be NULL when len is 0
    uint64_t       len;         // BYTES, STRING: byte count
} WcValue;                      // 32 bytes

typedef struct WcRecord {
    uint64_t       start_fs;    // femtoseconds, as the producer emitted them
    uint64_t       end_fs;
    const WcValue* values;      // `value_count` values, in field order
    uint32_t       value_count;
    uint32_t       port;        // drain_records: index into "outputs";
                                // feed_record: index into "inputs"
    uint32_t       flags;       // WC_RECORD_*
    uint32_t       _reserved0;  // must be zero
} WcRecord;                     // 40 bytes

// Producer: hand over the records completed since the previous call, for the
// outputs named in config_json's "outputs" (and no others). Same buffer
// contract as `wavecrux_decoder_register`: when the records do not fit, set
// *inout_count to the number required, write nothing, keep them, and return
// WC_DECODER_NEED_MORE_SLOTS; the host calls again with a larger buffer
// before any other call on the handle. Records may be in any order (the host
// sorts them). Lifetime as for transactions: the records, and the bytes their
// values point at, stay valid until the next call on the handle.
typedef int32_t (*WcDecoderDrainRecordsFn)(
    WcDecoderHandle handle,
    WcRecord*       out_records,
    size_t*         inout_count);

// Reader: one record from input `record->port`, with `value_count` equal to
// that input's field count and values in the INPUT's declared field order
// (the host maps fields by name). Same transaction buffer contract as `feed`:
// on WC_DECODER_NEED_MORE_SLOTS the record was not consumed and the host
// calls again with the same record and a larger buffer. The record and its
// values are valid for this call only; the host puts a NUL after STRING bytes.
typedef int32_t (*WcDecoderFeedRecordFn)(
    WcDecoderHandle  handle,
    const WcRecord*  record,
    WcTransaction*   out_transactions,
    size_t*          inout_count);

typedef struct WcDecoderStreams {
    uint32_t                struct_size;   // sizeof(WcDecoderStreams)
    uint32_t                _reserved0;    // must be zero
    WcDecoderDrainRecordsFn drain_records; // required when "outputs" is declared
    WcDecoderFeedRecordFn   feed_record;   // required when "inputs" is declared
} WcDecoderStreams;                        // 24 bytes

// ── lifecycle callback signatures ─────────────────────────────────────────
//
// All callbacks are invoked single-threaded per handle. A handle returned
// by `create` is passed back to `feed` / `flush` / `destroy` until
// `destroy` is invoked, after which the loader will not touch the handle
// again.
//
// `feed` and `flush` write decoded transactions through the
// `out_transactions` / `inout_count` out-parameters. The loader passes a
// buffer of length `*inout_count`; the plugin writes up to that many
// transactions and updates `*inout_count` to the number actually emitted.
// To emit more transactions than fit, the plugin returns
// `WC_DECODER_NEED_MORE_SLOTS` and the loader will retry with a larger
// buffer.
//
// Calls on a producing handle: create; for each sample, feed and then, when
// config_json requests an output, drain_records; flush and then drain_records;
// destroy. Calls on a reading handle: create; for each record in host order,
// feed_record and then, when config_json requests an output (a decoder that
// reads one stream and produces another), drain_records; flush and then, when
// it requests an output, drain_records; destroy. So a decoder in the middle of
// a chain never has to hold more than the records one call completes.
// `feed` is never called on a reading handle. Host order: each input's records
// sorted by (start_fs, end_fs) compared unsigned, stable in drain order; the
// inputs merged by the same key, a tie going to the lower input index.

// Construct a decoder instance. `config_json` carries the JSON-encoded
// configuration for this instance:
//
//   {"decoder_id": "<WcDecoderDef.id>",
//    "signal_bindings": {"<signal name>": "<waveform signal path>", ...},
//    "parameters": {"<parameter name>": <value>, ...},
//    "options": {"<parameter name>": <value>, ...}}
//
// `decoder_id` names the decoder being instantiated, so one `create`
// shared by several decoders can tell them apart. `options` repeats
// `parameters`. ABI 1.4 adds "outputs" for a producing decoder a reader is
// bound to and "inputs" for a reading decoder (see `manifest_json`).
// Returns NULL on construction failure.
typedef WcDecoderHandle (*WcDecoderCreateFn)(const char* config_json);

// Feed one sample to the instance. The plugin may write zero or more
// transactions to `out_transactions`.
typedef int32_t (*WcDecoderFeedFn)(
    WcDecoderHandle handle,
    const WcSample* sample,
    WcTransaction*  out_transactions,
    size_t*         inout_count);

// Flush any pending state at end-of-stream. The plugin may emit final
// transactions. Called once after the last `feed` for this handle.
typedef int32_t (*WcDecoderFlushFn)(
    WcDecoderHandle handle,
    WcTransaction*  out_transactions,
    size_t*         inout_count);

// Destroy a decoder instance. The loader will not invoke any further
// callbacks on this handle after `destroy` returns.
typedef void (*WcDecoderDestroyFn)(WcDecoderHandle handle);

// ── decoder definition ────────────────────────────────────────────────────
//
// A plugin returns one or more `WcDecoderDef` entries from
// `wavecrux_decoder_register`. Each entry describes one decoder.

typedef struct WcDecoderDef {
    // Unique decoder identifier. Convention: lowercase, dot-separated,
    // namespaced under the plugin's own name (e.g. "examples.onewire").
    // Two decoders with the same id collide; the loader logs a warning
    // and the second registration is rejected.
    const char* id;

    // User-facing decoder name. UTF-8. Localization is the host's job —
    // plugins can ship a single English label or extend this in a future
    // MINOR bump if needed.
    const char* display_name;

    // JSON manifest declaring signal bindings, parameters, and protocol
    // metadata. Same shape the open-core `DecoderDefinition.toJson`
    // emits. Required keys: "signals" (array of {name, bit_width?,
    // optional?}), "parameters" (array of {name, kind, default?}).
    // Additional keys are reserved for forward extension.
    //
    // ABI 1.2 adds two optional keys to a signal entry, for a bus that
    // comes in several widths:
    //
    //   {"name": "data",  "bit_width": 64, "width_param": "data_width",
    //    "width_scale": 1}
    //   {"name": "datak", "bit_width": 8,  "width_param": "data_width",
    //    "width_scale": 0.125}
    //
    // `width_param` names a declared parameter; the host packs the signal
    // at that parameter's value times `width_scale` (default 1, must be
    // positive, rounded up), falls back to `bit_width` when the value is
    // not an integer, and uses the same width to auto-bind and to filter
    // the signal picker. A `width_param` that names no declared parameter
    // makes the manifest invalid. An older host ignores both keys and
    // packs at `bit_width`, so one decoder still works there when bound to
    // signals of that width.
    //
    // ABI 1.3 adds an optional `auto_bind` object to a signal entry, naming
    // extra leaf names the host's auto-bind may match for that signal:
    //
    //   {"name": "datak", "bit_width": 8,
    //    "auto_bind": {"aliases": ["data_k"],
    //                  "suffixes": ["_data_k", "_datak"]}}
    //
    // `aliases` match a whole leaf name, `suffixes` its ending, both
    // case-insensitively, and both must be arrays of non-empty strings. They
    // are tried after an exact name match and before a fuzzy one; where a
    // suffix matches on several buses, the bus the other signals were found
    // on wins. An older host ignores the key.
    //
    // ABI 1.4 adds two optional keys:
    //
    //   "outputs": [{"name": "tlp", "stream": "pcie.tlp", "version": 1,
    //                "fields": [{"name": "bytes",   "type": "bytes"},
    //                           {"name": "seq",     "type": "u64"},
    //                           {"name": "lcrc_ok", "type": "bool"}]}]
    //   "inputs":  [{"name": "tlp", "stream": "pcie.tlp", "version": 1,
    //                "fields": [{"name": "bytes", "type": "bytes"}]},
    //               {"name": "peer", "stream": "pcie.tlp", "version": 1,
    //                "optional": true,
    //                "fields": [{"name": "bytes", "type": "bytes"}]}]
    //
    // Types: "u64", "i64", "bool", "bytes", "string". A field may add a "unit"
    // string (compared exactly, never converted), "optional": true (its value
    // may be absent) and "description". Names match [a-z][a-z0-9_]* and are
    // unique in their list; "stream" is two or more dot-separated lowercase
    // segments; "version" is an integer from 1. An input may add "display_name"
    // and "optional": true (it may be left unbound).
    //
    // The host binds an input to one output of one other decoder instance,
    // chosen by the user, only when the stream and version are equal and:
    //   - every input field that exists in the output (by name) has the same
    //     type and unit there, whether or not either side declares it optional;
    //   - every input field that is not optional exists in the output and is
    //     not optional there.
    // An optional input field missing from the output is delivered as
    // WC_VALUE_ABSENT. A reader therefore only ever sees a value of its field's
    // declared type, or WC_VALUE_ABSENT for a field it declared optional.
    // An output may gain fields in a later release under the same version;
    // removing a field, changing its type or unit, or making it optional needs
    // a new version.
    //
    // A decoder that declares "inputs" declares no signals. Its config_json
    // carries "inputs": {"<input>": true | false} (whether it is bound) and no
    // signal bindings. A producing decoder's config_json carries
    // "outputs": {"<output>": true}, naming the outputs the host will drain; it
    // queues records only for those. A reading decoder whose config_json has
    // no "inputs" key is running in a host older than ABI 1.4 and should say so
    // in one error transaction from flush.
    //
    // A manifest that declares "outputs" or "inputs" from a plugin reporting a
    // MINOR version below 4 is invalid. A decoder declaring "outputs" must
    // provide `drain_records`; one declaring "inputs" must provide
    // `feed_record`.
    const char* manifest_json;

    // Lifecycle callbacks. All are required in ABI 1.0.
    WcDecoderCreateFn  create;
    WcDecoderFeedFn    feed;
    WcDecoderFlushFn   flush;
    WcDecoderDestroyFn destroy;

    // ABI 1.4: the decoder's stream callbacks, or NULL when it declares no
    // "outputs" or "inputs". The host reads this field only from a plugin
    // that reports MINOR 4 or later. Static storage, like the strings above.
    const WcDecoderStreams* streams;

    // Reserved trailing field; defaults to zero in older plugins. Reserved
    // for a future MINOR addition: plugins should initialize it to zero.
    uint64_t _reserved1;
} WcDecoderDef;

// ── required entry points ─────────────────────────────────────────────────
//
// Every plugin must export both of these symbols.

// Returns the ABI version the plugin was built against, encoded as
// `WAVECRUX_DECODER_ABI_VERSION`. The loader compares MAJOR components
// and rejects mismatches with a diagnostic in the Settings panel.
uint32_t wavecrux_decoder_abi_version(void);

// Populate `out_defs` (an array of `*inout_count` slots) with the
// decoders the plugin contributes. On entry, `*inout_count` is the
// number of slots the loader has provided. On return, `*inout_count` is
// the number of decoders actually written.
//
// Returns:
//   * `WC_DECODER_OK` on success.
//   * `WC_DECODER_NEED_MORE_SLOTS` when the plugin has more decoders
//     than slots provided. `*inout_count` is set to the total required
//     count, the buffer is left untouched, and the loader will retry.
//   * `WC_DECODER_ERR` on internal error; the loader will skip the
//     plugin and log the failure.
int32_t wavecrux_decoder_register(WcDecoderDef* out_defs,
                                  size_t*       inout_count);

// ── optional entry points (ABI 1.1+) ──────────────────────────────────────
//
// These symbols are OPTIONAL. The host resolves them by name and tolerates
// their absence — a plugin built against ABI 1.0 (or one that simply
// chooses not to export them) continues to load and behave exactly as
// before. They let a plugin that contributes many decoders present a
// single, meaningful identity in the Settings → Decoders plugin card,
// instead of the host falling back to the first decoder's display name.

// Returns a short, user-facing name for the plugin as a whole (e.g.
// "WaveCrux SigRok Bridge"), UTF-8 NUL-terminated. The host shows this as
// the plugin card title. Return NULL — or omit the symbol entirely — to
// let the host fall back to the first contributed decoder's display name.
//
// The returned string is borrowed by the host for the lifetime of the
// plugin's shared library, exactly like the strings in `WcDecoderDef`. A
// static string literal in `.rodata` is the simplest way to satisfy this.
const char* wavecrux_decoder_plugin_name(void);

// Returns a one-line description for the plugin (e.g. an origin or license
// notice), UTF-8 NUL-terminated, shown beneath the plugin name. Return
// NULL — or omit the symbol — to show nothing. Same borrowing rule as
// `wavecrux_decoder_plugin_name`.
const char* wavecrux_decoder_plugin_description(void);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // WAVECRUX_DECODER_H
