/**
 * @file main.cpp
 * @brief Entry point for `fool`, the user-facing Fool toolchain CLI (TL1).
 * @details Shares `fool_pkg` (manifests, resolver, lockfile, platform helpers) with `foolc`.
 *          Downloads will live only in `fool install` (`fool i`); `foolc` stays completely offline.
 */

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

import fool.diagnostics;
import fool.git_fetch;
import fool.manifest;
import fool.platform;
import fool.resolve;
import fool.version;

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kUsage =
    "fool: the Fool toolchain driver\n"
    "\n"
    "Usage:\n"
    "  fool new <dir> [--lib] [--name <pkg>]                 create a new project folder\n"
    "  fool init [dir] [--lib] [--name <pkg>]                initialize a project in an existing folder\n"
    "  fool install (i) [dir] [flags...]                     fetch dependencies (git) and update fool.lock\n"
    "  fool build [dir-or-entry] [foolc flags...]            build with foolc --build\n"
    "  fool run [dir-or-entry] [flags...] [-- args...]       build and run the resulting program\n"
    "  fool check [dir-or-files] [foolc flags...]            check a project or files with foolc\n"
    "  fool update [pkg...] [--precise <ver>] [flags...]     update git deps and fool.lock\n"
    "  fool packages [dir] [foolc flags...]                  show resolved packages and settings\n"
    "  fool --version | -v                                   print version\n"
    "  fool --help | -h                                      show this help\n"
    "\n"
    "Planned commands (not implemented yet):\n"
    "  fool add, remove, vendor, tree, test, fmt, doc, publish\n";

bool is_valid_package_name(std::string_view name) {
    if (name.empty() || !std::isalpha(static_cast<unsigned char>(name.front()))) return false;
    return std::ranges::all_of(name, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_';
    });
}

std::string sanitize_package_name(std::string_view raw) {
    std::string out;
    for (const char c : raw) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') out.push_back(c);
        else if (c == ' ' || c == '.') out.push_back('-');
    }
    while (!out.empty() && !std::isalpha(static_cast<unsigned char>(out.front()))) out.erase(out.begin());
    return out.empty() ? std::string("app") : out;
}

std::string find_foolc(const char* argv0) {
#ifdef _WIN32
    constexpr const char* kName = "foolc.exe";
#else
    constexpr const char* kName = "foolc";
#endif
    std::error_code ec;
    fs::path self = fool::platform::executable_path();
    if (self.empty() && argv0 != nullptr && argv0[0] != '\0') {
        const fs::path candidate(argv0);
        if (candidate.has_parent_path()) self = fs::absolute(candidate, ec);
    }
    if (!self.empty()) {
        const fs::path sibling = self.parent_path() / kName;
        if (fs::is_regular_file(sibling, ec)) return sibling.string();
    }
    return kName;
}

int run_external(const std::vector<std::string>& argv) {
    const fool::platform::ProcessResult res = fool::platform::run_process(argv, {}, {}, {}, {});
    if (!res.m_started) {
        std::cerr << "fool: failed to run '" << argv.front() << "': " << res.m_error << "\n";
        return 127;
    }
    return res.m_status;
}

bool write_file_if_missing(const fs::path& path, std::string_view content, bool& wrote) {
    std::error_code ec;
    if (fs::exists(path, ec)) return true;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        std::cerr << "fool: cannot create directory '" << path.parent_path().string() << "': " << ec.message() << "\n";
        return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::cerr << "fool: cannot write '" << path.string() << "'\n";
        return false;
    }
    out << content;
    wrote = true;
    return static_cast<bool>(out);
}

