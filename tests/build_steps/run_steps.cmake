# Checks the build steps and link settings of `fool.toml` (`foolc --build`).
#
#   cmake -DFOOLC=<foolc> -DCLANG=<clang> -DFIXTURE=<tests/build_steps/basic> -DWORK=<dir> -P run_steps.cmake
#
# The fixture is copied to WORK first, because the steps leave their stamps and outputs in `<project>/.fool_build/<target>/<profile>/`.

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

# 15. Outputs and stamps go to .fool_build/<target>/<profile>/ (a folder per target and profile, as each CMake preset has its own),
#     and a profile of fool.toml (`[profiles.fast]`, here starting from the built-in `release`) is picked with --profile. Without
#     -o, the program goes to its bin/ folder, named after the package.
file(GLOB GENERATED "${PROJECT}/.fool_build/*/debug/out/generated.c")
file(GLOB STAMPS "${PROJECT}/.fool_build/*/debug/steps/generate.stamp")
if(NOT GENERATED OR NOT STAMPS)
    message(FATAL_ERROR "default output folder: .fool_build/<target>/debug/out/generated.c and .../debug/steps/generate.stamp expected")
endif()
write_manifest("allow_steps = true" "[profiles.fast]\ninherits = \"release\"\ndebug_info = false\n")
execute_process(COMMAND "${FOOLC}" --build --clang "${CLANG}" --profile fast "${PROJECT}"
                WORKING_DIRECTORY "${PROJECT}" OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE BUILD_RC ENCODING UTF-8)
set(BUILD_LOG "${OUT}${ERR}")
expect_success("--profile fast")
set(EXE_SUFFIX "")
if(CMAKE_HOST_WIN32)
    set(EXE_SUFFIX ".exe")
endif()
file(GLOB FAST_PROGRAM "${PROJECT}/.fool_build/*/fast/bin/steps${EXE_SUFFIX}")
file(GLOB FAST_STAMP "${PROJECT}/.fool_build/*/fast/steps/generate.stamp")
if(NOT FAST_PROGRAM OR NOT FAST_STAMP)
    message(FATAL_ERROR "--profile fast: .fool_build/<target>/fast/bin/steps${EXE_SUFFIX} and .../fast/steps/generate.stamp expected")
endif()
execute_process(COMMAND "${FAST_PROGRAM}" RESULT_VARIABLE FAST_RC)
if(NOT FAST_RC EQUAL 52)
    message(FATAL_ERROR "--profile fast: the program exited with ${FAST_RC}, not 52")
endif()
build(--profile slow)
expect_failure("unknown profile" "the project has no profile 'slow' \\(its profiles: debug, release, fast\\)")
write_manifest("allow_steps = true" "[profiles.a]\ninherits = \"b\"\n\n[profiles.b]\ninherits = \"a\"\n\n[profiles.c]\ninherits = \"relase\"\n")
build()
expect_failure("profile inherits" "profiles inherit from each other in a cycle: a -> b -> a.*profile 'c' inherits 'relase', which is not a profile")

# 16. `[build] path` puts folders in front of PATH for every step, and `{jobs}` is how many steps may run at once.
file(WRITE "${PROJECT}/tools/jobs.cmake" "message(STATUS \"jobs=\${JOBS}\")\nfile(WRITE \"\${OUT}\" \"\${JOBS}\")\n")
file(WRITE "${PROJECT}/tools/show_path.cmake" "file(TO_CMAKE_PATH \"\$ENV{PATH}\" seen)\nmessage(STATUS \"path seen: \${seen}\")\n")
write_manifest("allow_steps = true\njobs = 3\npath = [\"extra-tools\"]"
               "[build.steps.show]\nrun = [\"cmake\", \"-P\", \"tools/show_path.cmake\"]\n\n[build.steps.jobs]\nrun = [\"cmake\", \"-DJOBS={jobs}\", \"-DOUT={out}/jobs.txt\", \"-P\", \"tools/jobs.cmake\"]\noutputs = [\"{out}/jobs.txt\"]\n")
build()
expect_success("build.path")
expect_log("build.path" "path seen: [^\n]*extra-tools")
expect_log("{jobs}" "jobs=3")
build(-j 5)   # the job count is not part of what the stamp remembers
expect_success("{jobs} and stamps")
expect_log("{jobs} and stamps" "build step 'jobs': up to date")

