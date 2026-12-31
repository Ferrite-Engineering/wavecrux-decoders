// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// Section references are to decoders/pcie/SPEC.md §13 and
// docs/protocol-notes.md §10.

#include "pcie_gen3.h"

#include <stdlib.h>
#include <string.h>

#include "pcie_crc.h"
#include "pcie_time.h"
#include "wcx/json_writer.h"
#include "wcx/str.h"

// ── protocol constants (protocol-notes.md §10) ─────────────────────────────

#define SH_OS   1u
#define SH_DATA 2u

#define G3_TS1      0x1Eu
#define G3_TS2      0x2Du
#define G3_TS1_ID   0x4Au
#define G3_TS2_ID   0x45u
#define G3_SKP      0xAAu
#define G3_SKP_END  0xE1u
#define G3_EIOS     0x66u
#define G3_SDS      0xE1u
#define G3_SDS_FILL 0x55u
#define G3_FTS      0x55u
#define G3_PAD      0xF7u

#define TOK_IDL   0x00u
#define TOK_SDP0  0xF0u
#define TOK_SDP1  0xACu
#define TOK_EDB   0xC0u
#define STP_NIBBL 0x0Fu

#define SKP_MAX_RUN 20u // 0xAA symbols before 0xE1, at most (§13.3)
#define DLLP_BODY   6u
#define TLP_MIN_DW  5u

#define LFSR_MASK 0x7FFFFFu
#define LFSR_TAPS 0x210125u

static const uint32_t k_seeds[8] = {0x1DBFBCu, 0x0607BBu, 0x1EC760u, 0x18C0DBu,
                                    0x010F12u, 0x19CFC9u, 0x0277CEu, 0x1BB807u};

uint32_t pcie_g3_seed(unsigned logical_lane) {
    return k_seeds[logical_lane % 8u];
}

uint8_t pcie_g3_key(uint32_t *lfsr) {
    uint32_t s = *lfsr;
    unsigned key = 0;
    for (unsigned i = 0; i < 8u; i++) {
        const uint32_t msb = (s >> 22u) & 1u;
        key |= (unsigned)msb << i;
        s = (s << 1u) & LFSR_MASK;
        if (msb != 0) {
            s ^= LFSR_TAPS;
        }
    }
    *lfsr = s;
    return (uint8_t)key;
}

unsigned pcie_g3_fcrc(unsigned length) {
    // Length[10:0] with Length[0] as the x^10 term, times x^4, modulo
    // x^4 + x + 1 (0x13).
    unsigned rem = 0;
    for (unsigned b = 0; b < 11u; b++) {
        if (((length >> b) & 1u) != 0) {
            rem |= 1u << (14u - b);
        }
    }
    for (unsigned p = 14u; p >= 4u; p--) {
        if ((rem & (1u << p)) != 0) {
            rem ^= 0x13u << (p - 4u);
        }
    }
    return rem & 0x0Fu;
}

static unsigned parity_of(uint32_t v) {
    v ^= v >> 16u;
    v ^= v >> 8u;
    v ^= v >> 4u;
    v ^= v >> 2u;
    v ^= v >> 1u;
    return v & 1u;
}

// ── setup ──────────────────────────────────────────────────────────────────

bool pcie_gen3_init(pcie_gen3 *g, wcx_decoder *d, pcie_detector *det, unsigned bound, unsigned n,
                    unsigned max_skew, bool scr_off, bool dll) {
    memset(g, 0, sizeof *g);
    g->d = d;
    g->det = det;
    g->dll = dll;
    g->n = n;
    g->bound = bound < PCIE_MAX_LANES ? bound : PCIE_MAX_LANES;
    g->max_skew = max_skew;
    g->scr_off = scr_off;
    for (unsigned l = 0; l < g->bound; l++) {
        g->lane[l].q = calloc(PCIE_G3_QUEUE, sizeof *g->lane[l].q);
        if (g->lane[l].q == NULL) {
            g->failed = true; /* defensive: allocation failure */
            return false;
        }
    }
    if (det->records) {
        g->body_buf = malloc(PCIE_BODY_KEEP_MAX);
        if (g->body_buf == NULL) {
            g->failed = true; /* defensive: allocation failure */
            return false;
        }
    }
    return true;
}

void pcie_gen3_free(pcie_gen3 *g) {
    for (unsigned l = 0; l < PCIE_MAX_LANES; l++) {
        free(g->lane[l].q);
        g->lane[l].q = NULL;
    }
    free(g->body_buf);
    g->body_buf = NULL;
}

void pcie_gen3_begin(pcie_gen3 *g, const uint8_t *link, unsigned w) {
    g->active = true;
    g->w = w <= g->bound ? w : g->bound;
    for (unsigned l = 0; l < g->w; l++) {
        pcie_g3_lane *ln = &g->lane[l];
        pcie_g3_block *q = ln->q;
        memset(ln, 0, sizeof *ln);
        ln->q = q;
        ln->phys = link[l];
        ln->lfsr = pcie_g3_seed(l);
        ln->synced = g->scr_off;
    }
    g->aligned = false;
    g->skp_retake = false;
    g->skew_reported = false;
    g->state = G3S_NONE;
    g->tok = G3T_EXPECT;
    g->pkt_open = false;
    g->idle_open = false;
    g->nd_open = false;
    g->xz_open = false;
}

// ── output ─────────────────────────────────────────────────────────────────

static void event(pcie_gen3 *g, pcie_event *ev) {
    ev->gen3 = true;
    pcie_detector_event(g->det, ev);
}