int scaffold_project(const fs::path& dir, bool is_lib, std::string_view explicit_name, bool allow_existing) {
    std::error_code ec;
    if (!allow_existing) {
        if (fs::exists(dir, ec)) {
            if (!fs::is_directory(dir, ec) || !fs::is_empty(dir, ec)) {
                std::cerr << "fool: '" << dir.string() << "' already exists and is not empty (use `fool init` to initialize in place)\n";
                return 1;
            }
        }
    }

    const fs::path abs_dir = fs::absolute(dir, ec).lexically_normal();
    const fs::path base = abs_dir.filename().empty() ? abs_dir.parent_path() : abs_dir;
    const std::string name = explicit_name.empty() ? sanitize_package_name(base.filename().string()) : std::string(explicit_name);
    if (!is_valid_package_name(name)) {
        std::cerr << "fool: invalid package name '" << name << "' (start with a letter; use letters, digits, '-' or '_')\n";
        return 2;
    }

    fs::create_directories(dir, ec);
    if (ec) {
        std::cerr << "fool: cannot create '" << dir.string() << "': " << ec.message() << "\n";
        return 1;
    }

    std::string manifest = "[package]\nname = \"" + name + "\"\nversion = \"0.1.0\"\nfool = \">=" + std::string(fool::compiler_version()) + "\"\n";
    manifest += "\n[dependencies]\n";

    bool wrote_manifest = false;
    bool wrote_any = false;
    if (!write_file_if_missing(dir / "fool.toml", manifest, wrote_manifest)) return 1;
    wrote_any |= wrote_manifest;
    if (!write_file_if_missing(dir / ".gitignore", ".fool_build/\noverwrite.toml\n", wrote_any)) return 1;
    if (is_lib) {
        if (!write_file_if_missing(dir / "lib" / "lib.fo", "pub fn answer() -> i32 {\n    return 42;\n}\n", wrote_any)) return 1;
    } else {
        if (!write_file_if_missing(dir / "src" / "main.fo", "fn main() -> i32 {\n    return 0;\n}\n", wrote_any)) return 1;
    }

    if (wrote_manifest) {
        std::cout << "fool: created " << (is_lib ? "library" : "application") << " package '" << name << "' in '" << dir.generic_string() << "'\n";
    } else if (wrote_any) {
        std::cout << "fool: kept existing 'fool.toml' in '" << dir.generic_string() << "' (added missing project files)\n";
    } else {
        std::cout << "fool: project files already exist in '" << dir.generic_string() << "'\n";
    }
    return 0;
}

int cmd_new_or_init(bool is_init, const std::vector<std::string>& args) {
    bool is_lib = false;
    std::string name;
    std::string target;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--lib") {
            is_lib = true;
        } else if (arg == "--name") {
            if (i + 1 >= args.size()) {
                std::cerr << "fool: --name requires a package name\n";
                return 2;
            }
            name = args[++i];
        } else if (arg.starts_with("--name=")) {
            name = arg.substr(7);
        } else if (arg.starts_with("-")) {
            std::cerr << "fool: unknown option '" << arg << "' for '" << (is_init ? "init" : "new") << "'\n";
            return 2;
        } else if (target.empty()) {
            target = arg;
        } else {
            std::cerr << "fool: unexpected argument '" << arg << "'\n";
            return 2;
        }
    }
    if (!is_init && target.empty()) {
        std::cerr << "fool: usage: fool new <dir> [--lib] [--name <pkg>]\n";
        return 2;
    }
    if (is_init && target.empty()) target = ".";
    return scaffold_project(target, is_lib, name, is_init);
}

/// A command's words, split the way foolc's parse_options reads them, so that the value of an option is never taken for a
/// project or a package.
struct Arguments {
    std::vector<std::string> flags;    ///< options, each followed by its value when it has one
    std::vector<std::string> words;    ///< everything else: project folders, files, package names
    std::vector<std::string> program;  ///< after `--`: for the program `fool run` starts

    /// The value of the last `name`, or empty.
    [[nodiscard]] std::string value(std::string_view name) const {
        std::string result;
        for (size_t i = 0; i + 1 < flags.size(); ++i) {
            if (flags[i] == name) result = flags[i + 1];
        }
        return result;
    }
    [[nodiscard]] bool has(std::string_view name) const { return std::ranges::find(flags, name) != flags.end(); }
};

