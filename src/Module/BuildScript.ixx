//
// Created for patch 31: build steps and link settings of `fool.toml`.
//

/**
 * @file BuildScript.ixx
 * @brief Runs the `[build.steps.*]` of a project before `--build` and gathers what the linker needs (`[link]`, and the
 *        `fool:` lines a step prints).
 * @details A step is a program with arguments (never a shell line), for example `perl Configure` or `make` to build a C library.
 *          It runs in the project folder (or its `cwd`), with its `env`, only on the systems named in `os`, and is skipped
 *          while every `outputs` entry is newer than every `inputs` entry and the command has not changed. Whatever it prints
 *          on a line starting with `fool:` is read as a setting for the link: `fool:link-lib=ssl`, `fool:link-search=<dir>`,
 *          `fool:link-object=<file>`, `fool:link-arg=<argument>`, `fool:c-source=<file>`. Other output is passed through.
 */

module;

#include <string>
#include <string_view>
#include <vector>

export module fool.buildscript;

import fool.diagnostics;
import fool.manifest;

export namespace fool {

/// What the build steps need to know about the build they belong to.
struct BuildEnvironment {
    // 1. Member variables FIRST
    std::string m_clang{"clang"};   ///< `{clang}`: the clang that links the program (a step may compile C with it)
    std::string m_os{"linux"};      ///< `{os}`
    std::string m_arch{"x86_64"};   ///< `{arch}`
    bool m_quiet{false};            ///< do not report steps and pass their output through
};

/// Runs the steps of one project in order, then adds the project's own `[link]` to `link`. The settings the steps print come first.
/// Errors (a step that fails, a bad placeholder) are reported through `diag`; false when there were any.
bool run_build_steps(const Manifest& manifest, const BuildEnvironment& environment, DiagnosticEngine& diag, LinkConfig& link);

/// `text` as one command-line argument for `sh` (`std::system` on Linux and macOS). Windows starts programs without a shell
/// (fool::platform::run_process), so it does not use this. False (and `out` untouched) when it cannot be quoted: a line break.
bool quote_argument(std::string_view text, std::string& out);

}  // namespace fool
