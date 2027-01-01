# Regression tests for PK3: git dependencies (`tag`, `branch`, `rev`), `fool install` (`fool i`),
# `[packages] install = "local"`, branch pinning until `fool update`, manifest validation, and fetch errors.
#   cmake -DFOOLC=<foolc> -DWORK=<scratch folder> -P pkg_git.cmake

get_filename_component(FOOL_BIN_DIR "${FOOLC}" DIRECTORY)
# CMAKE_EXECUTABLE_SUFFIX is empty in a script (`cmake -P`)
if(CMAKE_HOST_WIN32 OR FOOLC MATCHES "\\.exe$")
    set(FOOL "${FOOL_BIN_DIR}/fool.exe")
else()
    set(FOOL "${FOOL_BIN_DIR}/fool")
endif()
if(NOT EXISTS "${FOOL}")
    message(FATAL_ERROR "sibling fool binary not found next to ${FOOLC}")
endif()

find_program(GIT git)
if(NOT GIT)
    message(STATUS "pkg_git: git not found on PATH, skipping")
    return()
endif()

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}/git" "${WORK}/collection" "${WORK}/apps" "${WORK}/work")

function(run_git DIR)
    execute_process(COMMAND "${GIT}" ${ARGN}
                    WORKING_DIRECTORY "${DIR}"
                    OUTPUT_VARIABLE G_OUT ERROR_VARIABLE G_ERR RESULT_VARIABLE G_RC ENCODING UTF-8)
    if(NOT G_RC EQUAL 0)
        message(FATAL_ERROR "git ${ARGN} failed in ${DIR} (rc=${G_RC}):\n${G_OUT}${G_ERR}")
    endif()
    set(GIT_OUT "${G_OUT}" PARENT_SCOPE)
endfunction()

function(run_fool CWD)
    execute_process(COMMAND "${FOOL}" ${ARGN}
                    WORKING_DIRECTORY "${CWD}"
                    OUTPUT_VARIABLE OUT ERROR_VARIABLE ERR RESULT_VARIABLE RC ENCODING UTF-8)
    set(RC "${RC}" PARENT_SCOPE)
    set(LOG "${OUT}${ERR}" PARENT_SCOPE)
endfunction()

function(expect WHAT MODE)
    if(MODE STREQUAL "OK" AND NOT RC EQUAL 0)
        message(FATAL_ERROR "${WHAT}: expected success, got rc=${RC}\n${LOG}")
    endif()
    if(MODE STREQUAL "FAIL" AND RC EQUAL 0)
        message(FATAL_ERROR "${WHAT}: expected failure, got rc=0\n${LOG}")
    endif()
    set(EXPECT_KEY "")
    foreach(ARG ${ARGN})
        if(ARG STREQUAL "LOG" OR ARG STREQUAL "NOLOG")
            set(EXPECT_KEY "${ARG}")
        elseif(EXPECT_KEY STREQUAL "LOG")
            if(NOT LOG MATCHES "${ARG}")
                message(FATAL_ERROR "${WHAT}: output did not match '${ARG}':\n${LOG}")
            endif()
        elseif(EXPECT_KEY STREQUAL "NOLOG")
            if(LOG MATCHES "${ARG}")
                message(FATAL_ERROR "${WHAT}: output unexpectedly matched '${ARG}':\n${LOG}")
            endif()
        endif()
    endforeach()
endfunction()

# File URL helper (works on Windows and POSIX).
string(REPLACE "\\" "/" WORK_SLASH "${WORK}")
if(WORK_SLASH MATCHES "^[A-Za-z]:")
    set(FILE_URL_PREFIX "file:///")
else()
    set(FILE_URL_PREFIX "file://")
endif()

