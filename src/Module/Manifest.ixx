//
// Created for patch 11: `fool.toml` / `overwrite.toml` support.
//

/**
 * @file Manifest.ixx
 * @brief Project manifests: `fool.toml` (the project and its packages) and `overwrite.toml` (personal settings that
 *        stay out of a distributed project), and the lookup of `@pack:` packages they drive.
 * @details `overwrite.toml` sits next to `fool.toml` and is laid over it key by key, so it can name a local package
 *          collection (`[packages] collections`) or replace a dependency (`[dependencies] name = { path = ".." }`)
 *          without the shared manifest knowing about either.
 */

module;

#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module fool.manifest;

import fool.diagnostics;
export import fool.version;

export namespace fool {

/// The value of a package option: a bool, an integer or text.
struct OptionValue {
    // 1. Member variables FIRST
    enum class Kind : uint8_t { Bool, Int, Text };
    Kind m_kind{Kind::Bool};
    bool m_bool{false};
    int64_t m_int{0};
    std::string m_text;

    // 2. Member functions
    [[nodiscard]] bool operator==(const OptionValue& other) const {
        return m_kind == other.m_kind && (m_kind == Kind::Bool ? m_bool == other.m_bool : m_kind == Kind::Int ? m_int == other.m_int : m_text == other.m_text);
    }
    /// As written in fool.toml: `true`, `3`, `"debug"`.
    [[nodiscard]] std::string shown() const;
    /// As a placeholder gives it to a build step: `1` / `0`, the number, the text.
    [[nodiscard]] std::string plain() const;
    [[nodiscard]] static const char* kind_name(Kind kind) { return kind == Kind::Bool ? "a bool" : kind == Kind::Int ? "an integer" : "text"; }
};

/// One `[dependencies]` entry.
/// Which table a dependency is written in.
enum class DependencyKind : uint8_t {
    Normal,   ///< `[dependencies]`: the package's code imports it
    Dev,      ///< `[dev-dependencies]`: only the project's own tests, examples and benchmarks (files outside src/ and lib/); never its dependents'
    Build,    ///< `[build-dependencies]`: a program for build steps (`{tool:name}`), run on the machine that builds
};

struct Dependency {
    // 1. Member variables FIRST
    std::string m_name;
    DependencyKind m_kind{DependencyKind::Normal};
    bool m_optional{false};              ///< `optional = true`: only when one of the package's features turns it on (`requires = ["dep:kit"]`)
    bool m_default_features{true};       ///< `default_features = false`: the package's `[features] default` stay off (unless another dependant wants them)
    std::vector<std::string> m_os;       ///< `os = ["linux"]`: only when building for these systems; empty: all
    std::vector<std::string> m_arch;     ///< `arch = ["x86_64"]`: only for these processors; empty: all
    std::string m_version;               ///< the requirement as written (`1`, `^1.2`, `>=1, <2`); empty accepts any
    VersionReq m_requirement;            ///< `m_version` read; any version when it could not be read (already reported)
    std::filesystem::path m_path;        ///< `path = ".."`: use this folder (resolved against the project folder)
    bool m_path_from_overwrite{false};   ///< the `path` comes from `overwrite.toml`: an override (see fool.resolve)
    std::string m_git;                   ///< `git = ".."`: recorded for the package manager, which does not exist yet
    std::string m_rev;                   ///< `rev`, `tag`, `branch`: recorded with the git source
    std::string m_tag;
    std::string m_branch;
    std::string m_prefix;                ///< `prefix = "sh"`: what this project calls the package in code (empty: the package's own prefix)
    std::vector<std::string> m_features; ///< `features = ["tls"]`: the package's optional parts this project turns on
    std::vector<std::pair<std::string, OptionValue>> m_options;   ///< `options = { log_level = 1 }`: values for the package's options
    std::string m_file;                  ///< the file and position of the entry, for diagnostics
    uint32_t m_line{0};
    uint32_t m_column{0};
};

/// One `[build.steps.<name>]`: a command that `--build` runs before it compiles (for example `perl Configure` and `make` for a C
/// library), once the project allows it (`[build] allow_steps`). Strings may use `{out}`, `{project}`, `{clang}`, `{os}`, `{arch}`,
/// `{target}` and `{jobs}`. Steps that do not wait for each other (`after`) may run at the same time.
struct BuildStep {
    // 1. Member variables FIRST
    std::string m_name;
    std::vector<std::string> m_run;                                  ///< the program and its arguments (no shell is involved)
    std::string m_cwd;                                               ///< relative to the project folder; empty: the project folder
    std::vector<std::pair<std::string, std::string>> m_env;          ///< variables set for the command
    std::vector<std::string> m_path;                                 ///< folders put in front of PATH for the command (and to find it)
    std::vector<std::string> m_os;                                   ///< only on these systems (`linux`, `macos`, `windows`); empty: all
    std::vector<std::string> m_inputs;                               ///< files or folders: when one is newer than every output, the step runs again
    std::vector<std::string> m_outputs;                              ///< files or folders the step makes; none: the step always runs
    std::vector<std::string> m_after;                                ///< steps of the same project that must finish first
    bool m_has_after{false};                                         ///< `after` written (even empty); without it the step waits for the one before it
    std::string m_feature;                                           ///< `feature = "tls"`: runs only when that feature is on; empty: always
};

/// What the linker is given besides the program's own IR: libraries, search folders, object files and C sources (clang compiles
/// those with the program), and any other clang argument. `[link]` holds the common part, `[link.<os>]` adds the part of one system.
struct LinkConfig {
    // 1. Member variables FIRST
    std::vector<std::string> m_libs;         ///< `-l<name>`
    std::vector<std::string> m_search;       ///< `-L<folder>`
    std::vector<std::string> m_objects;      ///< passed as they are
    std::vector<std::string> m_c_sources;    ///< compiled by clang
    std::vector<std::string> m_include;      ///< `-I<folder>` for the C sources (a library's headers)
    std::vector<std::string> m_args;         ///< passed as they are, last
    std::string m_linker;                    ///< `linker = "lld"` (the default: used when found) or `"system"` (the platform's linker); "": not set

