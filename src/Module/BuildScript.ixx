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
 *
 *          Steps are code from the project and its packages, so none runs unless the project being built allows it: its own
 *          steps with `[build] allow_steps = true`, a package's with `[build] allow_package_steps = ["name"]` (in `fool.toml` or
 *          `overwrite.toml`), or any of them with `--allow-build-steps[=name,...]`. A package cannot allow its own steps.
 *
 *          A step waits for the steps in its `after` (without `after`: for the step written before it). Steps that wait for
 *          nothing still running start together, at most `jobs` at a time; each one's output is captured and printed as one
 *          block, in the order the steps would run one at a time, and its `fool:` lines are applied in that order too.
 */

module;

#include <map>
#include <set>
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
    bool m_allow_all{false};        ///< `--allow-build-steps`: the steps of the project and of every package may run
    std::vector<std::string> m_allowed;   ///< `--allow-build-steps=a,b`: these packages (or the project, by its name) may run steps
    unsigned m_jobs{0};             ///< `-j N`: steps run at the same time at most; 0: `[build] jobs`, else the processor count
    std::string m_profile{"debug"};   ///< results and stamps go to `<project>/.fool_build/<os>-<arch>/<profile>/`
    std::string m_host_os;          ///< the machine that builds, where build dependencies' steps run (empty: m_os)
    std::string m_host_arch;        ///< (empty: m_arch)
};

/// One project whose steps a build runs.
struct BuildProject {
    // 1. Member variables FIRST
    const Manifest* m_manifest{nullptr};
    std::string m_name;             ///< what the project being built calls it (the `[dependencies]` key); the project: its package name
    bool m_root{false};             ///< the project being built: its manifest decides what may run
    std::set<std::string> m_features;   ///< its features that are on (what its dependents asked for, with what those require)
    std::map<std::string, std::string> m_options;   ///< `{option:name}`: its options' values, as a step gets them (`1` / `0`, a number, text)
    std::string m_deps_key;                         ///< direct dependencies' versions, info, features and options, included in the step stamp key
    bool m_tool{false};             ///< a build dependency (or what one needs): its steps run for the host, and its [link] is not the program's
    std::map<std::string, const Manifest*> m_tools;   ///< `{tool:name}`: its `[build-dependencies]` in the build
};

/// Runs the steps of `projects` (packages first, the project being built last, one project after the other) and adds each
/// project's `[link]` to `link`, after the settings its steps print. Before anything runs, every project that has steps for this
/// system must be allowed (see the file comment); otherwise nothing runs and the error says how to allow them. Errors (a refused
/// or failing step, a bad placeholder) are reported through `diag`; false when there were any.
bool run_build_steps(const std::vector<BuildProject>& projects, const BuildEnvironment& environment, DiagnosticEngine& diag, LinkConfig& link);

/// `text` as one command-line argument for `sh` (`std::system` on Linux and macOS, for the clang that links). Build steps start
/// without a shell (fool::platform::run_process), so they do not use this. False when it cannot be quoted: a line break.
bool quote_argument(std::string_view text, std::string& out);

}  // namespace fool