# Create bare repo `core.git` (transitive git dependency).
run_git("${WORK}/git" init --bare -q -b main core.git)
file(MAKE_DIRECTORY "${WORK}/work/core/lib")
file(WRITE "${WORK}/work/core/fool.toml" "[package]\nname = \"core\"\nversion = \"0.2.0\"\n")
file(WRITE "${WORK}/work/core/lib/lib.fo" "pub fn base() -> i32 { return 4; }\n")
run_git("${WORK}/work/core" init -q -b main)
run_git("${WORK}/work/core" config user.email "test@example.com")
run_git("${WORK}/work/core" config user.name "Test")
run_git("${WORK}/work/core" add -A)
run_git("${WORK}/work/core" commit -q -m "core 0.2.0")
run_git("${WORK}/work/core" tag v0.2.0)
run_git("${WORK}/work/core" remote add origin "${FILE_URL_PREFIX}${WORK_SLASH}/git/core.git")
run_git("${WORK}/work/core" push -q origin main v0.2.0)

# Create bare repo `kit.git` (v1.0.0 -> 10, v1.4.0 -> 14 via transitive core).
run_git("${WORK}/git" init --bare -q -b main kit.git)
file(MAKE_DIRECTORY "${WORK}/work/kit/lib")
file(WRITE "${WORK}/work/kit/fool.toml" "[package]\nname = \"kit\"\nversion = \"1.0.0\"\n")
file(WRITE "${WORK}/work/kit/lib/lib.fo" "pub fn val() -> i32 { return 10; }\n")
run_git("${WORK}/work/kit" init -q -b main)
run_git("${WORK}/work/kit" config user.email "test@example.com")
run_git("${WORK}/work/kit" config user.name "Test")
run_git("${WORK}/work/kit" add -A)
run_git("${WORK}/work/kit" commit -q -m "kit 1.0.0")
run_git("${WORK}/work/kit" rev-parse HEAD)
string(STRIP "${GIT_OUT}" COMMIT_V1)
run_git("${WORK}/work/kit" tag v1.0.0)

file(WRITE "${WORK}/work/kit/fool.toml"
     "[package]\nname = \"kit\"\nversion = \"1.4.0\"\n\n[dependencies]\ncore = { git = \"${FILE_URL_PREFIX}${WORK_SLASH}/git/core.git\", tag = \"v0.2.0\" }\n")
file(WRITE "${WORK}/work/kit/lib/lib.fo" "#import @pack:core;\npub fn val() -> i32 { return 10 + core::base(); }\n")
run_git("${WORK}/work/kit" add -A)
run_git("${WORK}/work/kit" commit -q -m "kit 1.4.0")
run_git("${WORK}/work/kit" rev-parse HEAD)
string(STRIP "${GIT_OUT}" COMMIT_V14)
run_git("${WORK}/work/kit" tag v1.4.0)
run_git("${WORK}/work/kit" remote add origin "${FILE_URL_PREFIX}${WORK_SLASH}/git/kit.git")
run_git("${WORK}/work/kit" push -q origin main v1.0.0 v1.4.0)

# 1. `tag` dependency installed into configured collection + transitive dep + fool.lock.
set(TAG_APP "${WORK}/apps/tag_app")
file(MAKE_DIRECTORY "${TAG_APP}/src")
file(WRITE "${TAG_APP}/fool.toml"
     "[package]\nname = \"tag_app\"\nversion = \"0.1.0\"\n\n[packages]\ncollections = [\"${WORK_SLASH}/collection\"]\n\n[dependencies]\nkit = { git = \"${FILE_URL_PREFIX}${WORK_SLASH}/git/kit.git\", tag = \"v1.4.0\" }\n")
file(WRITE "${TAG_APP}/src/main.fo" "#import @pack:kit;\nfn main() -> i32 { return kit::val(); }\n")
run_fool("${TAG_APP}" install)
expect("install tag_app" OK LOG "installed kit 1\\.4\\.0" LOG "installed core 0\\.2\\.0" LOG "0 error" NOLOG "unknown key 'install'")
if(NOT EXISTS "${WORK}/collection/kit@1.4.0/fool.toml")
    message(FATAL_ERROR "kit@1.4.0 was not installed into collection")
endif()
if(NOT EXISTS "${WORK}/collection/core@0.2.0/fool.toml")
    message(FATAL_ERROR "transitive core@0.2.0 was not installed into collection")
