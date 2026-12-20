//
// Split out of main.cpp.
//

/**
 * @file Expect.ixx
 * @brief Test mode: the `// expect-error:` and `// expect-warning:` comments of a file, and matching them against what the
 *        checker reported.
 */

module;

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

export module fool.driver.expect;

import fool.diagnostics;

export namespace fool::driver {

/// One `// expect-...: text` comment: a diagnostic of this severity on this line whose message contains the text.
struct Expectation {
    // 1. Member variables FIRST
    fool::Severity m_severity{fool::Severity::Error};
    size_t m_line{0};
    std::string m_text;
    bool m_matched{false};
};

/// The expectations of a source file; a comment on its own line applies to the next line.
std::vector<Expectation> parse_expectations(const std::string& source);

/// Returns true when the reported diagnostics match the annotations exactly, and reports each mismatch on stderr. Errors must
/// always be annotated; warnings only when the file contains at least one `expect-warning` marker.
bool verify_expectations(const std::filesystem::path& path, std::vector<Expectation>& expectations, const fool::DiagnosticEngine& diag);

} // namespace fool::driver