static void simple_event(pcie_gen3 *g, pcie_event_kind kind, uint64_t start_fs, uint64_t end_fs) {
    pcie_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = kind;
    ev.start_fs = start_fs;
    ev.end_fs = end_fs;
    event(g, &ev);
}

// A lane-level transaction (block_short, no_block, alignment, X/Z): not
// pipeline output, so it ends no run (§13.6).
static void side_emit(pcie_gen3 *g, uint64_t start_fs, uint64_t end_fs, const char *label,
                      const char *fields, bool is_error) {
    pcie_detector_emit(g->det, start_fs, end_fs, label, fields, is_error);
}

static const char *lane_suffix(pcie_gen3 *g, unsigned phys) {
    if (g->bound <= 1u) {
        return "";
    }
    const char *s = wcx_arena_printf(pcie_detector_arena(g->det), " (lane %u)", phys);
    return s != NULL ? s : "";
}

// ── the not_decoded run, idle and X/Z (§13.8, §13.10) ──────────────────────

static void idle_end(pcie_gen3 *g) {
    if (!g->idle_open) {
        return;
    }
    g->idle_open = false;
    pcie_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = PCIE_EV_IDLE_RUN;
    ev.start_fs = g->idle_start_fs;
    ev.end_fs = g->idle_end_fs;
    ev.u.count = g->idle_count;
    event(g, &ev);
}

static void nd_end(pcie_gen3 *g) {
    if (!g->nd_open) {
        return;
    }
    g->nd_open = false;
    pcie_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = PCIE_EV_NOT_DECODED;
    ev.start_fs = g->nd_start_fs;
    ev.end_fs = g->nd_end_fs;
    ev.u.not_decoded.reason = g->nd_reason;
    ev.u.not_decoded.count = g->nd_count;
    event(g, &ev);
}

static void nd_add(pcie_gen3 *g, pcie_nd_reason reason, uint64_t start_fs, uint64_t end_fs) {
    if (g->nd_open && g->nd_reason != reason) {
        nd_end(g);
    }
    if (!g->nd_open) {
        idle_end(g);
        g->nd_open = true;
        g->nd_reason = reason;
        g->nd_count = 0;
        g->nd_start_fs = start_fs;
    }
    g->nd_count++;
    g->nd_end_fs = end_fs;
}

static void xz_end(pcie_gen3 *g) {
    if (!g->xz_open) {
        return;
    }
    g->xz_open = false;
    wcx_arena *a = pcie_detector_arena(g->det);
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "unknown_value");
    wcx_json_add_u64(&j, "edges", g->xz_edges);
    if (g->bound > 1u) {
        wcx_json_add_u64(&j, "lane", g->lane[0].phys);
    }
    wcx_json_add_str(&j, "error", "The data or datak bus carries X or Z.");
    side_emit(g, g->xz_start_fs, g->xz_end_fs, "X/Z on data", wcx_json_end(&j), true);
}

// ── the data stream (§13.8, §13.9, §13.11) ─────────────────────────────────

static void open_packet(pcie_gen3 *g, bool tlp) {
    memset(&g->pkt, 0, sizeof g->pkt);
    g->pkt.tlp = tlp;
    g->pkt.gen3 = true;
    g->pkt.crc32_before_tail = PCIE_CRC32_INIT;
    g->tail_fill = 0;
    g->pkt_open = true;
}

// The same body bookkeeping as the 8b/10b framer: the first PCIE_HEAD_KEEP
// bytes, the last four, and a CRC-32 that runs four bytes behind.
static void append_body(pcie_gen3 *g, uint8_t value) {
    pcie_packet *k = &g->pkt;
    if (k->length < PCIE_HEAD_KEEP) {
        k->head[k->length] = value;
    }
    if (g->body_buf != NULL && k->length < PCIE_BODY_KEEP_MAX) {
        g->body_buf[k->length] = value; // §14
    }
    if (g->tail_fill == 4u) {
        k->crc32_before_tail = pcie_crc32_update(k->crc32_before_tail, k->tail[0]);
        k->tail[0] = k->tail[1];
        k->tail[1] = k->tail[2];
        k->tail[2] = k->tail[3];
        k->tail[3] = value;
    } else {
        k->tail[g->tail_fill++] = value;
    }
    k->length++;
}

static void emit_packet(pcie_gen3 *g, bool edb, uint64_t end_fs) {
    g->pkt.edb = edb;
    g->pkt_open = false;
    pcie_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = PCIE_EV_PACKET;
    ev.start_fs = g->tok_start_fs;
    ev.end_fs = end_fs;
    ev.u.packet = g->pkt;
    if (g->body_buf != NULL) {
        ev.u.packet.body = g->body_buf;
        ev.u.packet.body_kept =
            g->pkt.length < PCIE_BODY_KEEP_MAX ? g->pkt.length : PCIE_BODY_KEEP_MAX;
    }
    event(g, &ev);
}

static void framing_event(pcie_gen3 *g, pcie_framing_reason reason, uint8_t symbol,
                          uint64_t start_fs, uint64_t end_fs) {
    pcie_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = PCIE_EV_FRAMING;
    ev.start_fs = start_fs;
    ev.end_fs = end_fs;
    ev.u.framing.reason = reason;
    ev.u.framing.symbol = symbol;
    event(g, &ev);
}

