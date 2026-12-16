//
// Created for patch 31: build steps and link settings of `fool.toml`.
//

/**
 * @file BuildScript.cpp
 * @brief Runs build steps (placeholders, environment, up-to-date stamps, `fool:` lines) and quotes shell arguments.
 */

module;

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#endif

module fool.buildscript;

import fool.common;
import fool.diagnostics;
import fool.manifest;
import fool.platform;

namespace fool {

namespace fs = std::filesystem;

bool quote_argument(std::string_view text, std::string& out) {
    if (text.find_first_of("\r\n") != std::string_view::npos) return false;
    out += "'";
    for (const char c : text) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return true;
}

namespace {

#ifndef _WIN32
// The shell runs a step: the working folder and the variables are this process's, changed for the length of the call. (Windows
// starts the program directly, with its own folder and variables: fool::platform::run_process.)
std::optional<std::string> environment_variable(const std::string& name) {
#ifdef _MSC_VER
    char* value = nullptr;
    size_t size = 0;
    std::optional<std::string> result;
    if (_dupenv_s(&value, &size, name.c_str()) == 0 && value != nullptr) result = value;
    std::free(value);
    return result;
#else
    const char* value = std::getenv(name.c_str());
    if (value == nullptr) return std::nullopt;
    return std::string(value);
#endif
}

void set_environment_variable(const std::string& name, const std::optional<std::string>& value) {
#ifdef _WIN32
    (void)_putenv_s(name.c_str(), value ? value->c_str() : "");   // an empty value removes the variable
#else
    if (value) (void)setenv(name.c_str(), value->c_str(), 1);
    else (void)unsetenv(name.c_str());
#endif
}

/// Sets variables for the length of a scope and puts the old values back.
class EnvironmentScope {
    std::vector<std::pair<std::string, std::optional<std::string>>> m_saved;

public:
    explicit EnvironmentScope(const std::vector<std::pair<std::string, std::string>>& variables) {
        for (const auto& [name, value] : variables) {
            m_saved.emplace_back(name, environment_variable(name));
            set_environment_variable(name, value);
        }
    }
    EnvironmentScope(const EnvironmentScope&) = delete;
    EnvironmentScope& operator=(const EnvironmentScope&) = delete;
    ~EnvironmentScope() {
        for (const auto& [name, value] : m_saved | std::views::reverse) set_environment_variable(name, value);
    }
};

/// Changes the working folder for the length of a scope.
class WorkingFolderScope {
    fs::path m_saved;
    bool m_changed{false};

public:
    explicit WorkingFolderScope(const fs::path& folder) {
        std::error_code ec;
        m_saved = fs::current_path(ec);
        fs::current_path(folder, ec);
        m_changed = !ec;
    }
    WorkingFolderScope(const WorkingFolderScope&) = delete;
    WorkingFolderScope& operator=(const WorkingFolderScope&) = delete;
    ~WorkingFolderScope() {
        if (!m_changed) return;
        std::error_code ec;
        fs::current_path(m_saved, ec);
    }
    [[nodiscard]] bool changed() const { return m_changed; }
};
#endif

class Runner {
    const Manifest& m_manifest;
    const BuildEnvironment& m_environment;
    DiagnosticEngine& m_diag;
    LinkConfig& m_link;
    fs::path m_project;
    fs::path m_out;
    fs::path m_stamps;
    bool m_ok{true};

public:
    Runner(const Manifest& manifest, const BuildEnvironment& environment, DiagnosticEngine& diag, LinkConfig& link)
        : m_manifest(manifest), m_environment(environment), m_diag(diag), m_link(link) {
        std::error_code ec;
        m_project = fs::absolute(manifest.m_dir, ec).lexically_normal();
        if (!m_project.empty() && m_project.filename().empty()) m_project = m_project.parent_path();
        m_out = (m_project / manifest.m_build_out).lexically_normal();
        m_stamps = m_project / ".fool_build" / "steps";
    }

