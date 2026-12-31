// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// Section references are to decoders/pcie/SPEC.md. Every `error` sentence
// is the fixed text of §10.1.

#include "pcie_fe_common.h"

#include <string.h>

#include "wcx/json_writer.h"

uint32_t pcie_tlp_seq(const uint8_t head[PCIE_HEAD_KEEP]) {
    // Wire: {0000b, seq[11:8]}, seq[7:0] (protocol-notes.md §4).
    return ((uint32_t)(head[0] & 0x0Fu) << 8u) | head[1];
}

static const char *trunc_by_name(pcie_trunc_by by) {
    switch (by) {
        case PCIE_TRUNC_STP:
            return "STP";
        case PCIE_TRUNC_SDP:
            return "SDP";
        case PCIE_TRUNC_COM:
            return "COM";
        case PCIE_TRUNC_RXVALID:
            return "rxvalid";
        case PCIE_TRUNC_TXELECIDLE:
            return "txelecidle";
        case PCIE_TRUNC_ELECIDLE:
            return "electrical idle";
        case PCIE_TRUNC_END_OF_TRACE:
            return "end of trace";
        case PCIE_TRUNC_RATE:
            return "rate change";
        case PCIE_TRUNC_FRAMING:
            return "framing error";
        default: /* defensive: every pcie_trunc_by is handled above */
            return "?";
    }
}

// {"type":<type>,"symbol":"0x..","error":<error>} with the given label.
static void emit_symbol_error(pcie_sink *sink, const pcie_event *ev, const char *type,
                              const char *label, const char *error) {
    wcx_json j;
    wcx_json_begin(&j, pcie_sink_arena(sink));
    wcx_json_add_str(&j, "type", type);
    wcx_json_add_hex(&j, "symbol", ev->u.symbol, 2);
    wcx_json_add_str(&j, "error", error);
    pcie_sink_emit(sink, ev->start_fs, ev->end_fs, label, wcx_json_end(&j), true);
}

static void emit_truncated(pcie_sink *sink, const pcie_event *ev) {
    wcx_arena *a = pcie_sink_arena(sink);
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "truncated");
    wcx_json_add_str(&j, "packet", ev->u.truncated.tlp ? "tlp" : "dllp");
    wcx_json_add_u64(&j, "symbols", ev->u.truncated.symbols);
    wcx_json_add_str(&j, "error",
                     ev->gen3 ? "The packet ended before the length its token gives." // §13.10
                              : "The packet ended without END or EDB.");
    const char *label =
        wcx_arena_printf(a, "Packet truncated by %s", trunc_by_name(ev->u.truncated.by));
    if (!ev->u.truncated.tlp) {
        pcie_sink_emit(sink, ev->start_fs, ev->end_fs, label, wcx_json_end(&j), true);
        return;
    }
    // §14: a cut TLP is still a record: what arrived after the sequence
    // number, flagged truncated (no LCRC was received to check).
    pcie_tlp_rec rec;
    memset(&rec, 0, sizeof rec);
    uint8_t head[PCIE_HEAD_KEEP] = {0};
    const uint64_t kept = ev->u.truncated.body_kept;
    if (ev->u.truncated.body != NULL) {
        memcpy(head, ev->u.truncated.body, kept < sizeof head ? (size_t)kept : sizeof head);
    }
    rec.seq = pcie_tlp_seq(head);
    rec.truncated = true;
    pcie_tlp_bytes(ev->u.truncated.body, kept, ev->u.truncated.symbols, false, &rec);
    pcie_sink_emit_tlp(sink, ev->start_fs, ev->end_fs, label, wcx_json_end(&j), true, &rec);
}

static void emit_unmatched_end(pcie_sink *sink, const pcie_event *ev) {
    wcx_arena *a = pcie_sink_arena(sink);
    const char *name = ev->u.symbol == PCIE_K_EDB ? "EDB" : "END";
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "unmatched_end");
    wcx_json_add_str(&j, "error", "END or EDB arrived with no packet open.");
    pcie_sink_emit(sink, ev->start_fs, ev->end_fs, wcx_arena_printf(a, "%s without start", name),
                   wcx_json_end(&j), true);
}

