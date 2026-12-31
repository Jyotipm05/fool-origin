//
// Created for patch 31: build steps and link settings of `fool.toml`.
//

/**
 * @file BuildScript.cpp
 * @brief Runs build steps (who may run them, the order `after` gives, at most `jobs` at a time, placeholders, environment,
 *        up-to-date stamps, `fool:` lines) and quotes shell arguments.
 * @details Only the main thread touches the manifest, the diagnostics, the link settings and the stamp files; a worker thread
 *          does nothing but start one program (fool::platform::run_process, with its own folder, variables and output files)
 *          and wait for it.
 */

module;

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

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

std::string read_all(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

bool runs_on(const BuildStep& step, std::string_view os) {
    return step.m_os.empty() || std::ranges::contains(step.m_os, manifest_os(os));
}

/// A step of this build: of this system, and of no feature or of one that is on.
bool active(const BuildStep& step, std::string_view os, const std::set<std::string>& features) {
    return runs_on(step, os) && (step.m_feature.empty() || features.contains(step.m_feature));
}

/// The environment of a build dependency's steps: the machine that builds (a tool runs there), with everything else the same.
BuildEnvironment host_of(const BuildEnvironment& environment) {
    BuildEnvironment host = environment;
    if (!environment.m_host_os.empty()) host.m_os = environment.m_host_os;
    if (!environment.m_host_arch.empty()) host.m_arch = environment.m_host_arch;
    return host;
}

/// `{tool:name}`: where the build dependency's steps put what they make (its `{out}` for the host), or its folder when it has no
/// steps for the host (a package that ships the program).
fs::path tool_folder(const Manifest& tool, const BuildEnvironment& environment) {
    const BuildEnvironment host = host_of(environment);
    std::error_code ec;
    fs::path dir = fs::absolute(tool.m_dir, ec).lexically_normal();
    if (!dir.empty() && dir.filename().empty()) dir = dir.parent_path();
    const bool has_steps = std::ranges::any_of(tool.m_steps, [&](const BuildStep& step) { return runs_on(step, host.m_os); });
    if (!has_steps) return dir;
    if (!tool.m_build_out.empty()) return (dir / tool.m_build_out).lexically_normal();
    return dir / ".fool_build" / (host.m_os + "-" + host.m_arch) / host.m_profile / "out";
}

std::string join(const std::vector<std::string>& parts, std::string_view separator) {
    std::string text;
    for (const std::string& part : parts) {
        if (!text.empty()) text += separator;
        text += part;
    }
    return text;
}

/// Whether the project being built (`root`) and the command line allow the steps of `project`. A package's own manifest never counts.
bool allowed(const BuildProject& project, const Manifest& root, const BuildEnvironment& environment) {
    if (environment.m_allow_all) return true;
    const auto named = [&](const std::vector<std::string>& names) { return !project.m_name.empty() && std::ranges::contains(names, project.m_name); };
    if (project.m_root) return root.m_allow_steps || named(environment.m_allowed);
    return named(environment.m_allowed) || named(root.m_allow_package_steps) || std::ranges::contains(environment.m_allowed, std::string("*")) ||
           std::ranges::contains(root.m_allow_package_steps, std::string("*"));
}

/// One `fool:name=value` line a step printed.
struct Directive {
    // 1. Member variables FIRST
    std::string m_line;
    std::string m_name;
    std::string m_value;
};

/// The `fool:` lines of `text`; an error message for the first one without a value.
std::optional<std::string> parse_directives(const std::string& text, std::vector<Directive>& out) {
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        if (!line.starts_with("fool:")) continue;
        const size_t equals = line.find('=');
        Directive directive;
        directive.m_name = line.substr(5, equals == std::string::npos ? std::string::npos : equals - 5);
        directive.m_value = equals == std::string::npos ? std::string() : line.substr(equals + 1);
        if (directive.m_value.empty()) return "'" + line + "' has no value (write fool:" + directive.m_name + "=<value>)";
        directive.m_line = std::move(line);
        out.push_back(std::move(directive));
    }
    return std::nullopt;
}

