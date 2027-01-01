//
// Created for patch 11: `fool.toml` / `overwrite.toml` support.
//

/**
 * @file Manifest.cpp
 * @brief Loads `fool.toml` / `overwrite.toml` into a Manifest and finds `@pack:` packages.
 */

module;

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <optional>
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

std::filesystem::path program_path(const Manifest& manifest, const std::filesystem::path& dir, std::string_view target,
                                   std::string_view profile, std::string_view entry_stem) {
    std::filesystem::path program = dir / ".fool_build" / target / profile / "bin" /
                                    (manifest.m_name.empty() ? std::string(entry_stem) : manifest.m_name);
#ifdef _WIN32
    program += ".exe";
#endif
    return program;
}

std::optional<std::filesystem::path> generated_entry_path(const Manifest& manifest, const std::filesystem::path& dir,
                                                          std::string_view target_os,
                                                          const std::vector<std::string>& profile_features) {
    if (manifest.m_steps.empty()) return std::nullopt;
    std::set<std::string> requested(manifest.m_default_features.begin(), manifest.m_default_features.end());
    requested.insert(profile_features.begin(), profile_features.end());
    const std::set<std::string> features = manifest.with_required(requested);
    std::error_code ec;
    fs::path abs_dir = fs::absolute(dir, ec).lexically_normal();
    if (!abs_dir.empty() && abs_dir.filename().empty()) abs_dir = abs_dir.parent_path();

    const std::string_view system = manifest_os(target_os);
    const std::string dir_text = abs_dir.string();
    const std::string out_text = manifest.m_build_out.empty() ? std::string() : (abs_dir / manifest.m_build_out).lexically_normal().string();
    const auto expand_output = [&](std::string_view raw) -> std::optional<fs::path> {
        std::string expanded;
        expanded.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
            const char c = raw[i];
            if ((c == '{' || c == '}') && i + 1 < raw.size() && raw[i + 1] == c) {
                expanded += c;
                ++i;
            } else if (c == '{') {
                const size_t close = raw.find('}', i);
                if (close == std::string_view::npos) return std::nullopt;
                const std::string_view name = raw.substr(i + 1, close - i - 1);
                if (name == "project") expanded += dir_text;
                else if (name == "out" && !out_text.empty()) expanded += out_text;
                else if (name == "os" && !system.empty()) expanded += system;
                else return std::nullopt;
                i = close;
            } else {
                expanded += c;
            }
        }
        std::ranges::replace(expanded, '\\', '/');
        const fs::path given(expanded);
        return (given.is_absolute() ? given : abs_dir / given).lexically_normal();
    };

    const auto matches_entry = [&](const fs::path& candidate) {
        const fs::path expected = candidate.lexically_normal();
        for (const BuildStep& step : manifest.m_steps) {
            if (!system.empty() && !step.m_os.empty() && !std::ranges::contains(step.m_os, system)) continue;
            if (!step.m_feature.empty() && !features.contains(step.m_feature)) continue;
            for (const std::string& output : step.m_outputs) {
                if (const std::optional<fs::path> resolved = expand_output(output); resolved && *resolved == expected) return true;
            }
        }
        return false;
    };

    const fs::path src_dir = dir / manifest.m_src;
    if (matches_entry(abs_dir / manifest.m_src / manifest.m_main_file)) return src_dir / manifest.m_main_file;
    if (!fs::is_directory(src_dir, ec) && matches_entry(abs_dir / manifest.m_main_file)) return dir / manifest.m_main_file;
    return std::nullopt;
}

const Retraction* Manifest::retracted(const Version& version) const {
    for (const Retraction& entry : m_retractions) {
        if (entry.m_req.matches(version)) return &entry;
    }
    return nullptr;
}

std::string_view Manifest::kind_name(DependencyKind kind) {
    switch (kind) {
        case DependencyKind::Dev: return "dev";
        case DependencyKind::Build: return "build";
        case DependencyKind::Normal: break;
    }
    return "normal";
}

void LinkConfig::append(const LinkConfig& other) {
    m_libs.insert(m_libs.end(), other.m_libs.begin(), other.m_libs.end());
    m_search.insert(m_search.end(), other.m_search.begin(), other.m_search.end());
    m_objects.insert(m_objects.end(), other.m_objects.begin(), other.m_objects.end());
    m_c_sources.insert(m_c_sources.end(), other.m_c_sources.begin(), other.m_c_sources.end());
    m_include.insert(m_include.end(), other.m_include.begin(), other.m_include.end());
    m_args.insert(m_args.end(), other.m_args.begin(), other.m_args.end());
    if (other.m_linker == "system" || m_linker.empty()) m_linker = other.m_linker;   // across projects: one that needs the system linker gets it
}

std::string_view manifest_os(std::string_view target_os) {
    return target_os == "darwin" ? std::string_view("macos") : target_os;
}

std::string git_ref(const Dependency& dependency) {
    if (!dependency.m_tag.empty()) return "tag:" + dependency.m_tag;
    if (!dependency.m_branch.empty()) return "branch:" + dependency.m_branch;
    if (!dependency.m_rev.empty()) return "rev:" + dependency.m_rev;
    return "default";
}

LinkConfig Manifest::link_for(std::string_view os, const std::set<std::string>& features) const {
    const std::string_view system = manifest_os(os);
    LinkConfig config = m_link;
    const auto add_system = [&](const std::vector<std::pair<std::string, LinkConfig>>& tables) {
        for (const auto& [name, extra] : tables) {
            if (name == system) {
                config.append(extra);
                if (!extra.m_linker.empty()) config.m_linker = extra.m_linker;   // [link.<os>] overrides [link]
            }
        }
    };
    add_system(m_link_by_os);
    for (const Feature& feature : m_features) {
        if (!features.contains(feature.m_name)) continue;
        config.append(feature.m_link);
        add_system(feature.m_link_by_os);
    }
    return config;
}

std::string OptionValue::shown() const {
    if (m_kind == Kind::Bool) return m_bool ? "true" : "false";
    if (m_kind == Kind::Int) return std::to_string(m_int);
    return "\"" + m_text + "\"";
}

std::string OptionValue::plain() const {
    if (m_kind == Kind::Bool) return m_bool ? "1" : "0";
    if (m_kind == Kind::Int) return std::to_string(m_int);
    return m_text;
}

std::string OptionDecl::problem(const OptionValue& value) const {
    if (value.m_kind != m_default.m_kind) {
        return "the option '" + m_name + "' takes " + OptionValue::kind_name(m_default.m_kind) + ", not " + value.shown();
    }
    if (!m_values.empty() && std::ranges::find(m_values, value) == m_values.end()) {
        std::string allowed;
        for (const OptionValue& one : m_values) allowed += (allowed.empty() ? "" : ", ") + one.shown();
        return "the option '" + m_name + "' is one of " + allowed + ", not " + value.shown();
    }
    return {};
}

std::optional<OptionValue> OptionDecl::from_text(std::string_view text) const {
    OptionValue value;
    value.m_kind = m_default.m_kind;
    if (value.m_kind == OptionValue::Kind::Bool) {
        if (text == "true" || text == "1") value.m_bool = true;
        else if (text == "false" || text == "0") value.m_bool = false;
        else return std::nullopt;
    } else if (value.m_kind == OptionValue::Kind::Int) {
        const auto [at, error] = std::from_chars(text.data(), text.data() + text.size(), value.m_int);
        if (error != std::errc{} || at != text.data() + text.size()) return std::nullopt;
    } else {
        value.m_text = std::string(text);
    }
    return value;
}

const OptionDecl* Manifest::find_option(std::string_view name) const {
    const auto it = std::ranges::find(m_options, name, &OptionDecl::m_name);
    return it == m_options.end() ? nullptr : &*it;
}

std::string Manifest::option_names() const {
    std::string names;
    for (const OptionDecl& option : m_options) names += (names.empty() ? "" : ", ") + option.m_name;
    return names;
}

const OptionValue* Manifest::find_info(std::string_view name) const {
    const auto it = std::ranges::find(m_info, name, &std::pair<std::string, OptionValue>::first);
    return it == m_info.end() ? nullptr : &it->second;
}

