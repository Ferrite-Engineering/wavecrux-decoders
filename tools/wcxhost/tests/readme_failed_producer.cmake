# SPDX-License-Identifier: Apache-2.0
# Copyright 2027 Ferrite Engineering LLC
#
# cmake -DREADME=<tools/wcxhost/README.md> -P readme_failed_producer.cmake
#
# The README ships in every release archive, so it is the only place a user
# learns why a chain reader printed nothing. Its failed-producer sentence must
# name every cause chain.c's completeness check counts (create returned NULL,
# a call's error, a record that broke the contract) and say that the broken
# record ends wcxhost with exit status 3. The violating_producer chain test
# exercises that last cause.

if(NOT DEFINED README)
    message(FATAL_ERROR "pass -DREADME=<path to tools/wcxhost/README.md>")
endif()
file(READ "${README}" _text)
# Markdown wraps lines anywhere; compare on single spaces.
string(REGEX REPLACE "[ \t\r\n]+" " " _text "${_text}")

string(FIND "${_text}" "When a producer fails (" _start)
if(_start LESS 0)
    message(FATAL_ERROR "${README}: no \"When a producer fails (\" sentence")
endif()
string(SUBSTRING "${_text}" ${_start} -1 _rest)
string(FIND "${_rest}" "did not finish." _end)
if(_end LESS 0)
    message(FATAL_ERROR "${README}: the failed-producer sentence does not end with \"did not finish.\"")
endif()
string(SUBSTRING "${_rest}" 0 ${_end} _sentence)

set(_missing "")
foreach(_phrase IN ITEMS
        "its create returns NULL"
        "`feed`"
        "`flush`"
        "`drain_records` call returns an error"
        "a record it hands over breaks the ABI contract"
        "exit status 3")
    string(FIND "${_sentence}" "${_phrase}" _at)
    if(_at LESS 0)
        list(APPEND _missing "${_phrase}")
    endif()
endforeach()
if(_missing)
    list(JOIN _missing "; " _list)
    message(FATAL_ERROR "${README}: the failed-producer sentence does not name: ${_list}\n  sentence: ${_sentence}")
endif()
message(STATUS "failed-producer sentence names every cause")
