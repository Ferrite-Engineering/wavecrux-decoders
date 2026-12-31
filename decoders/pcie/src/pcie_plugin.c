// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// The wcx_pcie plugin: ten decoders (SPEC.md §1). Eight are four PIPE data
// widths times the PIPE decoder and the Data Link Layer decoder, all sharing
// one set of callbacks, here; the two serial line decoders (§11) are in
// pcie_serial_plugin.c and registered at the end of this file. The class a handle was created from
// tells on_sample how many byte lanes a `data` word holds and which front end to run.
//
// This file owns everything that is per clock edge (SPEC.md §4): edge
// detection and the sample point, symbol times, gating by rxvalid and
// txelecidle, X/Z runs and RxStatus. Everything per symbol is in
// pcie_detector.c and below.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "pcie_detector.h"
#include "pcie_gen3.h"
#include "pcie_lanes.h"
#include "pcie_manifest.h"
#include "pcie_serial_plugin.h"
#include "pcie_symbols.h"
#include "pcie_time.h"
#include "wavecrux_decoder.h"
#include "wcx/decoder.h"
#include "wcx/edge.h"
#include "wcx/json_writer.h"
#include "wcx/sample.h"
#include "wcx/str.h"

// ── signals (SPEC.md §2; manifest order) ───────────────────────────────────

enum { SIG_PCLK, SIG_DATA, SIG_DATAK, SIG_RXVALID, SIG_TXELECIDLE, SIG_RXSTATUS, SIG_LANE0_END };

// Lanes 1-15 follow lane 0, five signals each, in this order (SPEC.md §12.1).
enum { LANE_DATA, LANE_DATAK, LANE_RXVALID, LANE_TXELECIDLE, LANE_RXSTATUS, LANE_SIGNALS };

// Then the 8.0 GT/s signals (§13.1): rate and lane 0's three, then three
// for each of lanes 1-15.
enum { G3_STARTBLOCK, G3_SYNCHEADER, G3_DATAVALID, G3_LANE_SIGNALS };

#define SIG_RATE     (SIG_LANE0_END + (PCIE_MAX_LANES - 1u) * LANE_SIGNALS)
#define SIG_G3_LANE0 (SIG_RATE + 1u)
#define SIG_G3_LANE1 (SIG_G3_LANE0 + G3_LANE_SIGNALS)
#define SIG_COUNT    (SIG_G3_LANE1 + (PCIE_MAX_LANES - 1u) * G3_LANE_SIGNALS)

// A lane's signal: lane 0's are SIG_DATA..SIG_RXSTATUS.
static size_t lane_sig(unsigned lane, unsigned which) {
    return lane == 0 ? (size_t)SIG_DATA + which
                     : (size_t)SIG_LANE0_END + (size_t)(lane - 1u) * LANE_SIGNALS + which;
}

// A lane's own 8.0 GT/s signal (§13.1).
static size_t g3_sig(unsigned lane, unsigned which) {
    return lane == 0 ? (size_t)SIG_G3_LANE0 + which
                     : (size_t)SIG_G3_LANE1 + (size_t)(lane - 1u) * G3_LANE_SIGNALS + which;
}

#define G3_SIGNAL_SPECS(l)                                    \
    {"startblock" #l, 1, true}, {"syncheader" #l, 2, true}, { \
        "datavalid" #l, 1, true                               \
    }

