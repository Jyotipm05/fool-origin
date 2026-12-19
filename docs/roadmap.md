# Fool roadmap

What is still to build, what to improve, how to depend less on other languages without losing interop, and what it takes
for Fool to compile itself. Section 10 of [language.md](language.md) ("What does not exist yet") and the status table in the
README stay the source of truth for what works today; this file is the plan.

The planned redesign of modules, visibility, platform files and `#friend` is in
[design-modules-visibility.md](design-modules-visibility.md).

Priorities: **P1** blocks real programs or self-hosting, **P2** is needed for a usable language, **P3** can wait.

---

## 0. Next up (most urgent)

Finish the modules and visibility redesign before anything else in this file, in this order. The decisions (D1 to D5), what each
step removes and how the finished steps were built are in [design-modules-visibility.md](design-modules-visibility.md): read its
§2, §3 and §5, and §9 to §12 for how the earlier steps were built.

Already built: package identity for modules, declared module names and partitions (1a′, 1a″; both now superseded, see item 2),
template arguments reaching parts and `--build` compiling each module with the arguments the program's imports give it; `pkg`
and top-level `mod` on declarations, members, namespaces and macros (1b); `impl` methods that follow their interface's
visibility and members never more visible than their type, for classes, structs and enums (1c).

1. **P1 · Modules are paths, parts are dot-named files, platforms use `@` (D1 and D3 as revised on 2026-12-19).** File names
   follow `stem[.part][@target]*.fo|.fl|.fex`; a module is a unit without a part plus its parts, named by its path; parts are
   `http.parse.fl`, imported with `#import [parse];`; imports name units, never folders; nothing scans the package; there is no
   `module` line, and template parameters are `#params FAST = 0;` in the module's main unit. Then reshape the standard library
   (platform files renamed to `file@posix.fl` and so on, a re-export module per stdlib folder, `core` split into modules or
   parts) and add the editor file-nesting patterns. Sub-steps 2a to 2e are in §5 of the design note. **2a, 2b and 2c are
   done** (file-name grammar, `@target` platform files and `foolc -v`, dot-named parts; `#params`; every stdlib unit its own
   module with a re-export module per folder, fixtures off `module` lines). 2d and 2e are done too (editor file nesting, `#params`
   in the grammars; imports name units only, a `module` line is a migration error, the package scan is gone; §16, §17 of the
   design note). Step 2 is finished.
2. **P1 · Remove `#friend` and `#grant` (D5).** The old friend fixtures (`friend_ok`, `friend_grants`, `friend_private`) were removed in 2e
   because they needed declared modules; take the cases from commit 98c31b2 for the `pkg interface` tests. Syntax (all forms and the `pub #friend` / `pub #grant` errors); compiler
   (`grant_covers`, `check_friend_grants` in `Sema/ModuleGraph.cpp`, `FriendAccess` / `m_friends` / `friend_sees` in
   `Sema/SymbolTable.cpp`, the AST nodes, parser, `.flbmi` codec, the grants stored per module). Replace the tests
   `tests/project/friend_ok`, `friend_grants`, `friend_private` and the friend/grant lines of `tests/negative/visibility_syntax.fl`
   and `member_privacy.fl` with `pkg` / `pkg interface` cases (positive and negative). Remove the "Friends" section of
   `language.md` §3. Error messages that still suggest `#friend` (for example `private_member_advice` in
   `Sema/TypeChecker.cpp`) must point to `mod`, `pkg` or a `pkg interface` instead.
3. **P2 · `String` and `StringView` (D4).** `String::asView()` is the main conversion and `String::fromView(view)` builds one;
   `string` uses `string_view`, never the reverse. Add `pub interface IntoString { fn toString(this &const self) -> String; }`
   in the `string` unit with `impl IntoString for StringView;` so `view.toString()` works.

Each step updates `language.md`, `source-structure.md`, the editor grammars (`editors/vscode`, `editors/clion`) when syntax
changes, the design note's §5 (mark it done) and a "How step N was done" section, and passes the whole test suite.