static void emit_stray(pcie_sink *sink, const pcie_event *ev) {
    wcx_json j;
    wcx_json_begin(&j, pcie_sink_arena(sink));
    wcx_json_add_str(&j, "type", "stray_data");
    wcx_json_add_u64(&j, "symbols", ev->u.stray.count);
    wcx_json_add_hex(&j, "first", ev->u.stray.first, 2);
    wcx_json_add_str(&j, "error", "Data outside a packet or ordered set; logical idle is 0x00.");
    pcie_sink_emit(sink, ev->start_fs, ev->end_fs, "Data outside a packet", wcx_json_end(&j), true);
}

void pcie_fe_emit_dllp_edb(pcie_sink *sink, const pcie_event *ev) {
    wcx_json j;
    wcx_json_begin(&j, pcie_sink_arena(sink));
    wcx_json_add_str(&j, "type", "dllp_edb");
    wcx_json_add_u64(&j, "symbols", ev->u.packet.length);
    wcx_json_add_str(&j, "error", "A DLLP cannot be ended by EDB.");
    pcie_sink_emit(sink, ev->start_fs, ev->end_fs, "DLLP ended by EDB", wcx_json_end(&j), true);
}

// §12.10, §12.12: `STP on lane 2`.
static void emit_framing_lane(pcie_sink *sink, const pcie_event *ev) {
    wcx_arena *a = pcie_sink_arena(sink);
    const unsigned lane = ev->u.lane_sym.lane;
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "framing_lane");
    wcx_json_add_hex(&j, "symbol", ev->u.lane_sym.symbol, 2);
    wcx_json_add_u64(&j, "lane", lane);
    wcx_json_add_str(&j, "error",
                     "A packet starts on lane 0 (x2, x4) or on a lane that is a multiple of 4 "
                     "(x8 and wider).");
    pcie_sink_emit(sink, ev->start_fs, ev->end_fs,
                   wcx_arena_printf(a, "%s on lane %u",
                                    ev->u.lane_sym.symbol == PCIE_K_STP ? "STP" : "SDP", lane),
                   wcx_json_end(&j), true);
}

// §13.9: one framing error. The label, the reason name and the sentence per
// reason; `symbol`, `length` or the sync header after `reason`.
typedef struct framing_text {
    const char *reason;
    const char *error;
} framing_text;

static const framing_text k_framing[] = {
    [PCIE_FR_SYNC_HEADER] = {"sync_header",
                             "A block's sync header is 01 (ordered set) or 10 (data)."},
    [PCIE_FR_SYNC_HEADER_LANES] = {"sync_header_lanes",
                                   "Every lane of a link sends the same kind of block at once."},
    [PCIE_FR_TOKEN] = {"token", "A data stream holds only IDL, SDP, STP, EDB and EDS tokens and "
                                "the packets they start."},
    [PCIE_FR_SDP] = {"sdp", "The SDP token is 0xF0 followed by 0xAC."},
    [PCIE_FR_STP_CRC] = {"stp_crc",
                         "The STP token's Frame CRC and Frame Parity do not match its Length."},
    [PCIE_FR_STP_LENGTH] = {"stp_length", "An STP token's Length counts at least 5 DW: the token, "
                                          "a 3-DW header and the LCRC."},
    [PCIE_FR_EDB_ALONE] = {"edb", "EDB is four 0xC0 symbols right after a TLP."},
    [PCIE_FR_EDB_MALFORMED] = {"edb", "EDB is four 0xC0 symbols right after a TLP."},
    [PCIE_FR_EDS_POSITION] = {"eds_position", "EDS takes the last four symbols of a data block."},
    [PCIE_FR_OS_WITHOUT_EDS] = {"os_without_eds", "An ordered set block inside a data stream "
                                                  "must follow an EDS token."},
    [PCIE_FR_DATA_AFTER_EDS] = {"data_after_eds",
                                "After EDS the next block is an ordered set block."},
};

