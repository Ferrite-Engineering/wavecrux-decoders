# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Ferrite Engineering LLC
#
# wcxhost: the host emulator (testing standard §5). wcxhost_core holds
# everything but main() so the tests can drive it directly.

add_library(wcxhost_core STATIC
    src/chain.c
    src/dart.c
    src/input.c
    src/lifecycle.c
    src/output.c
    src/plugin.c
    src/platform.c
    src/records.c
    src/sb.c
    src/session.c
    src/vcd.c)
target_include_directories(wcxhost_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(wcxhost_core PUBLIC wcx_common wcx_fuzz_driver ${CMAKE_DL_LIBS})

add_executable(wcxhost src/main.c)
target_link_libraries(wcxhost PRIVATE wcxhost_core)
# Every release archive ships wcxhost next to the plugin (operations
# standard §4), so a release build strips it the same way as a plugin.
wcx_split_debug_info(wcxhost)

# MSVC's /analyze (PREfast) is for code we ship: plugins and common/. wcxhost
# is test tooling, and PREfast reports C6001/C6386 on its realloc-grown
# arrays that its own ASan/UBSan runs and clang-tidy show are false. It still
# builds with /W4 /WX.
if(MSVC)
    target_compile_options(wcxhost_core PRIVATE /analyze-)
    target_compile_options(wcxhost PRIVATE /analyze-)
endif()

# ── tests ───────────────────────────────────────────────────────────────────
set(_wcxh_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests")
foreach(t IN ITEMS test_vcd test_dart_parity test_output)
    wcx_add_unit_test(wcxhost.${t} wcxhost_${t} "${_wcxh_tests}/${t}.c" wcxhost_core)
    if(MSVC)
        target_compile_options(wcxhost_${t} PRIVATE /analyze-)
    endif()
endforeach()

# End to end against the test plugin: a deliberately wrong expected file must
# fail with a readable first difference, and bad usage must exit 2.
set(_wcxh_echo "${WCX_SOURCE_DIR}/common/tests/plugins/fixtures/generated")
add_test(NAME wcxhost.check.reports_first_difference
         COMMAND wcxhost --plugin "$<TARGET_FILE:wcx_test_echo>"
                 --vcd "${_wcxh_echo}/echo_zero_delay_1ns.vcd"
                 --bindings "${_wcxh_echo}/echo_zero_delay_1ns.bindings.json"
                 --check "${_wcxh_tests}/wrong.expected.json")
set_tests_properties(wcxhost.check.reports_first_difference PROPERTIES
    PASS_REGULAR_EXPRESSION "differs from .*wrong.expected.json at transaction 1.*expected: .*D=0xFF")
add_test(NAME wcxhost.usage.exit_2 COMMAND wcxhost --plugin)
set_tests_properties(wcxhost.usage.exit_2 PROPERTIES WILL_FAIL TRUE)
add_test(NAME wcxhost.list COMMAND wcxhost --plugin "$<TARGET_FILE:wcx_test_echo>" --list)
set_tests_properties(wcxhost.list PROPERTIES
    PASS_REGULAR_EXPRESSION "wcx\\.test\\.echo  Test echo.*wcx\\.test\\.count  Test count")
add_test(NAME wcxhost.param_override
         COMMAND wcxhost --plugin "$<TARGET_FILE:wcx_test_echo>"
                 --vcd "${_wcxh_echo}/echo_zero_delay_1ns.vcd"
                 --bindings "${_wcxh_echo}/echo_zero_delay_1ns.bindings.json"
                 --param prefix=Q --param emit_summary=false --slots 1)
set_tests_properties(wcxhost.param_override PROPERTIES
    PASS_REGULAR_EXPRESSION "\"label\":\"Q=0x5A\"")
wcx_test_environment(wcxhost.check.reports_first_difference wcxhost.list wcxhost.param_override)

# ABI 1.4 --records against the stream test plugin: a wrong records file
# fails at its first differing line, and an output the decoder does not
# declare is a usage error.
set(_wcxh_stream "${WCX_SOURCE_DIR}/common/tests/plugins/stream_fixtures/generated")
add_test(NAME wcxhost.records.reports_first_difference
         COMMAND wcxhost --plugin "$<TARGET_FILE:wcx_stream_echo>"
                 --vcd "${_wcxh_stream}/counter_source_burst_10ps.vcd"
                 --bindings "${_wcxh_stream}/counter_source_burst_10ps.bindings.json"
                 --records count --check "${_wcxh_tests}/wrong.records.json")
set_tests_properties(wcxhost.records.reports_first_difference PROPERTIES
    PASS_REGULAR_EXPRESSION "records differ from .*wrong.records.json at line 3.*\"value\":91")
add_test(NAME wcxhost.records.unknown_output
         COMMAND wcxhost --plugin "$<TARGET_FILE:wcx_stream_echo>"
                 --vcd "${_wcxh_stream}/counter_source_burst_10ps.vcd"
                 --bindings "${_wcxh_stream}/counter_source_burst_10ps.bindings.json"
                 --records nosuch)
set_tests_properties(wcxhost.records.unknown_output PROPERTIES
    PASS_REGULAR_EXPRESSION "declares no output named \"nosuch\"")
wcx_test_environment(wcxhost.records.reports_first_difference wcxhost.records.unknown_output)

# ABI 1.4 --chain: a producer, a relay that both reads and produces, and a
# second relay. The relay keeps at most one undrained record
# (max_records_per_call 1), so it decodes past its second record only when the
# host drains it after every feed_record. --slots 0 makes every feed_record
# ask for more slots once. Expected values: stream_fixtures/README.md.
set(_wcxh_chains "${WCX_SOURCE_DIR}/common/tests/plugins/stream_fixtures/chains")
wcx_add_chain_test(wcxhost.chain.relay_three "${_wcxh_chains}/relay_three.chain.json"
    CHECK "${_wcxh_chains}/relay_three.expected.json" ARGS --slots 0)
wcx_add_chain_test(wcxhost.chain.relay_three.records "${_wcxh_chains}/relay_three.chain.json"
    RECORDS relay2 CHECK "${_wcxh_chains}/relay_three.records.json")
# Chains WaveCrux could not run are usage errors (exit 2), with the reason.
wcx_add_chain_test(wcxhost.chain.forward_reference "${_wcxh_tests}/chains/forward_reference.chain.json"
    PASS_REGULAR_EXPRESSION "input in: reads from \"relay2\", which is not an earlier stage")
wcx_add_chain_test(wcxhost.chain.unbound_input "${_wcxh_tests}/chains/unbound_input.chain.json"
    PASS_REGULAR_EXPRESSION "stage echo: required input tlp is not bound")
wcx_add_chain_test(wcxhost.chain.incompatible_stream
    "${_wcxh_tests}/chains/incompatible_stream.chain.json"
    PASS_REGULAR_EXPRESSION
    "cannot read src.count: the output is stream `test.counter` version 1; the input reads `pcie.tlp` version 1")
# The four field-level refusals, one binding each, with the open core's
# decoder_chain.dart streamMismatch messages (test.counter_picky's inputs).
set(_wcxh_refused "${_wcxh_tests}/chains")
wcx_add_chain_test(wcxhost.chain.mismatch_type "${_wcxh_refused}/mismatch_type.chain.json"
    PASS_REGULAR_EXPRESSION
    "stage picky, input as_string cannot read src.count: field `value` is `u64` in the output, `string` in the input")
wcx_add_chain_test(wcxhost.chain.mismatch_unit "${_wcxh_refused}/mismatch_unit.chain.json"
    PASS_REGULAR_EXPRESSION
    "stage picky, input other_unit cannot read src.count: field `edge` has unit `edge` in the output, `cycle` in the input")
wcx_add_chain_test(wcxhost.chain.mismatch_missing "${_wcxh_refused}/mismatch_missing.chain.json"
    PASS_REGULAR_EXPRESSION
    "stage picky, input needs_seq cannot read src.count: field `seq` is missing from the output")
wcx_add_chain_test(wcxhost.chain.mismatch_optional "${_wcxh_refused}/mismatch_optional.chain.json"
    PASS_REGULAR_EXPRESSION
    "stage picky, input needs_tag cannot read relay.out: field `tag` is optional in the output but required by the input")
# A producer that fails (a bad parameter at create, or a stop mid-run once it
# has queued records) refuses its drain; its reader runs on nothing, never on
# part of the stream, and prints no transactions (WaveCrux: failed).
wcx_add_chain_test(wcxhost.chain.failed_producer_config
    "${_wcxh_refused}/failed_producer_config.chain.json"
    PASS_REGULAR_EXPRESSION
    "stage relay: input in's producer src did not finish; WaveCrux shows it failed with no transactions")
wcx_add_chain_test(wcxhost.chain.failed_producer_midrun
    "${_wcxh_refused}/failed_producer_midrun.chain.json"
    CHECK "${_wcxh_refused}/empty.expected.json")
wcx_add_chain_test(wcxhost.chain.failed_producer_midrun.note
    "${_wcxh_refused}/failed_producer_midrun.chain.json"
    PASS_REGULAR_EXPRESSION "stage src: drain_records returned 1.*stage relay: input in's producer src did not finish")
# A producer that hands over a record breaking the ABI contract (its drain
# still returns OK) is incomplete too: its reader runs on nothing, not on the
# records drained before the broken one (chain.c's `violations == 0` term).
# wcxhost exits 3 for the violation, so the test passes on the notes.
wcx_add_chain_test(wcxhost.chain.violating_producer
    "${_wcxh_refused}/violating_producer.chain.json"
    CHECK "${_wcxh_refused}/empty.expected.json"
    PASS_REGULAR_EXPRESSION
    "ABI contract violation \\(1\\): stage src: .*stage relay: input in's producer src did not finish")
# The same chain: red if the relay prints any transaction (its labels are
# "in:<value>"), which it would for the two records drained before the
# broken one.
wcx_add_chain_test(wcxhost.chain.violating_producer.reader_silent
    "${_wcxh_refused}/violating_producer.chain.json"
    PASS_REGULAR_EXPRESSION "\"label\":\"in:")
set_tests_properties(wcxhost.chain.violating_producer.reader_silent PROPERTIES WILL_FAIL TRUE)
# The shipped README names every one of those causes, the broken record's
# exit status 3 included.
add_test(NAME wcxhost.readme.failed_producer_causes
         COMMAND "${CMAKE_COMMAND}" "-DREADME=${CMAKE_CURRENT_SOURCE_DIR}/README.md"
                 -P "${_wcxh_tests}/readme_failed_producer.cmake")
add_test(NAME wcxhost.chain.reader_alone
         COMMAND wcxhost --plugin "$<TARGET_FILE:wcx_stream_echo>" --decoder test.counter_relay
                 --vcd "${_wcxh_stream}/counter_source_burst_10ps.vcd"
                 --bindings "${_wcxh_tests}/chains/reader_alone.bindings.json")
set_tests_properties(wcxhost.chain.reader_alone PROPERTIES
    PASS_REGULAR_EXPRESSION "reads record streams; run it in a chain")
wcx_test_environment(wcxhost.chain.reader_alone)
