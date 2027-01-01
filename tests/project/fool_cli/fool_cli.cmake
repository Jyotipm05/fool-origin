# TL1: the `fool` CLI shares fool_pkg with `foolc`, scaffolds projects (`new` / `init`),
# forwards `check` / `packages` / `update` / `build` / `run`, and keeps downloads out of `foolc`.
#   cmake -DFOOL=<fool> -DFOOLC=<foolc> -DWORK=<scratch folder> -P fool_cli.cmake

if(NOT DEFINED FOOL OR FOOL STREQUAL "")
    get_filename_component(_FOOL_BIN_DIR "${FOOLC}" DIRECTORY)
    if(CMAKE_HOST_WIN32 OR FOOLC MATCHES "\\.exe$")
        set(FOOL "${_FOOL_BIN_DIR}/fool.exe")
    else()
        set(FOOL "${_FOOL_BIN_DIR}/fool")
    endif()
endif()
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

function(run_fool CWD)
    execute_process(COMMAND "${FOOL}" ${ARGN}
                    WORKING_DIRECTORY "${CWD}"
                    OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
    set(LOG "${OUT}${ERR}" PARENT_SCOPE)
    set(RC "${RC}" PARENT_SCOPE)
endfunction()

function(expect WHAT)
    cmake_parse_arguments(E "OK;FAIL" "" "LOG;NOLOG" ${ARGN})
    if(E_OK AND NOT RC EQUAL 0)
        message(FATAL_ERROR "${WHAT}: fool failed (rc=${RC})\n${LOG}")
    endif()
    if(E_FAIL AND RC EQUAL 0)
        message(FATAL_ERROR "${WHAT}: fool succeeded unexpectedly\n${LOG}")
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
endfunction()

# 1. Version and help
run_fool("${WORK}" --version)
expect("version" OK LOG "fool [0-9]+\\.[0-9]+\\.[0-9]+")

run_fool("${WORK}" --help)
expect("help" OK LOG "fool new" LOG "fool build" LOG "fool run" LOG "fool update")

# 2. `fool new` creates app project
run_fool("${WORK}" new myapp)
expect("new myapp" OK LOG "created application package 'myapp'")
foreach(REL fool.toml .gitignore src/main.fo)
    if(NOT EXISTS "${WORK}/myapp/${REL}")
        message(FATAL_ERROR "new myapp: missing ${REL}")
    endif()
endforeach()

# Refuses non-empty folder
run_fool("${WORK}" new myapp)
expect("new existing non-empty" FAIL LOG "already exists and is not empty")

# Rejects invalid explicit name without creating an empty folder
run_fool("${WORK}" new badpkg --name 123bad)
expect("invalid package name" FAIL LOG "invalid package name '123bad'")
if(EXISTS "${WORK}/badpkg")
    message(FATAL_ERROR "new badpkg --name 123bad left behind an empty directory")
endif()

# 3. `fool new --lib` creates library project
run_fool("${WORK}" new mylib --lib)
expect("new mylib --lib" OK LOG "created library package 'mylib'")
if(NOT EXISTS "${WORK}/mylib/lib/lib.fo")
    message(FATAL_ERROR "new mylib --lib: missing lib/lib.fo")
endif()
# `fool build` on a library checks it instead of failing with "no entry file"
run_fool("${WORK}" build mylib)
expect("build library checks it" OK LOG "is a library package" LOG "checking library" LOG "0 error")
run_fool("${WORK}" build mylib -o libexe)
expect("build library rejects -o" FAIL LOG "nothing to link with -o")
run_fool("${WORK}" run mylib)
expect("run library says why not" FAIL LOG "is a library package" LOG "there is no program to run")
# A library with an unrelated build step is still a library.
file(WRITE "${WORK}/libstep/fool.toml"
     "[package]\nname = \"libstep\"\n\n[build]\nallow_steps = true\n\n[build.steps.gen]\nrun = [\"${CMAKE_COMMAND}\", \"-E\", \"touch\", \"gen.txt\"]\noutputs = [\"gen.txt\"]\n")
file(WRITE "${WORK}/libstep/lib/lib.fo" "pub fn v() -> i32 { return 1; }\n")
run_fool("${WORK}" build libstep)
expect("build library with unrelated step" OK LOG "is a library package" LOG "checking library" LOG "0 error")
run_fool("${WORK}" run libstep)
expect("run library with unrelated step" FAIL LOG "is a library package" LOG "there is no program to run")
# A generator behind a feature that is off does not make a library a program.
file(WRITE "${WORK}/libfeat/fool.toml"
     "[package]\nname = \"libfeat\"\n\n[build]\nallow_steps = true\n\n[features.gen]\n\n[build.steps.gen]\nfeature = \"gen\"\nrun = [\"${CMAKE_COMMAND}\", \"-E\", \"true\"]\noutputs = [\"src/main.fo\"]\n")
file(WRITE "${WORK}/libfeat/lib/lib.fo" "pub fn v() -> i32 { return 1; }\n")
run_fool("${WORK}" build libfeat)
expect("build library with a generator behind an off feature" OK LOG "is a library package" LOG "0 error")
# A broken fool.toml with lib/lib.fo reports the manifest error instead of calling it a library.
file(WRITE "${WORK}/brokenlib/fool.toml" "[package\nname = \"broken\"\n")
file(WRITE "${WORK}/brokenlib/lib/lib.fo" "pub fn v() -> i32 { return 1; }\n")
run_fool("${WORK}" build brokenlib)
expect("build broken manifest with lib" FAIL LOG "fool\\.toml" NOLOG "is a library package" NOLOG "has no entry file")
run_fool("${WORK}" run brokenlib)
expect("run broken manifest with lib" FAIL LOG "fool\\.toml" NOLOG "is a library package" NOLOG "has no entry file")

# 4. `fool init` keeps existing files
file(MAKE_DIRECTORY "${WORK}/inited/src")
file(WRITE "${WORK}/inited/src/main.fo" "fn main() -> i32 {\n    return 7;\n}\n")
run_fool("${WORK}/inited" init --name custom_app)
expect("init in place" OK LOG "created application package 'custom_app'")
file(READ "${WORK}/inited/src/main.fo" MAIN_TEXT)
if(NOT MAIN_TEXT MATCHES "return 7;")
    message(FATAL_ERROR "init overwrote existing src/main.fo:\n${MAIN_TEXT}")
endif()
# Re-running `fool init --name other` with an existing fool.toml must not claim it created 'other'
file(REMOVE "${WORK}/inited/.gitignore")
run_fool("${WORK}/inited" init --name other)
expect("init keeps existing fool.toml" OK LOG "kept existing 'fool.toml'" NOLOG "created .* 'other'")
file(READ "${WORK}/inited/fool.toml" TOML_TEXT)
if(NOT TOML_TEXT MATCHES "name = \"custom_app\"")
    message(FATAL_ERROR "init overwrote existing fool.toml:\n${TOML_TEXT}")
endif()
run_fool("${WORK}/inited" init --name other)
expect("init all files exist" OK LOG "project files already exist" NOLOG "created .* 'other'")

# 5. `fool check` and `fool packages` forward cleanly to sibling foolc
run_fool("${WORK}/myapp" check)
expect("check myapp" OK LOG "0 error")

run_fool("${WORK}/myapp" packages)
expect("packages myapp" OK LOG "project myapp 0.1.0")

# 6. `fool update` updates lockfile using shared foolc resolver
file(WRITE "${WORK}/myapp/fool.toml" "[package]\nname = \"myapp\"\nversion = \"0.1.0\"\n\n[dependencies]\nkit = \"^1\"\n")
file(WRITE "${WORK}/myapp/packages/kit@1.0.0/fool.toml" "[package]\nname = \"kit\"\nversion = \"1.0.0\"\n")
file(WRITE "${WORK}/myapp/packages/kit@1.0.0/lib/lib.fo" "pub fn v() -> i32 { return 1; }\n")
run_fool("${WORK}/myapp" check)
expect("lock kit 1.0.0" OK LOG "0 error")
file(WRITE "${WORK}/myapp/packages/kit@1.2.0/fool.toml" "[package]\nname = \"kit\"\nversion = \"1.2.0\"\n")
file(WRITE "${WORK}/myapp/packages/kit@1.2.0/lib/lib.fo" "pub fn v() -> i32 { return 2; }\n")
run_fool("${WORK}/myapp" update kit)
expect("update kit" OK LOG "updated kit 1.0.0 -> 1.2.0")

# 7. `fool install` succeeds on a project with no git dependencies; planned commands fail clearly
run_fool("${WORK}/myapp" install)
expect("install myapp" OK LOG "0 error")

run_fool("${WORK}/myapp" add foo)
expect("add stub" FAIL LOG "not implemented yet")

# 8. Unknown command fails clearly
run_fool("${WORK}" nonsense)
expect("unknown command" FAIL LOG "unknown command 'nonsense'")

# 9. `fool build` and `fool run` (use --no-debug-info so linking works with both LLVM 18 and LLVM 19)
if(NOT DEFINED SKIP_LINK_CHECK OR NOT SKIP_LINK_CHECK)
    run_fool("${WORK}/inited" build --no-debug-info)
    expect("build inited" OK)
    run_fool("${WORK}/inited" run --no-debug-info -- --unused-arg)
    if(NOT RC EQUAL 7)
        message(FATAL_ERROR "fool run expected exit code 7, got ${RC}\n${LOG}")
    endif()
endif()

# 10. An option's value is never taken for a project or a package, and flags do not change what `check` checks
file(WRITE "${WORK}/args/fool.toml" "[package]\nname = \"args\"\n")
file(WRITE "${WORK}/args/src/main.fo" "fn main() -> i32 {\n    return nope;\n}\n")
run_fool("${WORK}/args" check --check-level sendable=off)
expect("check with options checks the project" FAIL LOG "nope")

if(NOT DEFINED SKIP_LINK_CHECK OR NOT SKIP_LINK_CHECK)
    function(expect_status WHAT WANT)
        if(NOT RC EQUAL ${WANT})
            message(FATAL_ERROR "${WHAT}: expected exit code ${WANT}, got ${RC}\n${LOG}")
        endif()
    endfunction()
    file(WRITE "${WORK}/args/src/main.fo" "fn main() -> i32 {\n    return 1;\n}\n")
    run_fool("${WORK}/args" run -j 2 --no-debug-info)
    expect_status("run with -j before no target" 1)
    # --lto builds the release profile: that program runs, not the debug one left from before
    file(WRITE "${WORK}/args/src/main.fo" "fn main() -> i32 {\n    return 2;\n}\n")
    run_fool("${WORK}/args" run --lto --no-debug-info)
    if(LOG MATCHES "--lto needs the lld linker")
        message(STATUS "fool_cli: lld not found, run --lto skipped")
    else()
        expect_status("run --lto starts what it built" 2)
    endif()
    run_fool("${WORK}/args" run -o here --no-debug-info)
    expect_status("run -o with a bare name" 2)
    # a project without [package] name: the program is named after the entry file
    file(WRITE "${WORK}/args/fool.toml" "[dependencies]\n")
    run_fool("${WORK}/args" run --no-debug-info)
    expect_status("run a nameless project" 2)
    run_fool("${WORK}/args" build -j 2 --no-debug-info)
    expect("build with -j and no target" OK)
    # A project with lib/lib.fo whose build step generates src/main.fo is a program, not a library.
    file(WRITE "${WORK}/genmain/gen_main.cmake"
         "file(WRITE \"${WORK}/genmain/src/main.fo\" \"fn main() -> i32 { return 5; }\\n\")\n")
    file(WRITE "${WORK}/genmain/lib/lib.fo" "pub fn v() -> i32 { return 5; }\n")
    file(WRITE "${WORK}/genmain/fool.toml"
         "[package]\nname = \"genmain\"\n\n[build]\nallow_steps = true\n\n[build.steps.gen]\nrun = [\"${CMAKE_COMMAND}\", \"-P\", \"gen_main.cmake\"]\noutputs = [\"src/main.fo\"]\n")
    run_fool("${WORK}/genmain" build --no-debug-info)
    expect("build project with generated main.fo" OK NOLOG "is a library package")
    file(REMOVE_RECURSE "${WORK}/genmain/src" "${WORK}/genmain/.fool_build")
    run_fool("${WORK}/genmain" run --no-debug-info)
    expect_status("run project with generated main.fo" 5)
    # the profile's target and features decide which generator counts
    file(APPEND "${WORK}/genmain/fool.toml"
         "os = [\"macos\"]\nfeature = \"gen\"\n\n[features.gen]\n\n[profiles.cross]\ntarget = \"darwin-aarch64\"\nfeatures = [\"gen\"]\n")
    file(REMOVE_RECURSE "${WORK}/genmain/src" "${WORK}/genmain/.fool_build")
    run_fool("${WORK}/genmain" build --profile cross --no-debug-info)
    if(NOT EXISTS "${WORK}/genmain/src/main.fo")
        message(FATAL_ERROR "the profile's generator did not run:\n${LOG}")
    endif()
endif()

message(STATUS "fool_cli: all checks passed")