Arguments split(const std::vector<std::string>& args) {
    // keep in step with the options of parse_options (src/Driver/Options.cpp) that read the next word
    constexpr std::string_view kTakeValue[] = {"-o", "-I", "-D", "-j", "--jobs", "--std-root", "--target", "--profile",
                                               "--clang", "--precise", "--check-level", "--cache-dir", "--explain"};
    Arguments out;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--") {
            out.program.assign(args.begin() + static_cast<std::ptrdiff_t>(i) + 1, args.end());
            break;
        }
        if (!arg.starts_with("-")) {
            out.words.push_back(arg);
            continue;
        }
        out.flags.push_back(arg);
        if (std::ranges::find(kTakeValue, arg) != std::end(kTakeValue) && i + 1 < args.size()) out.flags.push_back(args[++i]);
    }
    return out;
}

std::vector<std::string> command(std::vector<std::string> head, const std::vector<std::string>& tail) {
    head.insert(head.end(), tail.begin(), tail.end());
    return head;
}

/// Target triple selected by command-line flags, else the profile's target, else the host.
std::string selected_target(const fool::Manifest& manifest, const Arguments& args) {
    std::string profile = args.value("--profile");
    if (profile.empty()) profile = args.has("--release") || args.has("--lto") ? "release" : "debug";
    std::string triple = args.value("--target");
    if (triple.empty()) {
        if (const std::optional<fool::Profile> found = manifest.profile(profile); found) triple = found->m_target;
    }
    if (triple.empty()) triple = std::string(fool::platform::host_os()) + "-" + std::string(fool::platform::host_arch());
    return triple;
}

/// Where `foolc --build <target>` puts the program when no `-o` names it; empty when `target` is not inside a project.
fs::path project_program(const std::string& target, const Arguments& args) {
    std::error_code ec;
    fs::path entry = fs::absolute(target, ec).lexically_normal();
    if (entry.filename().empty()) entry = entry.parent_path();
    fool::DiagnosticEngine quiet;   // foolc reports the manifest's problems
    quiet.set_echo(false);
    if (fs::is_directory(entry, ec)) {
        const fool::Manifest folder = fool::load_manifest(entry, quiet);
        const fs::path src = fs::is_directory(entry / folder.m_src, ec) ? entry / folder.m_src : entry;
        entry = src / folder.m_main_file;
    }
    fs::path dir = entry.parent_path();
    while (!fs::is_regular_file(dir / "fool.toml", ec)) {
        if (dir.parent_path() == dir) return {};
        dir = dir.parent_path();
    }
    const fool::Manifest manifest = fool::load_manifest(dir, quiet);
    std::string profile = args.value("--profile");
    if (profile.empty()) profile = args.has("--release") || args.has("--lto") ? "release" : "debug";
    return fool::program_path(manifest, dir, selected_target(manifest, args), profile, entry.stem().string());
}

/// What to call `target` when it is a project folder with a library entry and no program entry ("'kit' is a library package
/// (no 'src/main.fo')"); empty for anything else (including broken manifests and projects whose build steps generate the entry).
std::string library_package(const std::string& target, const Arguments& args) {
    std::error_code ec;
    const fs::path dir(target);
    if (!fs::is_regular_file(dir / "fool.toml", ec)) return {};
    fool::DiagnosticEngine quiet;
    quiet.set_echo(false);
    const fool::Manifest manifest = fool::load_manifest(dir, quiet);
    if (quiet.has_errors()) return {};   // let foolc report the real manifest error
    const fs::path src = fs::is_directory(dir / manifest.m_src, ec) ? dir / manifest.m_src : dir;
    const fs::path lib = fs::is_directory(dir / manifest.m_lib, ec) ? dir / manifest.m_lib : dir;
    if (fs::is_regular_file(src / manifest.m_main_file, ec) || !fs::is_regular_file(lib / manifest.m_lib_file, ec)) return {};
    const std::string triple = selected_target(manifest, args);
    const std::string_view target_os = std::string_view(triple).substr(0, triple.find('-'));
    std::string profile = args.value("--profile");
    if (profile.empty()) profile = args.has("--release") || args.has("--lto") ? "release" : "debug";
    const std::optional<fool::Profile> found = manifest.profile(profile);
    if (fool::generated_entry_path(manifest, dir, target_os, found ? found->m_features : std::vector<std::string>{})) return {};
    return "'" + (manifest.m_name.empty() ? target : manifest.m_name) + "' is a library package (no '" + manifest.m_src + "/" +
           manifest.m_main_file + "')";
}