#define LANE_SIGNAL_SPECS(l, lanes)                                                        \
    {"data" #l, 8u * (lanes), true}, {"datak" #l, (lanes), true}, {"rxvalid" #l, 1, true}, \
        {"txelecidle" #l, 1, true}, {                                                      \
        "rxstatus" #l, 3, true                                                             \
    }

#define PCIE_SIGNALS(lanes)            \
    {                                  \
        {"pclk", 1, false},            \
        {"data", 8u * (lanes), false}, \
        {"datak", (lanes), false},     \
        {"rxvalid", 1, true},          \
        {"txelecidle", 1, true},       \
        {"rxstatus", 3, true},         \
        LANE_SIGNAL_SPECS(1, lanes),   \
        LANE_SIGNAL_SPECS(2, lanes),   \
        LANE_SIGNAL_SPECS(3, lanes),   \
        LANE_SIGNAL_SPECS(4, lanes),   \
        LANE_SIGNAL_SPECS(5, lanes),   \
        LANE_SIGNAL_SPECS(6, lanes),   \
        LANE_SIGNAL_SPECS(7, lanes),   \
        LANE_SIGNAL_SPECS(8, lanes),   \
        LANE_SIGNAL_SPECS(9, lanes),   \
        LANE_SIGNAL_SPECS(10, lanes),  \
        LANE_SIGNAL_SPECS(11, lanes),  \
        LANE_SIGNAL_SPECS(12, lanes),  \
        LANE_SIGNAL_SPECS(13, lanes),  \
        LANE_SIGNAL_SPECS(14, lanes),  \
        LANE_SIGNAL_SPECS(15, lanes),  \
        {"rate", 2, true},             \
        G3_SIGNAL_SPECS(),             \
        G3_SIGNAL_SPECS(1),            \
        G3_SIGNAL_SPECS(2),            \
        G3_SIGNAL_SPECS(3),            \
        G3_SIGNAL_SPECS(4),            \
        G3_SIGNAL_SPECS(5),            \
        G3_SIGNAL_SPECS(6),            \
        G3_SIGNAL_SPECS(7),            \
        G3_SIGNAL_SPECS(8),            \
        G3_SIGNAL_SPECS(9),            \
        G3_SIGNAL_SPECS(10),           \
        G3_SIGNAL_SPECS(11),           \
        G3_SIGNAL_SPECS(12),           \
        G3_SIGNAL_SPECS(13),           \
        G3_SIGNAL_SPECS(14),           \
        G3_SIGNAL_SPECS(15),           \
    }

static const wcx_signal_spec k_signals_w8[SIG_COUNT] = PCIE_SIGNALS(1u);
static const wcx_signal_spec k_signals_w16[SIG_COUNT] = PCIE_SIGNALS(2u);
static const wcx_signal_spec k_signals_w32[SIG_COUNT] = PCIE_SIGNALS(4u);
static const wcx_signal_spec k_signals_w64[SIG_COUNT] = PCIE_SIGNALS(8u);

// ── manifests (SPEC.md §2-§3, §12.1) ───────────────────────────────────────

// The five optional signals of lane l (1-15) of a multi-lane link.
#define MANIFEST_LANE(l, width, kwidth)                                                           \
    ",{\"name\":\"data" #l "\",\"bit_width\":" width ",\"description\":\"Lane " #l                \
    " TxData or RxData, on a multi-lane link\"},"                                                 \
    "{\"name\":\"datak" #l "\",\"bit_width\":" kwidth ",\"description\":\"Lane " #l               \
    " TxDataK or RxDataK; bind it with data" #l "\"},"                                            \
    "{\"name\":\"rxvalid" #l "\",\"bit_width\":1,\"description\":\"Lane " #l " RxValid\"},"       \
    "{\"name\":\"txelecidle" #l "\",\"bit_width\":1,\"description\":\"Lane " #l " TxElecIdle\"}," \
    "{\"name\":\"rxstatus" #l "\",\"bit_width\":3,\"description\":\"Lane " #l " RxStatus[2:0]\"}"

// The 8.0 GT/s signals (§13.1): rate and lane 0's, then lane l's.
#define MANIFEST_G3_LANE0                                                                         \
    ",{\"name\":\"rate\",\"bit_width\":2,\"description\":\"PIPE Rate: 0 = 2.5, 1 = 5.0, 2 = "     \
    "8.0 GT/s (decoded as 128b/130b), 3 = 16.0 GT/s (not decoded)\"},"                            \
    "{\"name\":\"startblock\",\"bit_width\":1,\"description\":\"PIPE TxStartBlock or "            \
    "RxStartBlock: the first clock of a 128b/130b block (8.0 GT/s)\"},"                           \
    "{\"name\":\"syncheader\",\"bit_width\":2,\"description\":\"PIPE TxSyncHeader or "            \
    "RxSyncHeader: 2 = data block, 1 = ordered set block (8.0 GT/s)\"},"                          \
    "{\"name\":\"datavalid\",\"bit_width\":1,\"description\":\"PIPE TxDataValid or RxDataValid: " \
    "0 means the clock carries no symbols (8.0 GT/s). Unbound means always valid\"}"

#define MANIFEST_G3_LANE(l)                                                      \
    ",{\"name\":\"startblock" #l "\",\"bit_width\":1,\"description\":\"Lane " #l \
    " StartBlock (8.0 GT/s); unbound: lane 0's\"},"                              \
    "{\"name\":\"syncheader" #l "\",\"bit_width\":2,\"description\":\"Lane " #l  \
    " SyncHeader (8.0 GT/s); unbound: lane 0's\"},"                              \
    "{\"name\":\"datavalid" #l "\",\"bit_width\":1,\"description\":\"Lane " #l   \
    " DataValid (8.0 GT/s); unbound: lane 0's\"}"

#define MANIFEST_G3_SIGNALS                                                                   \
    MANIFEST_G3_LANE0 MANIFEST_G3_LANE(1) MANIFEST_G3_LANE(2) MANIFEST_G3_LANE(3)             \
        MANIFEST_G3_LANE(4) MANIFEST_G3_LANE(5) MANIFEST_G3_LANE(6) MANIFEST_G3_LANE(7)       \
            MANIFEST_G3_LANE(8) MANIFEST_G3_LANE(9) MANIFEST_G3_LANE(10) MANIFEST_G3_LANE(11) \
                MANIFEST_G3_LANE(12) MANIFEST_G3_LANE(13) MANIFEST_G3_LANE(14)                \
                    MANIFEST_G3_LANE(15)

#define MANIFEST_PARAM_LINE_RATE                                                                  \
    "{\"name\":\"line_rate\",\"kind\":\"enum\",\"default\":\"auto\","                             \
    "\"display_name\":\"Line rate\","                                                             \
    "\"description\":\"Auto decodes each clock edge at the rate the rate signal gives (2.5 GT/s " \
    "when it is not bound); 8.0 GT/s decodes every edge as 128b/130b and needs startblock and "   \
    "syncheader bound\","                                                                         \
    "\"enum_values\":[\"auto\",\"gen3\"],"                                                        \
    "\"enum_labels\":{\"auto\":\"From the rate signal\",\"gen3\":\"8.0 GT/s (Gen3) "              \
    "throughout\"}}"

#define MANIFEST_PARAM_MAX_SKEW                                                            \
    "{\"name\":\"max_skew\",\"kind\":\"int\",\"default\":8,"                               \
    "\"display_name\":\"Max lane skew\","                                                  \
    "\"description\":\"Multi-lane links: how many symbols apart the lanes' copies of one " \
    "ordered set may be and still line up (0 to 64)\"}"

#define MANIFEST_PARAM_LANE_ORDER                                                              \
    "{\"name\":\"lane_order\",\"kind\":\"enum\",\"default\":\"auto\","                         \
    "\"display_name\":\"Lane order\","                                                         \
    "\"description\":\"Multi-lane links: Auto takes the logical lane order from the TS1/TS2 "  \
    "lane numbers, so a reversed link decodes; Physical keeps the order of the bound lanes\"," \
    "\"enum_values\":[\"auto\",\"physical\"],"                                                 \
    "\"enum_labels\":{\"auto\":\"From TS1/TS2 lane numbers\",\"physical\":\"Physical\"}}"

// ABI 1.3 `auto_bind` (SPEC.md §2): PIPE names auto-bind should also match
// for lane 0's datak and rxvalid. An older host ignores the key.
#define MANIFEST_AUTO_BIND_DATAK                                                    \
    "\"auto_bind\":{\"aliases\":[\"data_k\"],\"suffixes\":[\"_data_k\",\"_datak\"," \
    "\"_k\"]}"

#define MANIFEST_AUTO_BIND_RXVALID                                                         \
    "\"auto_bind\":{\"aliases\":[\"rx_active\",\"rx_valid\"],\"suffixes\":[\"_rx_valid\"," \
    "\"_rxvalid\",\"_rx_active\"]}"

#define MANIFEST_SIGNALS(width, kwidth)                                                         \
    "\"signals\":["                                                                             \
    "{\"name\":\"pclk\",\"bit_width\":1,\"description\":\"PIPE parallel clock (PCLK); symbols " \
    "are captured on its rising edge\"},"                                                       \
    "{\"name\":\"data\",\"bit_width\":" width                                                   \
    ",\"description\":\"PIPE TxData or RxData; byte lane 0 (bits 7:0) is the first symbol on "  \
    "the wire. One decoder instance decodes one direction\"},"                                  \
    "{\"name\":\"datak\",\"bit_width\":" kwidth                                                 \
    ",\"description\":\"PIPE TxDataK or RxDataK; bit j set marks byte lane j as a K (control) " \
    "symbol\"," MANIFEST_AUTO_BIND_DATAK "}],"                                                  \
    "\"optional_signals\":["                                                                    \
    "{\"name\":\"rxvalid\",\"bit_width\":1,\"description\":\"PIPE RxValid. When bound, clock "  \
    "edges where it is 0 carry no symbols. Unbound means always "                               \
    "valid\"," MANIFEST_AUTO_BIND_RXVALID "},"                                                  \
    "{\"name\":\"txelecidle\",\"bit_width\":1,\"description\":\"PIPE TxElecIdle. When bound, "  \
    "clock edges where it is 1 carry no symbols. Unbound means never idle\"},"                  \
    "{\"name\":\"rxstatus\",\"bit_width\":3,\"description\":\"PIPE RxStatus[2:0]. The PIPE "    \
    "decoder annotates SKP add/remove, receiver detection and PHY errors; the Data Link Layer " \
    "decoder ignores it\"}" MANIFEST_LANE(1, width, kwidth) MANIFEST_LANE(2, width, kwidth)     \
        MANIFEST_LANE(3, width, kwidth) MANIFEST_LANE(4, width, kwidth)                         \
            MANIFEST_LANE(5, width, kwidth) MANIFEST_LANE(6, width, kwidth)                     \
                MANIFEST_LANE(7, width, kwidth) MANIFEST_LANE(8, width, kwidth)                 \
                    MANIFEST_LANE(9, width, kwidth) MANIFEST_LANE(10, width, kwidth)            \
                        MANIFEST_LANE(11, width, kwidth) MANIFEST_LANE(12, width, kwidth)       \
                            MANIFEST_LANE(13, width, kwidth) MANIFEST_LANE(14, width, kwidth)   \
                                MANIFEST_LANE(15, width, kwidth) MANIFEST_G3_SIGNALS "],"

#define MANIFEST_PARAM_SAMPLE_POINT                                                          \
    "{\"name\":\"sample_point\",\"kind\":\"enum\",\"default\":\"before_edge\","              \
    "\"display_name\":\"Sample point\","                                                     \
    "\"description\":\"Before the clock edge reads the values a flip-flop captures in a "    \
    "zero-delay RTL dump; at the clock edge reads the values present at the edge itself\","  \
    "\"enum_values\":[\"before_edge\",\"at_edge\"],"                                         \
    "\"enum_labels\":{\"before_edge\":\"Before the clock edge\",\"at_edge\":\"At the clock " \
    "edge\"}}"

#define MANIFEST_PIPE(width, kwidth)                                                           \
    "{\"description\":\"PCI Express Gen1 to Gen3 at the PIPE interface (x1 to x16, " width     \
    "-bit data per lane; 8.0 GT/s as 128b/130b blocks): TS1/TS2 with equalization fields, "    \
    "SKP, FTS, EIOS, EIEOS and SDS ordered sets, logical idle, TLP and DLLP framing, framing " \
    "errors, lane alignment, symbol errors, rate changes and RxStatus\","                      \
    "\"category\":\"highSpeed\"," MANIFEST_SIGNALS(                                            \
        width, kwidth) "\"parameters\":[" MANIFEST_PARAM_SCRAMBLING_PIPE                       \
                       "," MANIFEST_PARAM_SAMPLE_POINT "," MANIFEST_PARAM_COALESCE             \
                       "," MANIFEST_PARAM_SHOW_IDLE "," MANIFEST_PARAM_MAX_SKEW                \
                       "," MANIFEST_PARAM_LANE_ORDER "," MANIFEST_PARAM_LINE_RATE "]}"

#define MANIFEST_DLL(width, kwidth)                                                           \
    "{\"description\":\"PCI Express Gen1 to Gen3 Data Link Layer from PIPE symbols (x1 to "   \
    "x16, " width                                                                             \
    "-bit data per lane; 8.0 GT/s as 128b/130b blocks): DLLPs with CRC-16 checks, TLPs with " \
    "LCRC checks, header names and sequence tracking\","                                      \
    "\"category\":\"highSpeed\"," MANIFEST_SIGNALS(                                           \
        width, kwidth) "\"parameters\":[" MANIFEST_PARAM_SCRAMBLING_PIPE                      \
                       "," MANIFEST_PARAM_SAMPLE_POINT "," MANIFEST_PARAM_COALESCE_DLLP       \
                       "," MANIFEST_PARAM_MAX_SKEW "," MANIFEST_PARAM_LANE_ORDER              \
                       "," MANIFEST_PARAM_LINE_RATE "]," MANIFEST_OUTPUTS_TLP "}"

// With 15 optional lanes (§12.1) a manifest is about 9 KB, over the 4095
// characters C17 requires a compiler to accept in one string literal. GCC,
// Clang and MSVC all take it (MSVC up to 65535 after concatenation); only
// the pedantic warning is silenced, and only here.
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Woverlength-strings"
#endif
static const char k_manifest_pipe_w8[] = MANIFEST_PIPE("8", "1");
static const char k_manifest_pipe_w16[] = MANIFEST_PIPE("16", "2");
static const char k_manifest_pipe_w32[] = MANIFEST_PIPE("32", "4");
static const char k_manifest_pipe_w64[] = MANIFEST_PIPE("64", "8");
static const char k_manifest_dll_w8[] = MANIFEST_DLL("8", "1");
static const char k_manifest_dll_w16[] = MANIFEST_DLL("16", "2");
static const char k_manifest_dll_w32[] = MANIFEST_DLL("32", "4");
static const char k_manifest_dll_w64[] = MANIFEST_DLL("64", "8");
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

// Manifest enum order of `scrambling` matches pcie_scrambling_param.
static const char *const k_scrambling_values[] = {"auto", "on", "off"};
static const char *const k_sample_points[] = {"before_edge", "at_edge"};
static const char *const k_lane_orders[] = {"auto", "physical"};
static const char *const k_line_rates[] = {"auto", "gen3"};

// ── per-instance state ─────────────────────────────────────────────────────

typedef struct pcie_state {
    unsigned lanes; // symbols per clock: 1, 2, 4 or 8
    bool dll;
    unsigned bound; // link lanes bound (SPEC.md §12.1); 1: x1, no lane layer
    wcx_edge clk;
    bool have_edge;
    uint64_t prev_edge_fs;
    // A run of clock edges with X or Z on data/datak (SPEC.md §4.4).
    bool xz_open;
    uint64_t xz_start_fs;
    uint64_t xz_end_fs;
    uint64_t xz_edges;
    uint64_t prev_rxstatus[PCIE_MAX_LANES]; // at the previous rising edge (§4.6, §12.8)
    pcie_detector det;
    pcie_lanes ln; // bound > 1
    // 8.0 GT/s (§13).
    bool line_gen3;     // line_rate = gen3
    bool g3_signals;    // lane 0's startblock and syncheader are bound
    bool have_rate;     // a rate has been read (for the rate transactions, §13.2)
    unsigned last_rate; // the last known `rate`
    unsigned rate;      // the rate of the previous edge (2.5 GT/s before the first)
    bool have_mode;     // an edge has been decoded
    pcie_gen3 g3;
    uint8_t g3_link[PCIE_MAX_LANES]; // the link of the 8.0 GT/s period (logical order)
    unsigned g3_w;
    // §13.10: 8.0 GT/s edges skipped because startblock or syncheader is unbound.
    bool nds_open;
    uint64_t nds_edges;
    uint64_t nds_start_fs;
    uint64_t nds_end_fs;
} pcie_state;

static bool is_link_width(unsigned w) {
    return w == 1u || w == 2u || w == 4u || w == 8u || w == 12u || w == 16u;
}

// §12.1: the bound lanes must be 0..B-1, B a link width, each with both its
// data and datak, and no other lane signal without its data.
static bool check_lanes(wcx_decoder *d, unsigned *out_bound) {
    static const char *const k_other[] = {"rxvalid", "txelecidle", "rxstatus"};
    bool data[PCIE_MAX_LANES] = {true};
    for (unsigned l = 1; l < PCIE_MAX_LANES; l++) {
        data[l] = wcx_decoder_is_bound(d, lane_sig(l, LANE_DATA));
        if (data[l] != wcx_decoder_is_bound(d, lane_sig(l, LANE_DATAK))) {
            wcx_decoder_fail(d, "datak%u must be bound together with data%u", l, l);
            return false;
        }
        for (unsigned f = 0; f < 3u; f++) {
            if (!data[l] && wcx_decoder_is_bound(d, lane_sig(l, LANE_RXVALID + f))) {
                wcx_decoder_fail(d, "%s%u is bound but data%u is not", k_other[f], l, l);
                return false;
            }
        }
        // §13.1: the same for lane l's 8.0 GT/s signals.
        static const char *const k_g3[] = {"startblock", "syncheader", "datavalid"};
        for (unsigned f = 0; f < G3_LANE_SIGNALS; f++) {
            if (!data[l] && wcx_decoder_is_bound(d, g3_sig(l, f))) {
                wcx_decoder_fail(d, "%s%u is bound but data%u is not", k_g3[f], l, l);
                return false;
            }
        }
    }
    char list[96] = {0};
    size_t at = 0;
    unsigned count = 0;
    unsigned missing = PCIE_MAX_LANES;
    unsigned highest = 0;
    for (unsigned l = 0; l < PCIE_MAX_LANES; l++) {
        if (!data[l]) {
            continue;
        }
        char e[WCX_FMT_U64_CAP] = {0};
        const size_t n = wcx_fmt_u64(e, l);
        if (at + n + 3u < sizeof list) {
            if (count > 0) {
                list[at++] = ',';
                list[at++] = ' ';
            }
            memcpy(list + at, e, n);
            at += n;
            list[at] = '\0';
        }
        count++;
        highest = l;
    }
    for (unsigned l = 0; l < highest; l++) {
        if (!data[l] && missing == PCIE_MAX_LANES) {
            missing = l;
        }
    }
    if (missing != PCIE_MAX_LANES) {
        wcx_decoder_fail(d, "lanes bound: %s (lane %u is missing)", list, missing);
        return false;
    }
    if (!is_link_width(count)) {
        wcx_decoder_fail(d, "lanes bound: %s (x%u is not a PCIe link width)", list, count);
        return false;
    }
    *out_bound = count;
    return true;
}

// Which class a handle belongs to, and what that means.
typedef struct pcie_variant {
    const wcx_decoder_class *cls;
    unsigned lanes;
    bool dll;
} pcie_variant;

static const pcie_variant *find_variant(const wcx_decoder *d);

static bool pcie_init(wcx_decoder *d, void *state) {
    pcie_state *st = state;
    const pcie_variant *v = find_variant(d);
    if (v == NULL) { /* defensive: every class is in the table */
        wcx_decoder_fail(d, "internal decoder error: unknown decoder class");
        return false;
    }
    st->lanes = v->lanes;
    st->dll = v->dll;
    size_t scrambling = 0;
    size_t point = 0;
    bool coalesce = true;
    bool show_idle = false;
    if (!wcx_param_enum(d, "scrambling", k_scrambling_values, 3, PCIE_SCRAMBLING_AUTO,
                        &scrambling) ||
        !wcx_param_enum(d, "sample_point", k_sample_points, 2, 0, &point)) {
        return false;
    }
    if (!wcx_param_bool(d, "coalesce", true, &coalesce) ||
        (!st->dll && !wcx_param_bool(d, "show_idle", false, &show_idle))) {
        return false;
    }
    int64_t max_skew = 0;
    size_t order = 0;
    size_t line_rate = 0;
    if (!wcx_param_int(d, "max_skew", 8, 0, PCIE_MAX_SKEW_MAX, &max_skew) ||
        !wcx_param_enum(d, "lane_order", k_lane_orders, 2, 0, &order) ||
        !wcx_param_enum(d, "line_rate", k_line_rates, 2, 0, &line_rate) ||
        !check_lanes(d, &st->bound)) {
        return false;
    }
    st->line_gen3 = line_rate == 1;
    st->g3_signals = wcx_decoder_is_bound(d, g3_sig(0, G3_STARTBLOCK)) &&
                     wcx_decoder_is_bound(d, g3_sig(0, G3_SYNCHEADER));
    if (st->line_gen3 && !st->g3_signals) {
        wcx_decoder_fail(d, "line_rate gen3 needs startblock and syncheader bound");
        return false;
    }
    const wcx_sample_point sp = point == 1 ? WCX_SAMPLE_AT_EDGE : WCX_SAMPLE_BEFORE_EDGE;
    if (!wcx_edge_init(&st->clk, wcx_decoder_layout(d), SIG_PCLK, sp) ||
        !pcie_detector_init(&st->det, d, (pcie_scrambling_param)scrambling, st->dll, coalesce,
                            show_idle) ||
        (st->bound > 1u && !pcie_lanes_init(&st->ln, d, &st->det, st->bound, st->lanes,
                                            (unsigned)max_skew, order == 0, st->dll)) ||
        !pcie_gen3_init(&st->g3, d, &st->det, st->bound, st->lanes, (unsigned)max_skew,
                        scrambling == PCIE_SCRAMBLING_OFF, st->dll)) {
        wcx_decoder_fail(d, "out of memory starting the decoder"); /* defensive: allocation */
        return false;
    }
    if (st->bound > 1u) {
        pcie_detector_set_runs(&st->det);
    }
    return true;
}

static void pcie_fini(wcx_decoder *d, void *state) {
    (void)d;
    pcie_state *st = state;
    wcx_edge_free(&st->clk);
    pcie_detector_free(&st->det);
    pcie_lanes_free(&st->ln);
    pcie_gen3_free(&st->g3);
}

// ── edge-level transactions ────────────────────────────────────────────────

// §4.4: one error per run of X/Z edges, emitted when the run ends.
static void close_xz_run(pcie_state *st) {
    if (!st->xz_open) {
        return;
    }
    st->xz_open = false;
    wcx_arena *a = pcie_detector_arena(&st->det);
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "unknown_value");
    wcx_json_add_u64(&j, "edges", st->xz_edges);
    wcx_json_add_str(&j, "error", "The data or datak bus carries X or Z.");
    pcie_detector_emit(&st->det, st->xz_start_fs, st->xz_end_fs, "X/Z on data", wcx_json_end(&j),
                       true);
}

