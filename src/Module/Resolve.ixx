//
// Created for dependency version resolution.
//

/**
 * @file Resolve.ixx
 * @brief Version resolution: one version of each package for the whole dependency graph of the projects being compiled,
 *        chosen against the requirements of every dependant, and the `fool.lock` file that records the result.
 * @details The roots are the projects being compiled; their `[dependencies]`, and those of each chosen package, are the
 *          requirements. Candidates are the installed folders `name` and `name@version` (see docs/language.md,
 *          "Versions and resolution"). The resolver backtracks; when no choice satisfies everything, a greedy pass names the
 *          packages that conflict and the chains of dependants behind each requirement.
 */

module;

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

export module fool.resolve;

import fool.diagnostics;
import fool.manifest;

export namespace fool {

/// How the resolver treats `fool.lock`.
/// A value for a package option from outside the manifests: the build's profile, or `-D`.
struct OptionOverride {
    // 1. Member variables FIRST
    std::string m_package;       ///< the package (`-D wave/log_level=...`); empty: the project being built
    std::string m_name;
    OptionValue m_value;         ///< from a profile: as written
    std::string m_text;          ///< from `-D`: read as the option's kind (used when `m_from_text`)
    bool m_from_text{false};
    std::string m_source;        ///< `-D wave/log_level=3`, `profile 'release'`: named in errors
};

struct ResolveOptions {
    // 1. Member variables FIRST
    bool m_update_lock{false};   ///< `--update-lock`: ignore the recorded versions (pick the highest) and write the result
    bool m_locked{false};        ///< `--locked`: never write; a result that differs from the file is an error
    std::vector<std::string> m_update;   ///< `--update-lock=kit,shapes`: unlock these (and what must move with them), keep the rest
    std::string m_precise;               ///< `--precise 1.4.2`: the version the one package of m_update gets
    std::vector<OptionOverride> m_option_overrides;   ///< applied in order, after what the manifests ask (a later one wins)
    std::string m_os;                ///< the system being built for: a dependency with `os = [...]` that leaves it out is absent
    std::string m_arch;              ///< the processor, for `arch = [...]`
    std::vector<std::string> m_features;   ///< a profile's `features`: `tls` (the projects') or `kit/tls` (a package's)
    std::string m_features_source;         ///< who asked (`profile 'ci'`), for messages
};

/// The version chosen for one package.
struct ResolvedPackage {
    // 1. Member variables FIRST
    std::string m_name;
    std::filesystem::path m_root;            ///< the package folder
    std::string m_version;                   ///< empty: the package states no version
    std::string m_source{"installed"};       ///< "installed", "path" or "git"
    std::filesystem::path m_path;            ///< for source "path": the folder a dependant named
    std::string m_git;                       ///< for source "git": the URL
    std::string m_commit;                    ///< the installed checkout's commit, when it is a git checkout
    std::string m_ref;                       ///< for source "git": what fool.toml asks for (`git_ref`)
    bool m_override{false};                  ///< chosen by a `path` in a root's `overwrite.toml`
    bool m_locked{false};                    ///< the version recorded in `fool.lock`
    bool m_retracted{false};                 ///< kept from `fool.lock` (or `--precise`) despite `[package] retract` (PK9)
    bool m_yanked{false};                    ///< kept from `fool.lock` despite a registry `yanked` flag (PK9 / PK20)
    std::string m_retracted_by;              ///< version whose `retract` matched this copy
    std::string m_retract_spec;              ///< the matching requirement from `[package] retract`
    std::vector<std::string> m_dependencies; ///< the names of its own dependencies (those in the build)
    std::set<std::string> m_build_dependencies;   ///< which of them are `[build-dependencies]`
    std::set<std::string> m_features;        ///< its features that are on: those its dependents ask for, with what they require
};

/// The outcome of a resolution. A package is in at most one of the two maps; one in neither was never required.
struct Resolution {
    // 1. Member variables FIRST
    std::map<std::string, ResolvedPackage> m_packages;
    std::map<std::string, std::string> m_failures;   ///< name -> why it could not be resolved (already reported)
    std::map<std::string, std::map<std::string, OptionValue>> m_options;   ///< package (or root project) name -> its options' values
    std::map<std::string, std::set<std::string>> m_root_features;          ///< root project name -> its features that are on
    /// The folder of a project or package (folder_key) -> its dependencies that are not in the build, and why (optional and off,
    /// not for this system, or a package's dev-dependency).
    std::map<std::string, std::map<std::string, std::string>> m_absent;

    // 2. Member functions
    [[nodiscard]] const ResolvedPackage* find(const std::string& name) const {
        const auto it = m_packages.find(name);
        return it == m_packages.end() ? nullptr : &it->second;
    }
    /// Why the dependency `name` of the project or package in `owner_dir` is not in the build; nullptr when it is.
    [[nodiscard]] const std::string* absent(const std::filesystem::path& owner_dir, const std::string& name) const;
    [[nodiscard]] const std::string* failure(const std::string& name) const {
        const auto it = m_failures.find(name);
        return it == m_failures.end() ? nullptr : &it->second;
    }
};

/// Resolves the dependencies of `roots` (the projects being compiled), reports conflicts through `diag`, reads each root's
/// `fool.lock` and writes it when the result changed it (see ResolveOptions). `manifest_of` loads the manifest of a folder.
Resolution resolve_packages(const std::vector<const Manifest*>& roots,
                            const std::function<const Manifest&(const std::filesystem::path&)>& manifest_of,
                            const ResolveOptions& options, DiagnosticEngine& diag);

/// The commit an installed git checkout is at (read from its `.git`, without running git); empty when it is not one.
std::string git_commit_of(const std::filesystem::path& folder);

}  // namespace fool
