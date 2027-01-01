/**
 * @file GitFetch.cpp
 * @brief System-`git` fetcher for PK3 git dependencies (`fool install` / `fool update`).
 */

module;

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

module fool.git_fetch;

import fool.diagnostics;
import fool.manifest;
import fool.platform;
import fool.resolve;
import fool.toml;

namespace fool::cli {

namespace {

namespace fs = std::filesystem;

std::string read_file_text(const fs::path& path) {
    std::string out;
    platform::read_file(path, out, std::size_t{1} << 20);
    return out;
}

std::string to_lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string first_meaningful_line(std::string_view text) {
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (!line.empty() && !line.starts_with("Cloning into") && !line.starts_with("Note: switching") &&
            !line.starts_with("You are in 'detached HEAD'")) {
            return std::string(line);
        }
        start = end + 1;
    }
    return {};
}

struct GitOutput {
    bool m_started{false};
    int m_status{0};
    std::string m_stdout;
    std::string m_stderr;
    std::string m_error;
};

fs::path make_temp_file(const std::string& prefix) {
    static std::random_device random;
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec);
    for (int i = 0; i < 64; ++i) {
        fs::path path = base / (prefix + "-" + std::to_string(random()) + ".log");
        if (!fs::exists(path, ec)) return path;
    }
    return base / (prefix + ".log");
}

GitOutput run_git(const std::vector<std::string>& args, const fs::path& cwd = {}) {
    std::vector<std::string> argv;
    argv.reserve(args.size() + 1);
    argv.emplace_back("git");
    argv.insert(argv.end(), args.begin(), args.end());

    // Inside a git hook these variables name the repository of the hook: git would fetch and check out there, whatever -C says.
    std::vector<platform::EnvironmentChange> env;
    for (const char* name : {"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR", "GIT_OBJECT_DIRECTORY",
                             "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_NAMESPACE", "GIT_PREFIX", "GIT_SHALLOW_FILE"}) {
        env.push_back({name, std::nullopt});
    }
    env.push_back({"GIT_TERMINAL_PROMPT", "0"});
    env.push_back({"LC_ALL", "C"});   // describe_git_error reads the English messages
    const fs::path err_file = make_temp_file("fool-git-err");
    const fs::path out_file = make_temp_file("fool-git-out");
    const platform::ProcessResult res = platform::run_process(argv, cwd, env, out_file, err_file);

    GitOutput out;
    out.m_started = res.m_started;
    out.m_status = res.m_status;
    out.m_error = res.m_error;
    out.m_stdout = read_file_text(out_file);
    out.m_stderr = read_file_text(err_file);

    std::error_code ec;
    fs::remove(err_file, ec);
    fs::remove(out_file, ec);
    return out;
}

std::string describe_git_error(const Dependency& dep, const GitOutput& out) {
    if (!out.m_started) {
        return "cannot fetch git dependency '" + dep.m_name + "': 'git' was not found on PATH (install Git and retry)";
    }
    const std::string lower = to_lower(out.m_stderr);
    const std::string ref = !dep.m_tag.empty() ? "tag '" + dep.m_tag + "'"
                          : !dep.m_branch.empty() ? "branch '" + dep.m_branch + "'"
                          : !dep.m_rev.empty() ? "commit '" + dep.m_rev + "'"
                          : "default branch";

    if (lower.find("not found in upstream") != std::string::npos ||
        (lower.find("remote branch") != std::string::npos && lower.find("not found") != std::string::npos) ||
        lower.find("couldn't find remote ref") != std::string::npos ||
        lower.find("could not find remote ref") != std::string::npos ||
        (lower.find("pathspec") != std::string::npos && lower.find("did not match") != std::string::npos) ||
        lower.find("reference is not a tree") != std::string::npos ||
        lower.find("does not take a path argument") != std::string::npos ||   // `checkout --detach <unknown commit>`
        lower.find("not a valid object name") != std::string::npos) {
        return "cannot fetch '" + dep.m_name + "' from '" + dep.m_git + "': " + ref +
               " was not found (check the spelling in fool.toml)";
    }
    if (lower.find("could not resolve host") != std::string::npos ||
        lower.find("unable to access") != std::string::npos ||
        lower.find("failed to connect") != std::string::npos ||
        lower.find("connection refused") != std::string::npos ||
        lower.find("connection timed out") != std::string::npos ||
        lower.find("network is unreachable") != std::string::npos ||
        lower.find("repository not found") != std::string::npos ||
        lower.find("authentication failed") != std::string::npos ||
        lower.find("does not appear to be a git repository") != std::string::npos ||
        lower.find("could not read from remote repository") != std::string::npos) {
        return "cannot fetch '" + dep.m_name + "' from '" + dep.m_git +
               "': could not reach repository (check your network connection, URL, and credentials)";
    }
    const std::string detail = first_meaningful_line(out.m_stderr);
    return "cannot fetch '" + dep.m_name + "' from '" + dep.m_git + "'" +
           (detail.empty() ? "" : ": " + detail) + " (check the repository URL and ref in fool.toml)";
}

