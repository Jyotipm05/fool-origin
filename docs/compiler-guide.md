# How `foolc` works: a guided tour

This is one long read for a programmer who knows C++ (or any systems language) but has not worked on a compiler, or on this one.
It explains **what each part of `foolc` does, which design idea it uses and why, and where that lives in the code**. It is meant
to be read once, top to bottom; after that, [`source-structure.md`](source-structure.md) is the reference map of files and modules,
[`language.md`](language.md) the language itself, and [`errors.md`](errors.md) every error code.

Contents:
[1. The idea in one page](#1-the-idea-in-one-page) ·
[2. Fool in five minutes](#2-fool-in-five-minutes) ·
[3. Foundations used everywhere](#3-foundations-used-everywhere) ·
[4. One program through every stage](#4-one-program-through-every-stage) ·
[5. The front end: text to a tree](#5-the-front-end-text-to-a-tree) ·
[6. Modules, packages and macros](#6-modules-packages-and-macros) ·
[7. Checking: is the program right?](#7-checking-is-the-program-right) ·
[8. Lowering: HIR and MIR](#8-lowering-hir-and-mir) ·
[9. The back end: LLVM IR to an executable](#9-the-back-end-llvm-ir-to-an-executable) ·
[10. Design decisions that run through everything](#10-design-decisions-that-run-through-everything) ·
[11. Following one change through the code](#11-following-one-change-through-the-code) ·
[12. Finding your way: dumps, tests, debugging](#12-finding-your-way-dumps-tests-debugging) ·
[13. Where to start reading](#13-where-to-start-reading) ·
[14. Glossary](#14-glossary)

---

## 1. The idea in one page

A compiler is a **chain of translations**. Each stage takes one representation of the program, checks or improves it, and hands
the next stage a representation that is closer to the machine and has fewer things left to decide. Every stage owns one data
structure, and most of the code of a stage is "walk that structure and build the next one".

```text
 source text  (.fo / .fl / .fex files)
     │  Lexer                     characters  → tokens
     │  Parser                    tokens      → AST (abstract syntax tree), one per file
     ▼
 Module graph (Pass 1)            which file is which module, what imports what, packages, macros, order to compile in
     ▼
 Symbol table (Pass 0)            per module: which declarations exist (after @target / @if), constants, what imports make visible
     ▼
 Type checker (Pass 2)            names → declarations, types of every expression, all the language rules, the error messages
     ▼
 HIR lowering                     a typed, fully resolved, desugared copy of every function; generics turned into copies per type
     ▼
 MIR lowering                     a control-flow graph: basic blocks, explicit order of evaluation, memory as "places"
     ▼
 LLVM emitter                     textual LLVM IR, one module per Fool module
     ▼
 clang + lld                      object files, then one executable
```

Three things are worth knowing before anything else:

1. **Errors are found as early as they can be, and reported once.** The lexer and parser report syntax; Pass 1 reports import
   and package problems; Pass 2 reports almost everything else. Lowering assumes a checked program: when it meets something it
   cannot translate yet, it says so ("not lowerable yet") instead of guessing.
2. **The tree from the parser is never changed by later passes** (with a few deliberate, documented exceptions such as type
   aliases being expanded in place). Each pass keeps what it learns in its *own* tables, keyed by pointers to tree nodes. That is
   what lets one parsed file be checked several times, once per configuration of a module (see "instantiations" in §6.2).
3. **`foolc` is a front end plus a code generator, not a full optimizer.** It emits LLVM IR and lets clang/LLVM optimize and
   produce machine code. The interesting design work is in the language rules, the module system and the lowering.

---

## 2. Fool in five minutes

Enough of the language to follow the rest. The full story is in [`language.md`](language.md).

**Files.** A *unit* is one stem in one folder, made of up to three kinds of file:

| File | Role |
| :--- | :--- |
| `name.fo` | the interface: what other modules may use (declarations, `pub` items) |
| `name.fl` | the implementation (bodies) |
| `name.fex` | foreign and platform-specific bindings, gated by `@target(...)` |

A file name can carry a *part* and *targets*: `http.parse.fl` is the part `parse` of module `http`; `io@posix.fl` is only used on
POSIX targets.

**Modules are paths.** There is no `module` line: a file's module is its path from the package's source root
(`net/http.fl` is `net:http`). An import names a path: `#import @std:io;`, `#import lib;`, `#import @pack:shapes:area;`.

**Visibility** has four levels: no mark (private to the file unit), `mod` (the module), `pkg` (the package), `pub` (everyone).

**Packages** are folders with a `fool.toml` (name, version, dependencies, options, build steps). `overwrite.toml` beside it
overrides settings locally. `fool.lock` records the versions chosen.

**Compile-time code.** `constx` values and `constx fn` functions run inside the compiler; `@if (...)` keeps or drops code;
`@target(...)` restricts code to platforms. Package facts such as `@version("kit")`, `@has("kit")`, `@option(...)` can be tested
in `@if`.

**Macros** are declarative templates over tokens: `pub macro twice(x: expr) -> expr { $x * 2 }`, called `$twice(3)`.

**Generics** use `<T>` with interface bounds; each use with a new type makes a new copy of the code (monomorphization).

```fool
#import @std:io;

pub fn square(x: i32) -> i32 {
    return x * x;
}

fn main() -> i32 {
    var total: i32 = 0;
    for (var i: i32 = 1; i <= 3; i = i + 1) {
        total = total + square(i);
    }
    return total;
}
```

---

## 3. Foundations used everywhere

These small pieces appear in every stage. Learn them first and the rest reads easily.

### 3.1 C++23 modules instead of headers

The source is split into named modules: an interface file (`.ixx`, e.g. `src/Sema/SymbolTable.ixx`, `export module fool.sema:symbols;`)
and implementation files (`.cpp`) that `import` it. There are no project headers; standard headers are included in each
module's *global module fragment* at the top. Modules make the dependency order explicit and checked:
`common → diagnostics → lexer → ast → parser → sema → hir → mir → llvm`, with `modgraph` (Pass 1) and the `driver.*` modules on
top. A module may only use what is below it. The full table is in [`source-structure.md` §4](source-structure.md#4-modules).

One practical effect: changing an exported declaration in a low module (say `fool.ast`) rebuilds almost everything above it.
Changing a `.cpp` rebuilds only that file.

### 3.2 Arena allocation

Compilers make millions of small objects (tree nodes) that all live until the end of the compilation. Instead of `new`/`delete`
for each, `foolc` allocates them in an **`Arena`** (`src/Common/Common.ixx`): big blocks of memory handed out piece by piece and
freed all at once. It is fast (a pointer bump), has no fragmentation, and makes "who owns this node?" trivial: the arena does.
Rule: AST nodes are always `m_arena.create<Node>(...)`, never `new` or `make_unique`. HIR and MIR, which are built and dropped
per module, are ordinary C++ objects that own their parts.

### 3.3 String interning: `SymbolID`

Every identifier and most strings are **interned**: the `StringInterner` keeps one copy of each distinct string and hands out a
32-bit `SymbolID`. Comparing two names is then comparing two integers, maps are keyed by integers, and a token or node stores
4 bytes instead of a string. `name_of(id)` / `text_of(id)` / `StringInterner::get().resolve(id)` turn it back into text for
messages. When you see `SymbolID m_name` anywhere, it is a name.

### 3.4 Source positions and diagnostics

`SourceLocation` (line, column, byte offset) and `SourceSpan` (start, end) are carried by every token and node, so any message can
point at the code. Messages go through the **`DiagnosticEngine`** (`src/Common/Diagnostics.ixx`):

- every error has a **code** (`P` parser, `L` module graph and packages, `T` type checking, …), e.g. `error[T0018]`.
  `docs/errors.md` documents each one and is generated from data outside the repo; `foolc --explain T0018` prints the entry
  (the text is embedded in the binary).
- a message can have **notes** ("declared here") at other places, even in other files.
- a message can carry **fix edits** (`m_diag.fix(...)`): text to insert or replace. `foolc --fix` applies them and checks again.
- warnings have no code; `-Werror` turns them into errors.

The engine knows the *current file*; passes call `set_current_file` as they move between files, so a span (which has no file in
it) is always read against the right file.

### 3.5 A big stack, on purpose

Every pass is a recursive walk over a tree, and a deeply nested program means deep recursion. `main` runs the whole compiler on
a thread with a large reserved stack (`COMPILER_STACK_BYTES`, 512 MiB on 64-bit; only what is used is committed) through
`platform::run_with_stack` (`src/Common/Platform.cpp`). The parser also refuses nesting deeper than `Parser::MAX_NESTING`
(10 000), and the compile-time interpreter has its own call depth and stack budget. `tests/limits/` checks that huge inputs give
an error, never a crash.

### 3.6 Fast casts on node kinds

Nodes form class hierarchies (`ExprNode`, `StmtNode`, `DeclNode`, `TypeNode`). Code asks "is this an identifier?" with
`fast_cast<const IdentifierExpr*>(expr)`, which checks a stored kind tag instead of using RTTI. Most of the checker is long
chains of `if (const auto* x = fast_cast<...>(node)) { ... }`.

---

## 4. One program through every stage

Take this file, `tour.fl`:

```fool
fn square(x: i32) -> i32 {
    return x * x;
}

fn main() -> i32 {
    var total: i32 = 0;
    for (var i: i32 = 1; i <= 3; i = i + 1) {
        total = total + square(i);
    }
    return total;
}
```

`foolc` can show the program after most stages. These outputs are real (trimmed).

**After the type checker** (`foolc --dump-types tour.fl`): every expression with its span and inferred type.

```text
2:12-17 binary i32        x * x
2:12-13 ident i32         x
7:26-32 binary bool       i <= 3
8:25-34 call i32          square(i)
```

**HIR** (`--dump-hir`): every name is resolved to a numbered local (`x#0`, `total#0`, `i#1`) or a function; literals carry
their type (`0:i32`); the `for` loop has a uniform shape.

```text
fn main() -> i32 {
  let total#0: i32 = 0:i32;
  {
    let i#1: i32 = 1:i32;
    for (<= i#1 3:i32) step (= i#1 (+ i#1 1:i32)) {
      (= total#0 (+ total#0 (call square i#1)));
    }
  }
  return total#0;
}
```

**MIR** (`--dump-mir`): no more nested expressions or loops, only basic blocks (`bb0` …) that end in a jump (`goto`,
`branch`, `return`), and temporaries (`_2`, `_3`) that make the order of evaluation explicit.

```text
fn main() -> i32 {
  let total#0: i32;  let i#1: i32;  let _2: bool;  let _3: i32;  let _4: i32;
  bb0:  total#0 = 0:i32
        i#1 = 1:i32
        goto bb1
  bb1:  _2 = i#1 <= 3:i32
        branch _2, bb2, bb4
  bb2:  _3 = total#0
        _4 = call square(i#1)
        total#0 = _3 + _4
        goto bb3
  bb3:  i#1 = i#1 + 1:i32
        goto bb1
  bb4:  return total#0
}
```

**LLVM IR** (`--emit-llvm`): scalar locals have become SSA values joined by `phi` at the loop head, and every `+` / `*` is an
overflow-checked intrinsic that stops the program with the source position when it overflows.

```llvm
define i32 @"tour.square"(i32 %p0) {
  %t1 = call { i32, i1 } @llvm.smul.with.overflow.i32(i32 %p0, i32 %p0)
  %t0 = extractvalue { i32, i1 } %t1, 0
  %t2 = extractvalue { i32, i1 } %t1, 1
  ...                                   ; overflow → print "tour.fl:2:12: integer overflow", abort
  ret i32 %t0
}
bb1:
  %ph0_ = phi i32 [ 1, %bb0 ], [ %t6, %in.2 ]    ; i
  %ph1_ = phi i32 [ 0, %bb0 ], [ %t2, %in.2 ]    ; total
```

`foolc --build tour.fl -o tour` then compiles that IR with clang and links an executable that exits with 14.

The rest of this guide explains each step of that path.

---

## 5. The front end: text to a tree

### 5.1 Lexer — `src/Lexer/`

**Job:** turn characters into **tokens**: keywords (`KwFn`), identifiers, literals, punctuation (`Arrow` for `->`, `FatArrow` for
`=>`, `DoubleColon`).

**Design:**

- *Zero copy.* A `Token` (`Lexer.ixx`) holds its kind, its interned `m_symbol_id`, a `string_view` of its text into the source
  (`m_raw_lexeme`) and its span. No strings are copied while lexing.
- `tokenize_all()` lexes the whole file up front into a `std::vector<Token>`. The parser can then look ahead and back up freely,
  and the macro expander can work on token lists (§6.3).
- A UTF-8 byte-order mark at the start is skipped; lexical errors are ordinary diagnostics.

A token also has `m_home`: for a token a macro template wrote, the macro's file (see §6.3). Everything else leaves it empty.

### 5.2 Parser — `src/Parser/`

**Job:** turn tokens into an **AST**, a tree of nodes that mirrors the grammar: `FunctionDeclNode` with parameters and a body,
`BinaryExpr` with an operator and two operands, `ForStmt`, `TypeNode` for written types, and so on (`src/AST/AST.ixx`). One
`ModuleAST` per file holds its declarations plus a few lists later passes need (every path type, every qualified path,
the macro definitions and calls).

**Design ideas:**

- **Recursive descent.** One C++ function per grammar rule (`parse_declaration`, `parse_statement`, `parse_for`, `parse_type`, …),
  calling each other as the grammar nests. Easy to read, easy to give good messages.
- **Pratt parsing for operators.** Binary operators are parsed by one loop that compares *precedences*
  (`Parser::get_precedence`): `a + b * c` binds `*` tighter without one function per precedence level.
- **Speculation.** `<` is ambiguous: `zero<i32>()` is a generic call, `a < b` a comparison. The parser tries to read generic
  arguments (`begin_speculation` … `end_speculation`), checks that what follows makes sense (`::`, `(`, `{`), and rewinds the cursor
  if not. Diagnostics produced while speculating are discarded.
- **Error recovery.** After an error the parser *synchronizes*: skips to the next `;`, `}` or statement keyword
  (`synchronize_statement`) and continues, so one mistake gives one message, not fifty. The iron rule: every recovery path must
  consume at least one token, or the parser loops forever.
- **Old spellings get a message, not a syntax error.** When a construct is renamed, the parser recognizes the old form and says
  what to write now (e.g. `option(...)` → `@option(...)`).
- **Files:** `Parser.cpp` (token helpers, recovery, expressions), `ParserDecl.cpp` (imports, attributes, functions, contracts),
  `ParserTypes.cpp` (classes, interfaces, enums …), `ParserStmt.cpp` (statements), `ParserMacro.cpp` (macro syntax).

### 5.3 The parse cache (`.flbmi`) — `src/Module/BMICache.*`, `BMICodec.cpp`

Parsing the whole standard library on every run is wasted work. With `--cache`, a parsed `ModuleAST` is **serialized** to a binary
file (`.flbmi`, "binary module interface") and the next run decodes it instead of lexing and parsing.

- **Key:** `Hash128(format version ‖ front-end fingerprint ‖ source text ‖ template args ‖ target)`. The *front-end fingerprint* is
  a hash CMake computes over the lexer, parser and AST sources, so any change to the compiler's tree shape automatically misses
  the old cache. That is why the format version can stay at 0.1 until the first release.
- **Codec:** `BMICodec.cpp` has one write case and one read case per node type. Every new AST field must be added to both.
- **Testing:** `--bmi-roundtrip` pushes every file through encode → decode before checking, and the golden tests run twice, once
  that way; a forgotten field shows up as a diff.
- Files that use macros are not cached (they are parsed twice anyway, §6.3).

---

## 6. Modules, packages and macros

### 6.1 The module graph (Pass 1) — `src/Module/ModuleGraph.*`

**Job:** from a set of files and search roots, work out **which module each file belongs to, what each import refers to, which
packages and versions are used, and in which order modules must be checked.**

**How:**

1. **Index files.** Every `.fo` / `.fl` / `.fex` below the search roots (`-I`, the standard library, `examples/`) is recorded with
   its module name, derived from its path (`file_module_name`). Platform files whose `@target` does not match are set aside.
2. **Resolve imports.** An import is a path relative to a root: `@std:` (standard library), `@src`, `@lib`, `@pack:` (a package),
   the importing file's folder, or `[part]` for a part of the same module. `resolve_imports` turns each into a `ResolvedImport`:
   the target module plus the *privacy units* (files) it covers. Missing, self and folder imports are errors with suggestions.
   Files not indexed yet are loaded from disk on demand.
3. **Import-controlling `@if`.** An `@if` around imports must be decidable before types exist, so it may only test package facts
   (`@version`, `@has`, `@feature`, `@option`, `@info`), `os`, `arch`, `def` and `#params`. The graph evaluates it with no symbol
   table (`collect_active_imports`); if it cannot decide, it follows every branch.
4. **Order.** Imports are edges; a **topological sort** gives an order in which every module comes after what it imports
   (`sort_topological`). A cycle is an error that prints the loop.

**Instantiations.** A module can take parameters (`#params N = 4;`, `#str NAME = "x";`) and an import can pass arguments. Each
distinct argument set is checked as its own *instantiation* of the same parsed files. That is the main reason the AST is
immutable: one tree, several symbol tables.

### 6.2 Packages, manifests and versions — `src/Module/Manifest.*`, `Resolve.*`, `Toml.*`, `BuildScript.*`

- **`fool.toml`** is read by a small built-in TOML reader (`Toml.cpp`; `--toml-selftest` tests it). `overwrite.toml` is *merged*
  on top (`toml::merge`), so local overrides need no edit to the shared file. The result is a `Manifest`: package name and
  version, dependencies (path, git or registry form; a short form `kit = "1.2"` and a table form), `[options]`, `[features]`,
  `[profiles]`, `[info]`, `[build]`, `[link]`.
- **Version resolution** (`Resolve.cpp`) picks one version per package for the whole dependency graph so that every requirement
  (`^1.2`, `>=2.0, <3`) holds. It is a **backtracking search**: try the highest candidate, recurse, undo on conflict. A conflict is
  reported with the chain of requirements that caused it.
- **`fool.lock`** records the choice so the next build is reproducible, with a checksum of each installed package's files;
  `--locked` refuses to change it, `--update-lock` ignores it, `--update-lock=kit` moves one package and only what must follow.
- **Package facts** (`PackageFacts`, `DepFacts`) expose versions, features, options and `[info]` values to `@if` and to code.
- **Build steps** (`BuildScript.cpp`): `[build.steps]` run programs before a build (generators, native libraries), in `after`
  order, `jobs` at a time, with up-to-date stamps. They run arbitrary programs, so a package's steps run only when allowed
  (`--allow-build-steps`, or the project's own `fool.toml`). `--show-packages` prints what was resolved and why.

### 6.3 Macros — `src/Macro/`

Fool's macros are **declarative**: a macro is a template of tokens with typed holes.

```fool
pub macro swap(a: ident, b: ident) -> stmts {
    var tmp = $a;
    $a = $b;
    $b = tmp;
}
```

**Where they run:** on **tokens, before the final parse**. A file that defines or calls macros is parsed once quietly to find the
definitions and the calls; `MacroExpander` (`Macro.cpp`) then replaces each call's tokens with the filled-in template; the result is
parsed again for good (`ModuleGraphPass1::expand_macros`). `foolc --expand file` prints a file after expansion.

**Typed parameters.** A parameter's kind (`expr`, `ident`, `type`, `stmts`, `item`, …) says what the call may pass, and the
arguments are parsed as exactly that, so `$twice(1 +)` is an error at the call, not a mystery inside the template. The result kind
(`-> expr`, `-> stmts`, `-> items`) says where a call may stand.

**Hygiene** — the important design idea. Text substitution (C's `#define`) is dangerous because names in the template mean
whatever they mean *where it is pasted*. Fool's rules:

- a local the template declares (`var tmp`) is renamed per expansion (`tmp$1`), so it can neither clash with nor leak to the
  caller (`Substituter::find_locals`, `push_plain`);
- names the template *binds* itself (parameters, fields, lambda and loop variables, items it declares) are left alone
  (`find_bound`);
- **any other name the template writes is looked up in the macro's own module first**, private declarations included. The
  expander tags such tokens with `Token::m_home` (the macro's file); the parser copies the tag into `IdentifierExpr::m_home`,
  `TypeNode::m_home` or `PathExpr::m_home`; Pass 1 turns the file into the module; and `SymbolTablePass0::bind_macro_names`
  binds each name to the macro module's declaration. A name that module does not have is looked up at the call site with a
  warning: the author should pass it as an `ident`. (§11 walks through how this was built.)
- what the caller passes (`$a`) keeps the caller's meaning.

`$( ... )` runs a constant expression while expanding (step C of [`macros.md`](macros.md)); `$[name(...)]` before a declaration
is an *attribute macro* that adds items next to it.

---

## 7. Checking: is the program right?

Checking runs **per module, in the topological order**, in `check_module_group` (`src/Driver/Check.cpp`): build the symbol table
(Pass 0), add the tables of the modules it imports (already built, thanks to the order), run the type checker (Pass 2), then the
optional borrow checker.

### 7.1 Pass 0: the symbol table — `src/Sema/SymbolTable.*`

**Job:** answer "what declarations exist in this module, under this configuration, and what can it see?"

- **Pruning.** `@target(...)` declarations for other platforms and the untaken branches of top-level `@if` are left out. The tree
  is not modified: the table keeps the list of *active* declarations.
- **Collection.** Functions, overload sets, classes, enums, interfaces, rulesets, blueprints, type aliases and globals go into
  hash maps keyed by `SymbolID`. A `namespace` is flattened: its function `f` is registered as `ns::f`.
- **Views.** Each import becomes an **`ImportedModule`** view: a pointer to the imported module's table, narrowed to the files the
  path named, to `{a, b}` selections, renamed by `as`, plus what that module re-exports with `pub #import`. Every `find_*`
  lookup first checks this module's maps, then walks the views. So "not imported" simply means "not found", with no special case.
- **Privacy units.** A file stem in a folder is one unit (`unit_key`): `vec.fo` and `vec.fl` see each other's private items.
  `is_accessible(decl, file)` answers visibility, but **the lookups do not filter by it**. The checker finds the declaration and
  then reports "X is private to 'lib.fo'; declare it `pub`" at the use, which is far more helpful than "unknown name".
- **A cache of view lookups.** Lookups through views run thousands of times; the answers are cached and the cache is dropped when
  any view or table changes (`s_generation`).

### 7.2 Constant evaluation — `src/Sema/ConstEval.*`

`constx` values, array lengths, enum values, `@if` conditions and `constx fn` calls are computed **inside the compiler**.
`ConstEvaluator` evaluates expressions to a `ConstValue` (integers up to 128 bits in a portable `Wide128`, floats, bools, strings,
lists …) and reports overflow, division by zero and out-of-range values as compile errors. `ConstRun` is a small **interpreter**
for `constx fn` bodies, with limits on steps (2 000 000), call depth (200) and native stack. The limits exist so a buggy constant
gives an error, not a hung or crashed compiler; the stack budget is sized so debug and sanitizer builds of `foolc` reach the
same depth (a sanitizer build uses ~20 KiB per interpreted call).

### 7.3 Pass 2: the type checker — `src/Sema/TypeChecker*.cpp`

**Job:** apply every language rule to every function body and declaration, and record what it learned for lowering.

- **Scopes.** A stack of scopes (`m_scopes`) maps local names to bindings (mutable, immutable, view, …). An identifier is first a
  local, then a global or function of the module and its views.
- **Types.** `StaticType` (`TypeChecker.ixx`) is the checker's type: a kind (`Int`, `Float`, `Named`, `Pointer`, `Optional`,
  `Function`, `Tuple`, …), widths, the declaring module of a named type, inner types. **`Unknown` means "could not tell"** and
  every check that needs the type is then skipped rather than guessed, so the checker never reports an error it is not sure of.
- **What it checks:** consistency of `.fo` declarations with `.fl` definitions; immutability and receivers (`this &self`,
  `&const self`); argument binding (named, default, spread arguments); implicit conversions; optionals and their narrowing after
  `if (x != null)`; lambdas and captures; casts; `match` exhaustiveness; return paths; constructors and initialization;
  serialization; visibility at every use (`check_access`, `check_type_access`, `check_field_access`).
- **Overloads and generics.** Overload resolution picks the best candidate per call (`design-overloading.md`). A generic body is
  checked against its bounds (`TypeCheckerBounds.cpp`): inside `fn f<T: Hash>(x: T)`, only what `Hash` promises may be used.
- **Results for later stages.** For every call it records which declaration it bound (`ResolvedCall`, `find_resolved_call`), and
  for every expression its type (`expression_types()`, what `--dump-types` prints). HIR lowering reads these instead of
  re-deciding.
- **Files by topic:** `TypeChecker.cpp` (declarations, scopes, statements, visibility), `TypeCheckerExpr.cpp` (expressions, calls,
  struct literals), `TypeCheckerMatch.cpp`, `TypeCheckerCasts.cpp`, `TypeCheckerOptional.cpp`, `TypeCheckerLambda.cpp`,
  `TypeCheckerBounds.cpp`, `CtorChecker.cpp`, `TypeCheckerSerialize.cpp`.

### 7.4 Borrow checker (opt-in) — `src/Sema/BorrowChecker.*`

With `--check-borrow`, each function is walked twice (collect uses, then check), tracking which locals are borrowed while a
borrow is live, to enforce *aliasing XOR mutability*: many readers or one writer. It is intra-procedural (one function at a time).
Move checking (use after move) is separate and always on, in the HIR drop pass (§8.1).

---

## 8. Lowering: HIR and MIR

"Lowering" means translating to a simpler representation, one step closer to the machine.

### 8.1 HIR — `src/HIR/`

**HIR** (high-level IR, `HIRCore.ixx`) is a typed copy of each function in which **nothing is left to look up**:

- every name is a local index (`total#0`), a global, or a specific function;
- every type is an entry in a `TypeTable` (interned, so types compare by index);
- every implicit conversion is an explicit node; default arguments are filled in; `@if` is gone; loops have one shape.

**Monomorphization.** A generic function or class is not lowered once. Each use with concrete types (`Vec<i32>`, `max<f64>`)
puts an *instantiation* on a queue; the lowerer makes a separate copy for each (`LowerGenerics.cpp`). This is how C++ templates
and Rust generics work: fast code, at the cost of code size.

**The drop pass** (`Drops.cpp`) walks the lowered bodies to find **use after move** and to insert **destructor calls** at the
end of scopes, at `return`, `break` and on assignment, so later stages and the generated code never have to think about them.

**Never silently wrong.** A function that uses something HIR cannot express yet is kept as "not lowerable yet" with the reason
and line (`--dump-hir` lists them; `--build` refuses a program that reaches one).

**Files:** `Lower.cpp` (entry), `LowerTypes.cpp`, `LowerGenerics.cpp`, `LowerFunctions.cpp`, `LowerStatements.cpp`,
`LowerExpressions.cpp`, `LowerCalls.cpp`, `Drops.cpp`, `HIR.cpp` (printer).

### 8.2 MIR — `src/MIR/`

**MIR** (mid-level IR, `MIR.ixx`) is a **control-flow graph**: each function is a list of **basic blocks**; a block is a straight
list of statements that ends in exactly one **terminator** (`goto`, `branch`, `switch`, `return`, `call`).

- `if`, loops, `break`, `continue`, `&&`, `||` and `match` become blocks and jumps (`Build.cpp`, the `Builder`).
- Nested expressions become statements writing **temporaries**, which fixes the order of evaluation explicitly. A value read
  before a later operand calls a function is copied out first (`_3 = total#0` in §4), so the call cannot change it underneath.
- Memory is described by **places** (a local plus projections: field, index, dereference, enum payload), values by **operands**
  and **rvalues**.
- Blocks nothing reaches are removed, and **`mir::verify`** checks the graph (every block terminated, every jump to a real block,
  types consistent). `--mir-selftest` feeds the verifier hand-built broken graphs to prove it catches them.

MIR reads only the HIR module; it never looks back at the AST or the checker. That separation is deliberate: each stage depends
only on the one before.

---

## 9. The back end: LLVM IR to an executable

### 9.1 The emitter — `src/Codegen/LLVM/`

`llvm::emit` turns each MIR module into **textual LLVM IR** (the `.ll` language shown in §4), not through the LLVM C++ API.
Text keeps `foolc` free of a heavy library dependency, is easy to read and diff in golden tests (`tests/llvm/`), and clang accepts
it directly.

What the emitter does on the way:

- maps types to LLVM types (`Emitter::type` / `named_type`), using the class layouts HIR recorded (`ClassInfo`);
- turns scalar locals into SSA values with `phi` nodes at join points (the loop in §4), and keeps the rest in stack slots;
- makes arithmetic **checked**: `+`, `-`, `*` use LLVM's `*.with.overflow` intrinsics and stop the program with the source
  position on overflow; indexing is bounds-checked the same way;
- names symbols by module (`tour.square`), writes globals after functions, and adds a C `main` wrapper;
- emits debug info with `-g` (CodeView + `.pdb` on Windows, DWARF elsewhere).

### 9.2 Build mode — `src/Driver/Build.cpp`, `main.cpp`

`foolc --build main.fl -o app`:

1. runs the project's allowed build steps, loads the entry's module graph (only what `main` reaches), checks it;
2. lowers and emits **one LLVM module per Fool module**;
3. runs **one clang per module, `-j` at a time**; with `--cache`, a module whose IR did not change is not compiled again (objects
   are cached per profile);
4. links with **lld** when found (else the system linker), adding `[link]` libraries; `--lto` uses ThinLTO to inline across
   modules; `--release` is `-O3`, the default is a debug build `-O0`.

A project build goes to `<project>/.fool_build/<target>/<profile>/`. `--profile NAME` picks `[profiles.NAME]` from `fool.toml`;
`-D NAME=value` sets `#params`, `#str` and `[options]`.

### 9.3 The driver — `src/main.cpp`, `src/Driver/`

`main` parses options (`Driver/Options.cpp`) and picks a mode:

| Mode | Function | What it does |
| :--- | :--- | :--- |
| file mode | `run_file_mode` | checks the named files as one workspace (and their imports) |
| project mode | `run_project_mode` | no files given: checks every module below the roots (`stdlib/`, `examples/`, `-I`) |
| build mode | `run_build_mode` | `--build`: the pipeline above, ending in an executable |
| test mode | `Driver/Expect.cpp` | a file with `// expect-error:` comments passes only if exactly those errors are reported |
| fix mode | `Driver/Fix.cpp` | `--fix`: apply suggested edits, check again |

---

## 10. Design decisions that run through everything

| Decision | Why |
| :--- | :--- |
| AST immutable after parsing; passes keep side tables | one tree can be checked under several configurations (instantiations, targets); no pass can corrupt another's input |
| Lookups find private names; the error is at the use | "X is private to 'lib.fo'; declare it `pub`" with a fix, instead of "unknown name X" |
| `Unknown` type means skip, never guess | no false errors; a check that cannot be sure stays silent |
| One error per problem, then recover | parser synchronization, "a call that failed is reported once", silent re-parses after macro errors |
| Every error has a code, a doc entry and often a fix | `--explain`, `--fix`, and a stable vocabulary for tests and users |
| Each stage reads only the stage before | MIR never reads the AST; the backend never reads the checker. Stages can be tested and replaced alone |
| "Not lowerable yet" instead of wrong code | an unsupported feature is a visible, explained refusal |
| Text formats between tools (LLVM IR text, TOML, dumps) | readable, diffable, golden-testable; no heavy library dependencies |
| Limits everywhere (nesting, interpreter steps and stack, macro depth) | hostile or buggy input gives an error, never a crash or a hang |
| Determinism (ordered maps where output order matters, sorted module order) | the same input always gives the same output and the same cache keys |
| The standard library avoids overloading | simpler lookup and messages for the most used code |
| Builds the same with clang and MSVC (no `__int128`; `Wide128` instead) | portability of the compiler itself |

Code conventions (class layout with members first and an `m_` prefix, no `printf`, `string_view` for read-only text, never keep a
reference into a growing vector across an insert, evaluation order of arguments is unspecified) are listed in
[`source-structure.md` §5](source-structure.md#5-conventions).

---

## 11. Following one change through the code

The best way to see how the stages fit together is to follow a feature. Here is the macro-hygiene change from §6.3: *a name a
macro template writes is looked up in the macro's module*. Problem before: `lib`'s `pub macro scaled` called `helper()`, which
was looked up in the *caller's* module — a caller with its own `helper` silently changed the macro, and a private `helper` of
`lib` could not be used at all.

1. **Lexer — carry the information.** `Token` gained `m_home`. Tokens are the only thing that flows from the expander to the
   parser, so the fact "this came from the template of macro M" must ride on them.
2. **Macro expander — set it.** `Substituter::push_plain` copies template tokens into the expansion. For an identifier that is not a
   hygienic local, not a field after `.`, and not bound by the template itself (`find_bound`), it sets `m_home` to the macro's
   file.
3. **AST + parser — keep it.** `IdentifierExpr`, `TypeNode` and `PathExpr` gained `m_home`; the parser copies the token's tag in
   `parse_path_expression`, `parse_braces` and the type parser, and lists tagged identifiers in `ModuleAST::m_home_names`.
4. **BMI codec — serialize it.** Write and read the new fields (`BMICodec.cpp`), or a cached tree would lose them.
5. **Module graph — translate it.** Only Pass 1 knows which file is which module, so after the final parse of an expanded file it
   turns each file tag into a module tag, and drops tags of the file's own module (nothing to do there).
6. **Pass 0 — bind it.** `bind_macro_names`, called at the start of checking a module:
   - for a function, variable or constant: find the declaration as the macro's module sees it (its own, else its imports'), give
     the use a name of its own (`lib::helper`), and add a hidden `ImportedModule` view (`m_macro_home`) that answers that one name.
     Every existing lookup then finds it with no other change.
   - for a type or `Type::member` path: set its declaring module, which type resolution already honors.
  - for a longer path (`ns::f`, `u::triple` through one of the macro file's imports): work out which table its leading
    segments name in the macro's module, rewrite the path to start with a prefix of its own (`(lib)::ns::f`), and add a
    qualified-only view answering that prefix, so the lookups of qualified paths find it as they find `kit::ns::f`.
   - not found there but found at the call site: warn, and leave the name to the caller.
7. **Pass 2 — privacy.** The declarations reached this way are the macro's own to use, so `check_access`, `check_type_access`,
   `check_field_access` and `check_method_access` skip them (a recorded use: file, start of the macro call, module).
8. **HIR, MIR, codegen — nothing.** By then names are declarations, wherever they came from. This is the payoff of stage
   separation.
9. **Tests and docs.** `tests/project/macro_home/` (a caller with its own `helper` and its own `Cell`; a private class, enum,
   function and constant of `lib`; the warning case), `CMakeLists.txt`, `docs/language.md`, `docs/macros.md`.

[`source-structure.md` §6](source-structure.md#6-adding-a-language-feature) lists the same checklist for new syntax, with more
examples (`match`, `for`, enums with values).

---

## 12. Finding your way: dumps, tests, debugging

**See what a stage produced:**

| Flag | Shows |
| :--- | :--- |
| `--expand` | each file that uses macros, after expansion |
| `--graph` | the module compilation order |
| `--show-packages` | each project's settings and where its packages resolved |
| `--dump-types` | every expression with its inferred type |
| `--dump-calls` | every call's arguments in ABI order, defaults filled |
| `--dump-reflection` | classes, structs, enums with fields and serializability |
| `--dump-hir` / `--dump-mir` | the IRs (functions not lowered are listed with the reason) |
| `--emit-llvm`, `--keep-ll` | the LLVM IR |
| `-v` | platform files left out for the target |
| `--explain CODE` | what an error code means, an example, the fix |

**Tests** (`tests/`, driven by `CMakeLists.txt` and `tests/run_cases.cmake`): 18 CTest groups, each running many cases of
three kinds — `ok` (exit 0, output matches a regex), `fail` (a clean rejection with the expected message) and `golden` (output
equals a `.expected` file). The folders map to stages: `negative/` and `positive/` (checker), `types/`, `calls/`, `hir/`, `mir/`,
`llvm/` (golden dumps), `run/` and `programs/` (build and run, checking `// expect-exit` / `// expect-output`), `project/` and
`project/pkg_*` (module graph, packages), `cache/`, `limits/`, `build_steps/`. Dropping a file in a folder adds a case at the next
configure. One case can be run alone with `-DONLY=...` (see [`source-structure.md` §7](source-structure.md#7-tests)).

**Debugging tips:**

- A wrong error message: find its code in `errors.md`, grep the code (`"T0018"`) in `src/`, and you are at the check.
- A crash in lowering: `--dump-hir` on a small file shows how far it got; ASan / UBSan presets (`cmake --preset asan`) find
  use-after-free in pointer-heavy passes.
- A miscompile: compare `--dump-mir` with `--emit-llvm`, then run the `.ll` with clang directly.
- Self-tests: `--toml-selftest`, `--bmi-selftest`, `--mir-selftest`.

---

## 13. Where to start reading

In this order; each step needs the ones before.

1. `src/Common/Common.ixx` — `Arena`, `SymbolID`, spans. Short, used everywhere.
2. `src/Lexer/Lexer.ixx` — `TokenKind` and `Token`: the vocabulary.
3. `src/AST/AST.ixx` — skim the node classes; come back to it constantly.
4. `src/Parser/Parser.cpp` — `parse_expression` and the Pratt loop; then `parse_path_expression`.
5. `src/main.cpp` — `run_build_mode`: the whole pipeline in one function.
6. `src/Driver/Check.cpp` — `check_module_group`: how Pass 0 and Pass 2 are wired per module.
7. `src/Sema/SymbolTable.ixx` — `ImportedModule` and the `find_*` functions.
8. `src/Sema/TypeChecker.ixx` — `StaticType`, `ResolvedCall`; then one feature end to end in `TypeCheckerExpr.cpp`
   (a call: `check_call`).
9. `src/HIR/HIRCore.ixx` — the HIR shapes; `--dump-hir` beside it.
10. `src/MIR/MIR.ixx` and `MIR/Build.cpp` — the CFG; `--dump-mir` beside it.
11. `src/Codegen/LLVM/LLVMCodeGen.cpp` — the emitter; `--emit-llvm` beside it.
12. Then by interest: `Module/ModuleGraph.cpp` (imports), `Macro/Macro.cpp` (macros), `Module/Resolve.cpp` (versions),
    `Sema/ConstEval.cpp` (compile-time code), `HIR/LowerGenerics.cpp` (monomorphization).

Keep a tiny `.fl` file open and run the dump of the stage you are reading after every change: the dumps are the fastest way to
build a picture of what a stage does.

---

## 14. Glossary

| Term | Meaning |
| :--- | :--- |
| **AST** | abstract syntax tree: the parsed program, one tree per file, arena-allocated, not changed afterwards |
| **arena** | an allocator that hands out memory from big blocks and frees it all at once |
| **basic block** | a straight run of statements ending in one jump; the unit of a control-flow graph |
| **BMI / `.flbmi`** | the cached, serialized parse tree of a file |
| **bound (generic)** | an interface a type parameter must implement (`T: Hash`) |
| **CFG** | control-flow graph: blocks and the jumps between them (MIR) |
| **constx** | a value or function evaluated by the compiler |
| **desugaring** | rewriting convenient syntax into simpler core forms (e.g. every loop into one shape) |
| **diagnostic** | an error, warning or note, with a code, span, notes and optional fix edits |
| **drop** | running a value's destructor; inserted by the HIR drop pass |
| **golden test** | a test whose expected output is a stored file |
| **HIR** | high-level IR: typed, resolved, desugared functions |
| **hygiene** | macro property: names in a template cannot accidentally capture or be captured by the caller's names |
| **instantiation** | (module) one set of module arguments, checked separately; (generic) one copy of generic code for concrete types |
| **interning** | keeping one copy of each string and referring to it by a small integer (`SymbolID`) |
| **lowering** | translating to a lower-level representation |
| **MIR** | mid-level IR: the control-flow graph with places, operands, rvalues |
| **monomorphization** | making a separate copy of generic code per set of concrete types |
| **Pass 0 / 1 / 2** | symbol table / module graph / type checker (numbered historically, run 1 → 0 → 2) |
| **phi** | in SSA, a value that depends on which block control came from |
| **place** | a memory location in MIR: a local plus projections (field, index, deref) |
| **Pratt parsing** | parsing binary operators by precedence in one loop |
| **privacy unit** | the files sharing one stem in one folder; the reach of an unmarked (private) declaration |
| **recursive descent** | a parser made of one function per grammar rule |
| **SSA** | static single assignment: every value assigned once; LLVM's form |
| **span** | the start and end position of a token or node |
| **speculation** | parsing ahead tentatively and rewinding if it does not fit |
| **synchronization** | skipping tokens after a syntax error to a point where parsing can resume |
| **topological order** | an order in which every module comes after the modules it imports |
| **view** | an `ImportedModule`: what one import makes visible from another module's table |