std::string Manifest::info_names() const {
    std::string names;
    for (const auto& [name, value] : m_info) names += (names.empty() ? "" : ", ") + name;
    return names;
}

std::optional<Profile> Manifest::profile(std::string_view name) const {
    Profile result;
    result.m_name = std::string(name);
    std::string next(name);
    std::set<std::string> seen;   // `inherits` was checked for cycles; this only stops a bad file from looping
    bool found = false;
    while (!next.empty() && seen.insert(next).second) {
        const auto it = std::ranges::find(m_profiles, next, &Profile::m_name);
        if (it == m_profiles.end()) {
            if (next == "release" && !result.m_release) result.m_release = true;   // the built-in ones
            if (next == "debug" || next == "release") found = true;
            break;
        }
        found = true;
        if (!result.m_release && it->m_release) result.m_release = it->m_release;
        if (!result.m_debug_info && it->m_debug_info) result.m_debug_info = it->m_debug_info;
        if (!result.m_lto && it->m_lto) result.m_lto = it->m_lto;
        if (result.m_target.empty()) result.m_target = it->m_target;
        for (const std::string& feature : it->m_features) {
            if (std::ranges::find(result.m_features, feature) == result.m_features.end()) result.m_features.push_back(feature);
        }
        for (const auto& [key, value] : it->m_options) {   // a profile's own value wins over the one it inherits
            if (std::ranges::find(result.m_options, key, &std::pair<std::string, OptionValue>::first) == result.m_options.end()) result.m_options.emplace_back(key, value);
        }
        // a written `debug` or `release` that inherits nothing still starts from the built-in one of its name
        if (it->m_inherits.empty() && it->m_name == "release" && !result.m_release) result.m_release = true;
        next = it->m_inherits;
    }
    if (!found) return std::nullopt;
    return result;
}

const Feature* Manifest::find_feature(std::string_view name) const {
    const auto it = std::ranges::find(m_features, name, &Feature::m_name);
    return it == m_features.end() ? nullptr : &*it;
}

std::set<std::string> Manifest::with_required(const std::set<std::string>& requested) const {
    std::set<std::string> on;
    std::vector<std::string> work(requested.begin(), requested.end());
    while (!work.empty()) {
        const std::string name = std::move(work.back());
        work.pop_back();
        const Feature* feature = find_feature(name);
        if (feature == nullptr || !on.insert(name).second) continue;
        for (const std::string& required : feature->m_requires) {   // `dep:kit` and `kit/tls` name dependencies: the resolver turns those on
            if (required.find(':') == std::string::npos && required.find('/') == std::string::npos) work.push_back(required);
        }
    }
    return on;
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

    void report(Severity severity, uint8_t origin, uint32_t line, uint32_t column, std::string message, std::string_view code = {}) {
        const std::string saved = m_diag.current_file();
        m_diag.set_current_file(m_files[origin < 2 ? origin : 0]);
        const SourceLocation where(line, column, 0);
        m_diag.report(severity, SourceSpan(where, where), std::move(message), code);
        m_diag.set_current_file(saved);
    }

    void error(const toml::Value& at, std::string_view code, std::string message) {
        report(Severity::Error, at.m_origin, at.m_line, at.m_column, std::move(message), code);
    }

    void warning(const toml::Value& at, std::string message) {
        report(Severity::Warning, at.m_origin, at.m_line, at.m_column, std::move(message));
    }

    [[nodiscard]] const std::string& file(uint8_t origin) const { return m_files[origin < 2 ? origin : 0]; }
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
        reporter.error(at, "L0076", "a path cannot be empty");
        return false;
    }
    if (text == "~" || text.starts_with("~/") || text.starts_with("~\\")) {
        const std::string home = home_folder();
        if (home.empty()) {
            reporter.error(at, "L0076", "cannot expand '~' in '" + text + "': no home folder is set (HOME / USERPROFILE)");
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
        reporter.error(*value, "L0077", std::string("'") + where + "' must be a string, not " + toml::Value::describe(value->m_kind));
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
        reporter.error(*at, "L0078", std::string("'") + key + "' must be a folder inside the project, not '" + value + "'");
        value = fallback;
        return false;
    }
    return true;
}

/// An entry file is a module's main file in the src or lib folder: a `.fo` name such as `app.fo` (no folder).
void check_entry_file(Reporter& reporter, const toml::Value& table, const char* key, std::string& value, const char* fallback) {
    const toml::Value* at = table.find(key);
    if (at == nullptr || !at->is_string()) return;
    if (!value.ends_with(".fo") || value.size() <= 3 || value.find_first_of("/\\:") != std::string::npos) {
        reporter.error(*at, "L0079", std::string("'") + key + "' names a '.fo' file in the folder, such as '" + fallback + "', not '" + value + "'");
        value = fallback;
    }
}

/// A prefix is what code writes before `::`: an identifier (letters, digits and `_`, not starting with a digit).
void check_prefix(Reporter& reporter, const toml::Value& table, const char* key, std::string& value) {
    const toml::Value* at = table.find("prefix");
    if (at == nullptr || !at->is_string()) return;
    const auto identifier_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    if (value.empty() || std::isdigit(static_cast<unsigned char>(value.front())) != 0 || !std::ranges::all_of(value, identifier_char)) {
        reporter.error(*at, "L0080", std::string("'") + key + "' must be a name (letters, digits and '_', not starting with a digit), not '" + value + "'");
        value.clear();
    }
}

bool bool_field(Reporter& reporter, const toml::Value& table, const char* key, const char* where, bool& out);
void read_option_values(Reporter& reporter, const toml::Value& table, const std::string& where, const char* code,
                        std::vector<std::pair<std::string, OptionValue>>& out);
bool string_list(Reporter& reporter, const toml::Value& table, const char* key, const std::string& where, std::vector<std::string>& out);

/// `export` names files of the lib folder by path, without `.fo` (`solid`, `geo/circle`), or every file directly in a folder
/// (`geo/*`, or `*` for the lib folder itself). Each entry must name something that is there.
void check_exports(Reporter& reporter, const toml::Value& table, Manifest& manifest) {
    const toml::Value* at = table.find("export");
    if (at == nullptr || !at->is_array()) return;
    std::error_code ec;
    const fs::path lib = fs::is_directory(manifest.m_dir / manifest.m_lib, ec) ? manifest.m_dir / manifest.m_lib : manifest.m_dir;
    std::vector<std::string> kept;
    for (const auto& [entry, item] : std::views::zip(manifest.m_export, at->m_items)) {
        const bool folder = entry == "*" || entry.ends_with("/*");
        const std::string path = entry == "*" ? std::string() : folder ? entry.substr(0, entry.size() - 2) : entry;
        bool ok = !entry.empty() && !entry.starts_with('/') && !entry.ends_with('/') && entry.find_first_of("\\:") == std::string::npos &&
                  entry.find("//") == std::string::npos && !entry.ends_with(".fo");
        for (const auto part : std::views::split(std::string_view(path), '/')) {
            const std::string_view name(part.begin(), part.end());
            if (name == "." || name == ".." || name.find('*') != std::string_view::npos) ok = false;
        }
        if (!ok) {
            reporter.error(item, "L0081", "'package.export' names lib files by path without '.fo' ('solid', 'geo/circle') or a folder's files ('geo/*'), not '" +
                                 entry + "'");
            continue;
        }
        if (folder ? !fs::is_directory(lib / path, ec) : !fs::is_regular_file(lib / (path + ".fo"), ec)) {
            reporter.error(item, "L0081", "'package.export' names " + std::string(folder ? "the folder '" : "the file '") + (folder ? path : path + ".fo") +
                                 "', which is not in '" + lib.filename().string() + "/'");
            continue;
        }
        kept.push_back(entry);
    }
    manifest.m_export = std::move(kept);
}

