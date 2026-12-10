# `foolc` Compiler Implementation Rules

This rule defines engineering constraints, structural invariants, and safety guidelines for the C++ implementation of the `foolc` compiler.

## 1. Strict C++ Class & Struct Layout Invariant
Every `class` and `struct` in `src/` must adhere to this exact structural ordering:
```cpp
class ExampleSubsystem {
    // 1. Member variables FIRST on top with 'm_' prefix
    Arena& m_arena;
    DiagnosticEngine& m_diag;
    size_t m_state{0};

public:
    // 2. Constructors and Destructors in the MIDDLE
    ExampleSubsystem(Arena& arena, DiagnosticEngine& diag)
        : m_arena(arena), m_diag(diag) {}
    ~ExampleSubsystem() = default;

    // 3. Member functions LAST at the bottom
    void execute();
    [[nodiscard]] size_t get_state() const;
};
```
- In plain `struct` data types (e.g. AST nodes), fields are declared first, followed by constructors, followed by helper methods.

## 2. C++20 / C++23 Modules Conventions
- All subsystems are modularized: `export module fool.<subsystem>;`.
- Global module fragments are used for headers:
  ```cpp
  module;
  #include <cstdint>
  #include <vector>
  export module fool.ast;
  ```
- **Include Order Invariant**: In non-module translation units (`src/main.cpp`), standard `#include <...>` headers **must strictly precede** all `import fool.<subsystem>;` declarations to prevent MSVC IFC redefinition collisions.

## 3. Memory & Performance Discipline
- AST nodes and intermediate compilation structures must be allocated via the linear bump `fool::Arena`. Never allocate AST nodes with raw `new` or `std::make_unique`.
- Strings, tokens, and identifiers must be interned into 32-bit `fool::SymbolID` via `fool::StringInterner::get()` for $O(1)$ equality checks.

## 4. Parser Progress Guarantee
- Pratt and recursive descent parsers must guarantee monotonic cursor advancement during error recovery.
- In `Parser::consume(TokenKind k, std::string_view err_msg)`, never enter an infinite loop when an expected token is missing. Always synchronize or advance.

## 5. Automated Build Tool Constraint
- **NEVER** run `cmake`, `ctest`, or any build commands without the user's explicit permission.

## 6. Test Scripts Must Read Child Output as UTF-8 (Windows)
- In the CMake test scripts under `tests/` (`run_program.cmake`, `run_cases.cmake`, `cache/cache_cycle.cmake`, `build_steps/run_steps.cmake`, ...), every `execute_process` that captures `OUTPUT_VARIABLE` / `ERROR_VARIABLE` and compares or prints it **must pass `ENCODING UTF-8`**.
- Why: on Windows, `execute_process` defaults to `ENCODING AUTO`, which decodes child output with the console code page (e.g. CP437). Fool programs and `foolc` write UTF-8 bytes, so any non-ASCII text (`é`, `€`, emoji) is re-encoded into mojibake and the comparison fails, while the same test passes on Linux/macOS.
- Symptom: an "output differs" failure where expected and actual differ only in non-ASCII characters (seen in `programs/utf8_io`).
- Diagnose by dumping the program's raw output bytes (`./prog < prog.stdin | od -An -tx1`): if the bytes are valid UTF-8, the bug is in the test harness, not the compiler or runtime.
- Also read expectation sources with `file(STRINGS ... ENCODING UTF-8)`.