endif()
file(READ "${TAG_APP}/fool.lock" LOCK_TEXT)
if(NOT LOCK_TEXT MATCHES "source = \"git\"" OR NOT LOCK_TEXT MATCHES "commit = \"${COMMIT_V14}\"")
    message(FATAL_ERROR "fool.lock missing git source/commit:\n${LOCK_TEXT}")
endif()
# Verify offline check works with --locked.
run_fool("${TAG_APP}" check --locked)
expect("check tag_app --locked" OK LOG "0 error")

# 2. `rev` dependency with `[packages] install = "local"` via `fool i` short alias.
set(REV_APP "${WORK}/apps/rev_app")
file(MAKE_DIRECTORY "${REV_APP}/src")
file(WRITE "${REV_APP}/fool.toml"
     "[package]\nname = \"rev_app\"\nversion = \"0.1.0\"\n\n[packages]\ninstall = \"local\"\n\n[dependencies]\nkit = { git = \"${FILE_URL_PREFIX}${WORK_SLASH}/git/kit.git\", rev = \"${COMMIT_V1}\" }\n")
file(WRITE "${REV_APP}/src/main.fo" "#import @pack:kit;\nfn main() -> i32 { return kit::val(); }\n")
run_fool("${REV_APP}" i)
expect("fool i rev_app" OK LOG "installed kit 1\\.0\\.0" LOG "0 error" NOLOG "unknown key")
if(NOT EXISTS "${REV_APP}/packages/kit@1.0.0/fool.toml")
    message(FATAL_ERROR "rev_app did not install into local packages/")
endif()

# 3. `branch` dependency stays pinned on `install` (even from a clean packages/) and moves only on `update`.
set(BR_APP "${WORK}/apps/branch_app")
file(MAKE_DIRECTORY "${BR_APP}/src")
file(WRITE "${BR_APP}/fool.toml"
     "[package]\nname = \"branch_app\"\nversion = \"0.1.0\"\n\n[packages]\ninstall = \"local\"\n\n[dependencies]\nkit = { git = \"${FILE_URL_PREFIX}${WORK_SLASH}/git/kit.git\", branch = \"main\" }\n")
file(WRITE "${BR_APP}/src/main.fo" "#import @pack:kit;\nfn main() -> i32 { return kit::val(); }\n")
run_fool("${BR_APP}" install)
expect("install branch_app" OK LOG "installed kit 1\\.4\\.0" LOG "0 error" NOLOG "unknown key")

# Push a new commit to main (same version 1.4.0).
file(WRITE "${WORK}/work/kit/lib/lib.fo" "#import @pack:core;\npub fn val() -> i32 { return 11 + core::base(); }\n")
run_git("${WORK}/work/kit" add -A)
run_git("${WORK}/work/kit" commit -q -m "kit 1.4.0 advance")
run_git("${WORK}/work/kit" rev-parse HEAD)
string(STRIP "${GIT_OUT}" COMMIT_NEW)
run_git("${WORK}/work/kit" push -q origin main)

run_fool("${BR_APP}" install)
expect("reinstall branch_app stays pinned" OK LOG "already installed at")
file(REMOVE_RECURSE "${BR_APP}/packages")
run_fool("${BR_APP}" install)
expect("clean install branch_app with lock stays pinned" OK LOG "installed kit 1\\.4\\.0 \\(" NOLOG "locked at commit")
file(READ "${BR_APP}/fool.lock" BR_LOCK_OLD)
if(NOT BR_LOCK_OLD MATCHES "commit = \"${COMMIT_V14}\"")
    message(FATAL_ERROR "branch_app moved off locked commit during install:\n${BR_LOCK_OLD}")
endif()

run_fool("${BR_APP}" update kit)
expect("update branch_app kit" OK LOG "0 error" NOLOG "locked at commit")
file(READ "${BR_APP}/fool.lock" BR_LOCK_NEW)
if(NOT BR_LOCK_NEW MATCHES "commit = \"${COMMIT_NEW}\"")
    message(FATAL_ERROR "branch_app did not move to ${COMMIT_NEW} on fool update kit:\n${BR_LOCK_NEW}")
