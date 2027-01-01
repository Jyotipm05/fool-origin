cmake_minimum_required(VERSION 3.28)

project(foolc
        VERSION 0.1.0
        LANGUAGES CXX
        DESCRIPTION "The Fool Systems Programming Language Compiler Frontend"
)

# C++23 named modules need a generator that understands module dependency scanning (Ninja or
# Visual Studio) and a recent compiler (clang >= 17 with clang-scan-deps, GCC >= 14, MSVC 19.38+).
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT CMAKE_GENERATOR MATCHES "Ninja|Visual Studio")
    message(WARNING "foolc uses C++ named modules; configure with -G Ninja (see CMakePresets.json).")
endif()

# Put the compiler where the README says it is.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# Shared package, manifest, resolver, lockfile and platform library linked by both `foolc` and `fool` (TL1).
add_library(fool_pkg STATIC
        src/Common/Platform.cpp
        src/Common/StringInterner.cpp
        src/Common/Version.cpp
        src/Module/Sha256.cpp
        src/Module/Toml.cpp
        src/Module/TomlSelfTest.cpp
        src/Module/Manifest.cpp
        src/Module/Resolve.cpp
)
target_sources(fool_pkg
        PUBLIC
        FILE_SET CXX_MODULES
        BASE_DIRS src
        FILES
        src/Common/Common.ixx
        src/Common/Diagnostics.ixx
        src/Common/Platform.ixx
        src/Common/Version.ixx
        src/Module/Sha256.ixx
        src/Module/Toml.ixx
        src/Module/Manifest.ixx
        src/Module/Resolve.ixx
)
# `[package] fool = ">=0.3"` is compared with this (compiler_version in Manifest.cpp)
set_source_files_properties(src/Module/Manifest.cpp PROPERTIES
        COMPILE_DEFINITIONS "FOOL_COMPILER_VERSION=\"${PROJECT_VERSION}\"")
if (MSVC)
    target_compile_options(fool_pkg PRIVATE /W4 /permissive-)
else()
    target_compile_options(fool_pkg PRIVATE -Wall -Wextra -Wpedantic)