Recorded for later, not planned: `foolc --rename-module` (move a module's files and rewrite its imports). Recorded limits:
`--build` compiles one copy of each module, so two imports asking for different template
arguments are an error (one copy per argument set needs per-instance symbol names); private access from another package is
not possible (a test-only `@testable #import` could be added later, not designed).

Working notes: build with `cmake --build build/release-LLVM --target foolc` and run the suite with `ctest` in that folder
(`-R foolc_project --output-on-failure` for one group; failing case names are in `Testing/Temporary/LastTest.log`). Run `foolc`
from the repository root, since `@std:` resolves against `--std-root` (default `stdlib`). Class members come first with the
`m_` prefix; keep `BMI_FORMAT_VERSION` at 1 until release; source files mix CRLF and LF, so keep each file's line endings.

---

## 1. Language features

### Types and generics
- **P1** Check generic bodies once against their bounds, instead of only when instantiated; the checker still treats generic
  parameters as unknown types.
- **P1** Generics across modules in the LLVM backend (instantiating a generic defined in another module).
- **P2** Constant generic arguments (`Array<T, N: usize>`).
- **P2** Types inside namespaces.
- **P2** Interface default methods, bounds on `impl Interface for Box<T>`, and the runtime test behind `@dynamic_cast` (all part
  of phase B1 in section 1b).
- **Done:** structural rulesets (`ruleset`, `requires`, `field`, combinations), bounds and `where` on functions, methods and
  fields, `@if Ruleset<T>`; computed types (`@type_of`, `@ref_type_of`, `@declval`, type functions). Today's nominal
  `ruleset` became `interface`.
- **P2** Rest of rulesets: associated types (`type C::Item;`), `nothrow`, `@size_of` in constant conditions, choosing an
  overload by the more specific condition, `impl Ruleset` parameters, type aliases (`type Name<T> = ...;`).
- **Done:** single inheritance (`class Dog: Animal`, static dispatch, `&Dog` converts to `&Animal`, `@slice<Base>(x)` for bases
  without a destructor). What is left (dispatch, constructors, copies and conversions) is planned in section 1b.
- **P2** A method call on the result of an index operator (`map[key].method()`, `v[i].method()`) is not bound by the checker; bind
  it to the element type, or call through a pointer from `find`.
- **P2** Overloading by argument type (needed by `ctor from`, section 1b); operators by argument type; declaring unary
  operators (`-x`, `!x`).

### Classes, interfaces, dispatch and ownership (section 1b)
See section 1b below: it replaces the old P2 item "virtual dispatch through interface views, `from_base` / `into_base`" and the
P2 item "bounds on `impl Interface for Box<T>`".

### Control flow and patterns
- **P1** Iteration over collections: `for (x in v)` done for `Vec` and `Span` (four forms; `iter()` is the one required walk, mutable or read-only; `constIter()` is the extra read-only walk beside a mutable `iter()`). `HashMap` too (`for (&const e in map)`, `e.key()`, `e.value()`). Left: ranges (`a..b`), a ruleset (`Iterable`) naming the protocol, adaptors (`map`, `filter`, `enumerate`).
- **P1** Matching: integers, characters, booleans, strings, ranges, `|` and guards are done. Nested patterns are done too. Left: guards and nested patterns on enums whose payloads need a drop, exhaustiveness of inner patterns, a match value in conditions.
- **P2** `++` / `--`.
- **P2** Error handling, done: `T!E`, `Result`, `try expr` with `From` conversion. Left: `try { } catch (e: E) { }` blocks, `void!E`, a panic that can be caught at a task boundary, fallible allocation (`try v.push(x)`), more than one `From` per type.

### Ownership
- **P1** Droppable values in optionals (`Token?`). Enum payloads are done (`String!E`, `Vec<T>!E`), including a `match` that is a value; guards on such enums are not supported yet (**P1**, section 4).
- **P2** Partial moves out of fields; borrowed temporaries (`make().peek()`); move captures in lambdas.
- **P2** Moves in loop conditions and in `&&` / `||` operands.
- **P2** Borrow checking across functions; today it is intra-procedural and opt-in (`--check-borrow`). Decide when it becomes on
  by default.

### Code generation gaps
- **P1** Computed (non-literal) global initializers.
- **P1** Code generation for optionals in every position, `$serialize`, reflection intrinsics, and `deserialize`.
- **P2** HIR for async functions, reflection intrinsics, and generic functions used as values.
- **P2** Dynamic linking: `--shared`, `[link] kind = "shared"`, `@export` with a C ABI, loading libraries at run time.
- **P3** Hot reloading on top of dynamic linking.

### Packages
- **P2** A package manager: download (`git = "..."`, a registry later), verify, install into `name@version` folders.
- **P2** Pre-release versions (`1.0.0-beta`) and `||` alternatives in requirements.
- **P2** Restrict what a dependency's `[link] args` and `fool:link-arg` lines may pass to the linker (today: anything).

---

## 1b. Classes, interfaces and conversions (accepted direction)

The type model this section aims at. Breaking syntax lands **before the self-hosting port starts (before M2)**, because every line
of Fool written in the meantime would have to migrate; the run-time features (dispatch, vtables) can follow later, since the
self-hosted compiler is built on enums and `match`, not on class hierarchies.

### Decisions
- **`struct`** is plain data (public fields, no vtable); **`class`** is encapsulated (private fields), may have one base class.
- **Conformance is nominal and declared.** The header lists it: `class Dog: Animal, Drawable, Serializable` (at most one base class,
  written first; checked by Sema, not the parser) and `struct Vec2: Equatable<Vec2>`.
- **Interface bodies live in `impl Interface for Type { ... }` blocks** (owned or not; "Uniform" variant). Inside the block a
  method name is unambiguous, so two interfaces declaring `write` need no qualified definitions and no `override`.
- **Retroactive conformance** (a type you do not declare, such as `i32`) uses the same `impl I for T`, restricted by the
  **orphan rule**: the `impl` must be in the package that declares the interface or the type (the standard library counts as one
  package, and owns the scalar types). A conformance is part of a module's interface: it is declared in the `.fo` as
  `impl I for T;`, with the block in the `.fl`. Each `(I, T)` pair has one `impl` per program.
- **`impl Type { ... }` blocks are removed**; methods are defined as `fn Type::method(...)`. `impl` survives only as `impl I for T`.
- **Dispatch:** static by default. `virtual` on a base method opts into run-time dispatch; `override` is required on a derived
  method that overrides a `virtual` one and implies it stays virtual (`final` stops it). Hiding a non-virtual base method needs
  `shadow`. `virtual` may only be introduced where the vptr can sit at offset 0 (the root of the hierarchy), so `&Dog` → `&Animal`
  stays free. A class with a `virtual` method gets a virtual `dtor` automatically.
- **Interfaces at run time are fat pointers** `{ data, vtable }`; a struct or class carries no vtable for them. The vtable of a
  class with `virtual` methods calls through the class's vptr, so `&Updatable` made from a `&Entity` that is a `Player` reaches
  `Player::update`.
- **`this &auto self` keeps meaning const-deduction only** (compiled once). Deducing the derived type (CRTP) would make methods
  generic; if wanted, it gets its own opt-in spelling (`this &Self self`).
- **Slicing** stays explicit: `@slice<Base>(x)`, which resets the vptr once `virtual` exists and uses the base's copy.
- **Constructors:** one unnamed primary `ctor(this &out self, ...)` called `Type(...)`, plus named ones (`Type::guest()`); no
  overloading of constructors (defaults and named arguments instead). The base is built with `super(...)` / `super::name(...)`
  before `self` is used (replacing `self.super = Base::make(...)`).
- **Copies and moves:** moves are always bitwise (containers keep using `@ptr_read` / `@ptr_write` and `realloc`); a type that must
  not move (self-referential) is `@pinned`. There is **no user `ctor move`**. A type with a `dtor` is not copyable unless it declares
  `ctor copy(this &out self, other: &const T)`. **Copies are explicit unless the type marks its copy `@implicit`** (the same rule
  as `ctor from`): code that may be expensive runs silently only where the type's author says it is cheap.
  - Plain data (no `dtor`, no droppable field) copies bitwise and implicitly, as today.
  - A type with `ctor copy` is copied with `copy a`; moved with `move a`. `var b = a;` on it is an error naming both.
  - A type with `@implicit ctor copy` (a reference-counted handle, a small fixed buffer) copies on `var b = a;`; `move a` still moves.
  - Temporaries and `return x` of a local move without a keyword. The same rules cover arguments, struct-literal fields and `v.push(x)`.
  - Open: whether a variable's **last use** (`spawn(p)` as the final use of `p`) moves automatically (Swift, Mojo), which would
    remove most `move` keywords and most copies of `@implicit` types.
- **Conversions:** `ctor from(this &out self, x: T)` implements `From<T>` (so `try` gets several `From`s per type). Conversions
  are **explicit** (`Type::from(x)`) unless marked `@implicit`, which is meant for cheap, lossless ones; at most one user conversion
  per expression, and several matching candidates are an ambiguity error, never ranked.

### Phases
| Phase | Priority | Contents |
| :--- | :--- | :--- |
| **A1. Conformance coherence** | P1 | **Done:** `impl I for T;` declarations in `.fo` files (each needs its block in the module), one `impl` per `(I, T)` pair in a module, the orphan rule across packages. Left: cross-module duplicate detection at link time, and requiring the `.fo` declaration whenever the unit has a `.fo`. |
| **A2. Header conformance** | P1 | `class X: Base, I1, I2` and `struct S: I`; Sema checks that the base comes first and that every listed interface has an `impl`, and that an `impl I for T` of a type declared in the same package is listed in its header. |
| **A3. Remove `impl Type { }`** | P1 | A `foolc --migrate` rewrite to `fn Type::m`, one release with a deprecation warning, then an error. 94 blocks in 51 files of `stdlib/`, `tests/` and `examples/`. Update the editor grammars. |
| **A4. Constructors** | P1 | Unnamed primary `ctor` and `Type(...)`, `super(...)`; migrate the `self.super = ...` uses. |
| **A5. `copy` / `move`** | P1 | The keywords, the "owning values copy or move explicitly unless `@implicit ctor copy`" rule, `ctor copy` (and `= default` / `= delete`), `@pinned`; decide the last-use rule. Touches `CtorChecker.cpp`, the move tracking in Pass 2, `HIR/Drops.cpp`. |
| **A6. `override` / `shadow` / `virtual` as checks** | P1 | Parsed and checked only (no code generation), so code written now already says what it means. |
| **B1. Interface dispatch** | P2 | Fat pointers and vtables in HIR, MIR and LLVM; `&I` / `*I` views; the run-time test behind `@dynamic_cast`; interface default methods; conditional conformance `impl<T> I for Box<T> where I<T>`. |
| **B2. Virtual dispatch** | P2 | vptr layout, virtual `dtor`, `@slice` resetting the vptr; then `Box<Base>` owning a derived value. |
| **C. Conversions** | P2 | Overloading by argument type (moved up from P3), `ctor from`, `@implicit`, one-hop and ambiguity checks, `From<T>` through `ctor from`. |

---

## 2. Compiler and tooling improvements

### Correctness and safety
- **P1** CI on GitHub Actions: Windows (clang + MSVC target), Linux, macOS. The POSIX paths (`run_with_stack` with pthreads,
  `run_process` with fork/execve) have never been compiled.
- **P1** Sanitizer presets (ASan, UBSan) in `CMakePresets.json`, run in CI.
- **P2** Fuzzing the lexer, parser, TOML reader and `.flbmi` decoder (libFuzzer); the nesting limit and BOM fixes came from
  malformed-input testing.
- **P1** Single-file checking (`foolc file.fl`) does not see the classes of imported modules: calls on a `Vec` or `String`
  (`s.nosuch()`, a `this &self` method on a `&const` view, `&x` over a read-only `Vec`) are only reported by `--build` / `--project`.
- **P2** A test for the BMI codec depth limit (`MAX_DEPTH` 1000): files nested deeper are simply not cached.

### Code health
- **P2** Replace the ~380 `dynamic_cast`s on AST/HIR nodes with a kind tag and `switch` (faster, and the compiler sees missing
  cases).
- **P2** Split the largest files (`HIR/Lower.cpp` ~2250 lines, `Parser/ParserDecl.cpp` ~1900) by topic, as was done for
  `TypeChecker*.cpp`.
- **P2** Remove the global `StringInterner` singleton; pass it through a compilation context so several compilations can run
  in one process (needed for a language server and for parallel builds).
- **P3** Keep the modules-only rule: `.ixx` interfaces, `.cpp` implementation units, no headers.

### Performance
- **P2** Optimization: run LLVM passes (`-O1`/`-O2` exist only at the clang step), then Fool-level passes on MIR (inlining,
  constant propagation, dead code).
- **P2** Parallel compilation of modules; the build steps already run in parallel.
- **P3** Incremental builds beyond the `.flbmi` parse cache: cache type-checked interfaces and generated objects.

### Developer tools
- **P1** Debug information (CodeView on Windows, DWARF elsewhere), so programs and later the self-hosted compiler can be
  debugged.
- **P2** A language server (diagnostics, go to definition, completion) shared by the VS Code and CLion plugins.
- **P2** A formatter (`foolc fmt`) and a doc generator from `.fo` files.
- **P3** A test runner (`foolc test`) for Fool projects.

### Repository
- **P3** Remove the duplicated binaries in the root (`fool-vscode-0.1.0.vsix`, `Fool.tmbundle.zip`, already under
  `editors/`); publish them as release assets instead.
- **P3** Update `examples/04_rulesets_and_blueprints` to the current `impl Ruleset for Type` syntax.
- **P3** `instruction.md` still says C++20; the code is C++23.

---

## 3. Depending less on other languages, keeping all interop

Today a Fool program depends on:

| Dependency | Used for |
| :--- | :--- |
| C++ (`foolc` itself) | the whole compiler |
| clang | turning LLVM IR into objects and driving the link |
| LLVM | optimization and machine code (through clang) |
| the C runtime and libc | program start-up (`main`), `malloc` / `realloc` / `free`, `write`, `read`, `exit`, sockets |
| the system linker (lld-link, ld) | producing the executable |
| CMake | the test runner scripts and building `foolc` |
| external tools in build steps | whatever a package's `[build.steps]` call |

The rule: **interop is a door, not a foundation.** Every foreign path stays available, but none is needed by default.

### Keep (interop that must never go away)
- `@extern("C", ...)` for calling C, and `@export` (planned) for being called from C.
- `@extern("llvm", ...)` intrinsics while the LLVM backend exists.
- `[link]` for C libraries, objects and C sources; `[build.steps]` for external build systems.
- The LLVM backend itself, as an option for best optimization and the most targets.

### Replace the defaults
1. **Own program start-up (P1).** Emit the entry point in Fool (`_start` on Linux, `mainCRTStartup` on Windows) with a
   `--no-libc` / `[build] runtime = "fool"` option. Arguments, environment and exit come from the OS directly.
2. **Allocator in Fool (P1).** `stdlib/core/sys/sys_mem_*.fex` already reach `mmap` / `VirtualAlloc`; build the general
   allocator (`Global`) on those instead of `malloc`. Keep a `Libc` allocator as one choice among the `Allocator`s.
3. **OS calls without libc (P2).** Linux: raw `syscall`. Windows: `kernel32` / `ntdll` (the OS's own API, not another
   language). macOS: libSystem stays, because Apple does not support raw syscalls. Keep the libc versions behind
   `@target` / a feature so programs that link C libraries still share one libc.
4. **Call the linker directly (P2).** Run `lld-link` / `ld.lld` / `ld64.lld` instead of going through the clang driver;
   needs the library paths clang finds today (Windows SDK, MSVC, sysroots).
5. **Use LLVM as a library or emit bitcode (P3).** Through LLVM's C API, or by writing bitcode, so `clang` is no longer
   needed; an LLVM toolchain still is.
6. **Native backend, `FastEmitter` (P2, long).** MIR → x86-64 / AArch64 machine code → COFF / ELF / Mach-O objects, written
   in Fool once self-hosting works. Fast debug builds with no LLVM at all; LLVM stays for release builds.
7. **Own linker (P3, long).** Only after the native backend; until then `lld` is enough.
8. **Tests and build steps in Fool (P2).** A `foolc test` runner replacing the CMake case scripts, and build steps written as
   a Fool program (`build.fl`) with a small `std:build` API, so a Fool package needs no shell, CMake or Perl unless it
   wraps a C library.

### Order
Steps 1–2 first (they make "hello world" independent of the C runtime), then 8, then 4, then 3, then 6 and 5, then 7.

---

## 4. Self-hosting: writing `foolc` in Fool

### What the language needs first
- **Collections:** `HashMap` exists (generic over hasher and allocator); `HashMap` iterates (`iter()`, `constIter()`); `HashSet` and sorting remain. The C++ compiler leans on `std::unordered_map`
  everywhere.
- **Enums with droppable payloads and full pattern matching.** Done: droppable payloads, integers, characters, strings, ranges, `|`,
  guards. A `match` that is a value on an enum with droppable payloads works. Nested patterns (`Some(Shape::Circle(r))`, `Num(0)`) are done. Left (**P1**, it blocks AST and HIR enums): guards and nested
  patterns on enums with droppable payloads. AST, HIR and MIR
  nodes are naturally enums with payloads.
- **Error handling** with propagation: done (`T!E`, `try`; section 1).
- **Generics checked against bounds and usable across modules** (`Vec<Node>` defined in `std:core`, used everywhere).
- **Arena allocation** through the `Allocator` work, for AST and HIR nodes.
- **Strings:** formatting (`format`/`print` with arguments), building, UTF-8 iteration, number ↔ text conversion.
- **Code generation for everything the compiler uses**: optionals, computed globals, lambdas with captured state.

### What the standard library needs first
- File system: read and write whole files, directories, paths, timestamps (the BMI cache and stamps need them).
- Processes: spawn with arguments, folder and environment, capture output (what `fool.platform` does now).
- Environment variables, command-line arguments, exit codes.
- Threads and a large-stack thread (the compiler runs on 512 MiB today), and later a thread pool.
- SHA-256 (the BMI cache key) and a fast hash for maps.
- Time, for build stamps.

### What the compiler needs first
- Debug info, so the Fool-written compiler can be debugged.
- Reasonable speed: at least `-O1` through LLVM, or the self-hosted compiler will be slow to build itself.
- Stable diagnostics output, so the existing negative tests (`// expect-error:`) can check both compilers.

### Stages
1. **Stage 0** is the C++ `foolc`. It stays the reference until stage 2 passes the whole test suite.
2. **Port bottom-up, smallest and most self-contained first**, each piece tested against the C++ one:
   TOML reader → manifest and version resolution → lexer → parser and AST → module graph and symbol tables → type checker
   → HIR lowering → MIR → LLVM IR writer → driver.
3. **Stage 1** = the Fool compiler built by stage 0. **Stage 2** = the Fool compiler built by stage 1. Stage 1 and stage 2
   must produce the same output (the same LLVM IR) for the whole test suite and for themselves.
4. **Bootstrapping afterwards:** a fresh machine needs a way to get the first compiler. Pick one:
   - publish prebuilt seed binaries per platform;
   - keep the C++ compiler able to build the Fool compiler for some versions, then freeze it;
   - have the Fool compiler emit portable LLVM IR or C for itself, committed as the seed.
5. **Move the tests off C++ and CMake:** the `.fl` cases and their expected outputs already describe behaviour rather than
   the implementation; the runner moves into `foolc test` (section 3, step 8).

### Milestones
| Milestone | Meaning |
| :--- | :--- |
| M1 | A Fool program reads a file, parses TOML into a `HashMap`, and prints it, with no C runtime |
| M2 | The Fool lexer and parser give the same AST dump as the C++ ones on the whole test suite |
| M3 | The Fool front end gives the same diagnostics on all negative tests |
| M4 | Stage 1 builds every test program; its output matches stage 0 |
| M5 | Stage 2 equals stage 1: Fool compiles itself |
| M6 | The C++ compiler is frozen as the bootstrap; new features are written in Fool only |
