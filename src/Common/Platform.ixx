/**
 * @file Platform.ixx
 * @brief Module fool.platform: the few things foolc needs from the operating system directly, a thread with a large stack and (on
 *        Windows) starting a program without a shell.
 * @details <windows.h> is included only by the implementation unit (Platform.cpp), in its global module fragment, so none of its
 *          macros reach a unit that imports this module.
 */

module;

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

export module fool.platform;

export namespace fool::platform {

/// Stack reserved for the thread that runs the compiler. Every pass is recursive over the tree, so the stack decides how deep a
/// program may nest; the parser's limit (Parser::MAX_NESTING) is chosen to fit in it. Reserving costs only address space: memory is
/// committed as the stack grows.
inline constexpr std::size_t COMPILER_STACK_BYTES = sizeof(void*) >= 8 ? std::size_t{512} * 1024 * 1024 : std::size_t{64} * 1024 * 1024;

/// Runs `body(context)` on a new thread whose stack reserves `stack_bytes`, waits for it, and returns its result. When no such
/// thread can be created, runs it on the calling thread instead.
int run_with_stack(std::size_t stack_bytes, int (*body)(void*), void* context);

/// What `run_process` reports.
struct ProcessResult {
    bool m_started{false};      ///< false: the program could not be started (see m_error)
    int m_status{0};            ///< its exit status, when it was started
    std::string m_error;        ///< why it could not be started
};

/// One environment variable to set (a value) or remove (nullopt) for the child only.
using EnvironmentChange = std::pair<std::string, std::optional<std::string>>;

#ifdef _WIN32
/// Starts `argv[0]` with the arguments `argv` and waits for it; no shell is involved, so no character of an argument is interpreted.
/// The program is looked up like a command: a name without a folder is searched in `cwd` and then the PATH, with the extensions of
/// PATHEXT; a relative path is taken from `cwd`. A `.bat` / `.cmd` file can only run through cmd.exe, which would interpret its
/// arguments, so one that contains `%`, `"`, `!` or a line break is refused. `cwd` empty: the current folder. `capture_stdout` not
/// empty: the program's standard output is written to that file (standard error stays the console's).
ProcessResult run_process(const std::vector<std::string>& argv, const std::filesystem::path& cwd, const std::vector<EnvironmentChange>& environment,
                          const std::filesystem::path& capture_stdout);
#endif

} // namespace fool::platform