struct LockedGit {
    // 1. Member variables FIRST
    std::string m_version;
    std::string m_git;
    std::string m_commit;
    std::string m_ref;
};

std::map<std::string, LockedGit> read_locked_git(const fs::path& project_dir) {
    std::map<std::string, LockedGit> locked;
    const std::string text = read_file_text(project_dir / "fool.lock");
    if (text.empty()) return locked;
    const toml::ParseResult parsed = toml::parse(text);
    if (!parsed.m_ok) return locked;
    const toml::Value* packages = parsed.m_root.find("package");
    if (packages == nullptr || !packages->is_table()) return locked;
    for (size_t i = 0; i < packages->m_keys.size(); ++i) {
        const toml::Value& item = packages->m_items[i];
        if (!item.is_table()) continue;
        LockedGit entry;
        if (const toml::Value* v = item.find("version"); v != nullptr && v->is_string()) entry.m_version = v->m_string;
        if (const toml::Value* g = item.find("git"); g != nullptr && g->is_string()) entry.m_git = g->m_string;
        if (const toml::Value* c = item.find("commit"); c != nullptr && c->is_string()) entry.m_commit = c->m_string;
        if (const toml::Value* r = item.find("ref"); r != nullptr && r->is_string()) entry.m_ref = r->m_string;
        // fool.lock comes with the project: only a full hash may reach the git command line.
        const bool hash = (entry.m_commit.size() == 40 || entry.m_commit.size() == 64) &&
                          std::ranges::all_of(entry.m_commit, [](unsigned char c) { return std::isxdigit(c) != 0; });
        if (!entry.m_git.empty() && hash) locked.emplace(packages->m_keys[i], std::move(entry));
    }
    return locked;
}

fs::path install_root_of(const Manifest& root) {
    if (root.m_install_local) return root.packages_dir();
    if (!root.m_collections.empty()) return root.m_collections.front();
    return root.packages_dir();
}

/// Whether a feature can turn the optional dependency on. Of the project: its default features and those of its profiles. Who uses
/// a package decides its features, so there every feature counts.
bool may_be_on(const Manifest& manifest, bool is_root, const Dependency& dep) {
    if (!dep.m_optional) return true;
    std::set<std::string> asked;
    if (is_root) {
        asked.insert(manifest.m_default_features.begin(), manifest.m_default_features.end());
        for (const std::string_view builtin : {"debug", "release"}) {
            if (const std::optional<Profile> profile = manifest.profile(builtin)) asked.insert(profile->m_features.begin(), profile->m_features.end());
        }
        for (const Profile& declared : manifest.m_profiles) {
            if (const std::optional<Profile> profile = manifest.profile(declared.m_name)) asked.insert(profile->m_features.begin(), profile->m_features.end());
        }
    } else {
        for (const Feature& feature : manifest.m_features) asked.insert(feature.m_name);
    }
    for (const std::string& name : manifest.with_required(asked)) {
        if (std::ranges::contains(manifest.find_feature(name)->m_requires, "dep:" + dep.m_name)) return true;
    }
    return false;
}

/// The URL for git: a relative path is taken from the folder of the fool.toml that names it, not from the current folder.
std::string url_for_git(const Dependency& dep, const fs::path& manifest_dir) {
    if (!dep.m_git.starts_with("./") && !dep.m_git.starts_with("../")) return dep.m_git;
    std::error_code ec;
    return fs::absolute(manifest_dir / dep.m_git, ec).lexically_normal().generic_string();
}

struct Source {
    // 1. Member variables FIRST
    std::string m_url;
    std::vector<std::string> m_refs;
};