typedef struct rxstatus_code {
    const char *label;
    const char *error; // NULL: not an error (§4.6, §10.1)
} rxstatus_code;

// PIPE RxStatus encodings (PIPE 2.00 §6.6; SPEC.md §4.6), indexed by code.
static const rxstatus_code k_rxstatus[8] = {
    {"", NULL}, // 000: no event
    {"RxStatus: SKP added", NULL},
    {"RxStatus: SKP removed", NULL},
    {"RxStatus: receiver detected", NULL},
    {"RxStatus: 8b/10b decode error", "8b/10b decode error reported by the PHY."},
    {"RxStatus: elastic buffer overflow", "Elastic buffer overflow reported by the PHY."},
    {"RxStatus: elastic buffer underflow", "Elastic buffer underflow reported by the PHY."},
    {"RxStatus: disparity error", "Disparity error reported by the PHY."},
};

// One rising edge of pclk (SPEC.md §4.2): its time, the period measured from
// the previous rising edge (0 at the first), and the end of its last lane.
typedef struct edge_times {
    uint64_t start_fs;
    uint64_t period_fs;
    uint64_t end_fs;
} edge_times;

// §4.6: at an ungated edge where a lane's rxstatus is non-zero and changed.
// With several lanes bound, the label and fields name the lane (§12.8).
static void rxstatus_event(pcie_state *st, unsigned lane, uint64_t code, const edge_times *e) {
    if (code == 0 || code == st->prev_rxstatus[lane] || code > 7u) {
        return;
    }
    const char bits[6] = {'0',
                          'b',
                          (code & 4u) != 0 ? '1' : '0',
                          (code & 2u) != 0 ? '1' : '0',
                          (code & 1u) != 0 ? '1' : '0',
                          '\0'};
    const rxstatus_code *rc = &k_rxstatus[code];
    wcx_arena *a = pcie_detector_arena(&st->det);
    wcx_json j;
    wcx_json_begin(&j, a);
    wcx_json_add_str(&j, "type", "rxstatus");
    wcx_json_add_str(&j, "code", bits);
    if (st->bound > 1u) {
        wcx_json_add_u64(&j, "lane", lane);
    }
    if (rc->error != NULL) {
        wcx_json_add_str(&j, "error", rc->error);
    }
    const char *label =
        st->bound > 1u ? wcx_arena_printf(a, "%s (lane %u)", rc->label, lane) : rc->label;
    pcie_detector_emit(&st->det, e->start_fs, e->end_fs, label, wcx_json_end(&j),
                       rc->error != NULL);
}