    bool run() {
        const bool any_steps = !m_manifest.m_steps.empty();
        if (any_steps) {
            std::error_code ec;
            fs::create_directories(m_out, ec);
            fs::create_directories(m_stamps, ec);
        }
        for (const BuildStep& step : m_manifest.m_steps) {
            run_step(step);
            if (!m_ok) return false;
        }
        add_project_link();
        return m_ok;
    }

private:
    void fail(const std::string& message) {
        m_diag.error(SourceSpan{}, message);
        m_ok = false;
    }

    /// `{out}`, `{project}`, `{clang}`, `{os}`, `{arch}`, `{target}`; `{{` and `}}` are a brace.
    std::optional<std::string> expand(std::string_view text, const std::string& where) {
        std::string out;
        for (size_t i = 0; i < text.size(); ++i) {
            const char c = text[i];
            if ((c == '{' || c == '}') && i + 1 < text.size() && text[i + 1] == c) {
                out += c;
                ++i;
            } else if (c == '{') {
                const size_t close = text.find('}', i);
                if (close == std::string_view::npos) {
                    fail(where + ": '{' without a '}' in '" + std::string(text) + "' (write '{{' for a brace)");
                    return std::nullopt;
                }
                const std::string name(text.substr(i + 1, close - i - 1));
                if (name == "out") out += m_out.string();
                else if (name == "project") out += m_project.string();
                else if (name == "clang") out += m_environment.m_clang;
                else if (name == "os") out += m_environment.m_os;
                else if (name == "arch") out += m_environment.m_arch;
                else if (name == "target") out += m_environment.m_os + "-" + m_environment.m_arch;
                else {
                    fail(where + ": unknown placeholder '{" + name + "}' (known: {out} {project} {clang} {os} {arch} {target})");
                    return std::nullopt;
                }
                i = close;
            } else if (c == '}') {
                fail(where + ": '}' without a '{' in '" + std::string(text) + "' (write '}}' for a brace)");
                return std::nullopt;
            } else {
                out += c;
            }
        }
        return out;
    }

    /// An expanded path: relative paths are relative to `base`.
    std::optional<fs::path> expand_path(std::string_view text, const fs::path& base, const std::string& where) {
        const std::optional<std::string> expanded = expand(text, where);
        if (!expanded) return std::nullopt;
        const fs::path given(*expanded);
        return (given.is_absolute() ? given : base / given).lexically_normal();
    }

    static fs::file_time_type newest(const fs::path& path) {
        std::error_code ec;
        fs::file_time_type result = fs::file_time_type::min();
        if (fs::is_directory(path, ec)) {
            for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
                if (it->is_regular_file(ec)) result = std::max(result, fs::last_write_time(it->path(), ec));
            }
            return result;
        }
        const fs::file_time_type time = fs::last_write_time(path, ec);
        return ec ? fs::file_time_type::min() : time;
    }

    static fs::file_time_type oldest(const fs::path& path) {
        std::error_code ec;
        if (fs::is_directory(path, ec)) {
            fs::file_time_type result = fs::file_time_type::max();
            bool any = false;
            for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
                if (it->is_regular_file(ec)) {
                    result = std::min(result, fs::last_write_time(it->path(), ec));
                    any = true;
                }
            }
            return any ? result : fs::file_time_type::min();   // an empty folder counts as stale
        }
        const fs::file_time_type time = fs::last_write_time(path, ec);
        return ec ? fs::file_time_type::min() : time;
    }

    static std::string read_all(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        std::ostringstream buffer;
        buffer << in.rdbuf();
        return buffer.str();
    }

