# The Fool Language

This is the reference for the language as `foolc` accepts it today. It describes what the compiler parses and checks;
where something is only parsed or only type-checked (there is no code generator yet), the text says so. The
[README](../README.md) has the design rationale and the command-line usage, and
[`source-structure.md`](source-structure.md) explains how the compiler is built.

Contents: [1. Source files](#1-source-files) · [2. Lexical structure](#2-lexical-structure) · [3. Modules and imports](#3-modules-and-imports) ·
[4. Types](#4-types) · [5. Declarations](#5-declarations) · [6. Statements](#6-statements) · [7. Expressions](#7-expressions) ·
[8. Directives](#8-directives) · [9. Implicit conversions](#9-implicit-conversions) · [The standard library](#the-standard-library) ·
[10. What does not exist yet](#10-what-does-not-exist-yet)

**Errors** carry a code, `main.fo:3:7: error[T0046]: the condition of 'if' must be 'bool', found 'i32'`: P for reading the
source, T for checking, L for lowering, linking and packages. [errors.md](errors.md) explains each one with an example and
the fix, and `foolc --explain T0046` prints that section. A test's `// expect-error:` may start with the code
(`// expect-error: [T0046] the condition`).

**Fixes.** A message whose advice is mechanical shows it as `fix: ...` below itself, and `foolc --fix file.fo` (or `--fix
--project`, or with `--build`) applies those fixes and checks again; `--fix --dry-run` prints each change instead. The fixes
so far: a missing `;` after a statement or declaration, `static` on a member function without a receiver, `7 as u8` for a
number written with a type suffix (`7u8`), `pub` on a private declaration used from another file (not in the standard
library, and not before attributes), and a misspelled name that is one or two letters off a single name in scope (`totl` →
`total`). A fix is applied only while its file still reads as it did, and two fixes that touch the same place are not both
taken. Fixing one mistake can uncover the next (a misspelled name is found once the parse errors before it are gone), so
`--fix` checks again after applying and goes on while there is something new to fix; `--dry-run` shows the first round only.

---

## 1. Source files

A module is spread over up to three kinds of file, each with a fixed job:

| Extension | Role | May contain |
| :--- | :--- | :--- |
| `.fo` | interface | declarations only: constants, `class` / `struct` / `enum` / `interface` / `ruleset` / `blueprint` definitions, function and method signatures. No function bodies. |
| `.fl` | implementation | function and method bodies. Never imports its own `.fo`. |
| `.fex` | overlay | foreign and platform-specific bindings, gated by `@target(...)`. |

A `.fo` does not need a `.fl` (a pure interface module is valid) and a `.fl` does not need a `.fo`. Files of one folder with the
same stem form a *unit*, and each unit is a module named by its path (see "Modules" in section 3). There is no `module` line:
one is an error that says what to write instead (remove it; move `<A = 0>` to `#params A = 0;`; rename a `module m[p];` file
`m.p.fl`).

File names follow one grammar, `stem [.part] [@target]...` plus `.fo`, `.fl` or `.fex`: `http.fl`, `http.parse.fl` (a part, see
"Parts"), `mutex@linux.fex`, `memory@posix.fex`, `io@posix@x86_64.fl`. The stem and the part are letters, digits and `_`; a file
has at most one part. A file with `@target`s is a platform file: it belongs to the unit of its stem (it sees the unit's private
names and can define what the unit's `.fo` declares) and is compiled only when all its targets match (their order does not matter).
The targets are the systems `linux`, `darwin`, `windows`, `wasi`, `freebsd`, `openbsd`, `netbsd`, `android`, the family `posix`
(also `unix`; `macos` is another name for `darwin`), the backends `epoll` (Linux), `kqueue` (macOS, BSDs), `iocp` (Windows), `wasm`, and the architectures `x86_64`,
`aarch64`, `arm`, `i686`, `riscv64`, `wasm32`. An unknown target, the same target twice, an empty piece or two parts is an error;
`foolc -v` lists the platform files left out for the target, and an import whose files are all for other targets says so. The
old style `file_posix.fl` is a warning that names the new name: such a file is now compiled for every target.

---

## 2. Lexical structure

- **Comments:** `// to end of line` and `/* block */`.
- **Identifiers:** letters, digits and `_`, not starting with a digit. Names are case-sensitive.
- **Integer literals:** decimal (`4096`), hexadecimal (`0xFF`), binary (`0b1010`); `_` between two digits separates them
  (`5_000_000`). A literal may be as large as `u128` holds (`170141183460469231731687303715884105727` for an `i128`).
- **Float literals:** `2.5`, `1.0`, and with an exponent as in C (`2e10`, `1.5e-3`, `6.02E+23`); an exponent always makes a float,
  so `1e18` is an `f64` (write `1_000_000_000_000_000_000` for the integer).
- **Literal suffixes and prefixes:** a name written right after a decimal literal, with no space, calls the `post literal fn` of that
  name (`250ms`, `1.5s`; a suffix declared outside the standard library starts with `_`: `10_km`); a name right before a string calls the `pre literal fn` of that name (`re"[a-z]+"`; `u8`, `r` and `u8r` are
  built in)
  ([Literal functions](#literal-functions)). Number type names are neither (`10u8` is an error: write `10 as u8`).
- **Strings:** `"text"` is a `StringView` of any bytes (in a `*const u8` or `*const char8` context, the address of its bytes, which end in a zero).
  The escapes `\n \r \t \0 \\ \" \'` and `\xHH` stand for one byte each, and `\u{H...}` (one to six hex digits) for the UTF-8 bytes of a Unicode scalar
  value. The lexer checks them; an unknown escape or a `\u{...}` that is a surrogate or above U+10FFFF is an error.
- **UTF-8 strings:** `u8"h\u{E9}llo €"` is a `Utf8View` (`@std:core`): text that is well-formed UTF-8, which the lexer checks once the escapes
  are decoded (`u8"\xFF"` is an error). Plain `"..."` literals are not checked, so they can hold C strings and binary data.
- **Raw strings:** `r"C:\dir\new"` is the text as written, with no escapes, as in Rust: a backslash is a backslash. To put a `"` in one,
  open it with `#` and close it with as many (`r#"say "hi""#`, `r##"a "# b"##`). A raw string may run over several lines; a line end
  in it is `\n`, also in a file saved with `\r\n`. `u8r"..."` is a raw `Utf8View`. A raw string is the same value as the plain literal
  of its bytes, so it works wherever one does, as a format pattern too (`println(r"{}\{}", a, b)`), and `r` and `u8r` cannot be
  literal prefixes (`tests/run/raw_string.fo`).
- **Characters:** `'a'`, `'é'`, `'\u{1F600}'`, `'\n'` is one Unicode scalar value, a `char`. An ASCII literal also fits a `char8` (one UTF-8
  code unit) when its context asks for one (`var unit: char8 = 'z'`). A character literal is never an integer (`var n: u32 = 'a'` is an error:
  write `'a' as u32`). The escapes are the ones of strings; exactly one character is allowed.
- **Keywords:** `import module pub priv namespace class struct enum interface ruleset blueprint impl fn async await this var const constx mut ref
  return if else for in while break continue try catch true false null as`. `in` and `ref` are reserved and not used by any construct yet.
  `post`, `pre` and `literal` are keywords only as `post literal fn` / `pre literal fn`; elsewhere they are ordinary names.
- **Marker characters:** `#import` (import directive), `@` (compile-time directive, never an operator),
  `$` (the `$serialize` attribute), `&` (address-of, reference types, and reflection when followed by
  `field_count(`, `type_name(` or `is_serializable(`).

Statements end with `;`. Blocks are `{ ... }`.

---

## 3. Modules and imports

```fool
#params TLS = 0, PORT = 80;                // optional template parameters with default values (in the module's main file)

#import @std:core;                         // the module stdlib/core.fo, which re-exports every module of stdlib/core/
#import @src:net:http<TLS = 1>;            // override compile-time parameters at the import site
#import {Counter, make} from store;        // only these names, from the file `store` next to this one
pub #import @lib:shared:clock;             // import and re-export: importers of this file see it too
#import {Counter, make} as {Tally, build} from store;   // aliases: `Tally` is `Counter`, `build` is `make`
#import @pack:shapes:area;                 // another package: its names are written `shapes::square(2)`
#import @pack:shapes:area as sh;           // this file writes `sh::square(2)` instead
#import * from @pack:shapes:area;          // every `pub` name, without a prefix
```

An import names **files by path**. Segments are separated by single colons (`a:b:c` is the file `a/b/c`); `::` is for
names inside a module and is not accepted in an import path.

| Path starts with | Meaning |
| :--- | :--- |
| `name:...` | next to the importing file |
| `@std:...` | the standard library (`--std-root`, default `stdlib`) |
| `@src:...` | the project's source folder (the nearest enclosing `src`, else `<project root>/src`; `[package] src` renames it) |
| `@lib:...` | the `lib` folder of the library or package (found the same way; `[package] lib` renames it) |
| `@sup:...` | the folder above the importing file's; `@sup:@sup:x` goes up two |
| `@pack:name:...` | the package `name` (its `lib` folder if it has one): from the project's `packages` folder or a shared collection, see below |
| `[name]` | the part `name` of the importing file's own module (see "Parts" below); not a path |
| `:c:...` | a drive path (`C:/...`) |

The project root is the nearest folder above the file that holds a `fool.toml`, else the `-I` search root.

- **What a path names.** A path names one *unit*: `@std:core:vec` is `vec.fo`, `vec.fl` and any platform variant. It never names
  a folder: `#import tools;` where `tools/` is a folder is an error that says to import one of its modules (`tools:hammer`) or to
  write `tools.fo` beside the folder that re-exports them (`pub #import tools:hammer;`), as the standard library does
  (`stdlib/core.fo`). A name that is both a file and a folder in one place (`core.fo` next to `core/`) names the file. Finding a
  module lists one folder; nothing else is searched.
- **Modules.** Each unit is a module, named by its import path from the package's source root (`src/net/util.fl` is `net:util`;
  a loose file checked on its own is the module of its stem). So `app.fl` and `util.fl` side by side are two modules and `app.fl`
  writes `#import util;`. A module that needs several files splits into parts (below).
- **Every module has a main `.fo`** (`geo.fo`): its declarations, and its bodies too if you like. A `.fl` (more bodies),
  a `.fex` (foreign interop), a platform file (`geo@posix.fl`) or a part only extends it; without one they are an error
  (`'geo.fl' belongs to the module 'geo', which has no main file 'geo.fo'`). A module that exists only for some targets may
  have only platform `.fo` files (`ffi@posix.fo`).
- **Inside a module** the `.fo`, `.fl` and platform files see each other's declarations without importing anything, in any
  order. A module cannot import itself; imports between modules may not form a cycle. Files named by an import that were not
  indexed from a search root are loaded from disk.
- **A module belongs to its package.** Its name is its path inside the package, printed with the package: `stdlib/core/vec.fo` is
  the module `std:core:vec`, `stdlib/core.fo` is `std:core`, and `area.fl` in an installed package `shapes` is `shapes:area`.
  The project's own modules carry its package too (`src/util.fl` of the project `my-app` is `my_app:util`), so a project module
  `shapes:geo` and the module `geo` of a dependency `shapes` stay two modules; only a loose file outside any package (no
  `fool.toml`) has none. The package is `std`, the `[package] name` of a `fool.toml` (`-` becomes `_`), or the folder of an
  installed package (`packages/shapes@1.4.0` is `shapes`).
- **What it brings in.** The `pub` declarations of exactly those files (plus the private ones, which then fail with a
  "private" error when used). Names of the importer's own package are used unqualified: a module adds no prefix of its own
  (`store::make()` is not accepted) unless it declares one.
- **`#prefix name;`** in a module's main `.fo` file (nowhere else: not a `.fl`, a platform file or a part) puts the module's
  names under `name` for every importer, its own package included: `geometry::area(1, 2)`, and `shapes::geometry::area(1, 2)`
  from another package. Modules may share a prefix, but within one package two modules under the same prefix (a `#prefix`,
  or none: the package's own) may not both export a top-level `pub` name (`'area' is exported by two modules under the
  prefix 'geo': 'a' and 'b'`). The standard library is not checked. A call through a prefix that names nothing is an error
  (`call to undeclared function 'sh::volume'`). An importer that gives template arguments (`#import engine<FAST = 1>;`) sees
  the declarations of that instantiation.
- **Another package is reached through its prefix.** The names a module of another package declares are written after the
  package's prefix: `shapes::square(2)`, `gk::Point { .x = 1, .y = 2 }`, `var p: gk::Point`, and the namespaces after it (`gk::edge::length(p)`). Unqualified, or with the module's own name
  (`area::square`), they are not found. The prefix is, strongest first: the `as p` of the import (for that file only), the
  `prefix` the importer's `fool.toml` gives the dependency (`shapes = { version = "1", prefix = "sh" }`), the `[package] prefix`
  of the package's own `fool.toml`, else the package name (`-` becomes `_`). A prefix is a name (letters, digits, `_`). The
  standard library is the exception: its names stay unqualified. The import is written the same way, as in Cargo: the
  package `my-lib` is `#import @pack:my_lib;` (`_` stands for `-` when only the name with `-` is declared).
- **`use`** names an import's names without its prefix: `use geometry::area;`, `use geometry::perimeter as edge;`,
  `use geometry::*;` (`use ... as` keeps the original name too; `#import {a} as {x}` hides `a`, so the file writes only `x`:
  `'Shape' is imported as 'Form' in this file; write 'Form'`).
  It loads nothing: the path starts with the prefix of one of the module's imports, and the prefixed
  form still works. Like `#import`, it applies to the whole module. `pub use` re-exports: `#prefix shapes; #import geo;
  pub use geometry::*;` lets importers write `shapes::area`, and those names count in the uniqueness check. For now `use`
  is written at the top level of a file (not in a namespace or a function body) and takes names from imports only.
- **`type` aliases** are transparent: `type Grid = Vec<Vec<f64>>;` and `type Table<V> = HashMap<String, V>;` give a type
  expression a name, and `Grid` is the same type as `Vec<Vec<f64>>` everywhere. `pub type` exports one (`geometry::Grid`,
  or after `use geometry::Grid;`). Errors: an alias that stands for itself, the wrong number of type arguments, a private
  alias from another module. An alias is written at the top level of a file and expands where a type is written
  (`var g: Grid`, parameters, results, type arguments) and in front of `::` and braces (`Grid::create()`, `Table<i32>::create()`,
  `Ints { 1, 2 }`). `match` patterns name the enum itself.
- **Forwarding functions** give a function another signature without another body: `fn area_hw(h: i32, w: i32) -> i32 =
  area(w, h);`. The body is one call of a named function whose arguments are the function's parameters (reordered or
  repeated), literals or `constx` constants. Callers pass any expressions, each evaluated once, in the order written. A
  forwarding function is always inlined (LLVM `alwaysinline`, at `-O0` too) where it is defined in the same module; a caller
  in another module calls it like any function. Allowed in a `.fo` file.
- **A package's entry file** is `lib.fo` in its lib folder: `#import @pack:shapes;` imports it, and its names are reached
  through the package prefix (`shapes::square`). `[package] lib_file = "units.fo"` names another file. Other files are
  imported by their path (`#import @pack:shapes:solid;`, `@pack:shapes:geo:ring` for `lib/geo/ring.fo`), also under the
  package prefix (then the file's own `#prefix`), and only the ones the package exports: `[package] export = ["solid",
  "geo/*"]` lists files by path without `.fo`, or a folder's own files with `/*` (`*` alone: the files directly in lib/;
  not the folders below). The entry file is always open; without `export` nothing else is. Files of one package import
  each other freely, and an exported file can `pub #import` a closed one to expose its names. A program's entry is `main.fo` in the src folder:
  `foolc --build <project folder>` builds it, and `[package] main_file = "app.fo"` names another.
- **The prelude** (`stdlib/prelude.fo`) holds the everyday names: `Vec`, `String`, `StringView`, `IntoString`, `HashMap`,
  `Result`, `Error`, `Span`, `Equatable`, `Comparable`, `Hashable`, `Default` and `Droppable`. It is off by default: a file
  imports it with `#import * from @std:prelude;`, a project turns it on for all its files with `[package] prelude = true`,
  and `foolc --prelude` turns it on for a file checked on its own. Anything else comes from its module
  (`#import @std:core:atomic;`).
- **`* from path`** brings in every `pub` name of the path without a prefix, and **`{a, b} from path`** only those names; both
  work for any package. `as p` gives a prefix, so it is not accepted after `{...} from` or `* from`.
- **`{a, b} from path`** brings in only those names. Each must exist in the named files and be usable from here
  (`'x' is not declared in 'path'`, `'x' is private to 'file'`). A namespace can be selected by its name.
- **`{a, b, c} as {x, y} from path`** gives names of the first list new names, in order. If the second list is shorter, the remaining
  names are not aliased (`c` stays `c`); more aliases than names, the same alias twice, or `as { }` are errors. An alias is one more
  name for the same thing (a function, global, struct, enum or macro): the original name keeps working. Aliases of namespaces and
  methods are not supported.
- **Types of one name.** A class, struct or enum is identified by its module and its name, so modules (or packages) that each
  declare a `Point` keep two types, with their own fields and methods, in one program; converting one into the other is an error that
  names both modules. A type written in a declaration is the one its own module sees, wherever the declaration is used. Not yet: two
  instances of generic types of one name (`Box<i32>` from two modules), and interfaces of one name.
- **`pub #import`** re-exports: whoever imports this file also gets what it imported, narrowed by `{...}` if given.
- **Parts.** A module can be split into parts, files named `stem.part` beside it, that only its own files import:

  ```fool
  // net/http.parse.fl          the part `parse` of the module net:http (net/http.fo, net/http.fl)
  #import [lex];               // a part may import other parts of its module (net/http.lex.fl)

  // net/http.fl
  #import [parse];             // only files of net:http may import its parts
  pub #import {token_count} from [lex];   // re-exported: importers of net:http see token_count
  ```

  - A part sees only what it imports (other parts, other modules), not the module's other files; imports between parts may not
    form a cycle. A `mod` member of a part is visible in every file and part of the module.
  - A part is imported only as `#import [x];` by its module's files: `#import net:http.parse;` is an error that says to import
    `net:http`.
  - `#import [x];` in `http.fl` (or in another part, `http.lex.fl`) needs a file `http.x.fo` or `http.x.fl` in the same folder. A
    part file with no main unit beside it (`http.parse.fl` without `http.fo` or `http.fl`) is an error. The part name is one name:
    `[]` and `[a:b]` are errors. A part belongs to the module of its main unit.
  - A part takes its module's template parameters and cannot write its own `#params`. Arguments given
    at an import of the module (`#import m<A = 2>;`) reach its parts: `--project` checks each set of arguments on the module and
    on its parts together, so the module sees the declarations its parts have with those arguments.
- **Template parameters.** `#params A = 0, B = 1;` gives the module parameters, each a name with an optional default. It is
  written once per module, at the top level of its main file: the `.fo` when the module has one, else the `.fl`. `#params` in
  the `.fl` beside a `.fo`, in a part (`http.parse.fl`), in a platform file (`http@linux.fl`) or in a `.fex` is an error that
  names the right file; so are a second `#params` in a file, `pub #params` (importers set the values, the module does not
  export them), `#params` under `@if` or an attribute, and an empty `#params;`.
  Template arguments (`<A = 1>`) at an import need a path that names files of one module.
  - `--project` checks the module once with its default values and once more for each distinct set of arguments its importers
    give, so `@if` branches that only those values select are checked too.
  - `--build` compiles one copy of each module, with the arguments the program's imports give it (an import without arguments
    accepts them). Two imports in one program that give a module different arguments are an error: `module 'engine' is imported
    with different template arguments in one program: <FAST=1> (a.fl:1) and <FAST=2> (b.fl:1)`.
- A module template parameter is a compile-time integer. Code can test it with `@if def(NAME) && (NAME == 1)` and use it as a
  value (`println("{}", LEVEL)`). Every distinct set of arguments an importer uses is checked as its own instantiation.
- **String parameters.** `#str TITLE = "fool", GREETING = "hi";` declares text: each name is a private `const NAME: StringView`
  of the file (the file imports `StringView` for it). Unlike `#params`, an import cannot set it (`#import m<TITLE = "x">` is an
  error that says so): each value would compile another copy of the module, for text that a constructor argument or a `const`
  passes as well. `#str` is written at the top level, without visibility or `@if`, and its defaults are string literals.
- **Setting them for a build: `-D`.** `foolc --build main.fo -D LEVEL=3 -D "TITLE=Wave server"` sets the program entry's
  `#params` (a number, or `true` / `false`) and `#str` (any text). A name the entry does not declare is an error that lists the
  ones it has; `-D` is only for `--build`, since it changes the program being built.
  ```fool
  #params LEVEL = 1;
  #str TITLE = "fool";

  fn main() -> i32 {
      println("{}", TITLE);
      @if (LEVEL >= 2) { println("level {}", LEVEL); }
      return 0;
  }
  ```
- Imports must resolve, may not import the module itself, and may not form a cycle. The compiler orders modules
  topologically.
- A name from another module is reached with a path: `sys_mem::os_alloc_pages(n)`, `Shape::Circle`.
- Only `pub` declarations of an imported module can be used (next section).

### Projects and packages: `fool.toml` and `overwrite.toml`

A folder with a `fool.toml` is a project (or a package: the same file describes both). The file is optional; without
one every default below applies.

```toml
# fool.toml: shared with everyone who gets the project
[package]
name    = "geometry-app"
version = "0.3.0"
src     = "src"           # what @src: means (default "src")
lib     = "lib"           # what @lib: means, and the folder other projects import from (default "lib")
prefix  = "geo"           # what other packages write before this package's names (default: the name, `-` as `_`)
prelude = true            # every file imports the everyday names of @std:prelude (default false)
main_file = "main.fo"     # the program's entry in src/ (`foolc --build <project folder>`)
lib_file  = "lib.fo"      # the library's entry in lib/ (`#import @pack:name;`)
export  = ["solid", "geo/*"]   # the other lib/ files dependents may import (default: none)
fool    = ">=0.1"         # the foolc versions that can build it (default: any)
# Facts for people and registries, all optional and checked for type:
description   = "Shapes and their areas"
authors       = ["A. Writer <writer@example.com>"]
license       = "MIT OR Apache-2.0"     # an SPDX expression: identifiers joined by AND, OR, WITH, with parentheses
repository    = "https://example.com/geometry"   # repository, homepage, documentation: web addresses
readme        = "README.md"             # a file of the package (a warning when it is missing)
keywords      = ["geometry", "math"]    # at most 5 words of at most 20 letters, digits, '-' or '_'
categories    = ["science"]
include       = ["src/**", "lib/**"]    # what a published copy holds; exclude = [...] leaves files out

[packages]
dir = "packages"          # where this project installs packages (default "packages")

[dependencies]
shapes = "1"                                      # any 1.x, found in packages/ or a shared collection
tools  = { version = "1", prefix = "tl" }         # this project writes `tl::name` for the package `tools`
mathx  = { version = "2", path = "../mathx" }     # use this folder (relative to fool.toml)
remote = { git = "https://example.com/r.git" }    # fetched by `fool install` (see "Git dependencies")
winapi = { version = "1", os = ["windows"] }      # only when building for Windows (also arch = ["x86_64", "aarch64"])
zlib   = { version = "1", optional = true }       # only when a feature turns it on: requires = ["dep:zlib"]
wave   = { version = "0.2", default_features = false, features = ["http"] }   # its [features] default stay off

[dev-dependencies]          # only for this project's own tests, examples and benchmarks; never for its dependents
testkit = "1"

[build-dependencies]        # programs for build steps, run on the machine that builds: a step writes {tool:gen}
gen = "1"
```

```toml
# overwrite.toml: next to fool.toml, personal to this machine, left out of what you distribute
[packages]
collections = ["~/.fool/packages", "D:/fool/packages"]    # shared package collections (or: collection = "...")

[dependencies]
shapes = { path = "../shapes-fork" }                      # work on a dependency without touching fool.toml
```

`overwrite.toml` is laid over `fool.toml` key by key (tables merge, anything else is replaced; a dependency written as a
version string in one file and as a table in the other is read as `{ version = "..." }` first, so `kit = "1"` under an
override's `kit = { path = "..." }` keeps its requirement), so it can name any setting;
the usual uses are the machine's package collection and local copies of dependencies. Keep it out of version control.
Paths are relative to the project folder; `~` is the home folder. Problems are reported against the file they are in, with
line and column; unknown keys and tables are warnings.

**Where `@pack:name:...` looks**: at the folder the resolver chose for `name` ("Versions and resolution", below), which
it picked among these places, in this search order:

1. the project's own `path` for the dependency (`[dependencies]`, possibly from `overwrite.toml`);
2. `<project>/packages/name`;
3. `<collection>/name` for each shared collection, in the order listed.

A package is a folder `name` containing its source (and optionally its own `fool.toml`). Its importable files are in its
`lib` folder when it has one, else the folder itself. A project can use local and shared packages side by side, so one
shared copy serves every project that depends on it. Several versions of one package can sit side by side in a folder of
packages as `name@version` (`~/.fool/packages/shapes@1.4.2`, `shapes@2.0.0`); a plain `name` folder is one more candidate.
The key in `[dependencies]` is the package's name: the folder's own `[package] name` (or, without one, its folder name)
must match it, else resolution reports both names (`L0097`); a misnamed copy in `packages/` or a collection is passed over
with a warning.

Installed packages are not scanned up front: a package's sources are read only when something imports it (its
`fool.toml` is read during resolution, below). That holds for a `packages` folder or a collection inside the project
folder too: it is never checked as the project's own code. `foolc --show-packages` (with `--project`, `--build` or a
file) prints each project's settings, where every
dependency resolves, and the resolved version of every package in the graph.

### Versions and resolution

A version is `MAJOR.MINOR.PATCH`, plain non-negative numbers without leading zeros; missing parts are 0 (`1.4` is
`1.4.0`). A package's version comes from `[package] version` in its own `fool.toml`, else from the `@version` of its folder
name (both given and different is an error). Pre-release tags (`1.0.0-beta`) are not supported yet.

A dependency's `version` is a requirement:

| Written            | Accepts                                  | Example                              |
|--------------------|------------------------------------------|--------------------------------------|
| `*` or nothing     | any version                              |                                      |
| `1`, `1.4`, `1.4.2`| versions starting with those parts       | `1.4` = `>=1.4.0, <1.5.0`            |
| `1.*`, `1.4.*`     | the same, written as a wildcard          |                                      |
| `=1.4.2`           | exactly that version                     | `=1.4` = `1.4.0` only                |
| `^1.4.2`           | compatible: same first non-zero part     | `^1.4.2` = `>=1.4.2, <2.0.0`; `^0.3.1` = `>=0.3.1, <0.4.0`; `^0.0.3` = `=0.0.3` |
| `~1.4.2`           | same major and minor (or major, for `~1`)| `~1.4.2` = `>=1.4.2, <1.5.0`         |
| `>=1.2, <2`        | comparators (`>`, `>=`, `<`, `<=`, `=`), all of which must hold | `>=1.2.0, <1.9`  |
| `^1.4 \|\| ^2.0`     | either requirement (alternatives)        | `1 \|\| 3` accepts `1.2.0` and `3.0.1`, not `2.0.0` |
| `^1.0.0-beta`      | a pre-release and what follows it        | accepts `1.0.0-beta.3`, `1.0.0`, `1.4.0`; not `1.0.0-alpha`, not `1.0.1-beta` |

A plain number is a prefix, as before: `1` accepts `1.9.0` but not `10.0.0`, and `1.4` does not accept `1.5.0`. A package
with no version at all accepts any requirement, but a versioned candidate is always preferred to it. A requirement that
cannot be read is an error at its line in `fool.toml`.

Package facts (`@version`, `@info`, `@feature`, `@option`, `@has`) are not part of the `--cache` key of a file: a cached
file holds its parse tree with every `@if` branch, the facts choose a branch after it is loaded, and compiled objects are
cached under the hash of their IR. A changed dependency version or feature therefore never reuses a stale result.

**Pre-releases and build metadata** follow SemVer 2.0. A version may end in a pre-release (`1.0.0-beta.2`) and build
metadata (`1.0.0+git.9fceb02`); both need all three numbers. A pre-release comes before its release, and its parts compare
as numbers when both are numbers, numbers before words, words by their letters: `1.0.0-alpha < 1.0.0-alpha.1 <
1.0.0-beta < 1.0.0-beta.2 < 1.0.0-beta.11 < 1.0.0-rc.1 < 1.0.0`. A requirement accepts a pre-release only when one of its
comparisons names a pre-release of the same `MAJOR.MINOR.PATCH`, so `^1.0` and `*` never pick one by surprise. Build
metadata is kept and shown (`--show-packages`, `fool.lock`) and never compared: `1.0.0+a` and `1.0.0+b` are the same version.

**Minimum foolc.** `[package] fool = ">=0.3"` is a requirement on the compiler. A project whose requirement this foolc does
not meet stops at once with the version it needs (L0105), before anything else it could not read; an installed package
copy that needs a newer foolc is skipped while resolving, with a warning, so an older compatible copy is chosen instead.

**Retracted versions.** `[package] retract = ["1.4.0", ">=1.5.0, <1.5.3"]` marks bad releases (checked as `L0108`). The newest
version of a package decides (a release takes precedence over a pre-release above it; when only pre-releases exist, the newest
pre-release decides). New resolutions skip retracted versions; an existing `fool.lock` (or an explicit `--precise` pin) keeps
working with a warning saying which version retracted it and how to move off it (`foolc --update-lock=<name>`). A registry
`yanked` flag will follow the same rule.

**Kinds of dependencies.** `[dependencies]` are what the package's code imports. `[dev-dependencies]` are resolved only
for the projects being compiled, never for their dependents, and only files outside `src/` and `lib/` (tests, examples,
benchmarks) may import them: a `src/` file that does is told to move the dependency to `[dependencies]`. `[build-dependencies]`
are programs for build steps: their steps run first, for the machine that builds, their `[link]` stays out of the program,
and `{tool:name}` in a step is the folder where their steps put what they made (the package folder when it has no steps).
A dependency with `os` or `arch` is absent when building for another system, and an `optional` one until a feature turns it
on. A dependency for another system is still chosen and locked (so `fool.lock` is the same on every machine); an optional
one that is off is not. An absent dependency is not built or linked, `@has("name")` is false, and importing it is an error
that says why (`it is only for windows (this build is for linux)`). `--show-packages` marks each kind, and `fool.lock` records how the
project reaches a package when it is not through `[dependencies]` (`kinds = ["dev"]`).

**One version per package.** The packages of a program form one graph: every project being compiled (the project of each
`-I` root, or of the entry file) is a root, and each package's own `[dependencies]` are its edges. Every package gets
exactly one version for the whole graph, because two versions of one package would declare the same modules. The
resolver chooses, for each package, a candidate that satisfies the requirement of **every** dependant:

- The candidates of a package are its folders `name` and `name@version` in the folders of packages of the root projects
  (`packages`, then each collection, in order), then in those of the packages that depend on it. A `path = ".."` in a
  dependant's `fool.toml` makes that folder the only candidate; two different paths for one package are a conflict.
- Candidates are tried best first: the version recorded in `fool.lock` (below), then the highest version, then the
  first folder in search order, then unversioned folders. Choosing a version brings in its own dependencies; when a
  later requirement rules out an earlier choice, the resolver goes back and tries the next candidate (backtracking,
  bounded to 100 000 steps).
- A package that nothing declares but a file still imports with `@pack:` is found the old way, first match in search
  order, without a version check.

**Conflicts** name every dependant with the chain that leads to it from a root, and what is installed:

```text
app/fool.toml:6:1: error: no version of package 'shapes' satisfies every dependant
    diamond-app requires shapes '1'
    diamond-app -> left 1.0.0 requires shapes '^1.2'
    diamond-app -> right 2.1.0 requires shapes '2'
  installed: 1.4.0 in 'app/packages/shapes', 2.0.0 in '~/.fool/packages/shapes@2.0.0'
```

The error is reported at the root's dependency that leads to the package (and, if a file imports the package, again
as the reason of that `unresolved import`). With one dependant and one candidate the message stays short:
`package 'shapes' 1.2.0 in 'packages/shapes' does not satisfy the required version '2'`. A package found nowhere is
`package 'x' is not installed (expected in ...)`, listing the folders searched.

**Git dependencies.** `kit = { git = "<url>", tag = "v1.4.0" }` (or `branch = "main"`, or `rev = "<commit hash>"`; at most
one of the three) is fetched by `fool install` (`fool i`) with the system `git`; `foolc` never downloads. The package goes
into the first of the `[packages]` collections as `name@version`, or into `packages/` with `[packages] install = "local"` or
when no collection is set. `fool.lock` records the commit and what it was fetched for (`ref`): later installs keep that
commit until `fool update` or until fool.toml asks for another tag, branch or rev. `fool` replaces an unchanged checkout
that it made (from any URL), and never deletes a folder installed by hand or a checkout with changes or commits of your own.
Dependencies of other systems are fetched too, since `fool.lock` covers every system; an optional one only when a feature can
turn it on (of the project: its default features and those of its profiles). A relative `git = "../kit"` starts at the folder
of `fool.toml`. When two packages ask for different commits of one dependency, `fool install` names both, and the project's own
`[dependencies]` entry decides. The name of a git dependency holds letters,
digits, `_` and `-`, and the fetched package's own name must match it. If the system `git` is missing, `fool install` names
it and tells you to install Git; an unknown tag, branch or commit and an unreachable repository each say which ref or URL
failed.

**`fool.lock`.** Next to a root project's `fool.toml`, `foolc` keeps `fool.lock`, a TOML file recording what was resolved
for that project: every package it reaches, with its version, where it came from, the git URL and commit of a git
dependency (read from the installed checkout's `.git`, without running git), and the names of its own dependencies.
Commit it with `fool.toml`: everyone who builds the project then gets the same versions as long as they are installed.

```toml
# fool.lock: the package versions foolc resolved for this project. Written by foolc; commit it with fool.toml.
lock-version = 1

[package.shapes]
version = "1.4.0"
source = "installed"                 # "installed", "path" (with path = "..") or "git"
dependencies = []

[package.remote]
version = "0.4.0"
source = "git"
git = "https://example.com/r.git"
commit = "9fceb02d0ae598e95dc970b74767f19372d61af8"
dependencies = ["shapes"]
```

- It is **read** on every run, and a locked version is preferred as long as it is installed and still satisfies every
  requirement. A locked git commit that differs from the installed checkout's is a warning.
- It is **written** after a resolution without errors when its content would change (a dependency added, removed or
  re-resolved because `fool.toml` changed or a locked version is no longer installed), and only for a project that
  declares dependencies or already has a `fool.lock`. Folder paths of collections are never recorded, so the file does
  not depend on the machine.
- `--locked` never writes it: a resolution that differs from it (or a missing `fool.lock`) is an error, for CI.
- When a locked version cannot be kept, a note says why before the lock changes (or before `--locked` refuses):
  `note: fool.lock had shapes 1.2.0, which does not satisfy '2' required by app: it is now 2.0.0`, or `..., which is not
  installed: ...`.
- `--update-lock` ignores the recorded versions, picks the highest compatible ones and writes the result. Together with
  `--locked` it writes nothing and checks that a fresh resolution gives exactly what `fool.lock` records.
- `--update-lock=kit,shapes` updates only those packages: they get the highest compatible versions, a package moves with
  them only when it must, and every other locked version is kept. `--precise 1.4.2` (with one package) picks the version.
  Each change is printed: `note: updated kit 1.4.0 -> 1.5.1`, `note: updated shapes 2.0.0 -> 2.1.0 (required by kit)`.
- **Checksums.** Every package that is not a `path` dependency gets `checksum = "sha256:..."`: a hash of its file paths and
  contents, without `.git` and `.fool_build`, with line ends read as LF (a checkout that turns them into CRLF is not a
  change). Each run compares the installed copy with it; a copy that differs (edited, or another copy with the same version)
  stops the build with L0107, naming the changed, added and removed files when this machine saw the locked copy.
  `--update-lock=<package>` accepts the change. The files' hashes are kept in `.fool_build/checksums/` and reused while a
  file's time and size are unchanged, so an unchanged copy is not read again. A `fool.lock` written before checksums is still
  valid under `--locked`, and gains them the next time it is written.
- Only the roots' lock files count; a package's own `fool.lock` is ignored.

**Overrides from `overwrite.toml`.** A `path` that comes from `overwrite.toml` (`[dependencies] shapes = { path = ".." }`
in a root project) is an override: that folder is the package for the whole graph, whoever depends on it. Requirements
that the override's version does not satisfy are warnings, not errors (`override of 'shapes' (2.0.0) does not satisfy
'1' required by app -> left 1.0.0; using it anyway`), since the point is to try a local copy. An override is personal, so
it is not written to `fool.lock`: the package keeps the entry it had there. A requirement changed in `overwrite.toml`
(`shapes = "2"`) is just a requirement, and collections added there are just more candidates.

### Build steps and linking: `[build]` and `[link]`

`foolc --build` can run the commands a project needs before it links: generate sources, run a `Configure` script, compile a
C library with `make`. They are written in `fool.toml` as **steps**, run in the order they are written unless `after` says
otherwise, and tell the linker what they made. A step runs any program, so `--build` runs steps only when the project allows
them (see "Who may run steps" below):

```toml
[package]
name = "tls-demo"

[build]
out = "vendor-out"                         # where steps put their results; default: .fool_build/<target>/<profile>/out. `{out}` below
allow_steps = true                         # --build may run this project's steps (default: false)
allow_package_steps = ["zlib"]             # and those of these packages ("*": every package); default: none
jobs = 4                                   # steps that run at the same time at most (default: the processor count)
path = ["D:/tools/perl/bin"]               # folders put in front of PATH for every step (better in overwrite.toml)

[build.steps.configure]                    # `perl Configure` writes the Makefile and the headers
run     = ["perl", "Configure", "linux-x86_64", "no-shared", "no-tests"]
cwd     = "vendor/openssl"                 # relative to this file; default: the project folder
env     = { CC = "{clang}" }               # added to the environment of this step only
inputs  = ["vendor/openssl/Configure"]
outputs = ["vendor/openssl/Makefile"]
os      = ["linux", "macos"]               # skip the step elsewhere (linux, macos, windows, freebsd); default: everywhere

[build.steps.openssl]                      # no `after`: waits for the step written before it (configure)
run     = ["make", "-C", "vendor/openssl", "-j{jobs}", "build_libs"]
inputs  = ["vendor/openssl/Makefile"]
outputs = ["vendor/openssl/libssl.a", "vendor/openssl/libcrypto.a"]

[build.steps.shim]
run = ["{clang}", "-c", "native/shim.c", "-I", "vendor/openssl/include", "-o", "{out}/shim.o"]
after   = ["configure"]                    # needs the headers only, so it runs while `make` builds the libraries
inputs  = ["native/shim.c"]
outputs = ["{out}/shim.o"]

[link]
search  = ["vendor/openssl"]               # -L
libs    = ["ssl", "crypto"]                # -l
objects = ["{out}/shim.o"]                 # object files, archives
c_sources = ["native/glue.c"]              # C files compiled with the program
include = ["vendor/openssl/include"]       # -I for those C files
args    = ["-pthread"]                     # passed to clang as they are

[link.windows]                             # the same keys per operating system; added to [link] on that system
libs = ["ws2_32", "crypt32"]
```

- **Who may run steps.** A step is a program from the project or from a package, possibly one fetched from the network, so
  none runs until the project being built allows it:

  | allows | in the project's `fool.toml` or `overwrite.toml` | on the command line |
  |---|---|---|
  | the project's own steps | `[build] allow_steps = true` | `--allow-build-steps`, or `--allow-build-steps=<its [package] name>` |
  | the steps of package `zlib` | `[build] allow_package_steps = ["zlib"]` | `--allow-build-steps=zlib` (several: `=zlib,openssl`) |
  | the steps of every package | `[build] allow_package_steps = ["*"]` | `--allow-build-steps` (also allows the project's) |

  A package is named as it is found: its key in `[dependencies]` (a package used through another package: the key in that
  package's `fool.toml`). Only the project being built decides; the same keys in a package's own `fool.toml` are ignored, so
  a package cannot allow itself. When a project or package has steps for this system that are not allowed, `--build` stops
  before running any step and says how to allow them, against that project's `fool.toml`:
  `the build steps of package 'zlib' (configure, make) did not run: ...`. Steps of another
  `os` need no permission. `--no-build-steps` builds without running any step.
- **No shell.** `run` is the program and its arguments, one array element each, so quoting and spaces never matter and a
  script behaves the same on every system. To use pipes or redirection, run the shell yourself (`["sh", "-c", "..."]`).
  The program is found like a command: a name with a folder is taken from the step's folder; a bare name is searched in the
  `PATH` (on Windows first in the step's folder, and with the extensions of `PATHEXT`). Each step gets its own folder and
  environment, so steps can run at the same time. On Windows a `.bat` or `.cmd` program can only run through `cmd.exe`, which
  would interpret its arguments, so an argument of one may not contain `%`, `!`, `"` or a line break.
- **Placeholders** in `run`, `cwd`, `env` values, `inputs`, `outputs` and the `[link]` lists: `{out}` (the output folder, made
  if missing), `{project}` (the folder of this `fool.toml`), `{clang}` (the clang that links the program), `{os}`, `{arch}`
  and `{target}` (for example `linux`, `x86_64`, `linux-x86_64`; on macOS `{os}` is `macos`, as `os = [...]` writes it, and
  `{target}` starts with `darwin`, as `--target` does), and `{jobs}` (how many steps may run at once: hand it to
  `make -j{jobs}` or `jom /J {jobs}`; the stamp keeps `{jobs}` as written, so another `-j` runs nothing again). `{{` and `}}`
  are literal braces; any other name is an error.
  Relative paths in `inputs`, `outputs`, `objects`, `c_sources`, `include` and `search` are relative to the `fool.toml`.
- **Where results go.** Each target and profile builds into its own folder, `<project>/.fool_build/<target>/<profile>/`, as
  each CMake preset has its own build folder: step results in `out/` (`[build] out` names another folder), stamps in
  `steps/`, and, for `foolc --build` without `-o`, the program in `bin/<package name>`. A package's steps use the package's own
  `.fool_build`, under the profile of the build.
- **Profiles** are the presets: how a build is made, chosen with `foolc --build --profile <name>`. `debug` and `release`
  always exist (`--release` picks `release`; without either, `debug`); `[profiles.<name>]` in `fool.toml` or
  `overwrite.toml` adds one or changes them. A flag on the command line wins over the profile.

  ```toml
  [profiles.fast]
  inherits   = "release"           # start from another profile: debug, release or one declared here
  release    = true                # optimized (-O3); unset: from `inherits`
  debug_info = false               # unset: on when not `release`
  lto        = false               # ThinLTO, which implies `release`
  target     = "linux-x86_64"      # unset: the host
  ```
- **Tools on this machine.** `[build] path` (of the project being built, like `jobs`) puts folders in front of `PATH` for every
  step it runs, its packages' included, and a step's own `path` adds more in front of those. The program is searched there
  too. Where Perl or NASM live is this machine's business, so the place for it is `overwrite.toml`. The stamps record the
  added folders, not the rest of `PATH`, so a change elsewhere in `PATH` runs nothing again.
- **The linker.** Programs link with lld (`lld-link`, `ld.lld` or `ld64.lld`, for the target) when it is beside clang or on the
  `PATH`, and with the platform's linker otherwise. `linker = "system"` in `[link]` (or in `[link.<os>]`, which overrides
  `[link]` for that system) or `--system-linker` picks the platform's linker; `linker = "lld"` is the default. When a project
  and its packages disagree, `"system"` wins. `--lto` needs lld.
- **Up to date.** A step with `outputs` is skipped when every output exists, no input is newer than the oldest output, and
  its command, folder and environment are the same as the last time it ran. This is checked when the step's turn comes,
  after the steps it waits for, so an input they rewrote counts. A step without `outputs` always runs. Stamps and captured
  output (`<step>.stdout`, `<step>.stderr`) are in `<project>/.fool_build/<target>/<profile>/steps/`; delete that folder to force
  every step.
- **Telling the linker.** A step may print lines on its standard output that start with `fool:`; the rest of its output
  is passed through (hidden by `-q`) and the directives are saved with the step, so a skipped step still counts:

  | line | effect |
  |---|---|
  | `fool:link-lib=ssl` | `-lssl` |
  | `fool:link-search=/path` | `-L/path` |
  | `fool:link-object=/path/x.o` | the object or archive is linked |
  | `fool:link-arg=-pthread` | the argument is passed to clang |
  | `fool:c-source=/path/x.c` | the C file is compiled and linked with the program |

  This is how a step that finds a library (`pkg-config --libs`, a `configure` probe) feeds the link.
- **Order.** Steps run when `--build` starts, before any module is read, so a step may generate Fool sources. A project's
  dependencies run first (each package's own steps and `[link]`), then the project's. Within a project a step waits for the
  steps named in its `after`; a step without `after` waits for the step written before it (on this system), so steps written
  without `after` run one after the other in file order. `after = []` waits for nothing. Every name in `after` must be a step
  of the same project that runs on every system the waiting step runs on (a step for all systems cannot wait for a
  `os = "linux"` one), and steps may not wait for each other in a cycle; both are errors in `fool.toml`
  (`build steps wait for each other in a cycle (each runs after the next): a -> b -> a`).
- **At the same time.** Steps whose prerequisites have finished start together, at most `jobs` at once: `-j <n>` (or
  `--jobs <n>`), else `[build] jobs` of the project being built (a package's is ignored), else the number of processors. Each
  step's output and error are captured and printed as one block when it ends, in the order the steps would run one at a time
  (not the order they end), and their `fool:` lines are applied in that order, so the link is the same for any `jobs`. A step
  that fails stops the steps that wait for it (`build step 'make' was not run: it runs after 'configure', which did not
  succeed`); the others still finish, then the build stops: `build step 'openssl' failed (exit status 2): make`.
  `--no-build-steps` skips them all (saved directives are not replayed either), for a build that only checks the Fool side.
- **`[link]` of dependencies.** The libraries, objects and C sources of every package in use are added to the program's;
  `overwrite.toml` can change any of it on this machine (a different `search`, a system `libs` instead of the vendored one).
- **Features.** A package can keep a heavy part optional, as vcpkg's and Cargo's features do: its steps, its link settings
  and the lib files that use them belong to the feature, and a dependent that wants it turns it on.

  ```toml
  # the package (wave)
  [features.tls]
  description = "TLS through OpenSSL"
  requires    = []                         # other features of this package it turns on
  export      = ["tls"]                    # lib files only this feature opens (`tls`, `tls/*`)

  [features.tls.link]                      # used only while the feature is on; [features.tls.link.windows] per system
  include   = ["{out}/openssl/include"]
  c_sources = ["native/tls_shim.c"]

  [build.steps.openssl-build]
  feature = "tls"                          # runs only while the feature is on
  run     = ["make", "-j{jobs}", "build_libs"]

  # a project that uses it
  [dependencies]
  wave = { path = "../wave", features = ["tls"] }
  ```

  `[features] default = ["tls"]` lists the features that are on unless a dependent writes `default_features = false`; a
  project's own defaults are on when it is built. A feature's `requires` names other features of the package (`"fast"`), an
  optional dependency it turns on (`"dep:zlib"`), or a feature of a dependency (`"wave/tls"`, which also turns `wave` on
  when it is optional). A profile may turn features on as well (`[profiles.ci] features = ["tls", "wave/http"]`); features are
  never chosen on the command line.

  A package's features are on for the whole build when any project or package that depends on it asks for them (one set
  per package, so it is built once). While a feature is off, its steps do not run (and need no permission), its link tables
  are not used, and importing one of its files is an error that says how to turn it on:
  `'tls' of the package 'wave' belongs to its feature 'tls', which is off: ...`. Asking for a feature the package does not
  declare is an error that lists the ones it has.
- **Options** are settings of a package that its code reads at compile time, as C++ code reads `-D` defines: a log level, a
  mode, a buffer size. Features choose what is built and linked (and are set in a project or when a package is installed);
  options only change how the code compiles.

  ```toml
  # the package (kit)
  [options.log_level]
  description = "0 = off, 3 = debug"
  default     = 1                      # a bool, an integer or a string; the kind every value must have
  values      = [0, 1, 2, 3]           # optional: the allowed values

  # a project that uses it
  [dependencies]
  kit = { path = "../kit", options = { log_level = 2 } }

  [profiles.release]
  options = { "kit/log_level" = 0, verbose = false }   # `pkg/name` for a package's, a bare name for the project's own
  ```

  ```fool
  pub fn level() -> i32 { return @option("log_level"); }          // the value, typed as its literal would be
  @if (@option("log_level") >= 2) { trace(); }                    // a condition: only the chosen branch is compiled
  @if (@option("mode") == "fast") { ... }                         // text is compared with == / != and a string
  ```

  The spelling without `@` (`option("log_level")`) still works in a condition for one release, with a warning.

  The value is, strongest first: `-D kit/log_level=3` on the command line (a bare `-D log_level=3` is the project's own
  option), the build's profile, the dependents' `options` (two that ask for different values are an error: one copy of the
  package is built), else the default. Code reads the options of its own package only. A build step gets the value as
  `{option:log_level}` (`1` / `0` for a bool), and its stamp records it, so changing the option runs the step again. Every
  value is checked against the declaration: `-D kit/log_level=7` is `the option 'log_level' is one of 0, 1, 2, 3, not 7`.
- **Package facts and `[info]`** let code inspect this package and its direct dependencies at compile time, including inside
  top-level `@if` / `@elif` / `@else` blocks that choose `#import` lines:

  ```toml
  # the dependency (kit)
  [info]
  async_io    = true
  wire_format = 3
  ```

  ```fool
  @if (@version("kit") >= "2.1") {         // semantic MAJOR.MINOR.PATCH comparison
      #import @pack:kit:async;
  } @else {
      #import @pack:kit:blocking;
  }
  @if (@version("kit") ~ "^2.1") { ... }   // requirement matching (`~`)
  @if (@has("kit") && @feature("kit", "tls")) { ... }
  @if (@info("kit", "async_io")) { ... }
  @if (@option("kit", "log_level") >= 2) { ... }
  @if (@version() >= "1.0") { ... }        // this package's own version
  const BUILT_WITH: StringView = @version("kit");   // the same spelling gives the value
  ```

  The queries are intrinsics, written with `@` as a condition and as a value, so they never meet the program's own names: a
  `constx fn version(...)` stays an ordinary function.

  `[info]` accepts bool, integer and string values with identifier-like keys (`L0104`). Only direct dependencies may be
  queried; unknown names list what is declared, and querying `@version`/`@info`/`@feature`/`@option` on an absent optional
  dependency is an error (guard with `@has("name")`). In a top-level `@if` that controls `#import` lines, only `@version`,
  `@info`, `@has`, `@feature`, `@option`, `def`, `#params`, `os` and `arch` are allowed. A condition on package facts alone is
  decided before imports are read, so the other branches' imports are never loaded; one that uses `def` or `#params` is
  decided per import's template arguments, so all its branches' imports are loaded. Build step stamps include direct
  dependencies' versions, `[info]`, enabled features and options so changing them re-runs dependent steps.

A `build.fl` written in Fool itself (a script in the language, run by the compiler) is planned for after the standard library
builds; the steps above stay its fallback and need nothing but the system's tools.

### Visibility: `pub`

A function, variable, constant, class, struct, enum, interface, ruleset or blueprint is **private to its file** unless it is
written `pub`:

```fool
pub fn area(w: i32, h: i32) -> i32 { return w * h; }   // other files may call it
fn helper() -> i32 { return 3; }                       // this file only
pub constx LIMIT: i32 = 10;
pub class Counter { ... }
```

- **Wider than a file, narrower than `pub`.** Two more keywords sit between private and `pub`:

  | Written | Usable in |
  |---|---|
  | nothing | its file unit (below) |
  | `mod` | every file (and part) of its module |
  | `pkg` | every module of its package: the local project is one package, each installed package another |
  | `pub` | every module that imports it |

  ```fool
  mod fn helper() -> i32 { return 1; }        // the other files of this module
  pkg fn shared() -> i32 { return 2; }        // the other modules of this package, never an installed package's users
  pkg namespace geo { fn twice(x: i32) -> i32 { return x * 2; } }   // the namespace's members are `pkg`
  pkg macro triple(x: expr) -> expr { $x * 3 }
  ```

  A declaration has one of them; `pub pkg` is an error. They apply to functions, constants, globals, types, namespaces (passed
  on to the members) and macros. Using one out of reach names the keyword: `function 'area_pkg' is visible only in its package
  (it is written `pkg`); declare it `pub` to use it from another package`. An import is re-exported only by `pub #import`;
  `pkg #import` and `mod #import` are errors.
- **Privacy unit.** Files with the same name stem form one unit and see each other's private declarations:
  `store.fo`, `store.fl` and `store@linux.fex` (a platform suffix does not change the stem). A different stem is a
  different file, even inside the same module.
- **Interface and definition.** `pub` on a declaration covers its definition: `pub fn make() -> Counter;` in `store.fo`
  makes the `fn make() -> Counter { ... }` in `store.fl` public; you do not repeat it.
- **Members.** This is the difference between a class and a struct:
  - the fields and methods of a **class** are private unless each is written `pub` inside the body (`pub n: i32;`,
    `pub fn bump(this &self);`);
  - those of a **struct** are public unless each is written `priv` (`priv len: usize;`, `priv fn grow(this &self);`);
  - in either, a member written `mod` (`mod tag: i32;`, `mod fn label(this &const self) -> i32;`) is usable in **every file of
    the module** and in no other module, and one written `pkg` (`pkg size: i32;`) in **every module of the package**.

  A member has one of these keywords; the one that restates the default (`priv` in a class, `pub` in a struct) is accepted and
  changes nothing. A private member is usable anywhere in **its type's file unit**: the type's own code and any other code of
  `store.fo`, `store.fl` and `store@linux.fex`, free functions included (`fn value_of(t: &const Token) -> i32 { return t.id; }`
  in `store.fl` is fine). Outside the unit it is closed (write it `mod` or `pkg`, or offer it through a `pkg interface`), and a derived type in another unit reaches its base's
  private members only through the base's public methods. The check follows any path to the member (`a.b.id`, `make().id`,
  `(*p).id`). The base field `super` is always private to the type's own code, and a type with constructors or a destructor is
  built with a `{ ... }` literal only by its own code.
- `pub` on the type (`pub class`, `pub struct`) only lets other files name it; it does not change its members' visibility. This
  is unlike `pub namespace`, which makes every member public (next section). Enum variants follow their enum; the functions of
  an interface or blueprint follow it.
- **A member is never more visible than its type.** The keyword on a member is a ceiling the type's own keyword lowers: a `pub`
  field or method of a `pkg class` is usable only inside the package, of a `mod class` only inside the module, and of a class
  without `pub` only in its file unit, even when a `pub` function hands out a value of the type
  (`field 'value' of 'Hidden' is visible only in its package, because the class 'Hidden' is written `pkg``).
- **The functions of an interface** are members like any other, but at least as visible as the interface: those of a `pub interface`
  are `pub`, those of a `pkg interface` may be `pkg`. A type can therefore offer a narrow set of internal operations with a
  `pkg interface` in its header. A less visible one is an error (`'open' of 'Door' is less visible than the interface 'Open' that
  declares it: write 'pub fn open'`).
- A use of a private name from another unit is an error that names the file and points at the declaration
  (`function 'helper' is private to 'store.fo'; declare it `pub` to use it from another file`,
  `field 'id' of 'Token' is private to 'store.fo'; ...`, `field 'tag' of 'Token' is visible only in its module 'app:data'`).

### Namespaces

A `namespace` groups functions and constants under a name. Its members are reached as `name::item`:

```fool
pub namespace geo {
    constx UNIT: i32 = 1;

    fn area(w: i32, h: i32) -> i32 { return w * h * UNIT; }   // siblings are used by their plain name

    namespace inner {                                          // namespaces nest: geo::inner::...
        fn perimeter(w: i32, h: i32) -> i32 { return 2 * (w + h) * UNIT; }
    }
}

fn run() -> i32 { return geo::area(2, 3) + geo::inner::perimeter(1, 2); }
```

- `pub namespace` makes **every** member public (including those of nested namespaces); a plain `namespace` keeps its
  members private to the file unless a member is itself written `pub`.
- A namespace can hold functions, constants and variables, and nested namespaces. Types (classes, enums, ...) cannot be
  declared inside one yet.
- The functions are defined inside the block: `fn geo::area(...)` outside it is an error. Bodies live in `.fl` files, as for
  any function.
- A bare name inside a namespace finds the namespace's own members first, then those of the enclosing namespaces, then the
  file's top level.
- After `#import shapes;`, a namespace of that file is used as `geo::area(...)` or `shapes::geo::area(...)`.

---

## 4. Types

### Primitive types

| Type | Meaning |
| :--- | :--- |
| `i8 i16 i32 i64 i128` | signed integers |
| `u8 u16 u32 u64 u128` | unsigned integers (`u8` is a byte: raw data, never text) |
| `char8` | one UTF-8 code unit: the element of text (`String`, `StringView`, C strings) |
| `char` | one Unicode scalar value (U+0000..U+10FFFF without the surrogates), 32 bits wide |
| `isize usize` | pointer-sized integers (width from `--target`) |
| `f32 f64` | IEEE floats |
| `bool` | `true` / `false` |
| `void` | no value (a function that returns nothing) |

An unannotated integer literal is the first of `i32`, `i64`, `u64` and `u128` that holds it, a float literal is `f64`; a literal
adapts to the type its context asks for (`var byte: u8 = 7;`, `scale: f32 = 3`), and must be in its range there: `take(300)` for a
`u8` parameter, `level = -129` for an `i8` and `-1` for any unsigned type are errors, as in a declaration
(`tests/negative/literal_range.fo`).

`i128` and `u128` are 16 bytes, aligned to 16 (as in C's `__int128` on clang and GCC). Literals go up to 2^128 - 1
(`340282366920938463463374607431768211455`, or 32 hex digits), and one above 2^64 - 1 fits only them. Constants are computed in
128 bits; a literal operand still takes the type of the other one, so write `(1 as u128) << 100`, not `1 << 100`. Most machines have
no 128-bit division or conversion to and from floats, so those operations call LLVM's runtime routines (`__udivti3`, `__floattidf`,
...); foolc links them (compiler-rt on Windows, the system's runtime elsewhere), and only the ones a program uses. They format,
parse (`Parse::toU128`, `toI128`; `Input::readU128`, `readI128`), hash and compare like the other integers. C has no standard
128-bit type and MSVC none at all, so do not pass them to C functions on Windows. `f128` is a reserved name for a 128-bit float,
which Fool does not have yet.

`char8` and `char` are types of their own, not integers, even though they have the size of `u8` and `u32`: text is not bytes, and a
byte is not a character, so a function that wants one cannot be called with the other by accident. There is no implicit conversion
between a character type and an integer, or between `char8` and `char`; write `as` (`c as u32`, `233 as char`, `scalar as char8`).
Characters of the same type compare (`==`, `!=`, `<`, `<=`, `>`, `>=`), and nothing else is defined on them: do arithmetic on the
integer behind them (`(c as u32) - ('0' as u32)`). A `char` literal that is a surrogate or above U+10FFFF, and a `char8` literal above
0x7F, are errors; `as` does not check (it is the way to build any value on purpose, as `Utf8::isScalar` tests). Raw memory, files
and sockets work with `u8` (`Span<u8>`, `Vec<u8>`, `File::read`), and text with `char8` (`String::push(unit: char8)`, `StringView.bytes`,
`asCStr() -> *const char8`); `@reinterpret_cast` moves between them where bytes become text.

A type name must name something: a primitive, a class, struct, enum, interface, ruleset or blueprint of this module or an imported one, or
a type parameter in scope. Anything else is `unknown type 'Name'`. (Checking one file on its own, `foolc file.fl`, loads what it imports and
its unit's `.fo` / `.fl`, as `--build` does. A file with no imports, and a platform file for another target (`ffi@darwin.fex`
checked for linux), are checked alone, and this error then waits for `foolc --project` or `--build`.)

### Views: pointers and references

| Spelling | Meaning |
| :--- | :--- |
| `*T` / `*const T` | pointer to `T`, writable / read-only |
| `&T` / `&const T` | reference to `T`, writable / read-only |
| `this &self` / `this &const self` | receiver that may / may not change the object (C++'s `f()` / `f() const`) |

A class may declare one method name twice as a **const pair**, once `this &self` and once `this &const self`, with the same
parameters (C++'s `begin()` / `begin() const`). The call picks by the object's constness: a writable object gets the `this &self`
method, and a `const` binding, a `&const` / `*const` view or a `this &const self` method gets the other one. Both write their
receiver where they are defined, so it is clear which is which:

```fool
pub fn begin(this &self) -> Iter<T>;              // `v.begin()` of a writable `v`
pub fn begin(this &const self) -> ConstIter<T>;   // of a `const v` or through `&const`: the read-only walk
```

Any other method name declared twice is a duplicate. Errors and the HIR name the `&const` one `begin const`.

Fool follows Rust's model with `mut` dropped (it only marks a field that changes through a const object, see Classes): everything is writable unless `const` says otherwise, and `const` is
written **after** the `*` or `&` it restricts (`*const T`, `&const T`; the C++ order `const* T` / `const& T` is a syntax
error that names the fix). `.` reaches a member through a value or a reference alike (`r.x`), so changing a variable from
`T` to `&T` does not change the code using it. A **pointer** is always dereferenced where it is used: `(*p).x`, `(*p).len()`;
`p.x` on a pointer is an error (there is no `->`), so every dereference, and with it every possible null or dangling pointer,
is visible in the code. `*p` dereferences, `&x` takes an address.

A pointer has two independent constnesses, and each is written where it belongs:

| Declaration | `*p = ..` (write the pointee) | `p = ..` (repoint) |
| :--- | :--- | :--- |
| `var p: *T` | allowed | allowed |
| `const p: *T` (const address) | allowed | error |
| `var p: *const T` (const pointee) | error | allowed |
| `const p: *const T` | error | error |

The pointee's `const` belongs to the type; the address's `const` belongs to the binding, because the address is the
variable's own value. A parameter is a `var` unless it is written `const p: *T`. The same holds for references and
for values: `const v: Point` makes `v` and every field of it read-only, `const r: &Point` writes through `r` but
never rebinds it, and `var r: &const Point` does the opposite.

- **Transitive.** `const` covers everything reachable through the view: with `c: &const Holder`, neither `c.n = ..` nor
  `*c.p = ..` is allowed, and a `this &self` method cannot be called on a `&const`. Because of that `*const *T` and
  `*const *const T` mean the same thing: a pointer to a pointer is read-only all the way down.
- **Conversions.** `const` can be added to a view (`*T` to `*const T`) but never removed implicitly, and `&T` and `*T`
  convert to each other. Only the outermost view changes implicitly: `*T` to `*const T` is fine, but `**T` to
  `**const T` needs `@reinterpret_cast<**const T>(x)`, because the pointee type changes.
- **Pointer arithmetic** (pointers only, as in C): `p + n` and `p - n` move by `n` elements of `T` (`n` of any integer type;
  `p + 1` of a `*u64` is 8 bytes on), `p += n` and `p -= n` move a pointer variable, and `p - q` is the number of elements
  between two pointers to one type, an `isize`. `*(p + n)` is `p[n]`. The pointer comes first (`n + p` is an error), `*void`
  has no size (cast to `*u8` to count bytes), and a reference never moves (it names one object). Nothing checks that the
  result stays inside the block.
- **Nullable.** `*const T?` is a nullable read-only pointer: the `?` covers the whole type.
- **Error messages** print types in this spelling (`cannot convert '*const i32' to '*i32' (discards const)`).

### `@noalias`: a promise that views do not overlap

Aliasing is allowed by default (in-place work, `memmove`, intrusive lists, allocators, MMIO). A function that needs the
optimizer to assume two views are separate says so on the parameter:

```fool
fn copy(@noalias(n) dst: *u8, @noalias(n) src: *const u8, n: usize);
fn add(@noalias this &self, @noalias other: &const Counter);
```

- **The promise.** While the function runs, memory reached through a `@noalias` parameter and written by anyone is reached
  only through that parameter. Two views that are both read-only may overlap. A broken promise is undefined behavior.
- **Extent.** `@noalias` covers one element (one `T` for `*T` / `&T`); `@noalias(n)` covers `n` elements, where `n` is a
  number or an integer parameter.
- **Checks.** A debug build aborts when a `@noalias` parameter's extent overlaps another pointer or reference parameter's.
  Only those extents are compared: memory reached through fields, globals or further pointers is not checked. A release
  build checks nothing. `--check-borrow` rejects the overlaps it can see in safe code, but it accepts some (two copies of one
  pointer, a global passed by reference), so it does not prove the promise.
- **Where.** On `*T` and `&T` parameters and on `this`, written on the declaration or the definition. It is ignored on
  `async` functions and on `@extern` declarations. Do not use it on a function that also works in place.

### `--null-check`: no null behind a reference

A pointer may be null; a reference is assumed not to be. `--null-check` (off by default, debug and release builds,
dependencies and `std` included) aborts where a null pointer would become a reference: `*T` converted to `&T`, `&*p`,
`&(*p).field` and `&p[i]`. It does not check an uninitialized `var r: &T;`, a reference returned by an `@extern` function,
or memory reinterpreted as a type that holds references.

### Optionals: `T?`

A value that may be absent. `null` is the empty value, and only an optional can hold it. `T` converts to `T?`, never
back. The compiler narrows an optional to its value after `if (a)`, `a != null`, an early `return` in
`if (a == null)`, inside `&&` / `||`, in a loop condition's body, and after assigning a plain value; see the README
section on optionals for the full list. A narrowed optional is the value it holds, in place: `opt.method()`, `opt.field = x`
and `&opt` (where a `&T` is wanted) reach that value, not a copy. `*T?` is a nullable pointer and `&T?` a nullable reference; a
pointer or reference to an optional is written `*(T?)` / `&(T?)`. `T??` is rejected.

A variable *escapes* once its address is taken while it may be null (`&a` is then a `&(T?)`; once narrowed, `&a` is a `&T` to the
value, through which no one can empty it) or a lambda captures it (captures are by reference). From then on, any
call, `await`, `@ptr_write` or write through a pointer or reference ends its narrowing, because that code may have set it back
to null: check it again afterwards. A variable that never escapes keeps its narrowing across calls. Where the programmer knows
better, `@unsafe_narrowed var a: T? = ...;` keeps the narrowing anyway (only on optional locals); like `@unsafe_sendable`, it is
a promise the compiler does not check.

### Function types

`fn(i32, f32) -> bool` is the type of a function value; `fn()` takes and returns nothing.

`@extern("C") fn(*u8) -> u32` is a C function pointer: one address, no environment, the type to pass to a C function that
calls back (`qsort`, `CreateThread`) or to call a pointer C gave you (`connect_ex(sock, ...)`). A named, non-generic function
with the same parameters and result converts to it; a lambda or a Fool function value does not (it carries an environment), and
a C function pointer does not convert back to a Fool function value. Its parameters and result are integers, floats, pointers
or other C function pointers (not `bool`, whose C size may differ, and nothing by value). `(@extern("C") fn(i64) -> i64)?` is
one pointer, null when absent.

### Tuples: `(A, B)`

A tuple is a fixed group of values of their own types, written in parentheses with commas: the type `(i64, String)`, the value
`(17, name)`. One element needs a comma (`(i32,)`, `(5,)`); `(x)` is `x` in parentheses. Elements are named by position, `t.0`,
`t.1` (`t.0.1` reaches into a nested tuple), and are read and written like fields.

```fool
fn divmod(a: i64, b: i64) -> (i64, i64) { return (a / b, a % b); }

var r = divmod(17, 5);              // (i64, i64)
var t: (u8, u64, u8) = (1, 2, 3);   // a written tuple takes the element types of its place
t.2 = 9;
var pairs: Vec<(i32, StringView)> = {};
```

- **Same elements, same type:** tuple types are structural, so `(i32, f64)` is one type in every module and every generic
  instance (`fn swap<A, B>(p: (A, B)) -> (B, A)` infers `A` and `B` from a tuple argument).
- **Layout:** the elements are placed largest alignment first, keeping the written order among equals, so `(u8, u64, u8)` takes
  16 bytes, not C's 24. The rule depends only on the element types, so separately built modules agree on it.
- **`@c(A, B)`** is the tuple laid out in C's written order (`@c(u8, u64, u8)` is 24 bytes, like `struct { uint8_t; uint64_t;
  uint8_t; }`): for memory a C function reads through a pointer, an array or a field. It is a different type from `(A, B)`; a
  written tuple becomes either.
- Dropping a tuple drops its elements that need it, in written order. A part that needs dropping is moved out only by a
  structured binding (`var (s, n) = pair;`), not by `var s = pair.0;`.
- Not yet: the empty tuple `()`, `==` / `<` / hashing of tuples, `f(t...)` and `(a..., b...)`, `(a, b) = f();`.

### Arrays: `[T; N]`

An array is `N` values of one type `T`, side by side in memory, as in C: `[u8; 64]`, `[[i32; 4]; 3]` (3 rows of 4). `N` is a
constant: a literal, a `constx`, or arithmetic on them, and at least 1. The array is a value: assigning or passing it copies all of it,
so pass `&a` or `&const a` to share one.

```fool
var a: [i32; 4] = { 1, 2, 3, 4 };     // braces give every element, in order
var zeros: [u8; 16] = {};             // `{}`: all zeros
var buf: [u8; 4096];                  // no value: not initialized (no cost), like a C array
var grid: [[i32; 4]; 3] = { { 1, 2, 3, 4 }, { 5, 6, 7, 8 }, { 9, 10, 11, 12 } };
grid[1][2] = 70;
```

`a[i]` is always checked: a constant index past the end is a compile error, any other is checked when the program runs, which
stops with `file:line:column: index out of bounds (the array holds N)`. The optimizer drops the check where it can prove the index
fits (a loop to `a.len()`, `i & 15` on 16 elements). `a.len()` is `N`; `a.asSpan()` is a `Span<T>` over the elements; `a.iter()` and
`a.constIter()` walk them, so `for (x in a)` works. An array converts to no other type: a different length, a different element
(`[u8; N]` and `[char8; N]` are apart) or a pointer (take `a.data()` or `a.asSpan()`). Elements that need a destructor are not
supported yet.

`a.data()` is the address of the first element: `*T`, or `*const T` for a read-only array (a `const` variable, or one reached
through `&const`). That is how an array goes to C, which never passes one by value: an `int a[16]` parameter is an `int*`, so an
`@extern("C")` function (or C function pointer) with an array parameter or result is an error that says so. Inside a struct an
array keeps C's layout, so a C struct such as `struct { char name[14]; int id; }` is a Fool struct with a `[u8; 14]` field.

A module-level `const` array or tuple whose elements are literals (nested arrays and tuples too) is program data, like a string
literal: `const ROUND: [u32; 64] = { 0x428a2f98, ... };` costs nothing at start-up. With other values it is computed before
`main`.

### Vectors: `Simd<T, N>` and `Mask<N>`

`Simd<T, N>` is `N` lanes of `T` (an integer up to 64 bits, `f32` or `f64`; `N` is 2, 4, 8, 16, 32 or 64) whose operators
work on all lanes at once and become vector instructions. In memory it is `[T; N]`: braces fill it, `v[i]` reads and writes a
lane (bounds-checked), `v.len()` is `N`. It is a different type from the array. `Simd` and `Mask` before a `<` are reserved.

```fool
var a: Simd<u32, 4> = { 1, 2, 3, 4 };
const b = 10 as u32 as Simd<u32, 4>;       // every lane 10
const c = (a + b).rotateLeft(7) ^ a;
const m: Mask<4> = c.gt(100);
const d = m.select(a, b);                   // lane i: a[i] where m[i], else b[i]
const total: u32 = d.reduceAdd();
const p = @reinterpret_cast<*Simd<u32, 4>>(words);   // load `*p`, store `*p = d`
```

| Operation | Lanes |
| :--- | :--- |
| `+ - *` | integers (they **wrap in every build**, with no overflow check) and floats |
| `/` | floats |
| `& \| ^ ~` | integers and masks |
| `<< >>` | integers; the amount is taken modulo the width |
| `.rotateLeft(k)` | integers |
| `.eq .ne .lt .le .gt .ge` | numbers; the result is a `Mask<N>` (`==` and `<` are errors) |
| `.reduceAdd() .reduceMin() .reduceMax()` | numbers |
| `.reduceAnd() .reduceOr() .reduceXor()` | integers |
| `.rotateLanes(k)` | numbers; `k` is a literal, lane `i` of the result is lane `(i + k) % N` |
| `.any() .all() .select(x, y)` | masks |

A single number of the lane type on the right of an operator or a comparison is used for every lane (`a + 1`); on the left it
is not (`1 + a` is an error). A `Simd` is passed and returned like an array and cannot cross `@extern("C")`.

Loading through a pointer assumes the lane type's alignment, so a `*u8` cast to `*Simd<u32, 4>` needs an address aligned to 4.

### Classes, structs and enums

```fool
struct Vec2 {                         // plain data aggregate
    x: f32;
    y: f32;
}

class Counter {                       // fields, then method declarations (bodies live out of the class)
    value: i32;
    step: Vec2?;

    fn bump(this &self, by: i32 = 1) -> i32;
    static fn make(start: i32) -> Counter;   // no receiver: a static function
}

enum Shape {
    Circle(f64),                      // a variant may carry a payload
    Empty,
}
```

- Fields are written `name: Type;` and laid out in declaration order with natural C alignment.
- A field written **`mut`** (`mut lock: Mutex;`, after any visibility word: `pub mut hits: i32;`) stays changeable through a const
  object, like C++'s `mutable`: a `this &const self` method, a `const` binding and a `&const` / `*const` view may assign it, call its
  `this &self` methods and change what it holds (`self.lock.acquire()`, `self.hits += 1`, `self.cache.push(x)`). It is for state
  that is not part of the object's visible value: locks, counters, caches. Only fields are `mut`; every other field stays
  read-only through a const object, including `this &self` methods called on it (`self.items.push(x)` in a `this &const self`
  method is an error). `mut` makes no thread safety by itself: a field shared between threads needs a lock or an atomic.
- A class declares its methods without bodies (in the `.fo`, or at the top of the `.fl`); the definition is outside:
  `fn Counter::bump(this &self, by: i32) -> i32 { ... }`. The two must agree (checked).
- A class has at most one base class (`class Dog: Animal`, see [Inheritance](#inheritance)). Shared behaviour between unrelated classes is expressed with interfaces, and conditions on generic types with rulesets.
- Struct literal: `Vec2 { .x = 1.0, .y = 2.0 }` or `Vec2 { 1.0, 2.0 }` ([Struct literals](#struct-literals)).
- Duplicate fields, variants and definitions are errors.

#### Inheritance

A class can have one base class: `class Dog: Animal { tail: i32; }`, and a generic base is written the same way
(`class Labeled<T>: Crate<T>`). The base object is the first part of the derived one (at offset 0), so:

- A `Dog` has the fields and the methods of an `Animal` as well as its own (`d.legs`, `d.legs_count()`), through any number of levels.
  Member privacy applies as usual: `d.legs` needs `pub legs` in `Animal`, even inside `Dog`'s methods.
- The base is the private field `super` of the derived class (it is declared by `: Animal` and cannot be declared by hand). A constructor
  builds it, `self.super = Animal::make(4, id);`, and the usual rule applies that every field is set. A method that has the same name as a
  base method *shadows* it and says so, `pub shadow fn describe(...)`, and `self.super.describe()` still reaches the base version.
- **`virtual`, `override`, `shadow`, `final`** are written before `fn` of a method in a class body. They are checked, but
  calls stay static until virtual dispatch exists (roadmap B2), so code already says what it will mean:
  - `virtual` opens a method to overriding, only in a class without a base (where the vptr will sit at offset 0);
  - a derived method with the name of a virtual one writes `override` (it stays virtual; `override final` ends the chain), and
    `virtual` there is an error;
  - a derived method with the name of a non-virtual one writes `shadow`; an `override` or a missing `shadow` is an error;
  - nothing may override or hide a `final` method; `shadow` and `override` with nothing to hide or override are errors;
  - structs take none of them (no vtable) except `shadow`, and functions without a receiver take none (a derived class may
    reuse a base's static function name: `Square::create` and `Shape::create`). Outside the derived class's own code the base is
  not reachable by name, only through the conversions below.
- Calls are **static**: the method of the type the compiler sees runs. A `&Animal` that refers to a `Dog` calls `Animal::describe`, not
  `Dog::describe` (there is no virtual dispatch yet; a generic function picks the implementation of a type at its call site).
- `&Dog` and `&const Dog` convert to `&Animal` and `&const Animal` (pointers too), so a function taking the base accepts any derived
  object and changes the very same object. The other way, from a base to a derived reference, is an error.
- A derived object is **not** copied into a base one by accident: `var a: Animal = dog;` is an error that points at the two ways out,
  a reference (`&dog`) or `@slice<Animal>(dog)`, which copies just the base part. Only a base without a destructor can be sliced: such a
  value has one owner, so it is borrowed instead.
- Destructors: the derived destructor runs first, then the base's (the base is a field, and fields drop after the object's own `dtor`).
- Errors: a base that is not a class (an enum, an unknown name), a cycle (`class A: B`, `class B: A`), and a field named `super`.

```fool
class Animal {
    legs: i32;
    pub ctor make(this &out self, legs: i32);
    pub fn legs_count(this &const self) -> i32;
}

class Dog: Animal {
    tail: i32;
    pub ctor puppy(this &out self);
}

impl Dog {
    ctor puppy() {
        self.super = Animal::make(4);
        self.tail = 1;
    }
}

fn legs_of(a: &const Animal) -> i32 { return a.legs_count(); }

fn main() -> i32 {
    var d = Dog::puppy();
    return legs_of(&d) + d.legs_count();     // 8
}
```

#### Enums with numbers

An enum can give its variants numbers and an underlying integer type:

```fool
enum Mode: u8 {
    Read = 2,
    Write = 5,
    Send = 3,
    Rec = 1
}

enum Level { Low, Mid = 10, High, Top }     // Low = 0, Mid = 10, High = 11, Top = 12

const code: u8 = Mode::Read as u8;           // 2
const wide = @static_cast<i64>(Mode::Send);  // 3
```

- `: type` after the name is the underlying type: `i8`..`i64`, `u8`..`u64`, `isize` or `usize`. It is optional; without
  it the values are checked against `i32`.
- A variant without `= value` takes the previous value plus one; the first one is 0. A value is a constant integer
  expression (literals, named constants, `+ - * / % & | ^`, unary `-`, casts), so `Http = BASE + 80` works.
- Every value must fit the underlying type and be **unique** within the enum. A variant that follows the largest value of
  its type must be given a value explicitly.
- A variant that carries a payload may have a value too (`Data(u32) = 7`), but only when the underlying type is written.
- `enum as integer` gives the variant's value. `as` converts like any `as` cast (wrapping if the type is too small);
  `@static_cast` is value-preserving and refuses a target type that cannot hold every variant's value.
- The other direction is **not** allowed: `n as Mode` and `@static_cast<Mode>(n)` are errors, because not every number names
  a variant. An enum whose variants carry payloads cannot be cast to a number at all; use `match`.
- Matching, `==` and `!=` work on the variants and do not depend on the numbers; the values are what the enum becomes
  when it is stored or sent. There is no `Mode::from(n)` yet; it would return an optional value.

### Generics

```fool
fn identity<T>(x: T) -> T { return x; }

class Box<T> {
    item: T;
    fn get(this &const self) -> T;
}
fn Box<T>::get(this &const self) -> T { return self.item; }

var a = identity(3);                  // identity<i32>
var b: Box<i64> = Box<i64> { .item = 6 };
```

Generic functions, classes and their methods are monomorphized: each distinct set of type arguments is compiled
separately. Type arguments are inferred from call arguments and receivers or written explicitly (`Box<i64>::make(6)`,
`zero<i64>()`). A type parameter may have a default type, used when the argument is left out:

```fool
class Holder<T, A = Plain> { value: T; extra: A; }
var h: Holder<i32> = Holder<i32> { .value = 5, .extra = Plain { .marker = 9 } };    // Holder<i32, Plain>
```

A default may name the parameters before it (`B = Vec<A>`) and is spelled in the module that declares the type.

A type parameter that only the **result** names (`fn fresh<T>() -> T requires Default<T>`, a view's `collect<C>() -> C`) is
taken from the type the call's value goes to: a declared variable (`const v: Vec<i32> = r.collect();`), a parameter of a
known type (`total(r.collect())` with `total(v: Vec<i32>)`), a `return` (the function's result type) and an assignment to
an existing variable (`v = r.collect();`).

- The arguments come first: only what they (and the bounds they lead to) leave open is taken from the target, and the target never
  changes what they decided (`const s: String = same(4);` with `fn same<T>(x: T) -> T` is an `i32` that does not convert).
- A target `T?` gives `T` to a result that is not an optional itself (`var o: Vec<i32>? = r.collect();`). A reference or pointer
  target gives nothing to a result that is a value (the call would make a temporary to point at).
- With no typed place (`var x = r.collect();`, an argument to a parameter that is itself a type parameter) it is an error that
  asks for the type: `cannot tell the type argument 'C' of 'collect': give the variable a type ...`, or write the type
  arguments at the call, on a function (`fresh<Seven>()`) or a method (`r.collect<Vec<i32>>()`, the method's own parameters;
  those of its class come from the receiver).
- A target that does not meet the requirements is reported like any other type argument (`const n: i32 = r.collect();`:
  `'collect' can only be called when ...`).
A method called on a value whose type is a type parameter (`key.message()` with `K: HasMessage`) is bound when the generic is
instantiated, to the method of the type argument (a class or struct); the instantiation happens in HIR
lowering. Before that, the body is checked once where it is written, against the bounds of its type parameters: a method
called on a value of a type parameter (a parameter or variable declared `T`, `&T`, ..., or a `self` field of that type), a
field read from it and a function called through it (`T::create()`) must each come from a bound. The bounds are the
parameter's own (`T: Shape`), the `requires` clause of the function (or of its declaration in the class), and the
`@if Ruleset<T>` branches around the code. An interface provides its functions; a ruleset provides the functions it
declares and the methods, functions and fields its requirements use (`c.len()`, `C::create()`, `field C::cap: usize;`) and those of what it requires
(`requires Other<C>;`, `requires Implements<C, Shape>;`); `A || B` provides what both sides provide. A bound that cannot be read this
way (a name that is neither an interface nor a ruleset, the parameter in another argument position) leaves the parameter
unchecked. Operators on such values are still checked only per instance.

```
fn plain<T>(x: &const T) -> i64 { return x.area(); }   // error: no bound of 'T' provides the method 'area'
```

A generic declared in another module is instantiated by the module that calls it, with the declaring module's
own names (its private helpers, variables and types stay usable inside the generic's body); every module that needs an
instance defines its own copy, which the linker merges. Generics of another package are written through its prefix,
the type arguments after the type's or the function's name: `kit::Stack<i32>::of(1)`, `kit::Stack<i32> { .top = 1 }`,
`kit::twice<i64>(2)`, `kit::Opt<i32>::Some(1)`. Constant generic arguments are not done yet.

A **generic enum** (`enum Option<T> { Some(T), None }`) is instantiated like a generic class: `Option<i32>` is its own enum
type. The type arguments come from the written type (`Option<f64>::None`), else from the type the context expects (a
return type, a declared variable, an argument), else from the payload values: `Option::Some(5)` is an `Option<i32>`. A
variant like `Option::None` with nothing to tell `T` is "not lowerable yet" and asks for the type.

### Variadic generics

A function may end its type parameters with a **type pack** `Ts...` and its parameters with a **pack parameter** `args: Ts...`,
which takes any number of values, each of its own type:

```fool
fn total<Ts: Scored...>(items: Ts...) -> i64 {      // every type of the pack implements Scored
    var sum: i64 = 0;
    @for (item in items) { sum = sum + item.score(); }
    return sum;
}

fn count<Ts...>(values: Ts...) -> usize { return @len(values); }
fn tagged<Ts...>(tag: i64, args: Ts...) -> i64 { return tag * 1000 + (count(args...) as i64); }

fn add_all<Rest...>(first: i64, rest: Rest...) -> i64 {
    @if (@len(rest) > 0) { return first + add_all(rest...); } @else { return first; }
}

total(coin, gem, coin);    // total<Coin, Gem, Coin>
count();                   // count<>: an empty pack
```

- The dots follow the name, as in macros: `Ts...` declares the pack, `args: Ts...` takes its values, `args...` passes them on.
  `<Ts...>` has no bound; `<Ts: Bound...>` asks each type of the pack to meet the bound (an interface or a ruleset).
  `requires Cond<Ts>...` (a trailing `...` on a condition about a pack) holds when it holds for every type of the pack.
- The type pack is the last type parameter and the pack parameter the last parameter; a function has at most one of each,
  and only the pack parameter names the type pack. A pack has no default. Types (classes, enums) do not hold packs: that waits
  for a Tuple type.
- A pack is not a value. It is used four ways: `@for (x in args) { ... }` repeats the body once per value, with `x` that value
  and `Ts` its type inside (so `@if IsFloat<Ts>` chooses per value); `@len(args)` (or `@len(Ts)`) is the number of values, a
  `usize` constant of each instance; `args...` as the last argument of a call passes the values on one by one, to fixed
  parameters first and then to the callee's own pack; `args[i]` is one value and `Ts[i]` its type. `@for` is not a loop:
  `break` and `continue` belong to an enclosing loop.
- **Indexing a pack:** `args[0]` is the first value and `Ts[0]` the first type (`fn first<Ts...>(args: Ts...) -> Ts[0] {
  return args[0]; }`). The index is a constant that is not negative (`args[N - 1]` with a `constx N`); the body is checked
  with the pack's type and its bound, as inside `@for`. An instance whose pack is too short is an error naming its length, so
  guard the use with `@if (@len(args) > 0) { ... }`. `Ts[0]` cannot be mistaken for an array type, which is written `[T; N]`;
  inside `@for`, `Ts` is the current type and `Ts[0]` still the first.
- The values after the fixed parameters go to the pack, by position (no labels). A call that passes a pack on takes all its
  arguments by position.
- Like other generics, the body is checked once against the bounds (a value of `@for` has the pack's type), and a copy is made
  per list of argument types (`total<Coin, Gem>`). An `@if` whose condition uses `@len` is chosen per instance, which is how
  first/rest recursion ends; nothing recurses at run time. A pack holds at most 64 values: a call that gives more, or a
  generic whose pack grows on each call (`grow(1, args...)`), stops there with an error.
- A list of values of one type is passed as a `Span<T>` or an `InitList<T>` (`Vec<i32> { 1, 2, 3 }`); `values: i32...` is not
  allowed.

### Interfaces, rulesets and blueprints

Fool has two ways to put rules on types:

- An **interface** is nominal: a set of functions that a type promises by listing the interface in its header, like a base class. It
  is how a type says what it can do, and (later) what a view `&Interface` dispatches through.
- A **ruleset** is structural: a compile-time condition on types that every type meeting it satisfies, with nothing written by
  the type itself (like a C++ concept). It never exists at run time.

```fool
interface Animal {                     // nominal: what a type promises
    fn legs(this &const self) -> i32;
}

ruleset Sized<C> {                     // structural: what C must have
    fn len(this &const self) -> usize; // a function with exactly this signature
}

ruleset Key<T> = Hashable<T> && !IsPointer<T>;   // a combination, with && || !

blueprint VectorMath<SIMD: bool = false> {       // a compile-time template of functions
    fn dotProduct(a: *const f32, b: *const f32, len: usize) -> f32;
}
```

#### Interfaces

A class or struct lists its interfaces after its name, together with its base class, and declares their functions like any others:

```fool
interface Twin { fn twin(this &const self) -> Self; }          // `Self` is the type that lists the interface
interface Convert<T> { fn convert(this &const self) -> T; }    // a generic interface: the arguments are written in the header

class Dog: Base, Animal, Twin, Convert<i64> {
    pub age: i32;
    pub fn legs(this &const self) -> i32 { return 4; }
    pub fn twin(this &const self) -> Dog { return Dog { .age = self.age }; }
    pub fn convert(this &const self) -> i64;                   // the body may be elsewhere: `impl Dog { ... }`, `fn Dog::convert(...)`
}
```

- At most one entry is a class, the base; the order does not matter.
- Every function of the interface is declared, by the type or by its base class, with the same receiver, parameters and result (one with
  a body in the interface is a default and may be left out; it is not used yet), and at least as visible as the interface. The error
  points at the function that differs, or at the header when it is missing.
- A class derived from one that lists an interface implements it too.
- `<T: Animal>` and `requires Implements<T, Animal>` ask for it. The numbers, `bool` and the characters list nothing but satisfy
  `Equatable`, `Comparable` and `Numeric` by themselves. Enums and scalars cannot list interfaces.
- There is no `impl Interface for Type`: what a type you do not own can do is asked with a ruleset, and a function that treats it
  specially chooses with `@if` (`@if IsInteger<T> { ... } @else { x.hashInto(state); }`).

#### Rulesets

A ruleset's body lists requirements, all of which must hold:

| Requirement | Meaning |
| :--- | :--- |
| `fn len(this &const self) -> usize;` | the first type parameter has a member function with this receiver, these parameters and this result |
| `static fn create() -> T;` | ...a function without a receiver |
| `fn U::add(this &self, item: T);` | ...the type parameter `U` has it |
| `requires Other<T>;` | another ruleset, applied to types; `&&`, <code>&#124;&#124;</code>, `!` and parentheses combine conditions |
| `requires T: Name;` | `T` meets the ruleset `Name` or implements the interface `Name` |
| `requires (expr);` | a constant `bool` condition (`(N > 0)`); folded from literals and operators |
| `field T::name: Type;` | `T` has a field `name` of type `Type` |
| `requires (x: &const T, n: usize) { expr; }` | each expression compiles, with `x` and `n` made-up values of those types (never evaluated) |
| `expr -> Type;` | ...and its type is exactly `Type` (a reference to it counts) |
| `expr -> Ruleset;` / `expr -> Interface;` | ...and its type meets the ruleset or implements the interface |

A **function** is matched on its whole signature, not only its name: the receiver, the parameter types and the result must be the same. It
may be inherited, and it must not be private. `Self` is the type that is asked. A generic function (`fn hashInto<H: Hasher>(...)`) needs as
many type parameters with the same bounds. Operators are functions too (`fn operator<(this &const self, other: &const T) -> bool;`), but
scalars have no member functions: combine with a built-in ruleset (`IsInteger<T> || Ordered<T>`).

`ruleset Name<T> = <condition>;` names a combination of conditions. The compiler knows these **built-in rulesets**, without an import:

| Ruleset | Holds for |
| :--- | :--- |
| `IsSame<T, U>` | the same type |
| `IsInteger<T>`, `IsFloat<T>` | the integers (not the characters); `f32`, `f64` |
| `IsChar<T>`, `IsBool<T>` | `char`, `char8`, ...; `bool` |
| `IsPointer<T>` | `*T`, `*const T` |
| `Implements<T, Interface>` | a type that lists the interface, or whose base class does |

`requires` is the one keyword for conditions. It follows a signature or a field:

```fool
fn length_of<C: Sized>(c: &const C) -> usize { return c.len(); }                       // a bound: the short form
fn store<T, U>(a: T, b: U) requires Key<T> && (Implements<U, Animal> || Sized<U>);      // a condition

class Vec<T> {
    data: *T;
    hash_cache: u64 requires Hashable<T>;               // a field only in the instances that meet it (no bytes otherwise)
    fn sort(this &self) requires Ordered<T>;            // a method only callable where it holds
}

fn print<T>(x: &const T) {
    @if Printable<T> { x.print(); }                     // a branch chosen for each instance
    @else { print_bytes(x); }
}
```

Conditions on the type arguments are checked when a generic is instantiated (by `--build` and `--dump-hir`), like C++
concepts; the body itself is checked once against them beforehand (see [Generics](#generics)). A failure names the condition and the first requirement that failed:

```
type 'Rope' does not meet ruleset 'Sized', which 'C' of 'length_of' requires: function 'len': 'Rope' has it as '(this &const self) -> i64', not '(this &const self) -> usize'
```

Calling a method whose condition fails, or using a field that an instance leaves out, is an error that names the condition. A
constructor or struct literal need not set a field with a condition; set it inside `@if Condition<T> { ... }`.

Not done yet: associated types (`type C::Item;`), `nothrow` requirements, `@size_of` inside constant conditions, and choosing
between overloads by the more specific condition.

---

## 5. Declarations

### Constants and globals

```fool
constx BUFFER_CAPACITY: usize = 4096;     // compile-time constant, evaluated by the compiler
const LIMIT: i32 = 10;                    // immutable
var counter: i32 = 0;                     // mutable global
```

`constx` initializers are folded at compile time, with range and overflow checks (`constx SMALL: u8 = 300;` is an
error); arithmetic, comparisons, casts between scalars and other `constx` names are allowed.
A `constx fn` is a function the compiler can run: `constx fn square(x: i32) -> i32 { return x * x; }` is called at run time like any function,
and `constx SQUARE: i32 = square(7);` runs it while the module is read (see "Step C" in `docs/macros.md` for what it may contain: integer, float,
bool and char locals, `if`, `while`, `for`, recursion and calls of other `constx fn`, within step and depth limits). A constant evaluation may call the
`constx fn` declared above it in the module, and the public `constx fn` and `constx` constants of the modules it imports
(`constx ROOT: f64 = sqrt(2.0);` with `@std:math`). A generic `constx fn` runs with its type parameters bound to the types written at the call
(`maxValue<i8>()`) or else to those of the arguments (an `f32` value makes `T` an `f32`, a literal an `i32` or an `f64`), and an `@if IsFloat<T>`
in its body is decided by them; an `f32` value is rounded to `f32` after each operation, as at run time. Inside a macro template, `$( expression )` runs a constant expression while the macro expands.
A `const` / `constx` binding must have an initializer. A variable needs a type or an initializer.

#### Literal functions

A literal fn gives a literal a meaning, and says where its name goes. `post literal fn` declares a suffix of numbers: `250ms`
calls `ms` with `250`; its parameter is `i64` for integer literals or `f64` for float literals (`1.5s`), and a suffix may have both
forms. `pre literal fn` declares a prefix of strings: `re"[a-z]+"` calls `re` with the text; its parameter is a `StringView`. A
literal fn is a plain function of a module (no receiver, owner or type parameters) with a result. As in C++, a suffix the program
declares starts with `_` (`10_km`); the names without one belong to the standard library, and `e` followed by digits is an exponent
(`2e10`), never a suffix. A literal fn lives apart from ordinary functions, so `fn ms(...)` may exist beside it. Literal fns are reached like any function: declared in the module or imported
(`#import @std:time;` brings the suffixes `ns us ms s min h`).

```fool
post literal fn _mm(n: i64) -> Length { return Length::mm(n); }
post literal fn _cm(n: i64) -> Length { return Length::mm(n * 10); }
post literal fn _cm(n: f64) -> Length { return Length::mm((n * 10.0) as i64); }
pre literal fn path(text: StringView) -> Path { return Path::from(text); }

var gap = 25_mm + 1.5_cm;   // `3_cm` and `1.5_cm` pick the form; `2.5_mm` is an error (_mm has no f64 form)
var assets = path"assets/textures";
```

A literal fn is called at run time like any function (its argument is a constant, so the optimizer folds it); running it inside
the compiler waits for constant evaluation of class values.

### Order of declarations

As in Rust, **items are order independent and statements are strictly ordered**.

- *Items* are functions, methods, classes, structs, enums, interfaces, rulesets, blueprints and module-level variables and constants. They
  may be used above the place they are declared, in any file of the module, with no forward declaration.
- *Statements* run in order, so a local variable (or parameter, `for` variable or `match` binding) can only be used below the
  statement that declares it; using it above is an error: `'b' is used before its declaration`.
- The one item with an order is `constx`: it is evaluated while the module is read, so a `constx` initializer can only use
  `constx` constants declared above it. (Function bodies may use any `constx` of the module, wherever it is declared.)

### Functions

```fool
fn add(a: i32, b: i32) -> i32 { return a + b; }
fn log(message: *const u8);                         // signature only, in a .fo
async fn fetch(id: i32) -> i32;                     // an async function: see "Async functions" below
```

Functions and lambdas share one syntax, `(params) -> result { body }`; giving it a name makes a function:
`double_it = (x: i32) -> i32 { return x * 2; };`.

### Overloading

One name may have several parameter lists, in one place: a module, a namespace or a class.

```fool
fn show(x: i32) -> String;
fn show(x: f64) -> String;
fn show(x: StringView) -> String;

class Meter {
    pub fn scale(this &self, k: i64);
    pub fn scale(this &self, k: f64);
}
```

**Which one a call means.** Each argument fits each parameter in one of these ways, best first:

| Grade | Meaning | Examples |
| --- | --- | --- |
| exact | the same type; a literal to its own type (`7` to `i32`, `1.5` to `f64`, `"a"` to `StringView`); a view gaining `const` | `i64` to `i64` |
| fits | a literal to another type of its kind that holds it; a wider number; `T` to `T?`; a value to a generic `T` | `7` to `u8`, `i32` to `i64` |
| fits, other kind | an integer literal to a float | `3` to `f64` |
| converts | one `ctor ~From<T>` of the parameter's type | `"text"` to `String` |

- The chosen overload is at least as good as every other for each argument, and better for one. When two are as good, one that
  is not generic beats a generic one.
- Anything else is an error that lists the parameter lists: none takes the arguments (`f(true)`), or two take them as well
  (`f(7)` with `f(x: u8)` and `f(x: i64)`). Give an argument its type to choose: `f(7 as u8)`.
- The nearest place that has the name decides: the module's own functions (and those of the namespaces around the call), then
  its imports. Two imports that both give the name are an error naming both modules.
- A class and its bases are one set. A derived class's method with another parameter list adds to the name, and the base's stay
  callable on a derived object; one with the same parameter list overrides or hides the base's, as before (`override`, `shadow`).
- In a generic body, a call whose argument has a type parameter's type (`pick(x)`, `x.put(3)`, `*m * 3` with `x: T`) is chosen
  per instance, by the same grades. A ruleset may ask for several parameter lists of one name (`fn put(this &self, k: i32);`
  and `fn put(this &self, k: f64);`), and a class meets each with its own overload or one of a base. An instance that fits no
  overload, or two as well, does not build (L0100).

**What may differ.** The number and the types of the parameters. Never the result alone, and never the parameter names alone:
`fn g(x: i32) -> i32` and `fn g(x: i32) -> i64` are an error. A const pair (`this &self` and `this &const self` with the same
parameters) is not an overload; it can sit beside overloads of its name. A C function (`@extern`) has one parameter list.
Constructors overload like methods (`Point::create()`, `Point::create(3)`, `Point::create(1, 2)`); a conversion `ctor ~From<T>` is
one per source type already.

**`@sole`: no overloading here.** `@sole` on a function or an operator keeps its name to one parameter list; on a class, a struct
or a namespace it does so for every name in it (and in the namespaces inside it):

```fool
@sole fn parse(text: StringView) -> Config!;
@sole class Matrix { ... }
@sole namespace io { ... }
```

A second parameter list is an error at its declaration. A derived class cannot add a parameter list to a `@sole` method, nor to a
method of a `@sole` class. A const pair and an `override` of a virtual method stay allowed. `@sole` does not reach other modules.

### Contracts: `@pre` and `@post`

```fool
pub fn isqrt(n: u32) -> u32 @pre(n < 65536) @post(result * result <= n);
pub fn top(this &const self) -> T @pre(self.len() > 0);
```

After the signature (and its `requires`), `@pre(condition)` states what a caller must make true, and `@post(condition)` what the
function promises; in a `@post`, `result` is the value it gives. They belong on the declaration in the `.fo`, where users read
them, and the definition in the `.fl` takes them without repeating them (a function with its body in one place writes them
there).

- A **debug build** checks them in the function's body: each `@pre` on entry, each `@post` at every `return` and at the end of a
  function that gives nothing. One that does not hold stops the program with its place and text:
  `app.fl:8:44: @pre(divisor != 0) failed`.
- A **release build** leaves them out entirely: the conditions are not evaluated, so they should not change anything.
- A `constx fn` checks them while the compiler runs it: a failed one is an error of the constant that called it.
- The condition is a `bool` (T0079). `@post` on a constructor, a destructor or an `async fn` is not available yet; nor are
  `@pre` / `@post` on lambdas. A `@post` reads parameters as they are at the `return`: one moved into the result is gone.

### Async functions

`async fn` declares a function that can wait without blocking its thread. Calling it runs **nothing**: it builds the function's
*frame* (its parameters and the variables it keeps across waits), a value called a future. `await` runs a future to its end and
gives its value; while the future waits, the whole chain of awaiting functions returns to whoever polls it, and continues later
where it stopped.

```fool
#import @std:async;

async fn fetch(id: i32) -> i32 {
    var raw = await readRecord(id);    // waits here; the thread is free meanwhile
    return raw * 10;
}

async fn app() -> i32 {
    var a = await fetch(1);            // one after the other
    var f = fetch(2);                  // a future: nothing has run yet
    return a + await f;
}

fn main() -> i32 {
    return blockOn(app());             // ordinary code runs a future with a runtime; `blockOn` is the simplest
}
```

- `await` is allowed only inside an `async fn`, on a future: the call of an async fn, or a value of a class with
  `fn poll(this &self, cx: &Context) -> Poll<T>` (a hand-written future, `class Sleep: Future<()>`). Its value is the `T`.
- Calling an async fn and dropping the result is an error (`fetch(4);`): nothing would run. Keep the future or await it.
- A future is moved, never copied (once polled it may point into itself). Its size is known at compile time, and an awaited
  future is stored inside the awaiting one's frame, so a chain of awaits is one block of memory with no allocation. Only what
  must survive an `await` is kept in the frame (values live after it, and locals whose address may be used after it); the rest
  lives on the stack of the poll.
- Dropping a future that has not finished cancels it: what its frame holds where it stopped (the locals alive at that `await`,
  the future it waits on, its parameters if it never ran) is dropped, once.
- `@std:async` gives `Future<T>`, `Poll<T>`, `Context`, `Waker` and a runtime on the current thread:
  `blockOn<T, F: Future<T>>(future: F) -> T` runs a future to its end; `await join(a, b)` runs two futures at once and gives
  both values as a tuple (`var (x, y) = await join(f(), g());`); `await sleep(Duration::ms(50))` waits without blocking the
  thread; `spawnLocal(future)` runs a task beside the current one and gives a `JoinHandle<T>` to await (dropping the handle
  detaches the task, `h.abort()` cancels it; the tasks still running when `blockOn` returns are cancelled). Also
  `await race(a, b)` (an `Either<TA, TB>`: `Either::First(x)` or `Either::Second(y)`, and the loser is cancelled),
  `await timeout(d, f)` (the value as a `T?`, null when `d` passed first) and `await yieldNow()` (let the other tasks run).
- Methods can be async too (`pub async fn bump(this &self) -> i32`); spawning one that borrows its object
  (`spawnLocal(c.bump())` with `this &self`) is refused like any other borrow.
- A spawned task must not borrow from its caller: `spawnLocal(work(&local))` is an error, because the task may outlive the
  local. Move owned values in; literals and globals are fine. The check can be turned down (`--check-level spawn-borrow=warn`,
  `--unchecked`, or `[checks] spawn_borrow = "warn"` in `fool.toml`); see [workarounds.md](workarounds.md).
- Children that need to borrow go in a `scope`: `await scope((s: &Scope) capture=[total] { s.spawn(add(&total, 1)); });`.
  The lambda runs at once to add the children; the scope polls them itself, on the current thread, and is ready when all have
  finished. A `scope(...)` must be awaited where it is written, so it cannot outlive what its children borrow; dropping it
  cancels the children.
- An async fn of another module is compiled again in each module that calls it (as a private copy), so its frame can sit inside
  the caller's.
- The design, runtimes and thread pools to come, and the safety checks are in [design-async.md](design-async.md).
- Each task has its own waker, and the runtime polls only what was woken (an expired timer wakes the task waiting on it, a
  finished task the one awaiting its handle). A hand-written future must call `cx.waker.wake()` when it can go on; one that
  does not is still polled again, but only when nothing else is waiting.
- Files: `var f = AsyncFile::open(path, FileMode::Read);` then `var { bytes, buf } = await f.read(offset, zeroBytes(4096));`
  (and `f.write(offset, buf)`). The buffer moves into the operation and comes back in its `IoResult`, so nothing can touch it
  while the system fills it; `bytes` is -1 on an error and 0 at the end of the file. On Windows the reads and writes are
  overlapped (one that finishes at once is ready on its first poll) and `blockOn` waits on an I/O completion port (up to the
  nearest timer); dropping an operation in flight cancels
  it, and `blockOn` does not return before the system has let go of its buffer. On Linux they go through an io_uring (raw
  system calls, no library) whose fd sits in the reactor's epoll set; operations started in one round reach the kernel together,
  with one `io_uring_enter`. Where io_uring is missing or blocked (kernels before 5.6, seccomp in containers), and on macOS and
  the BSDs (whose reactor is a kqueue), each operation is done (`pread` / `pwrite`) on its first poll.
- Blocking work: `const n = await spawnBlocking(input, work);` runs `work(input)` on a thread of its own while the async side
  goes on. The input moves into the job; `work` is a named function or a lambda without captures, and the input holds no view
  (checked, as `sendable`). A finished job wakes the reactor (a completion packet, an eventfd, a kqueue user event); a dropped
  one runs to its end, and `blockOn` waits for it.
- Threads (`@std:sync:thread`): `var t = Thread::start(work, arg);` runs a C function pointer on a new thread, `t.join()` waits.
  `Thread::startWithStack(stackBytes, work, arg)` gives the thread a stack of that size, for deep recursion (the self-hosted
  compiler needs 512 MiB): reserved address space on Windows, committed as it grows; on POSIX rounded up to whole pages and to at
  least 128 KiB. A size the system refuses gives the default stack (1 MiB on Windows, usually 8 MiB elsewhere)
  (`tests/run/thread_stack.fo`).
  `Atomic<T>` (integers and pointers) compiles to LLVM's atomic instructions; `Mutex<T>::lock()` gives a guard that unlocks when
  it goes. `Channel<T>::create(capacity)` (`@std:sync:channel`) is a bounded channel between threads: `send(item)` waits while
  it is full (false once closed), `receive()` waits while it is empty (null once closed and empty), `tryReceive()` does not
  wait, `close()` wakes every waiting thread, `clone()` gives another handle (the last one frees it). Waiting threads sleep on
  a futex word.
- Not yet: recursion (box the call), async lambdas (each would need a frame type of its own, which a function value cannot
  name), sockets, a thread pool (`spawn`) and the `Sendable` / `Shareable` rulesets.

### Receivers

Methods have no hidden `this`; the receiver is the first parameter and says how the object is used:

| Receiver | Meaning |
| :--- | :--- |
| `this &const self` | read-only borrow |
| `this &self` | mutable borrow |
| `this self` | consumes the object; it cannot be used afterwards (checked) |
| `this &auto self` | deduced: read-only inside; the result `&auto T` takes the constness of the object (see below) |

#### Deduced receiver: `this &auto self`

Some methods only hand out a reference into the object: the element of a vector, a field of a struct. For a mutable object the
caller should get a mutable reference, for a const object a read-only one, and writing both versions of the method would be
repetition. `&auto` says that, and it can be read as "`&` or `&const`, whichever the object allows":

```fool
class Bag {
    items: Vec<i32>;
    pub fn at(this &auto self, index: usize) -> &auto i32;   /* the receiver and the result are deduced together */
}
impl Bag {
    fn at(index: usize) -> &auto i32 { return &self.items[index]; }
}

var bag = Bag::create();
*bag.at(0) = 10;                  /* bag is mutable: the result is &i32 */
const frozen = Bag::create();
var seen: &const i32 = frozen.at(0);   /* frozen is const: the result is &const i32; `*frozen.at(0) = 1` is an error */
```

The method is compiled once, with `self` read-only, so inside it `self.field = x` and calls of `this &self` methods are errors
(a deduced method calling another deduced one keeps the answer read-only). At the call the object decides: a mutable variable,
a field of one, or `*p` of a `*T` / `&T` gives `&T`; a `const` variable, a `&const T` or a `*const T` gives `&const T`. `&auto` is
only allowed as the outermost type of the result of a method whose receiver is `this &auto self`; an `impl` block writes it the
same way as the declaration. `Vec` and `String` declare `operator[]` like this, so `v[i]` works on a const vector and `v[i] = x`
needs a mutable one.

### Static and non-static members

A member either belongs to the *objects* of a type or to the *type itself*, and the declaration says which:

| Declaration in the class body | Kind | Used as |
|---|---|---|
| `fn bump(this &self)`, `this &const self`, `this self` | method: has a receiver | `object.bump()` |
| `static fn create(step: i64) -> Counter;` | static function: no receiver | `Counter::create(5)` |
| `value: i64;` | field: one per object | `object.value` |
| `static var created: i64 = 0;` | static variable: one for the type | `Counter::created` |
| `static const LIMIT: i64 = 10;`, `static constx BASE: i64 = 100;` | static constant | `Counter::LIMIT` |

A function without a receiver must be written `static fn`, and a `static fn` must not have one, so the two kinds are told apart
by reading the first words of the declaration. A static variable is a module-level variable that is named inside the type: it
takes any initial value like any module-level variable (a computed one is set before `main`, see below), it is `pub` or private to the file unit like any
member, it can be assigned (`Counter::created += 1`) unless it is `const` / `constx`, and it is not allowed in a generic type
(there would have to be one per instantiation). Inside an `impl` block a method writes neither `static` nor a receiver: both come
from the declaration. The long form `fn Type::name(...)` follows the declaration as well.

### `impl` blocks

The receiver is written once, in the class, where the method is declared. The definitions of a type's methods can then be grouped
in an `impl` block, where a method writes neither the type nor its receiver:

```fool
class Counter {
    total: i64;
    step: i64;

    pub static fn create(step: i64) -> Counter;
    pub fn bump(this &self) -> &Counter;
    pub fn read(this &const self) -> i64;
}

impl Counter {
    fn create(step: i64) -> Counter { return Counter { .total = 0, .step = step }; }
    fn bump() -> &Counter { self.total = self.total + self.step; return self; }   /* `this &self`, from the declaration */
    fn read() -> i64 { return self.total; }                                       /* `this &const self` */
}
```

An `impl` holds method bodies and nothing else, for a class or struct, in the module that declares the type (its `.fo` or `.fl`): it cannot
add functions to a type of another module, to an enum or to a scalar.

`impl Pair<T> { ... }` is the block of a generic class. A method of the block is exactly the definition `fn Counter::bump(this &self)
-> &Counter { ... }`: it must be declared in the class, it may still write its receiver (which must then agree with the
declaration), it cannot be `pub` (visibility is the class's) and it has a body. `self` is the receiver's name, as always. The
long form `fn Type::name(...)` stays valid and can be mixed with `impl` blocks. An `impl` block is written at the top level of a
file (not in a namespace or an `@if`); `@target` and other attributes go on its methods.

### Constructors and destructors

A type that owns something is built by a **constructor** and cleaned up by a **destructor**. Both are declared in the class, defined in
its `impl`, and both make the same promise as Rust's struct literal: nobody ever sees a half-built object.

```fool
class Buffer {
    data: *u8;
    length: usize;
    capacity: usize;

    pub ctor with_capacity(this &out self, capacity: usize);   /* `this &out self`: the object being built, not initialized yet */
    pub ctor empty(this &out self);
    dtor(this &self);                                          /* one per type, no name, runs when the value goes away */
}

impl Buffer {
    ctor with_capacity(capacity: usize) {
        self.data = allocate(capacity);
        self.length = 0;
        self.capacity = capacity;      /* the last field: from here on `self` is a whole object */
    }
    ctor empty() {
        self = Buffer::withCapacity(0);   /* or build the whole object at once */
    }
    dtor() { release(self.data); }
}

var buffer = Buffer::withCapacity(64);    /* the result of a constructor is a plain value of the type */
```

A constructor is a static function whose result is its type (`Buffer`, `Pair<T>`); it has no `-> T` and no `return value`, its
body fills `self` and ends. The name is free (`new`, `create`, `withCapacity`, `fromView`...), and one name may have several
parameter lists (see "Overloading"); a name that says how the value is built often reads better. The checker proves, per path through the body:

| Rule | Error |
| :--- | :--- |
| every field is assigned before the constructor ends and before every `return;` | `... before the field(s) 'capacity' of 'Buffer' are initialized` |
| a field is assigned exactly once | `field 'length' is already initialized` |
| a field is not read before it is assigned | `field 'length' is read before it is initialized` |
| `self` as a whole (a method call, `&self`, passing it on, a lambda capture) is not used before all fields are set | `a method of 'self' is called before ...` |
| an assignment in a loop does not count after it; in `if` / `match` it counts when every branch does it | `... before the field(s) ... are initialized` |
| `self = Other::make(...)` builds the whole object, and only while no field is set yet | `'self' is assigned as a whole after some of its fields are initialized` |

**Braces with names never call a constructor.** `Type { .field = value }` always means "these named fields"; braces with plain values,
`Type { a, b }`, are a list and call one constructor, `list` ([Lists](#lists)). The two never mix. A type that declares a constructor or a
destructor can only be written as a literal inside its own methods and constructors; everyone else goes through a constructor, so
the invariants of its private fields hold. A type without them is built with a literal as before, by any code that may use
the fields it names: outside its own code every field it names must be public (`struct Point { x: i32; y: i32; }` can be
written anywhere; a class needs `pub` on the fields, and a `priv` field of a struct keeps the literal inside the struct's code).

The destructor is `dtor(this &self)`: no name, no parameters, no result. It is never called by hand (`value.dtor()` is a syntax
error); the compiler calls it when the value goes away (next section).

### Ownership, moves and drops

#### Copied or moved: the default

Whether `var b = a;` copies or moves is decided by the type, never by the place it is written, and **classes and structs follow the
same rule** (they differ only in the default visibility of their members). There are no copy or move constructors to write: a copy
and a move both copy the bytes; a move also leaves the old variable empty.

| The type | `var b = a;` | Afterwards |
| :--- | :--- | :--- |
| Numbers, `bool`, `char`, pointers `*T`, references `&T`, `StringView`, function values | **copies** | `a` and `b` are both usable |
| A class or struct with no `dtor`, no `@no_copy` and only copied fields (`struct Point { x: i32; y: i32; }`) | **copies** | both usable, changing one leaves the other alone |
| A class or struct with a `dtor` | **moves** | `a` is empty until assigned again |
| A class or struct marked `@no_copy` | **moves** | the same; dropping it runs nothing |
| A class or struct with a field that moves (`struct Named { name: String; }`) | **moves** | the same, without writing anything |
| A tuple, an optional `T?`, an enum | **follows its parts**: moves if any element, the value or a payload moves | |
| A class or struct marked `@pinned` | **refused** | reach it through a reference (`&a`) |

So the standard library's owners (`String`, `Vec<T>`, `HashMap<K, V>`) move, and so does anything holding one. A value that moves
is copied only by code that builds a new one (`String::fromView(s.asView())`; there is no general `clone()` yet); to share it
without copying, borrow it with `&` / `&const`.

#### Owners and drops

A type **needs dropping** when it declares a `dtor`, is `@no_copy` (moved like one, with nothing to run), or has a field that needs dropping (a `struct Pair { a: Token; b: Token; }`
needs it without writing anything: its glue drops the fields in the order they are declared, after the destructor of the type
itself). Such a value has exactly one owner, and the compiler runs the destructor when the owner goes:

| The value goes away when | Order |
| :--- | :--- |
| a block ends | the variables in reverse order of their declaration; parameters last |
| `return`, `break`, `continue` leave blocks | the same, for the blocks they leave (the returned value is computed first) |
| a variable is assigned (`x = other;`) | the old value, after the new one is made |
| a result is discarded (`make();`) | at once |
| the owner is dropped | the fields of a struct; the elements of a `Vec` |

Reading a whole variable as a value **moves** it: passing it as an argument, `return x`, `var y = x;`, putting it in a field of a
literal, `v.push(x)`. The new owner drops it and the old variable is empty: using it again is an error.

```fool
var a = Token::make(1);
consume(a);          // moved: `consume` owns it and drops it
a.value();           // error: use of moved value 'a'
a = Token::make(2);  // fine: assigning gives the variable a value again
```

A move that only some paths take leaves the variable "maybe moved": using it afterwards is an error, and at the end of the scope the
compiler drops it only when it still holds a value (a hidden `bool` flag per such variable; every other drop is unconditional).
Loops are checked until the state settles, so moving a variable inside a loop that runs again is an error too. What cannot move:

| Error | Use instead |
| :--- | :--- |
| `use of moved value 'a'` / `use of 'a', which may have been moved` | assign it again, or restructure the paths |
| `cannot move 'inner' out of its object` (a field) | borrow it: `&holder.inner` |
| `cannot move a value out of a reference or pointer` (`*r`, `v[i]`) | borrow it, or `v.pop()` |
| `the 'Guard' that 'make(...)' returns needs dropping, but has no name here` (`make().peek()`) | `const m = make(); m.peek();` |
| `cannot move 'a' where the expression may not run` (`ok && f(a)`) | an `if` statement |

Values that do not need dropping (numbers, pointers, references, views, plain structs of them) are copied as before. An optional of
a droppable type (`Token?`) is dropped with its variable when it holds a value (a null one drops nothing); `a != null` and
`if (a)` only look at it, a method call on `a` borrows the value, and using `a` where a `Token` is wanted moves the whole optional.
An enum payload that needs dropping is fine (`String!E`): the enum
is dropped with its variable, a `match` statement that names the payload owns it and drops it at the end of the arm unless it is moved,
and a payload left unnamed (`_`, or a `_` arm) is dropped by the `match`. A `match` that is a value works too, as long as it is
in an expression statement, a declaration or a `return` (the rule of `try`); elsewhere (a condition) use the statement form.

For a type that owns raw memory, three operations work on one element at a time without the rules above: `@ptr_write(p, value)`
initializes the memory at `p` without dropping what was there; `@ptr_read(p)` moves the value out and leaves the memory as it
was; `@drop_in_place(p)` runs the drop of the element at `p` (nothing for plain data); and `@needs_drop<T>()` is `true` when `T` has
to be dropped. `Vec<T>` is written with them (`push` writes into the empty slot, `pop` reads the last one out, the destructor drops
the elements and frees the buffer), and `Heap<T>` (`allocate`, `reallocate`, `release` of `T` objects, `dangling` for a container that
owns no memory yet) keeps the standard library free of byte-pointer casts.

Every owner of the standard library works this way: `Vec`, `String`, `Utf8String`, `Output` (flushes), `Input`, `File` (closes) and
`ArenaAllocator` have no `destroy()` any more; a variable that goes out of scope gives its memory back.

### Allocators

Containers are generic over their allocator, as in C++ and Rust, with the C heap as the default: `Vec<T, A: Allocator = Global>` and
`String<A: Allocator = Global>`; `Vec<i32>` and `String` mean `Vec<i32, Global>` and `String<Global>`. The container owns one `A`
(`Global` has no state, so it costs nothing). The `Allocator` interface has three functions on bytes: `allocate(bytes, alignment) ->
*u8` (null when there is no memory), `reallocate(block, old_bytes, bytes, alignment) -> *u8` and `deallocate(block, bytes, alignment)`.

```fool
var plain: Vec<i32> = Vec<i32>::create();                                            // Global
var arena: Vec<i64, ArenaAllocator> = Vec<i64, ArenaAllocator>::withAllocator(ArenaAllocator::create(4096));
```

`create` and `withCapacity` make the allocator with `A::default()` (the ruleset `Default`: `static fn default() -> T`), so they
exist for allocators that have one; `withAllocator(alloc)` and `withCapacityIn(capacity, alloc)` take it. A program's own allocator
is any type with the three functions of the ruleset `Allocator` (`allocate`, `reallocate`, `deallocate`). `ArenaAllocator` is a bump allocator: it grows its newest block in place, copies
other blocks, and frees everything at once when it is dropped (the containers that hold it go with it). Its size is fixed: when it is full,
`allocate` returns null. `GrowingArena::create(first)` is the arena without that limit: when a chunk is full it takes another, twice as
large, and blocks already handed out stay where they are. It has `default()` (a first chunk of 64 KiB, taken at the first allocation), so
`Vec<T, GrowingArena>::create()` works. `reset()` frees everything and keeps the largest chunk; `reserved()` is the memory it holds.

A container that shares a memory source holds a `ResourceRef` instead: a handle to an allocator that lives elsewhere, like C++'s
`std::pmr::polymorphic_allocator`. One container type then serves the heap and an arena, and many containers can share one arena:

```fool
var arena = ArenaAllocator::create(1 << 16);
var numbers = Vec<i64, ResourceRef>::withAllocator(ResourceRef::arena(&arena));
var names = String<ResourceRef>::withAllocator(ResourceRef::arena(&arena));
var plain = Vec<i32, ResourceRef>::create();              // the default resource: the C heap

const previous = setDefaultResource(ResourceRef::arena(&arena));
var scratch = Vec<i32, ResourceRef>::create();            // now in the arena
setDefaultResource(previous);
```

- `ResourceRef::growingArena(&arena)` is the same handle for a `GrowingArena`.
- `ResourceRef` implements `Default`: `default()` gives the current default resource, so `create()` works for it.
- Each allocation is one indirect call. The arena must outlive the containers that use it (not checked yet).
- The default resource is one setting for the program, not per thread yet.

Not done yet: a fallible `try v.push(x)` for out-of-memory.

#### Hash maps and hash generators

`HashMap<K, V, H: Hasher = DefaultHasher, A: Allocator = Global>` is an open-addressing hash table (linear probing, deleted-slot
markers, growth before it is seven eighths full). Like `Vec`, it takes its allocator as the last type parameter; the hash generator is
the one before:

```fool
var ages = HashMap<String, i32>::create();                  // DefaultHasher, Global
ages.insert(String::fromView("ada"), 36);                  // true: a new key (false: the old value was replaced and dropped)
var who = String::fromView("ada");
var age = ages[who];                                        // a place: ages[who] += 1; stops the program when the key is missing
var found: *i32 = ages.find(&who);                          // null when absent
ages.containsKey(&who);  ages.getOr(&who, -1);  ages.remove(&who);  ages.clear();  ages.len();

var fast = HashMap<u32, u32, MyHasher>::create();           // another hash generator
var arena = HashMap<u32, u32, DefaultHasher, ArenaAllocator>::withAllocator(ArenaAllocator::create(1 << 20));
```

- A **key** is `Hashable`: an integer, a character, a `bool`, or a type with two functions. `fn hashInto<H: Hasher>(this &const self, state: &H)` writes what identifies the value into any hash
  generator, and `fn sameKey(this &const self, other: &const Point) -> bool` says when two values are the same key (equal keys must
  write the same hash). `String` has them; a class writes its fields in turn with the free function `hashInto`, which takes any key:
  `hashInto(&self.x, state); hashInto(&self.y, state);`. A key type without them is refused when the map is instantiated.
- A **hash generator** meets the ruleset `Hasher`: `static fn start() -> H`, `writeBytes`, `writeU64` and `finish`. The map starts a fresh one
  (`H::start()`) for every key it hashes, so a generator that wants a seed or a secret key keeps it in what `start` returns.
  `DefaultHasher` is fast and well spread but not collision-resistant against chosen keys; write another `Hasher` for that.
- There is no `for` loop over collections yet: `nextSlot(from)` walks the entries (`var s = m.nextSlot(0); while (s != m.slotCount())
  { ... m.keyAt(s) ... m.valueAt(s) ... s = m.nextSlot(s + 1); }`), in no particular order.
- References to values (`find`, `valueAt`, `m[key]`) stay valid until the map grows (an `insert` may) or the entry is removed.

`A::default()` shows a general rule of generic code: `T::name(...)` calls a function without receiver of the type argument, which a ruleset
or an interface of the parameter declares (`static fn default() -> T;`). The containers' `create()` and `withCapacity()` are declared
`requires Default<A>`: they exist only for an allocator that can make itself (`Global` can), and a constructor may carry a condition like
any method.

#### Boxes, sets, ordered maps, sorting and formatting

The rest of `@std:core` that a program such as a compiler leans on. Every container takes its allocator as the last type parameter
(`Global` by default), like `Vec` and `HashMap`.

```fool
class Expr { op: char8; operands: Vec<Box<Expr>>; }        // a type holds itself through a Box
var b = Box<Token>::create(Token::make(1));                 // one value on the heap; `*b`, `b.get()`, `b.set(v)`, `b.replace(v)`
var t = b.take();                                           // consumes the box, gives the value back

names.sort();  names.sortBy(byLength);  names.stableSort();  names.stableSortBy((a: &const Item, b: &const Item) -> bool { return a.key < b.key; });
var at: usize? = sorted.binarySearch(&key);                 // also lowerBound / upperBound / isSorted; `Span` has the same methods

var seen = HashSet<StringView>::create();   seen.insert("fn");   seen.contains(&word);   for (&const w in seen) { ... }
var scopes = TreeMap<String, i32>::create();                 // keys in order: for (&e in scopes) { e.key(); e.value(); }
scopes.first();  scopes.last();  scopes.lowerBound(&k);  for (&e in scopes.range(&low, &high)) { ... }

var line = format("{}:{}: {:>8} {:#06x} {:.3}", file, row, name, flags, ratio);
formatInto(&out, "{} = {}", key, value);
```

- **`Box<T, A>`** owns one value on the heap. `create(value)` (or `withAllocator(value, alloc)`) moves it there; `get()` and the
  prefix `*` give it (read-only through a const box); `set` replaces it, `replace` gives the old value back, `take()` consumes the
  box and returns the value; dropping the box drops the value and frees it. A box always holds a value: an empty place is a
  `Box<T>?`. A `T` of size 0 takes no memory.
- **Order.** A type is `Ordered` when it is an integer, a float, a character, `bool`, a type with `fn compare(this &const self,
  other: &const T) -> i32` (the ruleset `HasCompare`; `String` and `StringView` have it, byte order) or a type that lists
  `Comparable`. The free functions `compare(&a, &b)` and `less(&a, &b)` take any of them.
- **Sorting** (`Vec` and `Span` methods): `sort()` is unstable and in place, a pattern-defeating quicksort (O(n log n) in the worst
  case: insertion sort for short runs, a median or ninther pivot, equal keys gathered in one pass, sorted runs finished early, heap
  sort when partitions keep going wrong); `stableSort()` is a merge sort that keeps equal elements in order and borrows a buffer
  of `len()` elements from the vector's allocator for the time of the call. The `By` forms take `fn(&const T, &const T) -> bool`
  (true when the first must come first): a named function or a lambda. On a sorted vector `binarySearch(&key)` gives an index of an
  equal element or null, `lowerBound` / `upperBound` the first index not less / greater than the key. `swap(i, j)`, `reverse()`,
  `retain(keep)` / `removeIf(drop)` (one pass, order kept, the removed elements dropped; each gives how many went) and
  `asSpan()` complete `Vec`. The algorithms themselves are free functions over a block (`sortWith(data, length, &order)`,
  `stableSortWith`, `lowerBoundWith`, `upperBoundWith`, `isSortedWith`) with a comparator, any value with `less(&a, &b)` (the
  ruleset `Comparator`): `NaturalOrder<T>`, `ReverseOrder<T>` or `FnOrder<T> { .before = f }`. A comparator is a type of its own, so
  the natural order compiles to direct comparisons. A comparator that contradicts itself gives some order, never a read outside the block.
- **`HashSet<T, H, A>`** is a `HashMap` from the value to nothing (the value array takes no memory): `insert` (true when new),
  `contains`, `remove`, `clear`, `len`, `reserve`, `isSubsetOf`, a list (`HashSet<i32> { 1, 2, 3 }`), and `for (&const x in set)` with
  read-only values.
- **`TreeMap<K: Ordered, V, A>`** is an AVL tree: `insert` (true when the key is new; an existing key gets the new value), `find`
  (`*V`, null when absent), `map[key]` (a place; a missing key stops the program), `containsKey`, `getOr`, `remove`, `clear`, `len`,
  a list of `KeyValue` pairs, `first()` / `last()` / `lowerBound(&k)` / `upperBound(&k)` (a `*TreeEntry<K, V>`, null when there is
  none, with `key()` and `value()`), `for (&e in map)` / `for (&const e in map)` in key order and `range(&low, &high)` over
  `low <= key < high`. Each entry is one allocation that never moves while it is in the map, so a pointer to it stays valid while
  other entries come and go.
- **Formatting** (`format` module). `format(pattern, args...)` returns a `String`, `formatInto(&out, pattern, args...)` appends to
  one; both are variadic generic functions, so the arguments are checked against the ruleset `CanFormat` when the call is compiled.
  `{}` takes the next argument, `{{` and `}}` are braces, and `{:spec}` is `[[fill]align][+][#][0][width][.precision][kind]`, as in
  Rust: align `<` `>` `^`, `+` for a plus sign, `#` for a `0x` / `0b` / `0o` prefix, `0` for zeros after the sign, a width in
  characters, a precision (digits after the point of a float, rounded half to even from the exact value of the double, as C's printf and
  Rust do: `{:.2}` of 1.005 is `1.00`, since 1.005 is 1.00499999999999989..., and `{:.0}` of 2.5 is `2`; the most characters of a
  text) and a kind (`x`, `X`, `b`,
  `o`, `e`, `E`, and `?` for text in quotes with escapes). An argument is an integer, a float (`{}` is the shortest text that reads
  back as the same value, by the Ryu algorithm: `0.1`, `1e21`), `bool`, `char`, `char8`, `StringView`, `String`, `Utf8View`, a pointer (its address), or
  a type that formats itself with `fn formatTo(this &const self, out: &String, spec: &const FormatSpec)` (the ruleset
  `Formattable`; width and alignment are applied around what it writes) or has `toString()`.
  **A literal pattern is checked while compiling**: a placeholder without an argument, an argument without a placeholder, a lone brace,
  a malformed spec, and a spec that does not suit its argument's type are errors (an integer takes no precision and only the kinds
  `x` `X` `b` `o`; a float only `e` `E` and no `#`; text and `bool` only `?` and no `+` `#` `0`; a character only a width, a fill and an
  alignment; a type with its own `formatTo` any well-formed spec). The pattern parameter of `format`, `formatInto`, `print`,
  `println`, `eprint`, `eprintln` and `Output.print`/`println` is a `FormatPattern` (`@std:core`), not a `StringView`: a string
  literal converts to one by itself and is checked against the values that follow it, and nothing else converts silently. Text built
  at run time is written `FormatPattern::runtime(text)`; it is checked when it runs, and the same mistakes stop the program with a
  message. A function of your own takes `pattern: FormatPattern` before its values and passes it on; the literals of its callers
  are checked the same way (`tests/negative/format_pattern.fo`):

  ```fool
  fn log<Ts: CanFormat...>(level: Level, pattern: FormatPattern, args: Ts...) {
      eprintln(pattern, args...);       // a FormatPattern passed on: checked where it was made
  }
  log(Level::Warn, "{} of {}", done);   // error: the pattern has 2 placeholders but 1 value is given
  log(Level::Info, FormatPattern::runtime(line.asView()), done);   // built at run time: checked when it runs
  ```

  A literal is also read only once, while compiling: the compiler hands `formatInto` a *plan* of its text runs and decoded specs
  (through `FormatPattern`'s `ctor compiled`), so the program neither looks for braces nor parses a spec when it runs; a
  `runtime(text)` pattern is read each time (`tests/run/format_plan.fo` compares the two). `@format_pattern` on a struct is what makes
  it a pattern type. Arguments are passed by value, so pass
  `s.asView()` to keep a `String`. Without a pattern: `appendFormatted(&out, &value, &spec)` with
  `FormatSpec::plain().width(8).zeros().hex()` (also `fill`, `left`, `right`, `center`, `precision`, `upperHex`, `binary`, `octal`,
  `scientific`, `quoted`, `plus`, `prefixed`) or `FormatSpec::parse(text, &spec)`; `appendInteger`, `appendFloat` and `appendText`
  are the pieces a `formatTo` can call.
- **Printing** (`@std:io`). `print(pattern, args...)` and `println(pattern, args...)` write formatted text to the output, `eprint`
  and `eprintln` to the error output, as C++23's `std::print` and `std::println`: `println("{} of {} done", done, total);`. Each call
  formats into one text and makes one write (with the line end of `println`), so another thread's output never cuts a line, and a
  Windows console shows it as UTF-8 ("Text on the console"). They are unbuffered like `IO::print`; an `Output` has `print` and
  `println` too, which format straight into its buffer and chain like `write` (`tests/run/print.fo`).
- **Text helpers.** `StringView` has `isEmpty`, `compare`, `startsWith`, `endsWith`, `contains`, `find` / `findFrom` / `rfind` /
  `findChar` (a `usize?` byte offset), `subview`, `from(offset)`, `trim` / `trimStart` / `trimEnd` (ASCII white space),
  `splitOnce(sep, &before, &after)`, `split(sep)` (a walk that allocates nothing: `for (part in line.split(","))`), `==` / `!=`, and
  `hashInto` / `sameKey`, so a view is a `HashMap` key. `String` has `String::join(&parts, ", ")`, `replace(from, to)` (in place,
  returns the count), `appendChar` (a `char` as UTF-8), `appendRepeated`, `insertRepeated`, `truncate` and `compare`.

### Defaults and named arguments

Any parameter may have a default, including one in the middle:

```fool
fn render_box(x: f32, y: f32, scale: f32 = 1.0, width: f32, height: f32) -> i32;

render_box(10.0, 20.0, 1.0, 100.0, 200.0);                 // positional
render_box(10.0, 20.0, width = 100.0, height = 200.0);     // labels; `width: 100.0` means the same
```

Inside a call, `name = value` is always a label, never an assignment. Unknown or repeated labels, a positional argument
after a labelled one, missing arguments and type mismatches are errors. Evaluation order of arguments is unspecified.

### Lambdas and captures

```fool
fn scale(factor: i32) -> i32 {
    var total: i32 = 0;
    var add = (n: i32) -> i32 capture=[total, factor] { total = total + n * factor; return total; };
    run_task(capture=[total]) { /* a block after a call is a lambda passed as the last argument */ }
}
```

A lambda sees only its parameters, its own locals, the variables in `capture=[...]`, and program-wide functions,
types and constants. Anything else from the enclosing function, and any mutable global, is an error that suggests the
capture list. Captures are shared with the enclosing code (by reference).

**Types left out.** Where a lambda goes somewhere that names a function type, its parameters may be written without types,
and `=> expr` is a body of one `return expr;`:

```fool
v.walkConst().filter((p) => **p > 0);              // `p` takes the parameter type of `filter`'s `fn(&const T) -> bool`
range(0, 10).transform((x) => x * x).sum();              // `transform<U>(f: fn(T) -> U)`: `x` is `T`, `U` is `x * x`'s type
const twice: fn(i32) -> i32 = (x) => x * 2;        // a declared variable
fn maker() -> fn(i32) -> i32 { return (x) => x * 10; }   // a returned value
range(0, 10).filter((*x) => x % 3 == 0);           // `(*x)`: the parameter is `&const i32`, `x` the value it refers to
```

- The types come one way only, from the place: an argument's parameter (of a plain function, a method, a function value, or a
  generic function once its earlier arguments, its receiver or its written type arguments fix that parameter's type), a
  variable's declared type, or the function's result type. The body never picks a type or a function. With no such place
  (`const f = (x) => x + 1;`) a parameter without a type is an error: write it (`(x: i32) => x + 1`). Written types stay
  allowed, mixed with the others, and must fit the place as before.
- The result, when `-> R` is not written: the one the place expects; else, for `=> expr`, the type of `expr` (so `map`'s `U`
  comes from it); else `void`. A block body (`(x) => { ... }`, `(x) capture=[n] { ... }`) whose place does not give the result
  writes `-> R`.
- `(*x)` takes a reference or pointer and names a copy of the value behind it, so it is only for values that can be copied:
  for a `String` write `(s) => (*s).len()`. A parameter written `(*x)` whose type is not a reference or pointer is an error.
- A function declared as `name = (params) -> R { ... };` has nothing around it to infer from: it writes every type.

**Code generation.** A function value is a pair `{ code, environment }`. A named function (`apply(double_it, 5)`, also one of
another module) is a value whose environment is empty. A lambda becomes a hidden function `<enclosing>.lambda.<n>` of its own
(internal to its module); its environment holds the address of each captured variable, and it lives in the stack frame of the
function that wrote the lambda. So a lambda that captures anything must not outlive what it captures, and the checker refuses
the plain ways it could: returning it (also inside a view or a struct built from it), storing it in a field or element reached
through a reference, and giving it to a variable that lives longer than the captured variables (`lambda-escape`, which can be
turned down: see [workarounds.md](workarounds.md)). Passing it as an argument is allowed; a callee that keeps it (pushes it into
a container that outlives the caller) is not caught yet. Named functions and lambdas with an empty capture list can be returned
and stored freely. Calls through a
function value (a variable, a parameter, a field, a lambda written in place) are indirect calls. Not supported yet: generic
functions and methods as values, async lambdas, and passing a Fool function value to a C function (a named function passes as
an `@extern("C") fn` type, see Function types).

---

## 6. Statements

### Variables

```fool
var count: i32 = 0;       // mutable, explicit type
var total = 1.5;          // mutable, type from the initializer (f64)
const name = 42;          // immutable: assignment is an error
limit = 100;              // error: 'limit' is not declared (a variable always starts with `var` or `const`)
```

A name must be declared before it is assigned: `x = value;` with no `x` in scope is an error, never a declaration.

An initializer is evaluated before the new name enters scope, so `var c: i32 = c + 1;` does not see the new `c`. A local
variable cannot be used above its declaration (see "Order of declarations").

#### Structured binding

`var` and `const` can take a value apart into new variables: a tuple **by position**, a struct or class **by field name**.

```fool
var (q, r) = divmod(17, 5);                  // q = 3, r = 2
const (id, _, score) = row;                  // `_` leaves an element out
var { x, y } = point;                        // the fields `x` and `y`, in any order
var { width: w, height: h, .. } = rect;      // `width: w` renames; `..` leaves the other fields
```

- A tuple binding names every element (`_` for one not needed); a struct binding names every field unless it ends with `..`.
  Fields are matched by name, so reordering a struct's fields never swaps the variables (C++ binds by position).
- The value is moved (or copied) once, and each named part moves into its variable, so parts that need dropping (a `String`)
  are taken out whole; the parts not named are dropped with the rest of the value. A class with a destructor stays whole: it
  cannot be taken apart.
- `const (...)` / `const { ... }` makes every new variable read-only. `var (a, b): (i64, i64) = ...` may give the value's type.

### Scopes

Scoping is C++'s: a block, an `if` / `while` body, a `for` loop (its variable and body) and each branch of a
compile-time `@if` open a scope. An inner declaration shadows an outer one until the end of its block; redeclaring a
name in the *same* scope (a parameter included) is an error. `foolc --warn-shadow` reports shadowing.

### `if`

```fool
if (x < 0) { return 0; } else if (x == 0) { return 1; } else { return 2; }
```

The parentheses are optional. The condition must be `bool` or an optional (true when it holds a value).

A declaration can come first, in the parentheses: `if (const half = n / 2; half > 10) { ... } else { ... }`. The variable is
seen in every branch, an `else if` too, and ends with the statement. `match` takes one the same way:
`match (const s = make(); s) { ... }`.

### `while`

```fool
while (i < n) { i = i + 1; }
```

`while` takes a declaration too, and makes it again before every test, so a loop can read until there is nothing left:
`while (var item = queue.next(); item != null) { ... }`. `continue` goes to the next read; the variable ends with each round.
(For a declaration made once, write `for (var i = 0; i < n;) { ... }`.)

### `for`

The loop is written the way C++ writes it, so the type of the variable, where it starts and how it moves are all
in front of you:

```fool
for (var i: usize = 0; i < n; i = i + 1) { ... }          // up by one
for (var i: usize = n; i > 0; i = i - 1) { ... }          // down by one, stops before wrapping below zero
for (var i = 0; i < limit; i = i + 3) { ... }             // up by three; `var i = 0` is an i32 as everywhere
for (var x: f32 = 0.0; x < 1.0; x = x + 0.25) { ... }     // non-integer steps are explicit too
for (; i < limit; ) { ... }                               // every part is optional
for (;;) { ... }                                          // until `break` or `return`
```

- Header: `(init; condition; step)`. `init` is a declaration or an expression statement; `condition` is a `bool` (or an
  optional); `step` is an expression run after every iteration, including after `continue`.
- The variable declared in `init` is visible in the condition, the step and the body, and ends with the loop.
  A `const` loop variable cannot be stepped.
- Over a range of integers: `for (i in 0..n)`, over a collection: `for (x in v)`, and over a sequence (a view of `@std:range`, or
  anything with `next() -> T?`): `for (x in range(0, n).filter(isOdd))`, all below.

#### `for (i in a..b)`

Counts up by one. `a..b` stops before `b`, `a..=b` includes it, as in `match` patterns:

```fool
for (i in 0..v.len()) { ... }     // 0, 1, ... len - 1; `i` is a `usize`, like `v.len()`
for (i in 1..=10) { ... }         // 1 to 10
for (const i in 0..n) { ... }     // `i` cannot be changed in the body
```

- Both ends are integers of the same type; convert one with `as` when they differ. A literal takes the type of the other end. When both
  are literals, `i` takes the integer type its uses ask for, otherwise `i32`.
- Each end is evaluated once, before the loop, `a` first. A range with nothing in it (`3..3`, `5..0`) runs zero times: to count down or by
  another step, write the three-part `for`.
- `i` is a copy of the counter: changing it does not change the walk. `a..=b` may end at the largest value of the type (`0..=255` for a `u8`).
- A range has no elements to refer to (`&i` is an error). Here and in `match` patterns `a..b` is read by the loop itself and needs no
  import. Anywhere else it is a value, the view `range(a, b)` of `@std:range` (`(0..n).stepBy(2)`, `(1..=9).sum()`), which needs
  `#import @std:range;`; a `for` over such a view (`for (i in (0..n).rev())`) is the loop over a sequence below.

#### `for (x in collection)`

A loop over the elements of a collection, with four spellings that say how the element is held:

```fool
for (x in v) { ... }              // `x` is a mutable copy of each element (a `T`)
for (const x in v) { ... }        // `x` is an immutable copy (a `const T`)
for (&x in v) { ... }             // `x` is a reference to the element (`&T`): changes it in place
for (x: &auto in v) { ... }       // the same, spelled with the type
for (&const x in v) { ... }       // `x` is a read-only reference (`&const T`): no copy
for (x: &const auto in v) { ... } // the same, spelled with the type
```

- Reference forms copy nothing: for a class element use `.` (`p.x = 1`), for a number `*x`. They are the only forms for elements that
  need a drop (`String`, a class with a destructor): copying one out would be a second owner, and the compiler says so.
- The loop is written out as a walk with an iterator: `for (var it = v.iter(); it.hasNext(); ) { var x = *it.next(); ... }`.
  **Any type with `iter()` can be looped over**; `iter()` is always the default walk:
  - `iter()`, the **default**. Usually it takes `this &self` and its `next()` gives `&T`, so the loop may change the elements
    (`Vec<T>` and `Span<T>` return an `Iter<T>`). A collection whose elements must never change (a set, where changing an
    element would break its hash) has only this one walk, and its `next()` gives `&const T`.
  - `constIter()`, an **extra read-only** walk, only for a collection whose `iter()` can change the elements: it takes
    `this &const self` and its `next()` gives `&const T`. `Vec<T>` and `Span<T>` return a `ConstIter<T>`. `HashMap<K, V>` walks
    entries: `next()` gives a `MapEntry<K, V>` (`iter()`) or `ConstMapEntry<K, V>` (`constIter()`) with `key()` (read-only) and
    `value()`, so `for (&const e in map) { use(*e.key(), *e.value()); }` and `for (&e in map) { *e.value() += 1; }`; the order is the
    order of the slots, not of insertion. A type with
    `constIter()` and no `iter()` cannot be looped over.
- The read-only forms (`x`, `const x`, `&const x`, `x: &const auto`) use `constIter()` when the collection has it (so they work
  through a `&const` view) and `iter()` otherwise. Either way they never change an element: a `&const x` loop over
  `iter()` still makes `x` a `&const T`, and `*x = 1` is an error.
- `&x` / `x: &auto` change the elements, so they need `iter()` on a collection that may be changed, and an iterator whose `next()`
  gives `&T`. Each of these is an error that says to write `&const x` instead:

| Mistake | Error |
|---|---|
| `&x` over a read-only collection (`v: &const Vec<i32>`) | `cannot loop with '&x' over 'Vec': it is read-only here, ...` |
| `&x` over an `iter()` whose `next()` gives `&const T` | `cannot loop with '&x' over 'T': its 'iter()' gives read-only elements ...` |

- Any loop over a type that has `constIter()` but no `iter()` is an error: `cannot loop over 'T': it has 'constIter()' but no
  'iter()'; ...`. Name the walk `iter()` and have its `next()` give `&const T`.

- A reference kept from a call keeps its `const`: `var r = v.constIter().next(); *r = 1;` is an error, also when the type of `r`
  is not written.
- `break` and `continue` work as in every loop. The iterator points into the collection: adding or removing elements while
  looping over it is a mistake the compiler does not catch yet.
- A tuple element is taken apart in the header, as `var (a, b) = ...;` does: `for ((name, age) in pairs) { ... }`, `for (const (a, b) in v)`.
- Not yet: a ruleset (`Iterable`) that names the protocol. The adaptors (`transform`, `filter`, `enumerate`, ...) are views, below.

#### `for (x in sequence)`

A value with `next() -> T?` and no `iter()` is a **sequence**: the views of `@std:range` (`range(0, n)`, `v.walk()`, every
adapter) and any class of your own with that method. The loop pulls from a copy of it until `next()` gives null:

```fool
for (x in range(0, 20).filter(isEven).take(4)) { ... }      // 0, 2, 4, 6
for (i in (0..10).stepBy(3)) { ... }                         // 0, 3, 6, 9
for (p in v.walk()) { *p = *p * 2; }                         // a walk's values are pointers to the elements
for ((x, y) in zip(xs.walk(), ys.walkConst())) { *x += *y; }
for (token in lexer) { ... }                                 // `lexer` has `fn next(this &self) -> Token?;`
```

- It is written out as `for (var it = s; ; ) { var n = it.next(); if (n == null) { break; } var x = n; ... }`: `s` is copied (or
  moved) into the loop, so a sequence kept in a variable is not moved on by the loop.
- The value forms only: `x`, `const x` and `(a, b)`. A sequence gives values, not elements to refer to, so `&x` and `&const x` are
  errors; the values of a walk are pointers already (`walk()` gives `*T`, `walkConst()` `*const T`).
- A type with `iter()` keeps the walk above, even if it also has `next()`.
- The loop is chosen from the declared types, so a sequence whose type the checker cannot name yet needs it written: after
  `const v: Vec<i32> = r.collect();` (not `const v = ...`) `for (p in v.walkConst())` is the loop over a sequence.
- Single-file checking (`foolc file.fl`) loads the modules the file imports, so these rules are reported there too.

### Errors

An error is a value. A function that can fail says so in its return type: `T!E` is `Result<T, E>` (`Result` is an ordinary generic enum of
`std:core`, `Ok(T)` or `Err(E)`), so it is built with `Result::Ok(v)` / `Result::Err(e)` and taken apart with `match` like any enum.

```fool
enum ParseError { Empty, Bad(i32) }
enum AppError { Parse(ParseError), TooBig }

fn parse(n: i32) -> i32!ParseError { ... }

fn limited(n: i32) -> i32!AppError {
    const doubled: i32 = try parse(n);          // the value, or `return Err(AppError::Parse(error))`
    if (doubled > 100) { return Result::Err(AppError::TooBig); }
    return Result::Ok(doubled);
}

fn run(n: i32) -> void! {                       // `T!`: any error; `void`: no value
    try limited(n);
    if (n == 7) { return Result::Err(Error::new("seven is taken")); }
    return Result::Ok();
}
```

- `T!` without a type after the `!` is `Result<T, Error>`: **any error**. `Error` (`std:core`) keeps text: `typeName()`, `variantName()` (for
  an enum), `message()` and `toString()` (`ParseError::Bad`, `Refused: no such user`). The message is what the error's own `message()` gives, when
  its type has one (the ruleset `HasMessage`: a result of `String` or `StringView`), or the error itself when it is a `String` or
  `StringView`. The original value is not kept yet. `Error::new("...")` makes one from a text.
- `void!E` and `void!` are functions with nothing to return but success: `Result::Ok()`, matched as `Result::Ok()` or `Result::Ok`.
- `try expr` takes a `Result<T, E>`: when it holds a value, that value is the result of `try`; when it holds an error, the **function returns
  that error** (as `Err`) at once. The function must itself return a `Result<_, E2>`. When `E2` is not `E`, the first rule that fits applies:
  1. `E2` is `Error`: the error is converted to one.
  2. Exactly one variant of the enum `E2` holds only an `E`: the error is wrapped in it.
  3. No variant holds only an `E`, and exactly one holds only an `Error`: the error is converted and wrapped in it.
  4. `E2` is a class with a conversion `ctor ~From<E>(this &out self, error: E)` (see "Conversions"): it builds the `E2`. Each
     source type is its own constructor, so one error class can take several errors (`~From<ParseError>`, `~From<IoError>`).
     It is the only way a class takes an error: a `static fn from` is an ordinary function, which `try` does not call.

  Otherwise it is a compile error that says what to write.
- `try` can stand in a declaration (`var a = try f();`), an assignment, an argument, inside a `return` (`return Result::Ok(try f());`) or
  alone as a statement (`try f();`). It may also be in the condition of an `if`, `else if` or `while` (tested again on every
  turn) and on the right side of `&&` / `||`, where it runs only when that side does. It does **not** stand in a `for` head or a
  `match` arm: write `var r = try f();` first. Everything runs in written order: in
  `f(a(), try b())` the call of `a` comes first, and it has already run when `b` gives an error.
- Not yet: `try { ... } catch (e: E) { ... }` blocks, getting the original value back from an `Error` (`error.as<ParseError>()`), panics caught at task boundaries, and fallible allocation
  (`try v.push(x)`).

### `match`

`match` takes an enum value apart: it runs the first arm whose variant the value holds and gives that arm the payload.

```fool
enum Shape {
    Circle(f64),
    Rect(f64, f64),
    Empty,
}

fn area(shape: Shape) -> f64 {
    match shape {
        Shape::Circle(r) => { return r * r * 3.14; }
        Shape::Rect(w, h) => { return w * h; }
        Shape::Empty => { return 0.0; }
    }
}

match shape {
    Shape::Rect(w, _) => { width = w; }     // `_` in the parentheses skips a payload value
    Shape::Circle => { width = 1.0; }       // no parentheses: the payload is not named
    _ => { }                                // everything else
}
```

- An arm is `Enum::Variant` (optionally `(a, b, ...)`) or `_`, then `=>` and a **block**. Arms are tried in order; a
  comma between arms is allowed and optional.
- The names in `(...)` are new read-only locals, one per payload value, typed as the variant declares, and visible only in
  that arm. With parentheses the count must equal the variant's payload; without them the payload is simply not named.
- Every variant must be covered, or the last arm must be `_`: `match is not exhaustive: missing Shape::Rect (or add a '_'
  arm)`. A variant handled twice, an arm after `_`, a variant the enum does not have, and arms naming different enums are
  errors. The value must be the enum the arms name.
- A `match` that starts a statement is the statement form above: it has no value, and a function whose every arm returns
  counts as returning on all paths. Anywhere an expression is expected, `match` is an expression (next section).
- A payload position may hold a pattern of its own (see below). Generic enums match like any other.

#### Patterns inside patterns

A payload can be taken apart further, and compared with values:

```fool
match found {
    Found::Some(Shape::Circle(r)) if r > 10 => { big(r); }
    Found::Some(Shape::Rect(w, 0)) => { flat(w); }          // a value in a payload: `0`, `'a'..='z'`, `1 | 2`, `"text"`
    Found::Some(_) => { }
    Found::Nothing => { }
}
```

- Arms are tried in order; an arm runs when every part of its pattern matches (and its guard holds).
- Coverage looks inside the patterns: `Some(Shape::Circle(r))` and `Some(Shape::Empty)` together cover `Some`. When values
  are left out, the error names the first one of each variant: `match is not exhaustive: missing Found::Some(Shape::Empty)`.
  An arm with a guard covers nothing, and numbers and strings are covered only by `_` or a name.
- An arm that can never run, because the arms before it take everything it matches, is an error, and so is one part of a
  `|` pattern. A `_` after every variant is allowed: it stands for variants added later.
- Guards and patterns inside patterns work on an enum that owns a value needing a drop (a `String` or a class with a
  destructor in a payload). Each arm is first tested where the value is: a guard sees such a payload through a `&const`
  reference and a number as a copy. Only the arm that matched takes the payload, which is dropped once, as usual.

#### Several variants with one action

`|` joins variants of one enum that share an arm, also inside another pattern:

```fool
match mode {
    Mode::Read | Mode::Write => { open(); }
    Mode::Send => { send(); }
}

match found {
    Found::Some(Shape::Circle(_) | Shape::Empty) => { round(); }
    Found::Some(_) | Found::Nothing => { }
}
```

- The arm's code exists once; it runs when any of the variants matches. A guard after them belongs to all of them.
- Such a pattern cannot name payload values, because the variants need not carry the same ones: write `_` (or leave the
  parentheses out), or give each variant its own arm.
- There is no fall-through from one arm to the next.

#### `@unreachable()`

`@unreachable()` marks a place the program never gets to, where the compiler cannot see that for itself:

```fool
match n % 3 {                     // n: u32
    0 => { return "low"; }
    1 => { return "mid"; }
    2 => { return "high"; }
    _ => { @unreachable(); }      // the compiler does not know that `n % 3` has no other value here
}

const step = match n % 2 { 0 => 1, 1 => 2, _ => @unreachable() };
```

- It is a statement of its own, or the whole value of a match arm. Nothing after it runs, so a function may end with it
  without a `return`, and an arm with it has no say in the type of the match.
- A debug build stops the program there (a trap). A `--release` build trusts it, and the optimizer removes the checks that
  lead to it: **reaching it then is undefined behaviour**, as with `std::unreachable()` in C++. When you are not certain, use
  `Panic::abort("...")`, which stops with a message in every build. A call like that (a function that returns `!`) may also be the
  value of an arm.

#### Matching on values, and guards

A `match` also takes numbers, characters, booleans and strings apart, and any arm may have a guard:

```fool
fn kind(n: i32) -> i32 {
    return match n {
        0 => 100,
        1 | 2 | 3 => 200,            // alternatives with `|`
        10..=19 => 300,              // a range: `a..=b` includes b, `a..b` stops before it
        -1 => 400,
        k if k > 1000 => 500,        // a lowercase name takes the whole value; the guard decides
        _ => 0,
    };
}

match shape {
    Shape::Circle(r) if r > 10.0 => { big(r); }     // a guard sees the payload names
    Shape::Circle(r) => { small(r); }               // tried when the guard was false
    _ => { }
}

match command {          // a `StringView` or `String`
    "start" => { ... }
    "stop" | "halt" => { ... }
    _ => { ... }
}
```

- A pattern is a literal (`1`, `-1`, `'a'`, `true`, `"text"`, `1..=5`), alternatives joined with `|`, a lowercase name, or
  `_`. A name starting with a capital letter is read as a forgotten `Enum::` and is an error.
- A match on values must be exhaustive: end with `_` or a name without a guard (`match is not exhaustive: values are not
  all listed`); `true` and `false` both listed are enough for a `bool`. A guarded arm never counts as covering its value, or
  its variant.
- Arms are tried in order and only the first whose pattern and guard hold runs. Both forms work (statement with blocks,
  value with expressions).
- Strings are compared with `equals`, so the value must be a `String` or `StringView`.
- A match on values or with guards runs in its turn, after what is written to its left: in `a() + match b() { ... }`, `a` runs first.
- A match on values or with guards is written out as a sequence of tests, so as a value it follows the same rule as `try`: it
  may be in an expression statement, a declaration, a `return`, or the condition of an `if`, `else if` or `while`. A `while`
  runs it again before every test. It may also be on the right of `&&` / `||`, where it runs only when the left side does
  not decide. It is not allowed in a `for` head or in an arm.

#### `match` as an expression

`match` gives a value when it is used where an expression belongs: after `return`, `=` or `const`/`var`, as an
operand, as an argument, or inside another arm. Each arm is `pattern => expression`, and arms are **separated by commas**
(the last comma is optional).

```fool
fn area(shape: Shape) -> f64 {
    return match shape {
        Shape::Circle(r) => r * r * 3.14,
        Shape::Rect(w, h) => w * h,
        Shape::Empty => 0.0,
    };
}

const code: i32 = match mode { Mode::Read => 1, Mode::Write => 2, _ => 3 };
```

- The patterns, payload names, exhaustiveness and `_` rules are the same as for the statement. The payload names are
  visible in their own arm's expression only.
- An arm gives an expression, not a block: `Shape::Empty => { 0.0 }` is an error (there are no block expressions). Only
  the first token decides the form, so to use a `match` as the first thing of an expression statement, put it in
  parentheses.
- All arms must agree on one type: the first arm with a known type sets it and every other arm must convert to it
  (`the arms of a match give different types: ...`). With a declared type (`const c: i64 = match ...`) the arms are
  converted to that type.
- Only one arm runs; the others are not evaluated.

### `break`, `continue`, `return`

`break` and `continue` apply to the innermost loop and are errors outside one. `return value;` / `return;` must match
the function's result type, and the checker verifies that every path returns.
A loop that cannot end on its own (`while (true)`, `for (;;)`, a condition that is a constant `true`) and has no `break` of
its own (one in a nested loop or a lambda does not count) never completes, so nothing after it is needed or runs, as with Rust's `loop`.

### Compile-time `@if`

```fool
@if (def(DEBUG)) { log_it(); } @elif (LEVEL == 2) { other(); } @else { fallback(); }
```

The condition is a compile-time constant. Only the selected branch is compiled and checked; the others are pruned.

---

## 7. Expressions

### Operators, highest precedence first

| Level | Operators |
| :--- | :--- |
| 1 | postfix: call `f(x)`, index `a[i]`, member `a.b`, path `a::b`, `opt!` (the value of an optional) |
| 2 | prefix: `-x`, `!x`, `*p`, `&x`, `await x` |
| 3 | `as` (explicit unchecked cast), `as?` and `as!` (checked number conversions, see Casts) |
| 4 | `*  /  %` |
| 5 | `+  -` |
| 6 | `<<  >>` |
| 7 | `&` |
| 8 | `^` |
| 9 | `\|` |
| 10 | `==  !=  <  <=  >  >=` |
| 11 | `&&` |
| 12 | `\|\|` |
| 13 | `..`  `..=` ranges: `a..b` is `range(a, b)` and `a..=b` is `rangeInclusive(a, b)` of `@std:range` (see Ranges) |
| 14 | `c ? a : b` (choose a value) |
| 15 | `=  +=  -=  *=  /=  %=  &=  \|=  ^=  <<=  >>=` assignments, right associative |

**Choosing a value: `c ? a : b`.** The value of `a` when `c` holds, else of `b`; only that side runs. The condition is a `bool`
or an optional, as for `if`: `opt ? opt.size() : 0` and `p != null ? p.size() : 0` narrow `opt` and `p` in the first side (and
`p == null ? 0 : p.size()` in the second). The two sides have one type: a typed side gives its type to a literal one
(`n > 0 ? count : 0`), and `null` on one side makes an optional (`found ? item : null` is a `T?`). A `?:` inside another needs
parentheses, `a ? b : (c ? d : e)`, so a chain is never read two ways; for more choices use a `match` or an `if` chain. Fool has
no `??`: write `opt ? opt : fallback`.

**`opt!`** is the value of an optional, and the program stops (`'!' found no value (the optional is null)`, with the place) when
it holds none, in every build. It is for the value you know is there (`map.get(&key)!`, `find(id)!.name`); an optional the flow
has already checked (`if (opt) { opt! }`) costs nothing. Where it may really be null, check it with `if (opt)` instead.

`!` is logical not and takes a `bool`; `~` flips the bits of an integer. Each refuses the other's operand: `!count` is an error, write
`count == 0`. `~` keeps the type, so `~(0 as usize)` is the largest `usize`; in `x & ~7` the literal takes the type of `x`.

`++x` / `x++` add 1 to an integer or a float in place (`--` takes 1 away), so the operand must be a mutable place without effects,
as for `+=`. The prefix form gives the new value and the postfix form the old one: `var a = i++;` keeps `i`'s value before the step.
Used as a statement (`i++;`, a `for` step) the two are the same. Of a class, both call its `operator++` / `operator--`.

`<<` and `>>` shift an integer (`>>` keeps the sign of a signed value). The amount may be of any integer type; it is taken modulo
the width of the value, so a shift is never undefined. The lexer keeps `>>` as two `>` so that `Vec<Vec<T>>` closes two lists;
two adjacent `>` in an expression are one shift. `a op= b` means `a = a op b` for built-in types, and reads and writes `a` as two
evaluations, so `a` must be a place without effects (a variable, fields, `*p`, `p[i]` with simple indices); otherwise write it out.

**Overflow and division by zero.** In a debug build, `+`, `-`, `*` and `-x` of a signed integer that do not fit stop the program
with `file:line:column: integer overflow`; a release build wraps them. Unsigned arithmetic wraps in every build, as in C (hashes
and counters rely on it). A division or remainder of integers by zero stops the program in every build (`division by zero`), and
so does the smallest signed value divided by -1. Code that wants a defined result at the edges calls `@std:math`'s
`checked`, `wrapping` and `saturating` functions; constants are checked while compiling (`-128` as an `i8` is a constant, not a
negation that overflows).

**Checking and building agree.** A check (`foolc file.fl`, `foolc --project`) compiles every function to LLVM IR as a build does
(without debug info and without writing anything) and reports what a build would refuse, so a file that checks also builds. Both
target the host unless `--target` says otherwise; a single platform file whose target is not the host (`fs@posix.fl` on Windows)
is checked for the first common target it belongs to.

### Operators of classes

A class gives meaning to an operator by declaring a method named `operator<op>` (the receiver is the left operand):

| Written | Means | Declared as |
| :--- | :--- | :--- |
| `a + b` (also `- * / % & \| ^ << >> == != < <= > >=`) | `a.operator+(b)` | `fn operator+(this &const self, other: T) -> R` |
| `a += b` (also `-= *= ...`) | `a.operator+=(b)` | `fn operator+=(this &self, other: T)` |
| `a[i]` | `*a.operator[](i)` | `fn operator[](this &auto self, index: usize) -> &auto E` (or `this &self` / `-> &E`) |
| `*it` | `*it.operator*()` | `fn operator*(this &self) -> &E` (no parameter: the prefix `*`) |
| `++it`, `it++` (also `--`) | `it.operator++()` | `fn operator++(this &self)` |

The parameter may be a value or a reference (`&const T`; the operand is then passed by reference, so it must be a place). A class
may overload an operator by the operand's type, as any method (`operator*(k: i64)` and `operator*(other: &const Money)`): the
right operand chooses, by the rules of "Overloading". `operator*` without a parameter is the prefix `*`, and may exist beside them.

The prefix `*` makes a class behave like a pointer, as a C++ iterator does: `*it` is the element its `operator*` returns a
reference to, so `*it = x`, `*it + 1` and `(*it).member` work, and a `&const E` result makes it read-only. It applies only to a
class value: `*p` of a pointer or a reference still dereferences it. The stdlib iterators (`Vec`, `Span` and `HashMap`'s `iter()`
and `constIter()`) have it, with `advance()` to step past the current element:

```fool
var it = v.iter();
while (it.hasNext()) { *it = *it * 2; it.advance(); }
var entries = ages.iter();
const first = (*entries).key();
```

They also have the C++ pair of positions: `begin()` is the first element and `end()` one past the last, `++it` / `--it` move, and
`==` / `!=` compare positions. `rbegin()` / `rend()` walk backwards, and the `c` forms (`cbegin()`, `cend()`, `crbegin()`,
`crend()`) are read-only. `begin`, `end`, `rbegin` and `rend` are const pairs, so on a `const` collection or through `&const`
they give the read-only iterators, as in C++. `Vec` and `Span` have all of them; `HashMap` has `begin()` / `end()` and `cbegin()` / `cend()` (its slots
have no order, so no backwards walk). `for (x in v)` still uses `iter()`:

```fool
for (var it = v.begin(); it != v.end(); ++it) { *it = *it * 2; }
for (var it = v.crbegin(); it != v.crend(); ++it) { total = total * 10 + *it; }
```

The `Vec` and `Span` iterators also move by more than one: `it + n` and `it - n` give a new position, `it += n` and `it -= n`
move `it`, `it[n]` is the element `n` steps away, and `<`, `<=`, `>`, `>=` compare positions (for the backwards walk, `rbegin()`
comes first). `a.to(&b)` is the number of steps from `a` to `b` as an `isize`: negative when `b` comes first, so its sign says the
direction (`v.begin().to(&end)` is the length, `end.to(&begin)` its negative). Going outside `begin()` .. `end()` stops the program,
and so does comparing positions of different collections. Like a `const` pointer, a `const` iterator still writes through `*`
and `[]`; only the read-only iterators (`cbegin`, `crbegin`, `constIter`) cannot. `HashMap` iterators only step forward.

`operator[]` returns a reference, which is why `a[i] = x`
and `a[i] += x` work. An operator that returns `&Self` (`return self;`) can be chained: `text << "a" << "b"`. The left operand
may be any expression whose class is known: a variable, a field (`scanner.text << "x"`), a call's result or `*p`; the same
holds for ordinary method calls. `this &self` operators need a mutable left operand, as a call of the method would.

### Casts

| Spelling | Use |
| :--- | :--- |
| `x as T` | unchecked C-style conversion for FFI and low-level code; wraps instead of failing |
| `x as? T` | a number to another number type, giving `T?`: null when the value does not convert exactly |
| `x as! T` | a number to another number type, giving `T`: the program stops when the value does not convert exactly |
| `@static_cast<T>(x)` | numeric conversions, `*void` ⇄ `*U`, `&T` → `*T`, adding `const`; constants that do not fit are errors |
| `@reinterpret_cast<T>(x)` | pointer ⇄ pointer, pointer ⇄ pointer-sized integer |
| `@bit_cast<T>(x)` | reinterpret the bytes of a value of exactly the same size |
| `@dynamic_cast<*T>(x)` | checked downcast of an interface view; `null` when the dynamic type differs (type-checked only) |

**Checked number conversions.** `as?` and `as!` convert between integers and floats only when nothing is lost: an integer in the
target's range (`-1 as? u8` is null, `200 as? u8` is 200), a float that is whole and in range (`2.5 as? i32` and NaN are null),
an integer the float holds exactly (`16777217 as? f32` is null) and a float the narrower float holds (`0.1 as? f32` is null;
NaN stays NaN). `as?` gives `T?` to handle; `as!` gives `T` and stops the program with `the value does not fit in 'u8'` and the
place, in every build, so code reads "convert, and handle the failure" or "convert; I am sure" instead of "cast and hope". A
constant that never converts is an error (`300 as! u8`). They do not convert classes: a reference to a derived class already
converts to its base, and a checked cast down to a derived class needs the class tables of `virtual`, which are not there yet.

### Size and alignment

`@size_of<T>()` and `@align_of<T>()` are `usize` values: the size and the alignment of `T` in bytes, as laid out for the target
(`T` may be a primitive, pointer, class, enum or a type parameter, which then means the argument of the instance). They are what
a collection needs to allocate its buffer (`count * @size_of<T>()`). They are computed by the backend, so they cannot be used in a
`constx` initializer yet.

### Computed types: `@type_of` and type functions

A type can be computed from an expression or from other types, wherever a type is written (variables, parameters, results,
fields, generic arguments, casts, `@size_of<...>`):

```fool
var small: i32 = 5;
var big: @type_of(small) = 7;                          // i32
var exact: @ref_type_of(small) = &small;               // &i32: a place is a reference

fn add<A, B>(x: A, y: B) -> @type_of(x + y) { return x + y; }   // the parameters are in scope in the result
fn twice(x: i64, y: @type_of(x)) -> i64 { ... }                  // and in the types of the parameters after them

var r: @type_of(halve(@declval<f64>())) = 1.5;         // @declval<T>(): a value of T, only for its type
```

| Form | Gives |
| :--- | :--- |
| `@type_of(expr)` | the type of `expr`, with a reference removed (`&T` gives `T`; pointers stay). Like C++ `std::remove_cvref_t<decltype(expr)>` |
| `@ref_type_of(expr)` | the exact type: a variable, field, element or dereference is `&T` (`&const T` when read-only); like C++ `decltype((expr))` |
| `@declval<T>()` | a value of `T` that does not exist: only inside `@type_of`, `@ref_type_of` and ruleset requirements (an error elsewhere) |
| `@remove_ref<T>` | `T` without a reference |
| `@remove_const<T>` | a pointer or reference to a mutable pointee (`*const i32` gives `*i32`) |
| `@pointee<T>` | what a pointer or reference points to |
| `@result_of<F, A, B>` | the result of calling the function type `F` with arguments of types `A`, `B` |
| `@if_type<(cond), A, B>` | `A` when the constant `cond` is true, else `B`; the condition is written in parentheses |

The expression of `@type_of` is checked but never evaluated: nothing runs, moves or drops, and no code is generated
(`@type_of(count_call())` does not call it). Inside a generic it is worked out for each instance. A type that depends on itself
(`fn f() -> @type_of(f())`) is an error. The condition of `@if_type` is folded from literals and their operators; `@size_of`
cannot be part of it yet.

### Calls

Positional, named (`width = 100.0`), with defaults filled in. A call through a variable that still holds its lambda uses
the lambda's parameter names; through any other function value it is positional.

### Struct literals

Braces fill a value's fields, by name or in order:

```fool
struct A { pub a: i32; pub b: StringView; }
var x: A = { 1, "hello" };                // in order
var y: A = { .a = 2, .b = "hi" };         // by name
var z = A { .a = 3, .b = "yo" };          // the type before the braces
```

- `Type { .field = value, ... }` names the fields. Every field is given, except an optional one (it starts as `null`) and one with
  `requires` that the instance does not have.
- `Type { v1, v2 }` fills the fields **in declaration order**; a base class (`super`) comes first. Values may stop before the
  optional fields at the end. Too many or too few values is an error. Every field must be visible to the code that writes the braces
  (a type with a private field it cannot see is built by name or by a constructor).
- Values and `.field = value` pairs cannot be mixed. A literal is not allowed where it would be read as a block (an `if` / `while`
  condition).
- **Braces without a type** take the type of the place they go to: a declaration with a type, an element of a list, an argument, an
  assignment, a `return`. `var p = { 1, 2 };` has no such type and is an error.

  ```fool
  fn origin() -> Point { return { 0, 0 }; }
  p = { .x = 7, .y = 8 };
  var grid = Vec<Vec<i32>> { { 1, 2 }, { 3 } };   // inner braces: the element type
  total({ { 1, 2 }, { 3, 4 } });                  // a parameter 'points: InitList<Point>': the braces are the list itself
  ```

  Where the type is not written, the braces fill only public fields (write the type in the type's own code to reach private ones),
  and these rules are checked when the code is lowered, so also inside generic code.
- **Braces never call an ordinary constructor.** Once a type declares a constructor, braces no longer fill its fields outside its own
  code (its methods and constructors), so its invariants hold. `@implicit ctor ~fields;` in the type's body allows them again, where
  that member is visible (`pub`, `pkg`, `mod`, or private):

  ```fool
  class Range {
      priv lo: i64;
      priv hi: i64;
      pub ctor of(this &out self, lo: i64, hi: i64) { ... }
      mod @implicit ctor ~fields;             // braces work in this module
  }
  ```
- A type with a destructor is built by braces only in its own code.

### Lists

Braces with plain values build a value from a list when the type has a list constructor:

```fool
var v = Vec<i32> { 1, 2, 3 };
var names: Vec<String> = { first, second };       // the declaration gives the type
var empty = Vec<i32> {};
var grid = Vec<Vec<i32>> { Vec<i32> { 1, 2 }, Vec<i32> { 3 } };
```

The list constructor is `ctor ~From<InitList<T>>` with one `InitList<T>` parameter (`@std:core`):

```fool
class Path {
    pub points: Vec<Point>;
    pub ctor ~From<InitList<Point>>(this &out self, items: InitList<Point>) {
        self.points = Vec<Point>::withCapacity(items.len());
        while (!items.isEmpty()) { self.points.push(items.take()); }
    }
}
var path = Path { a, b, c };                      // Path's ~From<InitList<Point>>
```

- **A list constructor wins**: for a type that has one, `{ v1, v2 }` and `{}` are always its list, never its fields in order (even
  with `@implicit ctor ~fields;`, which then allows only `{ .field = value }`).
- `~` marks the constructors the language calls by itself, so their names never clash with ordinary ones. `~From<InitList<T>>`,
  `~From<T>` (conversions, below) and `~fields` exist so far.
- The values are evaluated left to right and **moved** into the list; `take()` moves them out again, first to last. Nothing is copied, so
  types with a destructor work, and values the constructor does not take are dropped.
- Each value must fit the element type (`value 2 of the list`), and a literal takes that type.
- A type with constructors but no list constructor is an error for `{ v1, v2 }`.
- Inner braces are of the element type, and braces without a type work wherever the place gives one (see "Struct literals").
  A macro written `for Type` ([macros.md](macros.md)) takes the braces of a declaration first.
- An `InitList` lives in the function that wrote the braces: use it up in the constructor and do not store it. `take()` moves the
  next value out; `takePlace()` gives a pointer to it instead, for a constructor that moves its fields out one by one
  (`@ptr_read(&entry.key)`), and the list no longer drops it.

**Maps** are built, replaced and updated from a list of `KeyValue<K, V>` (`pub key`, `pub value`, `@std:core`):

```fool
var ages: HashMap<String, i32> = { { "ann", 31 }, { .key = "bob", .value = 27 } };
ages.update({ { "eve", 35 }, { "ann", 32 } });    // new keys are added, a key already there gets the new value
ages = { { "dan", 22 } };                         // a new map; the old one is dropped
```

A later entry with the same key wins. `KeyValue` only carries the values in: the map's entries are read through `MapEntry` /
`ConstMapEntry`, whose `key()` is always `&const K`, so a stored key can never be changed (`*e.key() = k` is an error).

### Conversions

`ctor ~From<T>(this &out self, value: T)` converts a `T` into the type, and it runs **by itself** where a value of the type is needed
(a declaration with a type, an argument, an assignment, a field, a list element, a `return`):

```fool
class Meters {
    pub value: i64;
    pub ctor ~From<i32>(this &out self, value: i32) { self.value = value as i64 * 1000; }
}
const m: Meters = 3;
var s: String = "text";                           // String's ~From<StringView>
```

- Each source type is its own constructor (`~From<i32>`, `~From<StringView>`); the parameter is of that type.
- One conversion at most per value, never a chain. When more than one `~From` takes the value (`5` fits `~From<i32>` and
  `~From<i64>`), it is an error: convert it yourself first. Candidates are never ranked.
- A type's author decides what converts by which `~From`s they declare: keep them for conversions a reader expects.

### Pinned types

`@pinned` marks a class or struct whose values stay where they were built, because they point into themselves:

```fool
@pinned
class SmallString {
    priv data: *u8;          // points at `inline` while the text is short
    priv len: usize;
    priv inline: [u8; 16];
    pub ctor make(this &out self, text: StringView) { ...; self.data = &self.inline[0]; }
}
var a = SmallString::make("hi");   // built in a's own place
var b = a;                         // error: 'SmallString' is @pinned: it stays where it was built
```

- A constructor of a pinned type builds the object directly in its destination (the variable, field or element it initializes), so a
  pointer to its own fields stays valid.
- A place holding a pinned value is never read by value: not into a variable, an argument, a field, a list or a `return`. Use a
  reference (`&a`, `&const a`).
- A parameter takes a pinned type by reference, and only its constructors produce one (a function cannot return it by value).
- A type holding a pinned type by value is pinned too, and must say so with `@pinned`.
- A pinned type is not a type argument (`Vec<SmallString>` is refused when it is instantiated): generic code moves its values.
  Keep a pointer to it instead.

### Move-only types: `@no_copy`

A type without a destructor is plain data: `var b = a;` copies it and both stay usable. `@no_copy` makes such a type move-only,
for a value that stands for something there must be one of (a handle, a token, a capability) though dropping it releases nothing:

```fool
@no_copy
struct Handle { pub id: i32; }

var a = open(3);
var b = a;          // moves: `a` is empty now
peek(&a);           // error: use of moved value 'a'
```

- Its values follow the rules of a value that needs dropping (see "Ownership, moves and drops"): reading the whole value moves it,
  a field holding one is not moved out of its object (borrow it), and a struct or tuple holding one is moved too. Dropping it runs
  nothing.
- It can be moved, so it can be returned, passed, stored in a `Vec` (`@needs_drop<Handle>()` is `true`: generic code moves it) and
  taken out of a tuple by a structured binding. To forbid moving too, use `@pinned`.
- In C++ terms: a class with a destructor, or `@no_copy`, has its copy constructor deleted and keeps a (bitwise) move; `@pinned`
  deletes both. Fool has no user-written copy or move constructors.

---

## 8. Directives

| Directive | Meaning |
| :--- | :--- |
| `@target(os = "windows", arch = "x86_64", pointer_width = 64)` | include the following declaration only on matching targets; several `@target`s are OR'd, keys inside one are AND'd; `os = "posix"` matches linux, darwin and the BSDs |
| `@extern("C", link_name = "VirtualAlloc")` | declare a foreign function |
| `@intrinsic("llvm.sqrt")` | standard library only: a function without a body that is LLVM's operation for its argument type (`llvm.sqrt.f64`), or with `libm.` the C math function (`atan2` / `atan2f`); a constant evaluation runs foolc's own portable version |
| `@inline`, `@inline(always)`, `@inline(never)` | on a function or method (its declaration): a hint to inline it, always inline it (at `-O0` too), or never |
| `@align_as(N)` | alignment of a type |
| `@pinned` | a class or struct whose values stay where they were built ([Pinned types](#pinned-types)) |
| `@no_copy` | a class or struct whose values are moved, never copied, though it has no destructor ([Move-only types](#move-only-types-no_copy)) |
| `@format_pattern` | a struct that is a format pattern (`FormatPattern`): only a string literal, checked while compiling, or a value of the type converts to it (see Formatting) |
| `@if` / `@elif` / `@else` | compile-time conditional, at top level or inside a function |
| `$serialize(format = "json")` | make a class, struct or enum serializable; `format` is `json` (default), `binary` or `text` |

`@` is only ever a directive marker, never an operator. `serialize(x)` converts any serializable value to a
`StringView`; reflection is `&field_count(T)`, `&type_name(x)` and `&is_serializable(T)`.
`foolc --dump-reflection` prints what the checker derived.

### Foreign functions and platform code

`@extern("C")` calls a C function with the target's C calling convention, so what is true on one system is not true on
another. These rules come from bugs the CI found on macOS that Linux never showed:

- **Numbers from C headers differ between systems.** Flags such as `MAP_ANONYMOUS` (`0x20` on Linux, `0x1000` on macOS and the
  BSDs) or `O_CREAT` (`0x40` on Linux, `0x200` on macOS) are not portable. Never write such a number inline in a `@posix` file:
  declare a constant once per system and use its name.

  ```fool
  @target(os = "linux")
  @target(os = "android")
  const MAP_PRIVATE_ANON: i32 = 0x22;
  @target(os = "darwin")
  @target(os = "freebsd")
  @target(os = "openbsd")
  @target(os = "netbsd")
  const MAP_PRIVATE_ANON: i32 = 0x1002;
  ```

  `os = "posix"` covers Linux, macOS and the BSDs: use it only for functions whose signature is the same everywhere (`read`,
  `write`, `close`), never for a value. Look the numbers up in each system's own headers.
- **Variadic C functions are declared with `...`.** In a `.fex` interop file an `@extern` function may end its parameters with a
  bare `...` (`@extern("C") fn c_open(path: *const u8, flags: i32, ...) -> i32;`), and the call passes the extra arguments the
  way the target's C ABI passes variadic ones. On Apple arm64 (and some other ABIs) they go on the stack, so a variadic function
  must never be declared with fixed parameters instead (`fn c_open(path, flags, mode)` hands `open` a garbage mode there). The
  extra arguments get C's promotions (integers narrower than `i32` and `bool` become `i32`, `f32` becomes `f64`) and are limited
  to integers, floats, `bool` and pointers. `...` is not allowed on Fool functions, which use a type pack instead.
- **Check every target you change.** `foolc --target darwin-aarch64 --project -I stdlib` (and `linux-x86_64`,
  `windows-x86_64`, `wasi-wasm32`) checks the platform files of that target; `--emit-llvm` on a platform file shows which
  constant each target got. Code that runs is only proven by the CI jobs (Linux, macOS, Windows; ASan and UBSan on Linux).
- **The C `main` keeps argc and argv.** For a program's `fn main` foolc writes a C `main(argc, argv)` that stores both and
  defines `__fool_argc()`, `__fool_argv()` and `__fool_environ()` (the C `environ`, a weak reference: null where the C library
  has none). The text is the same on every system. `@std:sys:process` reads the arguments and the environment through them
  (Fool code has no other way to name a C global); on Apple systems it asks `_NSGetEnviron()` instead, and on Windows the
  arguments come from `GetCommandLineW`, so they are UTF-8 there too.

### Programs and processes (`@std:sys:process`)

```fool
#import @std:sys:process;

const n = Process::argsCount();                     // the arguments: getArg(0) is the program, a view valid until it ends
const code: i32? = Process::run("clang", { "--version" });   // exit code; null when the program could not be started
var home: String? = Env::get("HOME");               // null when unset; Env::set, Env::remove, Env::vars() -> Vec<EnvVar>

var cmd = Command::create("git");                   // a name without a folder is looked up on the PATH
cmd.arg("status").arg("--short").cwd("src").env("GIT_PAGER", "cat");
const out: ProcessOutput? = cmd.output();           // status, stdout, stderr (both pipes read at once)
var child = cmd.stdin(Stdio::Piped).spawn();        // a Child; check child.isStarted()
child.writeStdin("data");
const status = child.wait();                        // closes stdin first; waitWithOutput() also collects stdout/stderr
```

- **No shell.** Each argument reaches the program as it is; on Windows the command line is quoted the way the C runtime
  splits it again (blanks, quotes, backslashes before a quote). `envClear()` starts the child with no variables but the ones
  `env` sets; Windows compares variable names without regard to ASCII case.
- **Streams.** `Stdio::Inherit` (the default of `status` and `spawn`), `Piped` or `Null`. `output()` pipes stdout and stderr and
  gives the child a Null stdin unless the command sets them. Writing to the stdin of a program that has exited returns false; on
  POSIX the first piped stdin makes the program ignore `SIGPIPE` for that.
- **Exit codes.** The program's own number (Windows: the 32-bit code as an `i32`); on POSIX a program ended by a signal gives
  128 + the signal, as a shell reports it. A `Child` dropped without `wait` is left running.
- **Not yet:** WASI cannot start programs (every spawn fails) or change its environment; on Windows, pipes made at the same time
  on two threads may both reach both children (the handles are inherited as a whole, not listed per child).

`.env` files (`@std:sys:dotenv`):

```fool
var env = DotEnv::loadDefault();             // ./.env into the environment if it exists; variables already set are kept
var all: DotEnv? = DotEnv::load("prod.env", true);   // overwrite = true; null when the file cannot be read
var pairs = DotEnv::parse(text);             // only parse: pairs.vars (Vec<EnvVar>), pairs.errors; pairs.apply() sets them
for (i in 0..env.errors.len()) { /* env.errors[i].line, env.errors[i].message */ }
```

- One `KEY=VALUE` per line; blank lines and `#` lines are skipped, `export KEY=VALUE` is read as `KEY=VALUE`, and blanks around
  the key and around an unquoted value are trimmed. A key is letters, digits, `_`, `.` and `-`.
- An unquoted value ends at the line's end or at a `#` after a blank (`a#b` stays). `'single quotes'` are literal; `"double
  quotes"` read `\n \t \r \" \\`. After a closing quote only blanks and a comment may follow; a quoted value does not span lines.
- A malformed line is reported in `errors` (its line number and a constant message) and skipped; the rest is read. A key that
  appears twice keeps its later value.

### Macros

A declarative macro writes code from code. It is declared with `macro` and called with `$name(arguments)`; before the file is read as
code, each call is replaced by the macro's template with the arguments in its holes, so everything after that (the checker, the borrow
and drop rules, the code generator) only ever sees ordinary code. `foolc --expand file.fl` prints the file after this replacement.

```
macro swap(a: expr, b: expr) -> stmts {      /* [pub] macro name(parameters) -> what it produces { template } */
    var tmp = $a;                            /* $a is the hole of the parameter a */
    $a = $b;
    $b = tmp;
}

fn main() -> i32 {
    var x: i32 = 1;
    var y: i32 = 2;
    $swap(x, y);                             /* a statement: the call stands where the statements go */
    return x * 10 + y;                       /* 21 */
}
```

| Piece | Meaning |
| :--- | :--- |
| `name: kind` | a parameter. Kinds: `expr`, `stmt`, `block` (`{ ... }`), `type`, `ident` (one name), `path` (`a:b` or `a::b`), `literal`, `item` (one declaration), `nested` (braces nested to any depth), `tokens` (anything). The parser of the call checks that the argument is exactly one fragment of its kind |
| `name: kind...` / `kind?` / `kind = value` | any number of arguments (a list, only as the last parameter) / an optional one / a default |
| `-> expr`, `stmts`, `items`, `members`, `type` | what the macro produces, and so where its call may stand: in an expression, in a function body, at the top level of a module, in a class body, in a type |
| `$name` | the argument. An `expr` of more than one token is parenthesized, so `$twice(a + 1)` with the template `$x * 2` is `(a + 1) * 2` |
| `$for item in list { ... }` | the body once for each argument of a list parameter (`$item` is the argument) |
| `$if name { ... } $else { ... }`, `$if !name { ... }` | the first body when the parameter was given (a list: is not empty), else the second; chains with `$else $if` |
| `$ident("get_", name)` | one name made of string literals and arguments (a name, a number, a string) |
| `$str(x)` | the source text of the argument, as a string literal |
| `$error("text", x)`, `$note("text")` | report an error / a note at the call; the arguments are string literals and parameters |
| `name = value` in a call | an argument by the parameter's name |
| `$list...` | the elements of a list parameter separated by commas, to pass the list on: `$total($rest...)` |
| `$len(list)` | the number of elements of a list, as an integer literal |
| `$depth(x)`, `$dims(x)`, `$count(x)`, `$flat(x)` | for a `nested` parameter: the number of levels, the size of each level, the number of values, the values row by row (the last two also with `$for`) |
| `$( expr )` | a constant expression, evaluated while the macro expands (`constx` constants and `constx fn` of the macro's files; holes are filled first); its value is written as a literal |
| `$if $( cond ) { }` | chooses by a constant bool |
| `$name_of(target)` | the name a declaration introduces (for an attribute macro, see below); also usable inside `$ident(...)` |

A macro that declares locals is hygienic: the `var tmp` of `swap` is renamed in each expansion (`tmp$1`), so it never meets a `tmp` in
the arguments, and a `$for` body gets a fresh name per iteration. Macros are items like functions: private to their file unless
`pub`, shared by the module's files when `pub`, and imported with `#import lib;` (all the `pub` ones) or `#import {swap} from lib;`.
A template can call other macros, including its own (recursion ends with a `$if`; the depth limit is 64), and it calls them in the
scope of the file that wrote the template, so a `pub` macro can use the private macros of its own module.

A macro recurses over a list the way a function does, with the first element and the rest:

```
macro total(first: expr, rest: expr...) -> expr {
    $if rest { $first + $total($rest...) } $else { $first }      /* $total(1, 2, 3) is 1 + (2 + 3) */
}
```

**Attribute macros** are written `$[name(arguments)]` before a declaration (a function, type, `var`, or a member of a class). The macro's
first parameter is `target: item` and receives the declaration; the other parameters come from the arguments in the brackets. The
declaration stays as written and what the macro produces (`items` at module level, `members` in a class body) is added after it. Several
attributes in a row each see the declaration itself.

```
macro twin(target: item) -> items {
    fn $ident($name_of(target), "_twin")() -> i32 { return $name_of(target)() * 2; }
}

$[twin]
fn five() -> i32 { return 5; }       /* also declares five_twin() */
```

**Nested brace initializers.** A parameter of kind `nested` takes braces nested to any depth, so a matrix or a tensor (stored in one flat
buffer) can be written as it looks, and the macro reads the shape from the nesting. A macro declared `for Type` writes the initializer of
that type, so no call is written:

```
macro tensor_literal(init: nested) -> expr for Tensor {
    $put_values($put_dims(Tensor::create(), $dims(init)), $flat(init))     /* $dims({{1, 2, 3}, {4, 5, 6}}) is 2, 3 */
}

var m: Tensor = {{1, 2, 3}, {4, 5, 6}};      /* rank 2, 2 by 3; with {{{...}}} the rank is 3, and so on */
```

The rows must have the same shape (`the rows are not the same shape: element 1 is 2 but element 2 is 1`). Today the braces are read in
`var`, `const` and `constx` declarations that write the type; elsewhere write `$tensor_literal({ ... })`.

Every error names the call: an unknown macro, a missing, extra or ill-formed argument (with the macro's signature), a macro called
where its result does not fit (`produces statements, but it is called where an expression is expected`), and anything the template
reports. A function, variable, constant, type or path a template names (`helper()`, `Cell { ... }`, `Tone::High`,
`inner::secret()`, `u::triple(1)` through the macro file's own `#import util as u;`) is looked up in the macro's module first,
as that module sees it, private ones included: a `pub` macro may use a private helper, and a caller's own `helper`, `Cell` or
`inner` does not change it. A name that module does not have is looked up where the macro is called, with a warning (pass it
as an `ident` if that is meant). Code the caller writes still cannot use the macro module's private names, even on a value
the macro made. What is not there yet: procedural macros, and macros that rewrite the declaration an attribute is attached
to (attribute macros only add). See [macros.md](macros.md).

---

## 9. Implicit conversions

The compiler converts implicitly only when no information can be lost:

| Allowed implicitly | Needs an explicit cast |
| :--- | :--- |
| integer to a wider integer of the same signedness; unsigned to a strictly wider signed integer | narrowing, or changing signedness |
| `f32` to `f64`; an integer *literal* to a float type (`f(1)` for an `f64` parameter is `1.0`) | `f64` to `f32`; an integer value ⇄ float; `bool` ⇄ number |
| `&T` ⇄ `*T`; adding `const` to a view | removing `const`; changing a primitive pointee; integer → pointer |
| `T` to `T?` | `T?` to `T` (narrow it first) |
| class `A` to class `A` | class `A` to an unrelated class `B` |

This applies to initializers, assignments, `return`, call arguments, struct-literal fields, operands (one side must
convert to the other), `&&` / `||` operands and conditions. A type the checker cannot determine is never reported, so a
missed error is possible but a wrong one should not be.

---

## The standard library

The modules of `stdlib/` are described in their `.fo` files (the README lists them); this section covers the parts that need
more than a comment.

### Files and folders: `@std:io`

`#import @std:io;` brings the whole-file and folder functions (`Fs`), files with chosen modes (`File`, `OpenOptions`), paths
(`Path`, `PathBuf`) and their error (`IoError`); `@std:io:fs`, `@std:io:file`, `@std:io:path` and `@std:io:error` take one part.
Paths are `StringView`s in UTF-8; on Windows the wide (`...W`) functions of the system are called, so any name works, and both
`/` and `\` separate the parts.

```fool
#import @std:core;
#import @std:io;

fn build(out_dir: StringView) -> void!IoError {
    try Fs::createDirAll(out_dir);                           // every missing parent too
    var source = try Fs::readString("main.fo");              // String!IoError
    var target = Path::of(out_dir).join("main.txt");          // a PathBuf
    try Fs::write(target.asView(), source.asView());
    var entries = try Fs::readDir(out_dir);                  // Vec<DirEntry>: path, kind, name()
    for (&const entry in entries) {
        if (entry.isFile()) { IO::println(entry.name()); }
    }
    return Result::Ok();
}
```

- **Errors.** Every operation that can fail returns `T!IoError`; an ordinary failure (a missing file, no permission, a folder
  that is not empty) is an `Err`, never an abort. `IoError` has a `kind` (`IoErrorKind::NotFound`, `PermissionDenied`,
  `AlreadyExists`, `NotADirectory`, `IsADirectory`, `DirectoryNotEmpty`, `InvalidInput`, `Busy`, `Other`), the system's number
  `code` (`GetLastError()` / `errno`; 0 when the library found the problem itself), `is(kind)`, `message()` and `toString()`
  (`not found (os error 2)`). Because it has a `message()`, `try` turns it into the general `Error` in a `T!` function.
  `Fs::exists`, `isFile` and `isDir` return a plain `bool` (false when the path cannot be asked about).
- **Whole files** (`Fs`): `readBytes` (`Vec<u8>`), `readString` (the bytes as they are, unchecked), `write` / `writeBytes`
  (created or emptied first), `append` (created when missing), `copy(from, to)` (returns the bytes copied; on Windows
  `CopyFileW`), `rename(from, to)` (replaces a file at `to`), `remove` (a file or a link).
- **Metadata:** `Fs::metadata(path)` follows links, `Fs::linkMetadata(path)` describes the link itself; a `Metadata` has
  `kind` (`EntryKind::File`, `Dir`, `Symlink`, `Other`), `size` (bytes) and `modified` (a `SystemTime` of `@std:time`), and
  `isFile()` / `isDir()` / `isSymlink()`. `Fs::fileSize` and `Fs::modified` give one value.
- **Folders:** `createDir` (the parent must exist), `createDirAll` (an existing folder is fine), `removeDir` (empty only),
  `removeDirAll` (everything in it; links are removed, never followed), `readDir` (a `Vec<DirEntry>` without `.` and `..`, in
  the system's order) and `walk` (every entry at any depth, each folder before what it holds). A `DirEntry` has `path` (the
  folder given joined with the name), `kind` (of the entry itself: a link is `Symlink`), `name()`, `isFile()`, `isDir()`,
  `isSymlink()`.
- **Opening files:** `File::open(path, FileMode)` is the short form (`Read`, `Write`, `Append`; check `isOpen()`).
  `File::openWith(path, options) -> File!IoError` takes `OpenOptions`, built by chaining
  `OpenOptions::new().read().write().append().create().createNew().truncate()` (any subset: `read`, `write` or `append` is
  needed; `create`, `createNew` and `truncate` need writing; `truncate` with `append` is refused as `InvalidInput`).
  `createNew` fails with `AlreadyExists` when the file is there, atomically. An open `File` has `read`, `write`, `writeText`,
  `writeAllBytes`, `size()` and `close()`; it closes when dropped. On POSIX files are opened with `O_CLOEXEC`; on Windows
  with every sharing mode, so another program may read, rename or remove a file that is open, as on POSIX.
- **Paths:** `Path::of(text)` borrows a path; `parent()` (a `Path`), `fileName()`, `stem()` and `extension()` (views into the
  same text, empty when absent: `Path::of("a.txt").parent()` is `""`, `Path::of("/").fileName()` is `""`), `isAbsolute()`
  (`/x`; on Windows `C:\x` and `\\server\share\x`, not `\x` or `C:x`). `join(part)`, `withExtension(ext)`,
  `withoutExtension()` and `normalize()` build a `PathBuf`. `join` puts a separator only where one is missing, uses the one
  the path already has (the system's own, `Path::separator()`, when it has none), and an absolute part replaces the path.
  `normalize` works on the text only: `.` parts go, `..` takes back the part before it (a leading `..` of a relative path
  stays, one above a root goes), separators become single and the system's own, an empty result is `.`. `absolute()` makes a
  path absolute against the current folder and normalizes it (`GetFullPathNameW` on Windows). `PathBuf` owns its text:
  `push(part)` (chains), `pop()` (the last part removed; false when there was none), `setExtension(ext)`, `asPath()`,
  `asView()`, `toString()`, `==` with a view; `PathBuf::current()` and `PathBuf::setCurrent(path)` are the process's current
  folder.
- **Platforms.** Windows, Linux, macOS and the BSDs. On WASI the file system is not reached yet: every operation returns an
  `Other` error. `tests/run/filesystem.fo` and `tests/run/paths.fo` show all of it.

### Text on the console: UTF-8 everywhere

Text in a Fool program is UTF-8, and it stays UTF-8 on the way in and out: no program sets a locale or a code page.

- **Linux, macOS and the BSDs.** Standard input and output are bytes, and terminals use UTF-8, so nothing is converted.
- **Windows, a console.** Output to a console goes through `WriteConsoleW` as UTF-16 and input comes through `ReadConsoleW`,
  converted at that edge (`stdlib/io/sys/file@windows.fex`), so the console's code page never matters. A character split over
  two writes (a buffered `Output` may cut one) is shown once, whole; a pair of UTF-16 halves split over two reads is joined.
  Invalid UTF-8 shows as U+FFFD (�). Ctrl+Z at the start of a line ends console input, as in C and Rust. Rust's standard
  library works the same way.
- **Windows, a pipe or a file.** The bytes go through unchanged, invalid ones included.
- **What stays outside a program's reach.**
  - **C code called through FFI.** Its `printf` writes bytes that the console reads in its code page, so its non-ASCII text
    shows wrongly, and its own buffer may change the order against Fool's output (`fflush(stdout)` in the C code helps).
  - **PowerShell capturing output.** PowerShell decodes the output it captures or pipes on (`$x = ./prog`,
    `./prog | Select-String`) with `[Console]::OutputEncoding`, which is the OEM code page by default even in PowerShell 7.
    What a program shows on the screen is right; what PowerShell captures needs
    `[Console]::OutputEncoding = [System.Text.Encoding]::UTF8` in the PowerShell profile (or Windows' "Use Unicode UTF-8 for
    worldwide language support"). PowerShell 7 sends UTF-8 to a program's input by default.
  - **Fonts.** A console font without a glyph shows a box; Windows Terminal has them.
- **Asynchronous standard input.** Reading standard input does not go through the async runtime. On Linux and macOS a terminal or
  a pipe could be watched by epoll or kqueue, but a Windows console and a Windows anonymous pipe cannot be read asynchronously
  without a thread, and the runtime never starts one the program did not ask for. Read standard input synchronously, or hand the
  reading to `spawnBlocking` (`@std:async`), which runs it on a thread the program asks for by name.
- **Tests.** `tests/console` runs programs in a pseudo console (ConPTY) on Windows, since every other test connects programs to
  pipes.

### Math: `@std:math`

`#import @std:math;` brings the scalar functions and constants, and `@std:math:limits` (also importable alone). Every function
that can be is a `constx fn`, so a constant may call it. The functions are generic over the number types (`T: IsNumber`, that
is `IsInteger<T> || IsFloat<T>`, or one of the two):

| Group | Functions |
| --- | --- |
| Ordering | `min(a, b)`, `max(a, b)`, `clamp(x, lo, hi)` |
| Sign | `abs`, `signum` (-1, 0 or 1; a float keeps -0.0 and NaN), `copySign(magnitude, sign)` |
| Integers | `gcd`, `lcm`, `isPowerOfTwo`, `nextPowerOfTwo` (0 when it does not fit), `log2Floor`, `isqrt`, `pow(base, exponent)` (floats too), `divFloor`, `divCeil`, `modFloor` (`%` with the sign of the divisor), `midpoint` (no overflow, rounds down) |
| Bits | `popCount`, `leadingZeros`, `trailingZeros` (`u32`), `rotateLeft(x, n)`, `rotateRight`, `byteSwap`, `bitReverse` |
| Overflow | `checkedAdd/Sub/Mul` (`T?`, null when the result does not fit), `wrappingAdd/Sub/Mul` (what `+` does in a release build; the `i128`/`u128` ones stop a debug build on overflow, as `+` does), `saturatingAdd/Sub/Mul`, `overflowingAdd/Sub/Mul` (`(T, bool)`) |
| Floating point | `sqrt`, `cbrt`, `hypot`, `exp`, `exp2`, `ln`, `log2`, `log10`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2(y, x)`, `sinh`, `cosh`, `tanh`, `floor`, `ceil`, `round` (halves away from zero), `trunc`, `fract`, `fma`, `lerp(a, b, t)`, `isNan`, `isInfinite`, `isFinite`, `toRadians`, `toDegrees`, `approxEqual(a, b, tolerance)` |
| Constants | `PI`, `TAU`, `E`, `SQRT_2`, `LN_2`, `LN_10` (`f64`), and `F32_PI` and the rest as `f32` |
| Limits | `I8_MIN` ... `I128_MAX`, `U8_MIN` ... `U128_MAX`, `ISIZE_MIN/MAX` and `USIZE_MIN/MAX` (of the target), `CHAR_MAX`, `F64_MAX`, `F64_MIN_POSITIVE`, `F64_EPSILON`, `F64_INFINITY`, `F64_NAN`, `F64_DIGITS` and the same for `F32`; `maxValue<T>()`, `minValue<T>()`, `epsilon<T>()` for generic code |

At run time `sqrt`, `floor`, `ceil`, `round`, `trunc`, `fma`, `abs` and the bit functions are one instruction where the target
has it, and the wrapping and saturating forms compile to the plain or saturating instruction. The other floating-point functions
call the C library. At compile time the integer and bit functions are exact (an overflow is an error, except in the wrapping and
saturating forms, which give what the program would; those two report an overflow for `i128` / `u128`), and the floating-point
ones are computed by foolc's own portable code (FreeBSD msun's `exp`, `log`, `sin`, `cos` and `atan`, and functions built on
them), never the host's C library: every machine builds the same constants. A folded value is within an ulp or two of the exact
one, so it may differ in the last bit from the same call made at run time. `sin`, `cos` and `tan` fold only for an argument below
1647099 (2^20 &middot; pi/2) in magnitude.

### Ranges: `@std:range`

Lazy sequences, as C++20's `std::views` and Rust's iterators: a **view** (`View<S, T>`) wraps a sequence and has every adapter and
consumer as a method. It costs nothing to make, owns no elements and allocates nothing (unless `collect` is called); a chain runs
only when a consumer or a `for` loop asks for its values.

```fool
#import @std:range;

fn sumOfOddSquares(limit: i64) -> i64 {
    return range(1, limit).transform((x: i64) -> i64 { return x * x; })
                          .filter((x: &const i64) -> bool { return *x % 2 == 1; })
                          .sum();
}

const passed = scores.walkConst().filter((s: &const *const i32) -> bool { return **s >= 50; }).count();
values.walk().forEach((p: *i64) { *p = *p * 2; });         // walk() gives *T: the elements change in place
const big: Vec<i64> = values.walkConst().transform(deref).filter(isLarge).collect();
for ((i, line) in lines.walkConst().enumerate()) { ... }
const top = @list(3, 1, 4).walkConst().max();              // `*const i32?`: the pointer to the 4
```

| Sources | Give |
| --- | --- |
| `range(a, b)` (`a..b`), `rangeInclusive(a, b)` (`a..=b`), `rangeStep(a, b, step)` | integers from `a`, before `b` (`..=`: up to it); a negative step counts down |
| `s.walk()`, `s.walkConst()` of a `Span`, `[T; N]`, `Vec` or `String` | `*T` / `*const T`: pointers to the elements in order (`char8` for a string) |
| `.rev()` of a walk or of `range(a, b)` | the same, from the end |
| `span.windows(n)`, `span.chunks(n)` | `Span<T>`s of `n` elements, overlapping by `n - 1` / one after another (the last may be shorter) |
| `repeat(x)`, `repeatN(x, n)`, `generate(f)` | `x` without end / `n` times; `f()` until it gives null |
| `view(x)` | a view of your own sequence: anything with `fn next(this &self) -> T?;` (the ruleset `Seq<S, T>`) |
| `zip(a, b)`, `zip3(a, b, c)` | tuples of the values of two or three views, as long as the shortest |

| Adapters (each gives a new view) | |
| --- | --- |
| `transform(f)`, `filter(keep)`, `filterTransform(f)` | `f: fn(T) -> U`; `keep: fn(&const T) -> bool`; `f: fn(T) -> U?` keeps the values that are not null |
| `take(n)`, `skip(n)`, `takeWhile(p)`, `skipWhile(p)`, `stepBy(n)` | the first `n`, all but the first `n`, while / after `p` holds, the first and every `n`-th |
| `enumerate()`, `chain(other)`, `inspect(f)` | `(usize, T)`; one view after the other; `f(&x)` on each value as it passes |

| Consumers (each runs the chain) | |
| --- | --- |
| `count()`, `sum()`, `product()` | the sums of numbers (`IsInteger` or `IsFloat`) |
| `min()`, `max()`, `minBy(less)`, `maxBy(less)` | `T?`: the first smallest / largest; a walk's pointers compare what they point to |
| `fold(init, f)`, `reduce(f)` | `f: fn(A, T) -> A` from `init`; `f: fn(T, T) -> T` from the first value (`T?`) |
| `first()`, `last()`, `nth(n)`, `find(p)`, `position(p)` | `T?` (`usize?` for `position`) |
| `any(p)`, `all(p)`, `forEach(f)`, `forEachWhile(f)` | `forEachWhile` stops when `f` gives false, and says whether it ran to the end |
| `collect()` | a new container (`C::default()`, the ruleset `Default`) with every value pushed into it (`push(x)`); `C` is the type the value goes to: `const v: Vec<i32> = r.collect();`, `var s: String = chars.collect();` for `char8`s |
| `collectInto(into)` | the same into the container `into`, which it returns: `collectInto(Vec<i32>::withCapacity(64))` |
| `appendTo(&dst)`, `refill(&dst)` | push onto the end of a container you already have (`refill` clears it first, keeping its capacity); both give how many values they wrote |
| `writeTo(dst)` | overwrites from the start of `dst` (anything with `len()` and `getMut(i)`: `writeTo(v.asSpan())` after `v.resize(n, 0)`), stopping when either side ends; gives the count |
| `sizeHint()` | `usize?`: how many values are left when the stages know it without running, else null |

- **Reserving.** A stage that knows its length without running says so with `exactLen()` (the ruleset `ExactLen`): the walks,
  `range` and `repeatN`, and `transform`, `enumerate`, `inspect`, `take` and `skip` over one. `collect`, `collectInto`, `appendTo` and `refill`
  then reserve that many slots first, as a hand-written loop with `reserve` would; after a `filter` or `takeWhile` nobody knows,
  and they grow as they go. The count is only a hint: every value still goes through `push`, which checks the capacity, so a
  wrong count costs time, never memory.
- **Results of another type** never go back into the walked container: `v.walkConst().transform(isPositive)` gives `bool`s, which
  are computed one at a time as a consumer asks (as C++'s `views::transform`); keep them with `appendTo(&flags)` or
  `writeTo(flags.asSpan())`. A container can be changed in place only with values of its own type: `v.walk().forEach((p: *i32) {
  *p = *p * 2; })`, and `v.retain(keep)` / `v.removeIf(drop)` remove elements in one pass, keeping the order.
- **A sink never grows what the chain walks.** `v.walkConst().transform(f).appendTo(&v)` is refused: growing moves the elements,
  and the walk would read the freed storage. `writeTo(v.asSpan())` is allowed (it overwrites, never grows).

- **Speed.** Each stage runs two ways: `next()` pulls one value (what `zip` and `first` use), and `forEachWhile(f)` pushes, the
  source running its own loop and each stage calling the next. The consumers push, and so does `for`, so
  `range(1, n).transform(sq).filter(odd).sum()` and a `for` over the same chain compile, in a release build, to the loop written by
  hand (the test suite checks both: `tests/run/range_speed.fo`). See [Writing fast loops over views](#writing-fast-loops-over-views).
- **A view is a value.** It holds its stages, which hold function values and pointers into the containers, never the elements. A
  consumer works on a copy, so a view kept in a variable can be consumed again (a range or a walk starts over); `next()` moves the
  view itself on. Changing a container's length while a walk of it lives is a mistake the compiler catches only for a sink at the
  end of the same chain (above).
- **Lambdas.** A lambda that captures variables refers to them by address, so a chain holding one must not outlive the function
  that wrote it: build and consume it in one place. Returning such a chain is an error (`lambda-escape`).

#### Writing fast loops over views

`for (x in view)` is compiled as `view.forEachWhile(body)`, the loop's body made a function that captures the variables it uses
(by reference, like any lambda), in debug and release builds alike. `break` stops the walk, `continue` asks for the next value,
and `return` stops the walk and then returns from the function. The program behaves exactly as if the loop pulled with `next()`;
it is only faster, because no stage builds an optional and tests it for every value.

A few loops keep pulling with `next()`, and are then about as slow as a chain of `next()` calls (each stage tests an optional):

| The body has | Why | Instead |
| :--- | :--- | :--- |
| `try` or `await` | they leave the body's function, not the loop | compute the value before the loop, or end the loop first |
| a `return` of a value with a destructor, an optional, a reference | the value waits in an optional until the walk has stopped | return an index or a flag, or use `first` / `position` |
| `@if` / `@for` over a pack, `args...` | the body's function does not see the pack | write the loop over the pack outside |
| a variable of the function whose type has a destructor, used whole (`take(s)`, `t = s`) rather than reached into (`s.len()`, `s[i]`, `&s`) | it could be moved out, and the body's function only borrows it | keep the move after the loop, or pass `&s` |
| (in a constructor, or an async fn) | the object or frame under construction | call a helper function |

Tips:

- **Prefer a consumer** when one says what the loop does: `sum`, `count`, `any`, `all`, `fold`, `first`, `forEach`, `collect`. It is
  one call, and it pushes in every case above too.
- **Keep the chain in the `for` header.** `for (x in v.walkConst().filter(f))` is one view; a view kept in a variable and walked twice
  is copied each time (cheap, but `next()` on it moves it on).
- **Debugging.** The functions of the standard library are marked artificial in the debug info (`DIFlagArtificial`), for debuggers
  that step over such frames from the `for` into the body. The body shows up in a backtrace as `<function>.lambda.<n>`.
- **Where it lives.** `View`, the walks, `windows`/`chunks` and every adapter and consumer are in `@std:core` (`core:view`), since
  spans, vectors and strings make them; `@std:range` adds the ranges, `repeat`, `generate`, `view` and `zip`, and imports
  `@std:core` only. `Iter<T>` and `iter()` (the walk `for (x in v)` takes) are a separate thing and unchanged.
- **`@list(3, 1, 4)`** is an array of its values, `[T; N]`: `N` their count, `T` the type of the first value that is not a bare literal
  (`@list(1, x)` with `x: i64` is a `[i64; 2]`), or of the first one (`i32` here). So `@list(3, 1, 4).walkConst().max()` works where
  braces alone have no type to start from.
- Not yet: `zip` of more than three views (it waits for packs in types), `flatMap`, `chars()` / `lines()` / `split()` as views,
  `partitionInto`.

### Algorithms: `@std:algo`

Eager algorithms, as C++'s `<algorithm>` and `<numeric>`, over any container that keeps its elements side by side: a `Vec`, a
`Span` and every array `[T; N]`. The ruleset `Contiguous<C, T>` asks for `asSpan()`, so a class of your own that has one takes
part too. The container is passed by reference (`&v`) and a value by `&const`:

```fool
#import @std:algo;

const at = find(&names, &wanted);             // usize?: null when there is none
sort(&scores);
rotateLeft(&ring, 2);
const evens = partition(&v, isEven);          // the accepted ones first; gives their count
setUnion(&a, &b, appendTo(&merged));          // sorted inputs, into a sink
const total = sum(&prices);
```

A literal argument takes the element type the container gives: `find(&a, &4)` with `a: [i64; 3]` looks for an `i64`.

| Module | Functions |
| --- | --- |
| `@std:algo:query` | `find`, `findIf`, `findLast`, `findLastIf`, `contains`, `count`, `countIf`, `all`, `any`, `none`, `startsWith`, `endsWith`, `search`, `searchLast`, `equal`, `mismatch`, `lexCompare`, `minIndex`, `maxIndex`, `minMaxIndex`, `minIndexBy`, `maxIndexBy`, `isSorted`, `isSortedBy`, `isSortedUntil`, `lowerBound`, `upperBound`, `equalRange`, `binarySearch`, `includes` |
| `@std:algo:modify` | `sort`, `stableSort`, `sortBy`, `stableSortBy`, `nthElement`, `partialSort`, `fill`, `fillWith`, `iota`, `apply`, `replace`, `replaceIf`, `reverse`, `rotateLeft`, `rotateRight`, `swapRanges`, `partition`, `stablePartition`, `unique`, `nextPermutation`, `prevPermutation` |
| `@std:algo:produce` | `copy`, `copyIf`, `transform`, `reverseCopy`, `rotateCopy`, `uniqueCopy`, `partitionCopy`, `merge`, `setUnion`, `setIntersection`, `setDifference`, `setSymmetricDifference`; sinks `appendTo(&vec)`, `writeTo(span)`, `insertInto(&set)`, and any class with `put(value)` (the ruleset `Sink<S, T>`) |
| `@std:algo:numeric` | `sum`, `product`, `fold`, `dot`, `prefixSum`, `adjacentDifference` |

- Elements are compared with `same(a, b)` of `@std:core` (a type's `sameKey`, else `compare(...) == 0`, else `==`), and ordered
  by `less` (the natural order of `Ordered` types); the `...By` forms take a function `less(a, b)`.
- Reordering (sort, reverse, rotate, partition, unique, permutations) moves elements, never copies them, so `Vec<String>` works.
  Filling, replacing and the sinks copy, so they take numbers and plain structs.
- `unique` keeps the length (as C++'s `std::unique`) and gives the count of distinct elements; `v.dedup()` drops the rest.
- `Span` gained `front`, `back`, `first(n)`, `last(n)`, `dropFront(n)`, `dropBack(n)`, `splitAt(i)`, `swap` and `asSpan`; `Vec`
  gained `insertAt`, `removeAt`, `removeRange`, `dedup` and `extend(span)`. Each stops the program on a position past the end.
- Not yet: `sortByKey`, `inclusiveScan` / `exclusiveScan`, the sinks `prependTo` and `countInto`, the interfaces `Searchable` and
  `Growable` of the design, and `shuffle` (it waits for `@std:random`).

## 10. What does not exist yet

- **Most of a package manager.** Packages are found where they were put (`packages/`, a shared collection, a `path`), and
  `fool install` (`fool i`) fetches `git = "..."` dependencies (`tag`, `branch` or `rev`) into the collection or `packages/`,
  and `fool update` moves a branch or tag to its newest commit. Versions are resolved and locked (see "Versions and
  resolution"). Archive dependencies (`url`/`sha256`), private registries, `fool add`, `fool remove` and `fool vendor` do not
  exist yet.
- **Types inside namespaces.**
- **Code generation beyond the first step.** `foolc --build` already compiles programs made of integers, floats, bools, pointers, classes,
  structs, enums with `match`, optionals, string literals, control flow and calls through LLVM IR and clang (README, "LLVM backend").
  Globals with literal values, `constx` constants (stored with the value the compiler folded) and calls between modules work (a
  program of several modules builds from its entry file). A `var` or `const` with any other initial value (`var LIMIT: i32 =
  BASE + 1;`, `const AREA: i32 = square(SIDE);`) is computed before `main` by its module's `__init_globals`, in declaration
  order, after the globals of the modules it imports (`@llvm.global_ctors`); until then it holds zeros, and a computed `const`
  is an ordinary (writable) LLVM global. Lambdas and function values are (see "Lambdas and captures").
- **More of ownership.** A lambda that captures and is passed to a function that keeps it is not caught. A droppable value cannot be moved out of
  a field (no partial moves), cannot be a temporary that is borrowed (`make().peek()`), and a lambda cannot capture it by move; a
  closure borrows what it captures. Loop conditions and `&&` / `||` operands cannot move a droppable variable. `Vec<T>::get` of a
  droppable `T` is an error (use `v[i]` to borrow or `pop`).
- **More of lambda inference.** A block body's result from its `return`s where the place gives none (write `-> R`), a lambda
  parameter without parentheses (`x => x + 1`), and types for a lambda stored in a field or assigned to an existing variable
  (only arguments, declared variables and returned values give them).
- **Optimizations of foolc's own.** A release build hands LLVM `-O3` the IR as written (with `@inline` hints and the push form of
  `for` over views); foolc itself does no inlining, constant propagation or dead-code removal before that, beyond folding constants.
- **Dynamic linking and hot reloading.** `--build` links statically (a program, and C libraries named in `[link]`). Planned
  next: `--shared` / `[link] kind = "shared"` to build a shared library with an exported C ABI, `@export`, loading libraries
  at run time, and hot reloading (rebuilding a module and swapping it into a running program through a stable interface,
  keeping its state). The build steps and `[link]` settings above are the base for it.
- **Interface default methods, dispatch through `&Interface`**, and the runtime test behind `@dynamic_cast`. Member functions for scalars and pointers.
- **More of rulesets:** associated types (`type C::Item;`), `nothrow` requirements, `@size_of` in constant conditions, choosing an overload by the more specific condition.
- `++` / `--` beyond integers, floats and the operators of classes. Unary operators (`-x`, `!x`) cannot be declared.
- **More of overloading:** an instance's choice converting an argument (it takes exact types, literals and views); a ruleset
  asking for a generic function among overloads of its name.
- **`deserialize`**, compile-time evaluation of reflection, serialization code.
- **Generics:** constant generic arguments; operators on values of a type parameter are checked only when instantiated.
- **HIR for** reflection intrinsics, and generic functions or methods used as values (those functions are
  reported by `--dump-hir` as "not lowerable yet" with the reason).
