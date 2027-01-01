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
import fool.sha256;
import fool.platform;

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
    return platform::read_file(path, out) == platform::ReadStatus::Ok;
}

std::string trim_line(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    return text;
}

bool is_hex_commit(std::string_view text) {
    if (text.size() != 40 && text.size() != 64) return false;
    return std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

/// `.git/fool-source` of a checkout `fool` made: the URL, then the refs it was fetched for, one a line.
std::vector<std::string> fetched_source(const std::filesystem::path& folder) {
    std::ifstream in(folder / ".git" / "fool-source");
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines.push_back(line);
    }
    return lines;
}

/// One `[package.<name>]` of `fool.lock`.
struct LockEntry {
    // 1. Member variables FIRST
    std::string m_version;
    std::string m_source;
    std::string m_path;
    std::string m_git;
    std::string m_commit;
    std::string m_ref;   ///< for source "git": what the commit was fetched for (`git_ref`)
    std::vector<std::string> m_dependencies;
    std::set<std::string> m_kinds;   ///< how the project reaches it, when not only through `[dependencies]`: `dev`, `build`
    std::string m_checksum;          ///< `sha256:...` of the installed copy's files (not for a `path` package)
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
        if (!entry.m_ref.empty()) out += "ref = " + toml_string(entry.m_ref) + "\n";
        if (!entry.m_checksum.empty()) out += "checksum = " + toml_string(entry.m_checksum) + "\n";
        out += "dependencies = [";
        for (size_t i = 0; i < entry.m_dependencies.size(); ++i) out += (i == 0 ? "" : ", ") + toml_string(entry.m_dependencies[i]);
        out += "]\n";
        if (!entry.m_kinds.empty()) {
            out += "kinds = [";
            bool first = true;
            for (const std::string& kind : entry.m_kinds) {
                out += (first ? "" : ", ") + toml_string(kind);
                first = false;
            }
            out += "]\n";
        }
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
        text("ref", entry.m_ref);
        text("checksum", entry.m_checksum);
        if (const toml::Value* deps = item.find("dependencies"); deps != nullptr && deps->is_array()) {
            for (const toml::Value& dep : deps->m_items) {
                if (dep.is_string()) entry.m_dependencies.push_back(dep.m_string);
            }
        }
        lock.m_entries.emplace(packages->m_keys[i], std::move(entry));
    }
    return lock;
}

/// One file of a package as its checksum sees it (PK6).
struct FileSum {
    // 1. Member variables FIRST
    long long m_time{0};
    uintmax_t m_size{0};
    std::string m_hash;   ///< sha256 of the content, CRLF read as LF
};
using FileSums = std::map<std::string, FileSum>;   ///< relative path ('/') -> its sum

/// `<time> <size> <hash> <path>` per line: the files of a copy whose checksum matched the lock (`.fool_build/checksums/`).
FileSums read_sums(const fs::path& file) {
    FileSums sums;
    std::string text;
    if (!read_text(file, text)) return sums;
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        std::istringstream fields(line);
        FileSum sum;
        std::string path;
        if (!(fields >> sum.m_time >> sum.m_size >> sum.m_hash)) continue;
        std::getline(fields >> std::ws, path);
        if (!path.empty()) sums.emplace(path, sum);
    }
    return sums;
}

void write_sums(const fs::path& file, const FileSums& sums) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    for (const auto& [path, sum] : sums) out << sum.m_time << ' ' << sum.m_size << ' ' << sum.m_hash << ' ' << path << '\n';
}

/// The files of the package folder `root` (without `.git` and `.fool_build`) with their hashes; a file whose time and size match
/// `known` is not read again, so an unchanged copy costs one directory walk.
FileSums hash_files(const fs::path& root, const FileSums& known) {
    FileSums sums;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (it->is_directory(ec)) {
            if (name == ".git" || name == ".fool_build") it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec) || name == ".git") continue;
        const std::string path = it->path().lexically_relative(root).generic_string();
        FileSum sum;
        sum.m_size = it->file_size(ec);
        sum.m_time = static_cast<long long>(it->last_write_time(ec).time_since_epoch().count());
        if (const auto cached = known.find(path); cached != known.end() && cached->second.m_time == sum.m_time && cached->second.m_size == sum.m_size) {
            sum.m_hash = cached->second.m_hash;
        } else {
            std::string content;
            read_text(it->path(), content);
            if (content.find("\r\n") == std::string::npos) {
                sum.m_hash = to_hex(Sha256::hash(content));
            } else {
                std::string text;   // a checkout may turn the line ends into CRLF: the same file on every system
                text.reserve(content.size());
                for (size_t i = 0; i < content.size(); ++i) {
                    if (content[i] == '\r' && i + 1 < content.size() && content[i + 1] == '\n') continue;
                    text += content[i];
                }
                sum.m_hash = to_hex(Sha256::hash(text));
            }
        }
        sums.emplace(path, std::move(sum));
    }
    return sums;
}