enum class StepState : uint8_t {
    Waiting,    ///< some step it runs after has not finished
    Running,    ///< its program runs on a worker thread
    Finished,   ///< ran (or was up to date) and succeeded
    Failed,     ///< could not be prepared or started, or failed
    Blocked,    ///< not run: a step it runs after failed or was blocked
};

/// One step of the project in this build: what it runs, and what came of it.
struct StepRun {
    // 1. Member variables FIRST
    const BuildStep* m_step{nullptr};
    std::string m_where;                ///< "build step 'x'" (of a package: "build step 'x' of package 'p'")
    std::vector<size_t> m_before;       ///< the steps it runs after (indices into the runner's steps)
    StepState m_state{StepState::Waiting};
    std::vector<std::string> m_argv;
    std::vector<std::pair<std::string, std::string>> m_variables;
    std::vector<std::string> m_path;   ///< folders before PATH: the step's `path`, then the build's
    fs::path m_cwd;
    std::vector<fs::path> m_inputs;
    std::vector<fs::path> m_outputs;
    std::string m_key;                  ///< what the stamp remembers: folder, command and variables
    fs::path m_stamp;
    fs::path m_directives_file;
    fs::path m_stdout_file;
    fs::path m_stderr_file;
    bool m_up_to_date{false};
    bool m_started{false};              ///< its program was started (its command line is shown)
    platform::ProcessResult m_result;   ///< written by the worker thread, read after it reported back
    std::string m_output;               ///< what it printed on standard output, without the `fool:` lines
    std::string m_errors;               ///< what it printed on standard error
    std::string m_directives;           ///< its `fool:` lines, saved with the stamp
    std::string m_failure;              ///< the error to report when its turn to print comes
    std::string m_blocked_by;           ///< the step whose failure kept it from running
};

/// Runs the steps of one project: at most `jobs` at a time, each after the steps it waits for, printing in a fixed order.
class Runner {
    const BuildProject& m_project;
    const Manifest& m_manifest;
    const BuildEnvironment& m_environment;
    DiagnosticEngine& m_diag;
    LinkConfig& m_link;
    unsigned m_jobs;
    const std::vector<std::string>& m_build_path;   ///< `[build] path` of the project being built, absolute
    fs::path m_dir;
    fs::path m_out;
    fs::path m_stamps;
    std::vector<StepRun> m_steps;           ///< the steps of this system, in file order
    std::vector<size_t> m_order;            ///< the order they would run one at a time; output and directives follow it
    std::vector<std::thread> m_threads;     ///< parallel to m_steps
    std::mutex m_mutex;
    std::condition_variable m_reported;
    std::vector<size_t> m_done;             ///< steps whose program ended, not yet taken by the main thread (guarded by m_mutex)
    bool m_ok{true};

public:
    Runner(const BuildProject& project, const BuildEnvironment& environment, DiagnosticEngine& diag, LinkConfig& link, unsigned jobs,
           const std::vector<std::string>& build_path)
        : m_project(project), m_manifest(*project.m_manifest), m_environment(environment), m_diag(diag), m_link(link), m_jobs(std::max(1u, jobs)),
          m_build_path(build_path) {
        std::error_code ec;
        m_dir = fs::absolute(m_manifest.m_dir, ec).lexically_normal();
        if (!m_dir.empty() && m_dir.filename().empty()) m_dir = m_dir.parent_path();
        // `.fool_build/<target>/<profile>/`, as a CMake preset has its own build folder: what a step makes is for one target and
        // one profile
        const fs::path target_dir = m_dir / ".fool_build" / (m_environment.m_os + "-" + m_environment.m_arch) / m_environment.m_profile;
        m_out = m_manifest.m_build_out.empty() ? target_dir / "out" : (m_dir / m_manifest.m_build_out).lexically_normal();
        m_stamps = target_dir / "steps";
    }
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;
    ~Runner() {
        for (std::thread& thread : m_threads) {
            if (thread.joinable()) thread.join();
        }
    }

    bool run() {
        plan();
        if (m_ok && !m_steps.empty()) {
            std::error_code ec;
            fs::create_directories(m_out, ec);
            fs::create_directories(m_stamps, ec);
            schedule();
        }
        if (!m_ok) return false;
        if (!m_project.m_tool) add_project_link();   // a tool's libraries are its own, not the program's
        return m_ok;
    }

private:
    void fail(const std::string& message) {
        m_diag.error(SourceSpan{}, "L0074", message);
        m_ok = false;
    }

