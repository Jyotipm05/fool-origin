//
// Split out of main.cpp.
//

/**
 * @file Options.ixx
 * @brief The driver's command line: `Options`, parsing it, `--help`, and the target platform (`--target`, the host for `--build`).
 */

module;

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <ostream>
#include <string_view>
#include <utility>
#include <vector>

export module fool.driver.options;

import fool.diagnostics;
import fool.sema;
import fool.llvm;
import fool.bmi;
import fool.resolve;

export namespace fool::driver {

/// The LLVM IR of one module, with what the backend could and could not emit.
struct ModuleIR {
    // 1. Member variables FIRST
    std::string m_name;
    fool::llvm::EmitResult m_result;
};

/// Everything the command line asks for.
struct Options {
    // 1. Member variables FIRST
    fool::TargetConfig m_target;
    bool m_target_given{false};            ///< `--target` was given (else the host is the target)
    std::vector<std::filesystem::path> m_files;
    std::vector<std::filesystem::path> m_roots;
    std::filesystem::path m_std_root{"stdlib"};
    bool m_project{false};
    bool m_graph{false};
    bool m_expand{false};                  ///< `--expand`: print the source of every file that uses macros after expansion
    bool m_show_packages{false};
    fool::ResolveOptions m_resolve;        ///< --locked, --update-lock
    bool m_quiet{false};
    bool m_verbose{false};                 ///< `-v`: also list the platform files left out for the target
    bool m_check_borrow{false};
    bool m_null_check{false};              ///< --null-check: a pointer that becomes a reference is tested for null
    bool m_prelude{false};                 ///< `--prelude`: every file outside std imports `* from @std:prelude`
    bool m_warn_shadow{false};
    fool::CheckLevels m_checks;   ///< `--check-level`, `--unchecked`, `--show-unchecked` (over the project's `[checks]`)
    bool m_werror{false};
    bool m_fix{false};                     ///< `--fix`: apply the fixes the diagnostics suggest
    bool m_dry_run{false};                 ///< `--fix --dry-run`: print them instead
    bool m_dump_calls{false};
    bool m_dump_types{false};
    bool m_dump_reflection{false};
    bool m_dump_hir{false};
    bool m_dump_mir{false};
    bool m_emit_llvm{false};               ///< --emit-llvm: print the LLVM IR
    bool m_build{false};                   ///< --build: write the IR, let clang produce the executable
    bool m_release{false};                 ///< --release: -O3; else debug: -O0 (compiled by clang in parallel chunks)
    int m_debug_info{-1};                  ///< -g / --debug-info: 1; --no-debug-info: 0; -1: a debug build has it, a release build not

    /// Whether the IR carries debug info: a build's follows its mode unless a flag says otherwise; printed IR only with -g.
    [[nodiscard]] bool wants_debug_info(bool building) const { return m_debug_info > 0 || (building && m_debug_info < 0 && !m_release); }
    bool m_system_linker{false};           ///< --system-linker: link with the platform's default linker instead of lld
    bool m_lto{false};                     ///< --lto: --release with ThinLTO (inlining across modules at link time; needs lld)
    bool m_release_given{false};           ///< --release or --lto was written (a profile does not change it then)
    std::vector<std::pair<std::string, std::string>> m_defines;
    std::set<std::string> m_option_defines;  ///< the bare `-D` names that are options of the project being built (not the entry's parameters)   ///< -D NAME=value (the entry file's `#params` / `#str`), -D pkg/NAME=value (a package's option)
    std::string m_profile;                 ///< --profile NAME: a `[profiles.NAME]` of fool.toml; empty: `release` with --release, else `debug`
    std::filesystem::path m_build_dir;     ///< --build of a project: `<project>/.fool_build/<target>/<profile>` (results, steps, program)
    bool m_keep_ll{false};                 ///< --keep-ll: keep `<output>.ll` after a build
    bool m_no_steps{false};                ///< --no-build-steps: do not run the `[build.steps]` of fool.toml before a build
    bool m_allow_all_steps{false};         ///< --allow-build-steps: run the steps of the project and of every package
    std::vector<std::string> m_allowed_steps;   ///< --allow-build-steps=a,b: the packages whose steps may run
    unsigned m_jobs{0};                    ///< -j N: build steps that run at the same time at most; 0: [build] jobs, else the processor count
    std::vector<ModuleIR>* m_ir_sink{nullptr};   ///< set by a build: every checked module's IR is collected here instead of printed
    std::filesystem::path m_output;        ///< -o
    std::string m_clang;                   ///< --clang (else $FOOL_CLANG, else `clang`)
    bool m_mir_selftest{false};
    bool m_use_cache{false};
    std::filesystem::path m_cache_dir;
    bool m_bmi_roundtrip{false};
    bool m_bmi_selftest{false};
    bool m_toml_selftest{false};
    /// Parse entry point shared by every mode; a default-constructed manager simply parses.
    std::shared_ptr<fool::BMICacheManager> m_cache{std::make_shared<fool::BMICacheManager>()};
};

/// Reads the command line into `options`. Returns the exit code when foolc should stop now (`--help`: 0, a bad option: 2,
/// reported on stderr), else nothing.
std::optional<int> parse_options(int argc, char** argv, Options& options);

void print_usage();

/// `foolc --explain T0046`: prints the section of docs/errors.md for the code (built into foolc, src/Driver/Explain.cpp).
/// False, with a message on `out`, for a code that has none.
bool explain_error(std::string_view code, std::ostream& out);
/// `foolc --fix`: applies the fixes the run reported, each whole or not at all (one whose file changed since, or that overlaps a fix
/// already taken, is left out); with `dry_run`, prints each change instead. Returns how many fixes it applied (or would apply).
size_t apply_fixes(const std::vector<fool::Fix>& fixes, bool dry_run, std::ostream& out);

/// The platform foolc runs on: what `--build` targets unless `--target` says otherwise, because clang links for the host. Checking
/// keeps the fixed default (linux-x86_64) so that a check gives the same answer on every machine.
fool::TargetConfig host_target();

/// `<os>-<arch>` (`linux-x86_64`); false when the text has another shape.
bool parse_target(std::string_view text, fool::TargetConfig& out);

} // namespace fool::driver