static pcie_trunc_by trunc_by(pcie_break_reason why) {
    switch (why) {
        case PCIE_BREAK_RXVALID:
            return PCIE_TRUNC_RXVALID;
        case PCIE_BREAK_TXELECIDLE:
            return PCIE_TRUNC_TXELECIDLE;
        case PCIE_BREAK_RATE:
            return PCIE_TRUNC_RATE;
        case PCIE_BREAK_FLUSH:
            return PCIE_TRUNC_END_OF_TRACE;
        case PCIE_BREAK_ELECIDLE:
        case PCIE_BREAK_UNKNOWN:
        default: /* defensive: _UNKNOWN drops the packet before this is asked */
            return PCIE_TRUNC_ELECIDLE;
    }
}

// The stream stops reading: a TLP waiting for its EDB answer is reported as
// not nullified; an open packet is truncated (`by`), or dropped when `drop`.
// A TLP cut inside the EDB that follows it is dropped without an error of
// its own (§13.11).
static void close_tokens(pcie_gen3 *g, bool drop, pcie_trunc_by by) {
    if (g->tok == G3T_PEEK) {
        emit_packet(g, false, g->pkt_end_fs);
    } else if (g->pkt_open && !drop && g->tok != G3T_EDB) {
        pcie_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = PCIE_EV_TRUNCATED;
        ev.start_fs = g->tok_start_fs;
        ev.end_fs = g->tok_end_fs;
        ev.u.truncated.tlp = g->pkt.tlp;
        ev.u.truncated.symbols = g->pkt.length;
        ev.u.truncated.by = by;
        if (g->body_buf != NULL) {
            ev.u.truncated.body = g->body_buf;
            ev.u.truncated.body_kept =
                g->pkt.length < PCIE_BODY_KEEP_MAX ? g->pkt.length : PCIE_BODY_KEEP_MAX;
        }
        event(g, &ev);
    }
    g->pkt_open = false;
    g->tok = G3T_EXPECT;
    g->tok_n = 0;
}

// §13.9: a framing error found at a round (sync header, ordered set without
// EDS, data after EDS). Token-level ones go through token_error().
static void round_framing(pcie_gen3 *g, pcie_event *ev) {
    nd_end(g);
    close_tokens(g, false, PCIE_TRUNC_FRAMING);
    idle_end(g);
    event(g, ev);
    g->state = G3S_NONE;
}

static void token_error(pcie_gen3 *g, pcie_framing_reason reason, uint8_t symbol, uint64_t start_fs,
                        uint64_t end_fs) {
    idle_end(g);
    g->pkt_open = false; // a TLP before a malformed EDB is not reported (§13.8)
    g->tok = G3T_EXPECT;
    g->tok_n = 0;
    framing_event(g, reason, symbol, start_fs, end_fs);
    g->state = G3S_NONE;
}

static void stream_break(pcie_gen3 *g, pcie_break_reason why) {
    nd_end(g);
    close_tokens(g, why == PCIE_BREAK_UNKNOWN, trunc_by(why));
    idle_end(g);
    simple_event(g, PCIE_EV_BREAK, 0, 0);
    g->state = G3S_NONE;
}

// One STP or EDS token, all four symbols in tok_buf.
static void stp_token(pcie_gen3 *g, bool last_in_round, uint64_t end_fs) {
    const uint8_t *t = g->tok_buf;
    if (t[0] == 0x1Fu && t[1] == 0x80u && t[2] == 0x90u && t[3] == 0x00u) {
        if (!last_in_round) {
            token_error(g, PCIE_FR_EDS_POSITION, 0, g->tok_start_fs, end_fs);
            return;
        }
        g->tok = G3T_EXPECT;
        g->state = G3S_EDS;
        return;
    }
    const unsigned length = ((unsigned)t[0] >> 4u) | (((unsigned)t[1] & 0x7Fu) << 4u);
    const unsigned fcrc = (unsigned)t[2] >> 4u;
    const unsigned fp = (unsigned)t[1] >> 7u;
    if (fcrc != pcie_g3_fcrc(length) || fp != parity_of(length ^ ((uint32_t)fcrc << 11u))) {
        token_error(g, PCIE_FR_STP_CRC, t[0], g->tok_start_fs, end_fs);
        return;
    }
    if (length < TLP_MIN_DW) {
        pcie_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = PCIE_EV_FRAMING;
        ev.start_fs = g->tok_start_fs;
        ev.end_fs = end_fs;
        ev.u.framing.reason = PCIE_FR_STP_LENGTH;
        ev.u.framing.length = (uint16_t)length;
        idle_end(g);
        g->tok = G3T_EXPECT;
        event(g, &ev);
        g->state = G3S_NONE;
        return;
    }
    // The body the §8 rules read: {0000b, seq[11:8]}, seq[7:0], TLP, LCRC.
    open_packet(g, true);
    append_body(g, (uint8_t)(t[2] & 0x0Fu));
    append_body(g, t[3]);
    g->remaining = 4u * ((uint64_t)length - 1u);
    g->tok_end_fs = end_fs;
    g->tok = G3T_TLP;
}