// ── per edge ───────────────────────────────────────────────────────────────

// A bound 1-bit sideband signal at the sample point: its level, or `def`
// when unbound or X/Z (an unknown level is not "0" or "1", SPEC.md §4.3).
static bool sideband(const wcx_decoder *d, const uint8_t *at, size_t sig, bool def) {
    if (!wcx_decoder_is_bound(d, sig)) {
        return def;
    }
    bool level = false;
    bool unknown = false;
    if (!wcx_sample_read_bit(wcx_decoder_layout(d), at, sig, 0, &level, &unknown) || unknown) {
        return def;
    }
    return level;
}

static uint64_t rxstatus_value(const wcx_decoder *d, const uint8_t *at, size_t sig) {
    if (!wcx_decoder_is_bound(d, sig)) {
        return 0;
    }
    uint64_t value = 0;
    bool unknown = false;
    if (!wcx_sample_read(wcx_decoder_layout(d), at, sig, &value, &unknown) || unknown) {
        return 0; // X/Z: no event (SPEC.md is silent; treated as code 000)
    }
    return value;
}

// §4.3 for one lane: whether its own rxvalid or txelecidle gates the edge.
static bool lane_gated(const wcx_decoder *d, const uint8_t *at, unsigned lane,
                       pcie_break_reason *why) {
    if (!sideband(d, at, lane_sig(lane, LANE_RXVALID), true)) {
        *why = PCIE_BREAK_RXVALID;
        return true;
    }
    if (sideband(d, at, lane_sig(lane, LANE_TXELECIDLE), false)) {
        *why = PCIE_BREAK_TXELECIDLE;
        return true;
    }
    return false;
}

