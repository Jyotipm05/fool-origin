# Fool roadmap

What is still to build, what to improve, how to depend less on other languages without losing interop, and what it takes
for Fool to compile itself. Section 10 of [language.md](language.md) ("What does not exist yet") and the status table in the
README stay the source of truth for what works today; this file is the plan.

The redesign of modules, visibility and platform files (built) is recorded in
[design-modules-visibility.md](design-modules-visibility.md).

**Priorities:** **P1** blocks real programs or self-hosting, **P2** is needed for a usable language, **P3** can wait.

**Working notes**
- Build with `cmake --build build/release-LLVM --target foolc` and run the suite with `ctest` in that folder
  (`-R foolc_project --output-on-failure` for one group; failing case names are in `Testing/Temporary/LastTest.log`).
- Run `foolc` from the repository root, since `@std:` resolves against `--std-root` (default `stdlib`).
- Class members come first with the `m_` prefix.
- Keep the BMI format version at 0.1 until release (then minor for small changes, major for major ones).
- Source files mix CRLF and LF, so keep each file's line endings.

## Contents
1. [Status at a glance](#1-status-at-a-glance)
2. [Language](#2-language)
   - 2.1 [Names, modules, imports and aliases](#21-names-modules-imports-and-aliases)
   - 2.2 [Rulesets, interfaces and errors](#22-rulesets-interfaces-and-errors)
   - 2.3 [Types and generics](#23-types-and-generics)
   - 2.4 [Classes, constructors, copies and conversions (the type model)](#24-classes-constructors-copies-and-conversions-the-type-model)
   - 2.5 [Control flow and patterns](#25-control-flow-and-patterns)
   - 2.6 [Ownership](#26-ownership)
   - 2.7 [Code generation](#27-code-generation)
   - 2.8 [Packages](#28-packages)
3. [Compiler and tooling](#3-compiler-and-tooling)
4. [Depending less on other languages, keeping all interop](#4-depending-less-on-other-languages-keeping-all-interop)
5. [Self-hosting: writing `foolc` in Fool](#5-self-hosting-writing-foolc-in-fool)

---

## 1. Status at a glance

An index only: the details are in the sections it links to.

### Open P1 items
| Item | Section |
| :--- | :--- |
| A2. Header conformance (`class X: Base, I1, I2`) | [2.4 Phases](#phases) |
| A3. Remove `impl Type { }` (see the 2026-12-22 note in 2.4: `impl Type` now stays) | [2.4 Phases](#phases) |
| A4. Unnamed primary `ctor`, `Type(...)`, `super(...)` | [2.4 Phases](#phases) |
| A5. `@copy` / `@move`, `ctor ~copy`, the last-use decision | [2.4 Phases](#phases) |
| Iteration leftovers: `Iterable`, adaptors | [2.5](#25-control-flow-and-patterns) |
| Code generation for optionals everywhere, `$serialize`, reflection, `deserialize` | [2.7](#27-code-generation) |
| CI: a first green run; sanitizer presets: a first green run | [3](#correctness-and-safety) |
| Own program start-up; allocator in Fool | [4](#replace-the-defaults) |

### Done, by date
- **2026-12-20:** declarations identified by module and name; project modules carry their package; the package prefix.
- **2026-12-21:** `#prefix`, the uniqueness check, every module has a main `.fo`, the prelude (off by default), package entry
  files, `use` / `pub use` / `type`, forwarding functions, generic bodies checked against bounds, generics across modules,
  matching, `ResourceRef`.
- **2026-12-22:** rulesets with function signatures, interfaces in the header, the general `Error` type; `for` over integer
  ranges; list literals; `match` in written order, unreachable arms, `|` between variants, `@unreachable()`; `GrowingArena`;
  the bitwise complement `~`.
- **2026-12-23:** variadic generics; C's `...` on `@extern` in `.fex` files; field braces (`{ .a = 1 }`, `{ 1, 2 }`,
  `@implicit ctor ~fields;`); `ctor ~From<InitList<T>>` replacing `ctor list`; `@pinned`.
- **2026-12-24:** braces without a type wherever the place gives one (inner lists, arguments, assignments, `return`); maps built,
  assigned and updated from `KeyValue` lists; implicit conversions `ctor ~From<T>` (`String` from a `StringView`); writes through a
  `&const` view refused when lowered; a pointer reaches members only as `(*p).x`; a class's prefix `operator*` (`*it`, iterators with
  `advance()`). Decided, not built: `@copy(x)` / `@move(x)` replace the planned `copy` / `move` keywords.
- **2026-12-25:** `@std:time` (`Duration` in i64 nanoseconds, the monotonic `Instant`, `SystemTime`, `sleepThread`; QPC /
  `GetSystemTimePreciseAsFileTime` on Windows, `clock_gettime` / `nanosleep` on POSIX); literal suffixes declared by
  `post literal fn ms(n: i64) -> Duration` (`250ms`, `1.5s` through an `f64` form), with the time units in `@std:time`, and string
  prefixes by `pre literal fn re(text: StringView) -> T` (`re"[a-z]+"`); the checker
  now knows the class of `a + b` when a class operator makes it (`var d = a + b; (d * 2).method()`). Not yet: running a literal
  fn at compile time (constant evaluation has no class values), so `250ms` is an ordinary call that the optimizer folds.
- **2026-12-26:** the file system in `@std:io`: `Fs` (whole files, metadata, copy, rename, folders, `readDir`, `walk`),
  `File::openWith` with `OpenOptions`, `Path` / `PathBuf`, errors as `T!IoError`; Windows through the wide (W) API with UTF-8 paths.
- **2026-12-26:** `@std:core` for self-hosting: `Box<T>`, sorting (pattern-defeating quicksort, stable merge sort, binary search on
  `Vec` / `Span`, the rulesets `Ordered` / `Comparator`), `HashSet<T>`, the ordered map `TreeMap<K, V>` (AVL), `format` /
  `formatInto` with `{:spec}` placeholders (variadic generics, `Formattable` types), and the text helpers `find` / `split` / `trim` /
  `replace` / `join` (language.md, "Boxes, sets, ordered maps, sorting and formatting").

---

## 2. Language

### 2.1 Names, modules, imports and aliases

Agreed 2026-12-20; to be written into language.md and design-modules-visibility.md as each step is built.

#### Rules
**Modules and namespaces**
- A module is the default namespace; a `namespace` block is a named group inside a module (like Rust's inline `mod`), not a
  privacy boundary. `a::b::c` resolves the same way whether a segment is a module or a block.
- Closed namespaces: only the defining module (its `.fo`, `.fl`, platform files and parts) adds members; several blocks of
  one name in that module merge. Other modules import or alias a namespace but never add to it.

**Imports**
- A module adds no prefix of its own unless it declares one (`#prefix`, below): not even its module name. So a module of the
  importing file's own package brings its `pub` names in unqualified (`#import util;`, then `area()`; `util::area()` is no
  longer accepted, a breaking change to count when it is built).
- A module of another package (`@pack:`, `@std:`, a path dependency, another project of the workspace) is reached through the
  package's prefix: its name (`-` becomes `_`), or the `[package] prefix` its `fool.toml` sets. `#import @pack:shapes:geo;` gives
  `shapes::area()`; every module of that package sits under the same prefix, and namespaces continue the path
  (`shapes::inner::perimeter()`). The standard library is the exception: its names stay unqualified (a `std::` prefix is not
  planned for now). Breaking for the 12 `@pack:shapes:area` imports of the tests.
- `#prefix name;` (modules only: once, in a module's main file) puts the module's names under that prefix everywhere, its own
  package included: `#prefix geometry;` in `geo.fl` gives `geometry::area()` to the package's own files and
  `shapes::geometry::area()` to other packages. Modules without it keep the rules above; modules with the same `#prefix` share it
  (a prefix is closed per package: the uniqueness check below fixes its members when the package is built). The prefix is the
  module's only name in code: `geo::area` is not accepted.
- Dropping a prefix uses `use`: `pub use geometry::*;` (or `pub use geometry::area;`) in a facade re-exports the names without
  it (`shapes::area`, and `shapes::geometry::area` still works); `use geometry::*;` drops it in one file. `pub use` never warns;
  the warning stays on `pub #import * from`. Re-exported names count in the uniqueness check below.
- Within one package, two modules under the same prefix may not both export a top-level `pub` name (checked when the package is
  built), so a user never meets an ambiguous `shapes::area`.
- Who sets the package part, strongest first: `#import ... as p;` (one file), the user's `[dependencies] shapes = { version =
  "1", prefix = "sh" }` (the whole project, stable when the owner renames), the owner's `[package] prefix`, the package name.
  The package prefix is part of the package's public interface: changing it breaks importers that rely on it.
- A prelude, off by default (decided 2026-12-21): `stdlib/prelude.fo` is a curated facade of the everyday names. A file
  opts in with `#import * from @std:prelude;`; a project turns it on for all its files in `fool.toml`, and a flag turns it
  on for single files (`foolc --prelude file.fo`). Nothing appears in a file that neither the file nor its project asked for.
- `#import {a, b} from x;` brings exactly those names in unqualified; `#import {a} as {b} from x;` stays, for two imported
  names that collide.
- `#import * from x;` brings every `pub` name in unqualified. `pub #import * from x;` is allowed with a warning.
- `#import x as y;` gives that import the prefix `y`, for this file: it replaces the package prefix and the module's `#prefix`
  (two packages with one name or prefix), or gives one to a module that has none (names that collide with local ones).
- A name that two imports provide is an error only where it is used; the module's own declarations win over imported ones.
- Packages: the entry file is `main.fo` for an executable and `lib.fo` for a library (`fool.toml` can change it);
  `#import @pack:name;` imports the entry file, reached through the package prefix. Other files of a package are importable
  only if its `fool.toml` allows it.

**Aliases**
- `use a::b;`, `use a::b as c;` and `use a::*;` name a type, function, constant or namespace already in scope, in a file,
  namespace block or function body. They never load files. An alias is the same entity under another name.
- `pub use` re-exports; a facade is `pub namespace fs { pub use file::open; pub use path::join; }`.
- `type Grid = Vec<Vec<f64>>;` and `type Table<V> = Map<String, V>;` are transparent aliases of type expressions.

**Forwarding functions**
- `fn area_hw(h: i32, w: i32) -> i32 = area(w, h);`: the body is a single call whose arguments are the function's parameters
  (reordered or repeated), literals or `constx` constants. HIR lowering replaces each call with a call to the target, so
  there is no extra call even at `-O0`; a symbol is emitted only if its address is taken.
- Callers pass any expressions, each evaluated once, in the order written.
- Allowed in a `.fo` file and stored in the BMI, so it works across modules.
- With a variadic target, the alias either fixes the pack (a plain function) or ends with its own pack and passes `rest...`
  whole as the last argument.

#### Done
- **Prerequisite: identity includes the module.** A declaration's identity, and its mangled name, include its package, module
  path and namespace path. Functions already did (`@"shapes:geo.area"`, `@"a:geo.area"`); fixed 2026-12-20:
  - Classes, structs and enums are identified by module and name. Each `Path` type is resolved once, in the module that writes
    it (`SymbolTablePass0::resolve_type_paths`, stored in `TypeNode::m_decl_module`); `StaticType` and `hir::Type` carry the
    module, and field, method and layout lookups use it (`tests/programs/same_named_types`, `tests/project/pkg_same_type_bad`).
  - The project's own modules carry its package (`same_app:shapes:geo`), so they no longer merge with a dependency's module of
    the same path (`tests/project/pkg_same_module`).
- **2026-12-20: the package prefix.** Names of another package's modules are reached only as `prefix::name` (functions,
  globals, types, struct literals); the prefix is the import's `as p`, the dependency's `prefix` in the importer's `fool.toml`,
  the package's `[package] prefix`, else its name (`ModuleGraphPass1::import_prefix`, `ImportedModule::m_qualified_only`).
  `#import * from x;` and `#import x as y;` are parsed and stored in the BMI. `tests/project/pkg_prefix`, `pkg_prefix_bad`.
  The standard library stays unqualified (no `std::` prefix: not planned for now). Namespaces of another package continue the
  prefix (`gk::edge::deep::twice`, tested in `pkg_prefix`).
- **2026-12-21: `#prefix name;`** (main `.fo` only; `tests/project/prefix_not_fo`), shared prefixes, `pkg::prefix::name`, and
  no module-name qualifier outside std (`util::area()` is rejected). An unresolved `prefix::f()` call is an error. Importers
  with template arguments now see their instantiation's table (`foolc --project`).
- **2026-12-21: the uniqueness check** (`check_prefix_uniqueness`, `tests/project/prefix_clash`), run by `foolc --project`.
- **Decided 2026-12-21: every module has a main `.fo`** (declarations, and bodies too); `.fl` and platform files are optional
  extensions and `.fex` is for interop. The 402 `.fl`-only modules of the tests and `stdlib/math/math_simd` were renamed to
  `.fo`; an `impl` block with bodies is accepted in a `.fo`. Enforced: a `.fl`, `.fex`, platform file or part without its
  module's `.fo` is an error (`tests/project/no_main_fo`); stdlib's interop modules got a `.fo` each.
- **2026-12-21: the prelude:** `stdlib/prelude.fo`, `[package] prelude`, `--prelude` (`tests/project/prelude_on`,
  `prelude_off`, `tests/prelude/flag.fo`). The facade uses `pub #import {...} from` until `pub use` exists.
- **2026-12-21: package entry files:** `lib.fo` / `[package] lib_file` for `#import @pack:name;`, `main.fo` /
  `[package] main_file` for `foolc --build <project folder>` (`tests/project/pkg_entry`, `pkg_entry_bad`); the other files are
  closed to dependents unless `[package] export` lists them (`"geo/ring"`) or their folder (`"geo/*"`); every test package now
  exports what its dependents import.
- **2026-12-21: `use`:** `use a::b;`, `use a::b as c;`, `use a::*;` and `pub use` at the top level of a file, for names of an
  import (`tests/project/use_forms`, `use_bad`); `pub use` names count in the uniqueness check.
- **2026-12-21: `type`:** top-level `type` and `pub type`, expanded in `resolve_type_paths` (`tests/project/type_alias`,
  `type_alias_bad`).
- **2026-12-21: forwarding functions:** parsed and checked (`tests/programs/forwarding`, `tests/negative/forwarding_errors.fo`),
  stored in the BMI; the function keeps its one-call body and is emitted `alwaysinline`, so callers in its module call the
  target at -O0.

#### Not yet
- Identity still by name: instances of generics (`Box<i32>` of two modules), interfaces and rulesets,
  `SymbolBinding::m_type_name` in the borrow and constructor checkers, and qualified paths (`a::Point` resolves by its last
  segment).
- Package prefix: the package-name prefix of a name with `-` (`geo_kit`) stays the default, though such a package cannot be
  named in an import path yet.
- Uniqueness check: re-exported names (`pub #import`, later `pub use`) do not count; std is exempt; `--build` and single files
  skip it.
- `use` in a namespace block or a function body, `use` of the module's own namespaces, scoping `use` to one file (it applies
  to the module, like `#import`), and switching `stdlib/prelude.fo` to `pub use`.
- `type`: an alias in an expression path (`Grid::create()`, `Grid { ... }`), in a namespace block, and a generic parameter
  that shadows an alias's name.
- Forwarding functions: inlining into callers in other modules (it needs the body in the importer, like a generic instance),
  and emitting the symbol only when its address is taken.
- Unqualified imported names: 115 plain `#import x;` lines in the stdlib (30 of them `pub` re-exports), 171 in tests
  (134 files), 7 in examples; `#import @std:core;` alone appears 63 times. They keep working through the prelude; and a
  facade such as `stdlib/core.fo` re-exports with `*`, so the warning on `pub #import * from` must not fire for it: facades
  re-export with `pub use x::*;`, which never warns.

#### Later
- Language editions. A version in `fool.toml` pins the language rules and the prelude's contents, so an addition or a removal
  reaches a project only when it moves to a new edition.
- `@inline` / `@noinline`, which across modules needs function bodies in the BMI.
- Not planned: method aliases.

---

### 2.2 Rulesets, interfaces and errors

Agreed 2026-12-22, **done** the same day (docs/language.md, "Interfaces, rulesets and blueprints" and "Errors";
`tests/run/ruleset_functions`, `tests/run/error_type`, `tests/negative/ruleset_condition_errors`,
`tests/negative/impl_ruleset_errors`).

1. **Rulesets take function signatures**: `fn len(this &const self) -> usize;` is met by a member function with the same receiver,
   parameters and result. A signature is about the first type parameter; `fn T::name(...)` names another one.
2. **Built-in rulesets**: `IsSame`, `IsInteger`, `IsFloat`, `IsChar`, `IsBool`, `IsPointer`, and `Implements<T, Interface>`.
3. **Interfaces are listed in the header**, like a base class: `class Dog: Animal, Equatable`. At most one is a class. `Self` in an
   interface is the type that lists it; `<...>` holds only the arguments of a generic interface.
4. **Errors**: a general `Error` type, `T!` for `Result<T, Error>`, and `void!` / `void!E`. The first version of `Error` keeps text only
   (the type's name and its message); the original value comes later (`error.as<ParseError>()`). When the error types differ, `try`
   takes the first that fits: `Error` is what the function returns: convert; one variant holds only that error type: wrap it; one
   variant holds only an `Error`: convert and wrap it there; otherwise a compile error.
5. **`requires` is the only keyword for conditions** (`where` goes).
6. **`impl Interface for Type` goes.** `Allocator`, `Default`, `Hashable` and `Hasher` become rulesets; the scalars are hashed by one generic
   function (`hashInto`, with `@if IsScalar<T>`). `impl Type { ... }` stays for method bodies, for a class or struct, in its own module.

**Later:** `error.as<T>()`, dispatch through `&Interface`, member functions for scalars and pointers. `view.toString()` went with
`impl`: `String::fromView(view)` is the way.

---

### 2.3 Types and generics

#### Done
- Structural rulesets (`ruleset`, `requires`, `field`, combinations), bounds and `requires` on functions, methods and fields,
  `@if Ruleset<T>`; computed types (`@type_of`, `@ref_type_of`, `@declval`, type functions). Today's nominal `ruleset` became
  `interface`.
- Single inheritance (`class Dog: Animal`, static dispatch, `&Dog` converts to `&Animal`, `@slice<Base>(x)` for bases without a
  destructor). What is left (dispatch, constructors, copies and conversions) is planned in section 2.4.
- **2026-12-21: generic bodies are checked once against their bounds**: a method, field or `T::f()` used through a type
  parameter must come from its own bound, the `requires` clause (also of the declaration in the class) or an enclosing
  `@if Ruleset<T>` (`TypeCheckerBounds.cpp`, `tests/negative/generic_bounds.fo`). Found in the stdlib: the containers'
  `create()` / `withCapacity()` called `A::default()` with only `A: Allocator`; they are now `requires Default<A>` (a `ctor`
  takes `where`). Not yet: operators on such values, and a call that passes a `T` to another generic whose bound `T`'s
  bounds do not imply (both still found when instantiated).
- **2026-12-21: generics across modules.** Functions, classes and enums of another module already instantiated; what was
  missing were expression paths through a package prefix: `kit::Stack<i32>::of(..)`, `kit::Stack<i32> { .. }`,
  `kit::twice<i64>(..)`, `kit::Opt<i32>::Some(..)`, and also the non-generic `kit::Plain::zero()` and `kit::Color::Red`.
  The parser takes type arguments after any segment, and the symbol table removes the prefix and keeps the type's module
  (`tests/programs/generics_packages`, two packages with a `Stack<T>` each; `tests/project/generics_prefix_bad`).
  Not yet: generic methods with their own type parameters defined outside the class (`fn Stack<T>::map<U>(..)`).
- **2026-12-23: variadic generics** (`docs/language.md` "Variadic generics"): `<Ts...>` / `<Ts: Bound...>`, a pack parameter
  `args: Ts...` last, `@for (x in args)`, `@len(args)`, `args...` passed on, `requires Cond<Ts>...`; one instance per list of
  argument types, a pack holds at most 64 values (tests `tests/run/variadic_generics.fo`, `tests/programs/variadic_packages`,
  `tests/negative/variadic_generics_errors.fo`, `tests/hir/variadic_errors.fo`). C's `...` on `@extern` in `.fex` files came
  with it (section 2.7).

#### Open
- **P2** Constant generic arguments (`Array<T, N: usize>`).
- **P2** Types inside namespaces.
- **P2** Interface default methods, and the runtime test behind `@dynamic_cast` (all part of phase B1 in section 2.4).
- **P2** Rest of rulesets: associated types (`type C::Item;`), `nothrow`, `@size_of` in constant conditions, choosing an
  overload by the more specific condition, type aliases (`type Name<T> = ...;`).
- **P2** A method call on the result of an index operator (`map[key].method()`, `v[i].method()`) is not bound by the checker; bind
  it to the element type, or call through a pointer from `find`.
- **P1, after async** (decided 2026-12-25): overloading by argument type, for free functions and methods (operators included).
  A call picks the overload whose parameters match exactly, after a literal takes its context type and a value binds to a `&` /
  `&const` parameter; implicit conversions (`~From`, widening) do not count; none or several matching is an error listing the
  candidates; an unannotated literal prefers its default type (`abs(3)` -> `abs(i32)`). Not overloadable: `@extern` functions
  and constructors (they keep distinct names). A function used as a value needs its expected type to pick one. Policy: the
  stdlib's public API stays free of overloads (one name, one meaning); overloads may appear only in its implementation.
- **P2** Declaring unary operators (`-x`, `!x`; the prefix `*x` is done, 2026-12-24).

#### Later
- Same-type variadics (`values: T...` received as a `Span<T>`); until then a `Span<T>` or an `InitList<T>`.
- A Tuple type (like C++ `std::tuple`), and storing a pack in a field or a tuple.

---

### 2.4 Classes, constructors, copies and conversions (the type model)

This section replaces the old P2 item "virtual dispatch through interface views, `from_base` / `into_base`" and the P2 item
"bounds on `impl Interface for Box<T>`".

The type model this section aims at (accepted direction). Breaking syntax lands **before the self-hosting port starts (before
M2)**, because every line of Fool written in the meantime would have to migrate; the run-time features (dispatch, vtables) can
follow later, since the self-hosted compiler is built on enums and `match`, not on class hierarchies.

> 2026-12-22: `impl Interface for Type`, retroactive conformance, the orphan rule and `From` below are **superseded** by
> "Rulesets, interfaces and errors" (section 2.2): interfaces are listed in the header, their functions are ordinary methods, and
> `impl Type { ... }` stays.

#### Types and conformance
- **`struct`** is plain data (public fields, no vtable); **`class`** is encapsulated (private fields), may have one base class.
- **Conformance is nominal and declared.** The header lists it: `class Dog: Animal, Drawable, Serializable` (at most one base class,
  written first; checked by Sema, not the parser) and `struct Vec2: Equatable<Vec2>`.
- *(superseded 2026-12-22, see the note above)* **Interface bodies live in `impl Interface for Type { ... }` blocks** (owned or
  not; "Uniform" variant). Inside the block a method name is unambiguous, so two interfaces declaring `write` need no qualified
  definitions and no `override`.
- *(superseded 2026-12-22, see the note above)* **Retroactive conformance** (a type you do not declare, such as `i32`) uses the
  same `impl I for T`, restricted by the **orphan rule**: the `impl` must be in the package that declares the interface or the
  type (the standard library counts as one package, and owns the scalar types). A conformance is part of a module's interface: it
  is declared in the `.fo` as `impl I for T;`, with the block in the `.fl`. Each `(I, T)` pair has one `impl` per program.
- *(superseded 2026-12-22, see the note above)* **`impl Type { ... }` blocks are removed**; methods are defined as
  `fn Type::method(...)`. `impl` survives only as `impl I for T`.

#### Dispatch
- **Static by default.** `virtual` on a base method opts into run-time dispatch; `override` is required on a derived method that
  overrides a `virtual` one and implies it stays virtual (`final` stops it). Hiding a non-virtual base method needs `shadow`.
  `virtual` may only be introduced where the vptr can sit at offset 0 (the root of the hierarchy), so `&Dog` → `&Animal` stays
  free. A class with a `virtual` method gets a virtual `dtor` automatically.
- **Interfaces at run time are fat pointers** `{ data, vtable }`; a struct or class carries no vtable for them. The vtable of a
  class with `virtual` methods calls through the class's vptr, so `&Updatable` made from a `&Entity` that is a `Player` reaches
  `Player::update`.
- **`this &auto self` keeps meaning const-deduction only** (compiled once). Deducing the derived type (CRTP) would make methods
  generic; if wanted, it gets its own opt-in spelling (`this &Self self`).
- **Slicing** stays explicit: `@slice<Base>(x)`, which resets the vptr once `virtual` exists and uses the base's copy.

#### Constructors and special functions
- **Constructors:** one unnamed primary `ctor(this &out self, ...)` called `Type(...)`, plus named ones (`Type::guest()`); no
  overloading of constructors (defaults and named arguments instead). The base is built with `super(...)` / `super::name(...)`
  before `self` is used (replacing `self.super = Base::make(...)`).
- **Special functions are written with `~`** (decided 2026-12-23): `ctor ~copy`, `ctor ~From<T>`, `ctor ~fields`, `fn ~move`,
  `fn ~assign`. Plain names (`copy`, `move`, `from`) stay free for ordinary methods (`obj.Move()`), and an unknown `~name` is an
  error, which catches misspellings.
- **Field braces** (done 2026-12-23, `tests/run/field_init`): `{ .a = 1 }` names fields (replacing `{ a: 1 }`), `{ 1, "hi" }` fills
  them in order where every field is visible; a type with constructors allows braces only in its own code or with
  `@implicit ctor ~fields;` (its visibility decides where), and a list constructor always wins over the fields in order.

#### Copies and moves
- **Moves are always bitwise** (containers keep using `@ptr_read` / `@ptr_write` and `realloc`).
- **`@pinned`** marks a type that must not move (self-referential). **Done 2026-12-23**: its constructors build in place through
  a hidden destination, it is never read by value from a place, taken or returned by value, or used as a type argument
  (`tests/run/pinned`).
- **`@no_copy`** marks a type without a destructor as move-only (it is moved like a type that needs dropping, and dropping it runs
  nothing). **Done 2026-12-25** (`tests/run/no_copy`).
- **Moved-from variables:** a moved-from variable is marked moved and refused until it is assigned again; that assignment
  **constructs** it (copy or move into dead storage), never runs `~assign`, so no old resource is reused or freed twice.
- **Copyable types:** a type with a `dtor` is not copyable unless it declares `ctor ~copy(this &out self, other: &const T)`.
  **Copies are explicit unless the type marks its copy `@implicit`**: code that may be expensive runs silently only where the
  type's author says it is cheap.
  - Plain data (no `dtor`, no droppable field) copies bitwise and implicitly, as today.
  - **Copies and moves are written as intrinsics, `@copy(a)` and `@move(a)`** (decided 2026-12-24, replacing the planned `copy a` /
    `move a` keywords): `@` is the compiler's own marker, so `copy` and `move` stay free as names of variables, functions and methods.
  - A type with `ctor ~copy` is copied with `@copy(a)`; moved with `@move(a)`. `var b = a;` on it is an error naming both.
  - A type with `@implicit ctor ~copy` (a reference-counted handle, a small fixed buffer) copies on `var b = a;`; `@move(a)` still moves.
  - Assigning to a live value, `h = @copy(b)`, runs the type's `~assign` (or drops `h` and copies `b` into it).
  - Temporaries and `return x` of a local move without a keyword. The same rules cover arguments, struct-literal fields and `v.push(x)`.
- **No automatic move on a variable's last use** (decided 2026-12-24, unlike Swift and Mojo): values whose effects are tied to a
  scope (lock guards, file handles, GPU and arena allocations) must live until the end of their scope, so a move is always written
  (`@move(x)`).
- **Later, optional:** `fn ~move(this &out self)` resets a source that stays alive after a bitwise move (a field of a live
  object, an element, `move *r`), so such moves become allowed; without it they stay an error. Moved-from locals never call it.

#### Assignment
- **Later:** `fn ~assign(this &self, other: &const Self)` replaces the value of a live object and may reuse its storage
  (C++'s `operator=`, where `ctor ~copy` is its copy constructor). Without it, `a = copy b` drops `a` and copies `b` into it.

#### Conversions
- **`ctor ~From<T>(this &out self, x: T)`** implements `From<T>` (so `try` gets several `From`s per type). Conversions are
  **implicit** (decided 2026-12-23): `From` is for intuitive conversions, and a type's author limits them by which `~From`s they
  declare. At most one user conversion per expression, and several matching candidates are an ambiguity error, never ranked.
  **Done 2026-12-24** (`docs/language.md` "Conversions", `tests/run/map_literal`, `tests/negative/conversion_errors.fo`): each source
  type is its own constructor `~From<T>`, run where a value of the type is needed; `String` has `~From<StringView>`. Done 2026-12-24: `try` converts its error
  through the target class's `~From<E>` (`tests/run/try_from`); `static fn from(error)` is retired (agreed 2026-12-24).
- `ctor ~From<InitList<T>>` is the list constructor (replacing `ctor list`, **done 2026-12-23**).
- **User-defined `as`** (planned 2026-12-22, not needed yet): a class or struct says what `x as T` does for it, like C++'s
  `operator T()`, but it only runs when `as` is written, never implicitly. `as` on the built-in types keeps its meaning. To decide:
  the syntax (for example `fn operator as(this &const self) -> T;`, one per target type), whether the target type may define it
  instead (`ctor from`) and which one `x as T` uses when both exist, and whether such a conversion may fail (`T!E`).

#### Phases
| Phase | Priority | Contents |
| :--- | :--- | :--- |
| **A1. Conformance coherence** | P1 | **Done:** `impl I for T;` declarations in `.fo` files (each needs its block in the module), one `impl` per `(I, T)` pair in a module, the orphan rule across packages. Left: cross-module duplicate detection at link time, and requiring the `.fo` declaration whenever the unit has a `.fo`. |
| **A2. Header conformance** | P1 | `class X: Base, I1, I2` and `struct S: I`; Sema checks that the base comes first and that every listed interface has an `impl`, and that an `impl I for T` of a type declared in the same package is listed in its header. |
| **A3. Remove `impl Type { }`** | P1 | A `foolc --migrate` rewrite to `fn Type::m`, one release with a deprecation warning, then an error. 94 blocks in 51 files of `stdlib/`, `tests/` and `examples/`. Update the editor grammars. |
| **A4. Constructors** | P1 | Unnamed primary `ctor` and `Type(...)`, `super(...)`; migrate the `self.super = ...` uses. |
| **A5. `@copy` / `@move`** | P1 | The intrinsics `@copy(x)` / `@move(x)`, the "owning values copy or move explicitly unless `@implicit ctor ~copy`" rule, `ctor ~copy` (and `= default` / `= delete`); no automatic move on last use (decided 2026-12-24). Touches `CtorChecker.cpp`, the move tracking in Pass 2, `HIR/Drops.cpp`. |
| **A6. `override` / `shadow` / `virtual` as checks** | P1 | **Done:** parsed and checked only (`check_dispatch_modifiers` in `TypeChecker.cpp`; tests `dispatch_modifiers.fl` in `tests/positive` and `tests/negative`), plus `final`; stored in the BMI's async flag byte. |
| **B1. Interface dispatch** | P2 | Fat pointers and vtables in HIR, MIR and LLVM; `&I` / `*I` views; the run-time test behind `@dynamic_cast`; interface default methods; conditional conformance `impl<T> I for Box<T> where I<T>`. |
| **B2. Virtual dispatch** | P2 | vptr layout, virtual `dtor`, `@slice` resetting the vptr; then `Box<Base>` owning a derived value. |
| **C. Conversions** | P2 | **Done 2026-12-24:** `ctor ~From<T>`, implicit, one hop, ambiguity checks; `try` converts errors through `~From`. Left: overloading by argument type (moved up from P3), `@implicit`, user-defined `as`. |

---

### 2.5 Control flow and patterns

#### Iteration (P1)
- Done: `for (x in v)` for `Vec` and `Span` (four forms; `iter()` is the one required walk, mutable or read-only; `constIter()`
  is the extra read-only walk beside a mutable `iter()`).
- Done: `HashMap` too (`for (&const e in map)`, `e.key()`, `e.value()`).
- Done 2026-12-24: C++-style iterators: a class's prefix `fn operator*(this &self) -> &E` makes `*it` the current element (`*it = x`,
  `(*it).key()`), and `Iter`, `ConstIter`, `MapIter` and `ConstMapIter` have it plus `advance()` (`tests/run/iterator_deref`,
  `tests/negative/iterator_deref_errors.fo`, `tests/hir/iterator_deref_const`).
- Done 2026-12-24: C++-style positions: `begin`/`end`, `cbegin`/`cend`, `rbegin`/`rend`, `crbegin`/`crend` on `Vec` and `Span`
  (new `RevIter` / `ConstRevIter`), `begin`/`end`, `cbegin`/`cend` on `HashMap`; iterators have `++` / `--` and `==` / `!=`
  (`tests/run/iterator_positions`).
- Done 2026-12-24: iterator arithmetic on `Vec` / `Span` iterators: `it + n`, `it - n`, `+=`, `-=`, `it[n]`, `<` `<=` `>` `>=`,
  and `a.to(&b)`, a signed `isize` distance whose sign gives the direction. A `const` iterator writes through `*` / `[]` like a
  `const` pointer (`tests/run/iterator_arithmetic`, `tests/negative/iterator_readonly.fo`).
- Done 2026-12-24: `mut` fields (C++'s `mutable`): changeable through a const object, for locks, counters and caches
  (`tests/run/mut_field`, `tests/negative/mut_field_errors.fo`, `tests/negative/mut_syntax.fo`). Also fixed: a `this &self` method
  on a field reached through a `&const` / `*const` view (`self.items.push(x)` in a `this &const self` method, `(*v).push(x)`) was
  not refused (`tests/negative/const_view_receiver.fo`).
- Done 2026-12-24: const pairs (C++'s `begin()` / `begin() const`): one method name declared with `this &self` and with
  `this &const self`, picked by the object's constness; the stdlib's `begin`/`end`/`rbegin`/`rend` use them
  (`tests/run/const_pair`, `tests/negative/const_pair_errors.fo`, `tests/negative/const_pair_syntax.fo`).
- Done 2026-12-22: integer ranges, `for (i in a..b)` / `a..=b` (`tests/run/for_range`).
- Done 2026-12-22, renamed 2026-12-23: lists, `Vec<i32> { 1, 2 }` through `ctor ~From<InitList<T>>(items: InitList<T>)`
  (`tests/run/list_literal`).
- Done 2026-12-24: maps from a list of pairs, `var ages: HashMap<String, i32> = { { "ann", 31 }, { .key = "bob", .value = 27 } };`
  through `KeyValue<K, V>` and `HashMap`'s `ctor ~From<InitList<KeyValue<K, V>>>`; `ages = { ... }` builds a new map; `ages.update({ ... })`
  adds or replaces entries. Keys stay read-only through `MapEntry::key()` (`&const K`; a write through any `&const` view is refused
  when lowered, `tests/build_fail/map_key_readonly.fo`). Braces without a type take the type of their place: inner lists, arguments
  (an `InitList<T>` parameter takes the braces as the list), assignments and `return` (`tests/run/map_literal`, `tests/hir/brace_errors`).
- Dropped 2026-12-24 (not needed): an entry shorthand `{ "ann" => 31 }` for `{ { "ann", 31 } }`. Later: in-place refilling (`fn ~assign(this &self, items: InitList<T>)`) waits for `~assign`.
- Left: a ruleset (`Iterable`) naming the protocol, adaptors (`map`, `filter`, `enumerate`).

#### Matching (P1, done)
- Done 2026-12-21: integers, characters, booleans, strings, ranges, `|`, guards and nested patterns work, also on enums whose
  payloads need a drop (each arm is tested in place, then the matching arm takes the payload; test
  `tests/run/match_guard_drops.fo`). Exhaustiveness looks inside patterns and names the first missing value
  (`tests/negative/nested_pattern_errors.fo`). A match value (and `try`) may be in an `if` / `while` condition and on the right
  of `&&` / `||` (`tests/run/match_conditions.fo`).
- Done 2026-12-22: `match` and `try` run in written order, arms that can never run are errors, `|` joins variants
  (`Mode::Read | Mode::Write`), and `@unreachable()` (`tests/run/match_order`, `tests/run/match_variants`,
  `tests/negative/match_unreachable`).
- **P2** Later for matching: full number ranges as complete coverage (`0..=127` and `128..=255` of a `u8`), nested patterns and
  guards on a borrowed enum (`&const Shape`), payload names in `|` patterns when every variant has them with one type.

#### Error handling
- Done: `T!E`, `Result`, `try expr` with `From` conversion.
- Done 2026-12-24: `try` converts the error through the target's `ctor ~From<E>`, so a class takes several errors (`tests/run/try_from`); the old
  `static fn from(error)` conversion is retired (agreed 2026-12-24: one way, no magic name).
- **P2** Left: `try { } catch (e: E) { }` blocks, `void!E`, a panic that can be caught at a task boundary, fallible allocation
  (`try v.push(x)`).

#### Other open items
- **P2** Enums with an underlying type other than an integer: `enum Name: StringView { Get = "GET", ... }`, `char`, `bool`.
  Integers work already (`enum Mode: u8 { Read = 2 }`). To decide: how a value turns back into a variant (`Mode::from(n)`
  giving an optional).
- Done 2026-12-24: `++` / `--`, prefix (the new value) and postfix (the old value), on integers, floats and classes with
  `operator++` / `operator--` (`tests/run/increment`, `tests/negative/step_errors.fo`).
- **P2** Init statements, scoped to the statement: `if (var n = parse(text); n > 0) { ... }`, `match (var t = next(); t.kind)
  { ... }`, `for (var items = load(); x in items) { ... }`. The variable is visible in the condition and every branch and ends
  with the statement. Decide `while (init; cond)`: the init runs once (like `for`), or before each check (then it is a
  `for (;;)` with a re-evaluated binding); Go leaves it out.
- **P2** Labeled `break` / `continue` for nested loops: `outer: for (...) { for (...) { break outer; } }`; an unknown label or one
  that names a non-loop is an error.

---

### 2.6 Ownership
- **Done:** droppable values in optionals (`Token?`, test `tests/run/optional_drops.fl`) and enum payloads (`String!E`,
  `Vec<T>!E`), including a `match` that is a value, and guards and nested patterns on such enums (done 2026-12-21).
- **P2** Partial moves out of fields; borrowed temporaries (`make().peek()`); move captures in lambdas.
- **P2** Moves in loop conditions and in `&&` / `||` operands.
- **P2** Borrow checking across functions; today it is intra-procedural and opt-in (`--check-borrow`). Decide when it becomes on
  by default.
- Copies, moves and `@pinned`: section 2.4.

---

### 2.7 Code generation
- **Done:** computed (non-literal) global initializers: each module's `__init_globals` (HIR `lower_global_initializers`) runs
  before `main` through `@llvm.global_ctors`, with a priority from the build order so imported modules come first (tests
  `tests/run/global_initializers.fl`, `tests/programs/globals`). Left: folding them at compile time where `ConstEval` can.
- **Done 2026-12-23:** variadic `@extern` in `.fex` files (`fn c_fcntl(fd: i32, cmd: i32, ...) -> i32;`), declared and called
  as variadic in LLVM so each ABI passes the extra arguments its own way; extra arguments limited to integers, floats, pointers
  and bools, with C's promotions (`tests/programs/extern_variadic`).
- **P1** Code generation for optionals in every position, `$serialize`, reflection intrinsics, and `deserialize`.
- **P1, before async** (decided 2026-12-25; **core built 2026-12-25**: types, values, `t.0`, `(x,)`, the reordered layout and
  `@c(...)`, drops, generics, BMI, structured binding; left from this entry: comparison and hashing, spreading, `@len` / `@for` over
  a tuple, the empty tuple, the C ABI classification): tuples and structured binding. `(A, B)` types and values, `t.0`, `(x,)`, `()` the empty
  tuple; structural identity (the same element types are the same type in every module). Layout: reordered by a fixed rule (a
  stable sort by alignment, largest first), so it is optimal and still the same across separately built modules; `@c(A, B)` is the
  C-order tuple, for memory C reads through a pointer, an array or a field (a plain tuple behind a pointer to `@extern` is an
  error naming `@c`); by-value tuples in `@extern` signatures are converted to C order at the call. Binding: tuples by position
  (`var (q, r) = divmod(17, 5);`, `_` skips), structs by field name (`var { x, y } = p;`, `{ width: w }` renames, `..` for the
  rest); `const (...)` for read-only. Comparison and hashing element by element; spreading `f(t...)`, `(a..., b...)`, `@len(t)`,
  `@for (x in t...)`. With it: C ABI classification of aggregates passed by value to `@extern` (registers, `sret` / `byval`),
  which structs also lack today. After async: `(a, b) = f();` (and swap), reference elements, `t.get<T>()`, zero-size elements.
- **P2** (decided 2026-12-25) `@layout(optimal)` on a struct or class: reorder its fields by the tuple rule (a class's base stays
  first). Structs and classes keep written order by default, so C sees exactly what is written.
- **P1, due by 2026-12-31** (agreed 2026-12-24, after `++` / `--` and iterators): async, planned in `docs/design-async.md`.
  **Started 2026-12-25:** the core (`Future<T>`, `Poll<T>`, `Context`, `Waker`), the checker (future types, `await` placement and
  typing, an unused future is an error), the state machine (locals in the frame, a state dispatch, `Poll::Ready` on return, frames
  nested inline), `blockOn`, and inferring `T` from a bound `F: Future<T>` (`tests/run/async_basics`, `tests/negative/async_errors`).
  **Then (same day):** cancellation (dropping a frame drops what it holds in its state: `<fn>#drop`), the local runtime (`join`,
  `sleep` with timers kept by `blockOn`, `spawnLocal` and `JoinHandle`, cancelling unfinished tasks), async fns of other modules
  compiled as private copies in each caller's module (instead of frame layouts in the BMI), a generic class's static function as
  a value (`Holder<T>::run`), and the spawn-borrow check with `--check-level`, `--unchecked`, `--show-unchecked` and `[checks]`
  (`tests/run/async_cancel`, `tests/run/async_runtime`, `tests/negative/spawn_borrow`). `scope` followed (children polled by
  the scope; an unawaited `scope(...)` is an error; `tests/run/async_scope`, `tests/negative/scope_errors`). Then smaller frames
  (only values live across a suspension, or whose address may be used after one, are kept: `sleep` 15 fields to 3) and one
  `switch` on the state to start each poll. Then per-task wakers (a task waiting on a long timer is polled twice, not every round;
  `tests/run/async_wakers`). Then async methods (they already lowered; the spawn-borrow check now covers a borrowed receiver),
  `race` / `Either`, `timeout`, `yieldNow`, `JoinHandle::abort`, and tasks keeping their order from round to round
  (`tests/run/async_more`). Async lambdas wait for unique closure types or boxed futures. Then the IOCP reactor in `blockOn`
  and `AsyncFile` (overlapped reads and writes, cancelled in flight by dropping; `pread` / `pwrite` on POSIX for now;
  `tests/run/async_io`), and a match that binds no payload looks at a field, a dereference or a global in place instead of
  moving it. Then an optimization pass: the OVERLAPPED inside the operation's state, operations finished at once skip the port,
  completions taken 64 at a time, a queue of woken tasks (a round no longer walks every task: 6x faster with 2 000 waiting),
  timers sorted by deadline, the clock frequency read once, `Vec::resize`, an async fn giving nothing spawnable (`T = ()`,
  `tests/run/async_spawn_void`), and in the compiler an index of files by unit and folder listings read once (resolving
  imports took half the time). Then C function pointer types (`@extern("C") fn(...)`: a named function's own address, called
  without an environment; `tests/run/c_function_pointer`, `tests/negative/c_function_pointer`), atomics compiled to LLVM's atomic
  instructions (generic `@extern("llvm")` intrinsics; `tests/run/atomics`), `@std:sync:thread` and a working futex mutex
  (`tests/run/threads`), `spawnBlocking(input, work)` with the `sendable` check (`tests/run/async_blocking`,
  `tests/negative/spawn_blocking`), the Linux reactor (epoll, file I/O through an io_uring, submissions sent once per wait) and
  the kqueue one, each with a wake-up for finished jobs, and `await join(...)` destructured into typed names
  (`tests/run/async_join_bindings`). Linux is tested under WSL; macOS is checked in CI. Then the thread pool (`spawn`,
  `PoolRuntime`, one reentrant runtime lock, recycled task headers, futex-parked workers; `tests/run/async_pool`), a pool of
  parked threads for `spawnBlocking`, and TCP sockets (`async:net`, IOCP overlapped calls on Windows, edge-triggered readiness
  on epoll and kqueue; `tests/run/async_net`), `AsyncMutex` and bounded channels (`tests/run/async_lock`,
  `tests/run/async_channel`, `tests/run/async_sync_pool`), and the Sendable check for `spawn` with `@unsafe_sendable`
  (`tests/negative/spawn_sendable`). The lowering now unwraps a narrowed optional in a call through a function pointer, in
  arithmetic or ordering, and in a cast. Task headers count their references, so a waker another thread wakes late never
  reaches freed memory; without a pool, wakes from other threads are queued and end the runtime's wait
  (`tests/run/async_remote_wake`). The blocking `Channel<T>` of `@std:sync` works (it was a stub; `tests/run/sync_channel`).
  The sendable check now looks into generic arguments (`Vec<*u8>`, `Holder<*u8>`) and untyped locals, and narrowing ends for a
  variable that escaped (address taken, captured) at the next call, await or write through a pointer, unless it is declared
  `@unsafe_narrowed` (`tests/negative/spawn_sendable`, `tests/negative/narrowing_escape`).
  UTF-8 on Windows: the stdlib calls only the UTF-16 (W) functions, converting from and to UTF-8 (the async file open and the
  io:sys:ffi declarations still used the ANSI forms), and foolc embeds a manifest that makes UTF-8 its process code page, so it
  builds projects in folders with non-ASCII names (`tests/run/fs_utf8`). `s == null` / `s != null` on an optional of a class with
  its own `==` / `!=` (`String?`) compares with null instead of calling the class's operator. A narrowed optional is used in
  place: `opt.method()`, `opt.field = x` and `&opt` reach the optional's value instead of a copy (a MIR `Unwrap` projection,
  `p!`), and `!opt`, `if (opt)` and `opt.method()` work on a `&(T?)` (`tests/run/optional_methods`).
- **Build speed** (2026-12-26, after an outside benchmark on a generated 40-module program): `--release` compiles each module in
  its own clang run, `-j` at a time, like a debug build (it used to run one clang over all modules in turn, which never inlined
  across them either); the object cache works for release builds too, in `obj/debug`, `obj/release` and `obj/lto` with the flags
  in the key; `--lto` adds ThinLTO (inlining across modules at link time, with lld). The front end answers "which `fool.toml`
  and package does this folder belong to" once per folder instead of several times per file (each answer walked up to the root
  of the drive). On the benchmark (12 cores, Windows): check 1.92 s to 0.77 s, `--release` 15.1 s to 4.4 s (10.3 s with `-j 2`),
  a warm release cache 1.7 s. Next: skip unchanged modules in the front end (each module records which generic and async
  bodies of other modules were compiled into it), leaner IR (scalars in registers rather than stack slots), the cache on by
  default, and inlining across modules in Fool itself.
- **P2** HIR for reflection intrinsics, and generic functions used as values.
- **P2** Dynamic linking: `--shared`, `[link] kind = "shared"`, `@export` with a C ABI, loading libraries at run time.
- **P3** Hot reloading on top of dynamic linking.

---

### 2.8 Packages
- **P2** A package manager: download (`git = "..."`, a registry later), verify, install into `name@version` folders.
- **P2** Pre-release versions (`1.0.0-beta`) and `||` alternatives in requirements.
- **P2** Restrict what a dependency's `[link] args` and `fool:link-arg` lines may pass to the linker (today: anything).
- Recorded for later, not planned: `foolc --rename-module` (move a module's files and rewrite its imports).
- Recorded limits: `--build` compiles one copy of each module, so two imports asking for different template arguments are an
  error (one copy per argument set needs per-instance symbol names); private access from another package is not possible (a
  test-only `@testable #import` could be added later, not designed).

---

## 3. Compiler and tooling

### Correctness and safety
- **P1** A production-level CI system (agreed 2026-12-24): every platform and compiler, the sanitizer jobs, and the borrow checker
  improved in precision and speed without limiting what code may do (today it is intra-procedural, opt-in and weakly transitive).
- **P1** CI on GitHub Actions: written (`.github/workflows/ci.yml`: Windows clang + MSVC target, Linux, macOS; clang 19,
  Ninja, ctest). Left: a first green run; the POSIX paths (`run_with_stack` with pthreads, `run_process` with fork/execve)
  are only compiled once it runs.
- **P1** Sanitizer presets: `asan` and `ubsan` configure/build/test presets in `CMakePresets.json`, run by the Linux CI job.
  Left: a first green run, fixing whatever they report.
- **P2** Fuzzing the lexer, parser, TOML reader and `.flbmi` decoder (libFuzzer); the nesting limit and BOM fixes came from
  malformed-input testing.
- **P2** A test for the BMI codec depth limit (`MAX_DEPTH` 1000): files nested deeper are simply not cached.
- **Done:** single-file checking (`foolc file.fl`) loads the modules a file imports and its unit's `.fo` / `.fl`, as `--build`
  does (`check_file_with_imports` in `main.cpp`; test `tests/negative/single_file_imports.fl`). A platform file for another
  target is still checked alone.

### Code health
- **P2** Replace the remaining 9 `dynamic_cast`s in `src/` (`TypeCheckerCasts.cpp`, `Common.ixx`, `Parser.cpp`, `AST.ixx`) with a
  kind tag and `switch` (most AST/HIR casts are already tag-based).
- **Done (partial):** Split `Parser/ParserDecl.cpp` (now `ParserDecl.cpp`, `ParserMacro.cpp`, `ParserTypes.cpp`),
  `Sema/TypeChecker.cpp` (match checking/exhaustiveness moved to `TypeCheckerMatch.cpp`), and `HIR/LowerExpressions.cpp`
  (calls/literals/await moved to `LowerCalls.cpp`). `HIR/Lower.cpp` was already split into `LowerTypes.cpp`, `LowerGenerics.cpp`,
  `LowerFunctions.cpp`, `LowerStatements.cpp`, `LowerExpressions.cpp` and `LowerCalls.cpp`. Remaining largest files:
  `Sema/TypeCheckerExpr.cpp` (~2,120 lines), `Sema/TypeChecker.cpp` (~2,088 lines), `Sema/SymbolTable.cpp` (~1,885 lines).
- **P2** Remove the global `StringInterner` singleton; pass it through a compilation context so several compilations can run
  in one process (needed for a language server and for parallel builds).
- **P3** Keep the modules-only rule: `.ixx` interfaces, `.cpp` implementation units, no headers.

### Performance
- **P2** Optimization: run LLVM passes in foolc (today they run only at the clang step: `-O3` for `--release`, plus ThinLTO
  for `--lto`; the backend already emits SSA form, so clang starts from small IR), then Fool-level passes on MIR (inlining, constant
  propagation, dead code).
- **P2** Parallel compilation of modules; the build steps already run in parallel.
- **P3** Incremental builds beyond the `.flbmi` parse cache: cache type-checked interfaces and generated objects.

### Developer tools
- **P1** Debug information (CodeView on Windows, DWARF elsewhere), so programs and later the self-hosted compiler can be
  debugged. Done 2026-12-28: source lines, functions, locals and parameters with their types (structs, enums with their tag and
  payloads, optionals, tuples), on in debug builds (`-g` / `--no-debug-info`), a `.pdb` on Windows. Still to do: LLDB support for Fool (agreed 2026-12-24: its types and values shown the Fool way, e.g. formatters for `String`,
  `Vec`, `HashMap`, optionals and enums).
- **P2** A language server (diagnostics, go to definition, completion) shared by the VS Code and CLion plugins.
- **P2** A formatter (`foolc fmt`) and a doc generator from `.fo` files.
- **P3** A test runner (`foolc test`) for Fool projects.

### Repository
- **P3** Remove the duplicated binaries in the root (`fool-vscode-0.1.0.vsix`, `Fool.tmbundle.zip`, already under
  `editors/`); publish them as release assets instead.
- **Done:** `instruction.md` updated from C++20 / CMake 4.0+ to C++23 / CMake 3.28+.

---

## 4. Depending less on other languages, keeping all interop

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

## 5. Self-hosting: writing `foolc` in Fool

### What the language needs first
- **Collections:** `HashMap` exists (generic over hasher and allocator); `HashMap` iterates (`iter()`, `constIter()`); `HashSet`
  and sorting remain. The C++ compiler leans on `std::unordered_map` everywhere.
- **Enums with droppable payloads and full pattern matching.** Done: droppable payloads, integers, characters, strings, ranges,
  `|`, guards. A `match` that is a value on an enum with droppable payloads works. Nested patterns (`Some(Shape::Circle(r))`,
  `Num(0)`) are done, and both work on enums with droppable payloads (2026-12-21). AST, HIR and MIR nodes are naturally enums
  with payloads.
- **Error handling** with propagation: done (`T!E`, `try`; section 2.5).
- **Generics checked against bounds and usable across modules** (`Vec<Node>` defined in `std:core`, used everywhere).
- **Arena allocation** through the `Allocator` work, for AST and HIR nodes. Done 2026-12-21: `ResourceRef`, a pmr-style handle,
  lets many containers share one `ArenaAllocator`, and `create()` follows a default resource (`setDefaultResource`). Test:
  `tests/run/resource_ref.fo`. `GrowingArena` (2026-12-22, `tests/run/growing_arena.fo`) takes larger chunks as it fills. Left:
  checking that the arena outlives its handles, and a per-thread default.
- **Bitwise complement `~`** (2026-12-22): `!` is for `bool` only, `~` for integers, and a constant keeps its integer type, so
  unsigned ones above the largest `i64` work. Tests: `tests/run/unsigned_constants.fo`, `tests/negative/bitwise_and_logical_not.fo`.
- **Strings:** formatting (`format`/`print` with arguments), building, UTF-8 iteration, number ↔ text conversion.
- **Code generation for everything the compiler uses**: optionals, computed globals, lambdas with captured state.

### What the standard library needs first
- File system: read and write whole files, directories, paths, timestamps (the BMI cache and stamps need them). Done
  2026-12-26 (`Fs`, `Path`, `OpenOptions`, `IoError` in `@std:io`); not yet: WASI, file locks, memory-mapped files.
- Processes: spawn with arguments, folder and environment, capture output (what `fool.platform` does now). Done 2026-12-26:
  `@std:sys:process` (`Command`, `Child`, `ProcessOutput`; CreateProcessW / posix_spawnp, pipes, tests `process_spawn`).
- Environment variables, command-line arguments, exit codes. Done 2026-12-26: `Env` (get/set/remove/vars) and
  `Process::argsCount`/`getArg`/`args` (Windows: the command line parsed by the C runtime's rules; POSIX: argc/argv kept by
  the generated `main`), tests `process_args`, `process_env`. `.env` files: `@std:sys:dotenv` (`DotEnv::parse`/`load`/
  `loadDefault`/`apply`), test `dotenv`.
- Threads and a large-stack thread (the compiler runs on 512 MiB today), and later a thread pool.
- SHA-256 (the BMI cache key) and a fast hash for maps. Done 2026-12-28: `@std:crypto:sha256` (test `sha256`). A TOML reader:
  `@std:toml`, a port of `src/Module/Toml.cpp` with its subset and messages (test `toml`).
- Time, for build stamps.

### What the compiler needs first
- Debug info, so the Fool-written compiler can be debugged. Done 2026-12-28 (see Developer tools).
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
   the implementation; the runner moves into `foolc test` (section 4, step 8).

### Milestones
| Milestone | Meaning |
| :--- | :--- |
| M1 | A Fool program reads a file, parses TOML into a `HashMap`, and prints it, with no C runtime |
| M2 | The Fool lexer and parser give the same AST dump as the C++ ones on the whole test suite |
| M3 | The Fool front end gives the same diagnostics on all negative tests |
| M4 | Stage 1 builds every test program; its output matches stage 0 |
| M5 | Stage 2 equals stage 1: Fool compiles itself |
| M6 | The C++ compiler is frozen as the bootstrap; new features are written in Fool only |
