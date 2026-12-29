// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// The Gen1/Gen2 scrambler against the known key sequence of
// docs/protocol-notes.md §3 (what 32 scrambled idles look like after COM),
// and the 8.0 GT/s scrambler against §10.3.

#include "pcie_gen3.h"
#include "pcie_scrambler.h"
#include "wcx/test.h"

// protocol-notes.md §3, "Known answer": keys for the first 32 symbols after
// a COM.
static const uint8_t k_keys[32] = {0xFF, 0x17, 0xC0, 0x14, 0xB2, 0xE7, 0x02, 0x82, 0x72, 0x6E, 0x28,
                                   0xA6, 0xBE, 0x6D, 0xBF, 0x8D, 0xBE, 0x40, 0xA7, 0xE6, 0x2C, 0xD3,
                                   0xE2, 0xB2, 0x07, 0x02, 0x77, 0x2A, 0xCD, 0x34, 0xBE, 0xE0};

WCX_TEST(thirty_two_keys_after_com) {
    pcie_scrambler s;
    pcie_scrambler_reset(&s);
    WCX_CHECK_EQ_U64(s.lfsr, 0xFFFFu);
    for (unsigned i = 0; i < 32u; i++) {
        WCX_CHECK_EQ_U64(pcie_scrambler_key(&s), k_keys[i]);     // peek
        WCX_CHECK_EQ_U64(pcie_scrambler_advance(&s), k_keys[i]); // then step
    }
}

WCX_TEST(reset_restarts_the_sequence) {
    pcie_scrambler s;
    pcie_scrambler_reset(&s);
    for (unsigned i = 0; i < 5u; i++) {
        (void)pcie_scrambler_advance(&s);
    }
    WCX_CHECK_EQ_U64(pcie_scrambler_key(&s), k_keys[5]);
    pcie_scrambler_reset(&s);
    WCX_CHECK_EQ_U64(pcie_scrambler_key(&s), 0xFFu);
}

WCX_TEST(period_is_65535) {
    // A maximal-length 16-bit LFSR returns to its seed after 2^16 - 1 bit
    // steps; eight bit steps per symbol means 65535 symbols cycle through
    // every state exactly once (gcd(8, 65535) = 1).
    pcie_scrambler s;
    pcie_scrambler_reset(&s);
    unsigned back_at = 0;
    for (unsigned i = 1; i <= 65535u; i++) {
        (void)pcie_scrambler_advance(&s);
        if (s.lfsr == 0xFFFFu && back_at == 0) {
            back_at = i;
        }
    }
    WCX_CHECK_EQ_U64(back_at, 65535u);
    WCX_CHECK(s.lfsr != 0); // the all-zero state is unreachable
}

// ── 8.0 GT/s (protocol-notes.md §10.3) ─────────────────────────────────────

// The first 16 keys of each seed, and the state after them.
static const uint8_t k_g3_keys[8][16] = {
    {0x6C, 0xBD, 0x94, 0x98, 0x53, 0xC6, 0xD8, 0xCE, 0x50, 0x6A, 0x75, 0xC1, 0x04, 0x4F, 0xC3,
     0x07},
    {0xF0, 0x57, 0x4C, 0x91, 0x4C, 0xA1, 0xAC, 0x56, 0x02, 0x4F, 0x43, 0x92, 0x5D, 0x3E, 0x0C,
     0x81},
    {0x8C, 0x71, 0xBC, 0x91, 0xEF, 0x2F, 0xB4, 0x32, 0xD5, 0x0E, 0xFE, 0x30, 0x6D, 0xFC, 0x15,
     0x26},
    {0x7C, 0x26, 0xF0, 0x00, 0xA3, 0x8E, 0x18, 0x64, 0xD7, 0x41, 0xBD, 0xA2, 0x30, 0xC2, 0x19,
     0xA7},
    {0x40, 0x6D, 0x0F, 0xFC, 0xAC, 0xEC, 0x65, 0x24, 0xCC, 0xB8, 0x86, 0x55, 0xCD, 0x62, 0x9F,
     0xE8},
    {0x3C, 0x4B, 0xFF, 0xFC, 0x0F, 0x62, 0x7D, 0x40, 0x1B, 0xF9, 0x3B, 0xF7, 0xFD, 0xA0, 0x86,
     0x4F},
    {0xA0, 0xA1, 0x27, 0xF5, 0x10, 0x05, 0x09, 0xD8, 0x49, 0xDC, 0x0D, 0xA4, 0xA4, 0xD1, 0x49,
     0xC9},
    {0x9C, 0xEA, 0xD8, 0x09, 0x1F, 0x67, 0x74, 0x98, 0x52, 0x25, 0x36, 0x53, 0x59, 0x71, 0xCF,
     0x86},
};
static const uint32_t k_g3_after16[8] = {0x425060u, 0x1B63A5u, 0x786174u, 0x6302D1u,
                                         0x0C28ABu, 0x6F2A7Au, 0x3619BFu, 0x5933C5u};

WCX_TEST(gen3_keys_per_seed) {
    // The specification appendix's first mask for lane 0 is 0x6C.
    uint32_t s = pcie_g3_seed(0);
    WCX_CHECK_EQ_U64(s, 0x1DBFBCu);
    WCX_CHECK_EQ_U64(pcie_g3_key(&s), 0x6Cu);
    for (unsigned lane = 0; lane < 16u; lane++) {
        uint32_t st = pcie_g3_seed(lane); // lanes 8-15 repeat 0-7
        for (unsigned i = 0; i < 16u; i++) {
            WCX_CHECK_EQ_U64(pcie_g3_key(&st), k_g3_keys[lane % 8u][i]);
        }
        WCX_CHECK_EQ_U64(st, k_g3_after16[lane % 8u]);
    }
}

WCX_TEST(gen3_keys_obey_the_recurrence) {
    // A second formulation: the key bits of an LFSR with characteristic
    // polynomial x^23+x^21+x^16+x^8+x^5+x^2+1 satisfy o[t+23] = o[t+21] ^
    // o[t+16] ^ o[t+8] ^ o[t+5] ^ o[t+2] ^ o[t]. 2048 bits per seed.
    static unsigned bits[2048];
    for (unsigned lane = 0; lane < 8u; lane++) {
        uint32_t st = pcie_g3_seed(lane);
        for (unsigned i = 0; i < 256u; i++) {
            const unsigned k = pcie_g3_key(&st);
            for (unsigned b = 0; b < 8u; b++) {
                bits[i * 8u + b] = (k >> b) & 1u;
            }
        }
        unsigned bad = 0;
        for (unsigned t0 = 0; t0 + 23u < 2048u; t0++) {
            const unsigned want = bits[t0 + 21u] ^ bits[t0 + 16u] ^ bits[t0 + 8u] ^ bits[t0 + 5u] ^
                                  bits[t0 + 2u] ^ bits[t0];
            bad += bits[t0 + 23u] != want ? 1u : 0u;
        }
        WCX_CHECK_EQ_U64(bad, 0);
    }
}

int main(void) {
    wcx_test t = WCX_TEST_INIT;
    WCX_RUN(&t, thirty_two_keys_after_com);
    WCX_RUN(&t, reset_restarts_the_sequence);
    WCX_RUN(&t, period_is_65535);
    WCX_RUN(&t, gen3_keys_per_seed);
    WCX_RUN(&t, gen3_keys_obey_the_recurrence);
    return wcx_test_finish(&t);
}
