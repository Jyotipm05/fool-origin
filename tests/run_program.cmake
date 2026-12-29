# Builds a Fool program with `foolc --build`, runs it and checks its exit status and output.
#
#   cmake -DFOOLC=<foolc> -DINPUT=<file.fl> -DWORK=<dir> [-DCLANG=<clang>] [-DNAME=<executable name>] [-DBUILD=<path>] -P run_program.cmake
#
# INPUT is the entry file: the modules it imports are built with it. BUILD, when given, is what `foolc --build` is handed
# instead (a project folder, whose `[package] main_file` must be INPUT); the expectations are still read from INPUT.
#
# The expectations are comments in the source:
#   // expect-exit: <n>          the exit status of the program (default 0)
#   // expect-abort: <text>      the program must abort (a panic of the standard library) with `text` on its error output
#   // expect-input: <text>      what the program reads from its standard input (`\n`, `\r` and `\t` as below); several lines are joined
#   // expect-output: <text>     one line of its output; `\n` stands for a newline and `\t` for a tab. Several lines are joined in order.
#   // build-flags: <flags>      more flags for `foolc --build`, separated by spaces (`--release` for a program timed by its test)

cmake_minimum_required(VERSION 3.20)

foreach(REQUIRED FOOLC INPUT WORK)
    if(NOT DEFINED ${REQUIRED})
        message(FATAL_ERROR "${REQUIRED} is not set")
    endif()
endforeach()

if(NOT DEFINED NAME)
    get_filename_component(NAME "${INPUT}" NAME_WE)
endif()
file(MAKE_DIRECTORY "${WORK}")
set(EXE "${WORK}/${NAME}${CMAKE_EXECUTABLE_SUFFIX}")
file(REMOVE "${EXE}")

file(STRINGS "${INPUT}" LINES ENCODING UTF-8)
set(WANT_EXIT 0)
set(WANT_OUTPUT "")
set(WANT_INPUT "")
set(HAS_INPUT FALSE)
set(WANT_ABORT FALSE)
set(WANT_ABORT_TEXT "")
set(BUILD_FLAGS "")
foreach(LINE ${LINES})
    if(LINE MATCHES "^// build-flags: *(.*)$")
        separate_arguments(MORE_FLAGS UNIX_COMMAND "${CMAKE_MATCH_1}")
        list(APPEND BUILD_FLAGS ${MORE_FLAGS})
    elseif(LINE MATCHES "^// expect-exit: *(-?[0-9]+)")
        set(WANT_EXIT "${CMAKE_MATCH_1}")
    elseif(LINE MATCHES "^// expect-abort: ?(.*)$")
        set(WANT_ABORT TRUE)
        set(WANT_ABORT_TEXT "${CMAKE_MATCH_1}")
    elseif(LINE MATCHES "^// expect-input: ?(.*)$")
        set(HAS_INPUT TRUE)
        string(APPEND WANT_INPUT "${CMAKE_MATCH_1}")
    elseif(LINE MATCHES "^// expect-output: ?(.*)$")
        string(APPEND WANT_OUTPUT "${CMAKE_MATCH_1}")
    endif()
endforeach()
string(REPLACE "\\n" "\n" WANT_OUTPUT "${WANT_OUTPUT}")
string(REPLACE "\\t" "\t" WANT_OUTPUT "${WANT_OUTPUT}")
string(REPLACE "\\n" "\n" WANT_INPUT "${WANT_INPUT}")
string(REPLACE "\\r" "\r" WANT_INPUT "${WANT_INPUT}")
string(REPLACE "\\t" "\t" WANT_INPUT "${WANT_INPUT}")
set(INPUT_ARGS "")
if(HAS_INPUT)
    file(WRITE "${WORK}/${NAME}.stdin" "${WANT_INPUT}")
    set(INPUT_ARGS INPUT_FILE "${WORK}/${NAME}.stdin")
endif()

set(CLANG_ARGS "")
if(DEFINED CLANG AND NOT CLANG STREQUAL "")
    set(CLANG_ARGS --clang "${CLANG}")
endif()

# ENCODING UTF-8: on Windows execute_process otherwise decodes the output with the console code page (AUTO),
# which turns the UTF-8 bytes the programs write into mojibake before they are compared.
if(NOT DEFINED BUILD)
    set(BUILD "${INPUT}")
endif()
execute_process(COMMAND "${FOOLC}" -q --build ${BUILD_FLAGS} ${CLANG_ARGS} "${BUILD}" -o "${EXE}"
                OUTPUT_VARIABLE BUILD_OUT ERROR_VARIABLE BUILD_ERR RESULT_VARIABLE BUILD_RC ENCODING UTF-8)
if(NOT BUILD_RC EQUAL 0)
    message(FATAL_ERROR "foolc --build failed (${BUILD_RC}) on ${BUILD}:\n${BUILD_OUT}${BUILD_ERR}")
endif()

execute_process(COMMAND "${EXE}" ${INPUT_ARGS} WORKING_DIRECTORY "${WORK}" OUTPUT_VARIABLE RUN_OUT ERROR_VARIABLE RUN_ERR RESULT_VARIABLE RUN_RC
                ENCODING UTF-8)
string(REPLACE "\r\n" "\n" RUN_OUT "${RUN_OUT}")
if(WANT_ABORT)
    # abort() ends the process with a signal (cmake reports "Child aborted"; some systems report 134, Windows 3).
    if(RUN_RC STREQUAL "0" OR (RUN_RC MATCHES "^-?[0-9]+$" AND NOT RUN_RC MATCHES "^(134|3)$"))
        message(FATAL_ERROR "${NAME}: expected the program to abort, its exit status is ${RUN_RC}\n${RUN_OUT}${RUN_ERR}")
    endif()
    string(FIND "${RUN_ERR}" "${WANT_ABORT_TEXT}" ABORT_AT)
    if(ABORT_AT EQUAL -1)
        message(FATAL_ERROR "${NAME}: the error output lacks '${WANT_ABORT_TEXT}'\n${RUN_ERR}")
    endif()
    message(STATUS "${NAME}: aborted as expected")
    return()
endif()
if(NOT RUN_RC STREQUAL "${WANT_EXIT}")
    message(FATAL_ERROR "${NAME}: exit status ${RUN_RC}, expected ${WANT_EXIT}\n${RUN_OUT}${RUN_ERR}")
endif()
if(NOT RUN_OUT STREQUAL WANT_OUTPUT)
    message(FATAL_ERROR "${NAME}: output differs\n--- expected\n${WANT_OUTPUT}\n--- actual\n${RUN_OUT}")
endif()
message(STATUS "${NAME}: exit ${RUN_RC}, output as expected")
