/**
 * @file Platform.cpp
 * @brief Implementation unit of fool.platform: a thread with a large stack, and starting a program without a shell
 *        (CreateProcessW on Windows, fork and execve elsewhere).
 * @details <windows.h> is included here, in the global module fragment, so its macros stay in this unit.
 */

module;

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <iostream>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <cwctype>
#else
#include <cerrno>
#include <cstring>
#include <mutex>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#if defined(__APPLE__)
#include <cstdint>
#include <mach-o/dyld.h>
#endif

module fool.platform;

namespace fool::platform {

namespace {

struct ThreadCall {
    int (*m_body)(void*);
    void* m_context;
    int m_result{0};
};

} // namespace

#ifdef _WIN32

namespace {

DWORD WINAPI thread_entry(LPVOID argument) {
    auto* call = static_cast<ThreadCall*>(argument);
    call->m_result = call->m_body(call->m_context);
    return 0;
}

std::wstring widen(const std::string& text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::string narrow(const std::wstring& text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring upper(std::wstring text) {
    for (wchar_t& c : text) c = static_cast<wchar_t>(std::towupper(c));
    return text;
}

std::string last_error_text() {
    const DWORD code = GetLastError();
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                                        reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wstring text = length != 0 && buffer != nullptr ? std::wstring(buffer, length) : L"error " + std::to_wstring(code);
    if (buffer != nullptr) LocalFree(buffer);
    while (!text.empty() && (text.back() == L'\n' || text.back() == L'\r' || text.back() == L'.')) text.pop_back();
    return narrow(text);
}

/// One argument as the C runtime's command-line parser reads it back (CommandLineToArgvW): quoted when it has a space, a tab or a
/// quote, with a quote escaped by a backslash and the backslashes before a quote (or before the closing quote) doubled.
void append_quoted(std::wstring& line, const std::wstring& argument) {
    if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        line += argument;
        return;
    }
    line += L'"';
    size_t backslashes = 0;
    for (const wchar_t c : argument) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') line.append(backslashes * 2 + 1, L'\\');
        else line.append(backslashes, L'\\');
        backslashes = 0;
        line += c;
    }
    line.append(backslashes * 2, L'\\');
    line += L'"';
}

std::optional<std::wstring> variable(const std::wstring& name, const std::vector<EnvironmentChange>& environment) {
    for (const auto& [changed, value] : environment | std::views::reverse) {
        if (upper(widen(changed)) == upper(name)) return value ? std::optional(widen(*value)) : std::nullopt;
    }
    const DWORD size = GetEnvironmentVariableW(name.c_str(), nullptr, 0);
    if (size == 0) return std::nullopt;
    std::wstring value(size, L'\0');
    value.resize(GetEnvironmentVariableW(name.c_str(), value.data(), size));
    return value;
}

std::vector<std::wstring> split(const std::wstring& text, wchar_t separator) {
    std::vector<std::wstring> parts;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = std::min(text.find(separator, start), text.size());
        if (end > start) parts.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return parts;
}

bool is_file(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

/// The file a command name stands for, found the way cmd.exe finds it (see run_process).
std::optional<std::filesystem::path> find_program(const std::string& name, const std::filesystem::path& cwd, const std::vector<EnvironmentChange>& environment) {
    const std::filesystem::path written(widen(name));
    std::vector<std::wstring> extensions = split(upper(variable(L"PATHEXT", environment).value_or(L".COM;.EXE;.BAT;.CMD")), L';');
    const auto with_extensions = [&](const std::filesystem::path& candidate) -> std::optional<std::filesystem::path> {
        if (candidate.has_extension() && is_file(candidate)) return candidate;
        for (const std::wstring& extension : extensions) {
            std::filesystem::path with = candidate;
            with += extension;
            if (is_file(with)) return with;
        }
        return std::nullopt;
    };
    if (written.has_parent_path() || written.has_root_name()) return with_extensions(written.is_absolute() ? written : cwd / written);
    if (const auto here = with_extensions(cwd / written)) return here;
    for (const std::wstring& folder : split(variable(L"PATH", environment).value_or(L""), L';')) {
        if (const auto found = with_extensions(std::filesystem::path(folder) / written)) return found;
    }
    return std::nullopt;
}

/// The environment block of the child: this process's variables with the changes made, sorted as Windows expects.
std::wstring environment_block(const std::vector<EnvironmentChange>& environment) {
    std::vector<std::wstring> entries;
    if (wchar_t* strings = GetEnvironmentStringsW()) {
        for (const wchar_t* entry = strings; *entry != L'\0'; entry += std::wcslen(entry) + 1) entries.emplace_back(entry);
        FreeEnvironmentStringsW(strings);
    }
    const auto key = [](const std::wstring& entry) { return upper(entry.substr(0, entry.find(L'=', 1))); };   // `=C:=C:\x` keeps its leading '='
    for (const auto& [name, value] : environment) {
        const std::wstring wanted = upper(widen(name));
        std::erase_if(entries, [&](const std::wstring& entry) { return key(entry) == wanted; });
        if (value) entries.push_back(widen(name) + L"=" + widen(*value));
    }
    std::ranges::stable_sort(entries, {}, key);
    std::wstring block;
    for (const std::wstring& entry : entries) block += entry + L'\0';
    block += L'\0';
    return block;
}

/// An inheritable copy of `handle`, or null when there is none to copy (no console, say).
HANDLE inheritable(HANDLE handle) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return nullptr;
    HANDLE copy = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &copy, 0, TRUE, DUPLICATE_SAME_ACCESS)) return nullptr;
    return copy;
}

} // namespace

