//
// Created for dependency version resolution.
//

/**
 * @file Resolve.cpp
 * @brief The resolver (backtracking over installed candidates, then a greedy pass that explains a failure) and `fool.lock`.
 */

module;

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.resolve;

import fool.common;
import fool.diagnostics;
import fool.manifest;
import fool.toml;

namespace fool {

namespace fs = std::filesystem;

namespace {

constexpr const char* kLockFile = "fool.lock";
constexpr size_t kMaxSteps = 100000;

/// The same folder written differently (relative, absolute, with `..`) gets the same key.
std::string folder_key(const fs::path& dir) {
    std::error_code ec;
    fs::path absolute = fs::absolute(dir.empty() ? fs::path(".") : dir, ec).lexically_normal();
    if (absolute.filename().empty() && absolute.has_parent_path() && absolute != absolute.parent_path()) absolute = absolute.parent_path();
    return absolute.generic_string();
}

bool read_text(const fs::path& path, std::string& out) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

std::string trim_line(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    return text;
}

bool is_hex_commit(std::string_view text) {
    if (text.size() != 40 && text.size() != 64) return false;
    return std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

/// One `[package.<name>]` of `fool.lock`.
struct LockEntry {
    // 1. Member variables FIRST
    std::string m_version;
    std::string m_source;
    std::string m_path;
    std::string m_git;
    std::string m_commit;
    std::vector<std::string> m_dependencies;
};

/// A root's `fool.lock` as read.
struct LockFile {
    // 1. Member variables FIRST
    fs::path m_file;
    bool m_exists{false};
    std::string m_text;
    std::map<std::string, LockEntry> m_entries;
};

std::string toml_string(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

std::string toml_key(std::string_view key) {
    const bool bare = !key.empty() && std::ranges::all_of(key, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
    return bare ? std::string(key) : toml_string(key);
}

std::string render_lock(const std::map<std::string, LockEntry>& entries) {
    std::string out = "# fool.lock: the package versions foolc resolved for this project. Written by foolc; commit it with fool.toml.\n"
                      "lock-version = 1\n";
    for (const auto& [name, entry] : entries) {
        out += "\n[package." + toml_key(name) + "]\n";
        if (!entry.m_version.empty()) out += "version = " + toml_string(entry.m_version) + "\n";
        out += "source = " + toml_string(entry.m_source.empty() ? "installed" : entry.m_source) + "\n";
        if (!entry.m_path.empty()) out += "path = " + toml_string(entry.m_path) + "\n";
        if (!entry.m_git.empty()) out += "git = " + toml_string(entry.m_git) + "\n";
        if (!entry.m_commit.empty()) out += "commit = " + toml_string(entry.m_commit) + "\n";
        out += "dependencies = [";
        for (size_t i = 0; i < entry.m_dependencies.size(); ++i) out += (i == 0 ? "" : ", ") + toml_string(entry.m_dependencies[i]);
        out += "]\n";
    }
    return out;
}

void report_at(DiagnosticEngine& diag, Severity severity, const std::string& file, uint32_t line, uint32_t column, std::string message,
               std::string_view code = {}) {
    const std::string saved = diag.current_file();
    diag.set_current_file(file);
    const SourceLocation where(line, column, 0);
    diag.report(severity, SourceSpan(where, where), std::move(message), code);
    diag.set_current_file(saved);
}

LockFile read_lock(const Manifest& root, DiagnosticEngine& diag) {
    LockFile lock;
    lock.m_file = root.m_dir / kLockFile;
    if (!read_text(lock.m_file, lock.m_text)) return lock;
    lock.m_exists = true;
    const std::string file = lock.m_file.string();
    toml::ParseResult parsed = toml::parse(lock.m_text);
    if (!parsed.m_ok) {
        report_at(diag, Severity::Warning, file, parsed.m_line, parsed.m_column, parsed.m_message + " (fool.lock ignored)");
        return lock;
    }
    const toml::Value* packages = parsed.m_root.find("package");
    if (packages == nullptr || !packages->is_table()) return lock;
    for (size_t i = 0; i < packages->m_keys.size(); ++i) {
        const toml::Value& item = packages->m_items[i];
        if (!item.is_table()) continue;
        LockEntry entry;
        auto text = [&](const char* key, std::string& out) {
            if (const toml::Value* value = item.find(key); value != nullptr && value->is_string()) out = value->m_string;
        };
        text("version", entry.m_version);
        text("source", entry.m_source);
        text("path", entry.m_path);
        text("git", entry.m_git);
        text("commit", entry.m_commit);
        if (const toml::Value* deps = item.find("dependencies"); deps != nullptr && deps->is_array()) {
            for (const toml::Value& dep : deps->m_items) {
                if (dep.is_string()) entry.m_dependencies.push_back(dep.m_string);
            }
        }
        lock.m_entries.emplace(packages->m_keys[i], std::move(entry));
    }
    return lock;
}

/// One installed folder that could be a package.
struct Candidate {
    // 1. Member variables FIRST
    fs::path m_root;
    std::string m_key;
    std::optional<Version> m_version;
    const Manifest* m_manifest{nullptr};
    size_t m_order{0};                       ///< search order (ties between equal versions)
    bool m_override{false};
    const Dependency* m_path_dep{nullptr};   ///< the `path` dependency that names this folder, if any
};

/// Who states a requirement: a root project or a chosen package (an index into the choice stack).
struct Owner {
    // 1. Member variables FIRST
    bool m_root{true};
    size_t m_index{0};
};

struct Requirement {
    // 1. Member variables FIRST
    const Dependency* m_dep{nullptr};
    Owner m_owner;
};

struct Choice {
    // 1. Member variables FIRST
    std::string m_name;
    Candidate m_candidate;
};

class Resolver {
    // 1. Member variables FIRST
    const std::vector<const Manifest*>& m_roots;
    const std::function<const Manifest&(const fs::path&)>& m_manifest_of;
    const ResolveOptions& m_options;
    DiagnosticEngine& m_diag;
    std::vector<fs::path> m_global_folders;                  ///< the roots' `packages` folders and collections, in order
    std::map<std::string, const Dependency*> m_overrides;    ///< name -> the root `overwrite.toml` path that replaces it
    std::map<std::string, std::string> m_locked;             ///< name -> version recorded in a root's fool.lock
    std::vector<LockFile> m_locks;                           ///< one per root
    std::map<std::string, std::vector<std::string>> m_listings;   ///< folder key -> its sub-folder names
    std::set<std::string> m_reported;                        ///< candidate problems already reported
    std::vector<Choice> m_stack;
    std::map<std::string, size_t> m_chosen;                  ///< name -> index in m_stack
    std::set<std::string> m_failed;                          ///< greedy pass: names that could not be chosen
    std::map<std::string, std::string> m_failures;
    size_t m_steps{0};
    bool m_gave_up{false};

public:
    // 2. Constructors and Destructors in the MIDDLE
    Resolver(const std::vector<const Manifest*>& roots, const std::function<const Manifest&(const fs::path&)>& manifest_of,
             const ResolveOptions& options, DiagnosticEngine& diag)
        : m_roots(roots), m_manifest_of(manifest_of), m_options(options), m_diag(diag) {}

    // 3. Member functions LAST at the bottom
    Resolution run();

private:
    [[nodiscard]] const Manifest& owner_manifest(const Owner& owner) const {
        return owner.m_root ? *m_roots[owner.m_index] : *m_stack[owner.m_index].m_candidate.m_manifest;
    }
    [[nodiscard]] std::vector<Requirement> requirements(const std::string& name) const;
    [[nodiscard]] bool next_name(std::string& name) const;
    [[nodiscard]] bool satisfies(const Candidate& candidate, const Dependency& dep) const;
    [[nodiscard]] bool compatible_with_chosen(const Candidate& candidate) const;
    const std::vector<std::string>& listing(const fs::path& folder);
    std::vector<fs::path> folders_for(const std::vector<Requirement>& requirements) const;
    std::vector<Candidate> candidates(const std::string& name, const std::vector<Requirement>& requirements);
    std::optional<Candidate> make_candidate(const std::string& name, const fs::path& root, std::string_view suffix, size_t order);
    void order_by_preference(const std::string& name, std::vector<Candidate>& list) const;
    bool solve();
    void greedy();
    [[nodiscard]] std::string chain_of(const Owner& owner) const;
    [[nodiscard]] const Dependency* root_dependency(const Requirement& requirement, const std::string& name) const;
    void fail(const std::string& name, const std::vector<Requirement>& requirements);
    void warn_overrides();
    Resolution build_result() const;
    void enable_features(Resolution& result);   ///< each package's features that are on (ResolvedPackage::m_features)
    void choose_options(Resolution& result);    ///< each package's option values (Resolution::m_options)
    void write_locks(const Resolution& result);
    void push(const std::string& name, const Candidate& candidate) {
        m_chosen[name] = m_stack.size();
        m_stack.push_back({name, candidate});
    }
    void pop() {
        m_chosen.erase(m_stack.back().m_name);
        m_stack.pop_back();
    }
};

std::vector<Requirement> Resolver::requirements(const std::string& name) const {
    std::vector<Requirement> out;
    auto collect = [&](const Manifest& manifest, Owner owner) {
        for (const Dependency& dep : manifest.m_dependencies) {
            if (dep.m_name == name) out.push_back({&dep, owner});
        }
    };
    for (size_t i = 0; i < m_roots.size(); ++i) collect(*m_roots[i], Owner{true, i});
    for (size_t i = 0; i < m_stack.size(); ++i) collect(*m_stack[i].m_candidate.m_manifest, Owner{false, i});
    return out;
}

bool Resolver::next_name(std::string& name) const {
    auto pick = [&](const Manifest& manifest) {
        for (const Dependency& dep : manifest.m_dependencies) {
            if (!m_chosen.contains(dep.m_name) && !m_failed.contains(dep.m_name)) {
                name = dep.m_name;
                return true;
            }
        }
        return false;
    };
    for (const Manifest* root : m_roots) {
        if (pick(*root)) return true;
    }
    for (const Choice& choice : m_stack) {
        if (pick(*choice.m_candidate.m_manifest)) return true;
    }
    return false;
}

bool Resolver::satisfies(const Candidate& candidate, const Dependency& dep) const {
    if (m_overrides.contains(dep.m_name)) return true;
    if (!dep.m_path.empty()) return candidate.m_key == folder_key(dep.m_path);
    if (!candidate.m_version) return true;
    return dep.m_requirement.matches(*candidate.m_version);
}

bool Resolver::compatible_with_chosen(const Candidate& candidate) const {
    for (const Dependency& dep : candidate.m_manifest->m_dependencies) {
        const auto chosen = m_chosen.find(dep.m_name);
        if (chosen != m_chosen.end() && !satisfies(m_stack[chosen->second].m_candidate, dep)) return false;
    }
    return true;
}

const std::vector<std::string>& Resolver::listing(const fs::path& folder) {
    const std::string key = folder_key(folder);
    auto it = m_listings.find(key);
    if (it != m_listings.end()) return it->second;
    std::vector<std::string> names;
    std::error_code ec;
    if (fs::is_directory(folder, ec)) {
        for (fs::directory_iterator entry(folder, ec), end; !ec && entry != end; entry.increment(ec)) {
            std::error_code type_ec;
            if (entry->is_directory(type_ec)) names.push_back(entry->path().filename().string());
        }
    }
    std::ranges::sort(names);
    return m_listings.emplace(key, std::move(names)).first->second;
}

std::vector<fs::path> Resolver::folders_for(const std::vector<Requirement>& requirements) const {
    std::vector<fs::path> folders = m_global_folders;
    for (const Requirement& requirement : requirements) {
        if (requirement.m_owner.m_root) continue;
        const Manifest& manifest = owner_manifest(requirement.m_owner);
        folders.push_back(manifest.packages_dir());
        folders.insert(folders.end(), manifest.m_collections.begin(), manifest.m_collections.end());
    }
    std::vector<fs::path> unique;
    std::set<std::string> seen;
    for (const fs::path& folder : folders) {
        if (seen.insert(folder_key(folder)).second) unique.push_back(folder.lexically_normal());
    }
    return unique;
}

std::optional<Candidate> Resolver::make_candidate(const std::string& name, const fs::path& root, std::string_view suffix, size_t order) {
    Candidate candidate;
    candidate.m_root = root.lexically_normal();
    if (candidate.m_root.filename().empty()) candidate.m_root = candidate.m_root.parent_path();
    candidate.m_key = folder_key(candidate.m_root);
    candidate.m_manifest = &m_manifest_of(candidate.m_root);
    candidate.m_order = order;
    const std::string& stated = candidate.m_manifest->m_version;
    const std::string where = candidate.m_root.generic_string();
    if (!stated.empty() && !suffix.empty()) {
        const std::optional<Version> a = parse_version(stated);
        const std::optional<Version> b = parse_version(suffix);
        if (!a || !b || *a != *b) {
            if (m_reported.insert(candidate.m_key).second) {
                report_at(m_diag, Severity::Error, (candidate.m_root / "fool.toml").string(), 1, 1,
                          "package folder '" + where + "' is named for version '" + std::string(suffix) + "' but its fool.toml says '" +
                          stated + "'", "L0097");
            }
            return std::nullopt;
        }
    }
    const std::string text = stated.empty() ? std::string(suffix) : stated;
    if (!text.empty()) {
        candidate.m_version = parse_version(text);
        if (!candidate.m_version && m_reported.insert(candidate.m_key).second) {
            report_at(m_diag, Severity::Warning, (candidate.m_root / "fool.toml").string(), 1, 1,
                      "package '" + name + "' in '" + where + "' has a version that cannot be read: '" + text +
                      "' (expected MAJOR.MINOR.PATCH; treated as unversioned)");
        }
    }
    return candidate;
}

std::vector<Candidate> Resolver::candidates(const std::string& name, const std::vector<Requirement>& requirements) {
    std::vector<Candidate> list;
    std::set<std::string> seen;
    size_t order = 0;
    auto add = [&](std::optional<Candidate> candidate, const Dependency* path_dep, bool is_override) {
        if (!candidate) return;
        for (Candidate& existing : list) {
            if (existing.m_key != candidate->m_key) continue;
            if (path_dep != nullptr && existing.m_path_dep == nullptr) existing.m_path_dep = path_dep;
            return;
        }
        candidate->m_path_dep = path_dep;
        candidate->m_override = is_override;
        list.push_back(std::move(*candidate));
    };
    std::error_code ec;
    if (const auto override_it = m_overrides.find(name); override_it != m_overrides.end()) {
        const Dependency& dep = *override_it->second;
        if (fs::is_directory(dep.m_path, ec)) add(make_candidate(name, dep.m_path, {}, order++), &dep, true);
        return list;
    }
    for (const Requirement& requirement : requirements) {
        const Dependency& dep = *requirement.m_dep;
        if (!dep.m_path.empty() && fs::is_directory(dep.m_path, ec)) add(make_candidate(name, dep.m_path, {}, order++), &dep, false);
    }
    for (const fs::path& folder : folders_for(requirements)) {
        const std::vector<std::string>& names = listing(folder);
        if (std::ranges::binary_search(names, name)) add(make_candidate(name, folder / name, {}, order++), nullptr, false);
        const std::string prefix = name + "@";
        for (const std::string& entry : names) {
            if (entry.size() > prefix.size() && entry.starts_with(prefix)) {
                add(make_candidate(name, folder / entry, std::string_view(entry).substr(prefix.size()), order++), nullptr, false);
            }
        }
    }
    return list;
}

void Resolver::order_by_preference(const std::string& name, std::vector<Candidate>& list) const {
    std::optional<Version> locked;
    if (!m_options.m_update_lock) {
        if (const auto it = m_locked.find(name); it != m_locked.end()) locked = parse_version(it->second);
    }
    std::ranges::stable_sort(list, [&](const Candidate& a, const Candidate& b) {
        const bool a_locked = locked && a.m_version && *a.m_version == *locked;
        const bool b_locked = locked && b.m_version && *b.m_version == *locked;
        if (a_locked != b_locked) return a_locked;
        if (a.m_version.has_value() != b.m_version.has_value()) return a.m_version.has_value();
        if (a.m_version && b.m_version && *a.m_version != *b.m_version) return *a.m_version > *b.m_version;
        return a.m_order < b.m_order;
    });
}

bool Resolver::solve() {
    if (++m_steps > kMaxSteps) {
        m_gave_up = true;
        return false;
    }
    std::string name;
    if (!next_name(name)) return true;
    const std::vector<Requirement> reqs = requirements(name);
    std::vector<Candidate> list = candidates(name, reqs);
    order_by_preference(name, list);
    for (const Candidate& candidate : list) {
        if (!std::ranges::all_of(reqs, [&](const Requirement& r) { return satisfies(candidate, *r.m_dep); })) continue;
        if (!compatible_with_chosen(candidate)) continue;
        push(name, candidate);
        if (solve()) return true;
        pop();
        if (m_gave_up) return false;
    }
    return false;
}

std::string Resolver::chain_of(const Owner& owner) const {
    if (owner.m_root) {
        const Manifest& root = *m_roots[owner.m_index];
        if (!root.m_name.empty()) return root.m_name;
        std::error_code ec;
        const fs::path absolute = fs::absolute(root.m_dir, ec).lexically_normal();
        const fs::path folder = absolute.filename().empty() ? absolute.parent_path() : absolute;
        return folder.filename().string();
    }
    const Choice& choice = m_stack[owner.m_index];
    std::string label = choice.m_name;
    if (choice.m_candidate.m_version) label += " " + choice.m_candidate.m_version->to_string();
    // The package was brought in by the first of its dependants (they all come earlier: a root or an earlier choice).
    for (size_t i = 0; i < m_roots.size(); ++i) {
        if (m_roots[i]->find_dependency(choice.m_name) != nullptr) return chain_of(Owner{true, i}) + " -> " + label;
    }
    for (size_t i = 0; i < owner.m_index; ++i) {
        if (m_stack[i].m_candidate.m_manifest->find_dependency(choice.m_name) != nullptr) return chain_of(Owner{false, i}) + " -> " + label;
    }
    return label;
}

const Dependency* Resolver::root_dependency(const Requirement& requirement, const std::string& name) const {
    Owner owner = requirement.m_owner;
    std::string wanted = name;
    for (size_t guard = 0; guard <= m_stack.size() + 1; ++guard) {
        if (owner.m_root) return m_roots[owner.m_index]->find_dependency(wanted);
        const std::string& via = m_stack[owner.m_index].m_name;
        std::optional<Owner> next;
        for (size_t i = 0; i < m_roots.size() && !next; ++i) {
            if (m_roots[i]->find_dependency(via) != nullptr) next = Owner{true, i};
        }
        for (size_t i = 0; i < owner.m_index && !next; ++i) {
            if (m_stack[i].m_candidate.m_manifest->find_dependency(via) != nullptr) next = Owner{false, i};
        }
        if (!next) return requirement.m_dep;
        owner = *next;
        wanted = via;
    }
    return requirement.m_dep;
}

void Resolver::fail(const std::string& name, const std::vector<Requirement>& reqs) {
    std::vector<Candidate> list = candidates(name, reqs);
    order_by_preference(name, list);
    std::string message;
    std::error_code ec;
    for (const Requirement& requirement : reqs) {
        const Dependency& dep = *requirement.m_dep;
        if (!dep.m_path.empty() && !fs::is_directory(dep.m_path, ec)) {
            message = "dependency '" + name + "' points to '" + dep.m_path.generic_string() + "', which is not a folder";
            break;
        }
    }
    if (message.empty() && list.empty()) {
        message = "package '" + name + "' is not installed";
        const std::vector<fs::path> folders = folders_for(reqs);
        if (!folders.empty()) {
            message += " (expected in '" + (folders.front() / name).lexically_normal().generic_string() + "'";
            for (size_t i = 1; i < folders.size(); ++i) {
                message += std::string(i == 1 ? "; also looked in '" : ", '") + (folders[i] / name).lexically_normal().generic_string() + "'";
            }
            message += ")";
        }
        for (const Requirement& requirement : reqs) {
            if (requirement.m_dep->m_git.empty()) continue;
            message += "; its git source '" + requirement.m_dep->m_git + "' needs the package manager, which does not exist yet";
            break;
        }
    }
    if (message.empty() && reqs.size() == 1 && list.size() == 1 && list.front().m_version && reqs.front().m_dep->m_path.empty()) {
        const Candidate& only = list.front();
        const std::string version = only.m_manifest->m_version.empty() ? only.m_version->to_string() : only.m_manifest->m_version;
        message = "package '" + name + "' " + version + " in '" + only.m_root.generic_string() +
                  "' does not satisfy the required version '" + reqs.front().m_dep->m_version + "'";
    }
    if (message.empty()) {
        message = "no version of package '" + name + "' satisfies every dependant";
        for (const Requirement& requirement : reqs) {
            const Dependency& dep = *requirement.m_dep;
            message += "\n    " + chain_of(requirement.m_owner) + " requires " + name + " ";
            if (!dep.m_path.empty()) message += "from path '" + dep.m_path.generic_string() + "'";
            else message += "'" + (dep.m_version.empty() ? std::string("*") : dep.m_version) + "'";
        }
        message += "\n  installed:";
        for (size_t i = 0; i < list.size(); ++i) {
            message += std::string(i == 0 ? " " : ", ") + (list[i].m_version ? list[i].m_version->to_string() : std::string("unversioned")) +
                       " in '" + list[i].m_root.generic_string() + "'";
        }
    }
    m_failed.insert(name);
    m_failures[name] = message;
    const Dependency* at = reqs.empty() ? nullptr : root_dependency(reqs.front(), name);
    if (at != nullptr) report_at(m_diag, Severity::Error, at->m_file, at->m_line, at->m_column, message, "L0096");
    else m_diag.error(SourceSpan{}, "L0096", message);
}

void Resolver::greedy() {
    m_stack.clear();
    m_chosen.clear();
    std::string name;
    while (next_name(name)) {
        const std::vector<Requirement> reqs = requirements(name);
        std::vector<Candidate> list = candidates(name, reqs);
        order_by_preference(name, list);
        const auto found = std::ranges::find_if(list, [&](const Candidate& candidate) {
            return std::ranges::all_of(reqs, [&](const Requirement& r) { return satisfies(candidate, *r.m_dep); });
        });
        if (found == list.end()) {
            fail(name, reqs);
            continue;
        }
        push(name, *found);
    }
    // A choice made early can be ruled out by a requirement that came later.
    for (const Choice& choice : m_stack) {
        const std::vector<Requirement> reqs = requirements(choice.m_name);
        if (std::ranges::all_of(reqs, [&](const Requirement& r) { return satisfies(choice.m_candidate, *r.m_dep); })) continue;
        fail(choice.m_name, reqs);
    }
}

void Resolver::warn_overrides() {
    for (const auto& [name, override_dep] : m_overrides) {
        const auto chosen = m_chosen.find(name);
        if (chosen == m_chosen.end()) continue;
        const Candidate& candidate = m_stack[chosen->second].m_candidate;
        for (const Requirement& requirement : requirements(name)) {
            const Dependency& dep = *requirement.m_dep;
            if (&dep == override_dep) {
                if (candidate.m_version && !dep.m_requirement.matches(*candidate.m_version)) {
                    report_at(m_diag, Severity::Warning, dep.m_file, dep.m_line, dep.m_column,
                              "override of '" + name + "' (" + candidate.m_version->to_string() + ") does not satisfy '" + dep.m_version +
                              "' required by " + chain_of(requirement.m_owner) + "; using it anyway");
                }
                continue;
            }
            const bool ok = dep.m_path.empty() ? (!candidate.m_version || dep.m_requirement.matches(*candidate.m_version))
                                               : folder_key(dep.m_path) == candidate.m_key;
            if (ok) continue;
            const std::string wanted = dep.m_path.empty() ? "'" + dep.m_version + "'" : "path '" + dep.m_path.generic_string() + "'";
            report_at(m_diag, Severity::Warning, override_dep->m_file, override_dep->m_line, override_dep->m_column,
                      "override of '" + name + "' (" + (candidate.m_version ? candidate.m_version->to_string() : std::string("unversioned")) +
                      ") does not satisfy " + wanted + " required by " + chain_of(requirement.m_owner) + "; using it anyway");
        }
    }
}

Resolution Resolver::build_result() const {
    Resolution result;
    result.m_failures = m_failures;
    for (const Choice& choice : m_stack) {
        if (m_failed.contains(choice.m_name)) continue;
        const Candidate& candidate = choice.m_candidate;
        ResolvedPackage package;
        package.m_name = choice.m_name;
        package.m_root = candidate.m_root;
        if (candidate.m_version) package.m_version = candidate.m_version->to_string();
        package.m_override = candidate.m_override;
        if (candidate.m_path_dep != nullptr) {
            package.m_source = "path";
            package.m_path = candidate.m_path_dep->m_path;
        }
        package.m_commit = git_commit_of(candidate.m_root);
        if (!candidate.m_override) {
            for (const Requirement& requirement : requirements(choice.m_name)) {
                if (requirement.m_dep->m_git.empty() || candidate.m_path_dep != nullptr) continue;
                package.m_source = "git";
                package.m_git = requirement.m_dep->m_git;
                break;
            }
        }
        if (const auto locked = m_locked.find(choice.m_name); locked != m_locked.end() && !package.m_version.empty()) {
            const std::optional<Version> version = parse_version(locked->second);
            package.m_locked = version && version->to_string() == package.m_version;
        }
        for (const Dependency& dep : candidate.m_manifest->m_dependencies) package.m_dependencies.push_back(dep.m_name);
        std::ranges::sort(package.m_dependencies);
        package.m_dependencies.erase(std::ranges::unique(package.m_dependencies).begin(), package.m_dependencies.end());
        result.m_packages.emplace(choice.m_name, std::move(package));
    }
    return result;
}

void Resolver::enable_features(Resolution& result) {
    // What every manifest of the build asks of each package (the roots and the chosen packages): one set per package, as Cargo
    // unifies features, so a package is built once with all of them.
    std::map<std::string, std::set<std::string>> requested;
    const auto ask = [&](const Manifest& manifest) {
        for (const Dependency& dep : manifest.m_dependencies) {
            const ResolvedPackage* package = result.find(dep.m_name);
            if (package == nullptr) continue;
            const Manifest& target = m_manifest_of(package->m_root);
            for (const std::string& feature : dep.m_features) {
                if (target.find_feature(feature) != nullptr) {
                    requested[dep.m_name].insert(feature);
                    continue;
                }
                std::string known;
                for (const Feature& declared : target.m_features) known += (known.empty() ? "" : ", ") + declared.m_name;
                report_at(m_diag, Severity::Error, dep.m_file, dep.m_line, dep.m_column,
                          "the package '" + dep.m_name + "' has no feature '" + feature + "' (" +
                              (known.empty() ? std::string("it declares none") : "its features: " + known) + ")", "L0084");
            }
        }
    };
    for (const Manifest* root : m_roots) ask(*root);
    for (const auto& [name, package] : result.m_packages) ask(m_manifest_of(package.m_root));
    for (auto& [name, package] : result.m_packages) {
        if (const auto it = requested.find(name); it != requested.end()) package.m_features = m_manifest_of(package.m_root).with_required(it->second);
    }
}

void Resolver::choose_options(Resolution& result) {
    // Defaults first, then what dependents ask (they must agree: one copy of a package is built), then the profile and -D.
    std::map<std::string, const Manifest*> owners;   // package or root name -> its manifest
    for (const Manifest* root : m_roots) owners.emplace(root->m_name, root);
    for (const auto& [name, package] : result.m_packages) owners.emplace(name, &m_manifest_of(package.m_root));
    for (const auto& [name, manifest] : owners) {
        for (const OptionDecl& option : manifest->m_options) result.m_options[name][option.m_name] = option.m_default;
    }
    std::map<std::pair<std::string, std::string>, std::pair<OptionValue, std::string>> asked;   // (package, option) -> value, who asked
    const auto ask = [&](const Manifest& manifest) {
        for (const Dependency& dep : manifest.m_dependencies) {
            if (dep.m_options.empty()) continue;
            const auto owner = owners.find(dep.m_name);
            if (owner == owners.end()) continue;
            for (const auto& [name, value] : dep.m_options) {
                const OptionDecl* option = owner->second->find_option(name);
                std::string problem;
                if (option == nullptr) {
                    const std::string known = owner->second->option_names();
                    problem = "the package '" + dep.m_name + "' has no option '" + name + "' (" + (known.empty() ? std::string("it declares none") : "its options: " + known) + ")";
                } else {
                    problem = option->problem(value);
                }
                if (!problem.empty()) {
                    report_at(m_diag, Severity::Error, dep.m_file, dep.m_line, dep.m_column, problem, "L0103");
                    continue;
                }
                const std::string who = manifest.m_name.empty() ? dep.m_file : manifest.m_name;
                const auto [it, fresh] = asked.try_emplace({dep.m_name, name}, value, who);
                if (!fresh && !(it->second.first == value)) {
                    report_at(m_diag, Severity::Error, dep.m_file, dep.m_line, dep.m_column,
                              "the option '" + name + "' of the package '" + dep.m_name + "' is asked to be " + it->second.first.shown() + " (" +
                                  it->second.second + ") and " + value.shown() + " (" + who + "); a build has one copy of each package, "
                                  "so they must agree (or set it once with -D " + dep.m_name + "/" + name + "=...)", "L0103");
                    continue;
                }
                result.m_options[dep.m_name][name] = value;
            }
        }
    };
    for (const Manifest* root : m_roots) ask(*root);
    for (const auto& [name, package] : result.m_packages) ask(m_manifest_of(package.m_root));
    for (const OptionOverride& over : m_options.m_option_overrides) {
        const std::string package = over.m_package.empty() && !m_roots.empty() ? m_roots.front()->m_name : over.m_package;
        const auto owner = owners.find(package);
        if (owner == owners.end()) {
            report_at(m_diag, Severity::Error, "", 0, 0, over.m_source + ": the build uses no package '" + package + "'", "L0103");
            continue;
        }
        const OptionDecl* option = owner->second->find_option(over.m_name);
        if (option == nullptr) {
            const std::string known = owner->second->option_names();
            report_at(m_diag, Severity::Error, "", 0, 0, over.m_source + ": '" + package + "' has no option '" + over.m_name + "' (" +
                                                    (known.empty() ? std::string("it declares none") : "its options: " + known) + ")", "L0103");
            continue;
        }
        std::optional<OptionValue> value = over.m_from_text ? option->from_text(over.m_text) : std::optional<OptionValue>(over.m_value);
        if (!value) {
            report_at(m_diag, Severity::Error, "", 0, 0, over.m_source + ": the option '" + over.m_name + "' takes " + OptionValue::kind_name(option->m_default.m_kind) +
                                                    ", not '" + over.m_text + "'", "L0103");
            continue;
        }
        if (const std::string problem = option->problem(*value); !problem.empty()) {
            report_at(m_diag, Severity::Error, "", 0, 0, over.m_source + ": " + problem, "L0103");
            continue;
        }
        result.m_options[package][over.m_name] = *value;
    }
}

void Resolver::write_locks(const Resolution& result) {
    for (size_t i = 0; i < m_roots.size(); ++i) {
        const Manifest& root = *m_roots[i];
        LockFile& lock = m_locks[i];
        const std::string file = lock.m_file.string();
        // A locked commit that differs from the installed checkout is worth knowing even when nothing else changed.
        for (const auto& [name, entry] : lock.m_entries) {
            const ResolvedPackage* package = result.find(name);
            if (package == nullptr || entry.m_commit.empty() || package->m_commit.empty() || package->m_commit == entry.m_commit) continue;
            if (package->m_version != entry.m_version) continue;
            report_at(m_diag, Severity::Warning, file, 1, 1,
                      "package '" + name + "' is locked at commit " + entry.m_commit + ", but the installed checkout in '" +
                      package->m_root.generic_string() + "' is at " + package->m_commit);
        }
        if (!root.m_has_manifest || (root.m_dependencies.empty() && !lock.m_exists)) continue;
        if (!result.m_failures.empty() || m_gave_up) continue;

        std::set<std::string> reached;
        std::vector<std::string> queue;
        for (const Dependency& dep : root.m_dependencies) queue.push_back(dep.m_name);
        while (!queue.empty()) {
            const std::string name = queue.back();
            queue.pop_back();
            const ResolvedPackage* package = result.find(name);
            if (package == nullptr || !reached.insert(name).second) continue;
            queue.insert(queue.end(), package->m_dependencies.begin(), package->m_dependencies.end());
        }
        std::map<std::string, LockEntry> entries;
        for (const std::string& name : reached) {
            const ResolvedPackage& package = *result.find(name);
            if (package.m_override) {
                // Overrides are personal: the shared lock keeps what it had for the package.
                if (const auto old = lock.m_entries.find(name); old != lock.m_entries.end()) entries.emplace(name, old->second);
                continue;
            }
            LockEntry entry;
            entry.m_version = package.m_version;
            entry.m_source = package.m_source;
            if (package.m_source == "path") {
                std::error_code ec;
                const fs::path base = fs::absolute(root.m_dir, ec).lexically_normal();
                const fs::path target = fs::absolute(package.m_path, ec).lexically_normal();
                fs::path relative = target.lexically_relative(base);
                entry.m_path = (relative.empty() ? target : relative).generic_string();
            }
            entry.m_git = package.m_git;
            entry.m_commit = package.m_commit;
            entry.m_dependencies = package.m_dependencies;
            entries.emplace(name, std::move(entry));
        }
        const std::string text = render_lock(entries);
        // A checkout may have turned the line ends into CRLF; that is not a change.
        std::string old_text = lock.m_text;
        std::erase(old_text, '\r');
        if (lock.m_exists && text == old_text) continue;
        if (m_options.m_locked) {
            report_at(m_diag, Severity::Error, file, 1, 1,
                      lock.m_exists ? "fool.lock is out of date with fool.toml and the installed packages (--locked); run foolc without --locked to update it"
                                    : "fool.lock is missing (--locked); run foolc without --locked to write it", "L0097");
            continue;
        }
        std::ofstream out(lock.m_file, std::ios::binary | std::ios::trunc);
        out << text;
        if (!out) report_at(m_diag, Severity::Warning, file, 1, 1, "cannot write fool.lock");
    }
}

Resolution Resolver::run() {
    for (const Manifest* root : m_roots) {
        m_global_folders.push_back(root->packages_dir());
        m_global_folders.insert(m_global_folders.end(), root->m_collections.begin(), root->m_collections.end());
        for (const Dependency& dep : root->m_dependencies) {
            if (dep.m_path_from_overwrite && !dep.m_path.empty()) m_overrides.emplace(dep.m_name, &dep);
        }
        m_locks.push_back(read_lock(*root, m_diag));
        for (const auto& [name, entry] : m_locks.back().m_entries) {
            if (!entry.m_version.empty()) m_locked.emplace(name, entry.m_version);
        }
    }
    if (!solve()) {
        if (m_gave_up) {
            m_diag.error(SourceSpan{}, "L0097", "package resolution gave up after " + std::to_string(kMaxSteps) +
                                       " steps; the conflicts below come from a simpler pass");
        }
        greedy();
    }
    warn_overrides();
    Resolution result = build_result();
    enable_features(result);
    choose_options(result);
    write_locks(result);
    return result;
}

}  // namespace

std::string git_commit_of(const fs::path& folder) {
    std::error_code ec;
    fs::path git = folder / ".git";
    if (fs::is_regular_file(git, ec)) {
        std::string text;
        if (!read_text(git, text)) return {};
        text = trim_line(text);
        if (!text.starts_with("gitdir:")) return {};
        std::string target = text.substr(7);
        while (!target.empty() && target.front() == ' ') target.erase(0, 1);
        git = fs::path(target).is_absolute() ? fs::path(target) : folder / target;
    }
    if (!fs::is_directory(git, ec)) return {};
    std::string head;
    if (!read_text(git / "HEAD", head)) return {};
    head = trim_line(head);
    if (!head.starts_with("ref: ")) return is_hex_commit(head) ? head : std::string();
    const std::string ref = head.substr(5);
    std::string commit;
    if (read_text(git / ref, commit)) {
        commit = trim_line(commit);
        return is_hex_commit(commit) ? commit : std::string();
    }
    std::string packed;
    if (!read_text(git / "packed-refs", packed)) return {};
    std::istringstream lines(packed);
    for (std::string line; std::getline(lines, line);) {
        line = trim_line(line);
        const size_t space = line.find(' ');
        if (space != std::string::npos && line.substr(space + 1) == ref && is_hex_commit(line.substr(0, space))) return line.substr(0, space);
    }
    return {};
}

Resolution resolve_packages(const std::vector<const Manifest*>& roots, const std::function<const Manifest&(const fs::path&)>& manifest_of,
                            const ResolveOptions& options, DiagnosticEngine& diag) {
    Resolver resolver(roots, manifest_of, options, diag);
    return resolver.run();
}

}  // namespace fool