int cmd_build(const std::string& foolc, const Arguments& args) {
    std::error_code ec;
    const std::string target = args.words.empty() ? std::string(".") : args.words.front();
    if (const std::string library = args.words.size() <= 1 ? library_package(target, args) : std::string(); !library.empty()) {
        if (args.has("-o")) {
            std::cerr << "fool: " << library << "; nothing to link with -o\n";
            return 2;
        }
        std::cout << "fool: " << library << "; checking library\n";
        return run_external(command({foolc, "--project", "-I", target}, args.flags));
    }
    std::vector<std::string> argv = command({foolc, "--build"}, args.words);
    if (args.words.empty()) argv.push_back(".");
    return run_external(command(std::move(argv), args.flags));
}

int cmd_run(const std::string& foolc, const Arguments& args) {
    if (args.words.size() > 1) {
        std::cerr << "fool: 'run' takes one project folder or entry file; put the program's arguments after `--`\n";
        return 2;
    }
    const std::string target = args.words.empty() ? std::string(".") : args.words.front();
    if (const std::string library = library_package(target, args); !library.empty()) {
        std::cerr << "fool: " << library << "; there is no program to run\n";
        return 2;
    }
    std::error_code ec;
    fs::path program;
    fs::path scratch;   // a single file without -o: built in a fresh folder, removed after the run
    std::vector<std::string> build = command({foolc, "--build", target}, args.flags);
    if (const std::string output = args.value("-o"); !output.empty()) {
        program = fs::absolute(output, ec);   // a bare name would be searched in the PATH
#ifdef _WIN32
        // Windows only starts a file with a program extension, and foolc writes exactly the `-o` it is given
        if (program.extension() != ".exe" && program.extension() != ".EXE") {
            program += ".exe";
            build.insert(build.end(), {"-o", program.string()});   // the last `-o` wins
        }
#endif
    } else if (program = project_program(target, args); program.empty()) {
        std::random_device random;
        do {
            scratch = fs::temp_directory_path() / ("fool-run-" + std::to_string(random()));
        } while (!fs::create_directory(scratch, ec) && !ec);
        if (ec) {
            std::cerr << "fool: cannot create '" << scratch.string() << "': " << ec.message() << "\n";
            return 1;
        }
        program = scratch / fs::path(target).stem();
#ifdef _WIN32
        program += ".exe";
#endif
        build.push_back("-o");
        build.push_back(program.string());
    }
    int status = run_external(build);
    if (status == 0) status = run_external(command({program.string()}, args.program));
    if (!scratch.empty()) fs::remove_all(scratch, ec);
    return status;
}

int cmd_check(const std::string& foolc, const Arguments& args) {
    std::error_code ec;
    const bool project = args.words.empty() || (args.words.size() == 1 && fs::is_directory(args.words.front(), ec));
    if (!project) return run_external(command(command({foolc}, args.words), args.flags));
    const std::string dir = args.words.empty() ? std::string(".") : args.words.front();
    return run_external(command({foolc, "--project", "-I", dir}, args.flags));
}

