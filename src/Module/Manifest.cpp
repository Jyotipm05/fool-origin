//
// Created for patch 11: `fool.toml` / `overwrite.toml` support.
//

/**
 * @file Manifest.cpp
 * @brief Loads `fool.toml` / `overwrite.toml` into a Manifest and finds `@pack:` packages.
 */

module;

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.manifest;

import fool.common;
import fool.diagnostics;
import fool.toml;

namespace fool {

namespace fs = std::filesystem;

const Dependency* Manifest::find_dependency(std::string_view name) const {
    for (const Dependency& dependency : m_dependencies) {
        if (dependency.m_name == name) return &dependency;
    }
    return nullptr;
}

void LinkConfig::append(const LinkConfig& other) {
    m_libs.insert(m_libs.end(), other.m_libs.begin(), other.m_libs.end());
    m_search.insert(m_search.end(), other.m_search.begin(), other.m_search.end());
    m_objects.insert(m_objects.end(), other.m_objects.begin(), other.m_objects.end());
    m_c_sources.insert(m_c_sources.end(), other.m_c_sources.begin(), other.m_c_sources.end());
    m_args.insert(m_args.end(), other.m_args.begin(), other.m_args.end());
}

LinkConfig Manifest::link_for(std::string_view os) const {
    LinkConfig config = m_link;
    for (const auto& [name, extra] : m_link_by_os) {
        if (name == os) config.append(extra);
    }
    return config;
}

namespace {

constexpr const char* kManifestFile = "fool.toml";
constexpr const char* kOverwriteFile = "overwrite.toml";

/// Reports problems against the file a value came from.
class Reporter {
    DiagnosticEngine& m_diag;
    std::string m_files[2];

public:
    Reporter(DiagnosticEngine& diag, std::string manifest_file, std::string overwrite_file)
        : m_diag(diag), m_files{std::move(manifest_file), std::move(overwrite_file)} {}

    void report(Severity severity, uint8_t origin, uint32_t line, uint32_t column, std::string message) {
        const std::string saved = m_diag.current_file();
        m_diag.set_current_file(m_files[origin < 2 ? origin : 0]);
        const SourceLocation where(line, column, 0);
        m_diag.report(severity, SourceSpan(where, where), std::move(message));
        m_diag.set_current_file(saved);
    }

    void error(const toml::Value& at, std::string message) {
        report(Severity::Error, at.m_origin, at.m_line, at.m_column, std::move(message));
    }