    /// The steps of this system, what each waits for, and the order they would run one at a time (the first step written that
    /// waits for nothing unfinished goes next).
    void plan() {
        for (const BuildStep& step : m_manifest.m_steps) {
            if (!active(step, m_environment.m_os, m_project.m_features)) continue;
            StepRun run;
            run.m_step = &step;
            run.m_where = "build step '" + step.m_name + "'" + (m_project.m_root ? std::string() : " of package '" + m_project.m_name + "'");
            if (!step.m_has_after && !m_steps.empty()) run.m_before.push_back(m_steps.size() - 1);   // the step written before it, on this system
            m_steps.push_back(std::move(run));
        }
        // `after` may name a step written later, so it is resolved once every step is known. The manifest checked the names, and that a
        // step never waits for one that does not run on every system it runs on.
        for (StepRun& run : m_steps) {
            for (const std::string& name : run.m_step->m_after) {
                const auto found = std::ranges::find_if(m_steps, [&](const StepRun& other) { return other.m_step->m_name == name; });
                if (found != m_steps.end()) run.m_before.push_back(static_cast<size_t>(found - m_steps.begin()));
            }
        }
        std::vector<bool> placed(m_steps.size(), false);
        while (m_order.size() < m_steps.size()) {
            size_t ready = m_steps.size();
            for (size_t i = 0; i < m_steps.size() && ready == m_steps.size(); ++i) {
                if (!placed[i] && std::ranges::all_of(m_steps[i].m_before, [&](size_t j) { return placed[j]; })) ready = i;
            }
            if (ready == m_steps.size()) {
                fail("build steps of " + describe_project() + " wait for each other in a cycle");   // the manifest reports cycles first
                return;
            }
            placed[ready] = true;
            m_order.push_back(ready);
        }
        m_threads.resize(m_steps.size());
    }

    [[nodiscard]] std::string describe_project() const {
        return m_project.m_root ? "this project" : "package '" + m_project.m_name + "'";
    }

    [[nodiscard]] static bool settled(StepState state) {
        return state == StepState::Finished || state == StepState::Failed || state == StepState::Blocked;
    }

    /// Starts every step that can start, waits for one to end, and repeats; prints each step's block once its turn comes.
    void schedule() {
        size_t running = 0;
        size_t printed = 0;
        while (true) {
            bool progress = true;
            while (progress) {
                progress = false;
                for (const size_t i : m_order) {   // the order is topological: one pass carries a failure to every step after it
                    StepRun& run = m_steps[i];
                    if (run.m_state != StepState::Waiting) continue;
                    for (const size_t j : run.m_before) {
                        if (m_steps[j].m_state == StepState::Failed || m_steps[j].m_state == StepState::Blocked) {
                            run.m_state = StepState::Blocked;
                            run.m_blocked_by = m_steps[j].m_step->m_name;
                            break;
                        }
                    }
                }
                for (const size_t i : m_order) {
                    if (running >= m_jobs) break;
                    StepRun& run = m_steps[i];
                    if (run.m_state != StepState::Waiting) continue;
                    if (!std::ranges::all_of(run.m_before, [&](size_t j) { return m_steps[j].m_state == StepState::Finished; })) continue;
                    start(i);
                    if (run.m_state == StepState::Running) ++running;
                    else progress = true;   // settled at once (up to date, or could not start): what waits for it may go now
                }
            }
            while (printed < m_order.size() && settled(m_steps[m_order[printed]].m_state)) print(m_steps[m_order[printed++]]);
            if (running == 0) break;   // nothing runs and nothing can start: every step is settled

            std::vector<size_t> ended;
            {
                std::unique_lock lock(m_mutex);
                m_reported.wait(lock, [&] { return !m_done.empty(); });
                ended.swap(m_done);
            }
            for (const size_t i : ended) {
                m_threads[i].join();
                --running;
                finish(m_steps[i]);
            }
        }
    }

