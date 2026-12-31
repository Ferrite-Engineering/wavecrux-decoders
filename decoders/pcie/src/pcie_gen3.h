// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// The PIPE and Data Link Layer decoders at 8.0 GT/s (SPEC.md §13): PIPE
// 3.x/4.x 128b/130b blocks, per-lane descrambling, ordered set blocks,
// rounds and alignment on a multi-lane link, and the data stream's framing
// tokens. It turns what it decodes into the same pcie_event values the
// 8b/10b pipeline produces, and hands them to the scrambling detector's
// winning front end (pcie_detector_event), so the PIPE and DLL front ends,
// coalescing and sinks are the ones the lower rates use.
//
//   pcie_plugin.c ──edge──▶ lanes: block assembly (§13.3) ──▶ queues
//        rounds (§13.7): one block per link lane ──▶ descramble (§13.4)
//        ordered set round ──▶ classify (§13.5) ──▶ TS/SKP/EIEOS/... events
//        data round ──▶ stream state (§13.8) ──▶ token parser ──▶ packets
//
// The token parser keeps the first PCIE_HEAD_KEEP body bytes, the last four
// and a running CRC-32, as the 8b/10b framer does: no packet is stored.

#ifndef PCIE_GEN3_H
#define PCIE_GEN3_H

#include <stdbool.h>
#include <stdint.h>

#include "pcie_detector.h"
#include "pcie_pipeline.h"
#include "wcx/decoder.h"

// A SKP block holds at most 24 symbols (§13.3); every other block 16.
#define PCIE_G3_BLOCK_MAX 24u
#define PCIE_G3_BLOCK     16u
// Complete blocks a lane holds while the others catch up: a lane is ahead by
// at most max_skew (64) symbols plus a block before a round forms (§13.7),
// so at most 6; 16 leaves room.
#define PCIE_G3_QUEUE 16u

// The PIPE Rate codes (protocol-notes.md §10.1).
#define PCIE_RATE_GEN1 0u
#define PCIE_RATE_GEN2 1u
#define PCIE_RATE_GEN3 2u
#define PCIE_RATE_GEN4 3u

// The Gen3 LFSR (protocol-notes.md §10.3).
uint32_t pcie_g3_seed(unsigned logical_lane);
// One key byte from the register (bit i = bit 22 before the i-th shift).
uint8_t pcie_g3_key(uint32_t *lfsr);
// The STP token's 4-bit Frame CRC of an 11-bit Length (§10.6).
unsigned pcie_g3_fcrc(unsigned length);

// One lane at one edge, as the plugin samples it.
typedef struct pcie_g3_in {
    uint64_t data;
    pcie_break_reason gap_kind; // PCIE_BREAK_RXVALID, _TXELECIDLE or _UNKNOWN
    bool gap;                   // gated or X/Z (§13.3)
    bool valid;                 // datavalid: the edge carries N symbols
    bool start;                 // startblock
    uint8_t sh;                 // syncheader (read when start)
} pcie_g3_in;

typedef struct pcie_g3_block {
    uint8_t sh;
    uint8_t n;    // symbols held
    uint8_t want; // symbols that complete it (16, or a SKP block's length)
    bool skp_e1;  // a SKP block's 0xE1 has come
    bool misfit;  // a SKP block met a symbol other than 0xAA or 0xE1 before 0xE1
    uint8_t sym[PCIE_G3_BLOCK_MAX];
    uint64_t index; // §13.3
    uint64_t start_fs[PCIE_G3_BLOCK_MAX];
    uint64_t end_fs[PCIE_G3_BLOCK_MAX];
} pcie_g3_block;

typedef enum pcie_g3_os {
    PCIE_G3_TS1,
    PCIE_G3_TS2,
    PCIE_G3_SKP,
    PCIE_G3_FTS,
    PCIE_G3_EIOS,
    PCIE_G3_EIEOS,
    PCIE_G3_SDS,
    PCIE_G3_UNKNOWN,
    PCIE_G3_DATA // not an ordered set: a data block
} pcie_g3_os;