/// `sha256:` of each file's path and hash, in path order.
std::string checksum_of(const FileSums& sums) {
    Sha256 hash;
    for (const auto& [path, sum] : sums) {
        hash.update(path);
        hash.update(std::string_view("\0", 1));
        hash.update(sum.m_hash);
        hash.update("\n");
    }
    return "sha256:" + to_hex(hash.finish());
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
    bool m_retracted{false};                 ///< matched `[package] retract` of the newest version (PK9)
    bool m_yanked{false};                    ///< flagged `yanked` in a registry index (PK9 / PK20)
    std::string m_retracted_by;              ///< newest version whose `retract` matched this candidate
    std::string m_retract_spec;              ///< the matching requirement string
    const Dependency* m_path_dep{nullptr};   ///< the `path` dependency that names this folder, if any
    std::vector<std::string> m_fetched;      ///< of a checkout `fool` made: the URL, then the refs it was fetched for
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
    std::map<std::string, Version> m_locked_versions;        ///< name -> parsed version recorded in a root's fool.lock
    std::optional<Version> m_precise_version;                ///< parsed `--precise` version, if given
    std::vector<LockFile> m_locks;                           ///< one per root
    std::map<std::string, std::vector<std::string>> m_listings;   ///< folder key -> its sub-folder names
    std::set<std::string> m_reported;                        ///< candidate problems already reported
    std::vector<Choice> m_stack;
    std::map<std::string, size_t> m_chosen;                  ///< name -> index in m_stack
    std::set<std::string> m_failed;                          ///< greedy pass: names that could not be chosen
    std::map<std::string, std::string> m_failures;
    size_t m_steps{0};
    bool m_gave_up{false};
    std::set<std::pair<std::string, std::string>> m_enabled;   ///< (owner folder key, name): optional dependencies a feature turned on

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
    /// Whether `dep` of `owner` (a root project or a chosen package) is in the build: a package's dev-dependencies never are, nor an
    /// optional one no feature turned on, nor (`for_build`) a dependency for another system. Packages are chosen and locked for
    /// every system, so that fool.lock is the same on each machine. `why` gets the reason when it is not.
    [[nodiscard]] bool active(const Manifest& owner, bool is_root, const Dependency& dep, std::string* why = nullptr, bool for_build = false) const;
    [[nodiscard]] std::vector<Requirement> requirements(const std::string& name) const;
    [[nodiscard]] bool next_name(std::string& name) const;
    [[nodiscard]] bool satisfies(const Candidate& candidate, const Dependency& dep) const;
    /// Was the checkout fetched for the URL and the tag, branch or rev that the git requirements name? `why` gets the reason.
    [[nodiscard]] bool fetched_as_asked(const Candidate& candidate, const std::vector<Requirement>& reqs, std::string* why = nullptr) const;
    [[nodiscard]] bool compatible_with_chosen(const Candidate& candidate) const;
    const std::vector<std::string>& listing(const fs::path& folder);
    std::vector<fs::path> folders_for(const std::vector<Requirement>& requirements) const;
    std::vector<Candidate> candidates(const std::string& name, const std::vector<Requirement>& requirements);
    std::optional<Candidate> make_candidate(const std::string& name, const fs::path& root, std::string_view suffix, size_t order, bool by_path = false);
    void apply_retractions(std::vector<Candidate>& list) const;
    [[nodiscard]] bool allowed_if_retracted(const std::string& name, const Candidate& candidate) const;
    void order_by_preference(const std::string& name, std::vector<Candidate>& list);
    [[nodiscard]] bool unlocked(const std::string& name) const {   ///< `--update-lock` (all) or `--update-lock=name`
        return m_options.m_update_lock || std::ranges::find(m_options.m_update, name) != m_options.m_update.end();
    }
    /// PK6: the package's checksum for the lock of `root`, checked against what that lock recorded.
    void check_checksum(const Manifest& root, const LockFile& lock, const ResolvedPackage& package, LockEntry& entry);
    void report_updates(const std::string& file, const std::map<std::string, LockEntry>& before,
                        const std::map<std::string, LockEntry>& after, const Resolution& result);
    /// Without an update: why a locked version was not kept (it no longer satisfies a requirement, or it is not installed).
    void explain_relock(const std::string& file, const std::map<std::string, LockEntry>& before, const std::map<std::string, LockEntry>& after);
    bool solve();
    void greedy();
    [[nodiscard]] std::string chain_of(const Owner& owner) const;
    [[nodiscard]] const Dependency* root_dependency(const Requirement& requirement, const std::string& name) const;
    void fail(const std::string& name, const std::vector<Requirement>& requirements);
    void warn_overrides();
    void warn_retracted(const Resolution& result);
    Resolution build_result() const;
    /// Each package's features that are on (ResolvedPackage::m_features) and the projects' (Resolution::m_root_features); true when
    /// they turned on an optional dependency that was off, so the packages are chosen again.
    bool enable_features(Resolution& result);
    void record_absent(Resolution& result) const;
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
            if (dep.m_name == name && active(manifest, owner.m_root, dep)) out.push_back({&dep, owner});
        }
    };
    for (size_t i = 0; i < m_roots.size(); ++i) collect(*m_roots[i], Owner{true, i});
    for (size_t i = 0; i < m_stack.size(); ++i) collect(*m_stack[i].m_candidate.m_manifest, Owner{false, i});
    return out;
}

bool Resolver::next_name(std::string& name) const {
    auto pick = [&](const Manifest& manifest, bool is_root) {
        for (const Dependency& dep : manifest.m_dependencies) {
            if (!m_chosen.contains(dep.m_name) && !m_failed.contains(dep.m_name) && active(manifest, is_root, dep)) {
                name = dep.m_name;
                return true;
            }
        }
        return false;
    };
    for (const Manifest* root : m_roots) {
        if (pick(*root, true)) return true;
    }
    for (const Choice& choice : m_stack) {
        if (pick(*choice.m_candidate.m_manifest, false)) return true;
    }
    return false;
}

bool Resolver::satisfies(const Candidate& candidate, const Dependency& dep) const {
    if (m_overrides.contains(dep.m_name)) return true;
    if (!dep.m_path.empty()) return candidate.m_key == folder_key(dep.m_path);
    if (!candidate.m_version) return true;
    return dep.m_requirement.matches(*candidate.m_version);
}

