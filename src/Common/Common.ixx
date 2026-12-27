//
// Created by jmbab on 05-11-2026.
//

/**
 * @file Common.ixx
 * @brief Core performance primitives for the Fool compiler frontend.
 * @details Implements a linear memory bump arena allocator to achieve O(1) AST allocations
 *          and 32-bit interned symbol identifiers for single-cycle string equality checks.
 */

module;

#include <climits>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <filesystem>
#include <new>
#include <ranges>
#include <type_traits>
#include <utility>

export module fool.common;

export namespace fool {

/// `dynamic_cast<To>(from)` for a pointer `To`, with its answer remembered for each dynamic type: the C++ runtime of the MSVC ABI
/// compares type names on every dynamic_cast (about 80 ns), and the compiler's passes ask "which kind of node is this?" millions
/// of times. The answer for a pointer is the offset from it to the result (or "not one"), which is the same for every object of
/// one dynamic type, found by the vtable pointer at the start of the object (no class of the compiler has a virtual base).
template <class To, class From>
[[nodiscard]] To fast_cast(From* from) {
    static_assert(std::is_pointer_v<To>, "fast_cast casts pointers");
    using Target = std::remove_cv_t<std::remove_pointer_t<To>>;
    if constexpr (std::is_base_of_v<Target, std::remove_cv_t<From>>) {
        return static_cast<To>(from);   // an upcast needs no lookup
    } else {
        static_assert(std::is_polymorphic_v<From>, "fast_cast casts from a polymorphic class");
        if (from == nullptr) return nullptr;
        struct Entry {
            const void* m_vptr;
            std::ptrdiff_t m_offset;
        };
        constexpr std::ptrdiff_t NOT_ONE = PTRDIFF_MIN;
        constexpr size_t SLOTS = 64;   // per (To, From): more than the dynamic types one cast meets
        thread_local Entry table[SLOTS]{};
        const void* const vptr = *reinterpret_cast<const void* const*>(from);
        Entry& entry = table[(reinterpret_cast<std::uintptr_t>(vptr) >> 4) % SLOTS];
        if (entry.m_vptr != vptr) {
            To const result = dynamic_cast<To>(from);
            entry.m_vptr = vptr;
            entry.m_offset = result == nullptr ? NOT_ONE
                                               : reinterpret_cast<const volatile char*>(result) - reinterpret_cast<const volatile char*>(from);
        }
        if (entry.m_offset == NOT_ONE) return nullptr;
        return reinterpret_cast<To>(const_cast<char*>(reinterpret_cast<const volatile char*>(from)) + entry.m_offset);
    }
}

/**
 * @typedef SymbolID
 * @brief 32-bit compact handle representing an interned string token or identifier.
 */
using SymbolID = uint32_t;

/**
 * @brief Renders every element of `range` with `render` and puts `separator` between the results.
 * @details `join(types, ", ", [](TypeId t) { return text(t); })` replaces the loop that appends `i != 0 ? ", " : ""`.
 */
template <std::ranges::input_range Range, typename Render>
[[nodiscard]] std::string join(Range&& range, std::string_view separator, Render&& render) {
    std::string out;
    bool first = true;
    for (auto&& element : range) {
        if (!first) out += separator;
        first = false;
        out += render(element);
    }
    return out;
}

/**
 * @def INVALID_SYMBOL_ID
 * @brief Sentinel value indicating an unassigned or invalid interned symbol.
 */
constexpr SymbolID INVALID_SYMBOL_ID = 0;

/**
 * @struct SourceLocation
 * @brief Represents a single line, column, and byte offset inside a source file.
 */
struct SourceLocation {
    // 1. Member variables FIRST on top with 'm_' prefix
    uint32_t m_line{1};
    uint32_t m_column{1};
    uint32_t m_offset{0};

    // 2. Constructors in the MIDDLE
    SourceLocation() = default;
    SourceLocation(uint32_t line, uint32_t column, uint32_t offset)
        : m_line(line), m_column(column), m_offset(offset) {}
};

/**
 * @struct SourceSpan
 * @brief Continuous span bounded by start and end source locations.
 */
struct SourceSpan {
    // 1. Member variables FIRST on top with 'm_' prefix
    SourceLocation m_start;
    SourceLocation m_end;

