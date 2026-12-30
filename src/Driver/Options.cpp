//
// Split out of main.cpp.
//

/**
 * @file Options.cpp
 * @brief Command-line parsing, the `--help` text and the target platform.
 */

module;

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

module fool.driver.options;

import fool.sema;
import fool.version;

namespace fool::driver {

namespace {

std::uint8_t pointer_width_for(std::string_view arch) {
    if (arch == "wasm32" || arch == "i386" || arch == "x86" || arch == "arm" || arch == "riscv32") return 32;
    return 64;
}

} // namespace

fool::TargetConfig host_target() {
#if defined(_WIN32)
    const char* os = "windows";
#elif defined(__APPLE__)
    const char* os = "darwin";
#elif defined(__FreeBSD__)
    const char* os = "freebsd";
#else
    const char* os = "linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    const char* arch = "aarch64";
#else
    const char* arch = "x86_64";
#endif
    return fool::TargetConfig(os, arch, pointer_width_for(arch));
}

bool parse_target(std::string_view text, fool::TargetConfig& out) {
    size_t dash = text.find('-');
    if (dash == std::string_view::npos || dash == 0 || dash + 1 == text.size()) return false;
    std::string os(text.substr(0, dash));
    std::string arch(text.substr(dash + 1));
    out = fool::TargetConfig(os, arch, pointer_width_for(arch));
    return true;
}

void print_usage() {
    std::cout <<
        "usage: foolc [options] [file.fo|file.fl|file.fex ...]\n"
        "\n"
        "  Without files, checks the whole workspace (stdlib/ and examples/) in project mode.\n"
        "\n"
        "options:\n"
        "  --target <os>-<arch>   target platform (default: the host)\n"
        "  --project              check every module below the search roots as a unit\n"
        "  -I <dir>               add a module search root (project mode)\n"
        "  --std-root <dir>       where '@std:' imports look (default: stdlib)\n"
        "  --graph                print the module compilation order (project mode)\n"
        "  --expand               print the source of each file that uses macros, with every call replaced by its expansion\n"
        "  --show-packages        print each project's fool.toml settings and where its packages resolve\n"
        "  --locked               never write fool.lock; a resolution that differs from it is an error\n"
        "  --update-lock          ignore the versions in fool.lock, pick the highest compatible ones and write them\n"
        "  --update-lock=a,b      update only these packages (and what must move with them); keep every other locked version\n"
        "  --precise <version>    with --update-lock=<one package>: the version it gets\n"
        "  --check-borrow         also run the opt-in borrow checker (aliasing XOR mutability)\n"
        "  --prelude              every file imports the everyday names of @std:prelude (a project: [package] prelude = true)\n"
        "  --warn-shadow          warn when a declaration shadows one from an enclosing scope or a global\n"
        "  -Werror                treat warnings as errors\n"
        "  --dump-calls           print each call's arguments in canonical (ABI) slot order, defaults filled\n"
        "  --dump-types           print the inferred type of every checked expression (line:col-end kind type)\n"
        "  --dump-reflection      print every class, struct and enum with its fields and whether it can be serialized\n"
        "  --dump-hir             lower the checked functions to HIR and print it (unsupported ones are listed with the reason)\n"
        "  --mir-selftest         check that the MIR verifier reports hand-built broken graphs\n"
        "  --dump-mir             build the MIR control-flow graph from the HIR, verify it, and print it\n"
        "  --emit-llvm            compile the MIR to LLVM IR text and print it (functions it cannot emit yet are listed as comments)\n"
        "  --build                compile a program to an executable through clang: foolc --build main.fl [-I root] -o prog\n"
        "                         (main.fl and every module it imports are compiled; -I adds import roots)\n"
        "  -o <path>              output of --build (default: the file's name)\n"
        "  --release              --build: optimize (-O3); default is a debug build (-O0). Either way each module is compiled by\n"
        "                         its own clang run, -j of them at once; with --cache a module whose IR is unchanged is not compiled\n"
        "                         again (debug and release objects are kept apart)\n"
        "  -g, --debug-info       debug info (CodeView on Windows with a .pdb, DWARF elsewhere): source lines, functions, locals\n"
        "                         and their types; a debug build has it unless --no-debug-info, --emit-llvm and --release only with -g\n"
        "  --lto                  --build: --release with ThinLTO: functions are inlined across modules when linking (needs lld)\n"
        "  -D NAME=value          --build: set the entry file's '#params NAME' (a number) or '#str NAME' (text), or an option of\n"
        "                         the project's fool.toml ([options.NAME]); -D pkg/NAME=value sets an option of a package\n"
        "  --profile NAME         --build: use fool.toml's [profiles.NAME] (debug and release always exist; flags win over it);\n"
        "                         a project builds into <project>/.fool_build/<target>/<profile>/\n"
        "  --system-linker        --build: link with the platform's default linker (link.exe, ld, ld64) instead of lld, which is\n"
        "                         used when it is beside clang or on the PATH\n"
        "  --clang <path>         the clang used by --build (default: $FOOL_CLANG, else `clang` on the PATH)\n"
        "  --keep-ll              keep <output>.ll after --build\n"
        "  --no-build-steps       do not run the [build.steps] of fool.toml (and its dependencies') before --build\n"
        "  --allow-build-steps    let --build run the [build.steps] of the project and of every package it uses (steps run\n"
        "                         any program, so by default only those allowed in the project's fool.toml or overwrite.toml run)\n"
        "  --allow-build-steps=<name>[,<name>...]\n"
        "                         let --build run the steps of these packages (or of the project, by its [package] name)\n"
        "  -j <n>, --jobs <n>     run at most n build steps at the same time (default: [build] jobs, else the processor count)\n"
        "  --cache                reuse parsed files from the .flbmi cache in .fool_cache/bmi\n"
        "  --cache-dir <dir>      like --cache, with an explicit cache directory\n"
        "  --bmi-roundtrip        debug: check every file on the tree decoded from its encoded .flbmi form\n"
        "  --toml-selftest        run the built-in fool.toml reader and version-matching checks\n"
        "  --bmi-selftest         run the built-in cache checks (SHA-256, codec, corruption, disk); extra\n"
        "                         files given on the command line are used as codec samples\n"
        "  --fix                  apply the fixes that messages suggest (`fix: ...` below a message), then check again\n"
        "  --dry-run              with --fix: print the changes instead of writing them\n"
        "  -q, --quiet            suppress the summary line\n"
        "  -v, --verbose          list the platform files (name@target.fl) left out for the target\n"
        "  --explain <code>       explain an error code (error[T0046]): what it means, an example and the fix\n"
        "  -h, --help             show this help\n"
        "\n"
        "Files containing '// expect-error: <text>' comments are checked in test mode: the run\n"
        "succeeds only if exactly the annotated errors are reported (a comment on its own line\n"
        "applies to the next line).\n";
}

std::optional<int> parse_options(const int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        if (std::string arg = argv[i]; arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else if (arg == "--explain") {
            if (i + 1 >= argc) {
                std::cerr << "foolc: --explain needs an error code, such as 'foolc --explain T0046'\n";
                return 2;
            }
            return explain_error(argv[i + 1], std::cout) ? 0 : 1;
        } else if (arg == "--target" && i + 1 < argc) {
            options.m_target_given = true;
            if (!parse_target(argv[++i], options.m_target)) {
                std::cerr << "foolc: invalid --target '" << argv[i] << "' (expected <os>-<arch>, e.g. linux-x86_64)\n";
                return 2;
            }
        } else if (arg == "-I" && i + 1 < argc) {
            options.m_roots.emplace_back(argv[++i]);
        } else if (arg == "--std-root" && i + 1 < argc) {
            options.m_std_root = argv[++i];
        } else if (arg == "--project") {
            options.m_project = true;
        } else if (arg == "--dump-calls") {
            options.m_dump_calls = true;
        } else if (arg == "--dump-types") {
            options.m_dump_types = true;
        } else if (arg == "--dump-reflection") {
            options.m_dump_reflection = true;
        } else if (arg == "--dump-hir") {
            options.m_dump_hir = true;
        } else if (arg == "--mir-selftest") {
            options.m_mir_selftest = true;
        } else if (arg == "--dump-mir") {
            options.m_dump_mir = true;
        } else if (arg == "--emit-llvm") {
            options.m_emit_llvm = true;
        } else if (arg == "--build") {
            options.m_build = true;
        } else if (arg == "--keep-ll") {
            options.m_keep_ll = true;
        } else if (arg == "--no-build-steps") {
            options.m_no_steps = true;
        } else if (arg == "--allow-build-steps") {
            options.m_allow_all_steps = true;
        } else if (arg.starts_with("--allow-build-steps=")) {
            std::string_view names = std::string_view(arg).substr(std::string_view("--allow-build-steps=").size());
            while (!names.empty()) {
                const size_t comma = names.find(',');
                if (const std::string_view name = names.substr(0, comma); !name.empty()) options.m_allowed_steps.emplace_back(name);
                names = comma == std::string_view::npos ? std::string_view() : names.substr(comma + 1);
            }
            if (options.m_allowed_steps.empty()) {
                std::cerr << "foolc: --allow-build-steps= needs package names (--allow-build-steps=openssl,zlib), or no '=' for all\n";
                return 2;
            }
        } else if (arg == "-j" || arg == "--jobs" || (arg.starts_with("-j") && arg.size() > 2)) {
            const std::string value = arg.size() > 2 && arg[1] == 'j' ? arg.substr(2) : (i + 1 < argc ? std::string(argv[++i]) : std::string());
            unsigned jobs = 0;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), jobs);
            if (value.empty() || error != std::errc() || end != value.data() + value.size() || jobs < 1 || jobs > 1024) {
                std::cerr << "foolc: " << arg.substr(0, arg.starts_with("--") ? std::string::npos : 2) << " needs a number from 1 to 1024 (build steps run at the same time)\n";
                return 2;
            }
            options.m_jobs = jobs;
        } else if (arg == "-o" && i + 1 < argc) {
            options.m_output = argv[++i];
        } else if (arg == "--release") {
            options.m_release = options.m_release_given = true;
        } else if (arg == "-D" || (arg.starts_with("-D") && arg.size() > 2)) {
            std::string text;
            if (arg == "-D") {
                if (i + 1 >= argc) {
                    std::cerr << "foolc: -D needs NAME=value (e.g. -D LOG_LEVEL=3)\n";
                    return 2;
                }
                text = argv[++i];
            } else {
                text = std::string(arg.substr(2));
            }
            text.erase(0, text.find_first_not_of(" \t"));   // `"-D NAME=value"` written as one argument
            const size_t equal = text.find('=');
            if (equal == std::string::npos || equal == 0) {
                std::cerr << "foolc: -D takes NAME=value, not '" << text << "' (e.g. -D LOG_LEVEL=3, -D TITLE=demo)\n";
                return 2;
            }
            options.m_defines.emplace_back(text.substr(0, equal), text.substr(equal + 1));
        } else if (arg == "--profile" && i + 1 < argc) {
            options.m_profile = argv[++i];
        } else if (arg == "-g" || arg == "--debug-info") {
            options.m_debug_info = 1;
        } else if (arg == "--no-debug-info") {
            options.m_debug_info = 0;
        } else if (arg == "--system-linker") {
            options.m_system_linker = true;
        } else if (arg == "--lto") {
            options.m_release = options.m_release_given = true;
            options.m_lto = true;
        } else if (arg == "--clang" && i + 1 < argc) {
            options.m_clang = argv[++i];
        } else if (arg == "--locked") {
            options.m_resolve.m_locked = true;
        } else if (arg == "--update-lock") {
            options.m_resolve.m_update_lock = true;
        } else if (arg.starts_with("--update-lock=")) {
            std::string_view names = std::string_view(arg).substr(std::string_view("--update-lock=").size());
            while (!names.empty()) {
                const size_t comma = names.find(',');
                if (const std::string_view name = names.substr(0, comma); !name.empty()) options.m_resolve.m_update.emplace_back(name);
                names = comma == std::string_view::npos ? std::string_view() : names.substr(comma + 1);
            }
            if (options.m_resolve.m_update.empty()) {
                std::cerr << "foolc: --update-lock= needs package names (--update-lock=kit,shapes), or no '=' for all\n";
                return 2;
            }
        } else if (arg == "--precise" && i + 1 < argc) {
            options.m_resolve.m_precise = argv[++i];
        } else if (arg == "--show-packages") {
            options.m_show_packages = true;
        } else if (arg == "--graph") {
            options.m_graph = true;
            options.m_project = true;
        } else if (arg == "--expand") {
            options.m_expand = true;
        } else if (arg == "--warn-shadow") {
            options.m_warn_shadow = true;
        } else if (arg == "--check-level" && i + 1 < argc) {
            // `--check-level spawn-borrow=warn,sendable=off`
            std::string_view list = argv[++i];
            while (!list.empty()) {
                const size_t comma = list.find(',');
                const std::string_view item = list.substr(0, comma);
                list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
                const size_t equals = item.find('=');
                const std::string_view name = item.substr(0, equals);
                const std::optional<fool::CheckLevel> level = equals == std::string_view::npos ? std::nullopt : fool::CheckLevels::parse(item.substr(equals + 1));
                if (!fool::CheckLevels::known(name) || !level.has_value()) {
                    std::cerr << "foolc: --check-level takes name=level pairs, separated by commas: the names are spawn-borrow, sendable, "
                                 "shareable, await-lock and lambda-escape, the levels error, warn and off (not '" << item << "')\n";
                    return 2;
                }
                options.m_checks.set(std::string(name), *level);
            }
        } else if (arg == "--unchecked") {
            for (const std::string_view name : fool::CheckLevels::NAMES) options.m_checks.set(std::string(name), fool::CheckLevel::Off);
        } else if (arg == "--show-unchecked") {
            options.m_checks.m_show_unchecked = true;
        } else if (arg == "-Werror") {
            options.m_werror = true;
        } else if (arg == "--fix") {
            options.m_fix = true;
        } else if (arg == "--dry-run") {
            options.m_dry_run = true;
        } else if (arg == "--cache") {
            options.m_use_cache = true;
        } else if (arg == "--cache-dir" && i + 1 < argc) {
            options.m_use_cache = true;
            options.m_cache_dir = argv[++i];
        } else if (arg == "--bmi-roundtrip") {
            options.m_bmi_roundtrip = true;
        } else if (arg == "--toml-selftest") {
            options.m_toml_selftest = true;
        } else if (arg == "--bmi-selftest") {
            options.m_bmi_selftest = true;
        } else if (arg == "--check-borrow") {
            options.m_check_borrow = true;
        } else if (arg == "--prelude") {
            options.m_prelude = true;
        } else if (arg == "-v" || arg == "--verbose") {
            options.m_verbose = true;
        } else if (arg == "-q" || arg == "--quiet") {
            options.m_quiet = true;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "foolc: unknown option '" << arg << "' (see --help)\n";
            return 2;
        } else {
            options.m_files.emplace_back(arg);
        }
    }
    if (!options.m_resolve.m_precise.empty() && options.m_resolve.m_update.size() != 1) {
        std::cerr << "foolc: --precise " << options.m_resolve.m_precise << " needs --update-lock=<one package>\n";
        return 2;
    }
    if (!options.m_resolve.m_precise.empty() && !fool::parse_version(options.m_resolve.m_precise)) {
        std::cerr << "foolc: --precise " << options.m_resolve.m_precise << ": not a version (such as 1.4.2)\n";
        return 2;
    }
    if (options.m_resolve.m_locked && !options.m_resolve.m_update.empty()) {
        std::cerr << "foolc: --update-lock=... writes fool.lock, which --locked forbids\n";
        return 2;
    }
    return std::nullopt;
}

} // namespace fool::driver
