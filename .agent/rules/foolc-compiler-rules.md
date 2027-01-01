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

## 2. C++23 Modules Conventions
- The compiler is C++23 with named modules only: `.ixx` interface units, `.cpp` implementation units, **no headers**.
- All subsystems are modularized: `export module fool.<subsystem>;` (`fool.common`, `fool.diagnostics`, `fool.platform`,
  `fool.lexer`, `fool.ast`, `fool.parser`, `fool.macros`, `fool.sema`, `fool.borrow`, `fool.hir`, `fool.mir`, `fool.llvm`,
  `fool.bmi`, `fool.toml`, `fool.manifest`, `fool.resolve`, `fool.buildscript`). Each imports only modules below it in
  `docs/source-structure.md` §4; MIR never looks at the AST or the checker, the LLVM emitter reads only MIR.
- Global module fragments are used for headers:
  ```cpp
  module;
  #include <cstdint>
  #include <vector>
  export module fool.ast;
  ```
- **Include Order Invariant**: In non-module translation units (`src/main.cpp`), standard `#include <...>` headers **must strictly precede** all `import fool.<subsystem>;` declarations to prevent MSVC IFC redefinition collisions.
- **Module partitions** (`fool.sema` is `Sema/Sema.ixx` re-exporting `:base`, `:const_eval`, `:symbols`, `:checker`; `fool.hir` is `HIR/HIR.ixx` re-exporting `:core` and `:lowerer`, whose `Lowerer` is not exported and whose members are defined in `HIR/Lower*.cpp`): a partition name must not be a C++ keyword (`fool.sema:consteval` is silently not seen by clang-scan-deps, and CMake then fails with "does not provide a module interface unit or partition"). Implementation files write `module fool.sema;`, never `module fool.sema:part;` (only MSVC reads that as an implementation partition; other compilers make it an internal partition). Implementation units see only the imports of the primary interface, not those made inside partitions (clang 19, which CI uses, rejects code that relies on them; clang 22 accepts it): the primary interface keeps a plain `import` of every module its implementation files use, and a file that uses a partition's non-exported declarations imports that partition (`import :lowerer;`). A class shared by several implementation files goes in an interface partition, never a header included after the module line (definitions attached to a named module may appear in only one translation unit). Keep a partition's global module fragment to the headers its declarations need: clang 22 crashed (mangling `std::apply`) compiling `MIR.ixx` while `:lowerer` also included `<functional>`, `<algorithm>` and `<ranges>`, and stopped once they were removed.

## 3. Memory & Performance Discipline
- AST nodes and intermediate compilation structures must be allocated via the linear bump `fool::Arena`. Never allocate AST nodes with raw `new` or `std::make_unique`.
- Strings, tokens, and identifiers must be interned into 32-bit `fool::SymbolID` via `fool::StringInterner::get()` for $O(1)$ equality checks.

- HIR and MIR data are ordinary owning C++ (not arena-allocated).
- **The AST is immutable after parsing.** Passes keep side tables (expression types, resolved calls); Pass 0 never mutates the tree,
  so one tree can be checked under several `@target` / template configurations.
- **Argument evaluation order is unspecified** (right-to-left on the Windows ABI): never write `x->field` and `std::move(x)` in one
  call; compute into locals first. Never hold a `const Type&` into the HIR type table across an `intern` call (the vector reallocates).

## 4. Parser Progress Guarantee
- Pratt and recursive descent parsers must guarantee monotonic cursor advancement during error recovery.
- In `Parser::consume(TokenKind k, std::string_view err_msg)`, never enter an infinite loop when an expected token is missing. Always synchronize or advance.

- The parser refuses nesting deeper than `Parser::MAX_NESTING` (10 000) with one error; every later pass recurses, and the driver
  runs on a 512 MiB stack (`COMPILER_STACK_BYTES`).

## 5. Automated Build Tool Constraint
- Follow the existing configs in `.idea/` or `CMakePresets.json` when running `cmake`, `ctest`, or builds.
- Ask the user before creating new CMake presets.
- Automated tests belong inside the project folder (`tests/` and configured build dirs). Hands-on or exploratory testing that can leave messy artifacts belongs outside the project, in `../sandbox`.

## 5b. BMI Codec Invariant
- Any new or changed AST field must be written and read in `src/Module/BMICodec.cpp`, and `BMI_FORMAT_VERSION` (`BMICache.ixx`)
  must be bumped. The `--bmi-roundtrip` golden runs catch a forgotten field only if a fixture exercises it: add one.

## 5c. Never Drop Silently
- A function HIR cannot lower stays "not lowerable yet: <reason> (line N)"; one the LLVM emitter cannot emit is listed as
  `; not emitted: <function>: <reason>`. `--build` refuses only what `main` reaches. Keep this property for every new feature.
- The checker is conservative: an undeterminable type is never reported. A missed error is acceptable; a wrong one is not.

## 6. Test Scripts Must Read Child Output as UTF-8 (Windows)
- In the CMake test scripts under `tests/` (`run_program.cmake`, `run_cases.cmake`, `cache/cache_cycle.cmake`, `build_steps/run_steps.cmake`, ...), every `execute_process` that captures `OUTPUT_VARIABLE` / `ERROR_VARIABLE` and compares or prints it **must pass `ENCODING UTF-8`**.
- Why: on Windows, `execute_process` defaults to `ENCODING AUTO`, which decodes child output with the console code page (e.g. CP437). Fool programs and `foolc` write UTF-8 bytes, so any non-ASCII text (`é`, `€`, emoji) is re-encoded into mojibake and the comparison fails, while the same test passes on Linux/macOS.
- Symptom: an "output differs" failure where expected and actual differ only in non-ASCII characters (seen in `programs/utf8_io`).
- Diagnose by dumping the program's raw output bytes (`./prog < prog.stdin | od -An -tx1`): if the bytes are valid UTF-8, the bug is in the test harness, not the compiler or runtime.
- Also read expectation sources with `file(STRINGS ... ENCODING UTF-8)`.

## 7. Platform and Memory-Safety Pitfalls (found by CI)
Details: `docs/source-structure.md` (§5 Conventions, §8 Build).
- **No pointers from a pass's result into the pass.** Anything `hir::lower` (or another pass) returns must not point at a member
  or local of the pass object: it is destroyed before the backend reads the result (ASan stack-use-after-return). Allocate in
  the arena or use a `static`.
- **No self-owned assignment.** `x = *x.m_pointee;` frees the source mid-copy when `x` owns it through a `shared_ptr`. Write
  `x = StaticType(*x.m_pointee);` (copy first). Same for any `x = *x.child`.
- **No C formatting.** No `printf`/`snprintf`/`sprintf`; use `std::format`, and `std::format_to(std::back_inserter(s), ...)`
  when appending. Read-only text parameters take `std::string_view`.
- **macOS builds** need `-DCMAKE_OSX_SYSROOT="$(xcrun --show-sdk-path)"` with Homebrew LLVM (else `xlocale.h` not found
  during module scanning). **Sanitizers:** `cmake --preset asan|ubsan`; run them after changes to lowering or to data that
  passes hold pointers into.
- **CI checkout:** the repository uses SHA-256 object IDs, which `actions/checkout` cannot fetch; keep the manual
  `git init --object-format=sha256` fetch step in `.github/workflows/ci.yml`. macOS runners: `macos-15` or newer.
