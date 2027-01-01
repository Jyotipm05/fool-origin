---
name: foolc-compiler-dev
description: Runbook for developing, extending, and refactoring the foolc C++23 compiler, from lexer through Sema, HIR, MIR and the LLVM backend.
---

# `foolc` Compiler Development Skill

Guides work inside `src/`. `docs/source-structure.md` is the detailed map; `.agent/rules/foolc-compiler-rules.md` holds the rules.

## 1. Class & Struct Layout Checklist
Before committing any C++ class or struct in `src/`:
1. **Top**: member variables prefixed with `m_`.
2. **Middle**: constructors and destructors.
3. **Bottom**: member functions and accessors.

```cpp
class TokenStream {
    std::vector<Token> m_tokens;
    size_t m_cursor{0};

public:
    explicit TokenStream(std::vector<Token> tokens) : m_tokens(std::move(tokens)) {}
    ~TokenStream() = default;

    const Token& current() const { return m_tokens[m_cursor]; }
};
```

## 2. Pipeline Map
| Stage | Where | Notes |
| :--- | :--- | :--- |
| Driver | `src/main.cpp` | file / project / test modes, `--build`, dumps; runs on a 512 MiB stack |
| Lexer | `src/Lexer/` | zero-copy tokens, interned identifiers, BOM skip |
| Parser | `src/Parser/Parser.cpp`, `ParserDecl.cpp` | recursive descent + Pratt; recovery must consume tokens |
| Macros | `src/Macro/` | declarative macros, `foolc --expand` |
| BMI cache | `src/Module/BMICache*`, `BMICodec.cpp` | parse-tree cache; bump `BMI_FORMAT_VERSION` on AST changes |
| Packages/build | `src/Module/Manifest*`, `Resolve*`, `Toml*`, `BuildScript*` | `fool.toml`, `fool.lock`, build steps, `[link]` |
| Pass 0 | `src/Sema/SymbolTable.cpp`, `ConstEval.cpp` | `@target`, `@if`, module params, `constx`, visibility (`is_accessible`) |
| Pass 1 | `src/Sema/ModuleGraph.cpp` | import paths, templates, cycles, topological order |
| Pass 2 | `src/Sema/TypeChecker*.cpp`, `CtorChecker.cpp` | types, conversions, receivers, optionals, lambdas, casts, serialize, ctor field init, moves; `impl I for T` promises (`check_interface_impls`) and their coherence (`check_impl_coherence`: `.fo` declaration vs `.fl` block, one per pair, orphan rule by `package_of`) |
| Borrow | `src/Sema/BorrowChecker.cpp` | opt-in `--check-borrow`, intra-procedural |
| HIR | `src/HIR/Lower.cpp`, `Drops.cpp`, `HIR.cpp` | typed/resolved/desugared, monomorphization, drop insertion |
| MIR | `src/MIR/Build.cpp`, `MIR.cpp` | CFG of basic blocks, `mir::verify` |
| LLVM | `src/Codegen/LLVM/` | textual IR, linked by clang (`--build`) |
| Native | `src/Codegen/Native/` | `FastEmitter`, planned |

## 3. Adding / Modifying a Language Feature (in this order)
1. **Lexer**: tokens/keywords in `Lexer.ixx` / `Lexer.cpp`.
2. **AST**: node + fields in `AST.ixx` (arena-allocated, immutable after parsing).
3. **Parser**: parse it; give a clear message for any old spelling being replaced.
4. **BMI codec**: encode/decode every new field; bump `BMI_FORMAT_VERSION`.
5. **Pass 0** if it affects pruning/constants; **Pass 2** for checks. Every walker that switches on statement/expression kinds needs the
   case: the type checker, `kill_assigned_in` (`TypeCheckerOptional.cpp`), `stmt_always_returns` / `stmt_always_exits`, the borrow checker.
6. **HIR**: lower it (and drops in `Drops.cpp`), or mark the function "not lowerable yet" with a reason. A new HIR kind needs a MIR
   builder case; a new MIR construct needs printer + verifier (+ selftest) cases.
7. **LLVM**: `Emitter::type` / `named_type`, `address`, `rvalue` as needed, or a `; not emitted:` reason.
8. **Tests** (positive, negative, golden dumps with and without `--bmi-roundtrip`, run programs) and **docs**: `docs/language.md`
   (incl. §10 "What does not exist yet"), README status table, `docs/roadmap.md`, editor grammars in `editors/`.
   Worked examples are in `docs/source-structure.md` §6.

