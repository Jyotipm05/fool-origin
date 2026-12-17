# Fool Programming Language Rules

Core syntax, semantics and invariants of Fool **as `foolc` accepts it today**. The authorities are `docs/language.md` (the
language), the README status table (what is implemented) and `docs/roadmap.md` (what is planned). When this file and those
disagree, they win: fix this file.

## 1. File Triad and Modules
- **`.fo` (interface)**: declarations only: constants, `class` / `struct` / `enum` / `interface` / `ruleset` / `blueprint`,
  function and method signatures. **No function bodies.** A `.fo` alone is a valid module.
- **`.fl` (implementation)**: bodies. Never imports its own `.fo`.
- **`.fex` (overlay)**: `@extern("C")` / `@extern("llvm")` bindings and platform code, gated by `@target(os = ..., arch = ...)`.
- Every file starts with `module a:b:c;` (single colons; `::` is only for names *inside* a module). Platform variants are picked by
  stem suffix: `_linux`, `_posix`, `_windows`, `_darwin`, `_wasm`, `_wasi`.
- Imports name **files by path**: `#import @std:core;`, `#import @src:net:http<TLS = 1>;`, `#import {A, b} from store;`,
  `#import {A} as {B} from store;`, `pub #import ...;` (re-export). Roots: `@std`, `@src`, `@lib`, `@sup`, `@pack:name`, or a path next
  to the file. No self-imports, no cycles.
- Module templates replace `#define` configuration: `module m<FLAG = 1>;` + `@if def(FLAG) && (FLAG == 1) { ... }`, overridden at
  the import site with `#import m<FLAG = 0>;`.

## 2. Visibility
- Top-level declarations are private to their **file unit** (`x.fo` + `x.fl` + `x_<platform>.fex`) unless `pub`.
- Class members are private unless `pub`; struct members are public unless `priv`; `mod` opens a member to its whole module.
  A private member is usable anywhere in its type's file unit.
- `#friend path;` opens another unit's private declarations: freely inside a module, across modules only where the owner wrote
  `#grant module;` or `#grant {Type} to module;`. Prefer `pub` APIs; keep `#friend` for tests and tightly coupled helpers.
- `pub namespace n { ... }` makes everything in it public. Types inside namespaces are not supported yet.

## 3. Mutability and Views
- **There is no `mut` keyword.** Mutable is the default; `const` restricts.
- Locals are always declared: `var count = 0;` / `var count: i32 = 0;` or `const limit = 10;`. `count = 0;` with no `count` in
  scope is an error.
- Views: `&T` / `*T` (mutable), `&const T` / `*const T` (read-only, transitive). `const` goes **after** the `*` or `&` it restricts;
  `const* T` is rejected. Pointee constness and binding constness are independent (`const p: *T`, `var p: *const T`).
- `constx NAME: T = expr;` is a compile-time constant (range and overflow checked); `constx fn` can run at compile time.
- `.` reaches members through values, references and pointers alike.
- `T?` is an optional; `null` only fits optionals. Use requires flow narrowing (`if (a)`, `a != null`, early return). Fields,
  globals and call results are not narrowed: bind them to a local first. A droppable `T?` is not supported yet.

## 4. Types
- `struct` = plain data (public fields), `class` = encapsulated (private fields), `enum` = tagged union, optionally with numbers
  and an underlying type (`enum Mode: u8 { Read = 2 }`).
- A class declares fields and method **signatures**; bodies are defined outside, either `fn Type::method(this &self, ...) { }`
  or grouped in `impl Type { fn method(...) { } }` (an `impl` method takes its receiver and `static` from the declaration).
- **Single inheritance**: `class Dog: Animal`. The base is at offset 0 and is the private field `super`
  (`self.super = Animal::make(4);` in a constructor). `&Dog` → `&Animal` converts implicitly; base → derived is an error.
  **Dispatch is static** (there is no `virtual` yet). A same-named derived method shadows the base one
  (`self.super.describe()` still reaches it). Implicit slicing (`var a: Animal = dog;`) is an error; use `&dog` or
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
- No overloading by argument type (operators included). Different ways to build a value have different constructor names.

## 7. Constructors, Destructors, Ownership
- `ctor name(this &out self, ...)` builds a value; every field must be assigned exactly once on every path before `self` is used
  (`self = Other::make(...)` builds it whole). Called as `Type::name(...)`. **Braces never call a constructor**: `T { f: v }` names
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
- Errors are values: `T!E` is `Result<T, E>`; `try expr` returns the error early, converting it through `impl From<E> for E2`.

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
  unnamed primary `ctor` + `super(...)`, `copy` / `move` with `ctor copy` explicit unless marked `@implicit`, `@pinned`, `ctor from`
  explicit unless `@implicit`, removal of `impl Type { }` blocks).
  None of it is accepted syntax until `docs/language.md` describes it: never write it in `stdlib/`, `tests/` or `examples/`.
  Only phase A1 is done (`impl I for T;` declarations and the orphan rule).
- To keep the coming migration small, new code should define methods as `fn Type::method(...)` rather than in new `impl Type { }`
  blocks. `impl Interface for Type` stays.