// §12: a multi-lane link. Each lane is sampled on its own; the lane layer
// does the rest, X/Z included.
static void sample_lanes(pcie_state *st, const wcx_decoder *d, const uint8_t *at,
                         const edge_times *e) {
    const wcx_layout *layout = wcx_decoder_layout(d);
    pcie_lane_in in[PCIE_MAX_LANES];
    memset(in, 0, sizeof in);
    for (unsigned l = 0; l < st->bound && l < PCIE_MAX_LANES; l++) {
        const uint64_t rxstatus = rxstatus_value(d, at, lane_sig(l, LANE_RXSTATUS));
        pcie_break_reason why = PCIE_BREAK_RXVALID;
        if (lane_gated(d, at, l, &why)) {
            in[l].gap = true;
            in[l].gap_kind = why;
        } else {
            if (!st->dll) {
                rxstatus_event(st, l, rxstatus, e);
            }
            bool data_x = false;
            bool datak_x = false;
            WCX_IGNORE(wcx_sample_read(layout, at, lane_sig(l, LANE_DATA), &in[l].data, &data_x));
            WCX_IGNORE(
                wcx_sample_read(layout, at, lane_sig(l, LANE_DATAK), &in[l].datak, &datak_x));
            if (data_x || datak_x) {
                in[l].gap = true;
                in[l].gap_kind = PCIE_BREAK_UNKNOWN;
            }
        }
        st->prev_rxstatus[l] = rxstatus;
    }
    pcie_lanes_edge(&st->ln, in, e->start_fs, e->period_fs);
}