/// `MIT`, `Apache-2.0 OR MIT`, `(MIT OR Apache-2.0) AND BSD-3-Clause`, `GPL-2.0-or-later WITH Classpath-exception-2.0`,
/// `LicenseRef-company`: SPDX identifiers joined by AND / OR / WITH, with parentheses. The shape is checked, not the list of names.
bool is_spdx_expression(std::string_view text) {
    int depth = 0;
    bool want_id = true;   // an identifier (or '(') comes next, else an operator (or ')')
    size_t at = 0;
    while (at < text.size()) {
        if (text[at] == ' ') { ++at; continue; }
        if (text[at] == '(') {
            if (!want_id) return false;
            ++depth;
            ++at;
            continue;
        }
        if (text[at] == ')') {
            if (want_id || depth == 0) return false;
            --depth;
            ++at;
            continue;
        }
        size_t end = at;
        while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '-' || text[end] == '.' || text[end] == '+')) ++end;
        if (end == at) return false;
        const std::string_view word = text.substr(at, end - at);
        const bool op = word == "AND" || word == "OR" || word == "WITH";
        if (op == want_id) return false;
        want_id = op;
        at = end;
    }
    return !want_id && depth == 0;
}

void read_metadata(Reporter& reporter, const toml::Value& package, Manifest& manifest) {
    PackageMetadata& meta = manifest.m_metadata;
    string_field(reporter, package, "description", "package.description", meta.m_description);
    string_list(reporter, package, "authors", "package", meta.m_authors);
    if (string_field(reporter, package, "license", "package.license", meta.m_license) && !meta.m_license.empty() &&
        !is_spdx_expression(meta.m_license)) {
        reporter.error(*package.find("license"), "L0106", "'package.license' must be an SPDX expression such as \"MIT\" or \"MIT OR Apache-2.0\", not '" +
                                                          meta.m_license + "'");
    }
    for (const auto& [key, out] : {std::pair<const char*, std::string*>{"repository", &meta.m_repository}, {"homepage", &meta.m_homepage},
                                   {"documentation", &meta.m_documentation}}) {
        const std::string where = std::string("package.") + key;
        if (string_field(reporter, package, key, where.c_str(), *out) && !out->empty() && !out->starts_with("https://") && !out->starts_with("http://")) {
            reporter.error(*package.find(key), "L0106", "'" + where + "' must be a web address (https://...), not '" + *out + "'");
        }
    }
    if (string_field(reporter, package, "readme", "package.readme", meta.m_readme) && !meta.m_readme.empty()) {
        std::error_code ignored;
        if (!std::filesystem::is_regular_file(manifest.m_dir / meta.m_readme, ignored)) {
            reporter.warning(*package.find("readme"), "'package.readme' names '" + meta.m_readme + "', which is not a file of the package");
        }
    }
    if (string_list(reporter, package, "keywords", "package", meta.m_keywords)) {
        if (meta.m_keywords.size() > 5) {
            reporter.error(*package.find("keywords"), "L0106", "'package.keywords' holds at most 5 words, not " + std::to_string(meta.m_keywords.size()));
        }
        for (const std::string& word : meta.m_keywords) {
            const bool ok = !word.empty() && word.size() <= 20 && std::isalpha(static_cast<unsigned char>(word.front())) &&
                            std::ranges::all_of(word, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; });
            if (!ok) {
                reporter.error(*package.find("keywords"), "L0106", "the keyword '" + word +
                                                                   "' must be one word of at most 20 letters, digits, '-' or '_', starting with a letter");
            }
        }
    }
    string_list(reporter, package, "categories", "package", meta.m_categories);
    string_list(reporter, package, "include", "package", meta.m_include);
    string_list(reporter, package, "exclude", "package", meta.m_exclude);
}

void read_package(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* package = root.find("package");
    if (package == nullptr) return;
    if (!package->is_table()) {
        reporter.error(*package, "L0082", std::string("'package' must be a table, not ") + toml::Value::describe(package->m_kind));
        return;
    }
    string_field(reporter, *package, "name", "package.name", manifest.m_name);
    string_field(reporter, *package, "version", "package.version", manifest.m_version);
    // `fool = ">=0.3"`: read first, checked by the resolver (Resolver::run for the projects, make_candidate for packages)
    if (const toml::Value* fool = package->find("fool"); fool != nullptr &&
        string_field(reporter, *package, "fool", "package.fool", manifest.m_fool)) {
        VersionReq requirement;
        std::string error;
        if (!parse_requirement(manifest.m_fool, requirement, error)) {
            reporter.error(*fool, "L0105", "'package.fool' is the foolc versions the package needs, such as \">=0.3\": " + error);
            manifest.m_fool.clear();
        }
        manifest.m_fool_line = fool->m_line;
        manifest.m_fool_column = fool->m_column;
        manifest.m_fool_origin = fool->m_origin;
    }
    read_metadata(reporter, *package, manifest);
    string_field(reporter, *package, "src", "package.src", manifest.m_src);
    string_field(reporter, *package, "lib", "package.lib", manifest.m_lib);
    string_field(reporter, *package, "prefix", "package.prefix", manifest.m_prefix);
    bool_field(reporter, *package, "prelude", "package.prelude", manifest.m_prelude);
    check_prefix(reporter, *package, "package.prefix", manifest.m_prefix);
    check_folder_name(reporter, *package, "src", manifest.m_src, "src");
    check_folder_name(reporter, *package, "lib", manifest.m_lib, "lib");
    string_field(reporter, *package, "main_file", "package.main_file", manifest.m_main_file);
    string_field(reporter, *package, "lib_file", "package.lib_file", manifest.m_lib_file);
    check_entry_file(reporter, *package, "main_file", manifest.m_main_file, "main.fo");
    check_entry_file(reporter, *package, "lib_file", manifest.m_lib_file, "lib.fo");
    if (const toml::Value* exports = package->find("export"); exports != nullptr) {
        manifest.m_export.clear();   // overwrite.toml replaces the list, it does not add to it
        if (!exports->is_array()) {
            reporter.error(*exports, "L0082", std::string("'package.export' must be an array of paths, such as [\"solid\", \"geo/*\"], not ") + toml::Value::describe(exports->m_kind));
        } else if (string_list(reporter, *package, "export", "package", manifest.m_export) &&
                   manifest.m_export.size() == exports->m_items.size()) {
            check_exports(reporter, *package, manifest);
        } else {
            manifest.m_export.clear();
        }
    }
    // `retract = ["1.4.0", ">=1.5.0, <1.5.3"]`: versions this package takes back (PK9; newest version decides)
    if (const toml::Value* retract = package->find("retract"); retract != nullptr) {
        manifest.m_retractions.clear();   // overwrite.toml replaces the list, it does not add to it
        if (!retract->is_array()) {
            reporter.error(*retract, "L0108", std::string("'package.retract' must be an array of version requirements, such as [\"1.4.0\", \">=1.5.0, <1.5.3\"], not ") + toml::Value::describe(retract->m_kind));
        } else {
            for (const toml::Value& item : retract->m_items) {
                if (!item.is_string()) {
                    reporter.error(item, "L0108", std::string("an entry of 'package.retract' must be a version requirement string, not ") + toml::Value::describe(item.m_kind));
                    continue;
                }
                if (item.m_string.empty()) {
                    reporter.error(item, "L0108", "an entry of 'package.retract' cannot be empty (write a version or range such as \"1.4.0\" or \">=1.5.0, <1.5.3\")");
                    continue;
                }
                Retraction entry;
                entry.m_spec = item.m_string;
                std::string error;
                if (!parse_requirement(entry.m_spec, entry.m_req, error)) {
                    reporter.error(item, "L0108", "invalid requirement '" + entry.m_spec + "' in 'package.retract': " + error);
                    continue;
                }
                entry.m_file = reporter.file(item.m_origin);
                entry.m_line = item.m_line;
                entry.m_column = item.m_column;
                manifest.m_retractions.push_back(std::move(entry));
            }
        }
    }
    warn_unknown_keys(reporter, *package, {"name", "version", "fool", "retract", "src", "lib", "prefix", "prelude", "main_file", "lib_file", "export",
                                           "description", "authors", "license", "repository", "homepage", "documentation", "readme",
                                           "keywords", "categories", "include", "exclude"}, "[package]");
}

