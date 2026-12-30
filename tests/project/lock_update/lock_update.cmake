# PK6 and PK7: checksums in fool.lock, and updating one package of a diamond.
#   cmake -DFOOLC=<foolc> -DWORK=<scratch folder> -P lock_update.cmake
# app -> left, right; left and right -> shapes. The 1.0.0 copies are locked first, then 1.1.0 copies are installed:
# left 1.1.0 needs shapes ^1.1, right 1.1.0 does not.
set(PROJECT "${WORK}/diamond")
file(REMOVE_RECURSE "${PROJECT}")
file(WRITE "${PROJECT}/fool.toml" "[package]\nname = \"app\"\n\n[dependencies]\nleft = \"1\"\nright = \"1\"\n")
file(WRITE "${PROJECT}/src/main.fo" "pub fn run() -> i32 {\n    return 0;\n}\n")

function(install NAME VERSION REQUIRES)
    set(DIR "${PROJECT}/packages/${NAME}@${VERSION}")
    set(TEXT "[package]\nname = \"${NAME}\"\nversion = \"${VERSION}\"\nexport = [\"api\"]\n")
    if(REQUIRES)
        string(APPEND TEXT "\n[dependencies]\nshapes = \"${REQUIRES}\"\n")
    endif()
    file(WRITE "${DIR}/fool.toml" "${TEXT}")
    file(WRITE "${DIR}/lib/api.fo" "pub fn ${NAME}_value() -> i32 {\n    return 1;\n}\n")
endfunction()