endif()

# 4. Run checks (offline after install) when linking is enabled.
if(NOT DEFINED SKIP_LINK_CHECK OR NOT SKIP_LINK_CHECK)
    run_fool("${TAG_APP}" run --no-debug-info)
    if(NOT RC EQUAL 14)
        message(FATAL_ERROR "tag_app run expected 14, got ${RC}:\n${LOG}")
    endif()
    run_fool("${REV_APP}" run --no-debug-info)
    if(NOT RC EQUAL 10)
        message(FATAL_ERROR "rev_app run expected 10, got ${RC}:\n${LOG}")
    endif()
    run_fool("${BR_APP}" run --no-debug-info)
    if(NOT RC EQUAL 15)
        message(FATAL_ERROR "branch_app run expected 15, got ${RC}:\n${LOG}")
    endif()
endif()

# 5. Fetch error messages: unknown tag, unreachable repo.
set(BAD_TAG "${WORK}/apps/bad_tag")
file(MAKE_DIRECTORY "${BAD_TAG}/src")
file(WRITE "${BAD_TAG}/fool.toml"
     "[package]\nname = \"bad_tag\"\n\n[dependencies]\nkit = { git = \"${FILE_URL_PREFIX}${WORK_SLASH}/git/kit.git\", tag = \"v9.9.9\" }\n")
file(WRITE "${BAD_TAG}/src/main.fo" "fn main() -> i32 { return 0; }\n")
run_fool("${BAD_TAG}" install)
expect("unknown tag error" FAIL LOG "tag 'v9\\.9\\.9' was not found")

set(BAD_URL "${WORK}/apps/bad_url")
file(MAKE_DIRECTORY "${BAD_URL}/src")
file(WRITE "${BAD_URL}/fool.toml"
     "[package]\nname = \"bad_url\"\n\n[dependencies]\nkit = { git = \"file:///nonexistent/fool-missing-repo.git\", tag = \"v1.0.0\" }\n")
file(WRITE "${BAD_URL}/src/main.fo" "fn main() -> i32 { return 0; }\n")
run_fool("${BAD_URL}" install)
expect("unreachable repo error" FAIL LOG "could not reach repository")

# 6. Manifest validation errors for git fields and [packages] install.
set(BAD_MAN "${WORK}/apps/bad_man")
file(MAKE_DIRECTORY "${BAD_MAN}/src")
file(WRITE "${BAD_MAN}/src/main.fo" "fn main() -> i32 { return 0; }\n")
file(WRITE "${BAD_MAN}/fool.toml" "[package]\nname = \"bad_man\"\n\n[packages]\ninstall = \"global\"\n")
run_fool("${BAD_MAN}" check)
expect("invalid packages.install" FAIL LOG "packages\\.install")

file(WRITE "${BAD_MAN}/fool.toml" "[package]\nname = \"bad_man\"\n\n[dependencies]\nkit = { tag = \"v1.0.0\" }\n")
run_fool("${BAD_MAN}" check)
expect("tag without git" FAIL LOG "require 'git'")

file(WRITE "${BAD_MAN}/fool.toml"
     "[package]\nname = \"bad_man\"\n\n[dependencies]\nkit = { git = \"${FILE_URL_PREFIX}${WORK_SLASH}/git/kit.git\", tag = \"v1.0.0\", branch = \"main\" }\n")
run_fool("${BAD_MAN}" check)
expect("multiple git selectors" FAIL LOG "at most one")

file(WRITE "${BAD_MAN}/fool.toml"
     "[package]\nname = \"bad_man\"\n\n[dependencies]\nkit = { git = \"${FILE_URL_PREFIX}${WORK_SLASH}/git/kit.git\", path = \"../kit\" }\n")
run_fool("${BAD_MAN}" check)
expect("git and path together" FAIL LOG "cannot specify both 'git' and 'path'")

