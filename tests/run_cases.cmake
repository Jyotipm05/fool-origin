# Runs the cases of one test group and reports every case that fails, not just the first.
#
#   cmake -DFOOLC=<foolc> -DSOURCE_DIR=<repo> -DBINARY_DIR=<build> -DCASES=<group>.txt [-DONLY=<regex>] -P run_cases.cmake
#
# CMakeLists.txt writes <build>/test_cases/<group>.txt at configure time, one case per line, fields separated by a tab:
#
#   kind <TAB> name <TAB> command <TAB> extra
#
# `command` is the program and its arguments joined with "@@" (@FOOLC@, @CMAKE@, @SOURCE@ and @BINARY@ are replaced).
# `;`, `[` and `]` are stored as @SEMI@, @LB@ and @RB@ so that nothing here can mistake them for list syntax, and an
# empty field is @NONE@. The kinds:
#
#   ok      the command exits with 0, and when `extra` is a regex, its output (stdout and stderr) matches it
#   fail    the command is rejected: a plain non-zero exit (not a crash or a signal) and its output matches `extra`;
#           the case then passes, so a rejection is a pass for ctest, CLion and CI
#   golden  the command exits with 0 and its stdout equals the file named by `extra`
#
# -DONLY=<regex> runs just the cases whose name matches, for example `-DONLY=types/generics`.

cmake_minimum_required(VERSION 3.20)

foreach(REQUIRED FOOLC SOURCE_DIR BINARY_DIR CASES)
    if(NOT DEFINED ${REQUIRED})
        message(FATAL_ERROR "${REQUIRED} is not set")
    endif()
endforeach()

function(decode OUT TEXT)
    string(REPLACE "@SEMI@" ";" TEXT "${TEXT}")
    string(REPLACE "@LB@" "[" TEXT "${TEXT}")
    string(REPLACE "@RB@" "]" TEXT "${TEXT}")
    if(TEXT STREQUAL "@NONE@")
        set(TEXT "")
    endif()
    set(${OUT} "${TEXT}" PARENT_SCOPE)
endfunction()

# With FOOL_CASES_SANDBOX set (the packages group), the cases run on a fresh copy of the fixtures in that folder, which takes
# the place of the source folder: relative paths stay the same and nothing is written into the project.
if(DEFINED ENV{FOOL_CASES_SANDBOX})
    set(SANDBOX "$ENV{FOOL_CASES_SANDBOX}")
    # the fixtures also reach into tests/programs (shared packages) and stdlib
    foreach(PART tests/project tests/programs stdlib)
        get_filename_component(PARENT "${SANDBOX}/${PART}" DIRECTORY)
        file(REMOVE_RECURSE "${SANDBOX}/${PART}")
        file(COPY "${SOURCE_DIR}/${PART}" DESTINATION "${PARENT}" PATTERN ".fool_build" EXCLUDE)
    endforeach()
    set(SOURCE_DIR "${SANDBOX}")
    unset(ENV{FOOL_CASES_SANDBOX})
endif()

file(READ "${CASES}" TEXT)
string(REPLACE "\n" ";" LINES "${TEXT}")

set(TOTAL 0)
set(FAILED 0)
set(REPORT "")

function(fail_case NAME WHY)
    math(EXPR count "${FAILED} + 1")
    set(FAILED ${count} PARENT_SCOPE)
    set(REPORT "${REPORT}\n=== ${NAME}\n${WHY}\n" PARENT_SCOPE)
endfunction()

foreach(LINE IN LISTS LINES)
    if(LINE STREQUAL "")
        continue()
    endif()
    string(REPLACE "\t" ";" FIELDS "${LINE}")
    list(GET FIELDS 0 KIND)
    list(GET FIELDS 1 NAME)
    list(GET FIELDS 2 COMMAND_TEXT)
    list(GET FIELDS 3 EXTRA)
    decode(NAME "${NAME}")
    decode(COMMAND_TEXT "${COMMAND_TEXT}")
    decode(EXTRA "${EXTRA}")
    if(DEFINED ONLY AND NOT NAME MATCHES "${ONLY}")
        continue()
    endif()
    math(EXPR TOTAL "${TOTAL} + 1")

    string(REPLACE "@FOOLC@" "${FOOLC}" COMMAND_TEXT "${COMMAND_TEXT}")
    string(REPLACE "@CMAKE@" "${CMAKE_COMMAND}" COMMAND_TEXT "${COMMAND_TEXT}")
    string(REPLACE "@SOURCE@" "${SOURCE_DIR}" COMMAND_TEXT "${COMMAND_TEXT}")
    string(REPLACE "@BINARY@" "${BINARY_DIR}" COMMAND_TEXT "${COMMAND_TEXT}")
    string(REPLACE "@SOURCE@" "${SOURCE_DIR}" EXTRA "${EXTRA}")
    string(REPLACE "@@" ";" COMMAND_LIST "${COMMAND_TEXT}")

    execute_process(COMMAND ${COMMAND_LIST}
                    WORKING_DIRECTORY "${SOURCE_DIR}"
                    OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE STATUS ENCODING UTF-8)
    set(OUTPUT "${OUT}${ERR}")
    set(WHAT "${COMMAND_TEXT}")
    string(REPLACE "@@" " " WHAT "${WHAT}")

    if(KIND STREQUAL "ok")
        if(NOT STATUS STREQUAL "0")
            fail_case("${NAME}" "failed (${STATUS}): ${WHAT}\n${OUTPUT}")
        elseif(NOT EXTRA STREQUAL "" AND NOT OUTPUT MATCHES "${EXTRA}")
            fail_case("${NAME}" "the output does not match\n  ${EXTRA}\n--- output of ${WHAT}\n${OUTPUT}")
        endif()
    elseif(KIND STREQUAL "fail")
        if(NOT STATUS MATCHES "^[0-9]+$")
            fail_case("${NAME}" "crashed or was killed (${STATUS}) instead of reporting an error: ${WHAT}\n${OUTPUT}")
        elseif(STATUS EQUAL 0)
            fail_case("${NAME}" "succeeded, but a rejection was expected: ${WHAT}\n${OUTPUT}")
        elseif(STATUS GREATER 127)
            fail_case("${NAME}" "exited with ${STATUS}, which looks like a crash: ${WHAT}\n${OUTPUT}")
        elseif(NOT OUTPUT MATCHES "${EXTRA}")
            fail_case("${NAME}" "failed (exit ${STATUS}) but the output does not match\n  ${EXTRA}\n--- output of ${WHAT}\n${OUTPUT}")
        endif()
    elseif(KIND STREQUAL "golden")
        file(READ "${EXTRA}" WANTED)
        string(REPLACE "\r\n" "\n" ACTUAL "${OUT}")
        string(REPLACE "\r\n" "\n" WANTED "${WANTED}")
        if(NOT STATUS STREQUAL "0")
            fail_case("${NAME}" "failed (${STATUS}): ${WHAT}\n${OUTPUT}")
        elseif(NOT ACTUAL STREQUAL WANTED)
            fail_case("${NAME}" "the output differs from ${EXTRA}\n--- expected\n${WANTED}\n--- actual\n${ACTUAL}")
        endif()
    else()
        fail_case("${NAME}" "unknown case kind '${KIND}'")
    endif()
endforeach()

if(TOTAL EQUAL 0)
    message(FATAL_ERROR "no case ran (${CASES})")
endif()
if(FAILED GREATER 0)
    message(FATAL_ERROR "${FAILED} of ${TOTAL} case(s) failed:\n${REPORT}")
endif()
message(STATUS "${TOTAL} case(s) passed")
