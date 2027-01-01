# UTF-8 through a real (pseudo) console on Windows: what a program writes is shown as the same characters, and what is typed
# arrives as UTF-8. ctest runs programs on pipes, so tests/console/conpty_run.cpp puts them in a ConPTY instead.
#
#   cmake -DFOOLC=<foolc> -DCONPTY=<conpty_run> -DSOURCE_DIR=<repo> -DWORK_DIR=<scratch> -P console_utf8.cmake

cmake_minimum_required(VERSION 3.20)

foreach(REQUIRED FOOLC CONPTY SOURCE_DIR WORK_DIR)
    if(NOT DEFINED ${REQUIRED})
        message(FATAL_ERROR "${REQUIRED} is not set")
    endif()
endforeach()
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

foreach(PROGRAM output input)
    execute_process(COMMAND "${FOOLC}" --build "${SOURCE_DIR}/tests/console/${PROGRAM}.fo" -o "${WORK_DIR}/${PROGRAM}.exe"
                    WORKING_DIRECTORY "${SOURCE_DIR}" OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
    if(NOT RC EQUAL 0)
        message(FATAL_ERROR "building ${PROGRAM}.fo failed:\n${OUT}${ERR}")
    endif()
endforeach()

# run(<program> <typed bytes or ""> <expected exit code> <expected text...>): every expected text appears in what the console showed
function(run PROGRAM TYPED EXIT_CODE)
    set(ARGS "${WORK_DIR}/${PROGRAM}.exe")
    if(NOT TYPED STREQUAL "")
        file(WRITE "${WORK_DIR}/typed.txt" "${TYPED}")
        list(APPEND ARGS "${WORK_DIR}/typed.txt")
    endif()
    # ENCODING UTF-8: conpty_run prints UTF-8; by default CMake on Windows would read it in the console's code page
    execute_process(COMMAND "${CONPTY}" ${ARGS} OUTPUT_VARIABLE SHOWN RESULT_VARIABLE RC ENCODING UTF-8)
    if(NOT RC EQUAL EXIT_CODE)
        message(FATAL_ERROR "${PROGRAM}: exit code ${RC}, expected ${EXIT_CODE}; the console showed:\n${SHOWN}")
    endif()
    foreach(TEXT ${ARGN})
        string(FIND "${SHOWN}" "${TEXT}" AT)
        if(AT EQUAL -1)
            message(FATAL_ERROR "${PROGRAM}: the console did not show '${TEXT}'; it showed:\n${SHOWN}")
        endif()
    endforeach()
endfunction()

run(output "" 0 "héllo wörld — 日本語 ✓ 😀" "split: € ok" "bad: a�b�c")
run(input "añ€😀b\r" 11 "añ€😀b")                          # 1 + 2 + 3 + 4 + 1 bytes
string(ASCII 26 CTRL_Z)
run(input "${CTRL_Z}\r" 100)
message(STATUS "console UTF-8: output, input and Ctrl+Z pass")
