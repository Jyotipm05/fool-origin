# Fool Programming Language Rules

Core syntax, semantics and invariants of Fool **as `foolc` accepts it today**. The authorities are `docs/language.md` (the
language), the README status table (what is implemented) and `docs/roadmap.md` (what is planned). When this file and those
disagree, they win: fix this file.

## 1. File Triad and Modules
- **`.fo` (interface)**: declarations only: constants, `class` / `struct` / `enum` / `interface` / `ruleset` / `blueprint`,
  function and method signatures. **No function bodies.** A `.fo` alone is a valid module.
- **`.fl` (implementation)**: bodies. Never imports its own `.fo`.
- **`.fex` (overlay)**: `@extern("C")` / `@extern("llvm")` bindings and platform code, gated by `@target(os = ..., arch = ...)`.
- **A module is its path; there is no `module` line** (writing one is an error that says to delete it). `src/net/util.fl` is the
  module `net:util` (single colons; `::` is only for names *inside* a module). Two files side by side are two modules.
- **Platform variants** are named `stem@target.ext`: `file@posix.fl`, `sys_mem@windows.fex`, `ffi@wasi.fex` (targets: `posix`,
  `linux`, `darwin`, `windows`, `wasm`, `wasi`, ...). Only the variants matching the build target are read.
- **Parts** split one module into several files: `http.parse.fl` beside `http.fl` is the part `parse` of `http`, imported only
  by that module's own files with `#import [parse];`. A `mod` member of a part is visible in every file and part of the module.
- **Imports name units, never folders**: `#import @std:core;` (the facade `stdlib/core.fo`, which `pub #import`s each module of
  `stdlib/core/`), `#import @src:net:http<TLS = 1>;`, `#import {A, b} from store;`, `#import {A} as {B} from store;`,
  `pub #import ...;` (re-export). Roots: `@std`, `@src`, `@lib`, `@sup` (the folder above), `@pack:name`, `[part]`, or a module
  next to the file. Importing a folder is an error: import one of its modules or write a facade `name.fo` beside it. No
  self-imports, no cycles.
- **Template parameters** replace `#define` configuration: `#params FLAG = 1;` once, at the top level of the module's main file
  (the `.fo`, else the `.fl`), then `@if def(FLAG) && (FLAG == 1) { ... }`; importers override with `#import m<FLAG = 0>;`.
  Parts take their module's parameters and cannot declare their own.

## 2. Visibility
- Four levels for top-level declarations (functions, constants, globals, types, namespaces, macros), one per declaration:
  nothing = its **file unit** (files with the same stem: `x.fo` + `x.fl` + `x@<target>.fex`), `mod` = every file and part of its
  module, `pkg` = every module of its package, `pub` = every importer. `pub pkg` is an error; `pkg #import` / `mod #import` too.
- Class members are private unless marked; struct members are public unless `priv`. A member is never more visible than its type.
  A private member is usable anywhere in its type's file unit.
- To share internals inside a package, write the members `pkg`, or offer a narrow set of operations through a **`pkg interface`**
  and an `impl` of it: its functions are callable wherever the interface's name is usable.
- **`#friend` and `#grant` are removed** (an error that points to `pkg` and `pkg interface`). Do not write them.

## 3. Mutability and Views
- **There is no `mut` keyword.** Mutable is the default; `const` restricts.
- Locals are always declared: `var count = 0;` / `var count: i32 = 0;` or `const limit = 10;`. `count = 0;` with no `count` in
  scope is an error.
- Views: `&T` / `*T` (mutable), `&const T` / `*const T` (read-only, transitive). `const` goes **after** the `*` or `&` it restricts;
  `const* T` is rejected. Pointee constness and binding constness are independent (`const p: *T`, `var p: *const T`).
- `constx NAME: T = expr;` is a compile-time constant (range and overflow checked); `constx fn` can run at compile time.
- Const pair: a method name may be declared twice, once `this &self` and once `this &const self` (same parameters); the call
  picks by the object's constness (C++ `begin()` / `begin() const`). Definitions write their receiver. Internal name `name const`.
