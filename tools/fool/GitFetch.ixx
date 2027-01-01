/**
 * @file GitFetch.ixx
 * @brief Module fool.git_fetch: fetching git dependencies for `fool install` and `fool update` (PK3).
 * @details Lives exclusively in `fool`; `foolc` never runs `git` or accesses the network.
 */

module;

#include <filesystem>
#include <set>
#include <string>
#include <vector>

export module fool.git_fetch;

export namespace fool::cli {

struct FetchOptions {
    // 1. Member variables FIRST
    std::string m_target_os;
    std::string m_target_arch;
    std::vector<std::string> m_profile_features;
    bool m_update_all{false};              ///< `fool update`: ignore locked commits for all git deps
    std::set<std::string> m_update_names;  ///< `fool update <pkg>`: ignore locked commits for these packages only
};

/// Fetches all missing (or requested-for-update) git dependencies reachable from the project in `project_dir`.
/// Returns 0 on success, non-zero after printing a clear diagnostic to stderr.
int fetch_git_dependencies(const std::filesystem::path& project_dir, const FetchOptions& options);

}  // namespace fool::cli