void read_packages(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* packages = root.find("packages");
    if (packages == nullptr) return;
    if (!packages->is_table()) {
        reporter.error(*packages, "L0083", std::string("'packages' must be a table, not ") + toml::Value::describe(packages->m_kind));
        return;
    }
    string_field(reporter, *packages, "dir", "packages.dir", manifest.m_packages);
    check_folder_name(reporter, *packages, "dir", manifest.m_packages, "packages");

    auto add = [&](const toml::Value& entry) {
        if (!entry.is_string()) {
            reporter.error(entry, "L0083", std::string("a package collection must be a path string, not ") + toml::Value::describe(entry.m_kind));
            return;
        }
        fs::path folder;
        if (resolve_path(reporter, entry, manifest.m_dir, folder)) manifest.m_collections.push_back(std::move(folder));
    };
    if (const toml::Value* one = packages->find("collection")) add(*one);
    if (const toml::Value* many = packages->find("collections")) {
        if (!many->is_array()) {
            reporter.error(*many, "L0083", std::string("'packages.collections' must be an array of paths, not ") + toml::Value::describe(many->m_kind));
        } else {
            for (const toml::Value& entry : many->m_items) add(entry);
        }
    }
    if (const toml::Value* install = packages->find("install")) {
        if (!install->is_string()) {
            reporter.error(*install, "L0083", std::string("'packages.install' must be \"collection\" or \"local\", not ") + toml::Value::describe(install->m_kind));
        } else if (install->m_string == "local") {
            manifest.m_install_local = true;
        } else if (install->m_string == "collection") {
            manifest.m_install_local = false;
        } else {
            reporter.error(*install, "L0083", "'packages.install' must be \"collection\" or \"local\", not '" + install->m_string + "'");
        }
    }
    warn_unknown_keys(reporter, *packages, {"dir", "collection", "collections", "install"}, "[packages]");
}

/// The systems an `os = [...]` list or a `[link.<os>]` table may name.
constexpr std::initializer_list<const char*> kOperatingSystems = {"linux", "macos", "windows", "freebsd"};

