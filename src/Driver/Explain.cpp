/**
 * @file Explain.cpp
 * @brief `foolc --explain <code>`: the section of docs/errors.md for an error code, from the text built into foolc.
 */

module;

#include <cctype>
#include <ostream>
#include <string>
#include <string_view>

module fool.driver.options;

namespace fool::driver {

namespace {

/// docs/errors.md in pieces (one string literal of MSVC holds at most 16 KB); CMake writes them from the file.
constexpr std::string_view ERRORS_DOC[] = {
#include "errors_doc.inc"
};

} // namespace

bool explain_error(std::string_view code, std::ostream& out) {
    std::string wanted;
    for (const char c : code) wanted += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    std::string doc;
    for (const std::string_view piece : ERRORS_DOC) doc += piece;
    const std::string heading = "\n## " + wanted + ":";
    const size_t start = wanted.empty() ? std::string::npos : doc.find(heading);
    if (start == std::string::npos) {
        out << "foolc: no error code '" << code << "'; codes look like P0013, T0046 or L0093 (the list is docs/errors.md)\n";
        return false;
    }
    size_t end = doc.find("\n## ", start + 1);
    if (end == std::string::npos) end = doc.size();
    out << std::string_view(doc).substr(start + 1, end - start - 1);
    if (doc[end - 1] != '\n') out << '\n';
    return true;
}

} // namespace fool::driver