    // 2. Member functions
    [[nodiscard]] bool empty() const {
        return m_libs.empty() && m_search.empty() && m_objects.empty() && m_c_sources.empty() && m_include.empty() && m_args.empty() && m_linker.empty();
    }
    void append(const LinkConfig& other);
};

/// One `[features.<name>]`: an optional part of a package that a dependent turns on (`features = ["tls"]` in its dependency entry).
/// While it is off, its build steps do not run, its `link` is not used and the lib files of its `export` cannot be imported.
/// `[options.<name>]`: a setting of a package that code reads at compile time (`@if (option("log_level") >= 2)`, `@option("x")`).
struct OptionDecl {
    // 1. Member variables FIRST
    std::string m_name;
    std::string m_description;
    OptionValue m_default;
    std::vector<OptionValue> m_values;       ///< allowed values; empty: any value of the default's kind

    // 2. Member functions
    /// Why `value` cannot be this option's value (another kind, or not among `values`); empty when it can.
    [[nodiscard]] std::string problem(const OptionValue& value) const;
    /// `text` (from `-D`) read as this option's kind: `true` / `false` / `1` / `0`, a number, or the text itself.
    [[nodiscard]] std::optional<OptionValue> from_text(std::string_view text) const;
};

struct Feature {
    // 1. Member variables FIRST
    std::string m_name;
    std::string m_description;
    std::vector<std::string> m_requires;                            ///< what this one turns on: a feature (`fast`), an optional dependency (`dep:kit`), a dependency's feature (`kit/tls`)
    std::vector<std::string> m_export;                              ///< lib files (`tls`, `tls/*`) only this feature opens
    LinkConfig m_link;                                              ///< `[features.<name>.link]`
    std::vector<std::pair<std::string, LinkConfig>> m_link_by_os;   ///< `[features.<name>.link.windows]`, ...
};

/// One `[profiles.<name>]`, as a CMake preset: how a build is made. `debug` and `release` exist without being written (and may be
/// changed); `foolc --build --profile <name>` picks one, `--release` means `release`, and flags on the command line win over it.
/// What a profile builds goes to `.fool_build/<target>/<profile>/`.
struct Profile {
    // 1. Member variables FIRST
    std::string m_name;
    std::string m_inherits;                  ///< the profile whose settings this one starts from (`inherits = "release"`)
    std::optional<bool> m_release;           ///< optimized (-O1 per module); unset: from `inherits`, else off
    std::optional<bool> m_debug_info;        ///< unset: from `inherits`, else on exactly when not `release`
    std::optional<bool> m_lto;               ///< ThinLTO (implies `release`)
    std::string m_target;                    ///< `linux-x86_64`; empty: from `inherits`, else the host
    std::vector<std::string> m_features;     ///< `features = ["tls", "kit/tls"]`: the project's features, and its dependencies', it turns on (with what it inherits)
    std::vector<std::pair<std::string, OptionValue>> m_options;   ///< `options = { log_level = 0, "wave/log_level" = 1 }` (own first, then inherited)
};

/// `[package]` facts for people and registries (PK21): all optional, checked for type, shown by `--show-packages`.
struct PackageMetadata {
    // 1. Member variables FIRST
    std::string m_description;
    std::vector<std::string> m_authors;
    std::string m_license;                 ///< an SPDX expression: `MIT`, `MIT OR Apache-2.0`, `GPL-2.0-only WITH Classpath-exception-2.0`
    std::string m_repository;
    std::string m_homepage;
    std::string m_documentation;
    std::string m_readme;                  ///< a file of the package, relative to its folder
    std::vector<std::string> m_keywords;   ///< at most 5, each a word of at most 20 letters, digits, '-' or '_'
    std::vector<std::string> m_categories;
    std::vector<std::string> m_include;    ///< what a published copy holds (paths and globs); empty: everything not excluded
    std::vector<std::string> m_exclude;
};

/// One entry of `[package] retract = ["1.4.0", ">=1.5.0, <1.5.3"]` (PK9).
struct Retraction {
    // 1. Member variables FIRST
    std::string m_spec;          ///< as written in `[package] retract`
    VersionReq m_req;            ///< parsed version requirement
    std::string m_file;          ///< manifest file where it was declared
    uint32_t m_line{1};
    uint32_t m_column{1};
};

struct Manifest;

/// The system name `fool.toml` uses: the compiler calls macOS `darwin`, while manifests write `macos`.
[[nodiscard]] std::string_view manifest_os(std::string_view target_os);

/// What a git dependency asks for (`tag:v1`, `branch:main`, `rev:<hash>` or `default`), as `fool.lock` records it.
[[nodiscard]] std::string git_ref(const Dependency& dependency);

/// Where a project build puts its program: `<dir>/.fool_build/<target>/<profile>/bin/<package name, else the entry's stem>`.
/// Shared by `foolc --build` and `fool run`, which starts it.
std::filesystem::path program_path(const Manifest& manifest, const std::filesystem::path& dir, std::string_view target,
                                   std::string_view profile, std::string_view entry_stem);

/// If a build step of `manifest` declares the project's program entry (`<src>/<main_file>`, or `<main_file>` when `<src>` does
/// not exist yet) among its `outputs`, return that entry path; otherwise `std::nullopt`. Only steps that run count: of
/// `target_os`, and of no feature or of one that is on (the default features and `profile_features`, with what they require).
[[nodiscard]] std::optional<std::filesystem::path> generated_entry_path(const Manifest& manifest,
                                                                        const std::filesystem::path& dir,
                                                                        std::string_view target_os,
                                                                        const std::vector<std::string>& profile_features);

/// The version of this foolc (`0.1.0`), what `[package] fool = ">=0.3"` is compared with.
std::string_view compiler_version();

/**
 * @struct Manifest
 * @brief What `fool.toml` and `overwrite.toml` say about the project in `m_dir`. A folder with neither file gets the defaults.
 */
struct Manifest {
    // 1. Member variables FIRST
    std::filesystem::path m_dir;
    bool m_has_manifest{false};
    bool m_has_overwrite{false};
    std::string m_name;
    std::string m_version;
    std::string m_fool;                  ///< `[package] fool = ">=0.3"`: the foolc versions the package needs (empty: any)
    uint32_t m_fool_line{1};             ///< where that is written (in fool.toml or overwrite.toml, m_fool_origin)
    uint32_t m_fool_column{1};
    uint8_t m_fool_origin{0};
    std::vector<Retraction> m_retractions;   ///< `[package] retract = [...]`: versions the newest release takes back (PK9)
    PackageMetadata m_metadata;
    std::string m_prefix;                ///< `[package] prefix`: what other packages call this one in code (empty: its name)
    bool m_prelude{false};               ///< `[package] prelude = true`: every file of the package imports `* from @std:prelude`
    std::string m_src{"src"};            ///< what `@src:` means inside this project
    std::string m_lib{"lib"};            ///< what `@lib:` means; also the folder of a package that other projects import from
    std::string m_main_file{"main.fo"};  ///< `[package] main_file`: the program's entry, in the src folder (`foolc --build <project>`)
    std::string m_lib_file{"lib.fo"};    ///< `[package] lib_file`: the library's entry, in the lib folder (`#import @pack:name;`)
    std::vector<std::string> m_export;   ///< `[package] export`: the other lib files dependents may import (`geo/solid`, `geo/*`)
    std::string m_packages{"packages"};  ///< the project's own install folder, relative to `m_dir`
    std::vector<Dependency> m_dependencies;
    std::vector<std::filesystem::path> m_collections;   ///< shared package collections searched after the install folder
    bool m_install_local{false};                         ///< `[packages] install = "local"`: install into `packages/` instead of a collection (PK3)
    std::string m_build_out;                             ///< `[build] out`: where the steps put what they make (`{out}`), relative to `m_dir`;
                                                         ///< empty: `build/<target>/out` (one folder per target, as a native library is built per target)
    std::vector<BuildStep> m_steps;                      ///< `[build.steps.*]` in file order; `after` names known, acyclic, same systems
    // Read only from the project being built (a package cannot allow its own steps or set the build's limits):
    bool m_allow_steps{false};                           ///< `[build] allow_steps`: `--build` may run this project's own steps
    std::vector<std::string> m_allow_package_steps;      ///< `[build] allow_package_steps`: packages whose steps may run; `*`: all
    unsigned m_jobs{0};                                  ///< `[build] jobs`: steps run at the same time at most; 0: not set
    std::vector<std::string> m_path;                     ///< `[build] path`: folders put in front of PATH for every step the build runs
    LinkConfig m_link;                                   ///< `[link]`
    CheckLevels m_checks;                                ///< `[checks]`: levels for this package's own code (design-async.md 6.3)
    std::vector<std::pair<std::string, LinkConfig>> m_link_by_os;   ///< `[link.linux]`, `[link.windows]`, ...
    std::vector<Feature> m_features;                     ///< `[features.*]` in file order
    std::vector<std::string> m_default_features;         ///< `[features] default = ["tls"]`: on unless a dependant writes `default_features = false`
    std::vector<Profile> m_profiles;
    std::vector<OptionDecl> m_options;                   ///< `[options.*]` in file order
    std::vector<std::pair<std::string, OptionValue>> m_info;   ///< `[info]` facts published to dependents (bool, int, text)