## 4. Planned Work
- The class/interface/ownership redesign is `docs/roadmap.md` section 1b, phases A1–A6 (syntax, P1, before self-hosting), B1–B2
  (vtables and virtual dispatch, P2), C (conversions, P2). A1 and A6 are done. Mark a phase done in the roadmap's table when it lands.

## 5. Command Execution Policy
- Follow the existing configs in `.idea/` or `CMakePresets.json` when running `cmake`, `ctest`, or builds; ask before creating new presets.
- Keep automated tests inside the project folder; use `../sandbox` outside it for hands-on testing that may leave messy artifacts.
- When asked to build, test or profile, prefer the CLion run configurations (through the CLion MCP): **"All CTest"** builds
  `foolc` and runs every group; **"foolc"** runs the compiler from `examples/`. The build directory is `build/release-LLVM`.
  After a run, check that `bin/foolc.exe` is newer than the edited sources and that new cases appear in `test_cases/<group>.txt`.

## 6. Writing / Changing CMake Test Scripts (`tests/*.cmake`)
- Add `ENCODING UTF-8` to every `execute_process` that captures output; see rule 6 in `.agent/rules/foolc-compiler-rules.md`.
- When a test fails only on Windows with garbled non-ASCII text, check the raw bytes the program writes before touching the compiler.
- To run one case: `cmake -DFOOLC=<build>/bin/foolc -DSOURCE_DIR=<repo> -DBINARY_DIR=<build> -DCASES=<build>/test_cases/<group>.txt
  -DONLY='^<dir>/<case>$' -P tests/run_cases.cmake`.

## 7. Before Finishing a Change
- Grep your diff for `= *<same var>.m_` (self-owned assignment), `snprintf`/`printf`, and pointers to `this`'s members stored
  in a returned result (`.agent/rules/foolc-compiler-rules.md` §7).
- **Error codes:** never edit `docs/errors.md` by hand alone — update `plan/tools/error-codes/{bycode.json,entries_p/t/l.txt}`
  (in the separate `plan` folder, outside this repo), regenerate with `python mkdoc.py` (preserving LF line endings in
  `docs/errors.md`), and verify with `mkdoc.py --check` and `cmake -DROOT=. -P tests/error_codes.cmake`.
- **Removed or moved files:** grep the entire repository (`README.md`, `docs/`, `editors/`, and packaging scripts such as
  `editors/clion/package_clion.py` and `editors/vscode/build_vsix.py`) so nothing still references or regenerates the old path.
- **Initialization order:** when adding data read by compile-time queries (`define_options`, `define_facts`, etc.), load it
  **before** `define_parameters` in `src/Driver/Check.cpp` so `#params` defaults can evaluate those queries too.
- **Compile-time queries & typos:** never silently return `false` for misspelled or undeclared names (e.g. `has("typo")`).
  Distinguish declared-but-absent entries from unknown names, and report an error listing what is declared.
- **Cleaning up duplicate / unreachable branches:** check whether the unreachable branch carries a diagnostic that was meant
  to fire, and fold it into the reachable branch instead of dropping it (when an earlier `continue;` already handles it, remove the dead branch).
- **Package-fact intrinsics use `@` everywhere:** write `@version`, `@info`, `@has`, `@feature`, `@option` both in `@if`
  conditions and as values so they never collide with user `constx fn` names (unprefixed `option(...)` stays one release with a warning).
- **Graph-vs-sema split for import-controlling `@if`:** in `ModuleGraphPass1::collect_active_imports`, use
  `ConstEvaluator::set_import_condition(nullptr, /*facts_only=*/true)`. Conditions touching `def` or `#params` fail there so the
  graph follows every branch, and `SymbolTablePass0` decides (and reports errors) per instantiation with `&m_param_names`.
- **Pre-joined paths and TOML merge shapes:** `load_manifest` already joins `m_collections` to the project folder (do not join
  again in `ModuleGraph.cpp`), and `align_dependency_forms` promotes short-form `kit = "1"` entries to `{ version = "1" }`
  before merging `overwrite.toml` so requirements survive table overrides.
- **Driver mode and stamp parity:** wire inspection flags like `--show-packages` in all driver paths (`--project`, single-file
  check in `src/Driver/Check.cpp`, `--build` in `src/main.cpp`), and include direct-dependency metadata in `BuildProject::m_deps_key`.
- For changes to lowering, Sema data structures or the backend, ask to run (or let CI run) the `asan` / `ubsan` presets: an
  ordinary build often reads freed memory without failing.
- For changes to the generated code or the runtime, remember the targets the local machine does not run (macOS arm64, Linux):
  the calling convention and C constants differ there.