    void warning(const toml::Value& at, std::string message) {
        report(Severity::Warning, at.m_origin, at.m_line, at.m_column, std::move(message));
    }
};

bool read_file(const fs::path& path, std::string& out) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

std::string home_folder() {
    auto env = [](const char* name) -> std::string {
#if defined(_MSC_VER)
        char* value = nullptr;
        size_t size = 0;
        std::string result;
        if (_dupenv_s(&value, &size, name) == 0 && value != nullptr) result = value;
        std::free(value);
        return result;
#else
        const char* value = std::getenv(name);
        return value != nullptr ? value : "";
#endif
    };
    std::string home = env("HOME");
    if (home.empty()) home = env("USERPROFILE");
    return home;
}

/// A path written in a manifest: `~` is the home folder, a relative path is relative to the project folder.
bool resolve_path(Reporter& reporter, const toml::Value& at, const fs::path& dir, fs::path& out) {
    const std::string& text = at.m_string;
    if (text.empty()) {
        reporter.error(at, "a path cannot be empty");
        return false;
    }
    if (text == "~" || text.starts_with("~/") || text.starts_with("~\\")) {
        const std::string home = home_folder();
        if (home.empty()) {
            reporter.error(at, "cannot expand '~' in '" + text + "': no home folder is set (HOME / USERPROFILE)");
            return false;
        }
        out = (fs::path(home) / text.substr(text.size() > 1 ? 2 : 1)).lexically_normal();
    } else {
        const fs::path given(text);
        out = given.is_absolute() ? given.lexically_normal() : (dir / given).lexically_normal();
    }
    if (out.filename().empty()) out = out.parent_path();
    return true;
}

/// `table[key]` as a string, or leaves `out` alone; a value of another kind is an error.
bool string_field(Reporter& reporter, const toml::Value& table, const char* key, const char* where, std::string& out) {
    const toml::Value* value = table.find(key);
    if (value == nullptr) return true;
    if (!value->is_string()) {
        reporter.error(*value, std::string("'") + where + "' must be a string, not " + toml::Value::describe(value->m_kind));
        return false;
    }
    out = value->m_string;
    return true;
}

void warn_unknown_keys(Reporter& reporter, const toml::Value& table, std::initializer_list<const char*> known, const std::string& where) {
    for (const auto& [key, item] : std::views::zip(table.m_keys, table.m_items)) {
        if (!std::ranges::any_of(known, [&](const char* name) { return key == name; })) {
            reporter.warning(item, "unknown key '" + key + "' in " + where + " (ignored)");
        }
    }
}

/// A single path component: `src`, `lib` and `packages` name folders, never somewhere else.
bool check_folder_name(Reporter& reporter, const toml::Value& table, const char* key, std::string& value, const char* fallback) {
    const toml::Value* at = table.find(key);
    if (at == nullptr || !at->is_string()) return true;
    const fs::path path(value);
    if (value.empty() || path.is_absolute() || value.find("..") != std::string::npos) {
        reporter.error(*at, std::string("'") + key + "' must be a folder inside the project, not '" + value + "'");
        value = fallback;
        return false;
    }
    return true;
}

void read_package(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* package = root.find("package");
    if (package == nullptr) return;
    if (!package->is_table()) {
        reporter.error(*package, std::string("'package' must be a table, not ") + toml::Value::describe(package->m_kind));
        return;
    }
    string_field(reporter, *package, "name", "package.name", manifest.m_name);
    string_field(reporter, *package, "version", "package.version", manifest.m_version);
    string_field(reporter, *package, "src", "package.src", manifest.m_src);
    string_field(reporter, *package, "lib", "package.lib", manifest.m_lib);
    check_folder_name(reporter, *package, "src", manifest.m_src, "src");
    check_folder_name(reporter, *package, "lib", manifest.m_lib, "lib");
    warn_unknown_keys(reporter, *package, {"name", "version", "src", "lib"}, "[package]");
}

void read_packages(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* packages = root.find("packages");
    if (packages == nullptr) return;
    if (!packages->is_table()) {
        reporter.error(*packages, std::string("'packages' must be a table, not ") + toml::Value::describe(packages->m_kind));
        return;
    }
    string_field(reporter, *packages, "dir", "packages.dir", manifest.m_packages);
    check_folder_name(reporter, *packages, "dir", manifest.m_packages, "packages");

    auto add = [&](const toml::Value& entry) {
        if (!entry.is_string()) {
            reporter.error(entry, std::string("a package collection must be a path string, not ") + toml::Value::describe(entry.m_kind));
            return;
        }
        fs::path folder;
        if (resolve_path(reporter, entry, manifest.m_dir, folder)) manifest.m_collections.push_back(std::move(folder));
    };
    if (const toml::Value* one = packages->find("collection")) add(*one);
    if (const toml::Value* many = packages->find("collections")) {
        if (!many->is_array()) {
            reporter.error(*many, std::string("'packages.collections' must be an array of paths, not ") + toml::Value::describe(many->m_kind));
        } else {
            for (const toml::Value& entry : many->m_items) add(entry);
        }
    }
    warn_unknown_keys(reporter, *packages, {"dir", "collection", "collections"}, "[packages]");
}

void read_dependencies(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* dependencies = root.find("dependencies");
    if (dependencies == nullptr) return;
    if (!dependencies->is_table()) {
        reporter.error(*dependencies, std::string("'dependencies' must be a table, not ") + toml::Value::describe(dependencies->m_kind));
        return;
    }
    for (size_t i = 0; i < dependencies->m_keys.size(); ++i) {
        const toml::Value& entry = dependencies->m_items[i];
        Dependency dependency;
        dependency.m_name = dependencies->m_keys[i];
        if (entry.is_string()) {
            dependency.m_version = entry.m_string;
        } else if (entry.is_table()) {
            const std::string where = "dependency '" + dependency.m_name + "'";
            string_field(reporter, entry, "version", "version", dependency.m_version);
            string_field(reporter, entry, "git", "git", dependency.m_git);
            if (const toml::Value* path = entry.find("path")) {
                if (!path->is_string()) {
                    reporter.error(*path, std::string("'path' must be a string, not ") + toml::Value::describe(path->m_kind));
                } else {
                    resolve_path(reporter, *path, manifest.m_dir, dependency.m_path);
                }
            }
            warn_unknown_keys(reporter, entry, {"version", "path", "git", "branch", "tag", "rev"}, where);
        } else {
            reporter.error(entry, "dependency '" + dependency.m_name + "' must be a version string or a table, not " +
                                  toml::Value::describe(entry.m_kind));
            continue;
        }
        manifest.m_dependencies.push_back(std::move(dependency));
    }
}

/// `table[key]` as an array of strings; a missing key leaves `out` alone, another kind is an error.
bool string_list(Reporter& reporter, const toml::Value& table, const char* key, const std::string& where, std::vector<std::string>& out) {
    const toml::Value* value = table.find(key);
    if (value == nullptr) return true;
    if (value->is_string()) {
        out.push_back(value->m_string);
        return true;
    }
    if (!value->is_array()) {
        reporter.error(*value, "'" + where + "." + key + "' must be an array of strings, not " + toml::Value::describe(value->m_kind));
        return false;
    }
    bool ok = true;
    for (const toml::Value& item : value->m_items) {
        if (!item.is_string()) {
            reporter.error(item, "'" + where + "." + key + "' holds strings only, not " + toml::Value::describe(item.m_kind));
            ok = false;
            continue;
        }
        out.push_back(item.m_string);
    }
    return ok;
}

constexpr std::initializer_list<const char*> kOperatingSystems = {"linux", "macos", "windows", "freebsd"};

void read_link_table(Reporter& reporter, const toml::Value& table, const std::string& where, LinkConfig& link, bool allow_systems) {
    string_list(reporter, table, "libs", where, link.m_libs);
    string_list(reporter, table, "search", where, link.m_search);
    string_list(reporter, table, "objects", where, link.m_objects);
    string_list(reporter, table, "c_sources", where, link.m_c_sources);
    string_list(reporter, table, "args", where, link.m_args);
    if (!allow_systems) {
        warn_unknown_keys(reporter, table, {"libs", "search", "objects", "c_sources", "args"}, where);
    }
}

void read_link(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* link = root.find("link");
    if (link == nullptr) return;
    if (!link->is_table()) {
        reporter.error(*link, std::string("'link' must be a table, not ") + toml::Value::describe(link->m_kind));
        return;
    }
    read_link_table(reporter, *link, "[link]", manifest.m_link, true);
    for (const auto& [key, item] : std::views::zip(link->m_keys, link->m_items)) {
        if (key == "libs" || key == "search" || key == "objects" || key == "c_sources" || key == "args") continue;
        if (!item.is_table() || !std::ranges::any_of(kOperatingSystems, [&](const char* name) { return key == name; })) {
            reporter.warning(item, "unknown key '" + key + "' in [link] (ignored; a system table is [link.linux], [link.macos], [link.windows] or [link.freebsd])");
            continue;
        }
        LinkConfig config;
        read_link_table(reporter, item, "[link." + key + "]", config, false);
        manifest.m_link_by_os.emplace_back(key, std::move(config));
    }
}

void read_build(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* build = root.find("build");
    if (build == nullptr) return;
    if (!build->is_table()) {
        reporter.error(*build, std::string("'build' must be a table, not ") + toml::Value::describe(build->m_kind));
        return;
    }
    string_field(reporter, *build, "out", "build.out", manifest.m_build_out);
    check_folder_name(reporter, *build, "out", manifest.m_build_out, ".fool_build/out");
    warn_unknown_keys(reporter, *build, {"out", "steps"}, "[build]");
    const toml::Value* steps = build->find("steps");
    if (steps == nullptr) return;
    if (!steps->is_table()) {
        reporter.error(*steps, std::string("'build.steps' must be a table of steps ([build.steps.<name>]), not ") + toml::Value::describe(steps->m_kind));
        return;
    }
    for (const auto& [name, item] : std::views::zip(steps->m_keys, steps->m_items)) {
        const std::string where = "[build.steps." + name + "]";
        if (!item.is_table()) {
            reporter.error(item, "build step '" + name + "' must be a table, not " + toml::Value::describe(item.m_kind));
            continue;
        }
        BuildStep step;
        step.m_name = name;
        string_list(reporter, item, "run", where, step.m_run);
        string_field(reporter, item, "cwd", (where + ".cwd").c_str(), step.m_cwd);
        string_list(reporter, item, "os", where, step.m_os);
        string_list(reporter, item, "inputs", where, step.m_inputs);
        string_list(reporter, item, "outputs", where, step.m_outputs);
        if (const toml::Value* env = item.find("env")) {
            if (!env->is_table()) {
                reporter.error(*env, "'" + where + ".env' must be a table of strings, not " + toml::Value::describe(env->m_kind));
            } else {
                for (const auto& [variable, value] : std::views::zip(env->m_keys, env->m_items)) {
                    if (!value.is_string()) {
                        reporter.error(value, "environment variable '" + variable + "' must be a string, not " + toml::Value::describe(value.m_kind));
                        continue;
                    }
                    step.m_env.emplace_back(variable, value.m_string);
                }
            }
        }
        warn_unknown_keys(reporter, item, {"run", "cwd", "env", "os", "inputs", "outputs"}, where);
        if (step.m_run.empty()) {
            reporter.error(item, "build step '" + name + "' has no 'run' (the program and its arguments, as an array)");
            continue;
        }
        for (const std::string& system : step.m_os) {
            if (!std::ranges::any_of(kOperatingSystems, [&](const char* known) { return system == known; })) {
                reporter.error(item, "build step '" + name + "': unknown system '" + system + "' in 'os' (linux, macos, windows or freebsd)");
            }
        }
        manifest.m_steps.push_back(std::move(step));
    }
}

std::vector<std::string_view> split_version(std::string_view text) {
    std::vector<std::string_view> parts;
    while (true) {
        const size_t dot = text.find('.');
        parts.push_back(text.substr(0, dot));
        if (dot == std::string_view::npos) return parts;
        text.remove_prefix(dot + 1);
    }
}

}  // namespace

Manifest load_manifest(const fs::path& dir, DiagnosticEngine& diag) {
    Manifest manifest;
    manifest.m_dir = dir.empty() ? fs::path(".") : dir;
    const fs::path files[2] = {manifest.m_dir / kManifestFile, manifest.m_dir / kOverwriteFile};
    Reporter reporter(diag, files[0].string(), files[1].string());

    toml::Value merged;
    for (uint8_t origin = 0; origin < 2; ++origin) {
        std::string text;
        if (!read_file(files[origin], text)) continue;
        (origin == 0 ? manifest.m_has_manifest : manifest.m_has_overwrite) = true;
        toml::ParseResult parsed = toml::parse(text);
        if (!parsed.m_ok) {
            reporter.report(Severity::Error, origin, parsed.m_line, parsed.m_column, parsed.m_message);
            continue;
        }
        parsed.m_root.set_origin(origin);
        toml::merge(merged, parsed.m_root);
    }

    read_package(reporter, merged, manifest);
    read_packages(reporter, merged, manifest);
    read_dependencies(reporter, merged, manifest);
    read_build(reporter, merged, manifest);
    read_link(reporter, merged, manifest);
    for (const auto& [key, item] : std::views::zip(merged.m_keys, merged.m_items)) {
        if (key != "package" && key != "packages" && key != "dependencies" && key != "build" && key != "link") {
            reporter.warning(item, "unknown table '" + key + "' (ignored)");
        }
    }
    return manifest;
}

bool version_matches(std::string_view requirement, std::string_view actual) {
    while (!requirement.empty() && (requirement.front() == '=' || requirement.front() == '^' ||
                                    requirement.front() == '~' || requirement.front() == ' ')) {
        requirement.remove_prefix(1);
    }
    if (requirement.empty() || requirement == "*") return true;
    const std::vector<std::string_view> wanted = split_version(requirement);
    const std::vector<std::string_view> have = split_version(actual);
    if (have.size() < wanted.size()) return false;
    return std::ranges::equal(wanted, have | std::views::take(wanted.size()));
}

PackageLocation locate_package(std::string_view name, const std::vector<const Manifest*>& projects,
                               const std::function<const Manifest&(const fs::path&)>& manifest_of) {
    PackageLocation result;
    const std::string package(name);
    std::vector<fs::path> searched;
    std::string mismatch;
    std::string git_source;

    for (const Manifest* project : projects) {
        const Dependency* dependency = project->find_dependency(name);
        const std::string wanted = dependency != nullptr ? dependency->m_version : std::string();

        if (dependency != nullptr && !dependency->m_path.empty()) {
            std::error_code ec;
            if (!fs::is_directory(dependency->m_path, ec)) {
                result.m_error = "dependency '" + package + "' points to '" + dependency->m_path.generic_string() +
                                 "', which is not a folder";
                return result;
            }
            const Manifest& found = manifest_of(dependency->m_path);
            if (!wanted.empty() && !found.m_version.empty() && !version_matches(wanted, found.m_version)) {
                result.m_error = "package '" + package + "' " + found.m_version + " in '" + dependency->m_path.generic_string() +
                                 "' does not satisfy the required version '" + wanted + "'";
                return result;
            }
            result.m_root = dependency->m_path;
            return result;
        }
        if (dependency != nullptr && !dependency->m_git.empty() && git_source.empty()) git_source = dependency->m_git;

        std::vector<fs::path> roots{project->packages_dir()};
        roots.insert(roots.end(), project->m_collections.begin(), project->m_collections.end());
        for (const fs::path& root : roots) {
            const fs::path candidate = (root / package).lexically_normal();
            bool seen = false;
            for (const fs::path& done : searched) seen = seen || done == candidate;
            if (seen) continue;
            searched.push_back(candidate);
            std::error_code ec;
            if (!fs::is_directory(candidate, ec)) continue;
            const Manifest& found = manifest_of(candidate);
            if (!wanted.empty() && !found.m_version.empty() && !version_matches(wanted, found.m_version)) {
                if (mismatch.empty()) {
                    mismatch = "package '" + package + "' " + found.m_version + " in '" + candidate.generic_string() +
                               "' does not satisfy the required version '" + wanted + "'";
                }
                continue;
            }
            result.m_root = candidate;
            return result;
        }
    }

    if (!mismatch.empty()) {
        result.m_error = mismatch;
        return result;
    }
    result.m_error = "package '" + package + "' is not installed";
    if (!searched.empty()) {
        result.m_error += " (expected in '" + searched.front().generic_string() + "'";
        for (size_t i = 1; i < searched.size(); ++i) {
            result.m_error += std::string(i == 1 ? "; also looked in '" : ", '") + searched[i].generic_string() + "'";
        }
        result.m_error += ")";
    }
    if (!git_source.empty()) {
        result.m_error += "; its git source '" + git_source + "' needs the package manager, which does not exist yet";
    }
    return result;
}

bool run_manifest_selftest(std::ostream& out) {
    struct Case { const char* requirement; const char* actual; bool expected; };
    const Case cases[] = {
        {"", "1.2.3", true},      {"*", "0.0.1", true},     {"1", "1.2.3", true},    {"1.2", "1.2.9", true},
        {"1.2", "1.3.0", false},  {"2", "1.9.9", false},    {"1.2.3", "1.2", false}, {"^1", "1.4.0", true},
        {"=1.2.3", "1.2.3", true}, {"1", "10.0.0", false},  {"1.0", "1.00", false},
    };
    size_t failures = 0;
    for (const Case& c : cases) {
        if (version_matches(c.requirement, c.actual) == c.expected) continue;
        ++failures;
        out << "manifest selftest: version_matches('" << c.requirement << "', '" << c.actual << "') should be "
            << (c.expected ? "true" : "false") << "\n";
    }
    const bool toml_ok = toml::run_selftest(out);
    if (failures == 0) out << "manifest selftest: ok (" << (sizeof(cases) / sizeof(cases[0])) << " version checks)\n";
    return failures == 0 && toml_ok;
}

}  // namespace fool