int run_with_stack(std::size_t stack_bytes, int (*body)(void*), void* context) {
    ThreadCall call{body, context};
    HANDLE thread = CreateThread(nullptr, stack_bytes, thread_entry, &call, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (thread == nullptr) return body(context);
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return call.m_result;
}

ProcessResult run_process(const std::vector<std::string>& argv, const std::filesystem::path& cwd, const std::vector<EnvironmentChange>& environment,
                          const std::filesystem::path& capture_stdout, const std::filesystem::path& capture_stderr) {
    ProcessResult result;
    if (argv.empty() || argv.front().empty()) {
        result.m_error = "no program to run";
        return result;
    }
    std::error_code ec;
    const std::filesystem::path folder = cwd.empty() ? std::filesystem::current_path(ec) : cwd;
    if (!std::filesystem::is_directory(folder, ec)) {
        result.m_error = "the folder '" + folder.string() + "' does not exist";
        return result;
    }
    const std::optional<std::filesystem::path> program = find_program(argv.front(), folder, environment);
    if (!program) {
        result.m_error = "cannot find the program '" + argv.front() + "' (in '" + folder.string() + "' or on the PATH)";
        return result;
    }

    std::wstring application;
    std::wstring line;
    const std::wstring extension = upper(program->extension().wstring());
    if (extension == L".BAT" || extension == L".CMD") {
        // cmd.exe reads the line itself: inside quotes `&|<>^()` are plain, but `%` and `!` still expand and `"` ends the quotes.
        std::vector<std::wstring> parts{program->wstring()};
        for (size_t k = 1; k < argv.size(); ++k) parts.push_back(widen(argv[k]));
        for (const std::wstring& part : parts) {
            if (part.find_first_of(L"%!\"\r\n") != std::wstring::npos) {
                result.m_error = "cannot pass '" + narrow(part) + "' to the batch file '" + program->string() +
                                 "': cmd.exe would interpret its '%', '!', '\"' or line break (run an .exe, or pass the value in a file)";
                return result;
            }
        }
        wchar_t system[MAX_PATH];
        const UINT length = GetSystemDirectoryW(system, MAX_PATH);
        application = std::wstring(system, length) + L"\\cmd.exe";
        line = L"cmd.exe /d /s /c \"";
        for (size_t k = 0; k < parts.size(); ++k) line += (k == 0 ? L"\"" : L" \"") + parts[k] + L"\"";
        line += L"\"";
    } else {
        application = program->wstring();
        append_quoted(line, application);
        for (size_t k = 1; k < argv.size(); ++k) {
            line += L' ';
            append_quoted(line, widen(argv[k]));
        }
    }

    // The capture files are inheritable, but the handle list below keeps them out of every other child (several may start at once).
    const auto open_capture = [&](const std::filesystem::path& path, HANDLE& handle) {
        if (path.empty()) return true;
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        handle = CreateFileW(path.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) return true;
        handle = nullptr;
        result.m_error = "cannot write '" + path.string() + "': " + last_error_text();
        return false;
    };
    HANDLE capture_out = nullptr;
    HANDLE capture_err = nullptr;
    if (!open_capture(capture_stdout, capture_out)) return result;
    if (!open_capture(capture_stderr, capture_err)) {
        if (capture_out != nullptr) CloseHandle(capture_out);
        return result;
    }
    HANDLE in = inheritable(GetStdHandle(STD_INPUT_HANDLE));
    HANDLE out = capture_out != nullptr ? capture_out : inheritable(GetStdHandle(STD_OUTPUT_HANDLE));
    HANDLE err = capture_err != nullptr ? capture_err : inheritable(GetStdHandle(STD_ERROR_HANDLE));
    std::vector<HANDLE> handles;
    for (HANDLE handle : {in, out, err}) {
        if (handle != nullptr && std::ranges::find(handles, handle) == handles.end()) handles.push_back(handle);
    }

    // Only these three handles reach the child, whatever else this process has open.
    SIZE_T list_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &list_size);
    std::vector<char> list_memory(list_size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list_memory.data());
    const bool have_list = !handles.empty() && InitializeProcThreadAttributeList(list, 1, 0, &list_size) &&
                           UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(), handles.size() * sizeof(HANDLE), nullptr, nullptr);

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = in;
    startup.StartupInfo.hStdOutput = out;
    startup.StartupInfo.hStdError = err;
    if (have_list) startup.lpAttributeList = list;

    std::wstring block = environment_block(environment);
    const std::wstring directory = folder.wstring();
    PROCESS_INFORMATION process{};
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);
    const BOOL started = CreateProcessW(application.c_str(), line.data(), nullptr, nullptr, have_list ? TRUE : FALSE,
                                        CREATE_UNICODE_ENVIRONMENT | (have_list ? EXTENDED_STARTUPINFO_PRESENT : 0), block.data(),
                                        directory.empty() ? nullptr : directory.c_str(), &startup.StartupInfo, &process);
    if (!started) result.m_error = "cannot start '" + program->string() + "': " + last_error_text();
    if (have_list) DeleteProcThreadAttributeList(list);
    for (HANDLE handle : handles) CloseHandle(handle);
    if (!started) return result;

    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    result.m_started = true;
    result.m_status = static_cast<int>(code);
    return result;
}

