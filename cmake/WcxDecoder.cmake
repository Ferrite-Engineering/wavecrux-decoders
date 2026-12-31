# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Ferrite Engineering LLC
#
# wcx_add_decoder(): everything a decoder needs from the build, in one call.
# See cmake/README.md for the fixture conventions it relies on.
#
#   wcx_add_decoder(
#       NAME         <short>             # e.g. pcie_pipe -> libwcx_pcie_pipe.so
#       ID           <decoder id>        # default --decoder for golden tests
#       SOURCES      <c files...>        # the plugin, incl. its entry points
#       [UNIT_TESTS  <c files...>]       # one executable + ctest each
#       [FIXTURES_DIR <dir>]             # holds generated/ and captured/
#       [FUZZ_TARGET <c file>]           # defines LLVMFuzzerTestOneInput
#       [FUZZ_SMOKE_ONLY]                # test plugins: no CI fuzz campaign
#       [RECORDS_OUTPUT <output>]        # ABI 1.4: the output <stem>.records.json lists
#       [INCLUDE_DIRS <dirs...>])        # private include dirs for the sources
#
# Targets created (all prefixed with the short name):
#   wcx_<short>_obj    OBJECT library with the decoder sources (unit tests,
#                      the fuzz target and the replay runner link it)
#   wcx_<short>        SHARED plugin: libwcx_<short>.so / .dylib, wcx_<short>.dll
#   <short>_<test>     one executable per UNIT_TESTS entry
#   fuzz_<short>       libFuzzer executable (WCX_FUZZ=ON only). With
#                      FUZZ_SMOKE_ONLY it is named smoke_<short>: ctest's
#                      fuzz.smoke still runs it, but CI's timed campaign, which
#                      runs one matrix leg per fuzz_* (each 60 s, 30 min weekly),
#                      does not. For test plugins, which never ship, so the
#                      campaign's time goes to shipped decoders.
#   <short>_fuzz_replay  runs the fuzz target over fuzz/corpus and
#                      fuzz/regressions in every ordinary build
#
# ctest names:
#   <short>.exports                   exported symbols == the ABI entry points
#   <short>.unit.<test>               each unit test
#   <short>.golden.<kind>.<fixture>   wcxhost --check against .expected.json
#   <short>.lifecycle.<kind>.<fixture> wcxhost --lifecycle on that fixture
#   <short>.records.<kind>.<fixture>  wcxhost --records <output> --check against
#                                     .records.json, for fixtures that have one
#   <short>.fuzz.replay               corpus + regressions through the target
#   <short>.fuzz.smoke                (WCX_FUZZ) a short libFuzzer run

include_guard(GLOBAL)

set(WCX_PLUGIN_OUTPUT_DIR "${CMAKE_BINARY_DIR}/plugins")

# wcx_test_environment(<test...>)
#
# Sanitizer runtime options for every test: stop at the first report, and
# make UBSan print where.
function(wcx_test_environment)
    cmake_parse_arguments(ENV_ARG "FUZZ" "" "" ${ARGN})
    set(env "")
    if(WCX_SANITIZE OR WCX_FUZZ)
        set(asan "halt_on_error=1:abort_on_error=1:strict_string_checks=1:detect_stack_use_after_return=1")
        if(ENV_ARG_FUZZ)
            # ASan's default 256 MB free-memory quarantine alone takes a
            # libFuzzer run near -rss_limit_mb=512 (measured: 455 MB peak
            # in 30 s, 77 MB with a 16 MB quarantine).
            string(APPEND asan ":quarantine_size_mb=64")
        endif()
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            string(APPEND asan ":detect_leaks=1")
        endif()
        list(APPEND env "ASAN_OPTIONS=${asan}"
                        "UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1")
    endif()
    if(WCX_COVERAGE)
        list(APPEND env "LLVM_PROFILE_FILE=${CMAKE_BINARY_DIR}/profiles/%p-%m.profraw")
    endif()
    if(env)
        set_tests_properties(${ENV_ARG_UNPARSED_ARGUMENTS} PROPERTIES ENVIRONMENT "${env}")
    endif()
endfunction()

# wcx_test_environment([FUZZ] <test>...)
#   (above) sets sanitizer/coverage environment for tests.
#
# wcx_add_unit_test(<test-name> <exe-name> <source> <libs...>)
#   One executable from <source>, linked to <libs>, registered as <test-name>.
function(wcx_add_unit_test test_name exe_name source)
    add_executable(${exe_name} "${source}")
    target_link_libraries(${exe_name} PRIVATE ${ARGN})
    # MSVC /analyze (PREfast) covers code we ship: plugins and common/. Test
    # executables build with /W4 /WX but not /analyze, which reports C6001 on
    # realloc-grown test logs that ASan, UBSan and clang-tidy show are fine.
    if(MSVC)
        target_compile_options(${exe_name} PRIVATE /analyze-)
    endif()
    add_test(NAME ${test_name} COMMAND ${exe_name})
    wcx_test_environment(${test_name})