    void run_step(const BuildStep& step) {
        const std::string where = "build step '" + step.m_name + "'";
        if (!step.m_os.empty() && !std::ranges::contains(step.m_os, m_environment.m_os)) return;

        std::vector<std::string> argv;
        for (const std::string& argument : step.m_run) {
            const std::optional<std::string> expanded = expand(argument, where);
            if (!expanded) return;
            argv.push_back(*expanded);
        }
        std::vector<std::pair<std::string, std::string>> variables;
        for (const auto& [name, value] : step.m_env) {
            const std::optional<std::string> expanded = expand(value, where);
            if (!expanded) return;
            variables.emplace_back(name, *expanded);
        }
        fs::path cwd = m_project;
        if (!step.m_cwd.empty()) {
            const std::optional<fs::path> expanded = expand_path(step.m_cwd, m_project, where);
            if (!expanded) return;
            cwd = *expanded;
        }
        std::vector<fs::path> inputs;
        std::vector<fs::path> outputs;
        for (const std::string& text : step.m_inputs) {
            const std::optional<fs::path> path = expand_path(text, m_project, where);
            if (!path) return;
            inputs.push_back(*path);
        }
        for (const std::string& text : step.m_outputs) {
            const std::optional<fs::path> path = expand_path(text, m_project, where);
            if (!path) return;
            outputs.push_back(*path);
        }

        // What the stamp remembers: the command, so a changed step runs again.
        std::string key = cwd.string();
        for (const std::string& argument : argv) key += "\x1f" + argument;
        for (const auto& [name, value] : variables) key += "\x1e" + name + "=" + value;
        const fs::path stamp = m_stamps / (step.m_name + ".stamp");
        const fs::path directives_file = m_stamps / (step.m_name + ".directives");

        if (up_to_date(inputs, outputs, stamp, key, where)) {
            if (!m_environment.m_quiet) std::cout << "foolc: " << where << ": up to date\n";
            apply_directives(read_all(directives_file), cwd, where);
            return;
        }

        std::error_code ec;
        fs::remove(stamp, ec);
        fs::create_directories(m_out, ec);
        const fs::path capture = m_stamps / (step.m_name + ".stdout");
        if (!m_environment.m_quiet) {
            std::string shown;
            for (const std::string& argument : argv) shown += (shown.empty() ? "" : " ") + argument;
            std::cout << "foolc: " << where << ": " << shown << "\n";
        }
        const int status = execute(argv, cwd, variables, capture, where);
        if (!m_ok) return;
        if (status != 0) {
            fail(where + " failed (" + (status < 0 ? std::string("cannot run it") : "exit status " + std::to_string(status)) + "): " + argv.front());
            return;
        }

        const std::string output = read_all(capture);
        std::string directives;
        std::istringstream lines(output);
        for (std::string line; std::getline(lines, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.starts_with("fool:")) directives += line + "\n";
            else if (!m_environment.m_quiet) std::cout << line << "\n";
        }
        apply_directives(directives, cwd, where);
        if (!m_ok) return;
        std::ofstream(directives_file, std::ios::binary) << directives;
        std::ofstream(stamp, std::ios::binary) << key;
    }

    bool up_to_date(const std::vector<fs::path>& inputs, const std::vector<fs::path>& outputs, const fs::path& stamp, const std::string& key, const std::string& where) {
        if (outputs.empty()) return false;   // nothing to compare with: the step always runs
        std::error_code ec;
        if (!fs::exists(stamp, ec) || read_all(stamp) != key) return false;
        fs::file_time_type oldest_output = fs::file_time_type::max();
        for (const fs::path& output : outputs) {
            if (!fs::exists(output, ec)) return false;
            oldest_output = std::min(oldest_output, oldest(output));
        }
        for (const fs::path& input : inputs) {
            if (!fs::exists(input, ec)) {
                m_diag.warning(SourceSpan{}, where + ": input '" + input.string() + "' does not exist");
                return false;
            }
            if (newest(input) > oldest_output) return false;
        }
        return true;
    }