fool::cli::FetchOptions make_fetch_options(const fs::path& project_dir, const Arguments& args) {
    fool::cli::FetchOptions fetch;
    fool::DiagnosticEngine quiet;
    quiet.set_echo(false);
    const fool::Manifest manifest = fool::load_manifest(project_dir, quiet);
    const std::string triple = selected_target(manifest, args);
    const size_t dash = triple.find('-');
    fetch.m_target_os = std::string(std::string_view(triple).substr(0, dash));
    if (dash != std::string::npos) fetch.m_target_arch = triple.substr(dash + 1);
    std::string profile = args.value("--profile");
    if (profile.empty()) profile = args.has("--release") || args.has("--lto") ? "release" : "debug";
    if (const std::optional<fool::Profile> found = manifest.profile(profile); found) {
        fetch.m_profile_features = found->m_features;
    }
    return fetch;
}

int cmd_install(const std::string& foolc, const Arguments& args) {
    if (args.words.size() > 1) {
        std::cerr << "fool: 'install' takes at most one project folder\n";
        return 2;
    }
    const std::string dir = args.words.empty() ? std::string(".") : args.words.front();
    const fool::cli::FetchOptions fetch = make_fetch_options(dir, args);
    if (const int status = fool::cli::fetch_git_dependencies(dir, fetch); status != 0) return status;
    std::vector<std::string> argv{foolc, "--project"};
    if (!args.has("-I")) argv.insert(argv.end(), {"-I", dir});
    return run_external(command(std::move(argv), args.flags));
}

int cmd_update(const std::string& foolc, const Arguments& args) {
    const std::string dir = args.has("-I") ? args.value("-I") : std::string(".");
    fool::cli::FetchOptions fetch = make_fetch_options(dir, args);
    if (args.words.empty()) {
        fetch.m_update_all = true;
    } else {
        fetch.m_update_names.insert(args.words.begin(), args.words.end());
    }
    if (const int status = fool::cli::fetch_git_dependencies(dir, fetch); status != 0) return status;
    std::string list;
    for (const std::string& name : args.words) list += (list.empty() ? "" : ",") + name;
    std::vector<std::string> argv{foolc, "--project"};
    if (!args.has("-I")) argv.insert(argv.end(), {"-I", "."});
    argv.push_back(list.empty() ? std::string("--update-lock") : "--update-lock=" + list);
    return run_external(command(std::move(argv), args.flags));
}

int cmd_packages(const std::string& foolc, const Arguments& args) {
    if (args.words.size() > 1 || (!args.words.empty() && args.has("-I"))) {
        std::cerr << "fool: 'packages' takes one project folder\n";
        return 2;
    }
    std::vector<std::string> argv{foolc, "--project", "--show-packages"};
    if (!args.has("-I")) argv.insert(argv.end(), {"-I", args.words.empty() ? std::string(".") : args.words.front()});
    return run_external(command(std::move(argv), args.flags));
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cout << kUsage;
        return 0;
    }
    const std::string_view cmd = argv[1];
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc - 2));
    for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);

    if (cmd == "--help" || cmd == "-h" || cmd == "help") {
        std::cout << kUsage;
        return 0;
    }
    if (cmd == "--version" || cmd == "-v" || cmd == "version") {
        std::cout << "fool " << fool::compiler_version() << "\n";
        return 0;
    }
    if (cmd == "new") return cmd_new_or_init(false, args);
    if (cmd == "init") return cmd_new_or_init(true, args);

    const std::string foolc = find_foolc(argv[0]);
    if (cmd == "install" || cmd == "i") return cmd_install(foolc, split(args));
    if (cmd == "build") return cmd_build(foolc, split(args));
    if (cmd == "run") return cmd_run(foolc, split(args));
    if (cmd == "check") return cmd_check(foolc, split(args));
    if (cmd == "update") return cmd_update(foolc, split(args));
    if (cmd == "packages") return cmd_packages(foolc, split(args));

    if (cmd == "add" || cmd == "remove" || cmd == "vendor" ||
        cmd == "tree" || cmd == "test" || cmd == "fmt" || cmd == "doc" || cmd == "publish") {
        std::cerr << "fool: '" << cmd << "' is not implemented yet\n";
        return 2;
    }

    std::cerr << "fool: unknown command '" << cmd << "' (run `fool --help` for usage)\n";
    return 2;
}