#else

namespace {

void* thread_entry(void* argument) {
    auto* call = static_cast<ThreadCall*>(argument);
    call->m_result = call->m_body(call->m_context);
    return nullptr;
}

} // namespace

int run_with_stack(std::size_t stack_bytes, int (*body)(void*), void* context) {
    ThreadCall call{body, context};
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0) return body(context);
    pthread_t thread;
    const bool created = pthread_attr_setstacksize(&attributes, stack_bytes) == 0 && pthread_create(&thread, &attributes, thread_entry, &call) == 0;
    pthread_attr_destroy(&attributes);
    if (!created) return body(context);
    pthread_join(thread, nullptr);
    return call.m_result;
}

namespace {

/// The child's environment: this process's variables with the changes made.
std::vector<std::string> child_environment(const std::vector<EnvironmentChange>& environment) {
    std::vector<std::string> entries;
    for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) entries.emplace_back(*entry);
    for (const auto& [name, value] : environment) {
        std::erase_if(entries, [&](const std::string& entry) { return entry.size() > name.size() && entry.starts_with(name) && entry[name.size()] == '='; });
        if (value) entries.push_back(name + "=" + *value);
    }
    return entries;
}

bool is_executable(const std::filesystem::path& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && ::access(path.c_str(), X_OK) == 0;
}