// One symbol of the data stream, in state `stream`.
static void token_symbol(pcie_gen3 *g, uint8_t b, uint64_t s, uint64_t e, bool last_in_round) {
    switch (g->tok) {
        case G3T_PEEK:
            if (b == TOK_EDB) {
                g->tok = G3T_EDB;
                g->tok_n = 1;
                g->edb_first_fs = s;
                g->tok_end_fs = e;
                return; // the EDB may continue into the next data round
            }
            emit_packet(g, false, g->pkt_end_fs);
            g->tok = G3T_EXPECT;
            break; // `b` starts the next token
        case G3T_EDB:
            if (b != TOK_EDB) {
                token_error(g, PCIE_FR_EDB_MALFORMED, b, g->edb_first_fs, e);
                return;
            }
            if (++g->tok_n == 4u) {
                emit_packet(g, true, e);
                g->tok = G3T_EXPECT;
                g->tok_n = 0;
            }
            return;
        case G3T_SDP2:
            if (b != TOK_SDP1) {
                token_error(g, PCIE_FR_SDP, b, g->tok_start_fs, e);
                return;
            }
            open_packet(g, false);
            g->remaining = DLLP_BODY;
            g->tok_end_fs = e;
            g->tok = G3T_DLLP;
            return;
        case G3T_DLLP:
            append_body(g, b);
            g->tok_end_fs = e;
            if (--g->remaining == 0) {
                emit_packet(g, false, e);
                g->tok = G3T_EXPECT;
            }
            return;
        case G3T_STP:
            g->tok_buf[g->tok_n++] = b;
            if (g->tok_n == 4u) {
                g->tok_n = 0;
                stp_token(g, last_in_round, e);
            }
            return;
        case G3T_TLP:
            append_body(g, b);
            g->tok_end_fs = e;
            if (--g->remaining == 0) {
                g->pkt_end_fs = e;
                g->tok = G3T_PEEK;
            }
            return;
        case G3T_EXPECT:
        default:
            break;
    }
    // A token starts here.
    if (b == TOK_IDL) {
        if (!g->idle_open) {
            g->idle_open = true;
            g->idle_count = 0;
            g->idle_start_fs = s;
        }
        g->idle_count++;
        g->idle_end_fs = e;
        return;
    }
    idle_end(g);
    g->tok_start_fs = s;
    g->tok_end_fs = e;
    if (b == TOK_SDP0) {
        g->tok = G3T_SDP2;
    } else if ((b & STP_NIBBL) == STP_NIBBL) {
        g->tok = G3T_STP;
        g->tok_buf[0] = b;
        g->tok_n = 1;
    } else if (b == TOK_EDB) {
        token_error(g, PCIE_FR_EDB_ALONE, b, s, e);
    } else {
        token_error(g, PCIE_FR_TOKEN, b, s, e);
    }
}

// ── descrambling and ordered sets (§13.4, §13.5) ───────────────────────────

typedef struct g3_view {
    pcie_g3_os kind;
    bool was_synced;
    uint8_t sym[PCIE_G3_BLOCK_MAX];
    unsigned skp_m;
    uint32_t lfsr;
} g3_view;

static bool all_equal(const uint8_t *s, unsigned from, unsigned to, uint8_t v) {
    for (unsigned i = from; i < to; i++) {
        if (s[i] != v) {
            return false;
        }
    }
    return true;
}

static pcie_g3_os classify(const uint8_t *p, bool synced) {
    switch (p[0]) {
        case G3_TS1:
            return !synced || all_equal(p, 10u, 14u, G3_TS1_ID) ? PCIE_G3_TS1 : PCIE_G3_UNKNOWN;
        case G3_TS2:
            return !synced || all_equal(p, 10u, 14u, G3_TS2_ID) ? PCIE_G3_TS2 : PCIE_G3_UNKNOWN;
        case 0x00u:
            for (unsigned i = 0; i < PCIE_G3_BLOCK; i++) {
                if (p[i] != ((i & 1u) != 0 ? 0xFFu : 0x00u)) {
                    return PCIE_G3_UNKNOWN;
                }
            }
            return PCIE_G3_EIEOS;
        case G3_EIOS:
            return all_equal(p, 0, PCIE_G3_BLOCK, G3_EIOS) ? PCIE_G3_EIOS : PCIE_G3_UNKNOWN;
        case G3_SDS:
            return all_equal(p, 1u, PCIE_G3_BLOCK, G3_SDS_FILL) ? PCIE_G3_SDS : PCIE_G3_UNKNOWN;
        case G3_FTS:
            return PCIE_G3_FTS;
        default:
            return PCIE_G3_UNKNOWN;
    }
}

// Applies lane `l`'s descrambler to its next block (§13.4) and classifies
// it, in the order the lane's blocks are taken into rounds.
static void lane_take(pcie_gen3 *g, unsigned l, const pcie_g3_block *b, g3_view *v) {
    pcie_g3_lane *ln = &g->lane[l];
    memset(v, 0, sizeof *v);
    v->was_synced = ln->synced;
    memcpy(v->sym, b->sym, b->n);
    if (b->sh != SH_OS) {
        // A data block, or an invalid sync header: 16 symbols advance it.
        for (unsigned i = 0; i < PCIE_G3_BLOCK; i++) {
            const uint8_t k = pcie_g3_key(&ln->lfsr);
            if (b->sh == SH_DATA && !g->scr_off) {
                v->sym[i] ^= k;
            }
        }
        v->kind = PCIE_G3_DATA;
        return;
    }
    if (b->sym[0] == G3_SKP) {
        // A SKP block never advances the LFSR. Complete as a SKP when its
        // 0xE1 came (§13.3); then its LFSR field can synchronise the lane.
        v->kind = PCIE_G3_UNKNOWN;
        if (b->skp_e1) {
            unsigned m = 0;
            while (m < b->n && b->sym[m] == G3_SKP) {
                m++;
            }
            v->kind = PCIE_G3_SKP;
            v->skp_m = m;
            v->lfsr = (((uint32_t)b->sym[m + 1u] & 0x7Fu) << 16u) |
                      ((uint32_t)b->sym[m + 2u] << 8u) | b->sym[m + 3u];
            if (!ln->synced && !g->scr_off) {
                ln->lfsr = v->lfsr;
                ln->synced = true;
            }
        }
        return;
    }
    uint8_t keys[PCIE_G3_BLOCK];
    for (unsigned i = 0; i < PCIE_G3_BLOCK; i++) {
        keys[i] = pcie_g3_key(&ln->lfsr);
    }
    if ((b->sym[0] == G3_TS1 || b->sym[0] == G3_TS2) && !g->scr_off) {
        for (unsigned i = 1; i < 14u; i++) {
            v->sym[i] ^= keys[i];
        }
    }
    v->kind = classify(v->sym, ln->synced);
    if (v->kind == PCIE_G3_EIEOS) {
        ln->lfsr = pcie_g3_seed(l);
        ln->synced = true;
    }
}

