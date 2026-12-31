// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// One symbol pipeline (SPEC.md §5): descrambler, ordered-set recogniser,
// packet framer and idle/stray-data run tracking, for a stream of symbols
// in wire order. It knows nothing about transactions: it reports protocol
// units and errors as events, and a front end (pcie_pipe_fe.c for the PIPE
// decoder, pcie_dll_fe.c for the Data Link Layer decoder) turns them into
// transactions. The scrambling detector (pcie_detector.c) runs two of these
// side by side, one descrambling and one not, until it knows which is right.
//
// The state machine (one switch over pcie_pstate in pcie_pipeline.c):
//
//   OUT ──COM──▶ OS_START ──D/PAD──▶ OS_TS (15 symbols) ──▶ TS1/TS2 or unknown_os
//    │              ├──SKP──▶ OS_SKP (1..5, stops at the first non-SKP) ──▶ SKP
//    │              ├──FTS──▶ OS_FTS (×3) ──▶ FTS      ├──IDL──▶ OS_IDL (×3) ──▶ EIOS
//    │              ├──EIE──▶ OS_EIE (×14) ──▶ OS_EIE_END ──D10.2──▶ EIEOS
//    │              └──other──▶ unknown_os
//    ├──STP/SDP──▶ PKT ──END/EDB──▶ packet closed
//    │              ├──COM/STP/SDP──▶ truncated, then as from OUT
//    │              └──other K──▶ k_in_packet or invalid_k; the packet is dropped
//    ├──END/EDB──▶ unmatched_end     ├──unknown K──▶ invalid_k
//    ├──PAD/SKP/FTS/IDL/EIE──▶ unexpected_k
//    └──D──▶ idle run (0x00) or stray-data run (anything else)
//
// Packet bodies are never stored: the framer keeps the first PCIE_HEAD_KEEP
// bytes (sequence number, TLP header, or the whole 6-byte DLLP), the last 4
// bytes, and a running CRC-32 over everything before those last 4, which is
// all the front ends and the lock rule of SPEC.md §5.5 need. So there is no
// ceiling on packet length and no allocation per packet.

#ifndef PCIE_PIPELINE_H
#define PCIE_PIPELINE_H

#include <stdbool.h>
#include <stdint.h>

#include "pcie_scrambler.h"
#include "pcie_symbols.h"

// Body bytes kept verbatim: a DLLP is exactly 6 (SPEC.md §8.1); a TLP's
// sequence number (2) and the header bytes the light decode reads (4) are
// the first 6 (§8.2). 8 keeps the arithmetic byte-aligned.
#define PCIE_HEAD_KEEP 8u

// The longest TLP (SPEC.md §13 of the record stream; PCIe Base 2.1 §2.2): a
// 4-DW header, 1024 DW of data and a 1-DW ECRC.
#define PCIE_TLP_MAX_BYTES (16u + 4096u + 4u)
// When a `pcie.tlp` output is requested the framers also keep whole packet
// bodies, up to the sequence number, the longest TLP and the LCRC; a longer
// body cannot hold a valid TLP and keeps its first PCIE_BODY_KEEP_MAX bytes.
#define PCIE_BODY_KEEP_MAX (2u + PCIE_TLP_MAX_BYTES + 4u)

// TS1/TS2 body: symbols 1-15 after COM (protocol-notes.md §2).
#define PCIE_TS_BODY 15u

// Lanes a link may bind (SPEC.md §12.1).
#define PCIE_MAX_LANES 16u

// The per-lane view of one round's ordered set (SPEC.md §12.9), given to the
// pipeline before the round's COM and kept with the TS1/TS2 or SKP OS that
// COM starts. `bound` is 0 on an x1 link: no per-lane fields.
typedef struct pcie_os_lanes {
    uint8_t bound;     // bound lanes, physical 0..bound-1
    uint16_t ts;       // bit l: lane l's ordered set in the round is a TS1 or TS2
    uint16_t link_pad; // bit l: its Link# is PAD
    uint16_t lane_pad; // bit l: its Lane# is PAD
    uint16_t skp;      // bit l: lane l's ordered set is a SKP OS
    uint8_t link[PCIE_MAX_LANES];
    uint8_t lane[PCIE_MAX_LANES];
    uint8_t skp_count[PCIE_MAX_LANES];
} pcie_os_lanes;