static void emit_framing(pcie_sink *sink, const pcie_event *ev) {
    wcx_arena *a = pcie_sink_arena(sink);
    const unsigned r = (unsigned)ev->u.framing.reason;
    if (r >= sizeof k_framing / sizeof k_framing[0]) {
        return; /* defensive: every reason has a row */
    }
    const char *lane = ev->u.framing.has_lane
                           ? wcx_arena_printf(a, " (lane %u)", (unsigned)ev->u.framing.lane)
                           : "";
    const char sh[5] = {'0', 'b', (ev->u.framing.sh & 2u) != 0 ? '1' : '0',
                        (ev->u.framing.sh & 1u) != 0 ? '1' : '0', '\0'};
    const unsigned sym = ev->u.framing.symbol;
    const char *label = NULL;
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "framing_error");
    wcx_json_add_str(&j, "reason", k_framing[r].reason);
    switch (ev->u.framing.reason) {
        case PCIE_FR_SYNC_HEADER:
            label = wcx_arena_printf(a, "Framing error: sync header %s%s", sh, pcie_str(lane));
            wcx_json_add_str(&j, "sync_header", sh);
            if (ev->u.framing.has_lane) {
                wcx_json_add_u64(&j, "lane", ev->u.framing.lane);
            }
            break;
        case PCIE_FR_SYNC_HEADER_LANES:
            label = wcx_arena_printf(a, "Framing error: lane %u sync header differs",
                                     (unsigned)ev->u.framing.lane);
            wcx_json_add_str(&j, "sync_header", sh);
            wcx_json_add_u64(&j, "lane", ev->u.framing.lane);
            break;
        case PCIE_FR_TOKEN:
            label = wcx_arena_printf(a, "Framing error: 0x%02X is not a framing token", sym);
            wcx_json_add_hex(&j, "symbol", sym, 2);
            break;
        case PCIE_FR_SDP:
            label = wcx_arena_printf(a, "Framing error: SDP second symbol 0x%02X", sym);
            wcx_json_add_hex(&j, "symbol", sym, 2);
            break;
        case PCIE_FR_STP_CRC:
            label = "Framing error: STP frame CRC or parity";
            wcx_json_add_hex(&j, "symbol", sym, 2);
            break;
        case PCIE_FR_STP_LENGTH:
            label = wcx_arena_printf(a, "Framing error: STP length %u DW",
                                     (unsigned)ev->u.framing.length);
            wcx_json_add_u64(&j, "length", ev->u.framing.length);
            break;
        case PCIE_FR_EDB_ALONE:
            label = "Framing error: EDB not after a TLP";
            wcx_json_add_hex(&j, "symbol", sym, 2);
            break;
        case PCIE_FR_EDB_MALFORMED:
            label = "Framing error: malformed EDB";
            wcx_json_add_hex(&j, "symbol", sym, 2);
            break;
        case PCIE_FR_EDS_POSITION:
            label = "Framing error: EDS not at the end of a block";
            break;
        case PCIE_FR_OS_WITHOUT_EDS:
            label = "Framing error: ordered set block without EDS";
            break;
        case PCIE_FR_DATA_AFTER_EDS:
            label = "Framing error: data block after EDS";
            break;
        default: /* defensive: every reason is handled above */
            return;
    }
    wcx_json_add_str(&j, "error", k_framing[r].error);
    pcie_sink_emit(sink, ev->start_fs, ev->end_fs, label, wcx_json_end(&j), true);
}