    // 2. Constructors in the MIDDLE
    SourceSpan() = default;
    SourceSpan(SourceLocation start, SourceLocation end)
        : m_start(start), m_end(end) {}
};

/**
 * @enum FileRole
 * @brief Categorical file role derived from Fool file extension triad (.fo, .fl, .fex).
 */
enum class FileRole : uint8_t {
    Interface,       ///< .fo: Interface outline, public classes, interfaces, and signatures
    Implementation,  ///< .fl: Core algorithmic logic and function bodies
    ExternalOverlay, ///< .fex: Foreign ABI bindings (@extern), kernel syscalls, and patch overlays
    Unknown
};

/**
 * @brief Classifies a Fool source file based on its 2-char / 3-char extension.
 * @param path The filesystem path to check.
 * @return FileRole Categorized file role.
 */
inline FileRole classify_fool_file(const std::filesystem::path& path) {
    auto ext = path.extension().string();
    if (ext == ".fo")  return FileRole::Interface;
    if (ext == ".fl")  return FileRole::Implementation;
    if (ext == ".fex") return FileRole::ExternalOverlay;
    return FileRole::Unknown;
}

/**
 * @class Arena
 * @brief High-performance linear bump allocator.
 * @details Emits contiguous blocks of memory for AST nodes. Avoids individual malloc/free
 *          heap churn and pointer indirection overhead, matching the memory model of compilers like Jai.
 */
class Arena {
    /// Intrusive record, itself bump-allocated, that remembers how to destroy one arena object.
    struct DtorRecord {
        void (*m_destroy)(void*);
        void* m_object;
        DtorRecord* m_next;
    };

    // 1. Member variables FIRST on top with 'm_' prefix
    std::vector<char*> m_chunks;
    std::vector<size_t> m_chunk_sizes;
    char* m_current_chunk{nullptr};
    size_t m_current_capacity{0};
    size_t m_offset{0};
    size_t m_chunk_size{4 * 1024 * 1024};
    DtorRecord* m_dtor_head{nullptr}; ///< LIFO list of non-trivially destructible objects

public:
    // 2. Constructors and Destructors in the MIDDLE
    explicit Arena(size_t chunk_size = 4 * 1024 * 1024)
        : m_chunk_size(chunk_size) {
        alloc_chunk(m_chunk_size);
    }

    ~Arena() {
        run_destructors();
        for (char* chunk : m_chunks) {
            std::free(chunk);
        }
    }

    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    // 3. Member functions LAST at the bottom

    /// Constructs a T in the arena. Objects owning heap memory (std::vector, std::string members,
    /// virtual destructors, ...) are registered so that reset() / ~Arena() destroy them in reverse order.
    template <typename T, typename... Args>
    T* create(Args&&... args) {
        void* mem = allocate(sizeof(T), alignof(T));
        T* obj = ::new (mem) T(std::forward<Args>(args)...);
        if constexpr (!std::is_trivially_destructible_v<T>) {
            auto* rec = static_cast<DtorRecord*>(allocate(sizeof(DtorRecord), alignof(DtorRecord)));
            rec->m_destroy = [](void* p) { static_cast<T*>(p)->~T(); };
            rec->m_object = obj;
            rec->m_next = m_dtor_head;
            m_dtor_head = rec;
        }
        return obj;
    }

    void* allocate(size_t bytes, size_t alignment = 8) {
        m_offset = (m_offset + alignment - 1) & ~(alignment - 1);
        if (m_offset + bytes > m_current_capacity) {
            size_t next_size = (bytes + alignment > m_chunk_size) ? (bytes + alignment) * 2 : m_chunk_size;
            alloc_chunk(next_size);
            m_offset = (m_offset + alignment - 1) & ~(alignment - 1);
        }
        void* ptr = m_current_chunk + m_offset;
        m_offset += bytes;
        return ptr;
    }

    void reset() {
        run_destructors();
        if (!m_chunks.empty()) {
            for (size_t i = 1; i < m_chunks.size(); ++i) {
                std::free(m_chunks[i]);
            }
            m_chunks.resize(1);
            m_chunk_sizes.resize(1);
            m_current_chunk = m_chunks[0];
            m_current_capacity = m_chunk_sizes[0];
            m_offset = 0;
        }
    }

private:
    void run_destructors() {
        for (DtorRecord* rec = m_dtor_head; rec != nullptr; rec = rec->m_next) {
            rec->m_destroy(rec->m_object);
        }
        m_dtor_head = nullptr;
    }