static void feed_symbols(pcie_state *st, const uint8_t *at, const edge_times *e) {
    const wcx_layout *layout = wcx_decoder_layout(st->det.d);
    uint64_t data = 0;
    uint64_t datak = 0;
    bool data_x = false;
    bool datak_x = false;
    WCX_IGNORE(wcx_sample_read(layout, at, SIG_DATA, &data, &data_x));
    WCX_IGNORE(wcx_sample_read(layout, at, SIG_DATAK, &datak, &datak_x));
    if (data_x || datak_x) {
        if (!st->xz_open) {
            st->xz_open = true;
            st->xz_start_fs = e->start_fs;
            st->xz_edges = 0;
            pcie_detector_break(&st->det, PCIE_BREAK_UNKNOWN);
        }
        st->xz_edges++;
        st->xz_end_fs = e->end_fs;
        return;
    }
    close_xz_run(st);
    const uint64_t duration = pcie_symbol_duration(e->period_fs, st->lanes);
    for (unsigned lane = 0; lane < st->lanes; lane++) {
        pcie_sym s;
        memset(&s, 0, sizeof s);
        s.byte = (uint8_t)((data >> (8u * lane)) & 0xFFu);
        s.k = ((datak >> lane) & 1u) != 0;
        s.start_fs = pcie_symbol_start(e->start_fs, e->period_fs, lane, st->lanes);
        s.end_fs = pcie_symbol_end(s.start_fs, duration);
        pcie_detector_symbol(&st->det, &s);
    }
}

// ── 8.0 GT/s (SPEC.md §13) ─────────────────────────────────────────────────

// §13.2: this edge's rate, and the rate transaction when `rate` changed.
static unsigned edge_rate(pcie_state *st, const wcx_decoder *d, const uint8_t *at,
                          const edge_times *e) {
    if (st->line_gen3) {
        return PCIE_RATE_GEN3;
    }
    if (!wcx_decoder_is_bound(d, SIG_RATE)) {
        return PCIE_RATE_GEN1;
    }
    uint64_t value = 0;
    bool unknown = false;
    if (!wcx_sample_read(wcx_decoder_layout(d), at, SIG_RATE, &value, &unknown) || unknown) {
        return st->have_mode ? st->rate : PCIE_RATE_GEN1;
    }
    const unsigned rate = (unsigned)(value & 3u);
    if (!st->dll && (!st->have_rate || rate != st->last_rate)) {
        static const char *const k_rate[] = {"2.5 GT/s", "5.0 GT/s", "8.0 GT/s", "16.0 GT/s"};
        wcx_arena *a = pcie_detector_arena(&st->det);
        wcx_json j;
        wcx_json_begin(&j, a);
        wcx_json_add_str(&j, "type", "rate");
        wcx_json_add_str(&j, "rate", k_rate[rate]);
        wcx_json_add_u64(&j, "code", rate);
        const char *label = rate == PCIE_RATE_GEN4 ? "Rate 16.0 GT/s (not decoded)"
                                                   : wcx_arena_printf(a, "Rate %s", k_rate[rate]);
        pcie_detector_emit(&st->det, e->start_fs, e->end_fs, label, wcx_json_end(&j), false);
    }
    st->have_rate = true;
    st->last_rate = rate;
    return rate;
}

// §13.10: the run of 8.0 GT/s edges skipped for want of startblock or
// syncheader.
static void nds_end(pcie_state *st) {
    if (!st->nds_open) {
        return;
    }
    st->nds_open = false;
    pcie_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = PCIE_EV_NOT_DECODED;
    ev.start_fs = st->nds_start_fs;
    ev.end_fs = st->nds_end_fs;
    ev.gen3 = true;
    ev.u.not_decoded.reason = PCIE_ND_SIGNALS;
    ev.u.not_decoded.count = st->nds_edges;
    pcie_detector_event(&st->det, &ev);
}

// §13.2 "Into 8.0 GT/s": the 8b/10b side ends as on gating, an undecided
// `auto` locks, and a period begins on the link the lane layer had.
static void enter_gen3(pcie_state *st, const edge_times *e) {
    uint8_t link[PCIE_MAX_LANES] = {0};
    unsigned w = 0;
    if (st->bound > 1u) {
        pcie_lanes_flush(&st->ln);
        w = pcie_lanes_link(&st->ln, link);
        pcie_detector_break(&st->det, PCIE_BREAK_RATE);
        if (!pcie_lanes_restart(&st->ln)) {
            st->g3.failed = true; /* defensive: allocation failure */
        }
    } else {
        pcie_detector_break(&st->det, PCIE_BREAK_RATE);
    }
    close_xz_run(st);
    pcie_detector_settle(&st->det, e->start_fs);
    if (w == 0) {
        w = st->bound;
        for (unsigned l = 0; l < w; l++) {
            link[l] = (uint8_t)l;
        }
    }
    memcpy(st->g3_link, link, sizeof link);
    st->g3_w = w;
    pcie_gen3_begin(&st->g3, st->g3_link, st->g3_w);
}

