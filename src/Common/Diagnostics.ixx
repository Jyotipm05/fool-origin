/**
 * @file Diagnostics.ixx
 * @brief Compiler-wide diagnostic collection (errors, warnings, notes).
 * @details Every pass reports through a DiagnosticEngine instead of writing to std::cerr directly.
 *          The driver derives its exit code from the error count, and the test harness can
 *          compare collected diagnostics against `// expect-error:` annotations.
 */

module;

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module fool.diagnostics;

import fool.common;

export namespace fool {

enum class Severity : uint8_t {
    Note,
    Warning,
    Error
};

/**
 * @struct FixEdit
 * @brief One edit of a fix: the bytes [m_begin, m_end) of a file become m_text (an insertion when they are equal).
 * @details m_line / m_column are where m_begin was when the source was read; `foolc --fix` applies the edit only while the file
 *          still has that offset on that line and m_old there, so a changed file (or a span into macro output) is left alone.
 */
struct FixEdit {
    // 1. Member variables
    std::string m_file;     ///< empty: the file of the diagnostic it belongs to
    uint32_t m_begin{0};
    uint32_t m_end{0};
    uint32_t m_line{0};
    uint32_t m_column{0};
    std::string m_old;      ///< the text it replaces (empty for an insertion)
    std::string m_text;

    // 3. Member functions
    /// `text` put in at `at`
    [[nodiscard]] static FixEdit insert(SourceLocation at, std::string text, std::string file = {}) {
        return FixEdit{std::move(file), at.m_offset, at.m_offset, at.m_line, at.m_column, {}, std::move(text)};
    }
    /// `span`, which reads `old`, becomes `text`
    [[nodiscard]] static FixEdit replace(SourceSpan span, std::string old, std::string text, std::string file = {}) {
        return FixEdit{std::move(file), span.m_start.m_offset, span.m_end.m_offset, span.m_start.m_line, span.m_start.m_column, std::move(old), std::move(text)};
    }
};

/**
 * @struct Fix
 * @brief What a diagnostic suggests, as words (`insert ';'`) and as edits that `foolc --fix` applies.
 */
struct Fix {
    std::string m_label;
    std::vector<FixEdit> m_edits;
};

/// Where every fix goes as it is reported, when set (`foolc --fix`): one list for all the engines of a run.
inline std::vector<Fix>* g_fix_sink = nullptr;

/**
 * @struct Diagnostic
 * @brief A single reported message with its originating file and span.
 */
struct Diagnostic {
    // 1. Member variables
    Severity m_severity{Severity::Error};
    std::string m_file;
    SourceSpan m_span;
    std::string m_message;
    std::string_view m_code;   ///< an error's entry in docs/errors.md (`T0340`): a letter for the phase (P parse, T check, L lower and link) and a number
    std::optional<Fix> m_fix;  ///< the edit that removes it, when the message's own advice is mechanical

    // 2. Constructors
    Diagnostic() = default;
    Diagnostic(Severity severity, std::string file, SourceSpan span, std::string message, std::string_view code = {})
        : m_severity(severity), m_file(std::move(file)), m_span(span), m_message(std::move(message)), m_code(code) {}

    // 3. Member functions
    [[nodiscard]] std::string format() const {
        const char* label = (m_severity == Severity::Error) ? "error"
                          : (m_severity == Severity::Warning) ? "warning" : "note";
        std::string out;
        if (m_file.empty() && m_span.m_start.m_line == 0) {
            out = "foolc: ";   // about the command line, not a place in a file (`-D kit/level=1`)
        } else {
            out = m_file.empty() ? std::string("<input>") : m_file;
            out += ":" + std::to_string(m_span.m_start.m_line) + ":" + std::to_string(m_span.m_start.m_column);
            out += ": ";
        }
        out += label;
        if (!m_code.empty()) {
            out += "[";
            out += m_code;
            out += "]";
        }
        out += ": ";
        out += m_message;
        return out;
    }
};

/// How a check that can refuse correct code reports (design-async.md 6.3): an error (the default), a warning, or nothing.
enum class CheckLevel : uint8_t { Error, Warn, Off };

/**
 * @struct CheckLevels
 * @brief The levels set for the named checks, by `[checks]` in fool.toml / overwrite.toml and by `--check-level` / `--unchecked`.
 */
struct CheckLevels {
    // 1. Member variables
    std::vector<std::pair<std::string, CheckLevel>> m_set;   ///< in the order they were set: a later one wins
    bool m_show_unchecked{false};                            ///< `--show-unchecked`: a check that is off still notes each place