typedef struct pcie_g3_lane {
    uint8_t phys; // physical lane (its signals, labels)
    // Assembly (§13.3).
    bool open;
    bool started; // a block started since the period began or the last gap
    pcie_g3_block cur;
    bool nb_open; // the no_block run
    uint64_t nb_symbols;
    uint64_t nb_start_fs;
    uint64_t nb_end_fs;
    pcie_g3_block *q; // ring of PCIE_G3_QUEUE complete blocks
    unsigned q_head;
    unsigned q_count;
    // Descrambler (§13.4).
    uint32_t lfsr;
    bool synced;
    // §13.7: the last lane_mismatch reported for this lane.
    bool mm_have;
    pcie_g3_os mm_expected;
    pcie_g3_os mm_got;
} pcie_g3_lane;

typedef enum pcie_g3_stream { G3S_NONE, G3S_JOIN, G3S_STREAM, G3S_EDS } pcie_g3_stream;

typedef enum pcie_g3_tok {
    G3T_EXPECT, // the next symbol starts a token
    G3T_SDP2,   // after 0xF0
    G3T_DLLP,   // the 6 DLLP symbols
    G3T_STP,    // collecting a 4-symbol STP (or EDS) token
    G3T_TLP,    // the TLP and its LCRC
    G3T_PEEK,   // a TLP is complete; does an EDB follow?
    G3T_EDB     // after a TLP, collecting 0xC0 symbols
} pcie_g3_tok;

// Fields are ordered by size (64-bit first) to keep the struct free of
// padding.
typedef struct pcie_gen3 {
    wcx_decoder *d;
    pcie_detector *det;
    uint64_t max_skew;
    uint64_t edges; // 8.0 GT/s edges read: k in the §13.3 index
    // The token parser (§13.8).
    uint64_t tok_start_fs; // the token's (or packet's) first symbol
    uint64_t tok_end_fs;   // the last symbol taken
    uint64_t remaining;    // DLLP or TLP symbols still to come
    uint64_t pkt_end_fs;   // a complete TLP's last LCRC symbol
    uint64_t edb_first_fs; // the first 0xC0 after it
    // The idle run (§13.8 IDL).
    uint64_t idle_count;
    uint64_t idle_start_fs;
    uint64_t idle_end_fs;
    // The not_decoded run (§13.10).
    uint64_t nd_count;
    uint64_t nd_start_fs;
    uint64_t nd_end_fs;
    // The reference lane's X/Z run (§13.10, §4.4).
    uint64_t xz_edges;
    uint64_t xz_start_fs;
    uint64_t xz_end_fs;
    pcie_packet pkt;
    uint8_t *body_buf;                  // §14: PCIE_BODY_KEEP_MAX bytes when records are on
    uint64_t last_offs[PCIE_MAX_LANES]; // alignment (§13.7)
    pcie_g3_lane lane[PCIE_MAX_LANES];  // logical order
    unsigned n;                         // symbols per edge and lane
    unsigned bound;                     // lanes bound
    unsigned w;                         // link lanes
    pcie_g3_stream state;               // the data stream (§13.8)
    pcie_g3_tok tok;
    unsigned tok_n;
    unsigned tail_fill;
    pcie_nd_reason nd_reason;
    bool dll;
    bool scr_off;
    bool active; // inside an 8.0 GT/s period
    bool failed; // allocation failure: decode nothing
    bool aligned;
    bool skp_retake;
    bool skew_reported;
    bool pkt_open; // a packet whose token is complete
    bool idle_open;
    bool nd_open;
    bool xz_open;
    uint8_t tok_buf[4];
} pcie_gen3;

// Allocates the lane queues, and a body buffer when the detector produces
// `pcie.tlp` records (§14). False on allocation failure (then safe to free).
bool pcie_gen3_init(pcie_gen3 *g, wcx_decoder *d, pcie_detector *det, unsigned bound, unsigned n,
                    unsigned max_skew, bool scr_off, bool dll);
void pcie_gen3_free(pcie_gen3 *g);

// §13.2: an 8.0 GT/s period begins. `link` holds the physical lanes in
// logical order (w of them).
void pcie_gen3_begin(pcie_gen3 *g, const uint8_t *link, unsigned w);

// One 8.0 GT/s edge; in[] is indexed by PHYSICAL lane.
void pcie_gen3_edge(pcie_gen3 *g, const pcie_g3_in *in, uint64_t edge_fs, uint64_t period_fs);

// The period ends: by a rate change (PCIE_BREAK_RATE) or at the end of the
// trace (PCIE_BREAK_FLUSH), in the order of §13.11.
void pcie_gen3_end(pcie_gen3 *g, pcie_break_reason why);

#endif // PCIE_GEN3_H
