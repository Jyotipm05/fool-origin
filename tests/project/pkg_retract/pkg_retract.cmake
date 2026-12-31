# PK9: `[package] retract` (Go's rule: the newest version decides; new resolutions skip retracted versions;
# an existing fool.lock keeps working with a warning saying why).
#   cmake -DFOOLC=<foolc> -DWORK=<scratch folder> -P pkg_retract.cmake

file(REMOVE_RECURSE "${WORK}")

function(install PKG NAME VERSION EXTRA)
    set(DIR "${PKG}/packages/${NAME}@${VERSION}")
    set(TEXT "[package]\nname = \"${NAME}\"\nversion = \"${VERSION}\"\n${EXTRA}\n")
    file(WRITE "${DIR}/fool.toml" "${TEXT}")
    file(WRITE "${DIR}/lib/lib.fo" "pub fn val() -> i32 {\n    return 1;\n}\n")
endfunction()

function(run PKG)
    execute_process(COMMAND "${FOOLC}" --project --show-packages -I "${PKG}" ${ARGN}
                    WORKING_DIRECTORY "${WORK}"
                    OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
    set(LOG "${OUT}${ERR}" PARENT_SCOPE)
    set(RC "${RC}" PARENT_SCOPE)
    if(EXISTS "${PKG}/fool.lock")
        file(READ "${PKG}/fool.lock" LOCK)
        string(REPLACE "\r" "" LOCK "${LOCK}")
    else()
        set(LOCK "")
    endif()
    set(LOCK "${LOCK}" PARENT_SCOPE)
endfunction()

function(expect WHAT)
    cmake_parse_arguments(E "OK;FAIL" "" "LOG;LOCK;NOLOG" ${ARGN})
    if(E_OK AND NOT RC EQUAL 0)
        message(FATAL_ERROR "${WHAT}: foolc failed (rc=${RC})\n${LOG}")
    endif()
    if(E_FAIL AND RC EQUAL 0)
        message(FATAL_ERROR "${WHAT}: foolc succeeded unexpectedly\n${LOG}")
    endif()
    foreach(PATTERN IN LISTS E_LOG)
        if(NOT LOG MATCHES "${PATTERN}")
            message(FATAL_ERROR "${WHAT}: output does not match\n  ${PATTERN}\n--- output\n${LOG}")
        endif()
    endforeach()
    foreach(PATTERN IN LISTS E_NOLOG)
        if(LOG MATCHES "${PATTERN}")
            message(FATAL_ERROR "${WHAT}: output should not match\n  ${PATTERN}\n--- output\n${LOG}")
        endif()
    endforeach()
    foreach(PATTERN IN LISTS E_LOCK)
        if(NOT LOCK MATCHES "${PATTERN}")
            message(FATAL_ERROR "${WHAT}: fool.lock does not match\n  ${PATTERN}\n--- fool.lock\n${LOCK}")
        endif()
    endforeach()
endfunction()

# 1. Lock kit 1.4.0 first, before 1.6.0 retracts 1.4.0 and [1.5.0, 1.5.3).
set(P1 "${WORK}/locked_retract")
file(WRITE "${P1}/fool.toml" "[package]\nname = \"app\"\n\n[dependencies]\nkit = \"^1.4\"\n")
file(WRITE "${P1}/src/main.fo" "#import @pack:kit;\nfn run() -> i32 { return kit::val(); }\n")
install("${P1}" kit "1.4.0" "")
run("${P1}")
expect("initial lock 1.4.0" OK LOCK "version = \"1.4.0\"" NOLOG "retracted")

# Now install 1.5.0, 1.5.2, 1.5.3, and 1.6.0 (which retracts 1.4.0 and >=1.5.0, <1.5.3).
install("${P1}" kit "1.5.0" "")
install("${P1}" kit "1.5.2" "")
install("${P1}" kit "1.5.3" "")
install("${P1}" kit "1.6.0" "retract = [\"1.4.0\", \">=1.5.0, <1.5.3\"]")
# An even newer pre-release without retract must NOT override the release 1.6.0's retractions.
install("${P1}" kit "2.0.0-alpha.1" "")

# Existing lock keeps working (including with --locked) and warns why + shows retracted in --show-packages.
run("${P1}" --locked)
expect("locked retracted still passes with warning" OK
       LOG "warning: package 'kit' 1.4.0 is retracted by kit 1.6.0 \\(matches '1.4.0'\\)"
       LOG "run `foolc --update-lock=kit` to move off it"
       LOG "kit 1.4.0 -> .*retracted by 1.6.0"
       LOCK "version = \"1.4.0\"")

# --update-lock=kit moves off 1.4.0 to 1.6.0 with no retraction warning.
run("${P1}" --update-lock=kit)
expect("update-lock moves off retracted" OK
       LOG "updated kit 1.4.0 -> 1.6.0"
       NOLOG "is retracted"
       LOCK "version = \"1.6.0\"")

# --update-lock=kit --precise 1.5.1 fails (not installed); --precise 1.5.2 pins explicitly with warning.
run("${P1}" --update-lock=kit --precise 1.5.2)
expect("precise pins retracted range with warning" OK
       LOG "warning: package 'kit' 1.5.2 is retracted by kit 1.6.0 \\(matches '>=1.5.0, <1.5.3'\\)"
       LOCK "version = \"1.5.2\"")

# 2. Fresh resolution skips retracted range and picks 1.5.3 when requirement is >=1.5.0, <1.6.0.
set(P2 "${WORK}/skip_range")
file(WRITE "${P2}/fool.toml" "[package]\nname = \"app\"\n\n[dependencies]\nkit = \">=1.5.0, <1.6.0\"\n")
file(WRITE "${P2}/src/main.fo" "#import @pack:kit;\nfn run() -> i32 { return kit::val(); }\n")
install("${P2}" kit "1.5.0" "")
install("${P2}" kit "1.5.2" "")
install("${P2}" kit "1.6.0" "retract = [\"1.4.0\", \">=1.5.0, <1.5.3\"]")
run("${P2}")
expect("only retracted matches fails clearly" FAIL
       LOG "no non-retracted version of package 'kit' satisfies every dependant"
       LOG "retracted/yanked: 1.5.2 \\(retracted by kit 1.6.0 for '>=1.5.0, <1.5.3'\\)")

# Adding 1.5.3 allows resolution to pick 1.5.3 and skip 1.5.2 / 1.5.0.
install("${P2}" kit "1.5.3" "")
run("${P2}")
expect("fresh resolution picks non-retracted 1.5.3" OK
       LOCK "version = \"1.5.3\""
       NOLOG "is retracted")

# 3. Self-retracted newest version: 1.4.0 retracts itself, so fresh resolution falls back to 1.3.0.
set(P3 "${WORK}/self_retract")
file(WRITE "${P3}/fool.toml" "[package]\nname = \"app\"\n\n[dependencies]\nkit = \"^1.0\"\n")
file(WRITE "${P3}/src/main.fo" "#import @pack:kit;\nfn run() -> i32 { return kit::val(); }\n")
install("${P3}" kit "1.3.0" "")
install("${P3}" kit "1.4.0" "retract = [\"1.4.0\"]")
run("${P3}")
expect("self-retracted newest skipped for 1.3.0" OK
       LOCK "version = \"1.3.0\""
       NOLOG "is retracted")

# 4. Invalid [package] retract entries report L0108.
set(P4 "${WORK}/bad_retract")
file(WRITE "${P4}/fool.toml" "[package]\nname = \"bad\"\nretract = [\"\", \"not-a-ver!!\", 42]\n")
file(WRITE "${P4}/src/main.fo" "fn run() -> i32 { return 0; }\n")
run("${P4}")
expect("invalid retract entries report L0108" FAIL
       LOG "error\\[L0108\\]: an entry of 'package.retract' cannot be empty"
       LOG "error\\[L0108\\]: invalid requirement 'not-a-ver!!' in 'package.retract'"
       LOG "error\\[L0108\\]: an entry of 'package.retract' must be a version requirement string, not an integer")

# Non-array retract reports L0108.
file(WRITE "${P4}/fool.toml" "[package]\nname = \"bad\"\nretract = \"1.0.0\"\n")
run("${P4}")
expect("non-array retract reports L0108" FAIL
       LOG "error\\[L0108\\]: 'package.retract' must be an array of version requirements")

# 5. Only pre-releases exist: highest pre-release decides.
set(P5 "${WORK}/pre_only")
file(WRITE "${P5}/fool.toml" "[package]\nname = \"app\"\n\n[dependencies]\nkit = \"^1.0.0-alpha\"\n")
file(WRITE "${P5}/src/main.fo" "#import @pack:kit;\nfn run() -> i32 { return kit::val(); }\n")
install("${P5}" kit "1.0.0-alpha.1" "")
install("${P5}" kit "1.0.0-beta.1" "")
install("${P5}" kit "1.0.0-rc.1" "retract = [\"1.0.0-beta.1\", \"1.0.0-rc.1\"]")
run("${P5}")
expect("pre-release only newest decides" OK
       LOCK "version = \"1.0.0-alpha.1\""
       NOLOG "is retracted")

# 6. overwrite.toml replaces retract list instead of appending.
set(P6 "${WORK}/overwrite_retract")
file(WRITE "${P6}/fool.toml" "[package]\nname = \"app\"\n\n[dependencies]\nkit = \"=1.4.0\"\n")
file(WRITE "${P6}/src/main.fo" "#import @pack:kit;\nfn run() -> i32 { return kit::val(); }\n")
install("${P6}" kit "1.4.0" "retract = [\"1.4.0\"]")
file(WRITE "${P6}/packages/kit@1.4.0/overwrite.toml" "[package]\nretract = []\n")
run("${P6}")
expect("overwrite replaces retract list" OK
       LOCK "version = \"1.4.0\""
       NOLOG "is retracted")

# 7. A `path` dependency names its folder: a version that retracts itself (being written) is still used.
set(P7 "${WORK}/path_retract")
file(WRITE "${P7}/fool.toml" "[package]\nname = \"app\"\n\n[dependencies]\nkit = { path = \"kit\" }\n")
file(WRITE "${P7}/src/main.fo" "#import @pack:kit;\nfn run() -> i32 { return kit::val(); }\n")
file(WRITE "${P7}/kit/fool.toml" "[package]\nname = \"kit\"\nversion = \"1.4.0\"\nretract = [\"1.4.0\"]\n")
file(WRITE "${P7}/kit/lib/lib.fo" "pub fn val() -> i32 {\n    return 1;\n}\n")
run("${P7}")
expect("path dependency is not refused" OK LOCK "version = \"1.4.0\"")

message(STATUS "pkg_retract: all checks passed")