static const char *os_name(pcie_g3_os k) {
    static const char *const k_names[] = {"TS1",   "TS2", "SKP",     "FTS", "EIOS",
                                          "EIEOS", "SDS", "unknown", "data"};
    return (size_t)k < sizeof k_names / sizeof k_names[0] ? k_names[k] : "?";
}

// ── rounds (§13.7) ─────────────────────────────────────────────────────────

static void emit_lanes_aligned(pcie_gen3 *g, const uint64_t *offs, uint64_t s, uint64_t e) {
    if (g->dll) {
        return;
    }
    wcx_arena *a = pcie_detector_arena(g->det);
    char list[PCIE_MAX_LANES * 4u] = {0};
    size_t at = 0;
    for (unsigned l = 0; l < g->w; l++) {
        char num[WCX_FMT_U64_CAP] = {0};
        const size_t k = wcx_fmt_u64(num, offs[l]);
        if (at + k + 2u >= sizeof list) {
            break; /* defensive: 16 offsets of at most 2 digits always fit */
        }
        if (l > 0) {
            list[at++] = ',';
        }
        memcpy(list + at, num, k);
        at += k;
        list[at] = '\0';
    }
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "lanes_aligned");
    wcx_json_add_u64(&j, "width", g->w);
    wcx_json_add_str(&j, "offsets", list);
    side_emit(g, s, e, wcx_arena_printf(a, "Lanes aligned x%u (offsets %s)", g->w, list),
              wcx_json_end(&j), false);
}

static void emit_lane_skew(pcie_gen3 *g, unsigned phys, uint64_t s, uint64_t e) {
    wcx_arena *a = pcie_detector_arena(g->det);
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "lane_skew");
    wcx_json_add_u64(&j, "lane", phys);
    wcx_json_add_str(&j, "error", "The lane did not line up with the other lanes of the link.");
    side_emit(g, s, e, wcx_arena_printf(a, "Lanes not aligned (lane %u)", phys), wcx_json_end(&j),
              true);
}

static void emit_lane_mismatch(pcie_gen3 *g, unsigned phys, unsigned ref_phys, pcie_g3_os want,
                               pcie_g3_os got, const pcie_g3_block *b) {
    wcx_arena *a = pcie_detector_arena(g->det);
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "lane_mismatch");
    wcx_json_add_u64(&j, "lane", phys);
    wcx_json_add_str(&j, "expected", os_name(want));
    wcx_json_add_str(&j, "got", os_name(got));
    wcx_json_add_str(&j, "error", "The lanes of one link sent different ordered sets.");
    side_emit(g, b->start_fs[0], b->end_fs[b->n - 1u],
              wcx_arena_printf(a, "Lane %u differs: %s, lane %u %s", phys, os_name(got), ref_phys,
                               os_name(want)),
              wcx_json_end(&j), true);
}

// §12.9 lists for an ordered set round: one entry per bound lane, physical.
static void os_lanes(pcie_gen3 *g, const g3_view *views, pcie_os_lanes *out) {
    memset(out, 0, sizeof *out);
    out->bound = (uint8_t)g->bound;
    for (unsigned l = 0; l < g->w; l++) {
        const unsigned p = g->lane[l].phys;
        const uint16_t bit = (uint16_t)(1u << p);
        const g3_view *v = &views[l];
        if (v->kind == PCIE_G3_TS1 || v->kind == PCIE_G3_TS2) {
            out->ts |= bit;
            out->link[p] = v->sym[1];
            out->lane[p] = v->sym[2];
            if (v->sym[1] == G3_PAD) {
                out->link_pad |= bit;
            }
            if (v->sym[2] == G3_PAD) {
                out->lane_pad |= bit;
            }
        } else if (v->kind == PCIE_G3_SKP) {
            out->skp |= bit;
            out->skp_count[p] = (uint8_t)v->skp_m;
        }
    }
}