void read_dependencies(Reporter& reporter, const toml::Value& root, Manifest& manifest, const char* table, DependencyKind kind) {
    const toml::Value* dependencies = root.find(table);
    if (dependencies == nullptr) return;
    if (!dependencies->is_table()) {
        reporter.error(*dependencies, "L0084", std::string("'") + table + "' must be a table, not " + toml::Value::describe(dependencies->m_kind));
        return;
    }
    for (size_t i = 0; i < dependencies->m_keys.size(); ++i) {
        const toml::Value& entry = dependencies->m_items[i];
        Dependency dependency;
        dependency.m_name = dependencies->m_keys[i];
        dependency.m_kind = kind;
        dependency.m_file = reporter.file(entry.m_origin);
        dependency.m_line = entry.m_line;
        dependency.m_column = entry.m_column;
        const toml::Value* version_at = &entry;
        if (entry.is_string()) {
            dependency.m_version = entry.m_string;
        } else if (entry.is_table()) {
            const std::string where = "dependency '" + dependency.m_name + "'";
            string_field(reporter, entry, "version", "version", dependency.m_version);
            if (const toml::Value* version = entry.find("version")) version_at = version;
            string_field(reporter, entry, "git", "git", dependency.m_git);
            string_field(reporter, entry, "rev", "rev", dependency.m_rev);
            string_field(reporter, entry, "tag", "tag", dependency.m_tag);
            string_field(reporter, entry, "branch", "branch", dependency.m_branch);
            string_field(reporter, entry, "prefix", "prefix", dependency.m_prefix);
            check_prefix(reporter, entry, "prefix", dependency.m_prefix);
            string_list(reporter, entry, "features", where, dependency.m_features);
            read_option_values(reporter, entry, where, "L0103", dependency.m_options);
            bool_field(reporter, entry, "optional", "optional", dependency.m_optional);
            bool_field(reporter, entry, "default_features", "default_features", dependency.m_default_features);
            string_list(reporter, entry, "os", where, dependency.m_os);
            string_list(reporter, entry, "arch", where, dependency.m_arch);
            for (const std::string& os : dependency.m_os) {
                if (!std::ranges::any_of(kOperatingSystems, [&](const char* system) { return os == system; })) {
                    reporter.error(*entry.find("os"), "L0084", where + ": unknown system '" + os + "' in 'os' (the systems are linux, macos, windows and freebsd)");
                }
            }
            for (const std::string& arch : dependency.m_arch) {
                if (arch != "x86_64" && arch != "aarch64") {
                    reporter.error(*entry.find("arch"), "L0084", where + ": unknown processor '" + arch + "' in 'arch' (the processors are x86_64 and aarch64)");
                }
            }
            if (const toml::Value* path = entry.find("path")) {
                if (!path->is_string()) {
                    reporter.error(*path, "L0084", std::string("'path' must be a string, not ") + toml::Value::describe(path->m_kind));
                } else {
                    resolve_path(reporter, *path, manifest.m_dir, dependency.m_path);
                    dependency.m_path_from_overwrite = path->m_origin == 1;
                }
            }
            // These reach the `git` command line and folder names, also from the fool.toml of a fetched package.
            if (!dependency.m_git.empty()) {
                const auto is_name_char = [](unsigned char c) { return std::isalnum(c) != 0 || c == '_' || c == '-'; };
                if (dependency.m_name.empty() || dependency.m_name.front() == '-' || !std::ranges::all_of(dependency.m_name, is_name_char)) {
                    reporter.error(entry, "L0084", where + ": the name of a git dependency may hold only letters, digits, '_' and '-'");
                }
                for (const std::string* text : {&dependency.m_git, &dependency.m_tag, &dependency.m_branch}) {
                    if (text->starts_with("-")) reporter.error(entry, "L0084", where + ": '" + *text + "' may not start with '-'");
                }
            }
            if (!dependency.m_rev.empty() &&
                (dependency.m_rev.size() < 4 || dependency.m_rev.size() > 64 ||
                 !std::ranges::all_of(dependency.m_rev, [](unsigned char c) { return std::isxdigit(c) != 0; }))) {
                reporter.error(entry, "L0084", where + ": 'rev' must be a commit hash (4 to 64 hex digits)");
            }
            const int git_selectors = (!dependency.m_rev.empty() ? 1 : 0) + (!dependency.m_tag.empty() ? 1 : 0) + (!dependency.m_branch.empty() ? 1 : 0);
            if (git_selectors > 0 && dependency.m_git.empty()) {
                reporter.error(entry, "L0084", where + ": 'tag', 'branch' and 'rev' require 'git'");
            } else if (git_selectors > 1) {
                reporter.error(entry, "L0084", where + ": specify at most one of 'tag', 'branch' or 'rev'");
            }
            if (!dependency.m_git.empty() && !dependency.m_path.empty() && !dependency.m_path_from_overwrite) {
                reporter.error(entry, "L0084", where + ": cannot specify both 'git' and 'path'");
            }
            warn_unknown_keys(reporter, entry, {"version", "path", "git", "branch", "tag", "rev", "prefix", "features", "options", "optional",
                                                "default_features", "os", "arch"}, where);
        } else {
            reporter.error(entry, "L0084", "dependency '" + dependency.m_name + "' must be a version string or a table, not " +
                                  toml::Value::describe(entry.m_kind));
            continue;
        }
        std::string error;
        if (!parse_requirement(dependency.m_version, dependency.m_requirement, error)) {
            reporter.error(*version_at, "L0084", "dependency '" + dependency.m_name + "': " + error);
            dependency.m_requirement = VersionReq{};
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
        reporter.error(*value, "L0085", "'" + where + "." + key + "' must be an array of strings, not " + toml::Value::describe(value->m_kind));
        return false;
    }
    bool ok = true;
    for (const toml::Value& item : value->m_items) {
        if (!item.is_string()) {
            reporter.error(item, "L0085", "'" + where + "." + key + "' holds strings only, not " + toml::Value::describe(item.m_kind));
            ok = false;
            continue;
        }
        out.push_back(item.m_string);
    }
    return ok;
}


/// `table[key]` as a boolean; a missing key leaves `out` alone, another kind is an error.
bool bool_field(Reporter& reporter, const toml::Value& table, const char* key, const char* where, bool& out) {
    const toml::Value* value = table.find(key);
    if (value == nullptr) return true;
    if (value->m_kind != toml::Kind::Boolean) {
        reporter.error(*value, "L0086", std::string("'") + where + "' must be true or false, not " + toml::Value::describe(value->m_kind));
        return false;
    }
    out = value->m_boolean;
    return true;
}

/// Whether a step limited to `systems` (empty: every system) runs everywhere a step limited to `needed` runs.
bool runs_wherever(const std::vector<std::string>& systems, const std::vector<std::string>& needed) {
    if (systems.empty()) return true;
    if (needed.empty()) return false;
    return std::ranges::all_of(needed, [&](const std::string& system) { return std::ranges::contains(systems, system); });
}

std::string describe_systems(const std::vector<std::string>& systems) {
    if (systems.empty()) return "every system";
    std::string text;
    for (const std::string& system : systems) text += (text.empty() ? "" : ", ") + system;
    return text;
}

/// The `after` lists of a project's steps: every name is a step of the project that runs on every system the waiting step runs on,
/// and no step waits for itself through others. `items[i]` is where step `i` was written.
void check_step_order(Reporter& reporter, const std::vector<BuildStep>& steps, const std::vector<const toml::Value*>& items) {
    std::vector<std::vector<size_t>> before(steps.size());   // before[i]: the steps i waits for
    for (size_t i = 0; i < steps.size(); ++i) {
        for (const std::string& name : steps[i].m_after) {
            const auto found = std::ranges::find(steps, name, &BuildStep::m_name);
            if (found == steps.end()) {
                std::string known;
                for (const BuildStep& step : steps) known += (known.empty() ? "" : ", ") + step.m_name;
                reporter.error(*items[i], "L0087", "build step '" + steps[i].m_name + "' runs after '" + name + "', which is not a step of this project (steps: " + known + ")");
                continue;
            }
            const size_t j = static_cast<size_t>(found - steps.begin());
            if (!runs_wherever(found->m_os, steps[i].m_os)) {
                reporter.error(*items[i], "L0087", "build step '" + steps[i].m_name + "' runs after '" + name + "', but '" + name + "' runs only on " +
                                              describe_systems(found->m_os) + " and '" + steps[i].m_name + "' on " + describe_systems(steps[i].m_os) +
                                              " (give '" + steps[i].m_name + "' an 'os' that '" + name + "' also has)");
                continue;
            }
            if (!std::ranges::contains(before[i], j)) before[i].push_back(j);
        }
    }
    // Depth-first search; a step met again while it is on the path closes a cycle, which is reported once, from its first step.
    enum class Mark : uint8_t { Unseen, OnPath, Done };
    std::vector<Mark> marks(steps.size(), Mark::Unseen);
    std::vector<size_t> path;
    auto visit = [&](auto&& self, size_t i) -> bool {
        marks[i] = Mark::OnPath;
        path.push_back(i);
        for (const size_t j : before[i]) {
            if (marks[j] == Mark::OnPath) {
                const auto start = std::ranges::find(path, j);
                std::string cycle;
                for (auto it = start; it != path.end(); ++it) cycle += steps[*it].m_name + " -> ";
                cycle += steps[j].m_name;
                reporter.error(*items[j], "L0087", "build steps wait for each other in a cycle (each runs after the next): " + cycle);
                return false;
            }
            if (marks[j] == Mark::Unseen && !self(self, j)) return false;
        }
        path.pop_back();
        marks[i] = Mark::Done;
        return true;
    };
    for (size_t i = 0; i < steps.size(); ++i) {
        if (marks[i] == Mark::Unseen && !visit(visit, i)) return;   // one cycle is enough to report
    }
}

void read_link_table(Reporter& reporter, const toml::Value& table, const std::string& where, LinkConfig& link, bool allow_systems) {
    string_list(reporter, table, "libs", where, link.m_libs);
    string_list(reporter, table, "search", where, link.m_search);
    string_list(reporter, table, "objects", where, link.m_objects);
    string_list(reporter, table, "c_sources", where, link.m_c_sources);
    string_list(reporter, table, "include", where, link.m_include);
    string_list(reporter, table, "args", where, link.m_args);
    const std::string linker_where = where.substr(1, where.size() - 2) + ".linker";
    if (string_field(reporter, table, "linker", linker_where.c_str(), link.m_linker) && !link.m_linker.empty() && link.m_linker != "lld" &&
        link.m_linker != "system") {
        reporter.error(*table.find("linker"), "L0088", "'" + linker_where + "' must be \"lld\" (the default, used when it is found) or \"system\" (the platform's linker)");
        link.m_linker.clear();
    }
    if (!allow_systems) {
        warn_unknown_keys(reporter, table, {"libs", "search", "objects", "c_sources", "include", "args", "linker"}, where);
    }
}

/// A `[link]` table (`name` is how it is written, `link` or `features.tls.link`) and its system tables.
void read_link_tables(Reporter& reporter, const toml::Value& link, const std::string& name, LinkConfig& common,
                      std::vector<std::pair<std::string, LinkConfig>>& by_os) {
    if (!link.is_table()) {
        reporter.error(link, "L0089", "'" + name + "' must be a table, not " + toml::Value::describe(link.m_kind));
        return;
    }
    read_link_table(reporter, link, "[" + name + "]", common, true);
    for (const auto& [key, item] : std::views::zip(link.m_keys, link.m_items)) {
        if (key == "libs" || key == "search" || key == "objects" || key == "c_sources" || key == "include" || key == "args" || key == "linker") continue;
        if (!item.is_table() || !std::ranges::any_of(kOperatingSystems, [&](const char* system) { return key == system; })) {
            reporter.warning(item, "unknown key '" + key + "' in [" + name + "] (ignored; a system table is [" + name + ".linux], [" + name +
                                   ".macos], [" + name + ".windows] or [" + name + ".freebsd])");
            continue;
        }
        LinkConfig config;
        read_link_table(reporter, item, "[" + name + "." + key + "]", config, false);
        by_os.emplace_back(key, std::move(config));
    }
}

void read_link(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    if (const toml::Value* link = root.find("link")) read_link_tables(reporter, *link, "link", manifest.m_link, manifest.m_link_by_os);
}

/// A TOML scalar as an option value; nullopt (reported) for a float, an array or a table.
std::optional<OptionValue> option_value(Reporter& reporter, const toml::Value& value, const std::string& where, const char* code) {
    OptionValue out;
    switch (value.m_kind) {
        case toml::Kind::Boolean: out.m_kind = OptionValue::Kind::Bool; out.m_bool = value.m_boolean; return out;
        case toml::Kind::Integer: out.m_kind = OptionValue::Kind::Int; out.m_int = value.m_integer; return out;
        case toml::Kind::String: out.m_kind = OptionValue::Kind::Text; out.m_text = value.m_string; return out;
        default:
            reporter.error(value, code, where + " must be a bool, an integer or a string, not " + toml::Value::describe(value.m_kind));
            return std::nullopt;
    }
}

/// `options = { name = value, ... }` of a dependency or a profile.
void read_option_values(Reporter& reporter, const toml::Value& table, const std::string& where, const char* code,
                        std::vector<std::pair<std::string, OptionValue>>& out) {
    const toml::Value* options = table.find("options");
    if (options == nullptr) return;
    if (!options->is_table()) {
        reporter.error(*options, code, where + ".options must be a table ({ log_level = 2 }), not " + toml::Value::describe(options->m_kind));
        return;
    }
    for (const auto& [name, value] : std::views::zip(options->m_keys, options->m_items)) {
        if (auto parsed = option_value(reporter, value, where + ".options." + name, code)) out.emplace_back(name, std::move(*parsed));
    }
}

/// `[options.<name>]`: settings of the package that its code reads at compile time.
void read_options(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* options = root.find("options");
    if (options == nullptr) return;
    if (!options->is_table()) {
        reporter.error(*options, "L0103", std::string("'options' must be a table of options ([options.<name>]), not ") + toml::Value::describe(options->m_kind));
        return;
    }
    const auto name_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    for (const auto& [name, item] : std::views::zip(options->m_keys, options->m_items)) {
        const std::string where = "[options." + name + "]";
        if (!item.is_table()) {
            reporter.error(item, "L0103", "option '" + name + "' must be a table with a 'default', not " + toml::Value::describe(item.m_kind));
            continue;
        }
        if (name.empty() || !std::ranges::all_of(name, name_char) || std::isdigit(static_cast<unsigned char>(name.front())) != 0) {
            reporter.error(item, "L0103", "an option is named like a variable (letters, digits and '_'), not '" + name + "'");
            continue;
        }
        OptionDecl option;
        option.m_name = name;
        string_field(reporter, item, "description", (where + ".description").c_str(), option.m_description);
        const toml::Value* fallback = item.find("default");
        if (fallback == nullptr) {
            reporter.error(item, "L0103", "option '" + name + "' needs a 'default' (a bool, an integer or a string)");
            continue;
        }
        const std::optional<OptionValue> value = option_value(reporter, *fallback, where + ".default", "L0103");
        if (!value) continue;
        option.m_default = *value;
        if (const toml::Value* values = item.find("values")) {
            if (!values->is_array()) {
                reporter.error(*values, "L0103", where + ".values must be an array of the allowed values");
            } else {
                for (const toml::Value& allowed : values->m_items) {
                    const std::optional<OptionValue> one = option_value(reporter, allowed, where + ".values", "L0103");
                    if (!one) continue;
                    if (one->m_kind != option.m_default.m_kind) {
                        reporter.error(allowed, "L0103", where + ".values: " + one->shown() + " is not " + OptionValue::kind_name(option.m_default.m_kind) + " like the default");
                        continue;
                    }
                    option.m_values.push_back(*one);
                }
                if (const std::string problem = option.problem(option.m_default); !problem.empty()) reporter.error(*fallback, "L0103", "the default: " + problem);
            }
        }
        warn_unknown_keys(reporter, item, {"description", "default", "values"}, where);
        manifest.m_options.push_back(std::move(option));
    }
}

/// `[info]`: bool, integer or string facts a package publishes to its dependents.
void read_info(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* info = root.find("info");
    if (info == nullptr) return;
    if (!info->is_table()) {
        reporter.error(*info, "L0104", std::string("'info' must be a table of facts ([info]), not ") + toml::Value::describe(info->m_kind));
        return;
    }
    const auto name_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    for (const auto& [name, item] : std::views::zip(info->m_keys, info->m_items)) {
        if (name.empty() || !std::ranges::all_of(name, name_char) || std::isdigit(static_cast<unsigned char>(name.front())) != 0) {
            reporter.error(item, "L0104", "an [info] key is named like a variable (letters, digits and '_'), not '" + name + "'");
            continue;
        }
        if (auto value = option_value(reporter, item, "[info]." + name, "L0104")) {
            manifest.m_info.emplace_back(name, std::move(*value));
        }
    }
}

/// `[profiles.<name>]`: how builds are made (see Profile).
void read_profiles(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* profiles = root.find("profiles");
    if (profiles == nullptr) return;
    if (!profiles->is_table()) {
        reporter.error(*profiles, "L0102", std::string("'profiles' must be a table of profiles ([profiles.<name>]), not ") + toml::Value::describe(profiles->m_kind));
        return;
    }
    const auto name_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-'; };
    for (const auto& [name, item] : std::views::zip(profiles->m_keys, profiles->m_items)) {
        const std::string where = "[profiles." + name + "]";
        if (!item.is_table()) {
            reporter.error(item, "L0102", "profile '" + name + "' must be a table, not " + toml::Value::describe(item.m_kind));
            continue;
        }
        if (name.empty() || !std::ranges::all_of(name, name_char)) {
            reporter.error(item, "L0102", "a profile is named with letters, digits, '_' and '-' (it names a folder), not '" + name + "'");
            continue;
        }
        Profile profile;
        profile.m_name = name;
        string_field(reporter, item, "inherits", (where + ".inherits").c_str(), profile.m_inherits);
        bool flag = false;
        if (item.find("release") != nullptr && bool_field(reporter, item, "release", (where + ".release").c_str(), flag)) profile.m_release = flag;
        if (item.find("debug_info") != nullptr && bool_field(reporter, item, "debug_info", (where + ".debug_info").c_str(), flag)) profile.m_debug_info = flag;
        if (item.find("lto") != nullptr && bool_field(reporter, item, "lto", (where + ".lto").c_str(), flag)) profile.m_lto = flag;
        string_field(reporter, item, "target", (where + ".target").c_str(), profile.m_target);
        read_option_values(reporter, item, where, "L0102", profile.m_options);
        string_list(reporter, item, "features", where, profile.m_features);
        warn_unknown_keys(reporter, item, {"inherits", "release", "debug_info", "lto", "target", "options", "features"}, where);
        manifest.m_profiles.push_back(std::move(profile));
    }
    for (const Profile& profile : manifest.m_profiles) {   // `inherits` names a profile, and never comes back to where it started
        std::string next = profile.m_inherits;
        std::vector<std::string> chain{profile.m_name};
        while (!next.empty()) {
            if (std::ranges::contains(chain, next)) {
                std::string shown;
                for (const std::string& step : chain) shown += step + " -> ";
                reporter.error(*profiles->find(profile.m_name), "L0102", "profiles inherit from each other in a cycle: " + shown + next);
                break;
            }
            chain.push_back(next);
            const auto it = std::ranges::find(manifest.m_profiles, next, &Profile::m_name);
            if (it == manifest.m_profiles.end()) {
                if (next != "debug" && next != "release") {
                    reporter.error(*profiles->find(profile.m_name), "L0102", "profile '" + profile.m_name + "' inherits '" + next +
                                                                              "', which is not a profile (debug, release, or one [profiles] declares)");
                }
                break;
            }
            next = it->m_inherits;
        }
    }
}

/// `[features.<name>]`: optional parts of the package. Checked against the rest of the file: what `requires` and a step's
/// `feature` name must be declared here.
void read_features(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* features = root.find("features");
    if (features == nullptr) return;
    if (!features->is_table()) {
        reporter.error(*features, "L0082", std::string("'features' must be a table of features ([features.<name>]), not ") + toml::Value::describe(features->m_kind));
        return;
    }
    const auto identifier_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-'; };
    for (const auto& [name, item] : std::views::zip(features->m_keys, features->m_items)) {
        const std::string where = "[features." + name + "]";
        if (name == "default") {   // `[features] default = ["tls"]`: the features on unless a dependant says `default_features = false`
            if (item.is_table()) reporter.error(item, "L0082", "'features.default' is the list of features on by default (default = [\"tls\"]), not a feature");
            else string_list(reporter, *features, "default", "features", manifest.m_default_features);
            continue;
        }
        if (!item.is_table()) {
            reporter.error(item, "L0082", "feature '" + name + "' must be a table, not " + toml::Value::describe(item.m_kind));
            continue;
        }
        if (name.empty() || !std::ranges::all_of(name, identifier_char)) {
            reporter.error(item, "L0080", "'features." + name + "' must be a name (letters, digits, '_' and '-'), not '" + name + "'");
            continue;
        }
        Feature feature;
        feature.m_name = name;
        string_field(reporter, item, "description", (where + ".description").c_str(), feature.m_description);
        string_list(reporter, item, "requires", where, feature.m_requires);
        string_list(reporter, item, "export", where, feature.m_export);
        if (const toml::Value* link = item.find("link")) read_link_tables(reporter, *link, "features." + name + ".link", feature.m_link, feature.m_link_by_os);
        warn_unknown_keys(reporter, item, {"description", "requires", "export", "link"}, where);
        manifest.m_features.push_back(std::move(feature));
    }
    for (const std::string& name : manifest.m_default_features) {
        if (manifest.find_feature(name) == nullptr) {
            reporter.error(*features->find("default"), "L0082", "'features.default' names '" + name + "', which is not a feature of this package");
        }
    }
    for (const Feature& feature : manifest.m_features) {
        for (const std::string& required : feature.m_requires) {
            const toml::Value& at = *features->find(feature.m_name);
            const size_t slash = required.find('/');
            if (required.starts_with("dep:")) {   // turns on an optional dependency
                const Dependency* dep = manifest.find_dependency(required.substr(4));
                if (dep == nullptr || !dep->m_optional) {
                    reporter.error(at, "L0082", "feature '" + feature.m_name + "' requires '" + required + "', but '" + required.substr(4) +
                                                (dep == nullptr ? "' is not a dependency of this package" : "' is not optional (write optional = true on it)"));
                }
            } else if (slash != std::string::npos) {   // a dependency's feature (and the dependency, when it is optional)
                if (manifest.find_dependency(required.substr(0, slash)) == nullptr) {
                    reporter.error(at, "L0082", "feature '" + feature.m_name + "' requires '" + required + "', but '" + required.substr(0, slash) +
                                                "' is not a dependency of this package");
                }
            } else if (manifest.find_feature(required) == nullptr) {
                reporter.error(at, "L0082", "feature '" + feature.m_name + "' requires '" + required + "', which is not a feature of this package");
            }
        }
    }
}

/// `[checks]`: `spawn_borrow = "warn"`; the keys are the check names with `_` for `-`.
void read_checks(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* checks = root.find("checks");
    if (checks == nullptr) return;
    if (!checks->is_table()) {
        reporter.error(*checks, "L0090", std::string("'checks' must be a table, not ") + toml::Value::describe(checks->m_kind));
        return;
    }
    for (const auto& [key, item] : std::views::zip(checks->m_keys, checks->m_items)) {
        std::string name = key;
        std::ranges::replace(name, '_', '-');
        if (!CheckLevels::known(name)) {
            reporter.error(item, "L0090", "unknown check 'checks." + key + "' (the checks are spawn_borrow, sendable, shareable, await_lock and lambda_escape)");
            continue;
        }
        const std::optional<CheckLevel> level = item.m_kind == toml::Kind::String ? CheckLevels::parse(item.m_string) : std::nullopt;
        if (!level.has_value()) {
            reporter.error(item, "L0090", "'checks." + key + "' must be \"error\", \"warn\" or \"off\"");
            continue;
        }
        manifest.m_checks.set(std::move(name), *level);
    }
}

void read_build(Reporter& reporter, const toml::Value& root, Manifest& manifest) {
    const toml::Value* build = root.find("build");
    if (build == nullptr) return;
    if (!build->is_table()) {
        reporter.error(*build, "L0091", std::string("'build' must be a table, not ") + toml::Value::describe(build->m_kind));
        return;
    }
    string_field(reporter, *build, "out", "build.out", manifest.m_build_out);
    check_folder_name(reporter, *build, "out", manifest.m_build_out, "");
    bool_field(reporter, *build, "allow_steps", "build.allow_steps", manifest.m_allow_steps);
    string_list(reporter, *build, "allow_package_steps", "build", manifest.m_allow_package_steps);
    if (const toml::Value* jobs = build->find("jobs")) {
        if (jobs->m_kind != toml::Kind::Integer || jobs->m_integer < 1 || jobs->m_integer > 1024) {
            reporter.error(*jobs, "L0091", "'build.jobs' must be a whole number from 1 to 1024 (how many steps may run at the same time)");
        } else {
            manifest.m_jobs = static_cast<unsigned>(jobs->m_integer);
        }
    }
    string_list(reporter, *build, "path", "build", manifest.m_path);
    warn_unknown_keys(reporter, *build, {"out", "steps", "allow_steps", "allow_package_steps", "jobs", "path"}, "[build]");
    const toml::Value* steps = build->find("steps");
    if (steps == nullptr) return;
    if (!steps->is_table()) {
        reporter.error(*steps, "L0091", std::string("'build.steps' must be a table of steps ([build.steps.<name>]), not ") + toml::Value::describe(steps->m_kind));
        return;
    }
    std::vector<const toml::Value*> items;   // parallel to manifest.m_steps
    for (const auto& [name, item] : std::views::zip(steps->m_keys, steps->m_items)) {
        const std::string where = "[build.steps." + name + "]";
        if (!item.is_table()) {
            reporter.error(item, "L0091", "build step '" + name + "' must be a table, not " + toml::Value::describe(item.m_kind));
            continue;
        }
        BuildStep step;
        step.m_name = name;
        string_list(reporter, item, "run", where, step.m_run);
        string_field(reporter, item, "cwd", (where + ".cwd").c_str(), step.m_cwd);
        string_list(reporter, item, "os", where, step.m_os);
        string_list(reporter, item, "inputs", where, step.m_inputs);
        string_list(reporter, item, "outputs", where, step.m_outputs);
        string_list(reporter, item, "after", where, step.m_after);
        string_list(reporter, item, "path", where, step.m_path);
        string_field(reporter, item, "feature", (where + ".feature").c_str(), step.m_feature);
        step.m_has_after = item.find("after") != nullptr;
        if (const toml::Value* env = item.find("env")) {
            if (!env->is_table()) {
                reporter.error(*env, "L0091", "'" + where + ".env' must be a table of strings, not " + toml::Value::describe(env->m_kind));
            } else {
                for (const auto& [variable, value] : std::views::zip(env->m_keys, env->m_items)) {
                    if (!value.is_string()) {
                        reporter.error(value, "L0091", "environment variable '" + variable + "' must be a string, not " + toml::Value::describe(value.m_kind));
                        continue;
                    }
                    step.m_env.emplace_back(variable, value.m_string);
                }
            }
        }
        warn_unknown_keys(reporter, item, {"run", "cwd", "env", "os", "inputs", "outputs", "after", "path", "feature"}, where);
        if (step.m_run.empty()) {
            reporter.error(item, "L0091", "build step '" + name + "' has no 'run' (the program and its arguments, as an array)");
            continue;
        }
        for (const std::string& system : step.m_os) {
            if (!std::ranges::any_of(kOperatingSystems, [&](const char* known) { return system == known; })) {
                reporter.error(item, "L0091", "build step '" + name + "': unknown system '" + system + "' in 'os' (linux, macos, windows or freebsd)");
            }
        }
        manifest.m_steps.push_back(std::move(step));
        items.push_back(&item);
    }
    check_step_order(reporter, manifest.m_steps, items);
}

/// `kit = "1"` as the table it stands for, `kit = { version = "1" }`. The version keeps where the string was written; the
/// table takes the position of `where`, the table it is merged with, so a warning about that entry points at it.
void dependency_as_table(toml::Value& value, const toml::Value& where) {
    toml::Value table(toml::Kind::Table);
    table.m_line = where.m_line;
    table.m_column = where.m_column;
    table.m_origin = where.m_origin;
    table.m_keys.emplace_back("version");
    table.m_items.push_back(std::move(value));
    value = std::move(table);
}

/// Before `overwrite.toml` is laid over `fool.toml`: a dependency written as a version string in one file and as a table in
/// the other is read as `{ version = "..." }` in both, so the merge keeps what each says (`kit = "1"` and an override's
/// `kit = { path = ".." }` give a path that must still satisfy "1"; an override's `kit = "2"` keeps the other keys).
void align_dependency_forms(toml::Value& base, toml::Value& overlay) {
    const auto entry = [](toml::Value& table, std::string_view key) -> toml::Value* {
        if (!table.is_table()) return nullptr;
        const auto found = std::ranges::find(table.m_keys, key);
        return found == table.m_keys.end() ? nullptr : &table.m_items[static_cast<size_t>(found - table.m_keys.begin())];
    };
    for (const char* table : {"dependencies", "dev-dependencies", "build-dependencies"}) {
        toml::Value* const ours = entry(base, table);
        toml::Value* const theirs = entry(overlay, table);
        if (ours == nullptr || theirs == nullptr || !ours->is_table() || !theirs->is_table()) continue;
        for (size_t i = 0; i < theirs->m_keys.size(); ++i) {
            toml::Value* const mine = entry(*ours, theirs->m_keys[i]);
            if (mine == nullptr) continue;
            toml::Value& over = theirs->m_items[i];
            if (mine->is_string() && over.is_table()) dependency_as_table(*mine, over);
            else if (mine->is_table() && over.is_string()) dependency_as_table(over, *mine);
        }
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
            reporter.report(Severity::Error, origin, parsed.m_line, parsed.m_column, parsed.m_message, "L0098");
            continue;
        }
        parsed.m_root.set_origin(origin);
        if (origin == 1) align_dependency_forms(merged, parsed.m_root);
        toml::merge(merged, parsed.m_root);
    }

    read_package(reporter, merged, manifest);
    read_packages(reporter, merged, manifest);
    read_dependencies(reporter, merged, manifest, "dependencies", DependencyKind::Normal);
    read_dependencies(reporter, merged, manifest, "dev-dependencies", DependencyKind::Dev);
    read_dependencies(reporter, merged, manifest, "build-dependencies", DependencyKind::Build);
    read_build(reporter, merged, manifest);
    read_link(reporter, merged, manifest);
    read_features(reporter, merged, manifest);
    read_profiles(reporter, merged, manifest);
    read_options(reporter, merged, manifest);
    read_info(reporter, merged, manifest);
    read_checks(reporter, merged, manifest);
    if (const toml::Value* build = merged.find("build"); build != nullptr && build->is_table()) {
        const toml::Value* steps = build->find("steps");
        for (const BuildStep& step : manifest.m_steps) {
            if (step.m_feature.empty() || manifest.find_feature(step.m_feature) != nullptr || steps == nullptr) continue;
            const toml::Value* item = steps->find(step.m_name);
            reporter.error(item != nullptr && item->find("feature") != nullptr ? *item->find("feature") : *steps, "L0091",
                           "build step '" + step.m_name + "' belongs to the feature '" + step.m_feature + "', which [features] does not declare");
        }
    }
    for (const auto& [key, item] : std::views::zip(merged.m_keys, merged.m_items)) {
        if (key != "package" && key != "packages" && key != "dependencies" && key != "dev-dependencies" && key != "build-dependencies" && key != "build" && key != "link" && key != "checks" && key != "features" && key != "profiles" && key != "options" && key != "info") {
            reporter.warning(item, "unknown table '" + key + "' (ignored)");
        }
    }
    return manifest;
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
        result.m_error += "; install it with 'fool install' (source: '" + git_source + "'; foolc never downloads)";
    }
    return result;
}

