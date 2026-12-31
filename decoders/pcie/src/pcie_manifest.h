// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// Manifest fragments shared by the PIPE and DLL decoders (pcie_plugin.c) and the
// serial line decoders (pcie_serial_plugin.c), so the same parameter reads
// the same in both.

#ifndef PCIE_MANIFEST_H
#define PCIE_MANIFEST_H

#define MANIFEST_PARAM_SCRAMBLING                                                               \
    "{\"name\":\"scrambling\",\"kind\":\"enum\",\"default\":\"auto\","                          \
    "\"display_name\":\"Scrambling\","                                                          \
    "\"description\":\"Detect: run descrambled and plain decoding side by side until a packet " \
    "with a correct CRC settles it. On: descramble (Gen1/Gen2 LFSR, reset by COM). Off: the "   \
    "symbols are already plain, as in RTL simulation\","                                        \
    "\"enum_values\":[\"auto\",\"on\",\"off\"],"                                                \
    "\"enum_labels\":{\"auto\":\"Detect\",\"on\":\"On (descramble)\",\"off\":\"Off\"}}"

// The PIPE and DLL decoders also read 8.0 GT/s, where auto and on descramble
// with the Gen3 per-lane LFSR and off reads the blocks as plain (SPEC §13.4).
#define MANIFEST_PARAM_SCRAMBLING_PIPE                                                          \
    "{\"name\":\"scrambling\",\"kind\":\"enum\",\"default\":\"auto\","                          \
    "\"display_name\":\"Scrambling\","                                                          \
    "\"description\":\"Detect: run descrambled and plain decoding side by side until a packet " \
    "with a correct CRC settles it. On: descramble (Gen1/Gen2 LFSR, reset by COM). Off: the "   \
    "symbols are already plain, as in RTL simulation. At 8.0 GT/s, Detect and On descramble "   \
    "with the Gen3 per-lane LFSR; Off reads the blocks as plain\","                             \
    "\"enum_values\":[\"auto\",\"on\",\"off\"],"                                                \
    "\"enum_labels\":{\"auto\":\"Detect\",\"on\":\"On (descramble)\",\"off\":\"Off\"}}"

#define MANIFEST_PARAM_COALESCE                                                              \
    "{\"name\":\"coalesce\",\"kind\":\"bool\",\"default\":true,"                             \
    "\"display_name\":\"Coalesce repeated ordered sets\","                                   \
    "\"description\":\"One transaction per run of identical TS1, TS2, FTS or EIEOS ordered " \
    "sets, with a count\"}"

#define MANIFEST_PARAM_COALESCE_DLLP                                                            \
    "{\"name\":\"coalesce\",\"kind\":\"bool\",\"default\":true,"                                \
    "\"display_name\":\"Coalesce repeated DLLPs\","                                             \
    "\"description\":\"One transaction per run of identical DLLPs (repeated UpdateFC or Ack), " \
    "and per run of identical InitFC1 or InitFC2 P/NP/Cpl triplets, with a count\"}"

// §14: the Data Link Layer decoders' `pcie.tlp` v1 output
// (docs/streams/pcie.tlp.md); the C table is pcie_tlp_outputs (pcie_sink.c).
#define MANIFEST_OUTPUTS_TLP                                                                \
    "\"outputs\":[{\"name\":\"tlp\",\"stream\":\"pcie.tlp\",\"version\":1,\"fields\":["     \
    "{\"name\":\"bytes\",\"type\":\"bytes\",\"description\":\"The TLP after the Data Link " \
    "Layer: header, data and ECRC; no sequence number, no LCRC\"},"                         \
    "{\"name\":\"seq\",\"type\":\"u64\",\"description\":\"Sequence number, 0 to 4095\"},"   \
    "{\"name\":\"lcrc_ok\",\"type\":\"bool\",\"description\":\"The LCRC matched\"},"        \
    "{\"name\":\"nullified\",\"type\":\"bool\",\"description\":\"Ended with EDB\"},"        \
    "{\"name\":\"replay\",\"type\":\"bool\",\"description\":\"A retransmission\"},"         \
    "{\"name\":\"truncated\",\"type\":\"bool\",\"description\":\"Cut off before its end\"}]}]"

#define MANIFEST_PARAM_SHOW_IDLE                                   \
    "{\"name\":\"show_idle\",\"kind\":\"bool\",\"default\":false," \
    "\"display_name\":\"Show logical idle\","                      \
    "\"description\":\"One transaction per run of logical idle symbols between packets\"}"

#endif // PCIE_MANIFEST_H