/// The file a command name stands for, found as `sh` finds it (see run_process).
std::optional<std::filesystem::path> find_program(const std::string& name, const std::filesystem::path& cwd, const std::vector<std::string>& environment) {
    if (name.find('/') != std::string::npos) {
        const std::filesystem::path written(name);
        return written.is_absolute() ? written : cwd / written;   // exec reports a missing or unusable file itself
    }
    std::string path = "/usr/local/bin:/usr/bin:/bin";
    for (const std::string& entry : environment) {
        if (entry.starts_with("PATH=")) path = entry.substr(5);
    }
    size_t start = 0;
    while (start <= path.size()) {
        const size_t end = std::min(path.find(':', start), path.size());
        const std::filesystem::path folder = end > start ? std::filesystem::path(path.substr(start, end - start)) : std::filesystem::path(".");
        const std::filesystem::path candidate = (folder.is_absolute() ? folder : cwd / folder) / name;
        if (is_executable(candidate)) return candidate;
        start = end + 1;
    }
    return std::nullopt;
}

/// Opens `path` for the child's output, close-on-exec so no other child inherits it; -1 with `error` set when it cannot.
int open_capture(const std::filesystem::path& path, std::string& error) {
    if (path.empty()) return -1;
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) error = "cannot write '" + path.string() + "': " + std::strerror(errno);
    return fd;
}

/// Serialises creating the error pipe and forking, so a pipe made by one thread never leaks into a child forked by another
/// between pipe() and fcntl() (where pipe2 with O_CLOEXEC is missing, as on macOS).
std::mutex g_fork_mutex;

} // namespace

ProcessResult run_process(const std::vector<std::string>& argv, const std::filesystem::path& cwd, const std::vector<EnvironmentChange>& environment,
                          const std::filesystem::path& capture_stdout, const std::filesystem::path& capture_stderr) {
    ProcessResult result;
    if (argv.empty() || argv.front().empty()) {
        result.m_error = "no program to run";
        return result;
    }
    std::error_code ec;
    const std::filesystem::path folder = cwd.empty() ? std::filesystem::current_path(ec) : cwd;
    if (!std::filesystem::is_directory(folder, ec)) {
        result.m_error = "the folder '" + folder.string() + "' does not exist";
        return result;
    }
    const std::vector<std::string> variables = child_environment(environment);
    const std::optional<std::filesystem::path> program = find_program(argv.front(), folder, variables);
    if (!program) {
        result.m_error = "cannot find the program '" + argv.front() + "' on the PATH";
        return result;
    }

    // Everything the child needs is made before fork: between fork and exec only async-signal-safe calls are allowed.
    const std::string program_text = program->string();
    const std::string folder_text = folder.string();
    std::vector<char*> child_argv;
    for (const std::string& argument : argv) child_argv.push_back(const_cast<char*>(argument.c_str()));
    child_argv.push_back(nullptr);
    std::vector<char*> child_envp;
    for (const std::string& entry : variables) child_envp.push_back(const_cast<char*>(entry.c_str()));
    child_envp.push_back(nullptr);

    const int out_fd = open_capture(capture_stdout, result.m_error);
    if (!result.m_error.empty()) return result;
    const int err_fd = open_capture(capture_stderr, result.m_error);
    if (!result.m_error.empty()) {
        if (out_fd >= 0) ::close(out_fd);
        return result;
    }
    if (out_fd < 0) {
        std::cout.flush();
        std::fflush(stdout);
    }
    if (err_fd < 0) {
        std::cerr.flush();
        std::fflush(stderr);
    }

    int report[2] = {-1, -1};   // the child writes errno here when chdir or exec fails; exec closes it otherwise
    pid_t pid = -1;
    {
        const std::lock_guard lock(g_fork_mutex);
        if (::pipe(report) == 0) {
            (void)::fcntl(report[0], F_SETFD, FD_CLOEXEC);
            (void)::fcntl(report[1], F_SETFD, FD_CLOEXEC);
            pid = ::fork();
        }
        if (pid == 0) {
            int failure = 0;
            if (::chdir(folder_text.c_str()) != 0) failure = errno;
            if (failure == 0 && out_fd >= 0 && ::dup2(out_fd, STDOUT_FILENO) < 0) failure = errno;
            if (failure == 0 && err_fd >= 0 && ::dup2(err_fd, STDERR_FILENO) < 0) failure = errno;
            if (failure == 0) {
                ::execve(program_text.c_str(), child_argv.data(), child_envp.data());
                failure = errno;
            }
            [[maybe_unused]] const ssize_t written = ::write(report[1], &failure, sizeof(failure));
            ::_exit(127);
        }
    }
    const int saved_errno = errno;
    if (out_fd >= 0) ::close(out_fd);
    if (err_fd >= 0) ::close(err_fd);
    if (report[1] >= 0) ::close(report[1]);
    if (pid < 0) {
        if (report[0] >= 0) ::close(report[0]);
        result.m_error = "cannot start '" + program_text + "': " + std::strerror(saved_errno);
        return result;
    }

    int failure = 0;
    ssize_t got = 0;
    do {
        got = ::read(report[0], &failure, sizeof(failure));
    } while (got < 0 && errno == EINTR);
    ::close(report[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (got == static_cast<ssize_t>(sizeof(failure))) {
        result.m_error = "cannot start '" + program_text + "' in '" + folder_text + "': " + std::strerror(failure);
        return result;
    }
    result.m_started = true;
    result.m_status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    return result;
}

#endif

#ifdef _WIN32

ReadStatus read_file(const std::filesystem::path& path, std::string& out, std::size_t max_bytes) {
    // share delete: the BMI cache may rename a new entry over this file while it is read
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ReadStatus::Missing : ReadStatus::Failed;
    }
    ReadStatus status = ReadStatus::Ok;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0) {
        status = ReadStatus::Failed;
    } else if (static_cast<unsigned long long>(size.QuadPart) > max_bytes) {
        status = ReadStatus::TooLarge;
    } else {
        out.resize(static_cast<std::size_t>(size.QuadPart));
        std::size_t done = 0;
        while (done < out.size()) {   // ReadFile takes at most 4 GiB minus one at a time
            const DWORD want = static_cast<DWORD>(std::min<std::size_t>(out.size() - done, 1u << 30));
            DWORD got = 0;
            if (!ReadFile(file, out.data() + done, want, &got, nullptr)) { status = ReadStatus::Failed; break; }
            if (got == 0) break;   // the file got shorter while it was read
            done += got;
        }
        out.resize(done);
    }
    CloseHandle(file);
    return status;
}