# 17. Features: a package's optional part. While it is off its step does not run, its link tables are not used and its lib
#     files cannot be imported; a dependent turns it on with `features = [...]`, which runs the step and compiles its C source
#     with its `include` folder (the C file needs the header found there).
set(OPT "${PROJECT}/packages/opt")
file(MAKE_DIRECTORY "${OPT}/lib" "${OPT}/native" "${OPT}/include")
file(WRITE "${OPT}/fool.toml" "[package]\nname = \"opt\"\n\n[features.extra]\ndescription = \"an optional part\"\nexport = [\"extra\"]\n\n[features.extra.link]\ninclude = [\"include\"]\nc_sources = [\"native/extra.c\"]\n\n[build.steps.mark]\nfeature = \"extra\"\nrun = [\"cmake\", \"-E\", \"echo\", \"opt feature step ran\"]\n")
file(WRITE "${OPT}/include/extra.h" "#define EXTRA_VALUE 7\n")
file(WRITE "${OPT}/native/extra.c" "#include \"extra.h\"\nint extra_value(void) { return EXTRA_VALUE; }\n")
file(WRITE "${OPT}/lib/lib.fo" "pub fn base() -> i32 { return 1; }\n")
file(WRITE "${OPT}/lib/extra.fo" "@extern(\"C\", link_name = \"extra_value\")\npub fn extraValue() -> i32;\n")
file(WRITE "${PROJECT}/src/uses_extra.fo" "#import * from @pack:opt:extra;\nfn main() -> i32 { return extraValue(); }\n")
function(build_extra)
    execute_process(COMMAND "${FOOLC}" --build --clang "${CLANG}" "${PROJECT}/src/uses_extra.fo" -o "${EXE}"
                    WORKING_DIRECTORY "${PROJECT}" OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
    set(BUILD_RC "${RC}" PARENT_SCOPE)
    set(BUILD_LOG "${OUT}${ERR}" PARENT_SCOPE)
endfunction()
write_manifest("allow_steps = true\nallow_package_steps = [\"opt\"]" "[dependencies]\nopt = { path = \"packages/opt\" }\n")
file(REMOVE "${PROJECT}/fool.lock")
build()
expect_success("feature off")
expect_no_log("feature off: its step does not run" "opt feature step ran")
build_extra()
expect_failure("feature off: its file cannot be imported" "belongs to its feature 'extra', which is off")
write_manifest("allow_steps = true\nallow_package_steps = [\"opt\"]" "[dependencies]\nopt = { path = \"packages/opt\", features = [\"extra\"] }\n")
build_extra()
expect_success("feature on")
expect_log("feature on: its step runs" "opt feature step ran")
expect_exit_status(7)
write_manifest("allow_steps = true" "[dependencies]\nopt = { path = \"packages/opt\", features = [\"extar\"] }\n")
build()
expect_failure("unknown feature" "the package 'opt' has no feature 'extar' \\(its features: extra\\)")
file(REMOVE_RECURSE "${OPT}")
file(REMOVE "${PROJECT}/src/uses_extra.fo" "${PROJECT}/fool.lock")

# 18. Options: a package's `[options]` reach its code (`@option("x")`, `@if (option("x") == "...")`) and its steps
#     (`{option:x}`). A dependent sets them (`options = { ... }`), a profile overrides that, and -D overrides both; values are
#     checked against the declaration.
set(KIT "${PROJECT}/packages/kit")
file(MAKE_DIRECTORY "${KIT}/lib")
file(WRITE "${KIT}/fool.toml" "[package]\nname = \"kit\"\n\n[options.level]\ndefault = 1\nvalues = [0, 1, 2, 3]\n\n[options.mode]\ndefault = \"safe\"\nvalues = [\"safe\", \"fast\"]\n\n[build.steps.show]\nrun = [\"cmake\", \"-E\", \"echo\", \"kit mode={option:mode}\"]\n")
file(WRITE "${KIT}/lib/lib.fo" "pub fn level() -> i32 { return @option(\"level\"); }\npub fn fast() -> i32 {\n    @if (option(\"mode\") == \"fast\") { return 1; } @else { return 0; }\n}\n")
file(WRITE "${PROJECT}/src/uses_kit.fo" "#import @pack:kit;\nfn main() -> i32 { return kit::level() * 10 + kit::fast(); }\n")
function(build_kit)
    execute_process(COMMAND "${FOOLC}" --build --clang "${CLANG}" ${ARGN} "${PROJECT}/src/uses_kit.fo" -o "${EXE}"
                    WORKING_DIRECTORY "${PROJECT}" OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
    set(BUILD_RC "${RC}" PARENT_SCOPE)
    set(BUILD_LOG "${OUT}${ERR}" PARENT_SCOPE)
endfunction()
write_manifest("allow_steps = true\nallow_package_steps = [\"kit\"]"
               "[dependencies]\nkit = { path = \"packages/kit\", options = { level = 2 } }\n\n[profiles.speed]\noptions = { \"kit/mode\" = \"fast\" }\n")
file(REMOVE "${PROJECT}/fool.lock")
build_kit()
expect_success("options from the dependency")
expect_exit_status(20)
expect_log("{option:mode}" "kit mode=safe")
build_kit(--profile speed)
expect_success("options from a profile")
expect_exit_status(21)
expect_log("{option:mode} from a profile" "kit mode=fast")
build_kit(-D kit/level=3)
expect_success("options from -D")
expect_exit_status(30)
build_kit(-D kit/level=7)
expect_failure("option value" "foolc: error[^:]*: -D kit/level=7: the option 'level' is one of 0, 1, 2, 3, not 7")
build_kit(-D kit/speed=1)
expect_failure("unknown option" "'kit' has no option 'speed' \\(its options: level, mode\\)")
write_manifest("allow_steps = true" "[dependencies]\nkit = { path = \"packages/kit\", options = { level = \"2\" } }\n")
build_kit()
expect_failure("option kind" "the option 'level' takes an integer, not \"2\"")
file(REMOVE_RECURSE "${KIT}")
file(REMOVE "${PROJECT}/src/uses_kit.fo" "${PROJECT}/fool.lock")

# 19. Build dependencies and default features. A [build-dependencies] package's steps run first (for the machine that builds) and
#     its [link] stays out of the program; the project's step finds what it made through {tool:gen}. A package's default
#     features are on unless the dependent writes default_features = false.
set(GEN "${PROJECT}/packages/gen")
set(LOUD "${PROJECT}/packages/loud")
file(MAKE_DIRECTORY "${GEN}/lib" "${LOUD}/lib")
file(WRITE "${GEN}/fool.toml" "[package]\nname = \"gen\"\n\n[build.steps.make]\nrun = [\"cmake\", \"-E\", \"touch\", \"{out}/gen-tool\"]\noutputs = [\"{out}/gen-tool\"]\n\n[link]\nlibs = [\"no_such_library_of_gen\"]\n")
file(WRITE "${GEN}/lib/lib.fo" "pub fn unused() -> i32 { return 0; }\n")
file(WRITE "${LOUD}/fool.toml" "[package]\nname = \"loud\"\n\n[features]\ndefault = [\"noise\"]\n\n[features.noise]\n\n[build.steps.say]\nfeature = \"noise\"\nrun = [\"cmake\", \"-E\", \"echo\", \"loud default step ran\"]\n")
file(WRITE "${LOUD}/lib/lib.fo" "pub fn unused() -> i32 { return 0; }\n")
set(USE_TOOL "[build.steps.use_tool]\nrun = [\"cmake\", \"-E\", \"copy\", \"{tool:gen}/gen-tool\", \"{out}/copied-tool\"]\n")
write_manifest("allow_steps = true\nallow_package_steps = [\"gen\", \"loud\"]"
               "${USE_TOOL}\n[build-dependencies]\ngen = { path = \"packages/gen\" }\n\n[dependencies]\nloud = { path = \"packages/loud\" }\n")
file(REMOVE "${PROJECT}/fool.lock")
build()
expect_success("build dependency")
file(GLOB COPIED "${PROJECT}/.fool_build/*/debug/out/copied-tool")
if(NOT COPIED)
    message(FATAL_ERROR "{tool:gen}: the project's step did not find what the build dependency made\n${BUILD_LOG}")
endif()
expect_log("default feature on" "loud default step ran")
write_manifest("allow_steps = true\nallow_package_steps = [\"gen\", \"loud\"]"
               "${USE_TOOL}\n[build-dependencies]\ngen = { path = \"packages/gen\" }\n\n[dependencies]\nloud = { path = \"packages/loud\", default_features = false }\n")
build()
expect_success("default features off")
expect_no_log("default_features = false" "loud default step ran")
write_manifest("allow_steps = true" "[build.steps.use_tool]\nrun = [\"cmake\", \"-E\", \"echo\", \"{tool:nope}\"]\n")
build()
expect_failure("unknown tool" "'[{]tool:nope[}]' names no build dependency of .* \\(it has no \\[build-dependencies\\]\\)")
file(REMOVE_RECURSE "${GEN}" "${LOUD}")
file(REMOVE "${PROJECT}/fool.lock")

message(STATUS "build steps: all checks passed")
