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
    execute_process(COMMAND "${FOOLC}" --build --clang "${CLANG}" ${ARGN} "${PROJECT}/src/main.fo" -o "${EXE}"
                    WORKING_DIRECTORY "${PROJECT}"
                    OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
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
file(WRITE "${PROJECT}/fool.toml" "[package]\nname = \"steps\"\n\n[build]\nallow_steps = true\n\n[build.steps.bad]\nrun = [\"echo\", \"{nope}\"]\n")
build()
expect_failure("unknown placeholder" "unknown placeholder '\\{nope\\}'")

# 7. A step without `run` is a manifest error.
file(WRITE "${PROJECT}/fool.toml" "[package]\nname = \"steps\"\n\n[build.steps.empty]\ncwd = \".\"\n")
build()
expect_failure("missing run" "build step .empty. has no .run.")

# The checks below use the steps that make and announce the generated object (so the program links) plus steps that run
# tools/probe.cmake, which records in <project>/probe how many probes ran at the same time.
set(BASE_STEPS "
[build.steps.generate]
run = [\"cmake\", \"-DOUT={out}/generated.c\", \"-P\", \"tools/generate.cmake\"]
inputs = [\"tools/generate.cmake\"]
outputs = [\"{out}/generated.c\"]

[build.steps.compile]
run = [\"{clang}\", \"-c\", \"{out}/generated.c\", \"-o\", \"{out}/generated.o\"]
inputs = [\"{out}/generated.c\"]
outputs = [\"{out}/generated.o\"]

[build.steps.announce]
run = [\"cmake\", \"-E\", \"echo\", \"fool:link-object={out}/generated.o\"]
")

# Writes fool.toml: BUILD_KEYS under [build], the steps above, EXTRA (more tables), and the [link] of the fixture.
function(write_manifest BUILD_KEYS EXTRA)
    file(WRITE "${PROJECT}/fool.toml" "[package]\nname = \"steps\"\n\n[build]\n${BUILD_KEYS}\n${BASE_STEPS}\n${EXTRA}\n[link]\nc_sources = [\"native/plain.c\"]\n")
endfunction()

# A step that runs tools/probe.cmake: `probe(<var> <name> <seconds> [<more run arguments>...])` sets <var> to the `run` array.
function(probe VAR NAME SECONDS)
    set(ARGS "\"cmake\", \"-DNAME=${NAME}\", \"-DDIR={project}/probe\", \"-DSLEEP=${SECONDS}\"")
    foreach(EXTRA_ARG ${ARGN})
        string(APPEND ARGS ", \"${EXTRA_ARG}\"")
    endforeach()
    set(${VAR} "[${ARGS}, \"-P\", \"tools/probe.cmake\"]" PARENT_SCOPE)
endfunction()

function(expect_file WHAT PATH)
    if(NOT EXISTS "${PATH}")
        message(FATAL_ERROR "${WHAT}: '${PATH}' was not made:\n${BUILD_LOG}")
    endif()
endfunction()

function(expect_no_file WHAT PATH)
    if(EXISTS "${PATH}")
        message(FATAL_ERROR "${WHAT}: '${PATH}' should not exist (the step ran):\n${BUILD_LOG}")
    endif()
endfunction()

# 8. Steps run only when allowed. Without `allow_steps` nothing runs, and the error says how to allow them.
probe(GEN_RUN gen 0)
write_manifest("" "[build.steps.gen]\nrun = ${GEN_RUN}\n")
file(REMOVE_RECURSE "${PROJECT}/probe")
build()
expect_failure("steps not allowed" "build steps of this project \\(generate, compile, announce, gen")
expect_log("steps not allowed" "allow_steps = true")
expect_log("steps not allowed" "--allow-build-steps")
expect_no_file("steps not allowed" "${PROJECT}/probe/gen.seen")
build(--allow-build-steps)
expect_success("--allow-build-steps")
expect_file("--allow-build-steps" "${PROJECT}/probe/gen.seen")
expect_exit_status(52)

# 9. A package's steps run only when the project allows that package; the package's own `allow_steps` does not count.
file(MAKE_DIRECTORY "${PROJECT}/packages/helper")
file(WRITE "${PROJECT}/packages/helper/fool.toml"
     "[package]\nname = \"helper\"\n\n[build]\nallow_steps = true\n\n[build.steps.hello]\nrun = [\"cmake\", \"-E\", \"echo\", \"helper step ran\"]\n")
write_manifest("allow_steps = true" "[dependencies]\nhelper = \"*\"\n")
build()
expect_failure("package not allowed" "build steps of package 'helper' \\(hello")
expect_log("package not allowed" "allow_package_steps = \\[\"helper\"\\]")
expect_log("package not allowed" "--allow-build-steps=helper")
expect_no_log("package not allowed" "helper step ran")
expect_no_log("package not allowed" "build step 'generate'")
file(WRITE "${PROJECT}/overwrite.toml" "[build]\nallow_package_steps = [\"helper\"]\n")
build()
expect_success("package allowed in overwrite.toml")
expect_log("package allowed in overwrite.toml" "build step 'hello' of package 'helper'.*helper step ran.*build step 'generate'")
file(REMOVE "${PROJECT}/overwrite.toml")
build(--allow-build-steps=helper)
expect_success("--allow-build-steps=helper")
expect_log("--allow-build-steps=helper" "helper step ran")
file(REMOVE_RECURSE "${PROJECT}/packages")

# 10. `after` orders steps whatever the file order and the job limit: `second` needs the file `first` makes.
probe(SECOND_RUN second 0 "-DNEEDS={project}/probe/first.seen")
probe(FIRST_RUN first 1)
write_manifest("allow_steps = true" "[build.steps.second]\nrun = ${SECOND_RUN}\nafter = [\"first\"]\n\n[build.steps.first]\nrun = ${FIRST_RUN}\nafter = []\n")
file(REMOVE_RECURSE "${PROJECT}/probe")
build(-j 4)
expect_success("after")
expect_log("after" "probe first done.*probe second done")
expect_exit_status(52)

# 11. Steps that wait for each other in a cycle, for a step that does not exist, or for a step of fewer systems are errors.
write_manifest("allow_steps = true" "[build.steps.a]\nrun = [\"cmake\", \"-E\", \"echo\", \"a\"]\nafter = [\"b\"]\n\n[build.steps.b]\nrun = [\"cmake\", \"-E\", \"echo\", \"b\"]\nafter = [\"a\"]\n")
build()
expect_failure("cycle" "wait for each other in a cycle[^\n]*: a -> b -> a")
expect_no_log("cycle" "build step 'generate'")
write_manifest("allow_steps = true" "[build.steps.a]\nrun = [\"cmake\", \"-E\", \"echo\", \"a\"]\nafter = [\"nope\"]\n")
build()
expect_failure("unknown after" "build step 'a' runs after 'nope', which is not a step of this project")
write_manifest("allow_steps = true" "[build.steps.a]\nrun = [\"cmake\", \"-E\", \"echo\", \"a\"]\nafter = [\"b\"]\n\n[build.steps.b]\nos = \"${OTHER_OS}\"\nrun = [\"no-such-program\"]\n")
build()
expect_failure("after a step of another system" "build step 'a' runs after 'b', but 'b' runs only on ${OTHER_OS}")

# 12. A failing step stops the steps that run after it, not the others.
probe(BOOM_RUN boom 0 "-DFAIL=1")
probe(DEPENDENT_RUN dependent 0)
probe(INDEPENDENT_RUN independent 0)
write_manifest("allow_steps = true" "[build.steps.boom]\nrun = ${BOOM_RUN}\nafter = []\n\n[build.steps.dependent]\nrun = ${DEPENDENT_RUN}\nafter = [\"boom\"]\n\n[build.steps.independent]\nrun = ${INDEPENDENT_RUN}\nafter = []\n")
file(REMOVE_RECURSE "${PROJECT}/probe")
build()
expect_failure("failing prerequisite" "build step 'boom' failed \\(exit status 1\\)")
expect_log("failing prerequisite" "build step 'dependent' was not run: it runs after 'boom'")
expect_log("failing prerequisite" "probe boom fails on purpose")
expect_no_file("failing prerequisite" "${PROJECT}/probe/dependent.seen")
expect_file("failing prerequisite" "${PROJECT}/probe/independent.seen")

# 13. Independent steps run at the same time, never more than the limit ([build] jobs, or -j), and their output is printed in
#     file order however they end (p1 sleeps longest). Their stamps are kept: the next build finds them up to date.
set(PROBES "")
foreach(N 1 2 3 4)
    if(N EQUAL 1)
        probe(P_RUN p${N} 2)
    else()
        probe(P_RUN p${N} 1)
    endif()
    string(APPEND PROBES "[build.steps.p${N}]\nrun = ${P_RUN}\nafter = []\ninputs = [\"tools/probe.cmake\"]\noutputs = [\"{project}/probe/p${N}.seen\"]\n\n")
endforeach()
write_manifest("allow_steps = true\njobs = 2" "${PROBES}")

# Reads probe/p1..p4.seen; fails unless each count is at most LIMIT and the largest is LARGEST.
function(expect_counts WHAT LIMIT LARGEST)
    set(MAX 0)
    foreach(N 1 2 3 4)
        expect_file("${WHAT}" "${PROJECT}/probe/p${N}.seen")
        file(READ "${PROJECT}/probe/p${N}.seen" COUNT)
        string(STRIP "${COUNT}" COUNT)
        if(COUNT GREATER LIMIT)
            message(FATAL_ERROR "${WHAT}: p${N} saw ${COUNT} steps running at once, more than the limit ${LIMIT}:\n${BUILD_LOG}")
        endif()
        if(COUNT GREATER MAX)
            set(MAX ${COUNT})
        endif()
    endforeach()
    if(NOT MAX EQUAL LARGEST)
        message(FATAL_ERROR "${WHAT}: at most ${MAX} steps ran at once, expected ${LARGEST}:\n${BUILD_LOG}")
    endif()
endfunction()

file(REMOVE_RECURSE "${PROJECT}/probe")
build()
expect_success("jobs = 2")
expect_counts("jobs = 2" 2 2)
expect_log("jobs = 2: output in file order" "probe p1 done[^\n]*\n.*probe p2 done.*probe p3 done.*probe p4 done")
expect_exit_status(52)
build()
expect_success("parallel steps up to date")
foreach(N 1 2 3 4)
    expect_log("parallel steps up to date" "'p${N}': up to date")
endforeach()
file(REMOVE_RECURSE "${PROJECT}/probe")
build(-j 1)
expect_success("-j 1")
expect_counts("-j 1 overrides jobs = 2" 1 1)

# 14. With two versions of a package installed side by side, only the steps of the version resolution chose run (the version
#     whose sources are compiled), and from its folder. A changed requirement picks the other one.
foreach(VERSION 1.0.0 2.0.0)
    file(MAKE_DIRECTORY "${PROJECT}/packages/helper@${VERSION}")
    file(WRITE "${PROJECT}/packages/helper@${VERSION}/fool.toml"
         "[package]\nname = \"helper\"\nversion = \"${VERSION}\"\n\n[build.steps.hello]\nrun = [\"cmake\", \"-E\", \"echo\", \"helper ${VERSION} step ran in {project}\"]\n")
endforeach()
write_manifest("allow_steps = true\nallow_package_steps = [\"helper\"]" "[dependencies]\nhelper = \"1\"\n")
file(REMOVE "${PROJECT}/fool.lock")
build()
expect_success("resolved version 1")
expect_log("resolved version 1" "build step 'hello' of package 'helper'")
expect_log("resolved version 1" "helper 1\\.0\\.0 step ran in [^\n]*helper@1\\.0\\.0")
expect_no_log("resolved version 1" "helper 2\\.0\\.0 step ran")
write_manifest("allow_steps = true\nallow_package_steps = [\"helper\"]" "[dependencies]\nhelper = \"2\"\n")
build()
expect_success("resolved version 2")
expect_log("resolved version 2" "helper 2\\.0\\.0 step ran in [^\n]*helper@2\\.0\\.0")
expect_no_log("resolved version 2" "helper 1\\.0\\.0 step ran")
file(REMOVE_RECURSE "${PROJECT}/packages")
file(REMOVE "${PROJECT}/fool.lock")

message(STATUS "build steps: all checks passed")