static void os_round(pcie_gen3 *g, const g3_view *views, const pcie_g3_block *ref_b, unsigned ref) {
    const g3_view *v = &views[ref];
    const uint64_t s = ref_b->start_fs[0];
    const uint64_t e = ref_b->end_fs[ref_b->n - 1u];
    // §13.8: the stream state.
    if (g->state == G3S_STREAM) {
        pcie_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = PCIE_EV_FRAMING;
        ev.start_fs = s;
        ev.end_fs = e;
        ev.u.framing.reason = PCIE_FR_OS_WITHOUT_EDS;
        round_framing(g, &ev);
    }
    g->state = v->kind == PCIE_G3_SDS ? G3S_STREAM : (v->kind == PCIE_G3_SKP ? G3S_JOIN : G3S_NONE);
    if ((v->kind == PCIE_G3_TS1 || v->kind == PCIE_G3_TS2) && !v->was_synced) {
        nd_add(g, PCIE_ND_UNSYNCED, s, e);
        return;
    }
    nd_end(g);
    idle_end(g);
    pcie_event ev;
    memset(&ev, 0, sizeof ev);
    ev.start_fs = s;
    ev.end_fs = e;
    if (g->bound > 1u) {
        os_lanes(g, views, &ev.lanes);
    }
    switch (v->kind) {
        case PCIE_G3_TS1:
        case PCIE_G3_TS2:
            ev.kind = PCIE_EV_TS;
            ev.u.ts.ts2 = v->kind == PCIE_G3_TS2;
            ev.u.ts.gen3 = true;
            for (unsigned i = 0; i < 13u; i++) {
                ev.u.ts.syms[i] = v->sym[i + 1u];
            }
            ev.u.ts.lanes = ev.lanes;
            break;
        case PCIE_G3_SKP:
            ev.kind = PCIE_EV_SKP;
            ev.u.count = v->skp_m;
            ev.lfsr = v->lfsr;
            break;
        case PCIE_G3_FTS:
            ev.kind = PCIE_EV_FTS;
            ev.u.count = 1;
            break;
        case PCIE_G3_EIOS:
            ev.kind = PCIE_EV_EIOS;
            break;
        case PCIE_G3_EIEOS:
            ev.kind = PCIE_EV_EIEOS;
            ev.u.count = 1;
            break;
        case PCIE_G3_SDS:
            ev.kind = PCIE_EV_SDS;
            break;
        case PCIE_G3_UNKNOWN:
        case PCIE_G3_DATA:
        default:
            ev.kind = PCIE_EV_UNKNOWN_BLOCK;
            ev.u.symbol = v->sym[0];
            break;
    }
    event(g, &ev);
}

static void data_round(pcie_gen3 *g, const g3_view *views, pcie_g3_block *const *blocks,
                       unsigned ref, uint64_t s_all, uint64_t e_all) {
    bool synced = true;
    for (unsigned l = 0; l < g->w; l++) {
        synced = synced && views[l].was_synced;
    }
    if (!synced) {
        nd_add(g, PCIE_ND_UNSYNCED, s_all, e_all);
        close_tokens(g, true, PCIE_TRUNC_FRAMING);
        g->state = G3S_NONE;
        return;
    }
    if (g->state == G3S_EDS) {
        pcie_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = PCIE_EV_FRAMING;
        ev.start_fs = blocks[ref]->start_fs[0];
        ev.end_fs = blocks[ref]->end_fs[blocks[ref]->n - 1u];
        ev.u.framing.reason = PCIE_FR_DATA_AFTER_EDS;
        round_framing(g, &ev);
        return;
    }
    if (g->state == G3S_NONE) {
        nd_add(g, PCIE_ND_NO_STREAM, s_all, e_all);
        return;
    }
    g->state = G3S_STREAM;
    nd_end(g);
    for (unsigned s = 0; s < PCIE_G3_BLOCK; s++) {
        // §13.7: the row time of symbol position s over the link lanes.
        uint64_t st = UINT64_MAX;
        uint64_t en = 0;
        for (unsigned l = 0; l < g->w; l++) {
            st = blocks[l]->start_fs[s] < st ? blocks[l]->start_fs[s] : st;
            en = blocks[l]->end_fs[s] > en ? blocks[l]->end_fs[s] : en;
        }
        for (unsigned l = 0; l < g->w; l++) {
            if (g->state != G3S_STREAM) {
                return; // a framing error: the rest of the round is not read
            }
            const bool last = s + 1u == PCIE_G3_BLOCK && l + 1u == g->w;
            token_symbol(g, views[l].sym[s], st, en, last);
        }
    }
}

// The blocks of one round, descrambled (§13.4), and what spans them.
typedef struct g3_round {
    pcie_g3_block *blocks[PCIE_MAX_LANES];
    g3_view views[PCIE_MAX_LANES];
    unsigned ref; // the reference lane (§13.7)
    uint64_t s_all;
    uint64_t e_all;
    uint64_t base; // the lowest block index
} g3_round;

static void take_members(pcie_gen3 *g, uint32_t members, g3_round *r) {
    memset(r, 0, sizeof *r);
    r->ref = PCIE_MAX_LANES;
    r->s_all = UINT64_MAX;
    r->base = UINT64_MAX;
    for (unsigned l = 0; l < g->w; l++) {
        if ((members & (1u << l)) == 0) {
            continue;
        }
        pcie_g3_lane *ln = &g->lane[l];
        pcie_g3_block *b = &ln->q[ln->q_head];
        ln->q_head = (ln->q_head + 1u) % PCIE_G3_QUEUE;
        ln->q_count--;
        lane_take(g, l, b, &r->views[l]);
        r->blocks[l] = b;
        if (r->ref == PCIE_MAX_LANES) {
            r->ref = l;
        }
        r->s_all = b->start_fs[0] < r->s_all ? b->start_fs[0] : r->s_all;
        r->e_all = b->end_fs[b->n - 1u] > r->e_all ? b->end_fs[b->n - 1u] : r->e_all;
        r->base = b->index < r->base ? b->index : r->base;
    }
}

// §13.7 alignment for a round of a multi-lane link. False when the round
// is incomplete and is decoded no further.
static bool align_round(pcie_gen3 *g, uint32_t members, const g3_round *r) {
    if (members != ((1u << g->w) - 1u)) {
        unsigned absent = 0;
        while (absent < g->w && (members & (1u << absent)) != 0) {
            absent++;
        }
        if (g->aligned || !g->skew_reported) {
            emit_lane_skew(g, g->lane[absent].phys, r->s_all, r->e_all);
            g->skew_reported = true;
        }
        if (g->aligned) {
            g->aligned = false;
            stream_break(g, PCIE_BREAK_UNKNOWN);
        }
        return false;
    }
    uint64_t offs[PCIE_MAX_LANES] = {0};
    bool same = true;
    bool all_skp = true;
    for (unsigned l = 0; l < g->w; l++) {
        offs[l] = r->blocks[l]->index - r->base;
        same = same && offs[l] == g->last_offs[l];
        all_skp = all_skp && r->views[l].kind == PCIE_G3_SKP;
    }
    if (g->skp_retake && g->aligned) {
        memcpy(g->last_offs, offs, sizeof offs);
    } else if (!g->aligned || !same) {
        emit_lanes_aligned(g, offs, r->s_all, r->e_all);
        g->aligned = true;
        g->skew_reported = false;
        memcpy(g->last_offs, offs, sizeof offs);
    }
    g->skp_retake = all_skp;
    return true;
}