typedef enum pcie_event_kind {
    PCIE_EV_TS,            // u.ts
    PCIE_EV_SKP,           // u.count = SKP symbols (1..5); per-lane counts in `lanes`
    PCIE_EV_FTS,           // u.count = 1
    PCIE_EV_EIOS,          // no payload
    PCIE_EV_EIEOS,         // u.count = 1
    PCIE_EV_IDLE_RUN,      // u.count = idle symbols
    PCIE_EV_STRAY_RUN,     // u.stray
    PCIE_EV_PACKET,        // u.packet
    PCIE_EV_INVALID_K,     // u.symbol: the K byte (outside a packet, or inside: §10.2)
    PCIE_EV_TRUNCATED,     // u.truncated
    PCIE_EV_UNMATCHED_END, // u.symbol: END or EDB
    PCIE_EV_K_IN_PACKET,   // u.symbol: the K byte; the packet was dropped (§10.2)
    PCIE_EV_UNEXPECTED_K,  // u.symbol: PAD/SKP/FTS/IDL/EIE outside a packet and OS (§10.2)
    PCIE_EV_UNKNOWN_OS,    // u.symbol: the symbol that did not fit
    PCIE_EV_FRAMING_LANE,  // u.lane_sym: STP or SDP at a position a packet cannot start (§12.10)
    PCIE_EV_PAD_MISPLACED, // u.lane_sym: PAD outside a packet that is not row fill (§12.10)
    PCIE_EV_BREAK,         // gating, X/Z or end of stream: nothing is pending any more
    // 8.0 GT/s only (§13; pcie_gen3.c)
    PCIE_EV_SDS,           // no payload
    PCIE_EV_UNKNOWN_BLOCK, // u.symbol: symbol 0 of an ordered set block that is not recognised
    PCIE_EV_FRAMING,       // u.framing (§13.9)
    PCIE_EV_NOT_DECODED    // u.not_decoded (§13.10)
} pcie_event_kind;

// §13.9: why a data stream ended.
typedef enum pcie_framing_reason {
    PCIE_FR_SYNC_HEADER,
    PCIE_FR_SYNC_HEADER_LANES,
    PCIE_FR_TOKEN,
    PCIE_FR_SDP,
    PCIE_FR_STP_CRC,
    PCIE_FR_STP_LENGTH,
    PCIE_FR_EDB_ALONE,
    PCIE_FR_EDB_MALFORMED,
    PCIE_FR_EDS_POSITION,
    PCIE_FR_OS_WITHOUT_EDS,
    PCIE_FR_DATA_AFTER_EDS
} pcie_framing_reason;

// §13.10: why 8.0 GT/s blocks or edges were not decoded.
typedef enum pcie_nd_reason {
    PCIE_ND_NO_STREAM, // data blocks with no data stream (counts blocks)
    PCIE_ND_UNSYNCED,  // a lane's descrambler is not synchronised (counts blocks)
    PCIE_ND_SIGNALS    // startblock or syncheader not bound (counts edges)
} pcie_nd_reason;

typedef enum pcie_trunc_by {
    PCIE_TRUNC_STP,
    PCIE_TRUNC_SDP,
    PCIE_TRUNC_COM,
    PCIE_TRUNC_RXVALID,
    PCIE_TRUNC_TXELECIDLE,
    PCIE_TRUNC_ELECIDLE,     // serial line: electrical idle (§11.3)
    PCIE_TRUNC_END_OF_TRACE, // §10.6
    PCIE_TRUNC_RATE,         // a change into or out of 8.0 GT/s (§13.2)
    PCIE_TRUNC_FRAMING       // an 8.0 GT/s framing error (§13.9)
} pcie_trunc_by;

