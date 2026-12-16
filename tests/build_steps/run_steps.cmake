# Checks the build steps and link settings of `fool.toml` (`foolc --build`).
#
#   cmake -DFOOLC=<foolc> -DCLANG=<clang> -DFIXTURE=<tests/build_steps/basic> -DWORK=<dir> -P run_steps.cmake
#
# The fixture is copied to WORK first, because the steps leave their stamps and outputs in `<project>/.fool_build`.

cmake_minimum_required(VERSION 3.20)

foreach(REQUIRED FOOLC CLANG FIXTURE WORK)
    if(NOT DEFINED ${REQUIRED})
        message(FATAL_ERROR "${REQUIRED} is not set")
    endif()
endforeach()

set(PROJECT "${WORK}/steps")
file(REMOVE_RECURSE "${PROJECT}")
file(COPY "${FIXTURE}/" DESTINATION "${PROJECT}")
set(EXE "${PROJECT}/steps${CMAKE_EXECUTABLE_SUFFIX}")

# The step of "another operating system" must name one that is not the host, which `--build` targets.
if(CMAKE_HOST_WIN32)
    set(OTHER_OS "linux")
else()
    set(OTHER_OS "windows")
endif()
file(READ "${PROJECT}/fool.toml" MANIFEST)
string(REPLACE "@OTHER_OS@" "${OTHER_OS}" MANIFEST "${MANIFEST}")
file(WRITE "${PROJECT}/fool.toml" "${MANIFEST}")

# Runs `foolc --build` on the project; sets BUILD_RC and BUILD_LOG (stdout and stderr).
function(build)
    execute_process(COMMAND "${FOOLC}" --build --clang "${CLANG}" ${ARGN} "${PROJECT}/src/main.fl" -o "${EXE}"
                    WORKING_DIRECTORY "${PROJECT}"
                    OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC)
    set(BUILD_RC "${RC}" PARENT_SCOPE)
    set(BUILD_LOG "${OUT}${ERR}" PARENT_SCOPE)
endfunction()

function(expect_success WHAT)
    if(NOT BUILD_RC EQUAL 0)
        message(FATAL_ERROR "${WHAT}: the build failed (${BUILD_RC}):\n${BUILD_LOG}")
    endif()
endfunction()

function(expect_log WHAT PATTERN)
    if(NOT BUILD_LOG MATCHES "${PATTERN}")
        message(FATAL_ERROR "${WHAT}: expected /${PATTERN}/ in:\n${BUILD_LOG}")
    endif()
endfunction()

function(expect_no_log WHAT PATTERN)
    if(BUILD_LOG MATCHES "${PATTERN}")
        message(FATAL_ERROR "${WHAT}: did not expect /${PATTERN}/ in:\n${BUILD_LOG}")
    endif()
endfunction()

function(expect_failure WHAT PATTERN)
    if(BUILD_RC EQUAL 0)
        message(FATAL_ERROR "${WHAT}: the build succeeded but should fail:\n${BUILD_LOG}")
    endif()
    expect_log("${WHAT}" "${PATTERN}")
endfunction()

function(expect_exit_status WANT)
    execute_process(COMMAND "${EXE}" RESULT_VARIABLE RC OUTPUT_QUIET ERROR_QUIET)
    if(NOT RC STREQUAL "${WANT}")
        message(FATAL_ERROR "the program exited with ${RC}, expected ${WANT}")
    endif()
endfunction()

# 1. First build: every step runs, the program links the generated object and the plain C source.
build()
expect_success("first build")
expect_log("first build" "build step 'generate'")
expect_exit_status(42)
expect_no_log("first build" "no-such-program")
expect_log("first build: arguments passed as written" "percent=%PATH% trail\\\\ next")

# 2. Second build: the steps with outputs are up to date and the directive of `announce` is still honoured.
file(REMOVE "${EXE}")
build()
expect_success("second build")
expect_log("second build" "'generate': up to date")
expect_log("second build" "'compile': up to date")
expect_exit_status(42)

# 3. A changed input runs the step again (and, through its output, the steps after it).
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1.1)
file(WRITE "${PROJECT}/tools/generate.cmake" "file(WRITE \"\${OUT}\" \"int generated_value(void) { return 50; }\\n\")\n")
build()
expect_success("changed input")
expect_no_log("changed input" "'generate': up to date")
expect_no_log("changed input" "'compile': up to date")
expect_exit_status(52)

# 4. --no-build-steps leaves the stamped outputs alone but does not replay their steps' directives, so linking fails.
build(--no-build-steps)
expect_failure("--no-build-steps" "generated_value")

# 5. A failing step stops the build and is named.
file(APPEND "${PROJECT}/fool.toml" "\n[build.steps.boom]\nrun = [\"cmake\", \"-P\", \"tools/missing.cmake\"]\n")
build()
expect_failure("failing step" "build step 'boom' failed")

# 6. An unknown placeholder is reported with the known ones.
file(WRITE "${PROJECT}/fool.toml" "[package]\nname = \"steps\"\n\n[build.steps.bad]\nrun = [\"echo\", \"{nope}\"]\n")
build()
expect_failure("unknown placeholder" "unknown placeholder '\\{nope\\}'")

# 7. A step without `run` is a manifest error.
file(WRITE "${PROJECT}/fool.toml" "[package]\nname = \"steps\"\n\n[build.steps.empty]\ncwd = \".\"\n")
build()
expect_failure("missing run" "build step .empty. has no .run.")

message(STATUS "build steps: all checks passed")