    /// Expands the step, settles it when it is up to date, or starts its program on a worker thread.
    void start(size_t index) {
        StepRun& run = m_steps[index];
        run.m_state = StepState::Failed;   // until it has been prepared
        if (!prepare(run)) return;
        if (up_to_date(run)) {
            run.m_up_to_date = true;
            run.m_directives = read_all(run.m_directives_file);
            std::vector<Directive> directives;
            if (const std::optional<std::string> problem = parse_directives(run.m_directives, directives)) {
                run.m_failure = run.m_where + ": " + *problem;
                return;
            }
            run.m_state = StepState::Finished;
            return;
        }
        std::error_code ec;
        fs::remove(run.m_stamp, ec);
        fs::create_directories(m_out, ec);
        run.m_started = true;
        run.m_state = StepState::Running;
        std::vector<platform::EnvironmentChange> changes;
        for (const auto& [name, value] : run.m_variables) changes.emplace_back(name, value);
        if (!run.m_path.empty()) changes.emplace_back("PATH", with_path(run));
        m_threads[index] = std::thread([this, index, changes = std::move(changes)] {
            StepRun& step = m_steps[index];   // only this thread touches m_result until it reports back
            step.m_result = platform::run_process(step.m_argv, step.m_cwd, changes, step.m_stdout_file, step.m_stderr_file);
            {
                const std::lock_guard lock(m_mutex);
                m_done.push_back(index);
            }
            m_reported.notify_one();
        });
    }

    /// The program of `run` ended: reads what it printed and checks its `fool:` lines; on success writes them and the stamp.
    void finish(StepRun& run) {
        run.m_errors = read_all(run.m_stderr_file);
        const std::string output = read_all(run.m_stdout_file);
        std::istringstream lines(output);
        for (std::string line; std::getline(lines, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.starts_with("fool:")) run.m_directives += line + "\n";
            else run.m_output += line + "\n";
        }
        run.m_state = StepState::Failed;
        if (!run.m_result.m_started) {
            run.m_failure = run.m_where + ": " + run.m_result.m_error;
            return;
        }
        if (run.m_result.m_status != 0) {
            run.m_failure = run.m_where + " failed (exit status " + std::to_string(run.m_result.m_status) + "): " + run.m_argv.front();
            return;
        }
        std::vector<Directive> directives;
        if (const std::optional<std::string> problem = parse_directives(run.m_directives, directives)) {
            run.m_failure = run.m_where + ": " + *problem;
            return;
        }
        std::ofstream(run.m_directives_file, std::ios::binary) << run.m_directives;
        std::ofstream(run.m_stamp, std::ios::binary) << run.m_key;
        run.m_state = StepState::Finished;
    }

    /// The block of one settled step: its command line, its output, its error; then its `fool:` lines are applied.
    void print(const StepRun& run) {
        if (run.m_state == StepState::Blocked) {
            m_diag.note(SourceSpan{}, run.m_where + " was not run: it runs after '" + run.m_blocked_by + "', which did not succeed");
            m_ok = false;
            return;
        }
        if (!m_environment.m_quiet) {
            if (run.m_up_to_date) {
                std::cout << "foolc: " << run.m_where << ": up to date\n";
            } else if (run.m_started) {
                std::cout << "foolc: " << run.m_where << ": " << join(run.m_argv, " ") << "\n" << run.m_output;
            }
            std::cout.flush();
        }
        if (!run.m_errors.empty()) {
            std::cerr << run.m_errors;
            if (run.m_errors.back() != '\n') std::cerr << "\n";
            std::cerr.flush();
        }
        if (run.m_state == StepState::Failed) {
            if (!run.m_failure.empty()) fail(run.m_failure);
            m_ok = false;
            return;
        }
        apply_directives(run.m_directives, run.m_cwd, run.m_where);
    }

