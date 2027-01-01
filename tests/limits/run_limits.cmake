# Inputs at the edges of what the compiler accepts. They are generated here, at test time, instead of being committed: some are
# hundreds of kilobytes of brackets.
#
#   cmake -DFOOLC=<foolc> -DWORK=<folder> -DCASE=<name> -P run_limits.cmake
#
# Cases:
#   long_chain     `0 + 1 + 1 + ...` with 5000 terms goes through every pass (it crashed the compiler at 3000)
#   deep_parens    5000 nested brackets, likewise
#   deep_blocks    2000 nested `if` blocks, likewise
#   too_deep       20000 nested brackets: one error naming the limit, no crash and no cascade of errors
#   too_long       a chain of 20000 terms: the same error (a chain nests as deeply as brackets do)
#   bom            a file that starts with a UTF-8 byte order mark is read like one without it

cmake_minimum_required(VERSION 3.20)

foreach(REQUIRED FOOLC WORK CASE)
    if(NOT DEFINED ${REQUIRED})
        message(FATAL_ERROR "${REQUIRED} is not set")
    endif()
endforeach()

file(MAKE_DIRECTORY "${WORK}")
set(FILE "${WORK}/${CASE}.fl")

# `text` repeated `count` times.
function(repeat OUT TEXT COUNT)
    set(result "")
    set(chunk "${TEXT}")
    set(n ${COUNT})
    while(n GREATER 0)   # doubling: a few dozen string operations instead of thousands
        math(EXPR bit "${n} % 2")
        if(bit EQUAL 1)
            string(APPEND result "${chunk}")
        endif()
        string(APPEND chunk "${chunk}")
        math(EXPR n "${n} / 2")
    endwhile()
    set(${OUT} "${result}" PARENT_SCOPE)
endfunction()

function(main_returning OUT EXPRESSION)
    set(${OUT} "// limits\n\nfn main() -> i32 {\n    return ${EXPRESSION};\n}\n" PARENT_SCOPE)
endfunction()

if(CASE STREQUAL "long_chain")
    repeat(terms " + 1" 5000)
    main_returning(SOURCE "0${terms}")
    set(EXPECT_OK TRUE)
elseif(CASE STREQUAL "deep_parens")
    repeat(open "(" 5000)
    repeat(close ")" 5000)
    main_returning(SOURCE "${open}7${close}")
    set(EXPECT_OK TRUE)
elseif(CASE STREQUAL "deep_blocks")
    repeat(open "if (true) { " 2000)
    repeat(close " }" 2000)
    set(SOURCE "// limits\n\nfn main() -> i32 {\n    ${open}return 1;${close}\n    return 0;\n}\n")
    set(EXPECT_OK TRUE)
elseif(CASE STREQUAL "too_deep")
    repeat(open "(" 20000)
    repeat(close ")" 20000)
    main_returning(SOURCE "${open}7${close}")
    set(EXPECT_OK FALSE)
elseif(CASE STREQUAL "too_long")
    repeat(terms " + 1" 20000)
    main_returning(SOURCE "0${terms}")
    set(EXPECT_OK FALSE)
elseif(CASE STREQUAL "bom")
    string(ASCII 239 187 191 BOM)
    set(SOURCE "${BOM}// limits\n\nfn main() -> i32 {\n    return 0;\n}\n")
    set(EXPECT_OK TRUE)
else()
    message(FATAL_ERROR "unknown case '${CASE}'")
endif()
file(WRITE "${FILE}" "${SOURCE}")

# --emit-llvm runs every pass the compiler has (check, HIR, drops, MIR, LLVM IR) without needing clang.
execute_process(COMMAND "${FOOLC}" --emit-llvm "${FILE}" OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
set(LOG "${ERR}")
if(NOT RC MATCHES "^[0-9]+$" OR RC GREATER 127)
    message(FATAL_ERROR "${CASE}: foolc crashed (${RC}):\n${LOG}")
endif()

if(EXPECT_OK)
    if(NOT RC EQUAL 0)
        message(FATAL_ERROR "${CASE}: foolc failed (${RC}):\n${LOG}")
    endif()
    if(OUT MATCHES "; not emitted: main")
        message(FATAL_ERROR "${CASE}: main was not emitted:\n${OUT}")
    endif()
else()
    if(RC EQUAL 0)
        message(FATAL_ERROR "${CASE}: foolc accepted it, but the nesting limit should reject it")
    endif()
    if(NOT LOG MATCHES "nested more than [0-9]+ levels deep")
        message(FATAL_ERROR "${CASE}: expected the nesting-limit error in:\n${LOG}")
    endif()
    string(REGEX MATCHALL "error[^:]*:" ERRORS "${LOG}")
    list(LENGTH ERRORS ERROR_COUNT)
    if(NOT ERROR_COUNT EQUAL 1)
        message(FATAL_ERROR "${CASE}: expected exactly one error, found ${ERROR_COUNT}:\n${LOG}")
    endif()
endif()
message(STATUS "${CASE}: ok")