# 7. A changed tag is fetched although fool.lock pinned the old one; a short rev works offline.
file(READ "${TAG_APP}/fool.toml" TAG_TOML)
string(REPLACE "tag = \"v1.4.0\"" "tag = \"v1.0.0\"" TAG_TOML "${TAG_TOML}")
file(WRITE "${TAG_APP}/fool.toml" "${TAG_TOML}")
run_fool("${TAG_APP}" check)
expect("check after changing the tag" FAIL LOG "was not fetched for tag:v1\\.0\\.0" LOG "fool install")
file(READ "${TAG_APP}/fool.lock" LOCK_TEXT)
if(NOT LOCK_TEXT MATCHES "ref = \"tag:v1\\.4\\.0\"")
    message(FATAL_ERROR "a check before 'install' rewrote the locked ref:\n${LOCK_TEXT}")
endif()
run_fool("${TAG_APP}" install)
expect("install after changing the tag" OK LOG "installed kit 1\\.0\\.0")
file(READ "${TAG_APP}/fool.lock" LOCK_TEXT)
if(NOT LOCK_TEXT MATCHES "commit = \"${COMMIT_V1}\"" OR NOT LOCK_TEXT MATCHES "ref = \"tag:v1\\.0\\.0\"")
    message(FATAL_ERROR "the changed tag was not locked:\n${LOCK_TEXT}")
endif()

string(SUBSTRING "${COMMIT_V1}" 0 8 SHORT_V1)
file(READ "${REV_APP}/fool.toml" REV_TOML)
string(REPLACE "${COMMIT_V1}" "${SHORT_V1}" REV_TOML "${REV_TOML}")
file(WRITE "${REV_APP}/fool.toml" "${REV_TOML}")
file(RENAME "${WORK}/git/kit.git" "${WORK}/git/kit.off")
run_fool("${REV_APP}" install)
expect("short rev offline" OK LOG "already installed at ${SHORT_V1}")
file(RENAME "${WORK}/git/kit.off" "${WORK}/git/kit.git")

# 8. Values that would reach the git command line or leave the install folder are refused.
file(WRITE "${BAD_MAN}/fool.toml"
     "[package]\nname = \"bad_man\"\n\n[dependencies]\nkit = { git = \"${FILE_URL_PREFIX}${WORK_SLASH}/git/kit.git\", rev = \"--upload-pack=nothing\" }\n")
run_fool("${BAD_MAN}" install)
expect("rev that is an option" FAIL LOG "must be a commit hash")
file(WRITE "${BAD_MAN}/fool.toml"
     "[package]\nname = \"bad_man\"\n\n[dependencies]\n\"../escaped\" = { git = \"${FILE_URL_PREFIX}${WORK_SLASH}/git/kit.git\" }\n")
run_fool("${BAD_MAN}" install)
expect("dependency name with a path" FAIL LOG "name of a git dependency")

# 9. A folder that `fool` did not make is never deleted.
set(OWN_APP "${WORK}/apps/own_app")
file(MAKE_DIRECTORY "${OWN_APP}/src" "${OWN_APP}/packages/kit@1.0.0")
file(WRITE "${OWN_APP}/packages/kit@1.0.0/NOTES" "mine\n")
file(WRITE "${OWN_APP}/fool.toml"
     "[package]\nname = \"own_app\"\n\n[packages]\ninstall = \"local\"\n\n[dependencies]\nkit = { git = \"${FILE_URL_PREFIX}${WORK_SLASH}/git/kit.git\", tag = \"v1.0.0\" }\n")
file(WRITE "${OWN_APP}/src/main.fo" "fn main() -> i32 { return 0; }\n")
run_fool("${OWN_APP}" install)
expect("existing folder is kept" FAIL LOG "move or delete it")
if(NOT EXISTS "${OWN_APP}/packages/kit@1.0.0/NOTES")
    message(FATAL_ERROR "fool install deleted a folder it did not make")
endif()

message(STATUS "pkg_git: all checks passed")
