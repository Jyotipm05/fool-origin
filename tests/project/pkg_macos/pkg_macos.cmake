# Regression test: `macos` in fool.toml matches the compiler's `darwin` target OS
# across dependencies (`os = ["macos"]`) and build steps (`os = ["macos"]`).
# (`[link.macos]` and `[features.<f>.link.macos]` are covered by `manifest selftest`.)
#   cmake -DFOOLC=<foolc> -DWORK=<scratch folder> -P pkg_macos.cmake

file(REMOVE_RECURSE "${WORK}")

set(P1 "${WORK}/dep_macos")
file(WRITE "${P1}/fool.toml"
     "[package]\nname = \"app\"\n\n[dependencies]\nkit = { path = \"kit\", os = [\"macos\"] }\nwin = { path = \"win\", os = [\"windows\"] }\n")
file(WRITE "${P1}/src/main.fo" "#import @pack:kit;\nfn main() -> i32 { return kit::val(); }\n")
file(WRITE "${P1}/kit/fool.toml" "[package]\nname = \"kit\"\nversion = \"1.0.0\"\n")
file(WRITE "${P1}/kit/lib/lib.fo" "pub fn val() -> i32 { return 1; }\n")
file(WRITE "${P1}/win/fool.toml" "[package]\nname = \"win\"\nversion = \"1.0.0\"\n")
file(WRITE "${P1}/win/lib/lib.fo" "pub fn val() -> i32 { return 2; }\n")

# On darwin-aarch64: `kit` (os = ["macos"]) is active, `win` (os = ["windows"]) is absent.
execute_process(COMMAND "${FOOLC}" --project --show-packages --target darwin-aarch64 -I "${P1}"
                WORKING_DIRECTORY "${WORK}"
                OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
set(LOG "${OUT}${ERR}")
if(NOT RC EQUAL 0)
    message(FATAL_ERROR "macos dep on darwin-aarch64 failed (rc=${RC}):\n${LOG}")
endif()
if(NOT LOG MATCHES "kit 1\\.0\\.0 -> [^ ]*kit")
    message(FATAL_ERROR "kit (os = [macos]) should be active on darwin-aarch64:\n${LOG}")
endif()
if(NOT LOG MATCHES "win -> absent: only for windows \\(this build is for macos\\)")
    message(FATAL_ERROR "win (os = [windows]) should be absent on darwin-aarch64:\n${LOG}")
endif()

# On linux-x86_64: `kit` (os = ["macos"]) is absent and rejected when imported.
execute_process(COMMAND "${FOOLC}" --project --show-packages --target linux-x86_64 -I "${P1}"
                WORKING_DIRECTORY "${WORK}"
                OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
set(LOG "${OUT}${ERR}")
if(RC EQUAL 0)
    message(FATAL_ERROR "macos dep should fail when imported on linux-x86_64:\n${LOG}")
endif()
if(NOT LOG MATCHES "only for macos \\(this build is for linux\\)")
    message(FATAL_ERROR "expected macos-only refusal on linux-x86_64:\n${LOG}")
endif()

# Build step with `os = ["macos"]` runs when building for `--target darwin-aarch64`.
# (The step runs before clang links, so its marker file is created even on Linux/Windows.)
set(P2 "${WORK}/step_macos")
set(MARKER "${P2}/ran.txt")
file(WRITE "${P2}/touch.cmake" "file(WRITE \"${MARKER}\" \"ran\")\n")
file(WRITE "${P2}/fool.toml"
     "[package]\nname = \"stepapp\"\n\n[build]\nallow_steps = true\n\n[build.steps.mac]\nos = [\"macos\"]\nrun = [\"${CMAKE_COMMAND}\", \"-P\", \"touch.cmake\"]\noutputs = [\"ran.txt\"]\n")
file(WRITE "${P2}/src/main.fo" "fn main() -> i32 { return 0; }\n")
execute_process(COMMAND "${FOOLC}" --build "${P2}" --target darwin-aarch64 --no-debug-info
                WORKING_DIRECTORY "${WORK}"
                OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
if(NOT EXISTS "${MARKER}")
    message(FATAL_ERROR "build step with os = [macos] did not run for --target darwin-aarch64:\n${OUT}${ERR}")
endif()

# In source, "macos" and "darwin" name the same system: `@if`, `@target` and file names.
set(P3 "${WORK}/source_macos")
file(WRITE "${P3}/fool.toml"
     "[package]\nname = \"src\"\n\n[dependencies]\nbsd = { path = \"bsd\", os = [\"freebsd\"] }\n")
file(WRITE "${P3}/bsd/fool.toml" "[package]\nname = \"bsd\"\nversion = \"1.0.0\"\n")
file(WRITE "${P3}/bsd/lib/lib.fo" "pub fn val() -> i32 { return 3; }\n")
file(WRITE "${P3}/src/main.fo"
     "#import c;\n@if (os == \"macos\" && os == \"darwin\" && \"macos\" == os && !(os != \"macos\")) {\n    fn a() -> i32 { return 0; }\n}\n@target(os = \"macos\")\nfn b() -> i32 { return 0; }\nfn main() -> i32 { return a() + b() + value(); }\n")
file(WRITE "${P3}/src/c.fo" "pub fn value() -> i32;\n")
file(WRITE "${P3}/src/c@macos.fl" "fn value() -> i32 { return 0; }\n")
execute_process(COMMAND "${FOOLC}" --project --target darwin-aarch64 -I "${P3}"
                WORKING_DIRECTORY "${WORK}"
                OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
if(NOT RC EQUAL 0)
    message(FATAL_ERROR "\"macos\" in @if / @target / a file name should match darwin:\n${OUT}${ERR}")
endif()
execute_process(COMMAND "${FOOLC}" --project --target linux-x86_64 -I "${P3}"
                WORKING_DIRECTORY "${WORK}"
                OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
if(RC EQUAL 0)
    message(FATAL_ERROR "\"macos\" code must not be there on linux:\n${OUT}${ERR}")
endif()

# `{os}` in a build step is spelled as `os = [...]` writes it.
set(P4 "${WORK}/placeholder")
file(WRITE "${P4}/fool.toml"
     "[package]\nname = \"ph\"\n\n[build]\nallow_steps = true\n\n[build.steps.name]\nrun = [\"${CMAKE_COMMAND}\", \"-E\", \"touch\", \"{project}/os-{os}\"]\noutputs = [\"os-{os}\"]\n")
file(WRITE "${P4}/src/main.fo" "fn main() -> i32 { return 0; }\n")
execute_process(COMMAND "${FOOLC}" --build "${P4}" --target darwin-aarch64 --no-debug-info
                WORKING_DIRECTORY "${WORK}"
                OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
if(NOT EXISTS "${P4}/os-macos")
    message(FATAL_ERROR "{os} should be 'macos' for --target darwin-aarch64:\n${OUT}${ERR}")
endif()

message(STATUS "pkg_macos: all checks passed")