// Sync headers (§13.7): invalid on any lane, or different from the
// reference lane's, is a framing error. False when there was one.
static bool sync_headers_ok(pcie_gen3 *g, const g3_round *r) {
    for (unsigned l = 0; l < g->w; l++) {
        const pcie_g3_block *b = r->blocks[l];
        const bool invalid = b->sh != SH_OS && b->sh != SH_DATA;
        if (!invalid && b->sh == r->blocks[r->ref]->sh) {
            continue;
        }
        pcie_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = PCIE_EV_FRAMING;
        ev.start_fs = b->start_fs[0];
        ev.end_fs = b->end_fs[b->n - 1u];
        ev.u.framing.reason = invalid ? PCIE_FR_SYNC_HEADER : PCIE_FR_SYNC_HEADER_LANES;
        ev.u.framing.sh = b->sh;
        ev.u.framing.lane = g->lane[l].phys;
        ev.u.framing.has_lane = !invalid || g->bound > 1u;
        round_framing(g, &ev);
        return false;
    }
    return true;
}

// §13.7 lane_mismatch (PIPE decoder, multi-lane): each lane's ordered set
// type against the round's, reported once per difference.
static void lane_mismatches(pcie_gen3 *g, const g3_round *r) {
    if (g->dll || g->w <= 1u) {
        return;
    }
    const pcie_g3_os want = r->views[r->ref].kind;
    for (unsigned l = r->ref + 1u; l < g->w; l++) {
        pcie_g3_lane *ln = &g->lane[l];
        const pcie_g3_os got = r->views[l].kind;
        if (got == want) {
            ln->mm_have = false;
            continue;
        }
        if (!ln->mm_have || ln->mm_expected != want || ln->mm_got != got) {
            emit_lane_mismatch(g, ln->phys, g->lane[r->ref].phys, want, got, r->blocks[l]);
        }
        ln->mm_have = true;
        ln->mm_expected = want;
        ln->mm_got = got;
    }
}

// One round: the blocks of the lanes in `members` (bit l: logical lane l).
static void round_take(pcie_gen3 *g, uint32_t members) {
    g3_round r;
    take_members(g, members, &r);
    if (r.ref == PCIE_MAX_LANES) {
        return; /* defensive: a round has a member */
    }
    if (g->w > 1u && !align_round(g, members, &r)) {
        return;
    }
    if (!sync_headers_ok(g, &r)) {
        return;
    }
    if (r.views[r.ref].kind != PCIE_G3_DATA) {
        lane_mismatches(g, &r);
        os_round(g, r.views, r.blocks[r.ref], r.ref);
        return;
    }
    data_round(g, r.views, r.blocks, r.ref, r.s_all, r.e_all);
}

// Forms every round the lanes allow (§13.7). `flushing`: no lane is pending.
static void run_rounds(pcie_gen3 *g, bool flushing) {
    const uint64_t next_index = g->edges * g->n;
    for (;;) {
        uint64_t c = UINT64_MAX;
        for (unsigned l = 0; l < g->w; l++) {
            const pcie_g3_lane *ln = &g->lane[l];
            if (ln->q_count > 0 && ln->q[ln->q_head].index < c) {
                c = ln->q[ln->q_head].index;
            }
        }
        if (c == UINT64_MAX) {
            return;
        }
        const uint64_t limit = c + g->max_skew;
        uint32_t members = 0;
        for (unsigned l = 0; l < g->w; l++) {
            const pcie_g3_lane *ln = &g->lane[l];
            if (ln->q_count > 0 && ln->q[ln->q_head].index <= limit) {
                members |= 1u << l;
                continue;
            }
            if (flushing || g->w == 1u) {
                continue;
            }
            const bool pending = ln->open ? ln->cur.index <= limit : next_index <= limit;
            if (pending) {
                return;
            }
        }
        round_take(g, members);
    }
}

// ── lanes (§13.3) ──────────────────────────────────────────────────────────

static void nb_end(pcie_gen3 *g, pcie_g3_lane *ln) {
    if (!ln->nb_open) {
        return;
    }
    ln->nb_open = false;
    wcx_arena *a = pcie_detector_arena(g->det);
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "no_block");
    wcx_json_add_u64(&j, "symbols", ln->nb_symbols);
    if (g->bound > 1u) {
        wcx_json_add_u64(&j, "lane", ln->phys);
    }
    wcx_json_add_str(&j, "error", "Symbols arrived with no block open (startblock was not set).");
    side_emit(g, ln->nb_start_fs, ln->nb_end_fs,
              wcx_arena_printf(a, "Symbols outside a block (%llu symbols)%s",
                               (unsigned long long)ln->nb_symbols, lane_suffix(g, ln->phys)),
              wcx_json_end(&j), true);
}

