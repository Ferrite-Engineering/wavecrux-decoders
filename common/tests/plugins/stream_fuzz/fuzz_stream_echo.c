// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ferrite Engineering LLC
//
// libFuzzer target for the stream test plugin: the driver's record-input
// mode (wcx/fuzz_driver.h) for its two reading decoders, and its output
// checks for the producing ones. The same one line as any decoder's target.

#include <stddef.h>
#include <stdint.h>

#include "wavecrux_decoder.h"
#include "wcx/fuzz_driver.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    return wcx_fuzz_run(data, size, wavecrux_decoder_register);
}