// A 1-bit sideband of lane `lane` for 8.0 GT/s: its own when bound, else
// lane 0's; `def` when neither is bound. False when it reads X or Z.
static bool g3_bit(const wcx_decoder *d, const uint8_t *at, unsigned lane, unsigned which, bool def,
                   uint64_t *out) {
    size_t sig = g3_sig(lane, which);
    if (!wcx_decoder_is_bound(d, sig)) {
        sig = g3_sig(0, which);
    }
    if (!wcx_decoder_is_bound(d, sig)) {
        *out = def ? 1u : 0u;
        return true;
    }
    bool unknown = false;
    if (!wcx_sample_read(wcx_decoder_layout(d), at, sig, out, &unknown) || unknown) {
        return false;
    }
    return true;
}

static void sample_gen3(pcie_state *st, const wcx_decoder *d, const uint8_t *at,
                        const edge_times *e) {
    if (!st->g3_signals) {
        if (!st->nds_open) {
            st->nds_open = true;
            st->nds_edges = 0;
            st->nds_start_fs = e->start_fs;
        }
        st->nds_edges++;
        st->nds_end_fs = e->end_fs;
        return;
    }
    const wcx_layout *layout = wcx_decoder_layout(d);
    pcie_g3_in in[PCIE_MAX_LANES];
    memset(in, 0, sizeof in);
    for (unsigned l = 0; l < st->bound && l < PCIE_MAX_LANES; l++) {
        pcie_g3_in *li = &in[l];
        const uint64_t rxstatus = rxstatus_value(d, at, lane_sig(l, LANE_RXSTATUS));
        pcie_break_reason why = PCIE_BREAK_RXVALID;
        if (lane_gated(d, at, l, &why)) {
            li->gap = true;
            li->gap_kind = why;
            st->prev_rxstatus[l] = rxstatus;
            continue;
        }
        if (!st->dll) {
            rxstatus_event(st, l, rxstatus, e);
        }
        st->prev_rxstatus[l] = rxstatus;
        bool data_x = false;
        WCX_IGNORE(wcx_sample_read(layout, at, lane_sig(l, LANE_DATA), &li->data, &data_x));
        uint64_t valid = 1;
        uint64_t start = 0;
        uint64_t sh = 0;
        bool ok = !data_x && g3_bit(d, at, l, G3_DATAVALID, true, &valid) &&
                  g3_bit(d, at, l, G3_STARTBLOCK, false, &start);
        if (ok && start != 0) {
            ok = g3_bit(d, at, l, G3_SYNCHEADER, false, &sh);
        }
        if (!ok) {
            li->gap = true;
            li->gap_kind = PCIE_BREAK_UNKNOWN;
            continue;
        }
        li->valid = valid != 0;
        li->start = start != 0;
        li->sh = (uint8_t)(sh & 3u);
    }
    pcie_gen3_edge(&st->g3, in, e->start_fs, e->period_fs);
}

// Dispatches an edge by rate (§13.2). True when the 8b/10b path must not
// see it.
static bool dispatch_rate(pcie_state *st, const wcx_decoder *d, const uint8_t *at,
                          const edge_times *e) {
    const unsigned rate = edge_rate(st, d, at, e);
    const unsigned prev = st->rate;
    const bool had = st->have_mode;
    st->rate = rate;
    st->have_mode = true;
    if (rate >= PCIE_RATE_GEN3) {
        if (!had || prev < PCIE_RATE_GEN3) {
            enter_gen3(st, e);
        } else if (prev == PCIE_RATE_GEN3 && rate == PCIE_RATE_GEN4) {
            nds_end(st);
            pcie_gen3_end(&st->g3, PCIE_BREAK_RATE);
        } else if (prev == PCIE_RATE_GEN4 && rate == PCIE_RATE_GEN3) {
            pcie_gen3_begin(&st->g3, st->g3_link, st->g3_w);
        }
        if (rate == PCIE_RATE_GEN4) {
            pcie_gen3_end(&st->g3, PCIE_BREAK_RATE); // no-op unless a period is open
            return true;
        }
        sample_gen3(st, d, at, e);
        return true;
    }
    if (had && prev == PCIE_RATE_GEN3) {
        nds_end(st);
        pcie_gen3_end(&st->g3, PCIE_BREAK_RATE);
    }
    return false;
}

// cppcheck-suppress constParameterCallback ; wcx_decoder_class fixes the callback signature
static void pcie_sample(wcx_decoder *d, void *state, const wcx_sample *s) {
    pcie_state *st = state;
    pcie_detector_begin_call(&st->det);
    if (wcx_edge_step(&st->clk, s->timestamp_fs, s->bits) != WCX_EDGE_RISING) {
        return;
    }
    // §4.2: P_k from the previous rising edge; the first edge has P = 0.
    edge_times e;
    e.start_fs = s->timestamp_fs;
    e.period_fs = st->have_edge ? e.start_fs - st->prev_edge_fs : 0u;
    e.end_fs = pcie_edge_end(e.start_fs, e.period_fs, st->lanes);
    st->have_edge = true;
    st->prev_edge_fs = e.start_fs;
    const uint8_t *at = wcx_edge_data(&st->clk);
    if (dispatch_rate(st, d, at, &e)) {
        return;
    }
    if (st->bound > 1u) {
        sample_lanes(st, d, at, &e);
        return;
    }
    const uint64_t rxstatus = rxstatus_value(d, at, SIG_RXSTATUS);

    // §4.3: gating.
    pcie_break_reason why = PCIE_BREAK_RXVALID;
    const bool gated = lane_gated(d, at, 0, &why);
    if (gated) {
        close_xz_run(st);
        pcie_detector_break(&st->det, why);
    } else {
        if (!st->dll) {
            rxstatus_event(st, 0, rxstatus, &e);
        }
        feed_symbols(st, at, &e);
    }
    st->prev_rxstatus[0] = rxstatus;
}

// SPEC.md §10.6: what the pipelines hold (ordered set, coalesced runs, open
// packet, stray run), then an X/Z run, then an undecided `auto` locks. On a
// multi-lane link the lanes are emptied first (§12.13).
// cppcheck-suppress constParameterCallback ; wcx_decoder_class fixes the callback signature
static void pcie_flush(wcx_decoder *d, void *state) {
    pcie_state *st = state;
    pcie_detector_begin_call(&st->det);
    if (st->have_mode && st->rate == PCIE_RATE_GEN3) {
        // §13.11: the 8.0 GT/s side first; the 8b/10b side holds nothing.
        pcie_gen3_end(&st->g3, PCIE_BREAK_FLUSH);
        nds_end(st);
    }
    if (st->bound > 1u) {
        pcie_lanes_flush(&st->ln);
    }
    pcie_detector_end_of_trace(&st->det);
    close_xz_run(st);
    pcie_detector_finish(&st->det, wcx_decoder_now(d));
}