std::string_view compiler_version() {
    return FOOL_COMPILER_VERSION;
}

bool run_manifest_selftest(std::ostream& out) {
    struct Case { const char* requirement; const char* actual; bool expected; };
    const Case cases[] = {
        {"", "1.2.3", true},      {"*", "0.0.1", true},     {"1", "1.2.3", true},    {"1.2", "1.2.9", true},
        {"1.2", "1.3.0", false},  {"2", "1.9.9", false},    {"1.2.3", "1.2", false}, {"^1", "1.4.0", true},
        {"=1.2.3", "1.2.3", true}, {"1", "10.0.0", false},  {"1.0", "1.00", false},
        {"^1.2.3", "1.9.0", true}, {"^1.2.3", "1.2.2", false}, {"^1.2.3", "2.0.0", false}, {"^0.3.1", "0.3.9", true},
        {"^0.3.1", "0.4.0", false}, {"^0.0.3", "0.0.3", true}, {"^0.0.3", "0.0.4", false}, {"~1.4.2", "1.4.9", true},
        {"~1.4.2", "1.5.0", false}, {"~1", "1.9.0", true},     {">=1.2, <2", "1.9.9", true}, {">=1.2, <2", "2.0.0", false},
        {">1.2", "1.2.0", false},  {"<=1.4", "1.4.0", true},  {"1.*", "1.7.1", true},  {"1.4.*", "1.5.0", false},
        {"=1.4", "1.4.1", false},  {"1.2", "1.2", true},      {"^x", "1.0.0", false},
        // pre-releases, build metadata and alternatives (PK8)
        {"1", "1.0.0-beta", false}, {"^1.0", "1.0.0-beta.3", false}, {"*", "1.0.0-rc.1", false},
        {"^1.0.0-beta", "1.0.0-beta.3", true}, {"^1.0.0-beta", "1.0.0-alpha", false}, {"^1.0.0-beta", "1.0.0", true},
        {"^1.0.0-beta", "1.0.1-beta", false}, {"^1.0.0-beta", "1.2.0", true}, {">=1.0.0-rc.1, <2", "1.0.0-rc.2", true},
        {"=1.0.0-rc.1", "1.0.0-rc.1", true}, {"1.0.0+git.1", "1.0.0+git.2", true}, {"^1.2", "1.4.0+build.7", true},
        {"^1.4 || ^2.0", "2.3.0", true}, {"^1.4 || ^2.0", "1.3.0", false}, {"1 || 2", "1.0.0", true}, {"1 ||", "1.0.0", false},
        {"^1.0.0-01", "1.0.0", false}, {"^1.0-beta", "1.0.0", false},
    };
    // SemVer's own example of precedence, lowest first; build metadata never counts
    const char* const ordered[] = {"1.0.0-alpha", "1.0.0-alpha.1", "1.0.0-alpha.beta", "1.0.0-beta", "1.0.0-beta.2", "1.0.0-beta.11",
                                   "1.0.0-rc.1", "1.0.0", "1.0.1-0", "1.0.1"};
    size_t order_failures = 0;
    for (size_t i = 0; i + 1 < sizeof(ordered) / sizeof(ordered[0]); ++i) {
        const std::optional<Version> lower = parse_version(ordered[i]);
        const std::optional<Version> higher = parse_version(ordered[i + 1]);
        if (lower && higher && *lower < *higher) continue;
        ++order_failures;
        out << "manifest selftest: '" << ordered[i] << "' should come before '" << ordered[i + 1] << "'\n";
    }
    if (parse_version("1.0.0+a") != parse_version("1.0.0+b") || parse_version("1.0.0+a")->to_string() != "1.0.0+a") {
        ++order_failures;
        out << "manifest selftest: build metadata should be kept and ignored when comparing\n";
    }
    size_t failures = 0;
    for (const Case& c : cases) {
        if (version_matches(c.requirement, c.actual) == c.expected) continue;
        ++failures;
        out << "manifest selftest: version_matches('" << c.requirement << "', '" << c.actual << "') should be "
            << (c.expected ? "true" : "false") << "\n";
    }
    const bool toml_ok = toml::run_selftest(out);
    bool os_ok = manifest_os("darwin") == "macos" && manifest_os("linux") == "linux" && manifest_os("windows") == "windows";
    if (os_ok) {
        Manifest probe;
        LinkConfig mac_link;
        mac_link.m_libs.push_back("Cocoa");
        probe.m_link_by_os.emplace_back("macos", mac_link);
        Feature tls;
        tls.m_name = "tls";
        LinkConfig tls_mac;
        tls_mac.m_libs.push_back("Security");
        tls.m_link_by_os.emplace_back("macos", tls_mac);
        probe.m_features.push_back(std::move(tls));
        const LinkConfig resolved = probe.link_for("darwin", {"tls"});
        os_ok = resolved.m_libs.size() == 2 && resolved.m_libs[0] == "Cocoa" && resolved.m_libs[1] == "Security";
        const LinkConfig linux_resolved = probe.link_for("linux", {"tls"});
        os_ok = os_ok && linux_resolved.m_libs.empty();
    }
    if (!os_ok) out << "manifest selftest: manifest_os / link_for('darwin') failed\n";
    if (failures == 0) out << "manifest selftest: ok (" << (sizeof(cases) / sizeof(cases[0])) << " version checks)\n";
    return failures == 0 && order_failures == 0 && os_ok && toml_ok;
}

}  // namespace fool