    void alloc_chunk(size_t size) {
        auto* chunk = static_cast<char*>(std::malloc(size));
        m_chunks.push_back(chunk);
        m_chunk_sizes.push_back(size);
        m_current_chunk = chunk;
        m_current_capacity = size;
        m_offset = 0;
    }
};

/**
 * @class StringInterner
 * @brief Global string deduplication pool.
 * @details Transforms identifier string views into unique 32-bit integers to allow
 *          O(1) identifier comparisons across all compiler passes without string hashing or strcmp.
 */
class StringInterner {
    // 1. Member variables FIRST on top with 'm_' prefix
    Arena m_arena{256 * 1024};
    std::vector<std::string_view> m_storage;
    std::unordered_map<std::string_view, SymbolID> m_string_to_id;

public:
    // 2. Constructors and Destructors in the MIDDLE
    static StringInterner& get();

    // 3. Member functions LAST at the bottom
    SymbolID intern(std::string_view str);
    [[nodiscard]] std::string_view resolve(SymbolID id) const;

private:
    StringInterner();
};

/**
 * @struct Wide128
 * @brief A 128-bit two's complement integer from two 64-bit words, for constants of the types `i128` and `u128`.
 * @details Portable on purpose: MSVC, one of foolc's compilers, has no `__int128`. Whether the bits are read as signed is the
 *          caller's choice, as in the machine: `less` and `less_unsigned`, `shr` and `shr_unsigned`, `to_string(is_signed)`.
 *          Speed does not matter here (constants are folded once), so division is the plain shift-and-subtract.
 */
struct Wide128 {
    // 1. Member variables
    uint64_t m_low{0};
    uint64_t m_high{0};

    // 2. Constructors
    static constexpr Wide128 of(int64_t value) { return {static_cast<uint64_t>(value), value < 0 ? ~uint64_t{0} : 0}; }
    static constexpr Wide128 of_unsigned(uint64_t value) { return {value, 0}; }
    static constexpr Wide128 words(uint64_t high, uint64_t low) { return {low, high}; }