static void block_short(pcie_gen3 *g, const pcie_g3_lane *ln) {
    const pcie_g3_block *b = &ln->cur;
    wcx_arena *a = pcie_detector_arena(g->det);
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "block_short");
    wcx_json_add_u64(&j, "symbols", b->n);
    if (g->bound > 1u) {
        wcx_json_add_u64(&j, "lane", ln->phys);
    }
    wcx_json_add_str(&j, "error",
                     "A new block started before the previous one had all its symbols.");
    side_emit(g, b->start_fs[0], b->end_fs[b->n - 1u],
              wcx_arena_printf(a, "Block cut short (%u symbols)%s", (unsigned)b->n,
                               lane_suffix(g, ln->phys)),
              wcx_json_end(&j), true);
}

static void push_block(pcie_gen3 *g, pcie_g3_lane *ln) {
    ln->open = false;
    if (ln->q_count == PCIE_G3_QUEUE) {
        /* defensive: rounds keep queues far below PCIE_G3_QUEUE (pcie_gen3.h) */
        ln->q_head = (ln->q_head + 1u) % PCIE_G3_QUEUE;
        ln->q_count--;
    }
    ln->q[(ln->q_head + ln->q_count) % PCIE_G3_QUEUE] = ln->cur;
    ln->q_count++;
    (void)g;
}

// One symbol into the lane's open block; completes it when it has all
// its symbols (§13.3).
static void block_symbol(pcie_gen3 *g, pcie_g3_lane *ln, uint8_t byte, uint64_t s, uint64_t e) {
    pcie_g3_block *b = &ln->cur;
    b->sym[b->n] = byte;
    b->start_fs[b->n] = s;
    b->end_fs[b->n] = e;
    b->n++;
    if (b->sh == SH_OS && b->sym[0] == G3_SKP) {
        if (b->n == 1u) {
            b->want = SKP_MAX_RUN + 1u; // 21 SKP symbols and no 0xE1: an unknown block
        } else if (b->skp_e1 || b->misfit) {
            // complete with the third symbol after 0xE1, or at 16 symbols
            // after a misfit: a later 0xE1 no longer makes it a SKP (§13.3)
        } else if (byte == G3_SKP_END) {
            b->skp_e1 = true;
            b->want = (uint8_t)(b->n + 3u);
        } else if (byte != G3_SKP) {
            // Not a SKP after all: an unknown block of 16 symbols (or of this
            // many, when the misfit comes later).
            b->misfit = true;
            b->want = b->n > PCIE_G3_BLOCK ? b->n : (uint8_t)PCIE_G3_BLOCK;
        }
    }
    if (b->n >= b->want) {
        push_block(g, ln);
    }
}

static void lane_edge(pcie_gen3 *g, pcie_g3_lane *ln, const pcie_g3_in *in, uint64_t k,
                      uint64_t edge_fs, uint64_t period_fs) {
    if (in->gap) {
        ln->open = false; // dropped without an error
        ln->started = false;
        nb_end(g, ln);
        return;
    }
    if (!in->valid) {
        return;
    }
    const uint64_t dur = pcie_symbol_duration(period_fs, g->n);
    unsigned j = 0;
    if (in->start) {
        nb_end(g, ln);
        if (ln->open) {
            block_short(g, ln);
        }
        memset(&ln->cur, 0, sizeof ln->cur);
        ln->cur.sh = in->sh;
        ln->cur.index = k * g->n;
        ln->cur.want = PCIE_G3_BLOCK;
        ln->open = true;
        ln->started = true;
    }
    for (; j < g->n; j++) {
        const uint64_t s = pcie_symbol_start(edge_fs, period_fs, j, g->n);
        const uint64_t e = pcie_symbol_end(s, dur);
        if (ln->open) {
            block_symbol(g, ln, (uint8_t)((in->data >> (8u * j)) & 0xFFu), s, e);
            continue;
        }
        if (!ln->started) {
            continue;
        }
        if (!ln->nb_open) {
            ln->nb_open = true;
            ln->nb_symbols = 0;
            ln->nb_start_fs = s;
        }
        ln->nb_symbols++;
        ln->nb_end_fs = e;
    }
}

void pcie_gen3_edge(pcie_gen3 *g, const pcie_g3_in *in, uint64_t edge_fs, uint64_t period_fs) {
    if (g->failed || !g->active || g->w == 0) {
        return;
    }
    const uint64_t k = g->edges++;
    bool all_gap = true;
    for (unsigned l = 0; l < g->w; l++) {
        const pcie_g3_in *li = &in[g->lane[l].phys];
        lane_edge(g, &g->lane[l], li, k, edge_fs, period_fs);
        all_gap = all_gap && li->gap;
    }
    // The reference lane's X/Z run (§13.10).
    const pcie_g3_in *ref = &in[g->lane[0].phys];
    if (ref->gap && ref->gap_kind == PCIE_BREAK_UNKNOWN) {
        if (!g->xz_open) {
            g->xz_open = true;
            g->xz_edges = 0;
            g->xz_start_fs = edge_fs;
        }
        g->xz_edges++;
        g->xz_end_fs = pcie_edge_end(edge_fs, period_fs, g->n);
    } else {
        xz_end(g);
    }
    run_rounds(g, false);
    if (all_gap) {
        g->aligned = false;
        stream_break(g, ref->gap_kind);
    }
}

void pcie_gen3_end(pcie_gen3 *g, pcie_break_reason why) {
    if (g->failed || !g->active) {
        return;
    }
    for (unsigned l = 0; l < g->w; l++) {
        g->lane[l].open = false;
        nb_end(g, &g->lane[l]);
    }
    run_rounds(g, true);
    stream_break(g, why);
    nd_end(g);
    xz_end(g);
    g->active = false;
}
