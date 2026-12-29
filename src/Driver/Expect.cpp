//
// Split out of main.cpp.
//

/**
 * @file Expect.cpp
 * @brief Reading `// expect-...` comments and matching them against the diagnostics.
 */

module;

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

module fool.driver.expect;

import fool.diagnostics;

namespace fool::driver {

std::vector<Expectation> parse_expectations(const std::string& source) {
    struct Marker { std::string_view m_text; fool::Severity m_severity; };
    static constexpr Marker markers[] = {{"// expect-error:", fool::Severity::Error},
                                         {"// expect-warning:", fool::Severity::Warning}};
    std::vector<Expectation> expectations;
    std::istringstream stream(source);
    std::string line;
    size_t line_number = 0;
    std::vector<Expectation> pending; // standalone markers apply to the next line
    while (std::getline(stream, line)) {
        ++line_number;
        const Marker* found = nullptr;
        size_t pos = std::string::npos;
        for (const Marker& marker : markers) {
            if (size_t at = line.find(marker.m_text); at != std::string::npos) {
                found = &marker;
                pos = at;
            }
        }
        if (found == nullptr) {
            for (Expectation& e : pending) {
                e.m_line = line_number;
                expectations.push_back(std::move(e));
            }
            pending.clear();
            continue;
        }
        std::string text = line.substr(pos + found->m_text.size());
        size_t first = text.find_first_not_of(" \t\r");
        size_t last = text.find_last_not_of(" \t\r");
        text = first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
        Expectation expectation{found->m_severity, line_number, std::move(text), false};
        if (line.find_first_not_of(" \t") == pos) pending.push_back(std::move(expectation));
        else expectations.push_back(std::move(expectation));
    }
    return expectations;
}

bool verify_expectations(const std::filesystem::path& path, std::vector<Expectation>& expectations, const fool::DiagnosticEngine& diag) {
    bool ok = true;
    const bool tracks_warnings = std::ranges::any_of(expectations, [](const Expectation& e) { return e.m_severity == fool::Severity::Warning; });
    std::vector<bool> used(diag.diagnostics().size(), false);
    for (Expectation& expected : expectations) {
        for (size_t i = 0; i < diag.diagnostics().size(); ++i) {
            const fool::Diagnostic& d = diag.diagnostics()[i];
            if (used[i] || d.m_severity != expected.m_severity) continue;
            // the text may start with the code: '// expect-error: [T0046] the condition'
            if (d.m_span.m_start.m_line == expected.m_line &&
                (d.m_message.find(expected.m_text) != std::string::npos ||
                 ("[" + std::string(d.m_code) + "] " + d.m_message).find(expected.m_text) != std::string::npos)) {
                used[i] = true;
                expected.m_matched = true;
                break;
            }
        }
        if (!expected.m_matched) {
            std::cerr << path.string() << ":" << expected.m_line << ": expected "
                      << (expected.m_severity == fool::Severity::Warning ? "warning" : "error") << " containing '"
                      << expected.m_text << "' was not reported\n";
            ok = false;
        }
    }
    for (const fool::Diagnostic& d : diag.diagnostics()) {
        if (d.m_severity == fool::Severity::Error && d.m_code.empty()) {
            std::cerr << "error without a code (every error has one in docs/errors.md): " << d.format() << "\n";
            ok = false;
        }
    }
    for (size_t i = 0; i < diag.diagnostics().size(); ++i) {
        const fool::Diagnostic& d = diag.diagnostics()[i];
        const bool relevant = d.m_severity == fool::Severity::Error || (tracks_warnings && d.m_severity == fool::Severity::Warning);
        if (relevant && !used[i]) {
            std::cerr << "unexpected " << d.format() << "\n";
            ok = false;
        }
    }
    return ok;
}

} // namespace fool::driver