typedef enum pcie_break_reason {
    PCIE_BREAK_RXVALID,    // rxvalid sampled 0 (SPEC.md §4.3)
    PCIE_BREAK_TXELECIDLE, // txelecidle sampled 1 (§4.3)
    PCIE_BREAK_ELECIDLE,   // serial line went to electrical idle (§11.3): gating, by another name
    PCIE_BREAK_UNKNOWN,    // X or Z on data/datak (§4.4): an open packet is dropped silently
    PCIE_BREAK_FLUSH,      // end of stream
    PCIE_BREAK_RATE        // a change into or out of 8.0 GT/s (§13.2): gating, by another name
} pcie_break_reason;

typedef struct pcie_ts {
    bool ts2;                   // symbol 6 was 0x45 (else 0x4A); at 8.0 GT/s symbol 0 was 0x2D
    bool gen3;                  // an 8.0 GT/s TS (§13.5): syms[0..12] are symbols 1-13, the rest 0
    uint8_t syms[PCIE_TS_BODY]; // symbols 1..15 (syms[0] = Link#, ... syms[5] = identifier)
    uint16_t kmask;             // bit i set: syms[i] was a K symbol (PAD)
    pcie_os_lanes lanes;        // the other lanes' Link# and Lane# (§12.9)
} pcie_ts;

typedef struct pcie_packet {
    bool tlp;                     // opened by STP (else SDP)
    bool edb;                     // closed by EDB (else END)
    uint64_t length;              // body symbols between start and end
    uint8_t head[PCIE_HEAD_KEEP]; // body[0..min(length, 8))
    uint8_t tail[4];              // body[length-4..length), valid when length >= 4
    uint32_t crc32_before_tail;   // CRC-32 register over body[0..length-4), valid when length >= 4
    bool crc_valid;               // SPEC.md §5.5: END-terminated, a DLLP with good CRC-16 or a
                                  // TLP with good LCRC (and a valid length)
    bool gen3;                    // framed at 8.0 GT/s: ended by its length, not END (§13.8)
    // §14: the body's first `body_kept` bytes (min(length, PCIE_BODY_KEEP_MAX)),
    // in the framer's buffer, valid during the event only. NULL unless the
    // framer keeps bodies (pcie_pipeline_keep_bodies).
    const uint8_t *body;
    uint64_t body_kept;
} pcie_packet;

typedef struct pcie_event {
    pcie_event_kind kind;
    uint64_t start_fs; // first symbol of the unit
    uint64_t end_fs;   // end of its last symbol
    union {
        pcie_ts ts;
        uint64_t count;
        struct {
            uint64_t count;
            uint8_t first; // the first stray byte (after descrambling)
        } stray;
        pcie_packet packet;
        uint8_t symbol;
        struct {
            bool tlp;
            uint64_t symbols; // body length when truncated
            pcie_trunc_by by;
            const uint8_t *body; // as pcie_packet.body: the bytes received
            uint64_t body_kept;
        } truncated;
        struct {
            uint8_t symbol;
            uint8_t lane; // physical
        } lane_sym;
        struct {
            pcie_framing_reason reason;
            uint8_t symbol;  // _TOKEN, _SDP, _STP_CRC, _EDB_*
            uint16_t length; // _STP_LENGTH
            uint8_t sh;      // _SYNC_HEADER*
            uint8_t lane;    // physical, _SYNC_HEADER* with more than one lane bound
            bool has_lane;
        } framing;
        struct {
            pcie_nd_reason reason;
            uint64_t count; // blocks, or edges for PCIE_ND_SIGNALS
        } not_decoded;
    } u;
    pcie_os_lanes lanes; // PCIE_EV_SKP: per-lane SKP counts (§12.9)
    bool gen3;           // 8.0 GT/s (§13): SKP, TRUNCATED and the ordered set texts differ
    uint32_t lfsr;       // PCIE_EV_SKP at 8.0 GT/s: the LFSR field (§13.5)
} pcie_event;

