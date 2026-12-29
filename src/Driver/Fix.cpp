/**
 * @file Fix.cpp
 * @brief `foolc --fix`: the edits that diagnostics suggest, applied to the source files (or printed, with `--dry-run`).
 */

module;

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.driver.options;

namespace fool::driver {

namespace {

namespace fs = std::filesystem;

struct SourceFile {
    std::string m_text;
    bool m_read{false};
    std::vector<FixEdit> m_taken;   ///< in the order taken
};

/// The line (from 1) that byte `offset` of `text` is on.
uint32_t line_of(std::string_view text, uint32_t offset) {
    return 1 + static_cast<uint32_t>(std::count(text.begin(), text.begin() + std::min<size_t>(offset, text.size()), '\n'));
}

/// The edit still fits the file: its bytes are there, on the line they were on, and read what they read.
bool still_fits(std::string_view text, const FixEdit& edit) {
    if (edit.m_begin > edit.m_end || edit.m_end > text.size()) return false;
    if (edit.m_line != 0 && line_of(text, edit.m_begin) != edit.m_line) return false;
    return text.substr(edit.m_begin, edit.m_end - edit.m_begin) == edit.m_old;
}

bool overlaps(const FixEdit& a, const FixEdit& b) {
    if (a.m_begin == a.m_end || b.m_begin == b.m_end) return a.m_begin == b.m_begin || (a.m_begin > b.m_begin && a.m_begin < b.m_end) || (b.m_begin > a.m_begin && b.m_begin < a.m_end);
    return a.m_begin < b.m_end && b.m_begin < a.m_end;
}

bool same(const FixEdit& a, const FixEdit& b) { return a.m_begin == b.m_begin && a.m_end == b.m_end && a.m_text == b.m_text; }

/// The whole lines [first, last] of `text` that hold bytes [begin, end).
std::pair<size_t, size_t> lines_around(std::string_view text, size_t begin, size_t end) {
    const size_t first = text.rfind('\n', begin == 0 ? 0 : begin - 1);
    const size_t start = (first == std::string_view::npos || begin == 0) ? 0 : first + 1;
    size_t stop = text.find('\n', std::max(begin, end));
    if (stop == std::string_view::npos) stop = text.size();
    return {start, stop};
}

std::string without_cr(std::string_view line) {
    std::string out(line);
    std::erase(out, '\r');
    return out;
}

} // namespace

size_t apply_fixes(const std::vector<Fix>& fixes, const bool dry_run, std::ostream& out) {
    std::map<std::string, SourceFile> files;
    std::vector<std::pair<const Fix*, size_t>> taken;   // a fix and how many of its edits were new
    size_t skipped = 0;
    for (const Fix& fix : fixes) {
        bool fits = true;
        size_t fresh = 0;
        for (const FixEdit& edit : fix.m_edits) {
            SourceFile& file = files[edit.m_file];
            if (!file.m_read) {
                std::ifstream in(fs::path(edit.m_file), std::ios::binary);
                file.m_text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                file.m_read = true;
            }
            const bool repeated = std::ranges::any_of(file.m_taken, [&](const FixEdit& other) { return same(other, edit); });
            if (repeated) continue;   // the same fix, reported twice (a generic checked per instance)
            if (!still_fits(file.m_text, edit) || std::ranges::any_of(file.m_taken, [&](const FixEdit& other) { return overlaps(other, edit); })) fits = false;
            ++fresh;
        }
        if (fresh == 0) continue;
        if (!fits) {
            ++skipped;
            continue;
        }
        for (const FixEdit& edit : fix.m_edits) {
            SourceFile& file = files[edit.m_file];
            if (!std::ranges::any_of(file.m_taken, [&](const FixEdit& other) { return same(other, edit); })) file.m_taken.push_back(edit);
        }
        taken.emplace_back(&fix, fresh);
    }

    size_t changed_files = 0;
    for (auto& [path, file] : files) {
        if (file.m_taken.empty()) continue;
        ++changed_files;
        std::vector<FixEdit> edits = file.m_taken;
        if (dry_run) {
            std::ranges::sort(edits, {}, &FixEdit::m_begin);
            out << "--- " << path << "\n";
            for (const FixEdit& edit : edits) {
                const auto [start, stop] = lines_around(file.m_text, edit.m_begin, edit.m_end);
                std::string after = file.m_text.substr(start, stop - start);
                after.replace(edit.m_begin - start, edit.m_end - edit.m_begin, edit.m_text);
                out << "@@ line " << line_of(file.m_text, edit.m_begin) << "\n";
                std::istringstream old_lines(file.m_text.substr(start, stop - start));
                for (std::string line; std::getline(old_lines, line);) out << "-" << without_cr(line) << "\n";
                std::istringstream new_lines(after);
                for (std::string line; std::getline(new_lines, line);) out << "+" << without_cr(line) << "\n";
            }
            continue;
        }
        // from the end, so the offsets before each edit stay as they were
        std::ranges::stable_sort(edits, [](const FixEdit& a, const FixEdit& b) { return a.m_begin > b.m_begin; });
        std::string text = file.m_text;
        for (const FixEdit& edit : edits) text.replace(edit.m_begin, edit.m_end - edit.m_begin, edit.m_text);
        std::ofstream write(fs::path(path), std::ios::binary | std::ios::trunc);
        write << text;
        if (!write) out << "foolc: cannot write '" << path << "'\n";
    }
    out << "foolc: " << (dry_run ? "would apply " : "applied ") << taken.size() << " fix(es) in " << changed_files << " file(s)";
    if (skipped != 0) out << "; " << skipped << " left out (the file changed since, or another fix touches the same place)";
    out << "\n";
    return taken.size();
}

} // namespace fool::driver