#else

ReadStatus read_file(const std::filesystem::path& path, std::string& out, std::size_t max_bytes) {
    int fd = -1;
    do {
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return errno == ENOENT || errno == ENOTDIR ? ReadStatus::Missing : ReadStatus::Failed;
    ReadStatus status = ReadStatus::Ok;
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        status = ReadStatus::Failed;
    } else if (static_cast<unsigned long long>(info.st_size) > max_bytes) {
        status = ReadStatus::TooLarge;
    } else {
        out.resize(static_cast<std::size_t>(info.st_size));
        std::size_t done = 0;
        while (done < out.size()) {
            const ssize_t got = ::read(fd, out.data() + done, out.size() - done);
            if (got < 0 && errno == EINTR) continue;
            if (got < 0) { status = ReadStatus::Failed; break; }
            if (got == 0) break;   // the file got shorter while it was read
            done += static_cast<std::size_t>(got);
        }
        out.resize(done);
    }
    ::close(fd);
    return status;
}

#endif

std::string_view host_os() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "darwin";
#elif defined(__FreeBSD__)
    return "freebsd";
#else
    return "linux";
#endif
}

std::string_view host_arch() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#else
    return "x86_64";
#endif
}

std::filesystem::path executable_path() {
#if defined(_WIN32)
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return {};
        if (len < buf.size()) {
            buf.resize(len);
            return std::filesystem::path(buf);
        }
        buf.resize(buf.size() * 2);
    }
#elif defined(__linux__)
    std::error_code ec;
    std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::path{} : exe;
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
    return std::filesystem::path(buf.c_str());
#else
    return {};
#endif
}

} // namespace fool::platform