    // 2. Member functions
    [[nodiscard]] const Dependency* find_dependency(std::string_view name) const;
    [[nodiscard]] const Retraction* retracted(const Version& version) const;
    /// `normal`, `dev` or `build`, as the lock and `--show-packages` write it.
    static std::string_view kind_name(DependencyKind kind);
    [[nodiscard]] std::filesystem::path packages_dir() const { return m_dir / m_packages; }
    /// `[link]` with the table of `os` laid after it, then the link tables of the features in `features` (each with its `os` table).
    [[nodiscard]] LinkConfig link_for(std::string_view os, const std::set<std::string>& features = {}) const;
    [[nodiscard]] const Feature* find_feature(std::string_view name) const;
    [[nodiscard]] const OptionDecl* find_option(std::string_view name) const;
    /// `name1, name2, ...` of the declared options, for messages.
    [[nodiscard]] std::string option_names() const;
    [[nodiscard]] const OptionValue* find_info(std::string_view name) const;
    /// `name1, name2, ...` of the declared `[info]` keys, for messages.
    [[nodiscard]] std::string info_names() const;
    /// The profile `name` with what it inherits filled in (`debug` and `release` are built in); nullopt when there is none.
    [[nodiscard]] std::optional<Profile> profile(std::string_view name) const;
    /// `requested` with the features each of them requires, transitively; names the package does not declare are left out.
    [[nodiscard]] std::set<std::string> with_required(const std::set<std::string>& requested) const;
};

/// Reads `<dir>/fool.toml` and `<dir>/overwrite.toml` (either may be missing); problems are reported through `diag`.
Manifest load_manifest(const std::filesystem::path& dir, DiagnosticEngine& diag);

/// Where a package was found, or why it was not.
struct PackageLocation {
    // 1. Member variables FIRST
    std::filesystem::path m_root;        ///< the package folder; empty when not found
    std::string m_error;
};

/// Finds the package `name` for a project: the first of `projects` that declares a `path` for it wins, otherwise each
/// project's install folder and then its collections are searched in turn. `manifest_of` loads the manifest of a package folder.
PackageLocation locate_package(std::string_view name, const std::vector<const Manifest*>& projects,
                               const std::function<const Manifest&(const std::filesystem::path&)>& manifest_of);

/// Runs the manifest checks (version matching) and the TOML reader's own checks; true when all passed.
bool run_manifest_selftest(std::ostream& out);

}  // namespace fool