// ── the eight classes ──────────────────────────────────────────────────────

// Transactions one call can produce: a lock emits a whole buffer
// (PCIE_AUTO_LOCK_TRANSACTIONS, SPEC.md §5.5) plus its info transaction. An
// x1 edge adds at most 18 (an X/Z run, an RxStatus, 8 symbols at 2 each). A
// multi-lane edge can release the rows the lanes held back (§12.4): a lane
// holds at most max_skew + 17 + 8 + 16 symbol times (105), so at most 105
// rows of 16 symbols at 2 transactions each (3360), plus 16 RxStatus and a
// round's few lane-level transactions. 4096 more covers that.
#define PCIE_MAX_TX_PER_CALL (PCIE_AUTO_LOCK_TRANSACTIONS + 4096u)

// Strings for those transactions: under 600 bytes each (a TLP with every
// suffix and error sentence), so 1 KiB each bounds the worst call.
#define PCIE_ARENA_MAX   ((size_t)PCIE_MAX_TX_PER_CALL * 1024u)
#define PCIE_ARENA_BLOCK ((size_t)64u * 1024u)

// §14: every record goes with a transaction (a TLP's), so a call produces at
// most PCIE_MAX_TX_PER_CALL of them, each at most PCIE_TLP_MAX_BYTES (34 MB
// for the worst call, a full scrambling-lock buffer of the longest TLPs).
#define PCIE_RECORD_ARENA_MAX \
    ((size_t)PCIE_MAX_TX_PER_CALL * (PCIE_TLP_MAX_BYTES + WCX_ARENA_ALIGN))

#define PCIE_CLASS(ident, id_str, name_str, manifest, sigs, outs, nouts) \
    static WcDecoderHandle ident##_create(const char *config_json);      \
    static const wcx_decoder_class ident = {                             \
        .id = (id_str),                                                  \
        .display_name = (name_str),                                      \
        .manifest_json = (manifest),                                     \
        .signals = (sigs),                                               \
        .signal_count = SIG_COUNT,                                       \
        .state_size = sizeof(pcie_state),                                \
        .max_transactions_per_call = PCIE_MAX_TX_PER_CALL,               \
        .arena_block_bytes = PCIE_ARENA_BLOCK,                           \
        .arena_max_bytes = PCIE_ARENA_MAX,                               \
        .init = pcie_init,                                               \
        .on_sample = pcie_sample,                                        \
        .on_flush = pcie_flush,                                          \
        .fini = pcie_fini,                                               \
        .create = ident##_create,                                        \
        .outputs = (outs),                                               \
        .output_count = (nouts),                                         \
        .max_records_per_call = PCIE_MAX_TX_PER_CALL,                    \
        .record_arena_max_bytes = PCIE_RECORD_ARENA_MAX,                 \
    };                                                                   \
    static WcDecoderHandle ident##_create(const char *config_json) {     \
        return wcx_decoder_create(&(ident), config_json);                \
    }

PCIE_CLASS(k_pipe_w8, "ferrite.pcie_pipe_w8", "PCIe PIPE (8-bit)", k_manifest_pipe_w8, k_signals_w8,
           NULL, 0)
PCIE_CLASS(k_pipe_w16, "ferrite.pcie_pipe_w16", "PCIe PIPE (16-bit)", k_manifest_pipe_w16,
           k_signals_w16, NULL, 0)
PCIE_CLASS(k_pipe_w32, "ferrite.pcie_pipe_w32", "PCIe PIPE (32-bit)", k_manifest_pipe_w32,
           k_signals_w32, NULL, 0)
PCIE_CLASS(k_pipe_w64, "ferrite.pcie_pipe_w64", "PCIe PIPE (64-bit)", k_manifest_pipe_w64,
           k_signals_w64, NULL, 0)
PCIE_CLASS(k_dll_w8, "ferrite.pcie_dll_w8", "PCIe Data Link Layer (8-bit)", k_manifest_dll_w8,
           k_signals_w8, pcie_tlp_outputs, PCIE_OUT_COUNT)
PCIE_CLASS(k_dll_w16, "ferrite.pcie_dll_w16", "PCIe Data Link Layer (16-bit)", k_manifest_dll_w16,
           k_signals_w16, pcie_tlp_outputs, PCIE_OUT_COUNT)
PCIE_CLASS(k_dll_w32, "ferrite.pcie_dll_w32", "PCIe Data Link Layer (32-bit)", k_manifest_dll_w32,
           k_signals_w32, pcie_tlp_outputs, PCIE_OUT_COUNT)
PCIE_CLASS(k_dll_w64, "ferrite.pcie_dll_w64", "PCIe Data Link Layer (64-bit)", k_manifest_dll_w64,
           k_signals_w64, pcie_tlp_outputs, PCIE_OUT_COUNT)

static const pcie_variant k_variants[] = {
    {&k_pipe_w8, 1u, false},  {&k_pipe_w16, 2u, false}, {&k_pipe_w32, 4u, false},
    {&k_pipe_w64, 8u, false}, {&k_dll_w8, 1u, true},    {&k_dll_w16, 2u, true},
    {&k_dll_w32, 4u, true},   {&k_dll_w64, 8u, true},
};

static const pcie_variant *find_variant(const wcx_decoder *d) {
    const wcx_decoder_class *cls = wcx_decoder_class_of(d);
    for (size_t i = 0; i < sizeof k_variants / sizeof k_variants[0]; i++) {
        if (k_variants[i].cls == cls) {
            return &k_variants[i];
        }
    }
    return NULL; /* defensive: every registered class is in k_variants */
}

static const wcx_decoder_class *const k_classes[] = {
    &k_pipe_w8, &k_pipe_w16, &k_pipe_w32, &k_pipe_w64,        &k_dll_w8,
    &k_dll_w16, &k_dll_w32,  &k_dll_w64,  &pcie_serial_class, &pcie_serial_dll_class,
};

WCX_PLUGIN("PCIe decoders (PIPE, Data Link Layer)",
           "Open source, Apache-2.0. Ferrite Engineering, "
           "github.com/Ferrite-Engineering/wavecrux-decoders",
           k_classes)