typedef void (*pcie_event_fn)(void *ctx, const pcie_event *ev);

typedef enum pcie_pstate {
    PST_OUT,
    PST_PKT,
    PST_OS_START,
    PST_OS_TS,
    PST_OS_SKP,
    PST_OS_FTS,
    PST_OS_IDL,
    PST_OS_EIE,
    PST_OS_EIE_END
} pcie_pstate;

typedef enum pcie_run_kind { PCIE_RUN_NONE, PCIE_RUN_IDLE, PCIE_RUN_STRAY } pcie_run_kind;

typedef struct pcie_pipeline {
    bool descramble; // SPEC.md §5.5 `on` (true) or `off` (false)
    pcie_scrambler lfsr;
    bool synced; // a COM has been seen (§5.2)
    pcie_event_fn fn;
    void *ctx;
    pcie_pstate state;
    uint64_t unit_start_fs; // the open packet's or ordered set's first symbol
    uint64_t unit_end_fs;   // end of the last symbol taken into it
    pcie_packet pkt;
    unsigned tail_fill; // bytes held in pkt.tail (0..4)
    unsigned os_n;      // symbols collected after COM
    uint8_t os_last;    // the last symbol taken into the ordered set (for §10.6)
    pcie_ts ts;
    pcie_run_kind run;
    uint64_t run_count;
    uint8_t run_first;
    uint64_t run_start_fs;
    uint64_t run_end_fs;
    // Multi-lane links (§12.9, §12.10).
    const pcie_os_lanes *next_os_lanes; // for the next COM; NULL: none
    pcie_os_lanes os_lanes;             // of the ordered set being assembled
    bool row_fill;                      // PADs that follow now are row fill
    // What the last pcie_pipeline_symbol() call did, for the scrambling
    // detector's lock rule (§5.5).
    bool step_valid_packet;       // closed a packet with a correct CRC
    bool step_disable_scrambling; // completed a TS with Training Control bit 3 set
    uint64_t step_start_fs;       // span of that packet or TS
    uint64_t step_end_fs;
    // §14: whole packet bodies, when a record stream is requested.
    uint8_t *body_buf; // PCIE_BODY_KEEP_MAX bytes, owned by the caller; NULL: none
} pcie_pipeline;

// Prepares a pipeline that descrambles (or not) and reports events to fn(ctx, ev).
void pcie_pipeline_init(pcie_pipeline *p, bool descramble_on, pcie_event_fn fn, void *ctx);

// §14: keep each packet's body in `buf` (PCIE_BODY_KEEP_MAX bytes, owned by
// the caller and valid as long as the pipeline is fed) and point packet and
// truncation events at it. No allocation per packet.
void pcie_pipeline_keep_bodies(pcie_pipeline *p, uint8_t *buf);

// Feeds one symbol in wire order.
void pcie_pipeline_symbol(pcie_pipeline *p, const pcie_sym *s);

// The per-lane view of the ordered set whose COM is fed next (§12.9). The
// pipeline copies it at that COM; `lanes` must stay valid until then.
void pcie_pipeline_set_os_lanes(pcie_pipeline *p, const pcie_os_lanes *lanes);

// The symbol stream was interrupted (SPEC.md §4.3, §4.4) or has ended. For
// gating and X/Z: pending runs are reported, a complete SKP ordered set
// still waiting for its terminator is emitted, an incomplete ordered set is
// unknown_os (gating) or dropped (X/Z), an open packet is reported as
// truncated (gating) or dropped (X/Z), and a PCIE_EV_BREAK event follows.
// At end of stream the order of
// §10.6 applies: a SKP ordered set still open is completed (anything else
// in progress is unknown_os), an idle run is reported, PCIE_EV_BREAK lets
// the front end emit its coalesced run, an open packet is truncated "by end
// of trace", and a stray-data run is reported last. The descrambler keeps
// its state either way.
void pcie_pipeline_break(pcie_pipeline *p, pcie_break_reason reason);

#endif // PCIE_PIPELINE_H