- A `mut` field (`mut lock: Mutex;`) stays changeable through a const object (C++ `mutable`); other fields are read-only through
  `&const` / `*const` / `this &const self` / a `const` binding, `this &self` methods on them included.
- `.` reaches members through values and references alike; a pointer only through `(*p).member` (`p.member` is an error, there is no `->`).
- A class with a prefix `fn operator*(this &self) -> &E` (no parameter) is dereferenced like a pointer: `*it`, `(*it).member`. The stdlib
  iterators have it, plus `advance()`, `++` / `--`, `==` / `!=`; collections have `begin`/`end` (and `c`, `r`, `cr` forms; maps no `r`).
  `Vec`/`Span` iterators: `it + n`, `it - n`, `+=`, `-=`, `it[n]`, `<` etc., `a.to(&b)` (signed `isize` distance).
- `++x` / `x++` / `--`: integers and floats in place (prefix gives the new value, postfix the old); a class uses `operator++` / `operator--`.
- `T?` is an optional; `null` only fits optionals. Use requires flow narrowing (`if (a)`, `a != null`, early return). Fields,
  globals and call results are not narrowed: bind them to a local first. A droppable `T?` is not supported yet.

## 4. Types
- `struct` = plain data (public fields), `class` = encapsulated (private fields), `enum` = tagged union, optionally with numbers
  and an underlying type (`enum Mode: u8 { Read = 2 }`).
- A class declares fields and method **signatures**; bodies are defined outside, either `fn Type::method(this &self, ...) { }`
  or grouped in `impl Type { fn method(...) { } }` (an `impl` method takes its receiver and `static` from the declaration).
- **Single inheritance**: `class Dog: Animal`. The base is at offset 0 and is the private field `super`
  (`self.super = Animal::make(4);` in a constructor). `&Dog` → `&Animal` converts implicitly; base → derived is an error.
  **Dispatch is still static**, but methods state what they will mean: `virtual` (only in a class without a base), `override`
  (a derived method with a virtual one's name; `override final` ends the chain) and `shadow` (a derived method that hides a
  non-virtual base one) are written before `fn` and checked; a function without a receiver takes none of them. The base method
  stays reachable as `self.super.describe()`. Implicit slicing (`var a: Animal = dog;`) is an error; use `&dog` or
  `@slice<Animal>(dog)` (only for bases without a destructor).
- Generics are monomorphized: `fn id<T>(x: T) -> T`, `class Box<T>`, `enum Option<T>`, defaults `class H<T, A = Plain>`. The checker
  treats type parameters as unknown; conditions are checked at instantiation. No constant generic arguments yet.

## 5. Interfaces, Rulesets, Blueprints
- **`interface`** is nominal (Rust trait): a type promises it in `impl Interface for Type { ... }`, also for scalars
  (`impl Hashable for i32`). `static fn default() -> Self;` declares a receiver-less member; `T::name()` calls it.
  Declare the promise in the `.fo` as `impl I for T;` and write the block in the `.fl`; one `impl` per pair per module. **Orphan
  rule:** an `impl` lives in the package of the interface or of the type (std is one package and owns the scalars).
  Not done: default methods, `impl I for Box<T>`, runtime dispatch through `&Interface`.
- **`ruleset`** is structural (C++ concept), never exists at run time:
  `ruleset HasLen<C> { requires (c: &const C) { c.len() -> usize; } field C::cap: usize; }`,
  `ruleset Key<T> = Hashable<T> && !Pointer<T>;`. Used as bounds (`<C: HasLen>`), `where` clauses (on functions, methods and
  fields) and `@if Ruleset<T> { } @else { }`.
- **`blueprint`** is a compile-time template of functions: `blueprint VectorMath<SIMD: bool = false> { ... }`.
- Do **not** write the old nominal `ruleset { fn ... }` form; that is an `interface` now.