    /// `{out}`, `{project}`, `{clang}`, `{os}`, `{arch}`, `{target}`; `{{` and `}}` are a brace.
    /// `for_key`: the text the stamp remembers, where `{jobs}` stays as written (how many jobs a step may use does not change what
    /// it makes, so `-j 4` after `-j 12` does not run it again).
    std::optional<std::string> expand(std::string_view text, const std::string& where, bool for_key = false) {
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
                else if (name == "project") out += m_dir.string();
                else if (name == "clang") out += m_environment.m_clang;
                else if (name == "os") out += manifest_os(m_environment.m_os);   // as `os = [...]` writes it
                else if (name == "arch") out += m_environment.m_arch;
                else if (name == "target") out += m_environment.m_os + "-" + m_environment.m_arch;
                else if (name == "jobs") out += for_key ? std::string("{jobs}") : std::to_string(m_jobs);
                else if (name.starts_with("option:") && m_project.m_options.contains(name.substr(7))) out += m_project.m_options.at(name.substr(7));
                else if (name.starts_with("tool:") && m_project.m_tools.contains(name.substr(5))) out += tool_folder(*m_project.m_tools.at(name.substr(5)), m_environment).string();
                else if (name.starts_with("tool:")) {
                    std::string known;
                    for (const auto& [tool, manifest] : m_project.m_tools) known += (known.empty() ? "" : ", ") + tool;
                    fail(where + ": '{" + name + "}' names no build dependency of " + describe_project() + " (" +
                         (known.empty() ? std::string("it has no [build-dependencies]") : "its build dependencies: " + known) + ")");
                    return std::nullopt;
                }
                else if (name.starts_with("option:")) {
                    std::string known;
                    for (const auto& [option, value] : m_project.m_options) known += (known.empty() ? "" : ", ") + option;
                    fail(where + ": '{" + name + "}' names no option of " + describe_project() + " (" + (known.empty() ? std::string("it declares none") : "its options: " + known) + ")");
                    return std::nullopt;
                } else {
                    fail(where + ": unknown placeholder '{" + name + "}' (known: {out} {project} {clang} {os} {arch} {target} {jobs} {option:name} {tool:name})");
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

    /// PATH for `run`: its folders, then the PATH it would have had (its own `env` one, else this process's).
    static std::string with_path(const StepRun& run) {
#ifdef _WIN32
        constexpr char separator = ';';
#else
        constexpr char separator = ':';
#endif
        std::string out;
        for (const std::string& folder : run.m_path) {
            out += folder;
            out += separator;
        }
        std::optional<std::string> rest;
        for (const auto& [name, value] : run.m_variables) {
#ifdef _WIN32
            const bool is_path = name.size() == 4 && std::ranges::equal(name, std::string_view("PATH"), [](char a, char b) { return std::toupper(static_cast<unsigned char>(a)) == b; });
#else
            const bool is_path = name == "PATH";
#endif
            if (is_path) rest = value;
        }
        if (!rest) {
            const char* inherited = std::getenv("PATH");
            rest = inherited != nullptr ? inherited : "";
        }
        if (rest->empty()) out.pop_back();
        else out += *rest;
        return out;
    }

    /// An expanded path: relative paths are relative to `base`.
    std::optional<fs::path> expand_path(std::string_view text, const fs::path& base, const std::string& where) {
        const std::optional<std::string> expanded = expand(text, where);
        if (!expanded) return std::nullopt;
        const fs::path given(*expanded);
        return (given.is_absolute() ? given : base / given).lexically_normal();
    }

    /// Expands the command, folder, variables, inputs and outputs of `run`; false (reported) when a placeholder is wrong.
    bool prepare(StepRun& run) {
        const BuildStep& step = *run.m_step;
        for (const std::string& argument : step.m_run) {
            const std::optional<std::string> expanded = expand(argument, run.m_where);
            if (!expanded) return false;
            run.m_argv.push_back(*expanded);
        }
        for (const auto& [name, value] : step.m_env) {
            const std::optional<std::string> expanded = expand(value, run.m_where);
            if (!expanded) return false;
            run.m_variables.emplace_back(name, *expanded);
        }
        run.m_cwd = m_dir;
        if (!step.m_cwd.empty()) {
            const std::optional<fs::path> expanded = expand_path(step.m_cwd, m_dir, run.m_where);
            if (!expanded) return false;
            run.m_cwd = *expanded;
        }
        for (const std::string& text : step.m_inputs) {
            const std::optional<fs::path> path = expand_path(text, m_dir, run.m_where);
            if (!path) return false;
            run.m_inputs.push_back(*path);
        }
        for (const std::string& text : step.m_outputs) {
            const std::optional<fs::path> path = expand_path(text, m_dir, run.m_where);
            if (!path) return false;
            run.m_outputs.push_back(*path);
        }
        for (const std::string& text : step.m_path) {
            std::optional<fs::path> folder = expand_path(text, m_dir, run.m_where);
            if (!folder) return false;
            run.m_path.push_back(folder->make_preferred().string());
        }
        run.m_path.insert(run.m_path.end(), m_build_path.begin(), m_build_path.end());
        run.m_key = run.m_cwd.string();
        const auto keyed = [&](const std::string& written, const std::string& expanded) {
            return written.find("{jobs}") == std::string::npos ? expanded : expand(written, run.m_where, true).value_or(expanded);
        };
        for (size_t i = 0; i < run.m_argv.size(); ++i) run.m_key += "\x1f" + keyed(step.m_run[i], run.m_argv[i]);
        for (size_t i = 0; i < run.m_variables.size(); ++i) {
            run.m_key += "\x1e" + run.m_variables[i].first + "=" + keyed(step.m_env[i].second, run.m_variables[i].second);
        }
        // the added folders only: the rest of PATH is the machine's, and a change there should not rebuild everything
        for (const std::string& folder : run.m_path) run.m_key += "\x1d" + folder;
        if (!m_project.m_deps_key.empty()) run.m_key += "\x1c" + m_project.m_deps_key;
        // Each step has files of its own, so steps that run at the same time never share one.
        run.m_stamp = m_stamps / (step.m_name + ".stamp");
        run.m_directives_file = m_stamps / (step.m_name + ".directives");
        run.m_stdout_file = m_stamps / (step.m_name + ".stdout");
        run.m_stderr_file = m_stamps / (step.m_name + ".stderr");
        return true;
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

    /// Checked when the step's turn comes, after the steps it waits for have finished (their outputs may be its inputs).
    bool up_to_date(const StepRun& run) {
        if (run.m_outputs.empty()) return false;   // nothing to compare with: the step always runs
        std::error_code ec;
        if (!fs::exists(run.m_stamp, ec) || read_all(run.m_stamp) != run.m_key) return false;
        fs::file_time_type oldest_output = fs::file_time_type::max();
        for (const fs::path& output : run.m_outputs) {
            if (!fs::exists(output, ec)) return false;
            oldest_output = std::min(oldest_output, oldest(output));
        }
        for (const fs::path& input : run.m_inputs) {
            if (!fs::exists(input, ec)) {
                m_diag.warning(SourceSpan{}, run.m_where + ": input '" + input.string() + "' does not exist");
                return false;
            }
            if (newest(input) > oldest_output) return false;
        }
        return true;
    }

    void apply_directives(const std::string& text, const fs::path& base, const std::string& where) {
        std::vector<Directive> directives;
        if (const std::optional<std::string> problem = parse_directives(text, directives)) {
            fail(where + ": " + *problem);
            return;
        }
        const auto resolved = [&](const std::string& value) {
            const fs::path given(value);
            return (given.is_absolute() ? given : base / given).lexically_normal().string();
        };
        for (const Directive& directive : directives) {
            const std::string& name = directive.m_name;
            if (name == "link-lib") m_link.m_libs.push_back(directive.m_value);
            else if (name == "link-search") m_link.m_search.push_back(resolved(directive.m_value));
            else if (name == "link-object") m_link.m_objects.push_back(resolved(directive.m_value));
            else if (name == "c-source") m_link.m_c_sources.push_back(resolved(directive.m_value));
            else if (name == "link-arg") m_link.m_args.push_back(directive.m_value);
            else m_diag.warning(SourceSpan{}, where + ": unknown setting '" + directive.m_line + "' (known: link-lib, link-search, link-object, link-arg, c-source)");
        }
    }

    /// The project's own `[link]` (and the table of this system), with placeholders expanded and paths made absolute.
    void add_project_link() {
        const LinkConfig config = m_manifest.link_for(m_environment.m_os, m_project.m_features);
        const std::string where = "[link] of " + (m_manifest.m_name.empty() ? m_dir.filename().string() : m_manifest.m_name);
        m_link.m_libs.insert(m_link.m_libs.end(), config.m_libs.begin(), config.m_libs.end());
        if (config.m_linker == "system" || m_link.m_linker.empty()) m_link.m_linker = config.m_linker;
        for (const std::string& text : config.m_search) {
            if (const std::optional<fs::path> path = expand_path(text, m_dir, where)) m_link.m_search.push_back(path->string());
        }
        for (const std::string& text : config.m_objects) {
            if (const std::optional<fs::path> path = expand_path(text, m_dir, where)) m_link.m_objects.push_back(path->string());
        }
        for (const std::string& text : config.m_c_sources) {
            if (const std::optional<fs::path> path = expand_path(text, m_dir, where)) m_link.m_c_sources.push_back(path->string());
        }
        for (const std::string& text : config.m_include) {
            if (const std::optional<fs::path> path = expand_path(text, m_dir, where)) m_link.m_include.push_back(path->string());
        }
        for (const std::string& text : config.m_args) {
            if (const std::optional<std::string> expanded = expand(text, where)) m_link.m_args.push_back(*expanded);
        }
    }
};

/// The error for a project whose steps may not run, saying how to allow them.
std::string refusal(const BuildProject& project, const std::vector<std::string>& names) {
    if (project.m_root) {
        return "the build steps of this project (" + join(names, ", ") + ") did not run: a step runs any "
               "program, so --build runs them only when allowed. Allow them with 'allow_steps = true' under [build] in fool.toml or "
               "overwrite.toml, or pass --allow-build-steps (or --no-build-steps to build without them)";
    }
    return "the build steps of package '" + project.m_name + "' (" + join(names, ", ") + ") did not run: "
           "a package's steps run any program, so --build runs them only when the project allows that package. Allow them with "
           "'allow_package_steps = [\"" + project.m_name + "\"]' under [build] in the project's fool.toml or overwrite.toml, or pass "
           "--allow-build-steps=" + project.m_name + " (or --no-build-steps to build without them)";
}

}  // namespace

bool run_build_steps(const std::vector<BuildProject>& projects, const BuildEnvironment& target_environment, DiagnosticEngine& diag, LinkConfig& link) {
    if (projects.empty()) return true;
    const BuildEnvironment host_environment = host_of(target_environment);
    const auto root_it = std::ranges::find_if(projects, &BuildProject::m_root);
    const Manifest& root = *(root_it != projects.end() ? *root_it : projects.back()).m_manifest;

    // Nothing runs until every project with steps for this system is allowed: a refused package must not leave half a build.
    bool refused = false;
    for (const BuildProject& project : projects) {
        const BuildEnvironment& environment = project.m_tool ? host_environment : target_environment;
        std::vector<std::string> names;
        for (const BuildStep& step : project.m_manifest->m_steps) {
            if (active(step, environment.m_os, project.m_features)) names.push_back(step.m_name);
        }
        if (names.empty() || allowed(project, root, environment)) continue;
        const std::string saved = diag.current_file();
        diag.set_current_file((project.m_manifest->m_dir / "fool.toml").generic_string());   // the error names the file with the steps
        diag.error(SourceSpan{}, "L0075", refusal(project, names));
        diag.set_current_file(saved);
        refused = true;
    }
    if (refused) return false;

    unsigned jobs = target_environment.m_jobs != 0 ? target_environment.m_jobs : root.m_jobs;
    if (jobs == 0) jobs = std::max(1u, std::thread::hardware_concurrency());
    std::vector<std::string> build_path;   // `[build] path` of the project being built (its overwrite.toml: this machine's tools)
    for (const std::string& folder : root.m_path) {
        std::error_code ec;
        const fs::path given(folder);
        build_path.push_back((given.is_absolute() ? given : fs::absolute(root.m_dir, ec) / given).lexically_normal().make_preferred().string());
    }
    for (const BuildProject& project : projects) {   // a package's steps finish before those of the projects that use it
        if (!Runner(project, project.m_tool ? host_environment : target_environment, diag, link, jobs, build_path).run()) return false;
    }
    return true;
}

}  // namespace fool