endfunction()

function(wcx_add_decoder)
    cmake_parse_arguments(ARG "FUZZ_SMOKE_ONLY" "NAME;ID;FIXTURES_DIR;FUZZ_TARGET;RECORDS_OUTPUT"
                          "SOURCES;UNIT_TESTS;INCLUDE_DIRS" ${ARGN})
    if(NOT ARG_NAME OR NOT ARG_ID OR NOT ARG_SOURCES)
        message(FATAL_ERROR "wcx_add_decoder: NAME, ID and SOURCES are required")
    endif()
    if(NOT ARG_NAME MATCHES "^[a-z][a-z0-9_]*$")
        message(FATAL_ERROR "wcx_add_decoder: NAME '${ARG_NAME}' must be lower_snake_case")
    endif()
    if(ARG_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "wcx_add_decoder: unknown arguments ${ARG_UNPARSED_ARGUMENTS}")
    endif()

    set(short ${ARG_NAME})
    set(obj wcx_${short}_obj)
    set(lib wcx_${short})

    # ── the plugin ──────────────────────────────────────────────────────
    add_library(${obj} OBJECT ${ARG_SOURCES})
    target_link_libraries(${obj} PUBLIC wcx_common)
    if(ARG_INCLUDE_DIRS)
        target_include_directories(${obj} PUBLIC ${ARG_INCLUDE_DIRS})
    endif()

    set(_wcx_def_source "")
    if(MSVC)
        # MSVC cannot add __declspec(dllexport) to functions the vendored ABI
        # header declares without it, so the entry points are exported by a
        # module-definition file instead (see WCX_EXPORT in export.h).
        set(_wcx_def_source "${CMAKE_CURRENT_BINARY_DIR}/${lib}.def")
        file(WRITE "${_wcx_def_source}"
            "EXPORTS\n"
            "    wavecrux_decoder_abi_version\n"
            "    wavecrux_decoder_register\n"
            "    wavecrux_decoder_plugin_name\n"
            "    wavecrux_decoder_plugin_description\n")
    endif()
    add_library(${lib} SHARED $<TARGET_OBJECTS:${obj}> ${_wcx_def_source})
    target_link_libraries(${lib} PRIVATE wcx_common)
    set_target_properties(${lib} PROPERTIES
        OUTPUT_NAME wcx_${short}
        LIBRARY_OUTPUT_DIRECTORY "${WCX_PLUGIN_OUTPUT_DIR}"
        RUNTIME_OUTPUT_DIRECTORY "${WCX_PLUGIN_OUTPUT_DIR}"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
    if(WIN32)
        set_target_properties(${lib} PROPERTIES PREFIX "")
    else()
        set_target_properties(${lib} PROPERTIES PREFIX "lib")
    endif()
    wcx_split_debug_info(${lib})

    # ── exported symbols ────────────────────────────────────────────────
    add_test(NAME ${short}.exports
             COMMAND "${Python3_EXECUTABLE}" "${WCX_SOURCE_DIR}/tools/check_exports.py"
                     --nm "${WCX_NM}" --dumpbin "${WCX_DUMPBIN}"
                     "$<TARGET_FILE:${lib}>")

    # ── unit tests ──────────────────────────────────────────────────────
    foreach(src IN LISTS ARG_UNIT_TESTS)
        get_filename_component(stem "${src}" NAME_WE)
        wcx_add_unit_test(${short}.unit.${stem} ${short}_${stem} "${src}" ${obj} wcx_common)
    endforeach()

    # ── golden and lifecycle tests through wcxhost ─────────────────────
    if(ARG_FIXTURES_DIR)
        get_filename_component(fixtures "${ARG_FIXTURES_DIR}" ABSOLUTE)
        foreach(kind IN ITEMS generated captured)
            file(GLOB vcds CONFIGURE_DEPENDS "${fixtures}/${kind}/*.vcd")
            # Globbed only so that adding a records file reconfigures.
            file(GLOB _records_files CONFIGURE_DEPENDS "${fixtures}/${kind}/*.records.json")
            list(SORT vcds)
            foreach(vcd IN LISTS vcds)
                # The fixture's own bindings, then each <stem>.<variant>.bindings.json
                # (another view of the same VCD, e.g. a link's other direction).
                get_filename_component(_dir "${vcd}" DIRECTORY)
                get_filename_component(_stem "${vcd}" NAME_WLE)
                file(GLOB _variants CONFIGURE_DEPENDS "${_dir}/${_stem}.*.bindings.json")
                list(SORT _variants)
                set(_names "")
                foreach(_vb IN LISTS _variants)
                    get_filename_component(_vname "${_vb}" NAME)
                    string(REGEX REPLACE "^${_stem}\\.(.+)\\.bindings\\.json$" "\\1" _v "${_vname}")
                    list(APPEND _names "${_v}")
                endforeach()
                foreach(_v IN ITEMS "" ${_names})
                    wcx_add_fixture_tests(${short} ${lib} ${ARG_ID} ${kind} "${vcd}" ${_v})
                    if(ARG_RECORDS_OUTPUT)
                        wcx_add_records_test(${short} ${lib} ${ARG_ID} ${kind} "${vcd}"
                                             ${ARG_RECORDS_OUTPUT} ${_v})
                    endif()
                endforeach()
            endforeach()
        endforeach()
    endif()

    # ── fuzzing ─────────────────────────────────────────────────────────
    if(ARG_FUZZ_TARGET)
        get_filename_component(fuzz_src "${ARG_FUZZ_TARGET}" ABSOLUTE)
        get_filename_component(fuzz_dir "${fuzz_src}" DIRECTORY)
        file(GLOB replay_inputs CONFIGURE_DEPENDS
             "${fuzz_dir}/corpus/*" "${fuzz_dir}/regressions/*")
        list(SORT replay_inputs)

        add_executable(${short}_fuzz_replay "${fuzz_src}")
        target_link_libraries(${short}_fuzz_replay PRIVATE ${obj} wcx_common wcx_fuzz_replay_main)
        add_test(NAME ${short}.fuzz.replay COMMAND ${short}_fuzz_replay ${replay_inputs})
        wcx_test_environment(${short}.fuzz.replay)

        if(WCX_FUZZ)
            set(fuzz_exe fuzz_${short})
            if(ARG_FUZZ_SMOKE_ONLY)
                set(fuzz_exe smoke_${short})
            endif()
            add_executable(${fuzz_exe} "${fuzz_src}")
            target_link_libraries(${fuzz_exe} PRIVATE ${obj} wcx_common wcx_fuzz_driver)
            target_link_options(${fuzz_exe} PRIVATE -fsanitize=fuzzer)
            # libFuzzer writes new inputs into its FIRST corpus directory, so
            # that one is in the build tree; the checked-in corpus and
            # regressions are read-only seeds after it.
            set(work_corpus "${CMAKE_CURRENT_BINARY_DIR}/fuzz_${short}_corpus")
            file(MAKE_DIRECTORY "${work_corpus}")
            set(corpus_dirs "${work_corpus}")
            foreach(d IN ITEMS corpus regressions)
                if(IS_DIRECTORY "${fuzz_dir}/${d}")
                    list(APPEND corpus_dirs "${fuzz_dir}/${d}")
                endif()
            endforeach()
            add_test(NAME ${short}.fuzz.smoke
                     COMMAND ${fuzz_exe} -runs=5000 -rss_limit_mb=512 -timeout=5
                             "-artifact_prefix=${CMAKE_CURRENT_BINARY_DIR}/" ${corpus_dirs})
            wcx_test_environment(FUZZ ${short}.fuzz.smoke)
        endif()
    endif()
endfunction()

# wcx_add_fixture_tests(<short> <lib target> <decoder id> <kind> <vcd> [<variant>])
#
# One golden and one lifecycle test for a fixture. The fixture's siblings
# <stem>.bindings.json and <stem>.expected.json must exist; with <variant>,
# <stem>.<variant>.bindings.json and <stem>.<variant>.expected.json, and the
# tests are named <...>.<stem>.<variant>. The golden test
# compares in canonical order (wcxhost --sort): an expected file lists the
# transactions, not the order a decoder emits overlapping ones in. The
# lifecycle test compares the plugin against itself and keeps emission order.
function(wcx_add_fixture_tests short lib id kind vcd)
    get_filename_component(dir "${vcd}" DIRECTORY)
    get_filename_component(file_stem "${vcd}" NAME_WLE)
    set(stem "${file_stem}")
    if(ARGN)
        set(stem "${file_stem}.${ARGN}")
    endif()
    set(bindings "${dir}/${stem}.bindings.json")
    set(expected "${dir}/${stem}.expected.json")
    foreach(f IN ITEMS "${bindings}" "${expected}")
        if(NOT EXISTS "${f}")
            message(FATAL_ERROR "wcx: fixture ${vcd} has no sibling ${f} (see cmake/README.md)")
        endif()
    endforeach()
    set(common_args --plugin "$<TARGET_FILE:${lib}>" --decoder "${id}"
                    --vcd "${vcd}" --bindings "${bindings}")
    add_test(NAME ${short}.golden.${kind}.${stem}
             COMMAND wcxhost ${common_args} --sort --check "${expected}")
    add_test(NAME ${short}.lifecycle.${kind}.${stem}
             COMMAND wcxhost ${common_args} --lifecycle)
    wcx_test_environment(${short}.golden.${kind}.${stem} ${short}.lifecycle.${kind}.${stem})
endfunction()

# wcx_add_chain_test(<test name> <chain file> [RECORDS <stage id>] [CHECK <file>]
#                    [PASS_REGULAR_EXPRESSION <regex>] [ARGS <wcxhost args...>])
#
# ABI 1.4: `wcxhost --chain` over a checked-in chain file (wcxhost's chain.c
# has the format). In the file, a "plugin" of "@<target>@" (for example
# "@wcx_pcie@") names a plugin built here; the test runs a copy of the file
# with each replaced by that target's path. The file's "vcd" is relative to
# the file. With CHECK the printed transactions (or, with RECORDS, that
# stage's records) must equal the file, in emission order; with
# PASS_REGULAR_EXPRESSION the output must match it (for refused chains).
function(wcx_add_chain_test name chain)
    cmake_parse_arguments(ARG "" "RECORDS;CHECK;PASS_REGULAR_EXPRESSION" "ARGS" ${ARGN})
    get_filename_component(chain "${chain}" ABSOLUTE)
    get_filename_component(chain_dir "${chain}" DIRECTORY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${chain}")
    file(READ "${chain}" text)
    string(REGEX MATCHALL "\"@[a-z][a-z0-9_]*@\"" refs "${text}")
    list(REMOVE_DUPLICATES refs)
    foreach(ref IN LISTS refs)
        string(REGEX REPLACE "^\"@(.*)@\"$" "\\1" target "${ref}")
        string(REPLACE "${ref}" "\"$<TARGET_FILE:${target}>\"" text "${text}")
    endforeach()
    set(args "")
    string(JSON vcd ERROR_VARIABLE no_vcd GET "${text}" vcd)
    if(NOT no_vcd)
        get_filename_component(vcd "${vcd}" ABSOLUTE BASE_DIR "${chain_dir}")
        list(APPEND args --vcd "${vcd}")
    endif()
    if(ARG_RECORDS)
        list(APPEND args --records "${ARG_RECORDS}")
    endif()
    if(ARG_CHECK)
        list(APPEND args --check "${ARG_CHECK}")
    endif()
    list(APPEND args ${ARG_ARGS})
    set(built "${CMAKE_CURRENT_BINARY_DIR}/chains/${name}-$<CONFIG>.chain.json")
    file(GENERATE OUTPUT "${built}" CONTENT "${text}")
    add_test(NAME ${name} COMMAND wcxhost --chain "${built}" ${args})
    if(ARG_PASS_REGULAR_EXPRESSION)
        set_tests_properties(${name} PROPERTIES
            PASS_REGULAR_EXPRESSION "${ARG_PASS_REGULAR_EXPRESSION}")
    endif()
    wcx_test_environment(${name})
endfunction()

# wcx_add_records_test(<short> <lib target> <decoder id> <kind> <vcd> <output> [<variant>])
#
# ABI 1.4: when the fixture has a sibling <stem>.records.json (the records of
# <output>, from a source other than the plugin), `wcxhost --records <output>`
# must print exactly it: records in host order with exact femtosecond times.
# With <variant>, <stem>.<variant>.records.json and its bindings.
function(wcx_add_records_test short lib id kind vcd output)
    get_filename_component(dir "${vcd}" DIRECTORY)
    get_filename_component(file_stem "${vcd}" NAME_WLE)
    set(stem "${file_stem}")
    if(ARGN)
        set(stem "${file_stem}.${ARGN}")
    endif()
    set(records "${dir}/${stem}.records.json")
    if(NOT EXISTS "${records}")
        return()
    endif()
    add_test(NAME ${short}.records.${kind}.${stem}
             COMMAND wcxhost --plugin "$<TARGET_FILE:${lib}>" --decoder "${id}" --vcd "${vcd}"
                     --bindings "${dir}/${stem}.bindings.json" --records "${output}"
                     --check "${records}")
    wcx_test_environment(${short}.records.${kind}.${stem})
endfunction()