/// Before the commit that `fool` checked out, among the refs of `.git/fool-source`.
constexpr std::string_view kFetchedCommit = "commit:";

/// `.git/fool-source` marks a checkout `fool` installed: the URL, then its commit (`commit:<hash>`) and the refs that led to it.
Source read_source(const fs::path& folder) {
    Source source;
    std::istringstream lines(read_file_text(folder / ".git" / "fool-source"));
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (source.m_url.empty()) source.m_url = line;
        else if (!line.empty()) source.m_refs.push_back(line);
    }
    return source;
}

void mark_source(const fs::path& folder, const Dependency& dep) {
    Source source = read_source(folder);
    if (source.m_url != dep.m_git) source = Source{dep.m_git, {}};
    const std::string ref = git_ref(dep);
    if (std::ranges::contains(source.m_refs, ref)) return;
    source.m_refs.push_back(ref);
    std::ofstream out(folder / ".git" / "fool-source", std::ios::binary | std::ios::trunc);
    out << source.m_url << '\n';
    for (const std::string& item : source.m_refs) out << item << '\n';
}

/// Only a checkout that `fool` made (from any URL), still at the commit `fool` fetched and with nothing changed in it, may be
/// deleted. The package's build folder is foolc's, not a change.
bool may_replace(const fs::path& folder) {
    const Source source = read_source(folder);
    if (source.m_url.empty() || !std::ranges::contains(source.m_refs, std::string(kFetchedCommit) + git_commit_of(folder))) return false;
    const GitOutput status = run_git({"-C", folder.string(), "status", "--porcelain", "--", ".", ":(exclude).fool_build"});
    return status.m_started && status.m_status == 0 && status.m_stdout.empty();
}

fs::path make_staging_dir(const fs::path& parent, std::string_view name) {
    static std::random_device random;
    std::error_code ec;
    fs::create_directories(parent, ec);
    for (int i = 0; i < 64; ++i) {
        fs::path dir = parent / (".fool-tmp-" + std::string(name) + "-" + std::to_string(random()));
        if (!fs::exists(dir, ec)) return dir;
    }
    return parent / (".fool-tmp-" + std::string(name));
}

/// The installed folder of the dependency (`name@version` or `name`) that is at `commit` and that `fool` did not fetch from another URL.
fs::path find_installed_at_commit(const std::vector<fs::path>& search_roots, const Dependency& dep, std::string_view commit,
                                  std::string_view version) {
    std::error_code ec;
    const auto matches = [&](const fs::path& dir) {
        if (commit.empty() || !git_commit_of(dir).starts_with(commit)) return false;
        const std::string url = read_source(dir).m_url;
        return url.empty() || url == dep.m_git;
    };
    for (const fs::path& root : search_roots) {
        if (!fs::is_directory(root, ec)) continue;
        std::vector<fs::path> candidates;
        if (!version.empty()) candidates.push_back(root / (dep.m_name + "@" + std::string(version)));
        candidates.push_back(root / dep.m_name);
        for (const fs::path& dir : candidates) {
            if (!fs::is_directory(dir, ec)) continue;
            if (matches(dir)) return dir;
        }
        // Also scan any `name@*` folder if version is unknown.
        if (version.empty() && !commit.empty()) {
            const std::string prefix = dep.m_name + "@";
            for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
                if (!it->is_directory(ec)) continue;
                if (it->path().filename().string().starts_with(prefix) && matches(it->path())) return it->path();
            }
        }
    }
    return {};
}

/// `.git/HEAD` names a branch (git checked out a branch, not a tag or a commit).
bool on_branch(const fs::path& folder) { return read_file_text(folder / ".git" / "HEAD").starts_with("ref: "); }