bool Resolver::fetched_as_asked(const Candidate& candidate, const std::vector<Requirement>& reqs, std::string* why) const {
    // A folder without the mark was installed by hand: its version is all there is to check.
    if (candidate.m_fetched.empty() || candidate.m_override || candidate.m_path_dep != nullptr) return true;
    const auto from_root = [](const Requirement& r) { return r.m_owner.m_root && !r.m_dep->m_git.empty(); };
    const bool root_decides = std::ranges::any_of(reqs, from_root);   // the project's own choice wins over its dependencies'
    for (const Requirement& requirement : reqs) {
        const Dependency& dep = *requirement.m_dep;
        if (dep.m_git.empty() || (root_decides && !from_root(requirement))) continue;
        const std::string ref = git_ref(dep);
        const bool same_url = candidate.m_fetched.front() == dep.m_git;
        if (same_url && std::ranges::contains(candidate.m_fetched.begin() + 1, candidate.m_fetched.end(), ref)) continue;
        if (why != nullptr) {
            *why = "'" + candidate.m_root.generic_string() + "' was not fetched for " + ref + " of '" + dep.m_git +
                   "'; run 'fool install' (foolc never downloads)";
        }
        return false;
    }
    return true;
}

bool Resolver::compatible_with_chosen(const Candidate& candidate) const {
    for (const Dependency& dep : candidate.m_manifest->m_dependencies) {
        if (!active(*candidate.m_manifest, false, dep)) continue;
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

std::optional<Candidate> Resolver::make_candidate(const std::string& name, const fs::path& root, std::string_view suffix, size_t order, bool by_path) {
    Candidate candidate;
    candidate.m_root = root.lexically_normal();
    if (candidate.m_root.filename().empty()) candidate.m_root = candidate.m_root.parent_path();
    candidate.m_key = folder_key(candidate.m_root);
    candidate.m_manifest = &m_manifest_of(candidate.m_root);
    candidate.m_order = order;
    // A dependency key is the package's name; a folder whose own fool.toml (or folder name) says otherwise would be
    // resolved under one name and imported under another, so reject it with the two names.
    std::string effective_name = candidate.m_manifest->m_name;
    const bool unnamed = effective_name.empty();
    if (unnamed) {
        effective_name = candidate.m_root.filename().string();
        if (const size_t at = effective_name.find('@'); at != std::string::npos) effective_name.resize(at);
    }
    if (!effective_name.empty() && effective_name != name) {
        if (m_reported.insert(candidate.m_key + "#name:" + name).second) {
            // A folder found by its name in a shared collection is only passed over: another copy may do.
            report_at(m_diag, by_path ? Severity::Error : Severity::Warning, (candidate.m_root / "fool.toml").string(), 1, 1,
                      (by_path ? "dependency '" + name + "' resolves to '" : "skipped a copy of '" + name + "' in '") +
                          candidate.m_root.generic_string() + "', whose package is named '" + effective_name +
                          (unnamed ? "' after its folder; give it [package] name = \"" + name + "\"" : "'; the names must match"),
                      by_path ? "L0097" : "");
        }
        return std::nullopt;
    }
    // `[package] fool = ">=0.3"`: a copy this foolc cannot build is not a candidate
    if (!candidate.m_manifest->m_fool.empty() && !version_matches(candidate.m_manifest->m_fool, compiler_version())) {
        if (m_reported.insert(candidate.m_key + "#fool").second) {
            report_at(m_diag, Severity::Warning, (candidate.m_root / "fool.toml").string(), candidate.m_manifest->m_fool_line,
                      candidate.m_manifest->m_fool_column, "skipped '" + candidate.m_root.generic_string() + "': package '" + name +
                      "' needs foolc " + candidate.m_manifest->m_fool + " (this is " + std::string(compiler_version()) + ")");
        }
        return std::nullopt;
    }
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
    size_t order = 0;
    auto add = [&](std::optional<Candidate> candidate, const Dependency* path_dep, bool is_override) {
        if (!candidate) return;
        for (Candidate& existing : list) {
            if (existing.m_key != candidate->m_key) continue;
            if (path_dep != nullptr && existing.m_path_dep == nullptr) existing.m_path_dep = path_dep;
            return;
        }
        candidate->m_path_dep = path_dep;
        if (path_dep == nullptr) candidate->m_fetched = fetched_source(candidate->m_root);
        candidate->m_override = is_override;
        list.push_back(std::move(*candidate));
    };
    std::error_code ec;
    if (const auto override_it = m_overrides.find(name); override_it != m_overrides.end()) {
        const Dependency& dep = *override_it->second;
        if (fs::is_directory(dep.m_path, ec)) add(make_candidate(name, dep.m_path, {}, order++, true), &dep, true);
        return list;
    }
    for (const Requirement& requirement : requirements) {
        const Dependency& dep = *requirement.m_dep;
        if (!dep.m_path.empty() && fs::is_directory(dep.m_path, ec)) add(make_candidate(name, dep.m_path, {}, order++, true), &dep, false);
    }
    for (const fs::path& folder : folders_for(requirements)) {
        const std::vector<std::string>& names = listing(folder);
        if (std::ranges::binary_search(names, name)) add(make_candidate(name, folder / name, {}, order++), nullptr, false);
        const std::string prefix = name + "@";
        for (auto it = std::ranges::lower_bound(names, prefix); it != names.end() && it->starts_with(prefix); ++it) {
            if (it->size() > prefix.size()) {
                add(make_candidate(name, folder / *it, std::string_view(*it).substr(prefix.size()), order++), nullptr, false);
            }
        }
    }
    apply_retractions(list);
    return list;
}

void Resolver::apply_retractions(std::vector<Candidate>& list) const {
    // Go's `retract` rule: the newest version of the package decides which versions are retracted.
    // Prefer a release over a pre-release when any release exists, then highest SemVer precedence.
    const Candidate* newest = nullptr;
    for (const Candidate& candidate : list) {
        if (candidate.m_override || !candidate.m_version) continue;
        if (newest == nullptr) {
            newest = &candidate;
            continue;
        }
        const bool cand_pre = candidate.m_version->is_prerelease();
        const bool best_pre = newest->m_version->is_prerelease();
        if (cand_pre != best_pre) {
            if (!cand_pre) newest = &candidate;
            continue;
        }
        if (*candidate.m_version > *newest->m_version ||
            (*candidate.m_version == *newest->m_version && candidate.m_order < newest->m_order)) {
            newest = &candidate;
        }
    }
    if (newest == nullptr || newest->m_manifest->m_retractions.empty()) return;
    const std::string newest_ver = newest->m_version->to_string();
    for (Candidate& candidate : list) {
        // a `path` dependency names this very folder (often the version being written): it is never refused
        if (candidate.m_override || candidate.m_path_dep != nullptr || !candidate.m_version) continue;
        if (const Retraction* match = newest->m_manifest->retracted(*candidate.m_version)) {
            candidate.m_retracted = true;
            candidate.m_retracted_by = newest_ver;
            candidate.m_retract_spec = match->m_spec;
        }
    }
}

bool Resolver::allowed_if_retracted(const std::string& name, const Candidate& candidate) const {
    if (!candidate.m_retracted && !candidate.m_yanked) return true;
    if (candidate.m_override) return true;
    if (!m_options.m_precise.empty() && m_options.m_update.size() == 1 && m_options.m_update.front() == name) return true;
    if (!unlocked(name) && candidate.m_version) {
        if (const auto it = m_locked_versions.find(name); it != m_locked_versions.end() && *candidate.m_version == it->second) return true;
    }
    return false;
}

void Resolver::order_by_preference(const std::string& name, std::vector<Candidate>& list) {
    const Version* locked = nullptr;
    if (!unlocked(name)) {
        if (const auto it = m_locked_versions.find(name); it != m_locked_versions.end()) locked = &it->second;
    }
    if (!m_options.m_precise.empty() && m_options.m_update.size() == 1 && m_options.m_update.front() == name) {
        // `--precise 1.4.2`: only that copy is a candidate
        std::string installed;
        for (const Candidate& candidate : list) installed += (installed.empty() ? "" : ", ") + (candidate.m_version ? candidate.m_version->to_string() : std::string("unversioned"));
        std::erase_if(list, [&](const Candidate& candidate) { return !m_precise_version || !candidate.m_version || *candidate.m_version != *m_precise_version; });
        if (list.empty() && m_reported.insert("precise").second) {
            m_diag.error(SourceSpan{}, "L0097", "--precise " + m_options.m_precise + ": no installed copy of '" + name + "' has that version (installed: " +
                                       (installed.empty() ? std::string("none") : installed) + ")");
        }
    }
    std::ranges::stable_sort(list, [&](const Candidate& a, const Candidate& b) {
        const bool a_locked = locked != nullptr && a.m_version && *a.m_version == *locked;
        const bool b_locked = locked != nullptr && b.m_version && *b.m_version == *locked;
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
        if (!allowed_if_retracted(name, candidate)) continue;
        if (!std::ranges::all_of(reqs, [&](const Requirement& r) { return satisfies(candidate, *r.m_dep); })) continue;
        if (!fetched_as_asked(candidate, reqs) || !compatible_with_chosen(candidate)) continue;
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
        for (const Requirement& requirement : reqs) {
            const Dependency& dep = *requirement.m_dep;
            if (dep.m_path.empty() || !fs::is_directory(dep.m_path, ec)) continue;
            message = "package '" + name + "' in '" + dep.m_path.generic_string() + "' cannot be used";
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
            message += "; install it with 'fool install' (source: '" + requirement.m_dep->m_git + "'; foolc never downloads)";
            break;
        }
    }
    if (message.empty()) {
        std::string why;
        for (const Candidate& candidate : list) {
            if (!std::ranges::all_of(reqs, [&](const Requirement& r) { return satisfies(candidate, *r.m_dep); })) continue;
            if (fetched_as_asked(candidate, reqs, &why)) {
                why.clear();
                break;
            }
        }
        if (!why.empty()) message = "package '" + name + "': " + why;
    }
    // Check if every candidate that satisfies the requirements is retracted or yanked (PK9).
    if (message.empty()) {
        std::vector<const Candidate*> retracted_matches;
        bool has_allowed_match = false;
        for (const Candidate& candidate : list) {
            if (!std::ranges::all_of(reqs, [&](const Requirement& r) { return satisfies(candidate, *r.m_dep); })) continue;
            if (allowed_if_retracted(name, candidate)) {
                has_allowed_match = true;
                break;
            }
            retracted_matches.push_back(&candidate);
        }
        if (!has_allowed_match && !retracted_matches.empty()) {
            message = "no non-retracted version of package '" + name + "' satisfies every dependant";
            for (const Requirement& requirement : reqs) {
                const Dependency& dep = *requirement.m_dep;
                message += "\n    " + chain_of(requirement.m_owner) + " requires " + name + " ";
                if (!dep.m_path.empty()) message += "from path '" + dep.m_path.generic_string() + "'";
                else message += "'" + (dep.m_version.empty() ? std::string("*") : dep.m_version) + "'";
            }
            message += "\n  retracted/yanked:";
            for (size_t i = 0; i < retracted_matches.size(); ++i) {
                const Candidate& c = *retracted_matches[i];
                message += std::string(i == 0 ? " " : ", ") + (c.m_version ? c.m_version->to_string() : std::string("unversioned"));
                if (c.m_retracted) message += " (retracted by " + name + " " + c.m_retracted_by + " for '" + c.m_retract_spec + "')";
                else if (c.m_yanked) message += " (yanked)";
            }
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
            if (list[i].m_retracted) message += " [retracted by " + list[i].m_retracted_by + "]";
            else if (list[i].m_yanked) message += " [yanked]";
        }
    }
    m_failed.insert(name);
    m_failures[name] = message;
    const Dependency* at = reqs.empty() ? nullptr : root_dependency(reqs.front(), name);
    if (!m_reported.insert("fail:" + name + "\n" + message).second) return;   // the packages may be chosen again (enable_features)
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
            return allowed_if_retracted(name, candidate) && fetched_as_asked(candidate, reqs) &&
                   std::ranges::all_of(reqs, [&](const Requirement& r) { return satisfies(candidate, *r.m_dep); });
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

void Resolver::warn_retracted(const Resolution& result) {
    for (const auto& [name, package] : result.m_packages) {
        if (!package.m_retracted && !package.m_yanked) continue;
        if (!m_reported.insert("retract:" + name + "@" + package.m_version).second) continue;
        std::string file;
        for (const LockFile& lock : m_locks) {
            if (lock.m_entries.contains(name)) {
                file = lock.m_file.string();
                break;
            }
        }
        if (file.empty() && !m_locks.empty()) file = m_locks.front().m_file.string();
        if (package.m_retracted) {
            report_at(m_diag, Severity::Warning, file, 1, 1,
                      "package '" + name + "' " + package.m_version + " is retracted by " + name + " " + package.m_retracted_by +
                          " (matches '" + package.m_retract_spec + "'); run `foolc --update-lock=" + name + "` to move off it");
        } else {
            report_at(m_diag, Severity::Warning, file, 1, 1,
                      "package '" + name + "' " + package.m_version + " is yanked; run `foolc --update-lock=" + name + "` to move off it");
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
        package.m_retracted = candidate.m_retracted;
        package.m_yanked = candidate.m_yanked;
        package.m_retracted_by = candidate.m_retracted_by;
        package.m_retract_spec = candidate.m_retract_spec;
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
                package.m_ref = git_ref(*requirement.m_dep);
                break;
            }
        }
        if (const auto locked = m_locked_versions.find(choice.m_name); locked != m_locked_versions.end() && !package.m_version.empty()) {
            package.m_locked = locked->second.to_string() == package.m_version;
        }
        for (const Dependency& dep : candidate.m_manifest->m_dependencies) {
            if (!active(*candidate.m_manifest, false, dep)) continue;
            package.m_dependencies.push_back(dep.m_name);
            if (dep.m_kind == DependencyKind::Build) package.m_build_dependencies.insert(dep.m_name);
        }
        std::ranges::sort(package.m_dependencies);
        package.m_dependencies.erase(std::ranges::unique(package.m_dependencies).begin(), package.m_dependencies.end());
        result.m_packages.emplace(choice.m_name, std::move(package));
    }
    return result;
}

bool Resolver::active(const Manifest& owner, bool is_root, const Dependency& dep, std::string* why, bool for_build) const {
    const auto refuse = [&](std::string reason) {
        if (why != nullptr) *why = std::move(reason);
        return false;
    };
    if (dep.m_kind == DependencyKind::Dev && !is_root) return refuse("a dev-dependency of '" + owner.m_name + "', for its own tests only");
    const auto listed = [](const std::vector<std::string>& list, std::string_view value) {
        return list.empty() || value.empty() || std::ranges::find(list, value) != list.end();
    };
    const auto joined = [](const std::vector<std::string>& list) {
        std::string out;
        for (const std::string& item : list) out += (out.empty() ? "" : ", ") + item;
        return out;
    };
    const std::string_view target_os = manifest_os(m_options.m_os);
    if (for_build && !listed(dep.m_os, target_os)) return refuse("only for " + joined(dep.m_os) + " (this build is for " + std::string(target_os) + ")");
    if (for_build && !listed(dep.m_arch, m_options.m_arch)) return refuse("only for " + joined(dep.m_arch) + " (this build is for " + m_options.m_arch + ")");
    if (dep.m_optional && !m_enabled.contains({folder_key(owner.m_dir), dep.m_name})) {
        return refuse("optional and off (a feature of '" + (owner.m_name.empty() ? std::string("the project") : owner.m_name) +
                      "' turns it on with requires = [\"dep:" + dep.m_name + "\"])");
    }
    return true;
}

bool Resolver::enable_features(Resolution& result) {
    // What every manifest of the build asks of each package (the roots and the chosen packages): one set per package, as Cargo
    // unifies features, so a package is built once with all of them. A dependency asks for the package's defaults unless it
    // says `default_features = false`; a feature that is on asks for what its `dep:x` and `x/f` name. Repeated until nothing
    // more is asked, since a package's features can ask for others.
    std::map<std::string, std::set<std::string>> asked;   // package -> features asked of it
    std::vector<std::set<std::string>> root_asked(m_roots.size());
    bool enabled_more = false;
    for (size_t i = 0; i < m_roots.size(); ++i) root_asked[i].insert(m_roots[i]->m_default_features.begin(), m_roots[i]->m_default_features.end());
    for (const std::string& request : m_options.m_features) {   // a profile's `features`
        const size_t slash = request.find('/');
        bool known = false;
        if (slash == std::string::npos) {
            for (size_t i = 0; i < m_roots.size(); ++i) {
                if (m_roots[i]->find_feature(request) != nullptr && root_asked[i].insert(request).second) known = true;
                else if (m_roots[i]->find_feature(request) != nullptr) known = true;
            }
        } else if (const ResolvedPackage* package = result.find(request.substr(0, slash))) {
            known = m_manifest_of(package->m_root).find_feature(request.substr(slash + 1)) != nullptr;
            if (known) asked[package->m_name].insert(request.substr(slash + 1));
        }
        if (!known && m_reported.insert("profile-feature:" + request).second) {
            m_diag.error(SourceSpan{}, "L0102", m_options.m_features_source + " turns on the feature '" + request +
                                       "', which " + (slash == std::string::npos ? std::string("the project does not declare")
                                                                                 : "is not a feature of a package in the build"));
        }
    }
    const auto ask_dependencies = [&](const Manifest& owner, bool is_root, const std::set<std::string>& owner_on, bool& changed) {
        for (const Dependency& dep : owner.m_dependencies) {
            if (!active(owner, is_root, dep, nullptr, true)) continue;
            const ResolvedPackage* package = result.find(dep.m_name);
            if (package == nullptr) continue;
            const Manifest& target = m_manifest_of(package->m_root);
            std::set<std::string>& on = asked[dep.m_name];
            if (dep.m_default_features) {
                for (const std::string& feature : target.m_default_features) changed |= on.insert(feature).second;
            }
            for (const std::string& feature : dep.m_features) {
                if (target.find_feature(feature) != nullptr) {
                    changed |= on.insert(feature).second;
                    continue;
                }
                if (!m_reported.insert("feature:" + dep.m_file + ":" + std::to_string(dep.m_line) + ":" + feature).second) continue;
                std::string known;
                for (const Feature& declared : target.m_features) known += (known.empty() ? "" : ", ") + declared.m_name;
                report_at(m_diag, Severity::Error, dep.m_file, dep.m_line, dep.m_column,
                          "the package '" + dep.m_name + "' has no feature '" + feature + "' (" +
                              (known.empty() ? std::string("it declares none") : "its features: " + known) + ")", "L0084");
            }
        }
        // the links of its features that are on: `dep:kit` turns on an optional dependency, `kit/tls` a dependency's feature
        for (const std::string& name : owner.with_required(owner_on)) {
            for (const std::string& required : owner.find_feature(name)->m_requires) {
                const size_t slash = required.find('/');
                const bool dep_link = required.starts_with("dep:");
                if (!dep_link && slash == std::string::npos) continue;
                const std::string dep_name = dep_link ? required.substr(4) : required.substr(0, slash);
                const Dependency* dep = owner.find_dependency(dep_name);
                if (dep == nullptr) continue;   // reported when the manifest was read
                if (dep->m_optional && m_enabled.insert({folder_key(owner.m_dir), dep_name}).second) enabled_more = true;
                if (dep_link || !active(owner, is_root, *dep, nullptr, true)) continue;
                const ResolvedPackage* package = result.find(dep_name);
                if (package == nullptr) continue;
                const std::string feature = required.substr(slash + 1);
                if (m_manifest_of(package->m_root).find_feature(feature) == nullptr) {
                    if (m_reported.insert("link:" + folder_key(owner.m_dir) + ":" + required).second) {
                        report_at(m_diag, Severity::Error, (owner.m_dir / "fool.toml").string(), 1, 1,
                                  "feature '" + name + "' requires '" + required + "', but the package '" + dep_name + "' has no feature '" +
                                      feature + "'", "L0084");
                    }
                    continue;
                }
                changed |= asked[dep_name].insert(feature).second;
            }
        }
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 0; i < m_roots.size(); ++i) ask_dependencies(*m_roots[i], true, root_asked[i], changed);
        for (const auto& [name, package] : result.m_packages) {
            const std::set<std::string> on = asked[name];   // a copy: asking may add to the map
            ask_dependencies(m_manifest_of(package.m_root), false, on, changed);
        }
    }
    for (auto& [name, package] : result.m_packages) {
        if (const auto it = asked.find(name); it != asked.end()) package.m_features = m_manifest_of(package.m_root).with_required(it->second);
    }
    for (size_t i = 0; i < m_roots.size(); ++i) result.m_root_features[m_roots[i]->m_name] = m_roots[i]->with_required(root_asked[i]);
    return enabled_more;
}

void Resolver::record_absent(Resolution& result) const {
    const auto record = [&](const Manifest& owner, bool is_root) {
        std::set<std::string> present;   // a name written twice (in [dependencies] and, optional, in [dev-dependencies]) is in when one is
        for (const Dependency& dep : owner.m_dependencies) {
            if (active(owner, is_root, dep, nullptr, true)) present.insert(dep.m_name);
        }
        for (const Dependency& dep : owner.m_dependencies) {
            std::string why;
            if (!present.contains(dep.m_name) && !active(owner, is_root, dep, &why, true)) result.m_absent[folder_key(owner.m_dir)].emplace(dep.m_name, why);
        }
    };
    for (const Manifest* root : m_roots) record(*root, true);
    for (const auto& [name, package] : result.m_packages) record(m_manifest_of(package.m_root), false);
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
    const auto ask = [&](const Manifest& manifest, bool is_root) {
        for (const Dependency& dep : manifest.m_dependencies) {
            if (dep.m_options.empty() || !active(manifest, is_root, dep, nullptr, true)) continue;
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
    for (const Manifest* root : m_roots) ask(*root, true);
    for (const auto& [name, package] : result.m_packages) ask(m_manifest_of(package.m_root), false);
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
            if (unlocked(name)) continue;
            const ResolvedPackage* package = result.find(name);
            if (package == nullptr || entry.m_commit.empty() || package->m_commit.empty() || package->m_commit == entry.m_commit) continue;
            if (package->m_version != entry.m_version) continue;
            report_at(m_diag, Severity::Warning, file, 1, 1,
                      "package '" + name + "' is locked at commit " + entry.m_commit + ", but the installed checkout in '" +
                      package->m_root.generic_string() + "' is at " + package->m_commit);
        }
        if (!root.m_has_manifest || (root.m_dependencies.empty() && !lock.m_exists)) continue;
        if (!result.m_failures.empty() || m_gave_up) continue;

        // what the project reaches, and how: through `[dependencies]`, a dev-dependency or a build dependency (what those need
        // is reached the same way; a package's own build dependencies are reached as `build`)
        std::map<std::string, std::set<std::string>> reached;
        std::vector<std::pair<std::string, std::string>> queue;
        for (const Dependency& dep : root.m_dependencies) {
            if (active(root, true, dep)) queue.emplace_back(dep.m_name, std::string(Manifest::kind_name(dep.m_kind)));
        }
        while (!queue.empty()) {
            const auto [name, kind] = queue.back();
            queue.pop_back();
            const ResolvedPackage* package = result.find(name);
            if (package == nullptr || !reached[name].insert(kind).second) continue;
            for (const std::string& dep : package->m_dependencies) {
                queue.emplace_back(dep, package->m_build_dependencies.contains(dep) ? std::string("build") : kind);
            }
        }
        std::erase_if(reached, [&](const auto& item) { return result.find(item.first) == nullptr; });
        std::map<std::string, LockEntry> entries;
        for (const auto& [name, kinds] : reached) {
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
            // Taken from what `fool` fetched, not from fool.toml: after an edit without `fool install` the lock keeps the old ref.
            if (package.m_source == "git" && std::ranges::contains(fetched_source(package.m_root), package.m_ref)) entry.m_ref = package.m_ref;
            entry.m_dependencies = package.m_dependencies;
            if (!kinds.contains("normal")) entry.m_kinds = kinds;
            if (package.m_source != "path") check_checksum(root, lock, package, entry);
            entries.emplace(name, std::move(entry));
        }
        const std::string text = render_lock(entries);
        // A checkout may have turned the line ends into CRLF; that is not a change.
        std::string old_text = lock.m_text;
        std::erase(old_text, '\r');
        if (lock.m_exists && text == old_text) continue;
        const bool updating = m_options.m_update_lock || !m_options.m_update.empty();
        if (lock.m_exists && !updating) explain_relock(file, lock.m_entries, entries);
        if (m_options.m_locked) {
            report_at(m_diag, Severity::Error, file, 1, 1,
                      lock.m_exists ? "fool.lock is out of date with fool.toml and the installed packages (--locked); run foolc without --locked to update it"
                                    : "fool.lock is missing (--locked); run foolc without --locked to write it", "L0097");
            continue;
        }
        if (updating) report_updates(file, lock.m_entries, entries, result);
        std::ofstream out(lock.m_file, std::ios::binary | std::ios::trunc);
        out << text;
        if (!out) report_at(m_diag, Severity::Warning, file, 1, 1, "cannot write fool.lock");
    }
}

Resolution Resolver::run() {
    for (const Manifest* root : m_roots) {
        // checked before anything else, so an old foolc names the version it lacks instead of reporting what it cannot read
        if (!root->m_fool.empty() && !version_matches(root->m_fool, compiler_version())) {
            report_at(m_diag, Severity::Error, (root->m_dir / (root->m_fool_origin == 1 ? "overwrite.toml" : "fool.toml")).string(),
                      root->m_fool_line, root->m_fool_column,
                      std::string(root->m_name.empty() ? "this project" : "'" + root->m_name + "'") + " needs foolc " + root->m_fool +
                          " (this is " + std::string(compiler_version()) + "); install a newer foolc", "L0105");
        }
        m_global_folders.push_back(root->packages_dir());
        m_global_folders.insert(m_global_folders.end(), root->m_collections.begin(), root->m_collections.end());
        for (const Dependency& dep : root->m_dependencies) {
            if (dep.m_path_from_overwrite && !dep.m_path.empty()) m_overrides.emplace(dep.m_name, &dep);
        }
        m_locks.push_back(read_lock(*root, m_diag));
        for (const auto& [name, entry] : m_locks.back().m_entries) {
            if (entry.m_version.empty()) continue;
            if (std::optional<Version> parsed = parse_version(entry.m_version)) m_locked_versions.emplace(name, std::move(*parsed));
        }
    }
    if (!m_options.m_precise.empty()) m_precise_version = parse_version(m_options.m_precise);
    Resolution result;
    // Features can turn on optional dependencies, whose packages bring features of their own: choose, turn the features on, and
    // choose again while that adds a dependency (each round only adds, so this ends; the bound only stops a bad graph).
    for (int round = 0;; ++round) {
        if (!solve()) {
            if (m_gave_up && m_reported.insert("gave-up").second) {
                m_diag.error(SourceSpan{}, "L0097", "package resolution gave up after " + std::to_string(kMaxSteps) +
                                           " steps; the conflicts below come from a simpler pass");
            }
            greedy();
        }
        result = build_result();
        if (!enable_features(result) || round == 16) break;
        m_stack.clear();
        m_chosen.clear();
        m_failed.clear();
        m_failures.clear();
        m_steps = 0;
        m_gave_up = false;
    }
    warn_overrides();
    warn_retracted(result);
    for (const std::string& name : m_options.m_update) {
        if (result.find(name) == nullptr && result.failure(name) == nullptr) {
            m_diag.error(SourceSpan{}, "L0097", "--update-lock=" + name + ": '" + name + "' is not a package of this build");
        }
    }
    record_absent(result);
    choose_options(result);
    write_locks(result);
    return result;
}

}  // namespace

void Resolver::check_checksum(const Manifest& root, const LockFile& lock, const ResolvedPackage& package, LockEntry& entry) {
    const fs::path cache = root.m_dir / ".fool_build" / "checksums" / (package.m_name + ".sums");
    const FileSums accepted = read_sums(cache);
    const FileSums now = hash_files(package.m_root, accepted);
    entry.m_checksum = checksum_of(now);
    const auto old = lock.m_entries.find(package.m_name);
    const bool same_copy = old != lock.m_entries.end() && old->second.m_version == entry.m_version && old->second.m_source == entry.m_source;
    if (same_copy && old->second.m_checksum.empty() && m_options.m_locked) {
        entry.m_checksum.clear();   // a lock written before checksums is still valid; it gains them when it is written
        return;
    }
    if (same_copy && !old->second.m_checksum.empty() && old->second.m_checksum != entry.m_checksum && !unlocked(package.m_name)) {
        // the installed copy is not the one the lock recorded: someone edited it, or a different copy has the same version
        std::string changed;
        std::string added;
        std::string removed;
        const auto add = [](std::string& list, const std::string& path) { list += (list.empty() ? "" : ", ") + path; };
        if (checksum_of(accepted) == old->second.m_checksum) {
            for (const auto& [path, sum] : now) {
                const auto before = accepted.find(path);
                if (before == accepted.end()) add(added, path);
                else if (before->second.m_hash != sum.m_hash) add(changed, path);
            }
            for (const auto& [path, sum] : accepted) {
                if (!now.contains(path)) add(removed, path);
            }
        }
        std::string what;
        if (!changed.empty()) what += "; changed: " + changed;
        if (!added.empty()) what += "; added: " + added;
        if (!removed.empty()) what += "; removed: " + removed;
        if (what.empty()) what = "; its files differ from the copy that was locked";
        report_at(m_diag, Severity::Error, lock.m_file.string(), 1, 1,
                  "package '" + package.m_name + "' " + (entry.m_version.empty() ? std::string() : entry.m_version + " ") + "in '" +
                      package.m_root.generic_string() + "' does not match its checksum in fool.lock" + what +
                      ". Undo the change, or accept it with `foolc --update-lock=" + package.m_name + "`", "L0107");
        entry.m_checksum = old->second.m_checksum;   // the lock keeps what it recorded
        return;
    }
    if (checksum_of(accepted) != entry.m_checksum) write_sums(cache, now);
}

void Resolver::report_updates(const std::string& file, const std::map<std::string, LockEntry>& before,
                              const std::map<std::string, LockEntry>& after, const Resolution& result) {
    // `kit 1.4.0 -> 1.5.1`, and for a package that moved only because an updated one needs it, `(required by kit)`
    std::set<std::string> names;
    for (const auto& [name, entry] : before) names.insert(name);
    for (const auto& [name, entry] : after) names.insert(name);
    const auto shown = [](const LockEntry& entry) { return entry.m_version.empty() ? std::string("unversioned") : entry.m_version; };
    for (const std::string& name : names) {
        const auto old = before.find(name);
        const auto now = after.find(name);
        if (old != before.end() && now != after.end() && old->second.m_version == now->second.m_version) continue;
        std::string line = name + " " + (old == before.end() ? std::string("(new)") : shown(old->second)) + " -> " +
                           (now == after.end() ? std::string("(removed)") : shown(now->second));
        if (!m_options.m_update.empty() && !unlocked(name)) {
            std::string by;
            for (const auto& [owner, package] : result.m_packages) {
                if (std::ranges::find(package.m_dependencies, name) == package.m_dependencies.end()) continue;
                if (by.empty() || unlocked(owner)) by = owner;
            }
            if (!by.empty()) line += " (required by " + by + ")";
        }
        report_at(m_diag, Severity::Note, file, 1, 1, "updated " + line);
    }
}

void Resolver::explain_relock(const std::string& file, const std::map<std::string, LockEntry>& before,
                              const std::map<std::string, LockEntry>& after) {
    for (const auto& [name, now] : after) {
        const auto old = before.find(name);
        if (old == before.end() || old->second.m_version == now.m_version || old->second.m_version.empty()) continue;
        const std::optional<Version> locked = parse_version(old->second.m_version);
        if (!locked) continue;
        const std::vector<Requirement> reqs = requirements(name);
        std::string why;
        for (const Requirement& requirement : reqs) {
            const Dependency& dep = *requirement.m_dep;
            if (dep.m_path.empty() && !dep.m_requirement.matches(*locked)) {
                why = "which does not satisfy '" + dep.m_version + "' required by " + chain_of(requirement.m_owner);
                break;
            }
        }
        if (why.empty()) {
            const std::vector<Candidate> list = candidates(name, reqs);
            const bool installed = std::ranges::any_of(list, [&](const Candidate& c) { return c.m_version && *c.m_version == *locked; });
            why = installed ? "which the other requirements ruled out" : "which is not installed";
        }
        report_at(m_diag, Severity::Note, file, 1, 1, "fool.lock had " + name + " " + old->second.m_version + ", " + why + ": it is now " +
                                                      (now.m_version.empty() ? std::string("unversioned") : now.m_version));
    }
}

const std::string* Resolution::absent(const fs::path& owner_dir, const std::string& name) const {
    const auto owner = m_absent.find(folder_key(owner_dir));
    if (owner == m_absent.end()) return nullptr;
    const auto it = owner->second.find(name);
    return it == owner->second.end() ? nullptr : &it->second;
}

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