endif()
if (NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(fool_pkg PUBLIC Threads::Threads)
endif()

# User-facing CLI (`fool`, TL1): shares `fool_pkg` with `foolc`; downloads will live only here.
add_executable(fool
        tools/fool/main.cpp
        tools/fool/GitFetch.cpp
)
target_sources(fool
        PRIVATE
        FILE_SET CXX_MODULES
        BASE_DIRS tools/fool
        FILES
        tools/fool/GitFetch.ixx
)
target_link_libraries(fool PRIVATE fool_pkg)
if (MSVC)
    target_compile_options(fool PRIVATE /W4 /permissive-)
else()
    target_compile_options(fool PRIVATE -Wall -Wextra -Wpedantic)
endif()
if (WIN32)
    if (MSVC)
        target_sources(fool PRIVATE src/foolc.manifest)
    else()
        target_link_options(fool PRIVATE "LINKER:/MANIFEST:EMBED" "LINKER:/MANIFESTINPUT:${CMAKE_SOURCE_DIR}/src/foolc.manifest")
    endif()
    set_property(TARGET fool APPEND PROPERTY LINK_DEPENDS "${CMAKE_SOURCE_DIR}/src/foolc.manifest")
endif()

# Compiler Binary
add_executable(foolc
        src/main.cpp
        src/Driver/Options.cpp
        src/Driver/Check.cpp
        src/Driver/Build.cpp
        src/Driver/IRMerge.cpp
        src/Driver/Expect.cpp
        src/Driver/Explain.cpp
        src/Driver/Fix.cpp
        src/Lexer/Lexer.cpp
        src/Parser/Parser.cpp
        src/Parser/ParserDecl.cpp
        src/Parser/ParserMacro.cpp
        src/Parser/ParserTypes.cpp
        src/Parser/ParserStmt.cpp
        src/Macro/Macro.cpp
        src/Sema/ConstEval.cpp
        src/Sema/ConstMath.cpp
        src/Sema/SymbolTable.cpp
        src/Sema/TypeChecker.cpp
        src/Sema/TypeCheckerMatch.cpp
        src/Sema/TypeCheckerExpr.cpp
        src/Sema/TypeCheckerCasts.cpp
        src/Sema/TypeCheckerOptional.cpp
        src/Sema/TypeCheckerLambda.cpp
        src/Sema/TypeCheckerBounds.cpp
        src/Sema/CtorChecker.cpp
        src/Sema/TypeCheckerSerialize.cpp
        src/Sema/BorrowChecker.cpp
        src/HIR/HIR.cpp
        src/HIR/Lower.cpp
        src/HIR/LowerTypes.cpp
        src/HIR/LowerGenerics.cpp
        src/HIR/LowerFunctions.cpp
        src/HIR/LowerStatements.cpp
        src/HIR/LowerExpressions.cpp
        src/HIR/LowerCalls.cpp
        src/HIR/Drops.cpp
        src/MIR/MIR.cpp
        src/MIR/Build.cpp
        src/Codegen/LLVM/LLVMCodeGen.cpp
        src/Module/Hash128.cpp
        src/Module/BuildScript.cpp
        src/Module/BMICodec.cpp
        src/Module/BMICache.cpp
        src/Module/BMISelfTest.cpp
        src/Module/ModuleGraph.cpp
)
target_link_libraries(foolc PRIVATE fool_pkg)

# C++23 Module Interfaces directly inside src/
target_sources(foolc
        PUBLIC
        FILE_SET CXX_MODULES
        BASE_DIRS src
        FILES
        src/Lexer/Lexer.ixx
        src/AST/AST.ixx
        src/Parser/Parser.ixx
        src/Macro/Macro.ixx
        src/Sema/SemaBase.ixx
        src/Sema/ConstEval.ixx
        src/Sema/FormatPattern.ixx
        src/Sema/SymbolTable.ixx
        src/Sema/TypeChecker.ixx
        src/Sema/Sema.ixx
        src/Sema/BorrowChecker.ixx
        src/HIR/HIRCore.ixx
        src/HIR/Lowerer.ixx
        src/HIR/HIR.ixx
        src/MIR/MIR.ixx
        src/Codegen/LLVM/LLVMCodeGen.ixx
        src/Module/BMICache.ixx
        src/Module/BuildScript.ixx
        src/Module/ModuleGraph.ixx
        src/Driver/Options.ixx
        src/Driver/Check.ixx
        src/Driver/Build.ixx
        src/Driver/IRMerge.ixx
        src/Driver/Expect.ixx
)

# docs/errors.md built into foolc as text, for `foolc --explain T0046`
set(FOOL_ERRORS_INC "${CMAKE_BINARY_DIR}/generated/errors_doc.inc")
add_custom_command(OUTPUT "${FOOL_ERRORS_INC}"
        COMMAND ${CMAKE_COMMAND} -DINPUT=${CMAKE_SOURCE_DIR}/docs/errors.md -DOUTPUT=${FOOL_ERRORS_INC} -P ${CMAKE_SOURCE_DIR}/tests/embed_text.cmake
        DEPENDS "${CMAKE_SOURCE_DIR}/docs/errors.md" "${CMAKE_SOURCE_DIR}/tests/embed_text.cmake"
        COMMENT "Embedding docs/errors.md")
target_sources(foolc PRIVATE "${FOOL_ERRORS_INC}")
set_source_files_properties(src/Driver/Explain.cpp PROPERTIES OBJECT_DEPENDS "${FOOL_ERRORS_INC}")
target_include_directories(foolc PRIVATE "${CMAKE_BINARY_DIR}/generated")

# foolc's own small-object allocator (src/Common/Alloc.cpp) replaces the global operator new / delete of the compiler binary.
option(FOOL_ALLOCATOR "Use foolc's own small-object allocator for operator new / delete" ON)
if (FOOL_ALLOCATOR)
    target_sources(foolc PRIVATE src/Common/Alloc.cpp)
endif()

if (MSVC)
    target_compile_options(foolc PRIVATE /W4 /permissive-)
else()
    target_compile_options(foolc PRIVATE -Wall -Wextra -Wpedantic)
endif()

# The compiler runs on a thread of its own with a large stack (fool::platform::run_with_stack in src/Common/Platform.cpp), not on
# the main thread, whose stack is 1 MiB on Windows and set by `ulimit -s` elsewhere.
if (WIN32)
    # UTF-8 as the process code page (src/foolc.manifest): paths and arguments with non-ASCII characters
    if (MSVC)
        target_sources(foolc PRIVATE src/foolc.manifest)
    else()
        target_link_options(foolc PRIVATE "LINKER:/MANIFEST:EMBED" "LINKER:/MANIFESTINPUT:${CMAKE_SOURCE_DIR}/src/foolc.manifest")
    endif()
    set_property(TARGET foolc APPEND PROPERTY LINK_DEPENDS "${CMAKE_SOURCE_DIR}/src/foolc.manifest")
endif()

# .flbmi cache entries are keyed on a fingerprint of everything that decides what the parser produces
# (lexer, parser, AST, arena, codec), so a compiler built from different frontend sources never reuses
# an entry written by another one. Editing one of these files re-runs CMake and refreshes the hash.
set(FOOL_FRONTEND_SOURCES
        src/Common/Common.ixx src/Lexer/Lexer.ixx src/Lexer/Lexer.cpp src/AST/AST.ixx
        src/Parser/Parser.ixx src/Parser/Parser.cpp src/Parser/ParserDecl.cpp src/Parser/ParserMacro.cpp
        src/Parser/ParserTypes.cpp src/Parser/ParserStmt.cpp
        src/Module/BMICache.ixx src/Module/BMICodec.cpp src/Module/Sha256.ixx src/Module/Sha256.cpp)
set(FOOL_FRONTEND_HASHES "")
foreach(FRONTEND_SOURCE ${FOOL_FRONTEND_SOURCES})
    file(SHA256 "${CMAKE_SOURCE_DIR}/${FRONTEND_SOURCE}" FRONTEND_SOURCE_HASH)
    string(APPEND FOOL_FRONTEND_HASHES "${FRONTEND_SOURCE}:${FRONTEND_SOURCE_HASH};")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/${FRONTEND_SOURCE}")
endforeach()
string(SHA256 FOOL_FRONTEND_FINGERPRINT "${FOOL_FRONTEND_HASHES}")
set_source_files_properties(src/Module/BMICache.cpp PROPERTIES
        COMPILE_DEFINITIONS "FOOL_FRONTEND_FINGERPRINT=\"${FOOL_FRONTEND_FINGERPRINT}\"")

# ==============================================================================
# CTest Integration
# ==============================================================================
include(CTest)

if (BUILD_TESTING)
    # Tests are registered as groups: each group is one ctest test that runs many cases through tests/run_cases.cmake and
    # reports every failing case (with its command and output) instead of stopping at the first. The cases of a group are
    # written to <build>/test_cases/<group>.txt now, at configure time; see the header of tests/run_cases.cmake for the format.
    # Run one case on its own with: cmake -DFOOLC=<foolc> -DSOURCE_DIR=<repo> -DBINARY_DIR=<build>
    #                                     -DCASES=<build>/test_cases/<group>.txt -DONLY=<case name regex> -P tests/run_cases.cmake
    set(FOOL_CASES_DIR "${CMAKE_BINARY_DIR}/test_cases")

    function(fool_group_begin GROUP)
        file(WRITE "${FOOL_CASES_DIR}/${GROUP}.txt" "")
    endfunction()

    # fool_case(<group> <ok|fail|golden> <name> <command...> [EXTRA <regex or golden file>])
    # The command is the program and its arguments; @FOOLC@, @CMAKE@, @SOURCE@ and @BINARY@ stand for the foolc binary, cmake,
    # the source tree and the build tree.
    function(fool_case GROUP KIND NAME)
        cmake_parse_arguments(CASE "" "EXTRA" "" ${ARGN})
        string(JOIN "@@" COMMAND_TEXT ${CASE_UNPARSED_ARGUMENTS})
        set(EXTRA "${CASE_EXTRA}")
        if(EXTRA STREQUAL "")
            set(EXTRA "@NONE@")
        endif()
        foreach(FIELD NAME COMMAND_TEXT EXTRA)
            string(REPLACE ";" "@SEMI@" ${FIELD} "${${FIELD}}")
            string(REPLACE "[" "@LB@" ${FIELD} "${${FIELD}}")
            string(REPLACE "]" "@RB@" ${FIELD} "${${FIELD}}")
        endforeach()
        file(APPEND "${FOOL_CASES_DIR}/${GROUP}.txt" "${KIND}\t${NAME}\t${COMMAND_TEXT}\t${EXTRA}\n")
    endfunction()

    # Registers the group as the ctest test foolc_<group>.
    function(fool_group_test GROUP)
        add_test(NAME "foolc_${GROUP}"
                 COMMAND ${CMAKE_COMMAND} -DFOOLC=$<TARGET_FILE:foolc> -DSOURCE_DIR=${CMAKE_SOURCE_DIR} -DBINARY_DIR=${CMAKE_BINARY_DIR}
                         -DCASES=${FOOL_CASES_DIR}/${GROUP}.txt -P "${CMAKE_SOURCE_DIR}/tests/run_cases.cmake")
        set_tests_properties("foolc_${GROUP}" PROPERTIES LABELS "${ARGN}")
    endfunction()

    # One case per file: `foolc -q <flags> <file>` must exit with 0 (negative fixtures are annotated with `// expect-error:`
    # comments and foolc succeeds only when exactly those errors are reported).
    function(fool_file_cases GROUP FLAGS)
        foreach(FILE ${ARGN})
            file(RELATIVE_PATH REL "${CMAKE_SOURCE_DIR}" "${FILE}")
            fool_case(${GROUP} ok "${REL}" @FOOLC@ -q ${FLAGS} "${FILE}")
        endforeach()
    endfunction()

    # Golden-file cases: the output of `foolc -q <flag> [more flags] <file>` equals <file>.expected, plainly and on the tree
    # decoded from the .flbmi encoding (--bmi-roundtrip), which is what a cache hit hands to the type checker. The file is
    # named relative to the source folder (the cases run there), so paths in the output (run-time messages) are the same on
    # every machine.
    function(fool_golden_cases GROUP DIR FLAG)
        file(GLOB FILES LIST_DIRECTORIES false CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/${DIR}/*.fo")
        foreach(FILE ${FILES})
            get_filename_component(NAME "${FILE}" NAME_WE)
            fool_case(${GROUP} golden "${DIR}/${NAME}" @FOOLC@ -q ${FLAG} ${ARGN} "tests/${DIR}/${NAME}.fo"
                      EXTRA "${CMAKE_SOURCE_DIR}/tests/${DIR}/${NAME}.expected")
            fool_case(${GROUP} golden "${DIR}/${NAME} (bmi roundtrip)" @FOOLC@ -q ${FLAG} ${ARGN} --bmi-roundtrip "tests/${DIR}/${NAME}.fo"
                      EXTRA "${CMAKE_SOURCE_DIR}/tests/${DIR}/${NAME}.expected")
        endforeach()
    endfunction()

    foreach(GROUP workspace project packages sources negative positive borrow warn bmi calls types reflection hir mir llvm run programs)
        fool_group_begin(${GROUP})
    endforeach()

    # 1. Whole workspace: resolves every import, orders the module graph and runs the type checker over stdlib/ and
    #    examples/ (including import-template instantiations), for the host and for other hosted targets to exercise
    #    @target / @if / platform file selection (wasm/wasi are not listed: the stdlib has no std::io / std::net backend
    #    for them yet), under the borrow checker, with the .flbmi round trip, with every HIR-lowered function built into a
    #    verified MIR graph, and with the bound calls of examples/03_middle_defaults.
    fool_case(workspace ok "check" @FOOLC@ --project -I stdlib -I examples)
    foreach(TARGET_TRIPLE linux-aarch64 darwin-aarch64 windows-x86_64)
        fool_case(workspace ok "check for ${TARGET_TRIPLE}" @FOOLC@ --project --target ${TARGET_TRIPLE} -I stdlib -I examples)
    endforeach()
    fool_case(workspace ok "check under the borrow checker" @FOOLC@ --project --check-borrow -I stdlib -I examples)
    fool_case(workspace ok "bmi round trip" @FOOLC@ --project --bmi-roundtrip --check-borrow --warn-shadow -I stdlib -I examples)
    fool_case(workspace ok "mir of every function" @FOOLC@ -q --project --dump-mir -I stdlib -I examples)
    fool_case(workspace ok "bound calls" @FOOLC@ --project --dump-calls -I stdlib -I examples
              EXTRA "call render_box \\([0-9]+:[0-9]+\\): x=arg0 y=arg1 scale=default width=arg2 height=arg3 depth=default")
    fool_group_test(workspace smoke project targets borrow bmi mir calls)

    # 2. Project-mode fixtures (valid import-template instantiations, graph errors that must be reported, visibility, path
    #    imports). A case labelled `negative` expects foolc to reject the project: a plain non-zero exit and the message.
    #    Any other case passes when foolc succeeds and its output matches.
    function(add_foolc_run_test NAME DIR REGEX LABELS)
        set(extra_flags ${ARGN})
        if("negative" IN_LIST LABELS)
            set(KIND fail)
        else()
            set(KIND ok)
        endif()
        if("packages" IN_LIST LABELS)
            set(GROUP packages)
        else()
            set(GROUP project)
        endif()
        string(REGEX REPLACE "^foolc_" "" CASE_NAME "${NAME}")
        fool_case(${GROUP} ${KIND} "${CASE_NAME}" @FOOLC@ --project ${extra_flags} -I "tests/project/${DIR}" EXTRA "${REGEX}")
    endfunction()

    function(add_project_test NAME DIR REGEX LABELS)
        add_foolc_run_test("${NAME}" "${DIR}" "${REGEX}" "${LABELS}")
    endfunction()

    add_project_test(foolc_project_templates_ok ok "1 instantiation.s.\\), 0 error" "project;positive")
    add_project_test(foolc_project_cycle cycle "circular module dependency" "project;negative")
    add_project_test(foolc_project_unresolved unresolved "unresolved import" "project;negative")
    add_project_test(foolc_project_bad_template bad_template "has no template parameter" "project;negative")
    # Modules: each unit (one stem in one folder) is a module named by its path; a name that is both a file and a folder
    # names the file, and an import of a folder is an error that says to import a module of it or write a re-export module.
    add_project_test(foolc_project_file_modules file_modules "2 module.s. from 2 file.s.*, 0 error" "project;positive")
    add_project_test(foolc_project_folder_import folder_import "unresolved import 'tools': '[^']*tools' is a folder, and an import names a file; import one of its modules .'tools:name'., or write 'tools.fo' beside the folder" "project;negative")
    add_project_test(foolc_project_unit_and_folder unit_and_folder "3 module.s. from 3 file.s.*, 0 error" "project;positive")
    # Parts: `module m[part];` files are imported only by files of `m`, with `#import [part];`; a part sees only what it imports.
    add_project_test(foolc_project_parts_outside parts_outside "'net:http.parse' names a part of the module 'net:http': only the module's own files import it, as '#import \\[parse\\];'" "project;negative")
    add_project_test(foolc_project_parts_orphan parts_bad "'orphan.x.fl' is the part 'x' of a module 'orphan', but this folder has no 'orphan.fo'" "project;negative")
    add_project_test(foolc_project_parts_missing parts_bad "module 'm' has no part 'missing'" "project;negative")
    add_project_test(foolc_project_parts_self parts_bad "part 'b' of module 'm' imports itself" "project;negative")
    add_project_test(foolc_project_parts_cycle parts_bad "circular module dependency: m\\[(c|d)\\] -> m\\[(d|c)\\] -> m\\[(c|d)\\]" "project;negative")
    add_project_test(foolc_project_parts_mod parts_mod "field 'code' of 'Status' is visible only in its module 'net:http' \\(it is written `mod`\\)" "project;negative")
    add_project_test(foolc_project_parts_isolated parts_mod "http.kinds.fl:[0-9]+:[0-9]+: error[^:]*: call to undeclared function 'base'" "project;negative")
    # File names: `stem[.part][@target]...`. Only the platform files whose targets all match are compiled, `-v` lists the others,
    # and an import whose files are all for other targets says so. Bad names are errors; the old `_posix` style is a warning.
    add_foolc_run_test(foolc_project_file_names_ok file_names_ok "skipped '[^']*tool@windows.fl': its @targets do not match linux-x86_64.*3 module.s. from 5 file.s.*, 0 error" "project;positive" --target linux-x86_64 -v)
    add_foolc_run_test(foolc_project_file_names_target file_names_ok "unresolved import 'extra': its files are for other targets .'extra@posix@x86_64.fo' does not match windows-x86_64" "project;negative" --target windows-x86_64)
    add_foolc_run_test(foolc_project_file_names_bad file_names_bad "'a.b.c.fl' does not follow the file-name grammar: a file has at most one part.*'m@mars.fo': unknown target '@mars' .known targets: linux, .*rename 'old_posix.fo' to 'old@posix.fo'.*'t@linux@linux.fo' names the target '@linux' twice" "project;negative" --target linux-x86_64)
    # `#params` is written once per module, in its main unit (.fo, else .fl): not in a second file, a part or a platform file.
    add_foolc_run_test(foolc_project_params_bad params_bad "'engine.fl' is not the module's main file; write '#params' once, in 'engine.fo'.*'engine.inner.fo' is a part: a part takes the template parameters of its module.*'engine@linux.fl' is a platform file: the parameters are the same for every target" "project;negative" --target linux-x86_64)
    add_project_test(foolc_project_parts_args parts_args "3 module.s. from 3 file.s. for [^ ]+ .2 instantiation.s.., 0 error" "project;positive")
    add_project_test(foolc_project_parts_args_error parts_args_error "http.impl.fl:6:12: error[^:]*: .*not_declared.*note: errors above occurred in instantiation 'net:http<FAST=1>@[^']*' .in its part 'net:http\\[impl\\]'" "project;negative")
    # An interface (.fo) without an implementation file (.fl) is valid; calls across the import are still type-checked.
    add_project_test(foolc_project_interface_only interface_only "2 module.s. from 2 file.s.*, 0 error" "project;positive")
    # Every module has a main `.fo`; a `.fl`, `.fex`, platform file or part only extends it.
    add_project_test(foolc_project_no_main_fo no_main_fo "lone.fl:1:1: error[^:]*: .lone.fl. belongs to the module .lone., which has no main file .lone.fo." "project;negative")
    # Within a package, two modules under one prefix (a `#prefix`, or none: the package's) may not export the same name.
    add_project_test(foolc_project_prefix_clash prefix_clash "b.fo:3:1: error[^:]*: 'area' is exported by two modules under the prefix 'geo': 'a' and 'b'.*a.fo:3:1: note: 'area' of 'a' is declared here.*d.fo:1:1: error[^:]*: 'Shape' is exported by two modules of its package: 'c' and 'd'" "project;negative")
    # `use` names an import's names without their prefix; `pub use` re-exports them (and counts in the uniqueness check).
    add_project_test(foolc_project_use_forms use_forms "checked 3 module.* 0 error.s." "project;positive")
    add_project_test(foolc_project_use_bad use_bad "main.fo:4:1: error[^:]*: 'nowhere' is not the prefix of an import.*main.fo:5:1: error[^:]*: 'volume' is not exported under 'geometry'.*main.fo:8:68: error[^:]*: call to undeclared function 'perimeter'.*shapes.fo:5:1: error[^:]*: 'area' is exported by two modules under the prefix 'shapes'" "project;negative")
    # `type` aliases are transparent, through a prefix and with parameters.
    add_project_test(foolc_project_type_alias type_alias "checked .* 0 error.s." "project;positive")
    add_project_test(foolc_project_type_alias_bad type_alias_bad "main.fo:4:13: error[^:]*: the type alias 'Loop' stands for itself.*main.fo:9:12: error[^:]*: the type alias 'Box' takes 1 type argument.s., not 0.*main.fo:10:12: error[^:]*: the type alias 'Hidden' is private to 'geo.fo'" "project;negative")
    # A package named with '-' is imported with '_' (`@pack:my_lib` is `my-lib`), and its prefix is `my_lib::`.
    add_project_test(foolc_project_pkg_hyphen pkg_hyphen "checked 2 module.s. .* 0 error.s." "project;packages;positive")
    # A package's entry file: `#import @pack:name;` imports lib.fo, or `[package] lib_file`.
    add_project_test(foolc_project_pkg_entry pkg_entry "checked .* 0 error.s." "project;packages;positive")
    add_project_test(foolc_project_pkg_entry_bad pkg_entry_bad "fool.toml:4:12: error[^:]*: 'lib_file' names a '.fo' file.*fool.toml:5:[0-9]+: error[^:]*: 'package.export' names the file 'nothere.fo'.*not 'geo/../x'.*not 'a.fo'.*not '[*]/x'.*main.fo:1:1: error[^:]*: unresolved import '@pack:bare': the package 'bare' has no entry file 'lib.fo'.*'hidden' is not exported by the package 'shapes'; its fool.toml 'export' lists: solid, geo/[*].*'geo/deep/core' is not exported by the package 'shapes'" "project;packages;negative")
    add_project_test(foolc_project_generics_prefix_bad generics_prefix_bad "main.fo:4:13: error[^:]*: type arguments follow the type's name, not the prefix: 'kit::...::Stack<...>'.*main.fo:5:13: error[^:]*: 'kit::is_green' is not generic: remove the type arguments.*main.fo:6:13: error[^:]*: 'kit::twice' takes 1 type argument.s., the call gives 2" "project;packages;negative")
    # The prelude: off by default, on for a project with `[package] prelude = true`.
    add_project_test(foolc_project_prelude_on prelude_on "checked .* 0 error.s., 0 warning" "project;positive")
    add_project_test(foolc_project_prelude_off prelude_off "main.fo:3:5: error[^:]*: unknown type .Vec." "project;negative")
    # `#prefix` is written only in the module's main `.fo`
    add_project_test(foolc_project_prefix_not_fo prefix_not_fo "geo.fl:1:1: error[^:]*: .#prefix. is written in the module.s main ..fo. file ..geo.fo.., not in .geo.fl." "project;negative")
    add_project_test(foolc_project_import_type_mismatch import_type_mismatch
                     "cannot convert 'i64' to 'i32'.*argument 'scale' of call to 'geometry::dot'" "project;negative")

    # Unknown type names (every module is loaded in project mode): one case per place a type is written.
    foreach(UNKNOWN MissingField MissingParam MissingLocal MissingPointee MissingCast MissingSize MissingFnParam MissingGlobal)
        add_project_test(foolc_project_unknown_type_${UNKNOWN} unknown_types "main.fo:[0-9]+:[0-9]+: error[^:]*: unknown type '${UNKNOWN}'" "project;negative")
    endforeach()

    # The buffer, the length and the capacity of the standard library's collections cannot be reached from outside.
    foreach(PRIVATE "'length' of 'Vec'" "'capacity' of 'Vec'" "'data' of 'Vec'" "'length' of 'String'")
        string(MAKE_C_IDENTIFIER "${PRIVATE}" PRIVATE_ID)
        add_project_test(foolc_project_std_private${PRIVATE_ID} std_private_fields "field ${PRIVATE} is private to" "project;negative")
    endforeach()

    # Visibility: `pub`, the privacy unit (same-stem files), and namespaces across files.
    add_foolc_run_test(foolc_project_vis_ok vis_ok "3 module.s. from 5 file.s.*, 0 error" "project;positive" --target linux-x86_64)
    add_project_test(foolc_project_vis_private_function vis_private "function 'internal_helper' is private to 'lib.fo'" "project;negative")
    add_project_test(foolc_project_vis_private_other_file vis_private "other.fo:[0-9]+:[0-9]+: error[^:]*: function 'internal_helper' is private" "project;negative")
    add_project_test(foolc_project_vis_private_field vis_private "field 'closed' of 'Box' is private to 'lib.fo'; declare it `pub` inside the class" "project;negative")
    add_project_test(foolc_project_vis_private_method vis_private "method 'Box::peek' is private to 'lib.fo'" "project;negative")
    add_project_test(foolc_project_vis_private_constant vis_private "constant 'HIDDEN_CONST' is private to 'lib.fo'" "project;negative")
    add_project_test(foolc_project_vis_private_type vis_private "type 'Hidden' is private to 'lib.fo'" "project;negative")
    add_project_test(foolc_project_vis_private_namespace vis_private "function 'closed_ns::g' is private to 'lib.fo'" "project;negative")
    add_project_test(foolc_project_vis_note vis_private "note: 'internal_helper' is declared here without `pub`" "project;negative")
    # The names a macro template writes are looked up in the macro's module (its private ones too), before the caller's.
    add_project_test(foolc_project_macro_home macro_home "0 error.s., 1 warning.*main.fo:26:20: warning: the macro's module 'lib' has no 'only_here', so the name is looked up where the macro is used" "project;positive")


    # Path imports: roots (@src, @lib, @sup, @std, relative), `{a, b} from`, `pub #import`, files loaded on demand.
    add_project_test(foolc_project_import_forms import_forms "checked [0-9]+ module.s. from [0-9]+ file.s. for [a-z]+-[a-z0-9_]+ .0 instantiation.s.., 0 error" "project;positive")
    add_project_test(foolc_project_import_lazy lazy/app "2 module.s. from 2 file.s.*, 0 error" "project;positive")
    # `impl T { ... }` and `fn T::name` belong to the module that declares the class or struct.
    add_project_test(foolc_project_impl_other_module impl_coherence "main.fo:9:[0-9]+: error[^:]*: 'area' cannot be a member of 'Square', which belongs to another module" "project;negative")
    add_project_test(foolc_project_impl_std_type impl_coherence "main.fo:12:[0-9]+: error[^:]*: 'total' cannot be a member of 'Vec', which belongs to another module" "project;negative")
    add_project_test(foolc_project_import_missing_name import_names "'nothing' is not declared in 'math'" "project;negative")
    add_project_test(foolc_project_import_private_name import_names "'hidden' is private to 'math.fo'" "project;negative")
    add_project_test(foolc_project_import_not_selected import_names "main.fo:6:[0-9]+: error[^:]*: .*'mul'" "project;negative")
    add_project_test(foolc_project_import_reexport_narrowed import_names "reexport.fo:[0-9]+:[0-9]+: error[^:]*: .*'whisper'" "project;negative")
    add_project_test(foolc_project_import_no_package import_errors "package 'nothere' is not installed" "project;negative")
    add_project_test(foolc_project_import_no_file import_errors "unresolved import 'nowhere:file': no file '[^']*nowhere/file.fo', '.fl' or '.fex'" "project;negative")
    add_project_test(foolc_project_import_drive import_errors "unresolved import ':z:nothing': no file 'Z:/nothing.fo', '.fl' or '.fex'" "project;negative")
    fool_group_test(project project positive negative)

    # 3. fool.toml / overwrite.toml: package lookup in the project's `packages` folder and in shared collections.
    function(add_package_test NAME DIR REGEX LABELS)
        add_foolc_run_test("${NAME}" "${DIR}" "${REGEX}" "${LABELS}" --show-packages ${ARGN})
    endfunction()

    fool_case(packages ok "toml selftest" @FOOLC@ --toml-selftest EXTRA "toml selftest: ok .*manifest selftest: ok")
    # Only what is imported is loaded: the unused package next to `shapes` has a syntax error and is never read.
    add_package_test(foolc_pkg_local pkg_local "project geometry-app 0.3.0.*shapes 1 -> tests/project/pkg_local/packages/shapes.*checked 2 module.s. from 2 file.s.*, 0 error" "project;packages;positive")
    # `pkg` names are visible in every module of their package (also inside an installed package), `mod` names in every file
    # of their module; both hold for functions, namespaces, fields and macros.
    add_package_test(foolc_pkg_vis_ok pkg_vis_ok "checked 6 module.s. from 6 file.s.*, 0 error" "project;packages;positive")
    # A project module and a dependency's module with the same path stay two modules: the project's carries its package too.
    add_package_test(foolc_pkg_same_module pkg_same_module "checked 3 module.s. from 3 file.s.*, 0 error" "project;packages;positive")
    # The names of another package are written after its prefix: the package name, its own `[package] prefix`, or the prefix
    # the project gives the dependency; `as p` gives one file its own, and `{a} from` / `* from` bring names in without one.
    add_package_test(foolc_pkg_prefix pkg_prefix "checked 6 module.s. from 9 file.s.*, 0 error" "project;packages;positive")
    add_package_test(foolc_pkg_prefix_bad pkg_prefix_bad "9 error.*main.fo:6:12: error[^:]*: call to undeclared function 'square'.*main.fo:6:24: error[^:]*: unknown name 'shapes' in qualified path.*main.fo:6:44: error[^:]*: unknown name 'geokit' in qualified path.*main.fo:6:65: error[^:]*: unknown name 'vec' in qualified path.*main.fo:6:83: error[^:]*: unknown name 'edge' in qualified path.*main.fo:13:12: error[^:]*: call to undeclared function 'sh::volume'.*main.fo:13:28: error[^:]*: call to undeclared function 'sh::solid::volume'.*main.fo:13:51: error[^:]*: call to undeclared function 'area'.*main.fo:13:64: error[^:]*: unknown name 'geo' in qualified path" "project;packages;negative")
    # Two types of one name are two types: the local `Point` is not the `Point` of the package `maps` (tests/programs/same_named_types
    # builds and runs three of them side by side).
    add_package_test(foolc_pkg_same_type_bad pkg_same_type_bad "main.fo:6:20: error[^:]*: cannot convert 'Point' to 'Point': they are two types, declared in the modules 'maps:geo' and 'type_app:main'" "project;packages;negative")
    add_package_test(foolc_pkg_vis_bad pkg_vis_bad "3 error.*main.fo:5:12: error[^:]*: function 'util_mod' is visible only in its module 'vis_app:util' .it is written `mod`.*main.fo:5:25: error[^:]*: function 'shapes::area_pkg' is visible only in its package .it is written `pkg`.; declare it `pub` to use it from another package.*main.fo:5:46: error[^:]*: function 'shapes::area_mod' is visible only in its module 'shapes:area'" "project;packages;negative")
    add_package_test(foolc_pkg_vis_macro pkg_vis_macro "main.fo:6:12: error[^:]*: unknown macro '.area_twice' .*`pkg` in a module of this package" "project;packages;negative")
    # A member is never more visible than its type; the functions of an `impl` of a `pkg` interface are package-only (classes and enums).
    add_package_test(foolc_pkg_type_ok pkg_type_ok "checked 2 module.s. from 2 file.s.*, 0 error" "project;packages;positive")
    add_package_test(foolc_pkg_type_bad pkg_type_bad "5 error.*main.fo:8:12: error[^:]*: field 'value' of 'Hidden' is visible only in its package, because the class 'Hidden' is written `pkg`.*main.fo:8:27: error[^:]*: method 'Hidden::twice' is visible only in its package.*main.fo:8:44: error[^:]*: method 'Shape::rawSide' is visible only in its package.*main.fo:8:62: error[^:]*: field 'n' of 'Cell' is visible only in its module 'type_app:util', because the class 'Cell' is written `mod`.*main.fo:8:71: error[^:]*: method 'Cell::get' is visible only in its module 'type_app:util'" "project;packages;negative")
    # D5: `#friend` / `#grant` are removed; `pkg` members and a `pkg interface` open a type to the other modules of its package.
    add_package_test(foolc_pkg_iface_ok pkg_iface_ok "checked 3 module.s. from 3 file.s.*, 0 error" "project;packages;positive")
    add_package_test(foolc_pkg_iface_bad_private pkg_iface_bad "main.fo:8:22: error[^:]*: field 'id' of 'Token' is private" "project;packages;negative")
    add_package_test(foolc_pkg_iface_bad_pkg_field pkg_iface_bad "main.fo:8:29: error[^:]*: field 'tag' of 'Token' is visible only in its package" "project;packages;negative")
    add_package_test(foolc_pkg_iface_bad_pkg_method pkg_iface_bad "main.fo:8:37: error[^:]*: method 'Token::label' is visible only in its package" "project;packages;negative")
    add_package_test(foolc_pkg_iface_bad_iface pkg_iface_bad "main.fo:8:49: error[^:]*: method 'Token::secret' is visible only in its package" "project;packages;negative")
    add_package_test(foolc_pkg_iface_bad_function pkg_iface_bad "main.fo:8:62: error[^:]*: .*function 'helper'" "project;packages;negative")
    add_package_test(foolc_pkg_global pkg_global "collections:.*pkg_global/collection.*mathx 2 -> tests/project/pkg_global/collection/mathx.*localtool [*] -> tests/project/pkg_global/packages/localtool.*checked 3 module.s. from 3 file.s.*, 0 error" "project;packages;positive")
    add_package_test(foolc_pkg_override pkg_override "tools 1.9.0 -> tests/project/pkg_override/checkout/tools.*checked 2 module.s. from 2 file.s.*, 0 error" "project;packages;positive")
    add_package_test(foolc_pkg_chain pkg_chain "outer 1 -> tests/project/pkg_chain/packages/outer.*checked 3 module.s. from 3 file.s.*, 0 error" "project;packages;positive")
    add_package_test(foolc_pkg_renamed_folders pkg_folders "project renamed-folders .*src: source, lib: vendor.*checked 3 module.s. from 3 file.s.*, 0 error" "project;packages;positive")
    # PK8: pre-releases, build metadata; PK12: a copy that needs a newer foolc is skipped, a project that does stops
    add_package_test(foolc_pkg_prerelease pkg_prerelease "needs foolc: >=0.1 .this is [0-9.]+.*kit 1.0.0-beta.3[+]build.7 -> [^ ]*kit@1.0.0-beta.3 .*0 error.*skipped '[^']*kit@1.2.0': package 'kit' needs foolc >=99 .this is [0-9.]+." "project;packages;positive" --locked)
    add_package_test(foolc_pkg_fool_version pkg_fool_version "fool.toml:3:8: error.L0105.: 'future-app' needs foolc >=99 .this is [0-9.]+.; install a newer foolc" "project;packages;negative" --locked)
    # PK13/PK14: dependency kinds (dev, build, optional, per system), default features and feature links
    add_package_test(foolc_pkg_dep_kinds pkg_dep_kinds "features on: fast more.*core 1 .no default features. -> .*linuxonly 1 -> [^ ]*linuxonly.*winonly 1 -> absent: only for windows .this build is for linux.*extra 1 .optional. -> [^ ]*extra.*spare 1 .optional. -> absent: optional and off.*testkit 1 .dev. -> .*gen 1 .build. -> .*core 1.0.0 -> [^ ]* .installed, locked. features: speed.*checked [0-9]+ module.s. from [0-9]+ file.s.*, 0 error" "project;packages;positive" --locked --target linux-x86_64)
    add_package_test(foolc_pkg_dep_kinds_bad pkg_dep_kinds_bad "feature 'more' requires 'dep:nothing', but 'nothing' is not a dependency of this package.*feature 'more' requires 'plain/none', but the package 'plain' has no feature 'none'.*'testkit' is a dev-dependency: only the project's tests, examples and benchmarks import it, not its src/ files.*'winonly' of 'kinds-bad' is not in this build: it is only for windows .this build is for linux.*'extra' of 'kinds-bad' is not in this build: it is optional and off" "project;packages;negative" --locked --target linux-x86_64)
    # PK21: package metadata, shown and checked
    add_package_test(foolc_pkg_metadata pkg_metadata "license: MIT OR Apache-2.0.*keywords: net, tls.*categories: network.*0 error" "project;packages;positive" --locked)
    add_package_test(foolc_pkg_metadata_bad pkg_metadata_bad "error.L0106.: 'package.license' must be an SPDX expression such as .MIT. or .MIT OR Apache-2.0., not 'MIT or Apache'.*'package.homepage' must be a web address .https://....*warning: 'package.readme' names 'MISSING.md'.*'package.keywords' holds at most 5 words, not 6" "project;packages;negative" --locked)
    add_package_test(foolc_pkg_version pkg_version "main.fo:1:1: error[^:]*: unresolved import '@pack:shapes:area': package 'shapes' 1.2.0 in '[^']*packages/shapes' does not satisfy the required version '2'" "project;packages;negative")
    add_package_test(foolc_pkg_facts pkg_facts "checked [0-9]+ module.s. from [0-9]+ file.s.*, 0 error.*warning: 'option[(][.][.][.][)]' is written '@option[(][.][.][.][)]' now" "project;packages;positive")
    add_package_test(foolc_pkg_facts_bad pkg_facts_bad "error\\[L0104\\]: \\[info\\]\\.bad_list must be a bool, an integer or a string, not an array" "project;packages;negative")
    add_package_test(foolc_pkg_facts_errors pkg_facts_errors "10 error.*error\\[T0005\\]: 'SECRET' is not allowed in a top-level @if that controls imports.*'nope' is not a direct dependency.*has no \\[info\\] key 'missing_key'.*has no feature 'missing_feat'.*invalid version requirement 'not-a-req!!'.*'not-a-ver' is not a valid version.*has no option 'no_opt'.*'kti' is not a direct dependency of this package .direct dependencies: kit.*binary '~' is only for compile-time version requirement checks.*cannot convert text to 'i32' in initialization of 'v'" "project;packages;negative")
    add_package_test(foolc_pkg_git_source pkg_missing "package 'remote' is not installed .expected in '[^']*packages/remote'; also looked in '[^']*shared-one/remote', '[^']*shared-two/remote'.; install it with 'fool install' .source: 'https://example.com/remote.git'" "project;packages;negative")
    add_package_test(foolc_pkg_bad_path pkg_missing "dependency 'nopath' points to '[^']*does/not/exist', which is not a folder" "project;packages;negative")
    add_package_test(foolc_pkg_undeclared pkg_missing "package 'undeclared' is not installed" "project;packages;negative")
    add_package_test(foolc_pkg_manifest_types pkg_badtoml "fool.toml:3:11: error[^:]*: 'package.version' must be a string, not an integer" "project;packages;negative")
    add_package_test(foolc_pkg_manifest_folder pkg_badtoml "fool.toml:4:7: error[^:]*: 'src' must be a folder inside the project, not '..'" "project;packages;negative")
    # stdout and stderr are two streams: each message gets its own test rather than relying on how they interleave.
    add_package_test(foolc_pkg_manifest_folder_default pkg_badtoml "src: src, lib: lib" "project;packages;negative")
    add_package_test(foolc_pkg_manifest_dependency pkg_badtoml "fool.toml:9:9: error[^:]*: dependency 'wrong' must be a version string or a table, not an integer" "project;packages;negative")
    add_package_test(foolc_pkg_manifest_dependency_path pkg_badtoml "fool.toml:10:34: error[^:]*: 'path' must be a string, not an integer" "project;packages;negative")
    add_package_test(foolc_pkg_overwrite_own_file pkg_badtoml "overwrite.toml:2:15: error[^:]*: 'packages.collections' must be an array of paths, not a string" "project;packages;negative")
    add_package_test(foolc_pkg_unknown_key pkg_badtoml "overwrite.toml:4:10: warning: unknown key 'colour' in .packages. .ignored." "project;packages;negative")
    add_package_test(foolc_pkg_unknown_table pkg_badtoml "fool.toml:12:1: warning: unknown table 'mystery' .ignored." "project;packages;negative")
    # Diagnostics print the file path the way the OS writes it (`tests\project\x\fool.toml` on Windows), so these regexes
    # start at the file name; messages that quote a path (`generic_string`) always use `/`.
    add_package_test(foolc_pkg_syntax_error pkg_syntax "fool.toml:3:11: error[^:]*: unterminated string" "project;packages;negative")
    add_package_test(foolc_pkg_syntax_error_overwrite pkg_syntax_overwrite "overwrite.toml:2:21: error[^:]*: expected a value" "project;packages;negative")
    # Version resolution (docs/language.md, "Versions and resolution"). `--locked` never writes fool.lock, so the fixtures stay
    # untouched; with `--update-lock` as well, the recorded versions are ignored and the fresh result must equal the file.
    # A diamond that needs backtracking: left 1.1.0 wants shapes 2 but right wants 1.x, so left falls back to 1.0.0.
    add_package_test(foolc_pkg_diamond pkg_diamond "left 1.0.0 -> tests/project/pkg_diamond/packages/left@1.0.0 .installed.*right 1.0.0 -> .*shapes 1.4.0 -> tests/project/pkg_diamond/packages/shapes@1.4.0 .installed.*checked 4 module.s. from 4 file.s.*, 0 error" "project;packages;positive" --update-lock --locked)
    add_package_test(foolc_pkg_conflict pkg_conflict "fool.toml:5:8: error[^:]*: no version of package 'shapes' satisfies every dependant.    conflict-app -> left 1.0.0 requires shapes '\\^1.2'.    conflict-app -> right 1.0.0 requires shapes '2'.  installed: 2.0.0 in '[^']*shapes@2.0.0', 1.4.0 in '[^']*shapes@1.4.0'" "project;packages;negative" --locked)
    add_package_test(foolc_pkg_conflict_import pkg_conflict "api.fo:1:1: error[^:]*: unresolved import '@pack:shapes:area': no version of package 'shapes' satisfies every dependant" "project;packages;negative" --locked)
    # fool.lock pins shapes 1.2.0 although 1.5.0 is installed; a pin that is no longer installed is stale.
    add_package_test(foolc_pkg_lock_reuse pkg_lock "shapes 1.2.0 -> tests/project/pkg_lock/packages/shapes@1.2.0 .installed, locked.*, 0 error" "project;packages;positive" --locked)
    # The package manager tests run in the project's `sandbox` folder, which git ignores (PK1): the scripts make their projects and
    # git repositories there, and the fixtures of tests/project are copied there before the group runs, so no package folder,
    # fool.lock or .fool_build appears among the sources. Each build folder has its own subfolder, which the tests delete from.
    set(FOOL_SANDBOX "${CMAKE_SOURCE_DIR}/sandbox" CACHE PATH "Folder where the package tests run")
    get_filename_component(FOOL_SANDBOX_ROOT "${FOOL_SANDBOX}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    get_filename_component(FOOL_BUILD_NAME "${CMAKE_BINARY_DIR}" NAME)
    set(FOOL_SANDBOX_WORK "${FOOL_SANDBOX_ROOT}/${FOOL_BUILD_NAME}")
    # PK6 and PK7: checksums in fool.lock, --update-lock=<package> and --precise (a diamond built in a scratch folder)
    fool_case(packages ok "lock checksums and updates" @CMAKE@ -DFOOLC=@FOOLC@ -DWORK=${FOOL_SANDBOX_WORK}/lock_update
              -P @SOURCE@/tests/project/lock_update/lock_update.cmake EXTRA "lock update: all checks passed")
    # PK9: `[package] retract` (newest version decides; new resolutions skip, locks warn and keep working)
    fool_case(packages ok "package retraction" @CMAKE@ -DFOOLC=@FOOLC@ -DWORK=${FOOL_SANDBOX_WORK}/pkg_retract
              -P @SOURCE@/tests/project/pkg_retract/pkg_retract.cmake EXTRA "pkg_retract: all checks passed")
    # TL1: `fool` CLI shares fool_pkg with foolc (`new`, `init`, `check`, `packages`, `update`, `build`, `run`)
    fool_case(packages ok "fool cli" @CMAKE@ -DFOOLC=@FOOLC@ -DWORK=${FOOL_SANDBOX_WORK}/fool_cli
              -P @SOURCE@/tests/project/fool_cli/fool_cli.cmake EXTRA "fool_cli: all checks passed")
    # `macos` in fool.toml matches the compiler's `darwin` target OS (dependencies, build steps; links in manifest selftest)
    fool_case(packages ok "macos target matching" @CMAKE@ -DFOOLC=@FOOLC@ -DWORK=${FOOL_SANDBOX_WORK}/pkg_macos
              -P @SOURCE@/tests/project/pkg_macos/pkg_macos.cmake EXTRA "pkg_macos: all checks passed")
    # PK3: git dependencies (`tag`, `branch`, `rev`), `fool install` / `fool i`, branch pinning until `fool update`, errors
    fool_case(packages ok "git dependencies" @CMAKE@ -DFOOLC=@FOOLC@ -DWORK=${FOOL_SANDBOX_WORK}/pkg_git
              -P @SOURCE@/tests/project/pkg_git/pkg_git.cmake EXTRA "pkg_git: all checks passed")
    add_package_test(foolc_pkg_lock_stale pkg_lock_stale "fool.lock:1:1: error[^:]*: fool.lock is out of date" "project;packages;negative" --locked)
    # An overwrite.toml path replaces shapes for the whole graph; left's requirement becomes a warning; fool.lock leaves it out.
    add_package_test(foolc_pkg_override_graph pkg_override_graph "overwrite.toml:3:10: warning: override of 'shapes' .2.0.0. does not satisfy '\\^1' required by override-app -> left 1.0.0; using it anyway" "project;packages;positive" --locked)
    add_package_test(foolc_pkg_override_graph_resolved pkg_override_graph "shapes 2.0.0 -> tests/project/pkg_override_graph/fork/shapes .path, override.*checked 3 module.s. from 3 file.s.*, 0 error" "project;packages;positive" --locked)
    # The short form `shapes = "1"` under an override's `{ path = ... }` keeps its requirement, so the override is warned about.
    add_package_test(foolc_pkg_override_short pkg_override_short "overwrite.toml:3:10: warning: override of 'shapes' .2.0.0. does not satisfy '1' required by override-short; using it anyway.*shapes 2.0.0 -> tests/project/pkg_override_short/fork/shapes .path, override" "project;packages;positive" --locked)
    # A relative path dependency whose own fool.toml names another by a path relative to itself; the lock records both
    # relative to the project.
    add_package_test(foolc_pkg_path_nested pkg_path_nested "kit 1.4.0 -> tests/project/pkg_path_nested/packages/kit@1.4.0 .installed, locked.*liba 1.0.0 -> tests/project/pkg_path_nested/libs/liba .path, locked.*libb 1.0.0 -> tests/project/pkg_path_nested/libs/libb .path, locked.*checked 4 module.s. from 4 file.s.*, 0 error" "project;packages;positive" --locked)
    add_package_test(foolc_pkg_path_conflict pkg_path_conflict "fool.toml:7:8: error[^:]*: no version of package 'libb' satisfies every dependant.    path-conflict-app requires libb from path '[^']*libs/libb-fork'.    path-conflict-app -> liba 1.0.0 requires libb from path '[^']*libs/libb'" "project;packages;negative")
    add_package_test(foolc_pkg_name_mismatch pkg_name_mismatch "dependency 'kit' resolves to '[^']*pkg_name_mismatch/libs/other', whose package is named 'other'; the names must match" "project;packages;negative")
    # Collections in order, the first through `~` (HOME points into the test), and packages/ too: kit = "1" takes the highest
    # 1.x anywhere, the unversioned tool the first folder in search order. Collections inside the project are not indexed as
    # its own code, with -I relative or absolute.
    foreach(ROOT tests/project/pkg_collections @SOURCE@/tests/project/pkg_collections)
        fool_case(packages ok "pkg_collections ${ROOT}" @CMAKE@ -E env HOME=@SOURCE@/tests/project/pkg_collections/home
                  @FOOLC@ --project --show-packages --locked -I ${ROOT}
                  EXTRA "collections:.*home/collection-b.*kit 1.9.0 -> [^ ]*home/collection-b/kit@1.9.0 .installed, locked.*tool .unversioned. -> [^ ]*pkg_collections/packages/tool .installed.*checked 3 module.s. from 3 file.s.*, 0 error")
    endforeach()
    # --show-packages also reports when checking one file and when building.
    fool_case(packages ok "show-packages with a file" @FOOLC@ --show-packages --locked tests/project/pkg_path_nested/src/main.fo
              EXTRA "resolved packages:.*liba 1.0.0 -> [^ ]*pkg_path_nested/libs/liba .path, locked")
    fool_case(packages ok "show-packages with --build" @FOOLC@ --build tests/project/pkg_path_nested --show-packages --locked
              -o @BINARY@/show_packages_build.exe EXTRA "resolved packages:.*libb 1.0.0 -> [^ ]*pkg_path_nested/libs/libb .path, locked.*built")
    fool_group_test(packages project packages positive negative)
    set_property(TEST foolc_packages PROPERTY ENVIRONMENT "FOOL_CASES_SANDBOX=${FOOL_SANDBOX_WORK}")

    # 4. Per-file parse + local checks for every example and stdlib file.
    file(GLOB_RECURSE FOOL_SOURCE_FILES
        LIST_DIRECTORIES false
        CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/examples/*.fo" "${CMAKE_SOURCE_DIR}/examples/*.fl" "${CMAKE_SOURCE_DIR}/examples/*.fex"
        "${CMAKE_SOURCE_DIR}/stdlib/*.fo"   "${CMAKE_SOURCE_DIR}/stdlib/*.fl"   "${CMAKE_SOURCE_DIR}/stdlib/*.fex"
    )
    fool_file_cases(sources "" ${FOOL_SOURCE_FILES})
    fool_group_test(sources stdlib examples)

    # 5. Negative fixtures: each file under tests/negative is annotated with `// expect-error:` comments.
    file(GLOB_RECURSE FOOL_NEGATIVE_FILES LIST_DIRECTORIES false CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/tests/negative/*.fl" "${CMAKE_SOURCE_DIR}/tests/negative/*.fo")
    fool_file_cases(negative "" ${FOOL_NEGATIVE_FILES})
    # Error codes: each one reported in src/ has its section in docs/errors.md (and the other way), and --explain prints it.
    fool_case(negative ok "error codes documented" @CMAKE@ -DROOT=@SOURCE@ -P @SOURCE@/tests/error_codes.cmake)
    fool_case(negative ok "explain a code" @FOOLC@ --explain t0046 EXTRA "^## T0046: Non-bool condition.*[*][*]Fix:[*][*]")
    fool_case(negative fail "explain an unknown code" @FOOLC@ --explain X0001 EXTRA "no error code 'X0001'")
    # `foolc --fix`: each folder of tests/fix gives its .fixed files, and `--dry-run` changes nothing.
    fool_case(negative ok "foolc --fix" @CMAKE@ -DFOOLC=@FOOLC@ -DSOURCE=@SOURCE@ -DBINARY=@BINARY@ -P @SOURCE@/tests/fix.cmake)
    fool_group_test(negative negative)

    # 6. Positive regression fixtures (must produce no errors).
    file(GLOB_RECURSE FOOL_POSITIVE_FILES LIST_DIRECTORIES false CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/tests/positive/*.fl" "${CMAKE_SOURCE_DIR}/tests/positive/*.fo")
    fool_file_cases(positive "" ${FOOL_POSITIVE_FILES})
    fool_group_test(positive positive)

    # 6b. Limits: very deep or long code compiles or is refused with one error, never crashes; a UTF-8 byte order mark is accepted.
    #     The inputs are generated by tests/limits/run_limits.cmake when the case runs.
    fool_group_begin(limits)
    foreach(LIMIT_CASE long_chain deep_parens deep_blocks too_deep too_long bom)
        fool_case(limits ok "limits/${LIMIT_CASE}" @CMAKE@ -DFOOLC=@FOOLC@ -DWORK=@BINARY@/tests_limits -DCASE=${LIMIT_CASE}
                  -P @SOURCE@/tests/limits/run_limits.cmake)
    endforeach()
    fool_group_test(limits limits positive negative)

    # 7. Borrow checker (opt-in): fixtures run with --check-borrow.
    file(GLOB_RECURSE FOOL_BORROW_FILES LIST_DIRECTORIES false CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/borrow/*.fo")
    fool_file_cases(borrow --check-borrow ${FOOL_BORROW_FILES})
    fool_group_test(borrow borrow)

    # 8. Warnings: fixtures run with --warn-shadow (expect-warning markers); a clean file must also pass -Werror, and
    #    -Werror turns the shadowing warnings into a failing exit.
    file(GLOB_RECURSE FOOL_WARN_FILES LIST_DIRECTORIES false CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/warn/*.fo")
    fool_file_cases(warn --warn-shadow ${FOOL_WARN_FILES})
    fool_case(warn ok "clean file under -Werror" @FOOLC@ -q --warn-shadow -Werror "${CMAKE_SOURCE_DIR}/tests/warn/no_shadow.fo")
    # The prelude is off by default; --prelude gives a file checked on its own the everyday names of @std:prelude.
    fool_case(warn ok "prelude: --prelude" @FOOLC@ -q --prelude "${CMAKE_SOURCE_DIR}/tests/prelude/flag.fo")
    fool_case(warn fail "-Werror fails on shadowing" @FOOLC@ -q --warn-shadow -Werror "${CMAKE_SOURCE_DIR}/tests/positive/shadowing.fo"
              EXTRA "declaration of 'total' shadows a declaration")
    fool_group_test(warn warn)

    # 9. .flbmi cache. The self-test checks SHA-256, the key, the codec (round trip, truncation and bit flips) and the
    #    on-disk behaviour. The round-trip cases repeat the groups above on the tree decoded from the encoded file, which
    #    is exactly what a cache hit hands to the type checker. cache_cycle.cmake drives a cold/warm/edited/damaged
    #    sequence through the real binary.
    fool_case(bmi ok "selftest" @FOOLC@ --bmi-selftest ${FOOL_SOURCE_FILES} ${FOOL_POSITIVE_FILES})
    fool_case(bmi ok "round trip: stdlib and examples" @FOOLC@ -q --bmi-roundtrip ${FOOL_SOURCE_FILES})
    fool_case(bmi ok "round trip: positive" @FOOLC@ -q --bmi-roundtrip ${FOOL_POSITIVE_FILES})
    fool_case(bmi ok "round trip: negative" @FOOLC@ -q --bmi-roundtrip ${FOOL_NEGATIVE_FILES})
    fool_case(bmi ok "round trip: borrow" @FOOLC@ -q --bmi-roundtrip --check-borrow ${FOOL_BORROW_FILES})
    fool_case(bmi ok "round trip: warn" @FOOLC@ -q --bmi-roundtrip --warn-shadow ${FOOL_WARN_FILES})
    string(REPLACE ";" "|" FOOL_NEGATIVE_FILE_ARG "${FOOL_NEGATIVE_FILES}")
    fool_case(bmi ok "cache cycle" @CMAKE@ -DFOOLC=@FOOLC@ -DSOURCE_DIR=@SOURCE@ -DWORK_DIR=@BINARY@/bmi-cache-test
              "-DNEGATIVE_FILES_ARG=${FOOL_NEGATIVE_FILE_ARG}" -P @SOURCE@/tests/cache/cache_cycle.cmake)
    fool_group_test(bmi bmi)

    # 10-14. Golden files, each plain and on the BMI round trip: bound calls (`--dump-calls`, named arguments in canonical
    #        slots with defaults filled), expression types (`--dump-types`), reflection metadata (`--dump-reflection`), HIR
    #        lowering (`--dump-hir`), MIR (`--dump-mir`, the verifier runs on every dump and reports failures as errors).
    fool_golden_cases(calls calls --dump-calls)
    fool_group_test(calls calls bmi)
    fool_golden_cases(types types --dump-types)
    fool_group_test(types types bmi)
    fool_golden_cases(reflection reflection --dump-reflection)
    fool_group_test(reflection reflection bmi)
    fool_golden_cases(hir hir --dump-hir)
    fool_group_test(hir hir bmi)
    fool_golden_cases(mir mir --dump-mir)
    fool_case(mir ok "selftest" @FOOLC@ --mir-selftest EXTRA "mir selftest: ok")
    fool_group_test(mir mir bmi)

    # 15. LLVM backend (`--emit-llvm`): golden IR files. `--build` refuses a program whose `main` reaches functions the
    #     backend cannot emit, and a program without `fn main`.
    fool_golden_cases(llvm llvm --emit-llvm --target linux-x86_64)   # one target: the IR names the C library's functions
    fool_case(llvm fail "build refuses unsupported functions that main reaches"
              @FOOLC@ -q --build "${CMAKE_SOURCE_DIR}/tests/build_fail/reached_unsupported.fo"
              -o "${CMAKE_BINARY_DIR}/tests_llvm/reached_unsupported${CMAKE_EXECUTABLE_SUFFIX}"
              EXTRA "1 function\\(s\\) that 'main' reaches cannot be compiled to LLVM yet")
    fool_case(llvm fail "build refuses a program without main"
              @FOOLC@ -q --build "${CMAKE_SOURCE_DIR}/tests/llvm/scalars.fo"
              -o "${CMAKE_BINARY_DIR}/tests_llvm/scalars${CMAKE_EXECUTABLE_SUFFIX}"
              EXTRA "the program has no 'fn main\\(\\)'")
    fool_case(llvm fail "a build needs one set of template arguments per module"
              @FOOLC@ -q --build "${CMAKE_SOURCE_DIR}/tests/build_fail/template_conflict/main.fo"
              -o "${CMAKE_BINARY_DIR}/tests_llvm/template_conflict${CMAKE_EXECUTABLE_SUFFIX}"
              EXTRA "module 'engine' is imported with different template arguments in one program: <FAST=1> \\([^)]*a.fo:1\\) and <FAST=2> \\([^)]*b.fo:1\\)")
    fool_case(llvm fail "a function given by two imports is not picked silently"
              @FOOLC@ -q --build "${CMAKE_SOURCE_DIR}/tests/build_fail/import_collision/main.fo"
              -o "${CMAKE_BINARY_DIR}/tests_llvm/import_collision${CMAKE_EXECUTABLE_SUFFIX}"
              EXTRA "main.fo:5:[0-9]+: error[^:]*: 'f' is imported from more than one module \\('first', 'second'\\)")
    fool_case(llvm fail "a hash map key must be Hashable"
              @FOOLC@ --build "${CMAKE_SOURCE_DIR}/tests/build_fail/hashmap_key.fo"
              -o "${CMAKE_BINARY_DIR}/tests_llvm/hashmap_key${CMAKE_EXECUTABLE_SUFFIX}"
              EXTRA "type 'Plain' does not meet ruleset 'Hashable', which 'K' of")
    # A type argument taken from the target type (`const v: Vec<i32> = chain.collect();`) still meets the requirements, and never
    # overrides what the arguments give.
    fool_case(llvm fail "a type argument from the target meets the requirements"
              @FOOLC@ -q --build "${CMAKE_SOURCE_DIR}/tests/build_fail/target_requirement.fo"
              -o "${CMAKE_BINARY_DIR}/tests_llvm/target_requirement${CMAKE_EXECUTABLE_SUFFIX}"
              EXTRA "error\\[L0016\\]: .*'Collects<C, T>' is not met: 'c.push\\(x\\)' does not compile: 'i32' has no method 'push'")
    fool_case(llvm fail "the arguments win over the target type"
              @FOOLC@ -q --build "${CMAKE_SOURCE_DIR}/tests/build_fail/target_arguments_win.fo"
              -o "${CMAKE_BINARY_DIR}/tests_llvm/target_arguments_win${CMAKE_EXECUTABLE_SUFFIX}"
              EXTRA "error\\[L0044\\]: .*cannot convert 'i32' to 'String<Global>'")
    # A generic body's call of an overloaded name is chosen per instance; an instance whose argument fits no overload cannot build.
    fool_case(llvm fail "an overload chosen per instance"
              @FOOLC@ -q --build "${CMAKE_SOURCE_DIR}/tests/build_fail/overload_instance.fo"
              -o "${CMAKE_BINARY_DIR}/tests_llvm/overload_instance${CMAKE_EXECUTABLE_SUFFIX}"
              EXTRA "'use<bool>', which cannot be built: no single overload of 'pick' takes \\(bool\\)")
    # `args[1]` / `Ts[1]` in an instance whose pack holds one value: past the end, named with the pack's length.
    fool_case(llvm fail "a pack index past the end of an instance's pack"
              @FOOLC@ -q --build "${CMAKE_SOURCE_DIR}/tests/build_fail/pack_index_past_end.fo"
              -o "${CMAKE_BINARY_DIR}/tests_llvm/pack_index_past_end${CMAKE_EXECUTABLE_SUFFIX}"
              EXTRA "error\\[L0101\\]: .*'Ts\\[1\\]' is past the end of the pack: in this instance it holds 1 value")
    # `for (x in v)` over a `Vec`: `&x` needs a mutable `Vec`, and the read-only forms (and `constIter()`'s `next()`) never change an element.
    foreach(FOR_IN_ERROR "for_in_vec.fo:10:[0-9]+: error[^:]*: cannot loop with '&x' over 'Vec': it is read-only here"
                         "for_in_vec.fo:18:[0-9]+: error[^:]*: cannot assign through 'x': it is a const reference"
                         "for_in_vec.fo:21:[0-9]+: error[^:]*: cannot assign through 'first': it is a const reference")
        string(REGEX MATCH "^for_in_vec.fo:[0-9]+" FOR_IN_LINE "${FOR_IN_ERROR}")
        fool_case(llvm fail "for-in rules over Vec (${FOR_IN_LINE})"
                  @FOOLC@ -q --build "${CMAKE_SOURCE_DIR}/tests/build_fail/for_in_vec.fo"
                  -o "${CMAKE_BINARY_DIR}/tests_llvm/for_in_vec${CMAKE_EXECUTABLE_SUFFIX}"
                  EXTRA "${FOR_IN_ERROR}")
    endforeach()
    fool_group_test(llvm llvm bmi)

    # 16. Programs that are built with clang, run, and checked for their exit status and output (tests/run_program.cmake).
    #     Needs a clang at test time; without one these groups are simply not registered.
    find_program(FOOL_CLANG NAMES clang clang-18 clang-19 clang-20)
    if(FOOL_CLANG)
        file(GLOB FOOL_RUN_FILES LIST_DIRECTORIES false CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/run/*.fo")
        foreach(RUN_FILE ${FOOL_RUN_FILES})
            get_filename_component(RUN_NAME "${RUN_FILE}" NAME_WE)
            fool_case(run ok "run/${RUN_NAME}" @CMAKE@ -DFOOLC=@FOOLC@ -DINPUT=${RUN_FILE} -DCLANG=${FOOL_CLANG}
                      -DWORK=@BINARY@/tests_run -P @SOURCE@/tests/run_program.cmake)
        endforeach()
        # Windows only: UTF-8 through a real console (a ConPTY), which no pipe-connected test reaches (tests/console).
        if(WIN32)
            add_executable(conpty_run tests/console/conpty_run.cpp)
            fool_case(run ok "console UTF-8 (ConPTY)" @CMAKE@ -DFOOLC=@FOOLC@ -DCONPTY=@BINARY@/bin/conpty_run.exe -DSOURCE_DIR=@SOURCE@
                      -DWORK_DIR=@BINARY@/console-test -P @SOURCE@/tests/console/console_utf8.cmake)
        endif()
        fool_group_test(run llvm run)
        # Programs of several modules: tests/programs/<name>/main.fo is the entry, the other files are found through its imports.
        file(GLOB FOOL_PROGRAM_ENTRIES LIST_DIRECTORIES false CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/programs/*/main.fo")
        foreach(PROGRAM_ENTRY ${FOOL_PROGRAM_ENTRIES})
            get_filename_component(PROGRAM_DIR "${PROGRAM_ENTRY}" DIRECTORY)
            get_filename_component(PROGRAM_NAME "${PROGRAM_DIR}" NAME)
            fool_case(programs ok "programs/${PROGRAM_NAME}" @CMAKE@ -DFOOLC=@FOOLC@ -DINPUT=${PROGRAM_ENTRY} -DNAME=${PROGRAM_NAME}
                      -DCLANG=${FOOL_CLANG} -DWORK=@BINARY@/tests_programs -P @SOURCE@/tests/run_program.cmake)   # not tests_run: tests/run/vec.fo and programs/vec would share one executable
        endforeach()
        # `foolc --build <project folder>` builds the src file `[package] main_file` names (main.fo by default); the program
        # uses the package entry files and an export of `geo/*` (tests/project/pkg_entry), and must exit with 5.
        fool_case(programs ok "programs/pkg_entry (project folder)" @CMAKE@ -DFOOLC=@FOOLC@
                  -DINPUT=@SOURCE@/tests/project/pkg_entry/src/app.fo -DBUILD=@SOURCE@/tests/project/pkg_entry -DNAME=pkg_entry
                  -DCLANG=${FOOL_CLANG} -DWORK=@BINARY@/tests_programs -P @SOURCE@/tests/run_program.cmake)
        # Build steps and link settings of fool.toml (tests/build_steps/basic is copied and built several times).
        fool_case(programs ok "build steps" @CMAKE@ -DFOOLC=@FOOLC@ -DCLANG=${FOOL_CLANG}
                  -DFIXTURE=@SOURCE@/tests/build_steps/basic -DWORK=@BINARY@/tests_build_steps
                  -P @SOURCE@/tests/build_steps/run_steps.cmake)
        fool_group_test(programs llvm run program)
    else()
        message(STATUS "clang not found: the tests that build and run programs (tests/run, tests/programs) are not registered")
    endif()
endif()