## 6. Functions, Receivers, Members
- The receiver is explicit and first: `this &const self` (read), `this &self` (mutate), `this self` (consume),
  `this &auto self` with result `&auto T` (constness follows the object; compiled once, read-only inside).
- A member without a receiver must be `static fn` / `static var` / `static const`, called `Type::name`.
- Defaults in **any** slot, including the middle; calls may label arguments with `name: v` or `name = v` (inside an argument list
  `=` is always a label).
- Functions and lambdas share `(params) -> R { body }`. A lambda sees only its parameters, locals, `capture=[a, b]` (by reference)
  and program-wide functions, types and immutable constants. A trailing block after a call is a parameterless lambda argument.
  A lambda must not outlive the frame it captures from.
- Overloading by parameter count and type is built for free functions, methods, constructors and operators: the chosen overload is at least as good for every argument and better for one; conversions are ranked, ties favour a non-generic; the nearest scope decides, and two imports with the name conflict. Never differ by result or parameter names alone. A C function (`@extern`) has one parameter list. `@sole` forbids overloading for a name, class, struct or namespace. The stdlib's public API itself stays overload-free.
- Tuples (core built 2026-12-25): `(A, B)`, `t.0`, `(x,)`; structural type identity; reordered layout by a fixed rule (stable sort by alignment, largest first); `@c(A, B)` is the C-order tuple. Structs and classes keep written order (`@layout(optimal)` opts in to reordering). Structured binding: tuples by position, structs by field name.
- Literal functions say their position: `post literal fn name(n: i64 | f64) -> T` is a number suffix (`250ms`, `1.5s`; the i64 and f64 forms may coexist, picked by how the literal is written), `pre literal fn name(text: StringView) -> T` a string prefix (`re"..."`). `post` / `pre` / `literal` are contextual (only in that order before `fn`); plain `literal fn` is an error. Number type names are never suffixes or prefixes.

## 7. Constructors, Destructors, Ownership
- `ctor name(this &out self, ...)` builds a value; every field must be assigned exactly once on every path before `self` is used
  (`self = Other::make(...)` builds it whole). Called as `Type::name(...)`. **Braces never call a constructor**: `T { .f = v }` names
  fields, and a type with a ctor/dtor can be written as a literal only inside its own code.
- `dtor(this &self)` (one, unnamed) runs automatically; never call it by hand. Fields drop after the type's own `dtor`.
- A type **needs dropping** if it has a `dtor` or a field that does. Such a value has one owner; reading a whole variable as a value
  (argument, `return x`, `var y = x;`, a literal field, `v.push(x)`) **moves** it, and using it afterwards is an error
  (`use of moved value`). Conditionally moved variables get a hidden drop flag. Plain data is copied.
- Not yet: partial moves out of fields, borrowing temporaries (`make().peek()`), move captures, moves in loop conditions or `&&`/`||`.
- Raw-memory owners use `@ptr_write`, `@ptr_read`, `@drop_in_place`, `@needs_drop<T>()` (see `Vec<T>`).
- Containers take an allocator as the last type parameter (`Vec<T, A: Allocator = Global>`).
- `--check-borrow` runs an intra-procedural, NLL-style borrow checker (opt-in).

## 8. Statements and Errors
- C++ block scoping; shadowing in nested scopes is allowed (same-scope redeclaration is an error); `--warn-shadow`.
- `for (init; cond; step)` C-style, and `for (x in v)`, `for (const x in v)`, `for (&x in v)`, `for (&const x in v)` over anything with
  `iter()` (`hasNext` / `next`). No `a..b` ranges.
- `match` on enums (payload bindings, `_`), integers, chars, bools, strings, ranges, `|` and guards; statement or expression form.
  No nested patterns yet.
- Errors are values: `T!E` is `Result<T, E>`; `try expr` returns the error early, converting it into a class error through its `ctor ~From<E>` (several per class; `static fn from` is not a conversion).