    // 3. Member functions
    static constexpr std::string_view NAMES[] = {"spawn-borrow", "sendable", "shareable", "await-lock", "lambda-escape"};

    [[nodiscard]] static bool known(std::string_view name) {
        for (const std::string_view known_name : NAMES) {
            if (known_name == name) return true;
        }
        return false;
    }
    [[nodiscard]] static std::optional<CheckLevel> parse(std::string_view level) {
        if (level == "error") return CheckLevel::Error;
        if (level == "warn") return CheckLevel::Warn;
        if (level == "off") return CheckLevel::Off;
        return std::nullopt;
    }
    void set(std::string name, CheckLevel level) { m_set.emplace_back(std::move(name), level); }
    /// `later` on top of these (the command line over the project file).
    void add(const CheckLevels& later) {
        m_set.insert(m_set.end(), later.m_set.begin(), later.m_set.end());
        m_show_unchecked = m_show_unchecked || later.m_show_unchecked;
    }
    [[nodiscard]] CheckLevel level(std::string_view name) const {
        for (auto it = m_set.rbegin(); it != m_set.rend(); ++it) {
            if (it->first == name) return it->second;
        }
        return name == "await-lock" ? CheckLevel::Warn : CheckLevel::Error;
    }
};

/**
 * @class DiagnosticEngine
 * @brief Collects diagnostics; optionally echoes them to stderr as they are reported.
 */
class DiagnosticEngine {
    // 1. Member variables FIRST on top with 'm_' prefix
    std::vector<Diagnostic> m_diagnostics;
    std::string m_current_file;
    size_t m_error_count{0};
    size_t m_warning_count{0};
    bool m_echo{true};

public:
    // 2. Constructors and Destructors in the MIDDLE
    DiagnosticEngine() = default;
    ~DiagnosticEngine() = default;

    // 3. Member functions LAST at the bottom
    void set_current_file(std::string file) { m_current_file = std::move(file); }
    void set_echo(bool echo) { m_echo = echo; }
    [[nodiscard]] const std::string& current_file() const { return m_current_file; }

    /// `code`: an error's entry in docs/errors.md; every error has one (tests/negative fails on an error without)
    void report(Severity severity, SourceSpan span, std::string message, std::string_view code = {}) {
        if (severity == Severity::Error) ++m_error_count;
        if (severity == Severity::Warning) ++m_warning_count;
        m_diagnostics.emplace_back(severity, m_current_file, span, std::move(message), code);
        if (m_echo) std::cerr << m_diagnostics.back().format() << "\n";
    }

    void error(SourceSpan span, std::string_view code, std::string message) { report(Severity::Error, span, std::move(message), code); }
    void warning(SourceSpan span, std::string message) { report(Severity::Warning, span, std::move(message)); }
    void note(SourceSpan span, std::string message) { report(Severity::Note, span, std::move(message)); }

    /// The fix of the diagnostic reported last (call it right after reporting): shown below the message, applied by `foolc --fix`.
    void fix(std::string label, std::vector<FixEdit> edits) {
        if (m_diagnostics.empty() || edits.empty()) return;
        Diagnostic& last = m_diagnostics.back();
        for (FixEdit& edit : edits) {
            if (edit.m_file.empty()) edit.m_file = last.m_file;
        }
        last.m_fix = Fix{std::move(label), std::move(edits)};
        if (m_echo) std::cerr << "  fix: " << last.m_fix->m_label << " (foolc --fix applies it)\n";
        if (g_fix_sink != nullptr) g_fix_sink->push_back(*last.m_fix);
    }

    [[nodiscard]] size_t error_count() const { return m_error_count; }
    [[nodiscard]] size_t warning_count() const { return m_warning_count; }
    [[nodiscard]] bool has_errors() const { return m_error_count != 0; }
    [[nodiscard]] const std::vector<Diagnostic>& diagnostics() const { return m_diagnostics; }

    void clear() {
        m_diagnostics.clear();
        m_error_count = 0;
        m_warning_count = 0;
    }
};

} // namespace fool
