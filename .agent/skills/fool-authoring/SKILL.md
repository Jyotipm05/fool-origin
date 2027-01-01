---
name: fool-authoring
description: Guidelines and procedures for authoring Fool standard library modules, user libraries, tests and applications following the .fo/.fl/.fex file triad and the current language rules.
---

# Fool Module Authoring Skill

Write idiomatic Fool **as the compiler accepts it today** (`.agent/rules/fool-language-rules.md`, `docs/language.md`). Check the
README status table before relying on a feature in code that must run under `foolc --build`: several features are checked but
not generated yet (`$serialize` output, reflection values, async, droppable optionals, interface dispatch).

## 1. Triad Checklist
For a unit `<name>` (e.g. `stdlib/core/<name>`):
1. **`<name>.fo`**: no `module` line (the path is the module name); `pub` declarations: classes and structs (fields + method signatures with
   explicit receivers), enums, interfaces, rulesets, constants, free-function signatures. No bodies.
   - Every interface the unit's types keep, declared as `impl Interface for Type;` (no block).
2. **`<name>.fl`**: never an import of its own `.fo` (the files of a unit see each other). Bodies as `fn Type::method(this &self, ...) { }`
   (prefer this over new `impl Type { }` blocks, which are planned for removal); interface promises in
   `impl Interface for Type { ... }`, one per pair, matching the `.fo` declaration.
   - **Orphan rule:** write `impl I for T` only in the package that declares `I` or `T`. The standard library owns the scalars, so
     `impl Hashable for i32` outside `stdlib/` is an error; wrap the scalar in your own type instead.
3. **`<name>@<target>.fex`** (only if needed, e.g. `sys_mem@posix.fex`): `@target(os = "...")`, `@extern("C", link_name = "...")`.
4. **Standard library only:** list the new unit in the folder's facade (`stdlib/core.fo`, `stdlib/io.fo`, ...) with `pub #import`;
   a test checks the lists. Member functions are camelCase.

## 2. Syntax Quick Reference
- Locals: `var count = 0;`, `var n: i32 = 0;`, `const limit = 1024;` (never a bare `count = 0;` to declare).
- Constants: `constx BUFFER_SIZE: usize = 4096;`.
- Views: `&T`, `&const T`, `*T`, `*const T` (no `mut`, `const` after the sigil).
- Receivers: `this &const self` (query), `this &self` (mutate), `this self` (consume), `this &auto self` + `-> &auto T` (accessor).
- Receiver-less members: `static fn create() -> T;`, called `T::create()`.
- Construction: `pub ctor withCapacity(this &out self, capacity: usize);` and `dtor(this &self);`. Assign every field once.
  Plain data without ctor/dtor: `Vec2 { x: 1.0, y: 2.0 }`.
- Inheritance: `class Dog: Animal`, base built with `self.super = Animal::make(...)`; calls are static.
- Errors: return `T!E`, propagate with `try`, convert via `impl From<E> for E2`.
- Casts: `@static_cast<T>(x)`, `@bit_cast<T>(x)`, `@reinterpret_cast<T>(x)`; `as` only for FFI/low-level code.

## 3. Imports
```fool
#import @std:core;                      // standard library facade
#import @std:io;
#import {Counter, make} from store;     // file next to this one, selected names
#import name1<ASIO_IOURING_ON = 1>;     // template arguments (the module declares `#params ASIO_IOURING_ON = 0;`)
#import [parse];                        // a part of this file's own module (`<stem>.parse.fl`)
```
- Import a module, never a folder; to expose a folder, write a facade `<folder>.fo` of `pub #import`s beside it.
- Never import a unit's own `.fo` from its `.fl`.
- Prefer import templates over configuration flags in code.

## 4. Ownership Habits
- Values with a `dtor` (or droppable fields) move on `var y = x;`, `return x`, arguments and `push`; borrow with `&x` when the caller
  keeps the value.
- Don't call `make().method()` on a droppable temporary: bind it first.
- Don't put a droppable type in `T?` yet; use an enum or a pointer from `find`.

## 5. Tests
- Must-pass code: `tests/positive/`. Must-fail: `tests/negative/` with `// expect-error: <text>` (trailing comment = its line,
  own-line comment = next line). Runnable programs: `tests/run/` with `// expect-exit: N` / `// expect-output: text`;
  multi-module programs: `tests/programs/<name>/main.fl`. Golden dumps: `tests/{calls,types,hir,mir,llvm,reflection}/` with `.expected`.
- New fixtures are picked up on the next CMake configure. Do not run cmake/ctest without permission.

## 6. Platform Files Checklist
For any `@posix` / `@linux` / `@darwin` / `@windows` file (rules: `.agent/rules/fool-language-rules.md` §12):
1. Every C constant is a named `const`, one declaration per OS group (Linux/Android vs macOS/BSDs vs Windows), values taken
   from that OS's headers.
2. Variadic C functions are declared with `...` only on `@extern` functions in `.fex` files; never redeclare them with fixed parameters (extra arguments use C promotions and may be integers, floats, `bool` or pointers).
3. Check each target with `foolc --target <t> --project -I stdlib`; the macOS run is only proven by CI.