// §13.10: a run of blocks (or edges) that were not decoded. Not an error.
static void emit_not_decoded(pcie_sink *sink, const pcie_event *ev) {
    static const char *const k_label[] = {
        [PCIE_ND_NO_STREAM] = "Data not decoded (no data stream)",
        [PCIE_ND_UNSYNCED] = "Not decoded (scrambler not synchronised)",
        [PCIE_ND_SIGNALS] = "8.0 GT/s not decoded (startblock or syncheader not bound)",
    };
    static const char *const k_reason[] = {
        [PCIE_ND_NO_STREAM] = "no_stream",
        [PCIE_ND_UNSYNCED] = "unsynced",
        [PCIE_ND_SIGNALS] = "signals",
    };
    const unsigned r = (unsigned)ev->u.not_decoded.reason;
    if (r >= sizeof k_label / sizeof k_label[0]) {
        return; /* defensive: every reason has a row */
    }
    wcx_json j;
    wcx_json_begin(&j, pcie_sink_arena(sink));
    wcx_json_add_str(&j, "type", "not_decoded");
    wcx_json_add_str(&j, "reason", k_reason[r]);
    wcx_json_add_u64(&j, ev->u.not_decoded.reason == PCIE_ND_SIGNALS ? "edges" : "blocks",
                     ev->u.not_decoded.count);
    pcie_sink_emit(sink, ev->start_fs, ev->end_fs, k_label[r], wcx_json_end(&j), false);
}

void pcie_fe_emit_error(pcie_sink *sink, const pcie_event *ev) {
    wcx_arena *a = pcie_sink_arena(sink);
    const unsigned sym = ev->u.symbol;
    switch (ev->kind) {
        case PCIE_EV_INVALID_K:
            emit_symbol_error(sink, ev, "invalid_k",
                              wcx_arena_printf(a, "Invalid K symbol 0x%02X", sym),
                              "Not a PCIe control symbol.");
            break;
        case PCIE_EV_K_IN_PACKET:
            emit_symbol_error(sink, ev, "k_in_packet",
                              wcx_arena_printf(a, "Invalid K symbol in packet 0x%02X", sym),
                              "A control symbol other than END or EDB appeared inside a packet.");
            break;
        case PCIE_EV_UNEXPECTED_K:
            emit_symbol_error(sink, ev, "unexpected_k",
                              wcx_arena_printf(a, "Unexpected K symbol 0x%02X", sym),
                              "A control symbol appeared outside an ordered set or packet.");
            break;
        case PCIE_EV_UNKNOWN_OS:
            if (sink->runs) {
                // §12.12: repeated on a multi-lane link, it forms a run.
                pcie_sink_run(sink, PCIE_ERR_UNKNOWN_OS, sym, ev->start_fs, ev->end_fs);
                break;
            }
            emit_symbol_error(sink, ev, "unknown_os", "Unknown ordered set",
                              "COM was not followed by a recognised ordered set.");
            break;
        case PCIE_EV_TRUNCATED:
            emit_truncated(sink, ev);
            break;
        case PCIE_EV_UNMATCHED_END:
            emit_unmatched_end(sink, ev);
            break;
        case PCIE_EV_STRAY_RUN:
            emit_stray(sink, ev);
            break;
        case PCIE_EV_FRAMING_LANE:
            emit_framing_lane(sink, ev);
            break;
        case PCIE_EV_PAD_MISPLACED:
            // §12.10 needs a row of two lanes or more, so the sink forms runs.
            pcie_sink_run(sink, PCIE_ERR_PAD, ev->u.lane_sym.lane, ev->start_fs, ev->end_fs);
            break;
        case PCIE_EV_UNKNOWN_BLOCK:
            emit_symbol_error(sink, ev, "unknown_os", "Unknown ordered set",
                              "The block is not a recognised 8.0 GT/s ordered set.");
            break;
        case PCIE_EV_FRAMING:
            emit_framing(sink, ev);
            break;
        case PCIE_EV_NOT_DECODED:
            emit_not_decoded(sink, ev);
            break;
        case PCIE_EV_SDS:
        case PCIE_EV_TS:
        case PCIE_EV_SKP:
        case PCIE_EV_FTS:
        case PCIE_EV_EIOS:
        case PCIE_EV_EIEOS:
        case PCIE_EV_IDLE_RUN:
        case PCIE_EV_PACKET:
        case PCIE_EV_BREAK:
        default: /* defensive: not an error event; the front ends never pass one */
            break;
    }
}