    // 3. Member functions
    [[nodiscard]] constexpr bool negative() const { return (m_high >> 63) != 0; }
    [[nodiscard]] constexpr bool is_zero() const { return m_low == 0 && m_high == 0; }
    [[nodiscard]] constexpr bool operator==(const Wide128&) const = default;
    [[nodiscard]] constexpr Wide128 operator~() const { return {~m_low, ~m_high}; }
    [[nodiscard]] constexpr Wide128 operator&(const Wide128& o) const { return {m_low & o.m_low, m_high & o.m_high}; }
    [[nodiscard]] constexpr Wide128 operator|(const Wide128& o) const { return {m_low | o.m_low, m_high | o.m_high}; }
    [[nodiscard]] constexpr Wide128 operator^(const Wide128& o) const { return {m_low ^ o.m_low, m_high ^ o.m_high}; }
    [[nodiscard]] constexpr Wide128 operator+(const Wide128& o) const {
        const uint64_t low = m_low + o.m_low;
        return {low, m_high + o.m_high + (low < m_low ? 1 : 0)};
    }
    [[nodiscard]] constexpr Wide128 operator-() const { return (~*this) + Wide128{1, 0}; }
    [[nodiscard]] constexpr Wide128 operator-(const Wide128& o) const { return *this + (-o); }
    /// The low 128 bits of the product (the same bits whether the operands are read as signed or not).
    [[nodiscard]] constexpr Wide128 operator*(const Wide128& o) const {
        uint64_t high = 0;
        const uint64_t low = multiply_64(m_low, o.m_low, high);
        return {low, high + m_low * o.m_high + m_high * o.m_low};
    }
    [[nodiscard]] constexpr Wide128 shl(unsigned n) const {
        if (n == 0) return *this;
        if (n >= 128) return {};
        if (n >= 64) return {0, m_low << (n - 64)};
        return {m_low << n, (m_high << n) | (m_low >> (64 - n))};
    }
    [[nodiscard]] constexpr Wide128 shr_unsigned(unsigned n) const {
        if (n == 0) return *this;
        if (n >= 128) return {};
        if (n >= 64) return {m_high >> (n - 64), 0};
        return {(m_low >> n) | (m_high << (64 - n)), m_high >> n};
    }
    [[nodiscard]] constexpr Wide128 shr(unsigned n) const {   ///< arithmetic: the sign bit fills
        if (!negative()) return shr_unsigned(n);
        return ~((~*this).shr_unsigned(n));
    }
    [[nodiscard]] constexpr bool less_unsigned(const Wide128& o) const { return m_high != o.m_high ? m_high < o.m_high : m_low < o.m_low; }
    [[nodiscard]] constexpr bool less(const Wide128& o) const {
        if (negative() != o.negative()) return negative();
        return less_unsigned(o);
    }
    /// Unsigned quotient and remainder; `divisor` is not zero.
    constexpr void divide_unsigned(const Wide128& divisor, Wide128& quotient, Wide128& remainder) const {
        quotient = {};
        remainder = {};
        for (int bit = 127; bit >= 0; --bit) {
            remainder = remainder.shl(1);
            remainder.m_low |= shr_unsigned(static_cast<unsigned>(bit)).m_low & 1;
            if (!remainder.less_unsigned(divisor)) {
                remainder = remainder - divisor;
                if (bit >= 64) quotient.m_high |= uint64_t{1} << (bit - 64);
                else quotient.m_low |= uint64_t{1} << bit;
            }
        }
    }
    /// Whether the value, read as signed (`value_signed`) or not, is in the range of an integer type `bits` wide (at most 128).
    [[nodiscard]] constexpr bool fits(unsigned bits, bool value_signed, bool type_signed) const {
        if (value_signed && negative()) {
            if (!type_signed) return false;
            return !less(-(Wide128{1, 0}.shl(bits - 1)));   // at least -2^(bits - 1)
        }
        // a non-negative value: below 2^bits, or 2^(bits - 1) for a signed type
        const unsigned limit = type_signed ? bits - 1 : bits;
        return limit >= 128 || less_unsigned(Wide128{1, 0}.shl(limit));
    }
    /// The decimal text, the bits read as signed or not.
    [[nodiscard]] std::string to_string(bool is_signed) const {
        Wide128 magnitude = *this;
        const bool minus = is_signed && negative();
        if (minus) magnitude = -magnitude;
        if (magnitude.m_high == 0) return (minus ? "-" : "") + std::to_string(magnitude.m_low);
        std::string digits;
        const Wide128 ten{10, 0};
        while (!magnitude.is_zero()) {
            Wide128 quotient, remainder;
            magnitude.divide_unsigned(ten, quotient, remainder);
            digits.insert(digits.begin(), static_cast<char>('0' + remainder.m_low));
            magnitude = quotient;
        }
        return (minus ? "-" : "") + digits;
    }
    /// The value of `digits` (no prefix, no sign) in `base` 2, 10 or 16; false when it has more than 128 bits or a stray character.
    static constexpr bool parse(std::string_view digits, unsigned base, Wide128& out) {
        out = {};
        if (digits.empty()) return false;
        for (const char c : digits) {
            unsigned digit = 0;
            if (c >= '0' && c <= '9') digit = static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') digit = static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') digit = static_cast<unsigned>(c - 'A' + 10);
            else return false;
            if (digit >= base) return false;
            const Wide128 scaled = out * Wide128{base, 0};
            Wide128 back, rest;
            scaled.divide_unsigned(Wide128{base, 0}, back, rest);
            if (!(back == out)) return false;   // the multiplication overflowed
            const Wide128 next = scaled + Wide128{digit, 0};
            if (next.less_unsigned(scaled)) return false;
            out = next;
        }
        return true;
    }

private:
    static constexpr uint64_t multiply_64(uint64_t a, uint64_t b, uint64_t& high) {
        const uint64_t a_low = a & 0xFFFFFFFFu, a_high = a >> 32, b_low = b & 0xFFFFFFFFu, b_high = b >> 32;
        const uint64_t p0 = a_low * b_low, p1 = a_low * b_high, p2 = a_high * b_low, p3 = a_high * b_high;
        const uint64_t middle = (p0 >> 32) + (p1 & 0xFFFFFFFFu) + (p2 & 0xFFFFFFFFu);
        high = p3 + (p1 >> 32) + (p2 >> 32) + (middle >> 32);
        return (middle << 32) | (p0 & 0xFFFFFFFFu);
    }
};

} // namespace fool
