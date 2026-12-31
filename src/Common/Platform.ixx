/**
 * @file Platform.ixx
 * @brief Module fool.platform: the few things foolc needs from the operating system directly, a thread with a large stack, starting a
 *        program without a shell, with its own working folder and environment, and reading a whole file in one call.
 * @details <windows.h> is included only by the implementation unit (Platform.cpp), in its global module fragment, so none of its
 *          macros reach a unit that imports this module.
 */

module;

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module fool.platform;

export namespace fool::platform {

/// Host operating system name as Fool targets name it (`windows`, `darwin`, `freebsd`, `linux`).
[[nodiscard]] std::string_view host_os();

/// Host processor name as Fool targets name it (`aarch64`, `x86_64`).
[[nodiscard]] std::string_view host_arch();

/// Absolute path of the currently running executable (empty if unavailable).
[[nodiscard]] std::filesystem::path executable_path();

/// Stack reserved for the thread that runs the compiler. Every pass is recursive over the tree, so the stack decides how deep a
/// program may nest; the parser's limit (Parser::MAX_NESTING) is chosen to fit in it. Reserving costs only address space: memory is
/// committed as the stack grows.
inline constexpr std::size_t COMPILER_STACK_BYTES = sizeof(void*) >= 8 ? std::size_t{512} * 1024 * 1024 : std::size_t{64} * 1024 * 1024;

/// Runs `body(context)` on a new thread whose stack reserves `stack_bytes`, waits for it, and returns its result. When no such
/// thread can be created, runs it on the calling thread instead.
int run_with_stack(std::size_t stack_bytes, int (*body)(void*), void* context);

/// What `read_file` reports.
enum class ReadStatus { Ok, Missing, TooLarge, Failed };

/// Reads the whole file into `out` (replacing its content): one open, the size from the open file, one read. A file larger than
/// `max_bytes` is not read. Windows: the path is opened by its UTF-16 name, so any file name works whatever the code page.
/// Missing: there is no such file (or folder on the way); Failed: it exists but cannot be read (a folder, no access, an I/O error).
ReadStatus read_file(const std::filesystem::path& path, std::string& out, std::size_t max_bytes = std::size_t{1} << 30);

/// What `run_process` reports.
struct ProcessResult {
    bool m_started{false};      ///< false: the program could not be started (see m_error)
    int m_status{0};            ///< its exit status, when it was started
    std::string m_error;        ///< why it could not be started
};

/// One environment variable to set (a value) or remove (nullopt) for the child only.
using EnvironmentChange = std::pair<std::string, std::optional<std::string>>;

/// Starts `argv[0]` with the arguments `argv` and waits for it; no shell is involved, so no character of an argument is interpreted.
/// The child gets its own working folder and environment (this process's variables with `environment` applied), so several may run
/// at once from different threads. `cwd` empty: the current folder. `capture_stdout` / `capture_stderr` not empty: the program's
/// standard output / error is written to that file (otherwise it is this process's). Standard input is this process's.
///
/// Windows: a name without a folder is searched in `cwd` and then the PATH, with the extensions of PATHEXT; a relative path is taken
/// from `cwd`. A `.bat` / `.cmd` file can only run through cmd.exe, which would interpret its arguments, so one that contains `%`,
/// `"`, `!` or a line break is refused. Only the three standard handles are inherited.
///
/// Linux / macOS / FreeBSD: fork and exec, as `sh` finds a command: a name with a '/' is taken from `cwd`, any other name is searched
/// in the PATH (the child's, after `environment`). Descriptors other than the three standard ones are not inherited. A program that
/// ends on a signal reports 128 + the signal number.
ProcessResult run_process(const std::vector<std::string>& argv, const std::filesystem::path& cwd, const std::vector<EnvironmentChange>& environment,
                          const std::filesystem::path& capture_stdout, const std::filesystem::path& capture_stderr = {});

} // namespace fool::platform