    /// Runs the program with the step's folder and variables; its output goes to `capture`. -1 when it cannot be started.
    int execute(const std::vector<std::string>& argv, const fs::path& cwd, const std::vector<std::pair<std::string, std::string>>& variables,
                const fs::path& capture, const std::string& where) {
#ifdef _WIN32
        // No cmd.exe in between: it would expand `%VAR%` inside quotes, and its quoting cannot pass an argument that ends in '\'.
        std::error_code ec;
        if (!fs::is_directory(cwd, ec)) {
            fail(where + ": the folder '" + cwd.string() + "' does not exist");
            return -1;
        }
        std::vector<platform::EnvironmentChange> changes;
        for (const auto& [name, value] : variables) changes.emplace_back(name, value);
        const platform::ProcessResult result = platform::run_process(argv, cwd, changes, capture);
        if (!result.m_started) {
            fail(where + ": " + result.m_error);
            return -1;
        }
        return result.m_status;
#else
        std::string command;
        for (const std::string& argument : argv) {
            if (!command.empty()) command += " ";
            if (!quote_argument(argument, command)) {
                fail(where + ": the argument '" + argument + "' cannot be passed (it contains a line break)");
                return -1;
            }
        }
        command += " > ";
        if (!quote_argument(capture.string(), command)) {
            fail(where + ": cannot capture the output in '" + capture.string() + "'");
            return -1;
        }
        const WorkingFolderScope folder(cwd);
        if (!folder.changed()) {
            fail(where + ": the folder '" + cwd.string() + "' does not exist");
            return -1;
        }
        const EnvironmentScope environment(variables);
        const int raw = std::system(command.c_str());
        if (raw == -1) return -1;
        return WIFEXITED(raw) ? WEXITSTATUS(raw) : 128 + (WIFSIGNALED(raw) ? WTERMSIG(raw) : 0);
#endif
    }

    void apply_directives(const std::string& text, const fs::path& base, const std::string& where) {
        std::istringstream lines(text);
        for (std::string line; std::getline(lines, line);) {
            if (!line.starts_with("fool:")) continue;
            const size_t equals = line.find('=');
            const std::string name = line.substr(5, equals == std::string::npos ? std::string::npos : equals - 5);
            const std::string value = equals == std::string::npos ? std::string() : line.substr(equals + 1);
            if (value.empty()) {
                fail(where + ": '" + line + "' has no value (write fool:" + name + "=<value>)");
                return;
            }
            auto resolved = [&](const std::string& text_value) {
                const fs::path given(text_value);
                return (given.is_absolute() ? given : base / given).lexically_normal().string();
            };
            if (name == "link-lib") m_link.m_libs.push_back(value);
            else if (name == "link-search") m_link.m_search.push_back(resolved(value));
            else if (name == "link-object") m_link.m_objects.push_back(resolved(value));
            else if (name == "c-source") m_link.m_c_sources.push_back(resolved(value));
            else if (name == "link-arg") m_link.m_args.push_back(value);
            else m_diag.warning(SourceSpan{}, where + ": unknown setting '" + line + "' (known: link-lib, link-search, link-object, link-arg, c-source)");
        }
    }

    /// The project's own `[link]` (and the table of this system), with placeholders expanded and paths made absolute.
    void add_project_link() {
        const LinkConfig config = m_manifest.link_for(m_environment.m_os);
        const std::string where = "[link] of " + (m_manifest.m_name.empty() ? m_project.filename().string() : m_manifest.m_name);
        m_link.m_libs.insert(m_link.m_libs.end(), config.m_libs.begin(), config.m_libs.end());
        for (const std::string& text : config.m_search) {
            if (const std::optional<fs::path> path = expand_path(text, m_project, where)) m_link.m_search.push_back(path->string());
        }
        for (const std::string& text : config.m_objects) {
            if (const std::optional<fs::path> path = expand_path(text, m_project, where)) m_link.m_objects.push_back(path->string());
        }
        for (const std::string& text : config.m_c_sources) {
            if (const std::optional<fs::path> path = expand_path(text, m_project, where)) m_link.m_c_sources.push_back(path->string());
        }
        for (const std::string& text : config.m_args) {
            if (const std::optional<std::string> expanded = expand(text, where)) m_link.m_args.push_back(*expanded);
        }
    }
};

}  // namespace

bool run_build_steps(const Manifest& manifest, const BuildEnvironment& environment, DiagnosticEngine& diag, LinkConfig& link) {
    return Runner(manifest, environment, diag, link).run();
}

}  // namespace fool