bool fetch_exact_commit(const std::string& url, const std::string& commit, const fs::path& staging, GitOutput& last_out) {
    const auto git = [&](const std::vector<std::string>& args) {
        last_out = run_git(args);
        return last_out.m_started && last_out.m_status == 0;
    };
    const auto checkout = [&] {
        return git({"-C", staging.string(), "-c", "advice.detachedHead=false", "checkout", "-q", "--detach", commit});
    };
    std::error_code ec;
    fs::remove_all(staging, ec);
    // A server gives a single commit by its full hash only; the length of the hash tells the repository's format.
    if (commit.size() == 40 || commit.size() == 64) {
        if (git({"init", "-q", commit.size() == 64 ? "--object-format=sha256" : "--object-format=sha1", staging.string()}) &&
            git({"-C", staging.string(), "remote", "add", "origin", "--", url}) &&
            git({"-C", staging.string(), "fetch", "-q", "--depth", "1", "origin", commit}) && checkout()) {
            return true;
        }
        if (!last_out.m_started) return false;
        fs::remove_all(staging, ec);
    }
    // A short hash, or a server that refuses: the whole history, with the commits that only a tag reaches.
    if (!git({"clone", "-q", "--no-checkout", "--", url, staging.string()}) || !checkout()) return false;
    if (git_commit_of(staging).starts_with(to_lower(commit))) return true;
    last_out.m_status = 1;   // a branch or tag with that name, not a commit
    last_out.m_stderr = "reference is not a tree";
    return false;
}

bool clone_into_staging(const Dependency& dep, const std::string& url, const std::string& locked_commit, const fs::path& staging,
                        GitOutput& last_out) {
    if (!dep.m_rev.empty()) return fetch_exact_commit(url, dep.m_rev, staging, last_out);
    // Locked branch or default branch: keep pinned to the locked commit unless updating.
    if (!locked_commit.empty() && dep.m_tag.empty()) return fetch_exact_commit(url, locked_commit, staging, last_out);

    std::vector<std::string> clone{"-c", "advice.detachedHead=false", "clone", "--depth", "1", "--single-branch"};
    const std::string& name = !dep.m_tag.empty() ? dep.m_tag : dep.m_branch;
    if (!name.empty()) clone.insert(clone.end(), {"--branch", name});
    clone.insert(clone.end(), {"--", url, staging.string()});
    last_out = run_git(clone);
    if (!last_out.m_started || last_out.m_status != 0) return false;

    // `clone --branch` takes a branch or a tag, the branch first when both have the name.
    if (!dep.m_tag.empty() && on_branch(staging)) {
        last_out = run_git({"-C", staging.string(), "fetch", "-q", "--depth", "1", "origin", "refs/tags/" + dep.m_tag});
        if (!last_out.m_started || last_out.m_status != 0) return false;
        last_out = run_git({"-C", staging.string(), "checkout", "-q", "--detach", "FETCH_HEAD"});
        if (!last_out.m_started || last_out.m_status != 0) return false;
    } else if (!dep.m_branch.empty() && !on_branch(staging)) {
        last_out.m_status = 1;
        last_out.m_stderr = "could not find remote ref";   // there is only a tag with that name
        return false;
    }
    if (!locked_commit.empty() && git_commit_of(staging) != locked_commit) return fetch_exact_commit(url, locked_commit, staging, last_out);
    return true;
}

}  // namespace