## 9. Casts, Conversions, Directives
- Implicit conversions only when lossless: widening ints of the same signedness, unsigned → strictly wider signed, `f32` → `f64`,
  `&T` ⇄ `*T`, adding `const`, `T` → `T?`, `&Derived` → `&Base`.
- Everything else is explicit: `@static_cast<T>`, `@reinterpret_cast<T>`, `@bit_cast<T>`, `@dynamic_cast<*T>` (type-checked only),
  or the unchecked `expr as T` (FFI and low-level code).
- `@` is only a compile-time directive marker, never an operator. `$serialize(format = "json")` is the one `$` attribute;
  `$name(...)` invokes a declarative macro. `&field_count(T)`, `&type_name(T)`, `&is_serializable(T)` are reflection.
- Computed types: `@type_of(expr)`, `@ref_type_of`, `@declval<T>()`, `@remove_ref<T>`, `@remove_const<T>`, `@pointee<T>`,
  `@result_of`, `@if_type<(cond), A, B>`; `@size_of<T>()`, `@align_of<T>()`.

## 10. Standard Library Naming
- Member functions in `stdlib/` (methods, static functions, constructors, and those in `impl` blocks) are **camelCase**:
  `isEmpty`, `withCapacity`, `hashInto`, `constIter`, `readLine`.
- Types are PascalCase; free functions, variables, fields and modules are snake_case. Tests and examples may use either style
  for their own declarations.

## 11. Proposals Are Not the Language
- The planned type model is `docs/roadmap.md` section 1b (header conformance `class X: Base, I`, `virtual` / `override` / `shadow`,
  unnamed primary `ctor` + `super(...)`, `@copy(x)` / `@move(x)` with `ctor ~copy` explicit unless marked `@implicit`, general `ctor ~From<T>`
  conversions (implicit), removal of `impl Type { }` blocks).
  None of it is accepted syntax until `docs/language.md` describes it: never write it in `stdlib/`, `tests/` or `examples/`.
  Done so far: A1 (`impl I for T;` declarations and the orphan rule) and A6 (the `virtual` / `override` / `shadow` / `final`
  modifiers, checked; calls stay static until B2), field braces (`{ .a = 1 }`, `{ 1, 2 }`, `@implicit ctor ~fields;`), the list
  constructor `ctor ~From<InitList<T>>` and `@pinned` (2026-12-23); braces without a type wherever the place gives one, maps from
  `KeyValue` lists (`HashMap` `~From`, `update`) and implicit conversions `ctor ~From<T>` (2026-12-24); `@no_copy` move-only
  types (2026-12-25: moved like a type with a destructor, nothing runs when dropped; `@pinned` forbids moving too).
- To keep the coming migration small, new code should define methods as `fn Type::method(...)` rather than in new `impl Type { }`
  blocks. `impl Interface for Type` stays.

## 12. Platform Code and C Calls
Details and examples: `docs/language.md`, "Foreign functions and platform code".
- **Never write a C header number inline** (`mmap` / `open` / `fcntl` flags, errno values, struct sizes). They differ between
  Linux and macOS / the BSDs (`MAP_ANONYMOUS` 0x20 vs 0x1000, `O_CREAT` 0x40 vs 0x200). Declare a named constant once per OS with
  `@target(os = "linux")` / `@target(os = "darwin")` (plus the BSDs) and use the name. `os = "posix"` is for identical
  signatures only, never for values.
- **Declare variadic C functions with `...`** (`open` with a mode, `fcntl`, `ioctl`): only on `@extern` in a `.fex` file, and
  never as fixed parameters, because on Apple arm64 the variadic arguments go on the stack. Extra arguments are integers, floats,
  `bool` and pointers, with C's promotions. Never use C formatting: write text through `write(2)` / the Windows console API.
- After touching a platform file, check every target: `foolc --target <t> --project -I stdlib` for `linux-x86_64`,
  `darwin-aarch64`, `windows-x86_64` and `wasi-wasm32`; `--emit-llvm` shows the constant each target got. Only CI runs macOS.
