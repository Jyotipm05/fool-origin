# `foolc` Source Structure

How the compiler's source tree is organised, what each module owns, and how a Fool file travels from text to HIR.
For the language itself see [`language.md`](language.md); for usage and flags see the [README](../README.md). New to the code?
Read [`compiler-guide.md`](compiler-guide.md) first: a guided tour of the design, stage by stage.

Contents: [1. Overview](#1-overview) · [2. Directory map](#2-directory-map) · [3. The pipeline](#3-the-pipeline) ·
[4. Modules](#4-modules) · [5. Conventions](#5-conventions) · [6. Adding a language feature](#6-adding-a-language-feature) ·
[7. Tests](#7-tests) · [8. Build](#8-build) · [9. Not built yet](#9-not-built-yet)

---

## 1. Overview

`foolc` is C++23, built from C++ modules (`.ixx` interface files, `.cpp` implementation units) with CMake + Ninja and
clang. It is a front end: it reads Fool source, checks it, lowers function bodies to a typed high-level IR (HIR) and
builds a control-flow graph (MIR) from that. A first backend turns the MIR into textual LLVM IR and lets clang link it.

```text
 .fo / .fl / .fex
        │  Lexer ──► Parser ──► AST (arena)          [or: .flbmi cache hit skips these two]
        ▼
 ModuleGraphPass1   index files by module, resolve #import, expand macros (files that use them are parsed again), topological order
        ▼
 SymbolTablePass0   per module group: target pruning, @if, constx values, declarations, imports
        ▼
 TypeCheckerPass2   names, types, immutability, optionals, lambdas, casts, serialization
        ▼
 BorrowCheckerPass  (opt-in, --check-borrow)
        ▼
 hir::lower_module  typed, resolved, desugared bodies; generics monomorphized   (--dump-hir)
        ▼
 mir::lower         basic blocks, explicit evaluation order, places; mir::verify    (--dump-mir)
        ▼
 llvm::emit         textual LLVM IR; Driver/Build.cpp runs clang                    (--emit-llvm, --build)
```

---

## 2. Directory map

```text
src/
├── main.cpp                  driver entry: file mode, project mode, build mode (the pieces are in Driver/)
├── Driver/
│   ├── Options.ixx / .cpp    module fool.driver.options: Options, parse_options, --help, host_target, parse_target
│   ├── Check.ixx / .cpp      module fool.driver.check: check_module_group, check_single_file, the dumps, HIR/MIR/LLVM per module
│   ├── Build.ixx / .cpp      module fool.driver.build: [build.steps], reachability from main, clang (one parallel run per module in every mode, the object cache per mode, --lto), link
│   ├── IRMerge.ixx / .cpp    module fool.driver.irmerge: merging emitted module IRs
│   ├── Expect.ixx / .cpp     module fool.driver.expect: `// expect-error:` / `// expect-warning:` test mode
│   ├── Explain.cpp           `foolc --explain` (embedded docs/errors.md)
│   └── Fix.cpp               `foolc --fix` (applying diagnostic fix edits)
├── Common/
│   ├── Common.ixx            module fool.common: SourceLocation/Span, FileRole, Arena, StringInterner/SymbolID, Wide128
│   ├── Diagnostics.ixx       module fool.diagnostics: Severity, Diagnostic, DiagnosticEngine
│   ├── Platform.ixx / .cpp   module fool.platform: the compiler's large-stack thread; starting a program without a shell, with its own folder, environment and captured output (CreateProcessW / fork+execve)
│   ├── Alloc.cpp             optional small-object allocator overriding global operator new/delete (`FOOL_ALLOCATOR`)
│   └── StringInterner.cpp
├── Lexer/                    module fool.lexer: TokenKind, Token, Lexer (zero-copy)
├── AST/                      module fool.ast: every node type; arena-allocated, never mutated after parsing
├── Parser/
│   ├── Parser.ixx            module fool.parser: the Parser class
│   ├── Parser.cpp            token helpers, error recovery, expressions (Pratt loop)
│   ├── ParserDecl.cpp        module headers, imports, attributes, declarations, functions, contracts, impl
│   ├── ParserMacro.cpp       macro attributes, macro calls, macro definitions and fragment parsing
│   ├── ParserTypes.cpp       interfaces, rulesets, constraints, classes/structs, blueprints and enums
│   └── ParserStmt.cpp        statements (if/while/for/match/...)
├── Macro/                    module fool.macros: declarative macros, expanded on tokens before the file is parsed for good
├── Sema/                     module fool.sema (+ fool.borrow); Sema.ixx re-exports its partitions
│   ├── SemaBase.ixx          partition :base: TargetConfig, source file names and units, type/expression text
│   ├── ConstEval.ixx         partition :const_eval: ConstValue, ConstEvaluator, ConstEnvironment, enum values
│   ├── FormatPattern.ixx     partition :format_pattern: a literal format pattern read while compiling (checks, the plan)
│   ├── SymbolTable.ixx       partition :symbols: SymbolTablePass0, ImportedModule
│   ├── TypeChecker.ixx       partition :checker: TypeCheckerPass2 and what it records (StaticType, ResolvedCall, ...)
│   ├── SymbolTable.cpp       Pass 0: target pruning, @if, declaration collection, imports
│   ├── ConstEval.cpp         `constx` evaluation with range/overflow checks
│   ├── ConstMath.cpp         compile-time math builtins
│   ├── TypeChecker.cpp       Pass 2 core: declaration consistency, scopes, function bodies and statements
│   ├── TypeCheckerMatch.cpp  match checking and pattern exhaustiveness
│   ├── TypeCheckerExpr.cpp   expression typing, implicit conversions, calls, struct literals
│   ├── TypeCheckerCasts.cpp  `as` and the named casts, type sizes
│   ├── TypeCheckerOptional.cpp  optional narrowing (and `kill_assigned_in`)
│   ├── TypeCheckerLambda.cpp lambdas, function types, capture rules
│   ├── TypeCheckerBounds.cpp generic body checking against bounds
│   ├── CtorChecker.cpp       constructor and initialization checking
│   ├── TypeCheckerSerialize.cpp  `$serialize`, `serialize(x)`, `&` reflection
│   └── BorrowChecker.ixx / .cpp  opt-in intra-procedural borrow checker
├── HIR/
│   ├── HIR.ixx               module fool.hir: re-exports the partitions :core and :lowerer
│   ├── HIRCore.ixx           partition :core: Type/TypeTable, Expr, Stmt, Function, Module, DropPass, lower_module, dump
│   ├── Lowerer.ixx           partition :lowerer (nothing exported): the Lowerer class, members declared, shared helpers
│   ├── HIR.cpp               TypeTable, Module helpers, the `--dump-hir` printer
│   ├── Lower.cpp             lower_module, the Lowerer's entry (`run`) and drop-host hooks
│   ├── LowerTypes.cpp        namespaces, types, computed types, enums
│   ├── LowerGenerics.cpp     generic instantiation, bounds, rulesets, classes and layout
│   ├── LowerFunctions.cpp    locals, node construction, conversions, functions, lambdas, global initializers
│   ├── LowerStatements.cpp   statements
│   ├── LowerExpressions.cpp  core expressions, lambdas, operators, places, members, indexing, pointer arithmetic
│   ├── LowerCalls.cpp        calls, late overload binding, conversions, literals, tuples and await
│   └── Drops.cpp             the drop pass: move checking (use after move) and the destructor calls at scope ends, `return`, `break`, assignment
├── MIR/
│   ├── MIR.ixx               module fool.mir: Place, Operand, Rvalue, Statement, Terminator, Block, Function, Module
│   ├── MIR.cpp               the `--dump-mir` printer, the verifier, `--mir-selftest`
│   └── Build.cpp             the Builder: HIR -> blocks (control flow, evaluation order, places)
├── Module/                   modules fool.bmi (the `.flbmi` cache), fool.toml, fool.manifest, fool.resolve, fool.buildscript
│   ├── BMICache.ixx / .cpp   Sha256, Hash128, BMICacheManager, key and file layout, BMI_FORMAT_VERSION
│   ├── BMICodec.cpp          lossless binary encoding of the AST (one case per node type)
│   ├── BMISelfTest.cpp       `--bmi-selftest`
│   ├── Hash128.cpp           the fast 128-bit hash of cache keys and payload checksums
│   ├── Sha256.cpp
│   ├── Toml.ixx / .cpp       module fool.toml: the TOML reader (tables, strings, numbers, arrays, inline tables), `merge`
│   ├── TomlSelfTest.cpp      `--toml-selftest`
│   ├── Manifest.ixx / .cpp   module fool.manifest: `fool.toml` + `overwrite.toml` -> Manifest (packages, `[build]`, `[link]`), versions and requirements, `locate_package`
│   ├── Resolve.ixx / .cpp    module fool.resolve: one version per package for the dependency graph (backtracking), conflicts, `fool.lock`
│   ├── ModuleGraph.ixx / .cpp module fool.modgraph: Pass 1, file indexing, import resolution, packages, macros, cycles, topological order
│   └── BuildScript.ixx / .cpp module fool.buildscript: runs `[build.steps]` (opt-in check, `after` order, `jobs` workers, placeholders, up-to-date stamps, `fool:` directives) -> LinkConfig
└── Codegen/
    ├── LLVM/
    │   ├── LLVMCodeGen.ixx   module fool.llvm: EmitOptions, EmitResult, SkippedFunction, emit
    │   └── LLVMCodeGen.cpp   the Emitter: types, places, rvalues, terminators, the C `main` wrapper
    └── Native/               module fool.fastemitter: placeholder for the native backend, not built (see §9)

stdlib/       the standard library in Fool: core, io, sync, async, net, math, sys (.fo/.fl/.fex triads)
examples/     small programs used as documentation and as part of the project-wide check
tests/        regression tests (see §7)
tools/        generators for stdlib code: float_text/ writes stdlib/core/float_text.fo (Ryu tables; ryu_model.py checks the method)
editors/      VS Code extension and TextMate bundle (syntax highlighting)
docs/         language.md, source-structure.md
.agent/       rules and skills for AI agents working on the language and the compiler
```

---

## 3. The pipeline

**Driver (`main.cpp` and `Driver/`).** `main` runs the whole compiler on a thread whose stack reserves `COMPILER_STACK_BYTES` (512 MiB on a
64-bit host; only what is used is committed), because every pass recurses over the tree and the main thread's stack is 1 MiB
on Windows. File mode checks the named files as one workspace; project mode (the default with no files)
indexes `stdlib/` and `examples/` plus any `-I` roots. Both build a `ModuleGraphPass1`, then, for each module in
topological order, call `check_module_group` (`Driver/Check.cpp`): build a `SymbolTablePass0`, add the imports that were already built, run
`TypeCheckerPass2`, optionally the borrow checker, and then whichever dump the flags ask for. Each distinct set of
import-template arguments is checked again as its own instantiation.

**Lexer and parser.** The lexer returns tokens that point into the source text (no copies; identifiers are interned); a
UTF-8 byte order mark at the start of a file is skipped. The parser refuses a file that nests deeper than
`Parser::MAX_NESTING` (10 000) levels, counting open brackets, blocks and types plus the length of chains like `a + b + ...`
and `x.f().g()`, which nest the tree as deeply: one error, then the rest of the file is skipped. Every later pass recurses
over the tree, and the compiler's stack holds that depth in each of them (`tests/limits/`).
The parser is recursive descent with a Pratt loop for binary operators (`Parser::get_precedence`) and error recovery:
`synchronize_statement` skips to the next `;`, `}` or statement keyword, and every recovery path must consume at least
one token. Nodes are allocated in an `Arena`.

**`.flbmi` cache.** When enabled (`--cache`), a file whose content, target and compiler front end are unchanged is
decoded from `BMICodec` instead of being lexed and parsed. The key is `Hash128(format version ‖ front-end fingerprint ‖
source ‖ template args ‖ target)`. `--bmi-roundtrip` forces every parse through encode and decode, which is how the
codec is tested against every other fixture.

**Pass 0 (`SymbolTablePass0`).** Evaluates `@target`, top-level and statement-level `@if`, module parameters and
`constx` values, collects declarations from all files of a module and records imports. It never mutates the AST, so one
tree can be checked under several configurations. (`active_branch` exposes which `@if` branch was selected.) A
`namespace` is flattened here: its functions and constants are registered as `ns::name` (`find_namespace_function`,
`find_function_from` walk outward from the namespace being checked), and the table also answers visibility
(`is_accessible`: the declaration is `pub`, a twin declaration of the same function is, or both live in one privacy unit,
`unit_key` = directory + file stem and part, without the `@target`s). File names are read by `parse_source_file_name`
(`stem[.part][@target]...`); `TargetConfig::file_applies` tests the `@target`s.

**Pass 1 (`ModuleGraphPass1`).** Indexes files by their module. An `#import` is a *path* (`import_base`): it
becomes a file-system location from the root (`@std`, `@src`, `@lib`, `@sup`, `@pack`, a drive, or the importing file's
folder), which names a same-stem unit, never a folder (`match_files`; a folder gets an error saying what to import instead).
Files not indexed yet are loaded from disk (`load_from_disk` lists the one folder) and their imports followed. A file's module is
its path (`file_module_name`: the import path from the package's source root); the parser turns a `module` line into a migration
error. `place_in_module` prefixes the name with the package (`package_of`: `std`, a dependency's name; none for the projects
being built) and stamps the module on the file and its declarations (`assign_source_module`), in project mode and in file mode
alike; `add_source_file` checks the file name (grammar errors, the old `_posix` style warning, a part without a main unit).
Platform files whose targets do not match are recorded (`skipped_files`, printed by `foolc -v`). A part (a file `m.p.fl`)
is a module of its own in the graph, keyed `m[p]`, with its own table, so it sees only what it
imports; `#import [p];` (`ImportRoot::Part`) loads `m.p.*` beside the importing file and is resolved by `resolve_part_import`;
the parser refuses `#import m.p;` from anywhere, parts get their module's template parameters and instantiations (`main.cpp` checks a module's
instantiation against its parts' instantiation with the same key), and `SymbolTablePass0::is_own_module` treats `m` and
`m[p]` as one module for `mod`. The modules' imports
are the dependency edges, and the result
(`ResolvedImport`: module plus the privacy units the path covered) is what Pass 0 filters its views with. It also validates
template arguments, reports unresolved, self and cyclic imports, and produces the compilation order.
The project root of a file is the nearest folder with a `fool.toml` (`find_manifest_dir`); `manifest_for` loads that
folder's `fool.toml` + `overwrite.toml` once (`Manifest`), which renames `@src`/`@lib` and drives `@pack:` through
`find_package`: a package in the dependency graph goes to the version `resolution()` chose (`resolve_packages` over the
projects of the `-I` roots, run once, which also reads and writes their `fool.lock`); an undeclared one to the first copy
`locate_package` finds (the importing file's project first, then the project of every `-I` root). The
recursive indexing of a search root skips each project's `packages` folder, so installed packages load only when imported.
Pass 0 turns each resolved target into an `ImportedModule` view (files covered, `{names}` selected, `pub` re-export);
every `find_*` lookup walks the views, so a name that was not imported is simply not found.

**Pass 2 (`TypeCheckerPass2`).** Checks one module group: declaration consistency between `.fo` and `.fl`, scopes and
shadowing, immutability, receivers, argument binding, expression types and implicit conversions, optionals, lambdas
and captures, casts, serialization, return paths, and visibility (`check_access` / `check_type_access` /
`check_field_access` at each use of a function, constant, type, field or method; the `find_*` lookups themselves do not
filter, so one error is reported at the use instead of a misleading "unknown name"). It records for every call which declaration it bound
(`find_resolved_call`) and for every expression its inferred type (`expression_types()`); HIR lowering reads both.

**Borrow checker.** Walks each function body twice (collect uses, then check) tracking which locals are borrowed while a
borrow is live. Opt-in with `--check-borrow`.

**HIR lowering (`hir::lower_module`).** Per function with a body: type every expression, resolve every name to a local
index, global or callee, make every conversion explicit, fill in default arguments, desugar `@if`, and lower loops.
Generics are monomorphized through a queue of instantiations. A function that uses something HIR cannot express yet is
kept as "not lowerable yet" with the reason and line, never silently dropped. Details are in the README section "HIR v1".

**MIR (`mir::lower`).** Reads only the HIR module. Each lowered function becomes a list of basic blocks: `if`, loops,
`break`, `continue`, `return`, `&&` and `||` turn into blocks and jumps, every compound expression into statements that write
temporaries (copying a read out first when a later operand calls something), every memory access into a place with
projections. Blocks that nothing reaches (the code after a `return`) are removed. `mir::verify` then checks the graph;
`--dump-mir` runs it on every dump and reports a failure as an internal error. Details are in the README section "MIR v1".

---

## 4. Modules

| C++ module | Files | Exports |
| :--- | :--- | :--- |
| `fool.common` | `Common/Common.ixx` | `SourceLocation`, `SourceSpan`, `FileRole`, `Arena`, `StringInterner`, `SymbolID`, `Wide128` (portable 128-bit integers for `i128`/`u128` constants) |
| `fool.diagnostics` | `Common/Diagnostics.ixx` | `Severity`, `Diagnostic`, `DiagnosticEngine` |
| `fool.platform` | `Common/Platform.*` | `run_with_stack`, `COMPILER_STACK_BYTES`, `run_process` (every system), `ProcessResult`, `EnvironmentChange` |
| `fool.lexer` | `Lexer/` | `TokenKind`, `Token`, `Lexer` |
| `fool.ast` | `AST/AST.ixx` | the node classes (`ExprNode`, `StmtNode`, `DeclNode`, `TypeNode` hierarchies) |
| `fool.parser` | `Parser/` | `Parser` |
| `fool.macros` | `Macro/` | `MacroExpander`, `parse_with_local_macros`, `render_tokens` |
| `fool.sema` | `Sema/Sema.ixx` (partitions `:base`, `:const_eval`, `:format_pattern`, `:symbols`, `:checker`) + the `.cpp` files | `SymbolTablePass0`, `TypeCheckerPass2`, `ConstEvaluator`, `TargetConfig` |
| `fool.modgraph` | `Module/ModuleGraph.*` | `ModuleGraphPass1`, `ModuleNode`, `ModuleFile`, `ResolvedImport`, `ModuleInstantiation` |
| `fool.borrow` | `Sema/BorrowChecker.ixx` | `BorrowCheckerPass` |
| `fool.hir` | `HIR/HIR.ixx` (partitions `:core`, `:lowerer`) + the `.cpp` files | `Type`, `TypeTable`, `Expr`, `Stmt`, `Function`, `Module`, `lower_module`, `dump` |
| `fool.mir` | `MIR/` | `Place`, `Operand`, `Rvalue`, `Statement`, `Terminator`, `Block`, `Function`, `Module`, `lower`, `verify`, `dump` |
| `fool.llvm` | `Codegen/LLVM/` | `EmitOptions`, `EmitResult`, `SkippedFunction`, `emit` |
| `fool.bmi` | `Module/` | `Sha256`, `Hash128`, `BMICacheManager`, the codec |
| `fool.toml` | `Module/Toml.*` | `toml::Value`, `parse`, `merge` |
| `fool.manifest` | `Module/Manifest.*` | `Manifest`, `BuildStep`, `LinkConfig`, `Version`, `VersionReq`, `parse_requirement`, `load_manifest`, `locate_package`, `version_matches` |
| `fool.resolve` | `Module/Resolve.*` | `ResolveOptions`, `Resolution`, `ResolvedPackage`, `resolve_packages`, `git_commit_of` |
| `fool.buildscript` | `Module/BuildScript.*` | `BuildEnvironment`, `BuildProject`, `run_build_steps`, `quote_argument` |
| `fool.driver.options` | `Driver/Options.*` | `Options`, `ModuleIR`, `parse_options`, `print_usage`, `host_target`, `parse_target` |
| `fool.driver.check` | `Driver/Check.*` | `CheckedModule`, `check_module_group`, `check_single_file`, `print_skipped_files`, `print_cache_stats` |
| `fool.driver.build` | `Driver/Build.*` | `run_project_build_steps`, `build_program` |
| `fool.driver.expect` | `Driver/Expect.*` | `Expectation`, `parse_expectations`, `verify_expectations` |

Dependency order, each importing only what is above it: `common` → `diagnostics` → `lexer` → `ast` → `parser`;
`sema` uses `ast` and `parser`; `borrow` and `hir` use `sema`; `mir` uses `hir` (it never looks at the AST or the checker
again); `llvm` uses `mir`; `bmi` uses `parser` and `ast`; `manifest` uses `toml` and `diagnostics`; `resolve` uses `manifest` and `toml`, `sema` uses `macros`; `modgraph` uses `sema`, `parser`, `macros`, `bmi`, `manifest` and `resolve`; `buildscript` uses `manifest`, `diagnostics` and `platform`; `platform` imports nothing; the `driver.*` modules use the passes and `driver.options`; `main.cpp` uses the `driver.*` modules.

---

## 5. Conventions

These are enforced in review; `.agent/rules/foolc-compiler-rules.md` is the authority.

- **Class layout.** Member variables first (`m_` prefix), then constructors and destructors, then member functions.
  Plain structs: fields, constructors, helpers.
- **AST nodes and compilation data live in the `Arena`.** Never `new` or `make_unique` for AST nodes. Strings and
  identifiers are interned to 32-bit `SymbolID`s and compared as integers. (HIR data is ordinary C++ and owns itself.)
- **Includes.** In module units, standard headers go in the global module fragment; in `main.cpp`, standard
  `#include`s precede every `import fool.*`.
- **Parser progress.** Error recovery must always advance the cursor; `consume` never loops on a missing token.
- **Argument evaluation order is unspecified** (right to left on the Windows ABI). Never write `x->field` and
  `std::move(x)` in one call; compute values into locals first. Likewise do not keep a `const Type&` into the HIR type
  table across an `intern` call, because the table is a `std::vector` that can reallocate.
- **The AST is immutable after parsing.** Passes keep their own side tables.
- **Nothing a pass returns may point into the pass object or its stack.** `hir::lower` returns a module whose `ClassInfo`,
  `GlobalInfo` and functions hold `const DeclNode*`; those must point into the arena (or a `static`), never into a member of
  the lowering object, which is gone when the backend reads them (ASan: stack-use-after-return, fixed for the `where.absent`
  struct).
- **Never assign an object from something it owns.** `x = *x.m_pointee;` (a `StaticType` holding a `shared_ptr` to its inner
  type) frees the source in the middle of the copy. Copy first: `x = StaticType(*x.m_pointee);`.
- **No C formatting or C strings.** No `printf` / `snprintf` / `sprintf`: use `std::format`, and `std::format_to(
  std::back_inserter(out), ...)` when appending to a string, so no temporary is built. A function that only reads text takes
  `std::string_view`, not `const std::string&`.
- **Automated tests stay inside the project; scratch experiments stay outside.** Put automated tests and their fixtures in the project tree (`tests/` and configured build dirs). Hands-on testing that can leave messy files belongs outside the project folder, in `../sandbox`.

---

## 6. Adding a language feature

A change that adds or alters syntax touches the same places in the same order:

1. **Lexer** (`Lexer.ixx/.cpp`): new tokens or keywords.
2. **AST** (`AST.ixx`): the node and its fields.
3. **Parser** (`Parser.cpp` / `ParserDecl.cpp`): parse it, with recovery that consumes tokens and a clear message for
   the old spelling if one is being replaced.
4. **BMI codec** (`BMICodec.cpp`): write and read every new field. **Leave the format version at 0.1**
   (`BMI_VERSION_MAJOR`, `BMI_VERSION_MINOR` in `BMICache.ixx`) until release: the front-end fingerprint already changes the cache keys. `--bmi-roundtrip` runs the whole suite through the codec, so a forgotten field shows up as a diff.
5. **Pass 0** if the feature affects pruning or constants; **Pass 2** for the checks (scopes, types, narrowing). Every
   walker that switches over statement or expression kinds needs the new case: the type checker, `kill_assigned_in`
   in `TypeCheckerOptional.cpp`, the borrow checker.
6. **HIR** (`HIRCore.ixx`, `Lowerer.ixx` and the `Lower*.cpp` file for the area, `Drops.cpp`, `HIR.cpp` printer): lower it, or make the function "not lowerable yet" with a reason.
   A new HIR expression or statement kind also needs a case in the MIR builder (`MIR/Build.cpp`), and a new MIR
   construct a case in the printer and the verifier (`MIR/MIR.cpp`).
7. **Tests** (below) and the **README / `docs/`**. Editor grammars live in `editors/`.

Example: `pub` and `namespace` touched the lexer (two keywords), `DeclNode::m_is_pub` / `m_namespace` and `NamespaceDeclNode`
(AST), `parse_declaration` and `parse_namespace`, the codec (a new declaration tag and fields; version 4 → 5), Pass 0
(qualified keys, the privacy unit), every checker use site, and HIR's names (`math::square`). Migrating the standard
library meant adding `pub` to every `.fo`; running the project check and following the "declared here" notes finds the rest.

Example: the `for (init; condition; step)` loop touched `ForStmt` (AST), `parse_for`, `StmtFor` in the codec (version 3 → 4),
the checker's scope handling, `kill_assigned_in`, the borrow checker's `walk_loop`, and HIR's `For` statement.

Example: `match` touched `KwMatch` / `FatArrow` (lexer), `MatchStmt` / `MatchArm` (AST), `parse_match`, `StmtMatch` in the codec
(version 6 → 7), `check_match` (arms, payload bindings, exhaustiveness), `stmt_always_returns` / `stmt_always_exits` /
`kill_assigned_in`, the borrow checker's `walk_statement`, HIR's `Match` statement (`MatchCase`), and in MIR the `Payload`
projection and the `Switch` terminator (builder, block pruning and renumbering, printer, verifier and its selftest).

Example: generic enums in HIR touched `enum_type` (instances named like class instances, payload types lowered under the enum's
own type arguments), `lower_enum_value` (type arguments from the path, the expected type or the payload values) and
`EnumInfo::m_args`; MIR needed nothing, since it finds an enum by its instance name.

Example: explicit enum values touched `EnumDeclNode::m_underlying` and `EnumVariant::m_value` (AST), `parse_enum`, the codec
(version 8 → 9), `evaluate_enum_values` (`Sema/ConstEval.cpp`, used by both the checker and HIR lowering, so they cannot
disagree), `check_enum_cast`, and HIR's `EnumInfo::m_underlying` / `EnumVariantInfo::m_value` with the dump.

Example: the LLVM backend needs the field types of every class a function mentions, which HIR did not keep. `ClassInfo`
(`Module::m_classes`, name, fields in declaration order with resolved types, and `m_problem` when a field type cannot be
lowered) is recorded by `Lowerer::register_class` the first time a class type is written, and MIR copies the list
(`mir::Module::m_classes`). A new kind of type in the backend then needs a case in `Emitter::type` / `named_type`, in
`Emitter::address` if it has projections, and in `rvalue`.

Example: a module-level variable is named in MIR only by its symbol, so `hir::GlobalInfo` (`Module::m_globals`: key, declaration,
type, `const`-ness, and the initial value when it is a literal, else `m_problem`) is recorded by `Lowerer::register_global` the first
time one is read, and MIR copies the list. `Emitter::global_symbol` hands out the address and notes the variable as used;
`global_definitions` writes the definitions after the functions are emitted. A call to a method declared in its class body names the
out-of-class definition (`find_definition`), which is the function HIR lowers and the emitter matches.

Example: `match` as an expression touched `MatchExpr` and `MatchArm::m_value` (AST), `parse_match_expression` / `parse_match_pattern`
(parser; a primary expression starting with `match`), `ExprMatch` in the codec (version 7 → 8), `check_match_arms` (shared with
the statement, plus the common arm type, recorded in `m_expr_types`), `kill_assigned_in` and the borrow checker's `walk_expr`, HIR's
`Match` expression (`MatchCase::m_value`), and in MIR `lower_match_value` (the result temporary and the join block).

---

## 7. Tests

The suite is 18 ctest tests, one per group (`foolc_workspace`, `foolc_project`, `foolc_packages`, `foolc_sources`,
`foolc_negative`, `foolc_positive`, `foolc_limits`, `foolc_borrow`, `foolc_warn`, `foolc_bmi`, `foolc_calls`, `foolc_types`,
`foolc_reflection`, `foolc_hir`, `foolc_mir`, `foolc_llvm`, `foolc_run`, `foolc_programs`), and each group runs its cases (about 300 in all) through
`tests/run_cases.cmake`. A group reports every failing case with its command and output, not only the first. CMake writes the
cases of a group to `<build>/test_cases/<group>.txt` when it configures; a case is one of three kinds:

- `ok`: the command exits with 0 and, when a regex is given, its output matches;
- `fail`: foolc must reject something (a `negative` project fixture, `-Werror` on shadowing, a refused `--build`): a plain
  non-zero exit (not a crash or signal) and a matching message; the case then passes, so rejections read as passes in ctest,
  CLion and CI;
- `golden`: the command exits with 0 and its stdout equals a `.expected` file.

To run one case, name it: `cmake -DFOOLC=<build>/bin/foolc -DSOURCE_DIR=<repo> -DBINARY_DIR=<build>
-DCASES=<build>/test_cases/types.txt -DONLY='^types/inference$' -P tests/run_cases.cmake` (`ONLY` is a regex on the case name;
the names are listed in the `.txt` file). To add a fixture, drop the file in its `tests/` folder: the globs pick it up on the
next configure and the case appears in its group.

`ctest --test-dir <build> -j` runs everything; `-L <label>` selects groups. All fixtures are `.fl` files under `tests/`.

| Directory | What it checks | Label |
| :--- | :--- | :--- |
| `tests/positive/` | must produce no errors | `positive` |
| `tests/limits/` | generated at test time by `run_limits.cmake`: 5000-term chains, 5000 nested brackets and 2000 nested blocks go through every pass; 20 000 levels give one nesting-limit error, never a crash; a UTF-8 byte order mark is accepted | `limits` |
| `tests/negative/` | each `// expect-error: <text>` must be reported (matched by text) | `negative` |
| `tests/borrow/` | the borrow checker (`--check-borrow`) with the same markers | `borrow` |
| `tests/warn/` | `--warn-shadow` with `// expect-warning:`; a clean file must also pass `-Werror` | `warn` |
| `tests/calls/` | `--dump-calls` golden files (`.expected`) | `calls` |
| `tests/types/` | `--dump-types` golden files | `types` |
| `tests/reflection/` | `--dump-reflection` golden files | `reflection` |
| `tests/hir/` | `--dump-hir` golden files | `hir` |
| `tests/mir/` | `--dump-mir` golden files; the verifier runs on each dump. The `foolc_mir` group also runs `--mir-selftest`, and `foolc_workspace` builds MIR for every function of `stdlib/` + `examples/` | `mir` |
| `tests/llvm/` | `--emit-llvm` golden IR files (also with `--bmi-roundtrip`) and the `--build` refusals (`tests/build_fail/`: a reached unsupported function; no `fn main`) | `llvm` |
| `tests/programs/` | programs of several modules: `<name>/main.fl` is the entry (with the `// expect-exit` / `// expect-output` comments), the other files are found through its `#import`s | `llvm;run;program` |
| `tests/build_steps/` | `fool.toml` build steps and `[link]`: `basic/` is copied and built several times by `run_steps.cmake` (first build, up to date, changed input, `--no-build-steps`, failing step, bad placeholder, missing `run`, steps and package steps refused until allowed, `after` ordering, cycle / unknown / other-system `after` errors, a failing prerequisite, parallel runs within `jobs` / `-j` with output in file order; `tools/probe.cmake` records how many steps ran at once); registered only when a `clang` is found | `llvm;run;program` |
| `tests/run/` | programs built with `--build`, run, and checked against `// expect-exit: N` and `// expect-output: text` (`tests/run_program.cmake`); registered only when a `clang` is found | `llvm;run` |
| `tests/project/` | multi-file module graphs (ok, cycle, unresolved, bad template, interface-only, ...) and visibility (`vis_ok`, `vis_private`: one run per expected message) | `project` |
| `tests/project/pkg_*` | `fool.toml` / `overwrite.toml`: local and shared packages, overrides, renamed folders, version and git-source errors, broken manifests; run with `--show-packages`. The `foolc_packages` group also runs `--toml-selftest` (the TOML reader and version matching) | `packages` |
| `tests/cache/` | the `.flbmi` cache cycle | `bmi` |

Golden cases run `foolc -q <flag> <file>` and compare the output with the `.expected` file. In the `calls`, `types`, `reflection`,
`hir`, `mir` and `llvm` groups every file is a case twice, the second time with `--bmi-roundtrip` (named `<dir>/<file> (bmi roundtrip)`). To refresh a golden file after an intended change, regenerate it with the same command
and review the diff. The whole `stdlib/` + `examples/` workspace is also checked in project mode, with and without the
borrow checker and for several `--target`s.

---

## 8. Build

Platform notes (the CI in `.github/workflows/ci.yml` runs all of them):

- **macOS with Homebrew's LLVM:** pass `-DCMAKE_OSX_SYSROOT="$(xcrun --show-sdk-path)"` (and set `SDKROOT`), or
  `clang-scan-deps` fails on `'xlocale.h' file not found` while scanning modules.
- **Sanitizers:** `cmake --preset asan` / `--preset ubsan` (Linux, macOS), then `ctest --preset asan`. Run them after changes
  to lowering, the type checker's data structures or anything holding pointers between passes: an ordinary build often reads
  freed memory without failing.
- **The repository uses SHA-256 object IDs.** `actions/checkout` cannot fetch them; the workflow fetches the commit into a
  `git init --object-format=sha256` repository itself. Keep that step when editing the workflow.
- **Standard-library platform files:** see "Foreign functions and platform code" in `language.md` (per-OS constants;
  variadic C calls only in `@extern` `.fex` declarations).

Requirements: CMake 3.28+, Ninja, and a C++23 compiler with named-module support: Clang 17+ with `clang-scan-deps`,
GCC 14+, or MSVC 19.38+ (pass `-DCMAKE_CXX_COMPILER_CLANG_SCAN_DEPS=` if CMake picks the wrong one). Targets: `foolc`
(compiler), `fool` (user CLI), and the shared static library `fool_pkg`; the front-end fingerprint used in the cache key
is computed by CMake from the lexer, parser and AST sources.

```text
cmake -G Ninja -S . -B build -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=clang++
ninja -C build
ctest --test-dir build -j
```

---

## 9. Not built yet

- `src/Codegen/Native/FastEmitter.ixx` / `.cpp` (module `fool.fastemitter`): the planned native backend's interface and its
  order of work; not part of the build until work on it starts (roadmap §3, step 6).
- Backend work beyond M9: globals with computed initial values, ruleset and blueprint dispatch, a runtime, and the native emitter.
- Optimization passes and SSA.
- A language server; the editor extensions are syntax highlighting only.
