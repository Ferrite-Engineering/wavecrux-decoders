# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Ferrite Engineering LLC
#
# wcxhost: the host emulator (testing standard §5). wcxhost_core holds
# everything but main() so the tests can drive it directly.

add_library(wcxhost_core STATIC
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