function(run)
    execute_process(COMMAND "${FOOLC}" --project -I "${PROJECT}" ${ARGN} WORKING_DIRECTORY "${WORK}"
                    OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
    set(LOG "${OUT}${ERR}" PARENT_SCOPE)
    set(RC "${RC}" PARENT_SCOPE)
    file(READ "${PROJECT}/fool.lock" LOCK)
    string(REPLACE "\r" "" LOCK "${LOCK}")
    set(LOCK "${LOCK}" PARENT_SCOPE)
endfunction()

function(expect WHAT)   # expect(<what> [OK|FAIL] [LOG <regex>]... [LOCK <regex>]... [NOLOG <regex>]...)
    cmake_parse_arguments(E "OK;FAIL" "" "LOG;LOCK;NOLOG" ${ARGN})
    if(E_OK AND NOT RC EQUAL 0)
        message(FATAL_ERROR "${WHAT}: foolc failed\n${LOG}")
    endif()
    if(E_FAIL AND RC EQUAL 0)
        message(FATAL_ERROR "${WHAT}: foolc succeeded\n${LOG}")
    endif()
    foreach(PATTERN IN LISTS E_LOG)
        if(NOT LOG MATCHES "${PATTERN}")
            message(FATAL_ERROR "${WHAT}: the output does not match\n  ${PATTERN}\n--- output\n${LOG}")
        endif()
    endforeach()
    foreach(PATTERN IN LISTS E_NOLOG)
        if(LOG MATCHES "${PATTERN}")
            message(FATAL_ERROR "${WHAT}: the output should not match\n  ${PATTERN}\n--- output\n${LOG}")
        endif()
    endforeach()
    foreach(PATTERN IN LISTS E_LOCK)
        if(NOT LOCK MATCHES "${PATTERN}")
            message(FATAL_ERROR "${WHAT}: fool.lock does not match\n  ${PATTERN}\n--- fool.lock\n${LOCK}")
        endif()
    endforeach()
endfunction()

set(LEFT_10 "\\[package.left\\]\nversion = \"1.0.0\"")
set(LEFT_11 "\\[package.left\\]\nversion = \"1.1.0\"")
set(RIGHT_10 "\\[package.right\\]\nversion = \"1.0.0\"")
set(RIGHT_11 "\\[package.right\\]\nversion = \"1.1.0\"")
set(SHAPES_10 "\\[package.shapes\\]\nversion = \"1.0.0\"")
set(SHAPES_11 "\\[package.shapes\\]\nversion = \"1.1.0\"")

# 1. The first lock records a checksum for every installed package.
install(left 1.0.0 "1")
install(right 1.0.0 "1")
install(shapes 1.0.0 "")
run()
expect("first lock" OK LOCK "${LEFT_10}\nsource = \"installed\"\nchecksum = \"sha256:[0-9a-f]+\"" "${SHAPES_10}")

# 2. Newer copies are installed: the locked versions are kept.
install(left 1.1.0 "^1.1")
install(right 1.1.0 "1")
install(shapes 1.1.0 "")
run()
expect("newer copies installed" OK LOCK "${LEFT_10}" "${RIGHT_10}" "${SHAPES_10}" NOLOG "updated")

# 3. Updating one package moves only it.
run(--update-lock=right)
expect("update right" OK LOG "note: updated right 1.0.0 -> 1.1.0" NOLOG "updated (left|shapes)" LOCK "${LEFT_10}" "${RIGHT_11}" "${SHAPES_10}")

# 4. Updating left moves shapes with it, and says why.
run(--update-lock=left)
expect("update left" OK LOG "updated left 1.0.0 -> 1.1.0" "updated shapes 1.0.0 -> 1.1.0 .required by left." LOCK "${LEFT_11}" "${RIGHT_11}" "${SHAPES_11}")

# 5. --precise picks the version; what still fits stays.
run(--update-lock=left --precise 1.0.0)
expect("precise" OK LOG "updated left 1.1.0 -> 1.0.0" NOLOG "updated shapes" LOCK "${LEFT_10}" "${SHAPES_11}")
run(--update-lock=left --precise 9.9.9)
expect("precise, not installed" FAIL LOG "--precise 9.9.9: no installed copy of 'left' has that version .installed: [0-9., ]+.")
run(--update-lock=nope)
expect("unknown package" FAIL LOG "--update-lock=nope: 'nope' is not a package of this build")

# 6. Editing an installed package stops the next run, naming the files; --update-lock=shapes accepts the change.
file(APPEND "${PROJECT}/packages/shapes@1.1.0/lib/api.fo" "pub fn added() -> i32 {\n    return 2;\n}\n")
file(WRITE "${PROJECT}/packages/shapes@1.1.0/lib/extra.fo" "pub fn extra() -> i32 {\n    return 3;\n}\n")
run()
expect("edited package" FAIL LOG "error\\[L0107\\]: package 'shapes' 1.1.0 in '[^']*shapes@1.1.0' does not match its checksum in fool.lock; changed: lib/api.fo; added: lib/extra.fo. Undo the change, or accept it with `foolc --update-lock=shapes`")
run(--locked)
expect("edited package, --locked" FAIL LOG "L0107")
run(--update-lock=shapes)
expect("accepted" OK NOLOG "L0107")
run(--locked)
expect("accepted, --locked" OK NOLOG "L0107")

# 7. Line ends do not count: the same file with its line ends turned (CRLF <-> LF, as a checkout may) has the same checksum.
set(API "${PROJECT}/packages/left@1.0.0/lib/api.fo")
file(READ "${API}" BEFORE HEX)
file(READ "${API}" BODY)
string(REPLACE "\r" "" BODY "${BODY}")
if(BEFORE MATCHES "0d0a")
    file(CONFIGURE OUTPUT "${API}" CONTENT "${BODY}" @ONLY NEWLINE_STYLE LF)
else()
    file(CONFIGURE OUTPUT "${API}" CONTENT "${BODY}" @ONLY NEWLINE_STYLE CRLF)
endif()
file(READ "${API}" AFTER HEX)
if(AFTER STREQUAL BEFORE)
    message(FATAL_ERROR "CRLF: the test did not change the line ends")
endif()
run(--locked)
expect("CRLF" OK NOLOG "L0107")

# 8. A lock written before checksums is still valid under --locked.
string(REGEX REPLACE "checksum = \"[^\"]*\"\n" "" OLD "${LOCK}")
file(WRITE "${PROJECT}/fool.lock" "${OLD}")
run(--locked)
expect("lock without checksums" OK NOLOG "out of date")

run()   # writes the checksums again

# 9. PK15: package facts are not part of the parse-tree cache key, because `@if` on them is decided after a tree is loaded
#    (and compiled objects are keyed by their IR). A cached run follows the facts: here a newer left turns on a broken function.
file(REMOVE_RECURSE "${WORK}/.fool_cache")
file(WRITE "${PROJECT}/src/main.fo" "@if (@version(\"left\") >= \"1.1\") {\n    fn broken() -> i32 {\n        return no_such_name;\n    }\n}\n\npub fn run() -> i32 {\n    return 0;\n}\n")
run(--cache)
expect("cache, left 1.0.0" OK)
file(GLOB_RECURSE ENTRIES "${WORK}/.fool_cache/*")
if(NOT ENTRIES)
    message(FATAL_ERROR "cache: --cache stored nothing in ${WORK}/.fool_cache")
endif()
run(--cache --update-lock=left)
expect("cache, left 1.1.0" FAIL LOG "updated left 1.0.0 -> 1.1.0" "main.fo:3:[0-9]+: error.T0051.: use of undeclared identifier .no_such_name.")
run(--cache --update-lock=left --precise 1.0.0)
expect("cache, back to left 1.0.0" OK)
file(WRITE "${PROJECT}/src/main.fo" "pub fn run() -> i32 {\n    return 0;\n}\n")

# 10. PK10: a lock that is no longer satisfiable. fool.toml now asks for left 2; --locked refuses and says why, a plain run
#     moves left and says why.
install(left 2.0.0 "1")
file(WRITE "${PROJECT}/fool.toml" "[package]\nname = \"app\"\n\n[dependencies]\nleft = \"2\"\nright = \"1\"\n")
set(WHY_LEFT "note: fool.lock had left 1.0.0, which does not satisfy '2' required by app: it is now 2.0.0")
run(--locked)
expect("unsatisfiable lock, --locked" FAIL LOG "${WHY_LEFT}" "fool.lock is out of date")
run()
expect("unsatisfiable lock" OK LOG "${WHY_LEFT}" LOCK "\\[package.left\\]\nversion = \"2.0.0\"")

# 11. PK10: a locked version that is no longer installed.
file(REMOVE_RECURSE "${PROJECT}/packages/right@1.1.0")
run()
expect("locked copy removed" OK LOG "note: fool.lock had right 1.1.0, which is not installed: it is now 1.0.0" LOCK "${RIGHT_10}")

file(REMOVE_RECURSE "${PROJECT}" "${WORK}/.fool_cache")
message(STATUS "lock update: all checks passed")