int fetch_git_dependencies(const fs::path& project_dir, const FetchOptions& options) {
    DiagnosticEngine diag;
    const Manifest root = load_manifest(project_dir, diag);
    if (diag.has_errors()) return 1;
    if (!root.m_has_manifest) {
        std::cerr << "fool: no 'fool.toml' found in '" << project_dir.generic_string() << "'\n";
        return 1;
    }

    const fs::path install_root = install_root_of(root);
    std::vector<fs::path> search_roots{root.packages_dir()};
    search_roots.insert(search_roots.end(), root.m_collections.begin(), root.m_collections.end());

    const std::map<std::string, LockedGit> locked = read_locked_git(project_dir);
    std::optional<bool> git_available;
    auto ensure_git = [&](const Dependency& dep) -> bool {
        if (!git_available) {
            const GitOutput check = run_git({"--version"});
            git_available = check.m_started && check.m_status == 0;
        }
        if (!*git_available) {
            std::cerr << "fool: cannot fetch git dependency '" << dep.m_name
                      << "': 'git' was not found on PATH (install Git and retry)\n";
            return false;
        }
        return true;
    };

    std::set<std::string> visited_dirs;
    struct Chosen {
        // 1. Member variables FIRST
        Dependency m_dep;
        std::string m_owner;
        fs::path m_folder;
        bool m_by_root{false};
    };
    std::map<std::string, Chosen> chosen;   // the first to ask for a package by git; the project comes first
    std::map<std::string, Manifest> manifest_cache;
    std::vector<std::pair<fs::path, bool>> queue{{project_dir, true}};  // (dir, is_root)

    std::error_code ec;
    while (!queue.empty()) {
        const auto [dir, is_root] = queue.back();
        queue.pop_back();
        const std::string key = fs::absolute(dir, ec).lexically_normal().generic_string();
        if (!visited_dirs.insert(key).second) continue;

        DiagnosticEngine pkg_diag;
        const Manifest manifest = load_manifest(dir, pkg_diag);
        if (pkg_diag.has_errors()) return 1;

        for (const Dependency& dep : manifest.m_dependencies) {
            if (dep.m_kind == DependencyKind::Dev && !is_root) continue;
            // Dependencies of other systems too: fool.lock is the same on every system, so foolc resolves all of them.
            if (!may_be_on(manifest, is_root, dep)) continue;

            // Path dependencies (and overwrite.toml path overrides) are never fetched; just walk into them.
            if (!dep.m_path.empty()) {
                if (fs::is_directory(dep.m_path, ec)) queue.emplace_back(dep.m_path, false);
                continue;
            }
            if (dep.m_git.empty()) {
                // Local installed/collection dependency: walk into it if present so transitive git deps are found.
                const auto load = [&](const fs::path& folder) -> const Manifest& {
                    const std::string folder_key = fs::absolute(folder, ec).lexically_normal().generic_string();
                    auto it = manifest_cache.find(folder_key);
                    if (it == manifest_cache.end()) {
                        DiagnosticEngine quiet;
                        quiet.set_echo(false);
                        it = manifest_cache.emplace(folder_key, load_manifest(folder, quiet)).first;
                    }
                    return it->second;
                };
                const PackageLocation loc = locate_package(dep.m_name, {&manifest, &root}, load);
                if (!loc.m_root.empty()) queue.emplace_back(loc.m_root, false);
                continue;
            }

            const std::string owner = manifest.m_name.empty() ? dir.generic_string() : manifest.m_name;
            const auto first = chosen.find(dep.m_name);
            if (first != chosen.end()) {
                // The project's own choice wins; otherwise both must mean the same commit, as the build has one copy.
                if (first->second.m_by_root) continue;
                const Source have = read_source(first->second.m_folder);
                const bool same_url = first->second.m_dep.m_git == dep.m_git;
                if (same_url && (git_ref(first->second.m_dep) == git_ref(dep) || std::ranges::contains(have.m_refs, git_ref(dep)))) continue;
                bool same_commit = false;
                if (same_url) {
                    const fs::path staging = make_staging_dir(install_root, dep.m_name);
                    GitOutput out;
                    same_commit = clone_into_staging(dep, url_for_git(dep, dir), {}, staging, out) &&
                                  git_commit_of(staging) == git_commit_of(first->second.m_folder);
                    fs::remove_all(staging, ec);
                }
                if (same_commit) {
                    if (have.m_url == dep.m_git) mark_source(first->second.m_folder, dep);
                    continue;
                }
                std::cerr << "fool: '" << dep.m_name << "' is asked for as " << git_ref(first->second.m_dep) << " of '" << first->second.m_dep.m_git
                          << "' by '" << first->second.m_owner << "' and as " << git_ref(dep) << " of '" << dep.m_git << "' by '" << owner
                          << "'; name the one to use in the project's own [dependencies]\n";
                return 1;
            }
            const auto installed_at = [&](const fs::path& folder) {
                chosen.emplace(dep.m_name, Chosen{dep, owner, folder, is_root});
                queue.emplace_back(folder, false);
            };

            const bool updating = options.m_update_all || options.m_update_names.contains(dep.m_name);
            const auto lock_it = locked.find(dep.m_name);
            // A lock entry for another tag, branch or rev than fool.toml now asks for does not pin anything.
            const bool lock_matches_url = lock_it != locked.end() && lock_it->second.m_git == dep.m_git &&
                                          (lock_it->second.m_ref.empty() || lock_it->second.m_ref == git_ref(dep));
            const std::string locked_commit = (!updating && lock_matches_url) ? lock_it->second.m_commit : std::string();
            const std::string locked_version = (!updating && lock_matches_url) ? lock_it->second.m_version : std::string();

            const std::string wanted_commit = !dep.m_rev.empty() ? to_lower(dep.m_rev) : locked_commit;
            if (!updating && !wanted_commit.empty()) {
                if (const fs::path existing = find_installed_at_commit(search_roots, dep, wanted_commit, dep.m_rev.empty() ? locked_version : std::string());
                    !existing.empty()) {
                    if (read_source(existing).m_url == dep.m_git) mark_source(existing, dep);
                    std::cout << "fool: " << dep.m_name << " already installed at " << wanted_commit.substr(0, 12) << " ("
                              << existing.generic_string() << ")\n";
                    installed_at(existing);
                    continue;
                }
            }

            if (!ensure_git(dep)) return 1;

            const fs::path staging = make_staging_dir(install_root, dep.m_name);
            GitOutput last_out;
            if (!clone_into_staging(dep, url_for_git(dep, dir), locked_commit, staging, last_out)) {
                fs::remove_all(staging, ec);
                std::cerr << "fool: " << describe_git_error(dep, last_out) << "\n";
                return 1;
            }

            DiagnosticEngine fetched_diag;
            const Manifest fetched = load_manifest(staging, fetched_diag);
            if (fetched_diag.has_errors()) {
                fs::remove_all(staging, ec);
                std::cerr << "fool: fetched '" << dep.m_name << "' from '" << dep.m_git
                          << "', but its fool.toml has errors\n";
                return 1;
            }

            if (!fetched.m_name.empty() && fetched.m_name != dep.m_name) {
                fs::remove_all(staging, ec);
                std::cerr << "fool: '" << dep.m_name << "' from '" << dep.m_git << "' has package name '" << fetched.m_name
                          << "' in its fool.toml; the names must match\n";
                return 1;
            }
            if (!fetched.m_version.empty() && !std::ranges::all_of(fetched.m_version, [](unsigned char c) {
                    return std::isalnum(c) != 0 || c == '.' || c == '-' || c == '+';
                })) {
                fs::remove_all(staging, ec);
                std::cerr << "fool: '" << dep.m_name << "' from '" << dep.m_git << "' has a version that cannot name a folder: '"
                          << fetched.m_version << "'\n";
                return 1;
            }
            const std::string new_commit = git_commit_of(staging);
            mark_source(staging, dep);
            std::ofstream(staging / ".git" / "fool-source", std::ios::binary | std::ios::app) << kFetchedCommit << new_commit << '\n';

            const std::string folder_name = fetched.m_version.empty() ? dep.m_name : dep.m_name + "@" + fetched.m_version;
            const fs::path dest = install_root / folder_name;

            if (fs::exists(dest, ec)) {
                const std::string old_commit = git_commit_of(dest);
                const Source existing_source = read_source(dest);
                // A hand-placed folder has no mark (its version is all there is to check); a checkout fool made from
                // another URL is not up to date even when its commit matches.
                if (!new_commit.empty() && old_commit == new_commit &&
                    (existing_source.m_url.empty() || existing_source.m_url == dep.m_git)) {
                    fs::remove_all(staging, ec);
                    if (existing_source.m_url == dep.m_git) mark_source(dest, dep);
                    std::cout << "fool: " << dep.m_name << " is up to date at " << new_commit.substr(0, 12) << " ("
                              << dest.generic_string() << ")\n";
                    installed_at(dest);
                    continue;
                }
                if (!may_replace(dest)) {
                    fs::remove_all(staging, ec);
                    std::cerr << "fool: '" << dest.generic_string()
                              << "' already exists and is not an unchanged checkout that 'fool' made; move or delete it, then run 'fool install' again\n";
                    return 1;
                }
                fs::remove_all(dest, ec);
                if (ec) {
                    fs::remove_all(staging, ec);
                    std::cerr << "fool: cannot replace '" << dest.generic_string() << "': " << ec.message() << "\n";
                    return 1;
                }
            }

            fs::rename(staging, dest, ec);
            if (ec) {
                fs::remove_all(staging, ec);
                std::cerr << "fool: cannot install '" << dep.m_name << "' into '" << dest.generic_string() << "': " << ec.message() << "\n";
                return 1;
            }

            std::cout << "fool: installed " << dep.m_name
                      << (fetched.m_version.empty() ? "" : " " + fetched.m_version)
                      << (new_commit.empty() ? "" : " (" + new_commit.substr(0, 12) + ")")
                      << " -> " << dest.generic_string() << "\n";
            installed_at(dest);
        }
    }
    return 0;
}

}  // namespace fool::cli
