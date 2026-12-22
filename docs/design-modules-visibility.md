# Design note: modules, visibility and platform files

> 2026-12-22: `impl Interface for Type` no longer exists. An interface is listed in the header (`class Store: StoreInternals`) and its
> functions are ordinary members, at least as visible as the interface; `IntoString` is a ruleset and `StringView` has no `toString`. The
> passages below that use the old form are kept as the record of what was decided then.

Status: **accepted; D1 and D3 revised a second time on 2026-12-19, partly built.** Built so far: declared module names and
partitions (steps 1a′, 1a″, 2026-12-18), `pkg` and top-level `mod` (1b), 1c, and 2a, the file-name grammar, `@` platform files
and dot-named parts (2026-12-19, §13), `#params` (2b, §14), the standard library as one module per unit (2c, §15), editor support (2d, §16), imports that name units only, with `module` lines gone (2e, §17), and the removal of `#friend` / `#grant` (D5, §18). The 2026-12-19 revision
replaces declared names with "a module is its path", partitions with dot-named part files, platform suffixes with an `@` marker,
and the `module` line with `#params`; step 2 of §5 builds it. §7 to §11 record how the superseded versions were built. [language.md](language.md)
describes what `foolc` does today; this note is the plan for the rest. When a part lands, move its rules into `language.md` and
mark it done here.

Contents: [1. Why](#1-why) · [2. Decisions](#2-decisions) · [3. What is removed](#3-what-is-removed) ·
[4. What we give up](#4-what-we-give-up) · [5. Order of work](#5-order-of-work) · [6. Open questions](#6-open-questions)

---

## 1. Why

Today a file has three keys, and each rule reads a different one:

| Key | Comes from | Used by |
| :--- | :--- | :--- |
| path | the file system | `#import`, `#friend` |
| privacy unit | directory + stem with a platform suffix removed (`unit_key`, `Sema/SymbolTable.cpp`) | private names and members |
| module name | the `module a:b;` line, chosen freely | `mod`, `#grant`, template parameters, cycles, build order |

Because the module name is free, one import path can reach files of several modules and a module's files can sit anywhere
(`stdlib/core.fo` is `module std:all:core;` while it is imported as `@std:core`). Where a file sits does not tell you who can see
it. Four concrete problems follow:

1. **Platform suffixes are guessed.** `unit_key` strips the text after the last `_` when it is one of nine hard-coded words
   (`linux epoll darwin kqueue windows iocp posix wasi wasm`). `my_wasm.fo` (a WASM runner) silently joins the unit `my`;
   `math_simd.fl` does not join `math` because `simd` is not in the list; `language.md` lists only six of the nine.
2. **A file hides a folder.** Once `core.fo` exists next to `core/`, `@std:core` always names the file; the folder cannot be
   imported as a whole any more.
3. **Module names can be claimed.** Modules are keyed by the declared name alone (`ModuleGraphPass1::m_modules`), so a file in
   another package that writes `module app:data;` joins that module and its `mod` members. `#grant tests:*;` is matched against
   the importer's declared name (`grant_covers`, `Sema/ModuleGraph.cpp`), so any package can write `module tests:x;` and get it.
4. **Friendship is a second access system.** `#friend` / `#grant` / the ban on `pub #friend` exist beside `pub` / `mod` /
   private, with their own rules for selection, grants by module pattern and storage in `.flbmi`.

---

## 2. Decisions

### D1. A module is its path; parts are dot-named files (revised 2026-12-19)

History: the first D1 made a module a folder (step 1a); the second let a `module` line name a module anywhere in the package
(steps 1a′ and 1a″). The second version needed a search of the whole package to find a module's files, which is the problem
C++ modules hand to the build system, and it did not work for loose files compiled on their own. This version ties the module
to its file name, as Rust, Go, Zig, Odin and Gleam do, so finding a module means listing one folder.

- **File names follow one grammar**, checked strictly:

  ```text
  stem [.part] [@target]...  .fo | .fl | .fex
  http.fo   http.fl   http.parse.fl   event_loop@epoll.fl   http.parse@linux@x86_64.fl
  ```

  The stem and the part are identifiers (letters, digits, `_`). There is at most one part, and it comes before any target. Any
  other shape (two parts, an empty piece, an unknown target) is an error that shows this grammar.
- **A unit** is the files of one folder with the same stem and part: `http.fo`, `http.fl` and `http@linux.fl` are the unit `http`;
  `http.parse.fl` and `http.parse@windows.fl` are the unit `http.parse`. Private visibility covers a unit, as before.
- **A module** is a unit without a part, together with its parts. Its name is its import path from the package source root:
  `src/net/http.fl` is `net:http`. No file writes its module's name: **there is no `module` line.** Identity stays (package,
  name), printed as before (`std:core`, `@pack:shapes:area`, no prefix for the local package).
- **Parts.** `net/http.parse.fl` is the part `parse` of `net:http`. Only the module's own files import it:

  ```fool
  // net/http.fl
  #import [parse];             // the part net/http.parse.*
  pub #import [parse];         // ...or re-export its pub names to the module's importers

  // anywhere else
  #import net:http;            // the module; a part cannot be imported from outside
  ```

  - A part sees only what it imports: other parts (`#import [lex];`) and other modules. The imports between parts are acyclic.
  - `mod` covers the parts; private still means the unit.
  - Parts take the module's template parameters and the arguments an import of the module gives.
  - A part file with no main unit beside it (`http.parse.fl` without any `http.*`) is an error.
- **Imports name units, never folders.** `#import net:http;` lists the folder `net/` and takes the `http.*` files that apply to the
  target. A folder is only a piece of a path, so `core.fo` beside a folder `core/` is no longer ambiguous: `#import core;` is the
  file and `#import core:vec;` is inside the folder. To offer many modules under one import, write a module that re-exports them
  (`net.fo`: `pub #import net:http; pub #import net:tls;`).
- **No search.** Finding a module lists one folder, the same in file mode and in project mode.
- **Template parameters** are written with a directive in the module's main unit:

  ```fool
  // engine.fo (or engine.fl when the module has no .fo)
  #params FAST = 0, LEVEL = 1;
  ```

  - Compile-time integers with defaults, as before; code tests them with `@if (FAST == 1)`.
  - Written once per module: in the main unit's `.fo` when it has one, else in its `.fl`. `#params` in a part, a platform file or
    a second file of the unit is an error, and so is `pub #params`.
  - Importers are unchanged: `#import engine<FAST = 1>;`. Instantiations, `--project` checking each one and `--build` choosing
    one set per program stay as built (§10).
- **Across modules** the import graph stays acyclic and symbol names stay `<package>:<module>.<function>` /
  `<module>.<function>`.
- **Migration, for one release:** a `module` line is an error that gives the name the path already gives and says to move any
  template parameters to `#params`; a `module m[p];` line says to rename the file to `m.p.fl`.
- **Editors** fold a module's files under it: the VS Code extension ships `explorer.fileNesting.patterns` (`http.fo` nests
  `http.*`, `http@*`), with the same patterns documented for JetBrains IDEs.

### D2. Four visibility levels, all decided by location

| Keyword | Visible in | On |
| :--- | :--- | :--- |
| *(none)* | the unit (same folder, same stem) | top-level declarations; class members |
| `mod` | every file of the module, parts included | top-level declarations and members |
| `pkg` | every module of the package | top-level declarations and members |
| `pub` | everyone who imports it | top-level declarations and members |

- `pkg` is new. `mod` is extended from members to top-level declarations.
- Struct members keep their default of `pub` and `priv` keeps meaning "unit only".
- A member can never be more visible than its type is nameable: a `pub` member of a `pkg class` is usable only inside the package.
- **`impl` blocks of a non-`pub` interface.** Today the functions of an `impl Interface for Type` block are ordinary public
  functions of the type. That changes: they get the visibility of the interface. An `impl` of a `pkg interface` gives the type
  methods that only code of the package can call. D5 depends on this rule.

### D3. Platform variants are marked with `@` (revised 2026-12-19)

```text
tool.fo   tool.fl   tool@linux.fl   tool@epoll.fex   http.parse@windows.fl   my_wasm.fo
```

- The dot belongs to parts (D1), so a platform takes its own marker. Reserving platform words for the dot would forbid a part
  named `wasm`, and every new target would break code that already used its name.
- Each `@target` must be a known target key (an operating system such as `linux`, `windows`, `darwin`, `wasi`, the family
  `posix`, an architecture, or a backend such as `epoll`, `kqueue`, `iocp`, `wasm`); an unknown one is an error that lists the
  known ones. Several targets must all match (`tool@linux@x86_64.fl`); their order does not matter; the same one twice is an error.
- A platform file belongs to its unit (it can define what the unit's `.fo` declares, and it sees the unit's private names) and
  acts as if its whole content were under the matching `@target(...)`. `@target` inside a file keeps working for finer choices.
- `@` also appears in versioned package folders (`shapes@1.4.0`), but only on folders under `packages/`; a source file named
  `area@1.4.0.fl` gets the unknown-target error.
- Verbose output lists the platform files skipped for the current target, so a file is never dropped without a trace (the
  trap of Go's `_windows.go` suffix).
- `unit_key` cuts at the first `@`: no word list. For one release the old `_linux` / `_posix` / ... suffixes are a **warning**
  that names the new file name (`file_posix.fl` → `file@posix.fl`), and the file is compiled for every target. A warning, not an
  error, because `my_wasm.fo` is a valid name for an ordinary file.

### D4. `String` and `StringView`

- Dependencies run one way only: `string` uses `string_view`, never the reverse. `StringView` mentions no `String`.
- `String::asView()` is the main conversion; code that only reads text takes a `StringView`. `String::fromView(view)` builds one.
- For `view.toString()`, the `string` unit declares an interface and implements it for `StringView`:

  ```fool
  // string.fo
  pub interface IntoString { fn toString(this &const self) -> String; }
  impl IntoString for StringView;          // the block is in string.fl
  ```

  The orphan rule already allows this (an `impl` may be written in any module of the interface's package or the type's, and both
  are in `std`), so it needs no new language rule.
- How `string` and `string_view` are arranged depends on the stdlib reshaping of §5 step 2c (separate modules, or parts of
  `core`). Either way the dependency runs one way, so `string` imports `string_view` and never the reverse.
- **Rejected:** allowing import cycles between `.fo` files of different modules when they only name each other's types. It
  complicates build order and incremental builds, and D1 plus the interface cover its uses.

### D5. `#friend` and `#grant` are removed

Access to internals goes through the visibility levels of D2, and through `pkg` (or `mod`) interfaces when a type wants to offer
a narrow set of internal operations:

```fool
// data/store.fo
pkg interface StoreInternals { fn rawCount(this &const self) -> usize; }
pub class Store { count: usize; ... }
impl StoreInternals for Store;

// data/store.fl: the block is in the type's own unit, so it may read the private field
impl StoreInternals for Store { fn rawCount(this &const self) -> usize { return self.count; } }

// tests/store_checks.fl: same package, so s.rawCount() is allowed; another package cannot name StoreInternals
```

- Tests that need internals live inside the package (a `tests/` folder under the package root is part of it).
- Because nothing is matched by module name any more, the grant-spoofing part of problem 3 disappears with the feature.

---

## 3. What is removed

- Syntax: `#friend`, `#grant` (all forms), and the `pub #friend` / `pub #grant` errors.
- Compiler: `grant_covers` and `check_friend_grants` in `Sema/ModuleGraph.cpp`, the friend tracking in `Sema/SymbolTable.cpp`
  (`FriendAccess`, `m_friends`), the friend and grant nodes in the AST, parser and `.flbmi` codec, and the grants stored per module.
- `unit_key`'s platform word list (D3).
- From the 2026-12-19 revision of D1: the `module` line (with a migration error for one release), the package scan
  (`load_module_units`, `m_module_lines`, `declared_module_line` in `Sema/ModuleGraph.cpp`), named modules across folders and their
  checks (`m_named_modules`, `m_file_modules`, `m_unit_modules`), folder imports, and the error for a file and a folder with the
  same name.
- Facade files `stdlib/*.fo` that only `pub #import` their folder were deleted in step 1a; under the revised D1 each stdlib folder
  gets an ordinary re-export module instead (§5, step 2).
- Tests: `tests/project/friend_ok`, `friend_grants`, `friend_private`, and the friend and grant lines of
  `tests/negative/visibility_syntax.fl` and `tests/negative/member_privacy.fl`. Each is replaced by a `pkg` / `pkg interface`
  case (positive and negative). Nothing in `stdlib/` or `examples/` uses `#friend`.
- Docs: the "Friends" section of `language.md` §3, and the platform-suffix sentence of §1.

## 4. What we give up

- **Private access from another package** (an external inspector or test tool). Rust (`pub(crate)`) and Go (`internal/`) make the
  same choice. If it is needed later, a test-only `@testable #import` that works only in test builds can be added; it is not
  designed here.
- **Module names across packages.** A module name means something only inside its package; there is no way to add a unit to
  another package's module.
- **Modules spread across folders.** A module is one stem in one folder plus its parts. Code spread across folders is several
  modules: they share internals through `pkg` and are offered under one import by a re-export module.
- **Renaming a module renames files.** The file name is the module name, so a rename is mechanical; a later
  `foolc --rename-module` can move the files and rewrite the imports (not designed here).
- **A folder of parts.** Letting a folder `http/` hold the parts of `http.fl` was considered and rejected: it brings back the
  ambiguity between a file and a folder of the same name.

## 5. Order of work

1. **D1 + D2 (first and second versions)**:
   - **1a. Module = folder. Built, then superseded** (§7 and §8).
   - **1a′. Declared modules, file modules, package-owned names. Built** (§9), **superseded by the 2026-12-19 D1**, except the
     package identity (package of a file, display prefixes, the local package), which stays.
   - **1a″. Partitions. Built** (§10), **superseded by dot-named parts**; the part graph nodes, the outside-import error, the
     cycle check and template arguments reaching parts stay, found by file name instead of a `module` line.
   - **1b. `pkg` and top-level `mod`. Done** (§11).
   - **1c. `impl` visibility follows the interface; a member is never more visible than its type. Done** (§12).
2. **D1 and D3 as revised on 2026-12-19**, building and passing the suite at each sub-step:
   - **2a. File names, `@` platform files, dot-named parts. Done** (§13): the grammar and its errors; units keyed by stem and part;
     `@target` platform files with the `-v` listing; the stdlib's platform files renamed; parts found as `stem.part.*`; the
     `_suffix` warning. Not done here, because the standard library still needs them: imports naming units only and the removal
     of the package scan, folder imports and the file/folder error. They move to 2e.
   - **2b. `#params`. Done** (§14): the directive, its syntax errors and its placement errors; fixtures and the example moved
     from `module m<...>;` to `#params`. The migration errors for `module` lines (including `module m[p];`) move to 2e: the
     standard library still names its modules with them until 2c reshapes it.
   - **2c. Standard library and tests. Done** (§15). Reshape each stdlib folder that is one module today (`core` and the others writing `module X;`):
     either one module per unit sharing internals through `pkg`, or `core.fo` with parts. Check first that the units of `core` can
     be ordered without cycles. Give each folder a re-export module (`stdlib/core.fo`) so `#import @std:core;` keeps working (53
     test and example files use that form). Move test fixtures off `module` lines and folder imports.
   - **2d. Editors. Done** (§16): the file-nesting patterns, and `#params` in the grammars. (File names need nothing in a
     grammar: the extensions are unchanged.)
   - **2e. Imports name units only; no `module` line. Done** (§17). Once 2c has given each stdlib folder a re-export module and moved the
     fixtures off folder imports and `module` lines: remove folder imports, `load_module_units` (the package scan), the
     file/folder ambiguity error and `m_module_lines`, and turn a `module` line into the migration error (it gives the name the
     path already gives, says to move parameters to `#params`, and for `module m[p];` to rename the file `m.p.fl`).
3. **D5:** remove `#friend` / `#grant`; rewrite the friend tests as `pkg interface` cases. **Done** (§18).
4. **D4:** `IntoString` for `StringView` in `stdlib/core`. **Done** (§19).

Each step updates `language.md`, `source-structure.md`, the editor grammars where syntax changes, and the tests in the same patch.

## 6. Answers to the open questions

These were open when the note was accepted; the answers below are the defaults step 1 implements. The 2026-12-19 revision
replaces the answers about what a `module` line says, several qualifiers (now several `@target`s) and where template parameters
are written (now `#params`); the answers about the package of a file and the name of a file module still hold.

- **Package of a file.** `std` for the standard library, `[package] name` from `fool.toml` (with `-` read as `_`) for an
  installed package, the folder of a package under `packages/` or a collection otherwise. The project being built is the local
  package. Diagnostics and `--dump-*` output print `<package>:<name>` for other packages and `<name>` for the local one.
- **Name of a file module.** Its import path from the package's source root (`@src:` / `@lib:` when the package has a
  `fool.toml`, else the root): `src/net/util.fl` is `net:util`. In file mode a loose file is the module of its stem.
- **What a `module` line says.** Any name of single-colon segments, without the package: `module core;` in `stdlib/core/`,
  `module net:http;` in an application. `module std:core;` inside the standard library is an error that says to drop `std:`.
- **Several qualifiers.** Allowed, all must match: `tool.linux.x86_64.fl`. Order does not matter; the same key twice is an error.
- **Projects without `fool.toml`.** The package root is the `-I` root that holds the file, else the file's folder (file mode).
- **Template parameters.** At most one unit of a module may write them on its `module` line (its `.fo` and `.fl` may repeat the
  same list); the others write the plain line. Two units that write parameters is an error, even when the lists agree.

## 7. What step 1a (folder version) changed outside the compiler

Counted on 2026-12-18 (456 `.fo` / `.fl` / `.fex` files under `stdlib/`, `examples/` and `tests/`).

- **Standard library.** `async`, `io`, `math`, `net`, `sync`, `sys` already name one module per folder (`std:io`, ...).
  The rest changes:
  - `stdlib/core/*` is sixteen modules (`std:core:vec`, `std:core:heap`, ...) and becomes `std:core`; the `#import`s between
    its units are removed.
  - each `sys/` folder holds several modules (`stdlib/io/sys`: `std:io:posix_ffi`, `std:io:wasi_ffi`, `std:io:win32_ffi`,
    `std:io:sys_file`) and becomes one (`std:io:sys`). Imports of the old names are rewritten.
  - the seven facades (`stdlib/core.fo` = `module std:all:core;`, ...) are deleted; `#import @std:core;` then names the folder.
- **Examples.** `examples/` is one folder of seven programs, each its own module (`examples:basics`, ...); merged into one
  module they would clash, so each moves to `examples/<name>/`.
- **Tests.** Single-file tests (`tests/negative`, `positive`, `borrow`, `warn`, `calls`, `types`, `reflection`, `hir`, `mir`,
  `llvm`, `run`) drop their `module` line. Multi-file fixtures under `tests/project` and `tests/programs` are checked one by one:
  their module names have to match their folders.
- **Golden files.** LLVM symbols are `<module>.<function>` (`LLVMCodeGen`), and the HIR / MIR / types dumps print module names,
  so the `.expected` files of `hir`, `mir`, `types`, `calls`, `llvm` are regenerated and the diff reviewed for names only.
- **Codec.** `ModuleAST::m_module_sections` stays (now always one entry); the codec gains `m_module_span`, where the `module`
  line is, so its errors point at it. The BMI format version stays 0.1 until release; the cache key's front-end fingerprint already
  changes with the AST.

## 8. How step 1a (folder version) was done

- `ModuleGraphPass1::module_name_for` derives the name; `place_in_module` checks the `module` line and calls
  `assign_source_module`, from `add_source_file` and from file mode (`check_single_file`).
- `src` / `lib` count as source roots only in a package with a `fool.toml`; in a bare search root a folder called `lib` is an
  ordinary module.
- `load_from_disk` loads the whole folder of a unit it is asked for: the module's units use each other without imports.
- Calls qualified with an old module name were rewritten to the import path's last segment (`posix_ffi::c_open` →
  `ffi::c_open`, `sys_file::` → `file::`), or unqualified inside the same module.
- Fixtures: units that another unit of the same folder imported moved into their own folder (`X.fl` → `X/X.fl`), so
  `#import X;` names a module; `examples/` got a `fool.toml` (`[package] name = "examples"`) and one folder per example.
- New tests: `tests/negative/module_second_line.fl`, the folder-mismatch expectation in `module_name_double_colon.fl`, and the
  project fixtures `module_folder_ok`, `module_ambiguous`, `module_params_twice`.

## 9. How step 1a′ was done

- `ModuleGraphPass1::package_of` finds a file's package: `std`, an installed package (`packages/` or a collection), a project
  with `fool.toml` that is not one of the projects being built (a path dependency or override checkout), else the local project.
  `file_module_name` names a unit without a `module` line by its import path; `place_in_module` adds the package prefix for
  non-local packages and reports a line that repeats its package, or a local `std:...`.
- `add_source_file` reports a unit whose files name different modules, and a `module` line that takes a file module's name.
- On-demand loading: `load_from_disk` loads one unit; when it has a `module` line, `load_module_units` reads the `module` lines of
  the package's files (cached per package, skipping hidden folders and `packages/`) and loads the units that write the same line.
  The set of loaded files is keyed by absolute path, so one file reached by two spellings is parsed once.
- The standard library writes `module core;`, `module io:sys;`, ...; installed and path-dependency fixtures under `tests/project`
  dropped their package prefix (`module shapes:area;` -> `module area;`), and `tests/build_steps/basic` writes `module main;`.
- Undone from the folder version: the folder-mismatch error, loading a unit's whole folder, the fixture moves, the example
  folders and `examples/fool.toml`, the dropped `module` lines of single-file tests, and the regenerated golden files (they are
  back to the committed ones).
- Tests: `tests/negative/module_second_line.fl`, `module_std_prefix.fl`; project fixtures `file_modules`, `named_module_ok`,
  `module_clash`, `unit_split`, `module_ambiguous`, `module_params_twice`; package fixture `pkg_module_prefix`.

## 10. How step 1a″ was done

- Syntax: `Parser::parse_part_name` reads `[name]` after a module name (`ModuleAST::m_module_part`, stored by the codec) and as an
  import path (`ImportRoot::Part`, the name in `m_segments`). `[]`, `[a:b]` and template parameters on a part are errors.
- A part is a module of its own in Pass 1, keyed `owner[part]` (`place_in_module`). That gives it its own Pass 0 table, so it sees
  only what it imports, and the existing cycle check covers imports between parts. `resolve_part_import` checks that the importing
  file has a `module` line, that the part exists and is not the importer itself; a path import of another module's part is
  refused, and a folder import skips the parts in the folder. On-demand loading finds parts with their module, since
  `declared_module_line` reads `net:http` from `module net:http[parse];`.
- `mod`: `SymbolTablePass0::is_own_module` compares modules without the `[part]`; the `mod` errors print the module's name.
- Parts copy their module's parameters and instantiations (each set of import arguments, under the module's key) after the
  imports are resolved. In `--project` (`main.cpp`), a part checked with a set is kept by (part, key), and the module or another
  part checked with the same set sees that version of its parts instead of the default one. An error inside a part names it:
  `note: errors above occurred in instantiation 'net:http<FAST=1>@...' (in its part 'net:http[impl]')`.
- `--build` used to build every module with its default values, ignoring import arguments. It now builds each module (and its
  parts) with the arguments the program's imports give it: `ModuleInstantiation::m_requested_by` records each import that asked
  for a set, and only imports from modules the program uses count. A program has one copy of each module (symbols are
  `<module>.<function>`), so two different sets for one module are an error; one copy per set would need per-instantiation
  symbol names and is not designed here.
- Tests: `tests/programs/parts` (built and run: two parts, a re-export, a `mod` field read across parts), project fixtures
  `parts_outside`, `parts_bad` (file module, missing part, self import, cycle), `parts_mod` (`mod` from outside, a part that does
  not see its module's files), `parts_args` / `parts_args_error` (import arguments reach a part), `tests/programs/template_args`
  (a build uses the arguments, in the module and its part), `tests/build_fail/template_conflict` (two sets in one program), and
  `tests/negative/module_part_syntax.fl`, `module_part_params.fl`.

## 11. How step 1b was done

- `pkg` is a keyword (`TokenKind::KwPkg`). `DeclNode`, `ParameterDecl` (fields) and `MacroDef` carry `m_is_pkg`, and `m_is_mod`
  is now set on top-level declarations too. A `pkg` / `mod namespace` passes the mark to its members like `pub namespace`. The
  codec writes `m_is_pkg` next to `m_is_mod` (BMI format kept at 1).
- The package of a module is `ModulePackage::m_key`: the name for installed packages and std, `local:<project folder>` for the
  local project, so two local projects of a workspace are different packages. `ModuleGraphPass1::module_packages()` maps each
  module (parts included) to it, and each `SymbolTablePass0` gets the map and its own package (`set_packages`). File mode has no
  map, so everything counts as one package there.
- `is_accessible` accepts a `mod` declaration of the same module and a `pkg` one of the same package; as with `pub`, a mark on
  the `.fo` declaration covers the `.fl` definition (`m_pkg_functions`, `m_mod_globals`, ... next to the `pub` sets).
  `check_access`, `check_field_access` and `check_method_access` name the keyword in their errors.
- Macros: other files of the module see `pub`, `pkg` and `mod` macros (before, only `pub` ones); an imported module of the same
  package shows its `pub` and `pkg` macros; any other only its `pub` ones.
- Tests: `tests/project/pkg_vis_ok` (functions, a namespace, a struct field and macros at each level, and `pkg` inside an installed
  package), `pkg_vis_bad` (a `mod` function from another module, a `pkg` and a `mod` function of another package),
  `pkg_vis_macro` (a `pkg` macro of another package), and `tests/negative/visibility_syntax.fl` (two keywords, `pkg #import`).

## 12. How step 1c was done

- `TypeCheckerPass2::check_method_access` takes the methods of an `impl Interface for Type` block (`FunctionDeclNode::m_implements`)
  out of the "is it `pub`" test, which the parser used to answer with `m_is_pub = true` for them. Such a method is usable wherever
  `SymbolTablePass0::is_accessible(interface, viewing_file)` says the interface is, so the rule covers `pub`, `pkg`, `mod` and an
  unmarked interface (private to its unit) with one test. The errors say `keeps the promise of 'pkg interface X'`.
- `is_limited_by_type(cls)` (type not accessible from the viewing file) is checked first, in `check_field_access` for `pub` fields
  (before, `pub` fields returned at once) and in `check_method_access` for every method that is not the type's own unit's. That
  closes the leak through a `pub` function that returns a `pkg` / `mod` type. A type's own code and its file unit still see
  everything.
- The parser is unchanged: an `impl Interface for Type` method still carries `m_is_pub`, which other passes read (exported symbols);
  only the access check ignores it.
- Tests: `tests/project/pkg_type_ok` (a `pkg class` with `pub` members, a `pkg interface` impl, used from another module of the
  package) and `pkg_type_bad` (an installed package leaks a `pkg class` and a `pkg interface` impl; a `mod class` is leaked to another
  module of the package: five errors).
- Enums (added after review): an enum's methods follow both rules too. `check_method_access` sends an enum owner through the same
  `check_method_ceiling` as a class before the method's own mark, and the type checker, which binds method calls only on class
  receivers, now runs the access check for a method called on an enum value (`TypeCheckerExpr.cpp`). The parser error for `pub`
  in an `impl` says the functions "are as visible as the interface". `pkg_type_ok` and `pkg_type_bad` gained enum cases (seven
  errors in all).

## 13. How step 2a was done

- `parse_source_file_name` (`Sema/SymbolTable.cpp`) reads `stem[.part][@target]...`; `TargetConfig::is_file_target`,
  `file_target_matches` and `file_applies` replace the old suffix list. `unit_key` cuts at the first `@`, so `http.parse.fl` is the
  unit `http.parse` and `store@linux.fex` the unit `store`. Known targets: the systems `linux darwin windows wasi freebsd openbsd
  netbsd android`, `posix` / `unix`, the backends `epoll kqueue iocp wasm`, the architectures `x86_64 aarch64 arm i686 riscv64
  wasm32`. An unknown target still makes `file_applies` true, so the file is loaded and its name error is reported.
- `ModuleGraphPass1::add_source_file` reports a name that breaks the grammar (and skips the file), warns on the old `_posix` style
  (`old_platform_file_rename`), and reports a part file with no main unit beside it (`has_main_unit`). The folder scans record
  the platform files they leave out (`skipped_files`); `foolc -v` prints them, and an import whose files are all left out says
  "its files are for other targets".
- A part is a file `m.p.*`: `place_in_module` names it `m[p]`, where `m` is its main unit's module (`main_unit_module`: the
  `module` line of `m.fo` / `m.fl` while those lines exist, else the path). `#import [p];` loads `m.p.*` beside the importing file
  (in `resolve_imports`); a file module may now have parts. The parser refuses `#import net:http.parse;` with a message that says
  to import `net:http`. A `module` line in a dot-named file is an error.
- The stdlib's 27 platform files and `tests/project/vis_ok/store@linux.fex` were renamed to the `@` form.
- Tests: the part fixtures moved to dot-named files (`tests/programs/parts`, `template_args`, `tests/project/parts_*`;
  `parts_bad` is now `m.fl` with `m.b.fl` / `m.c.fl` / `m.d.fl` and an orphan part); new `tests/project/file_names_ok` (a unit with
  `@linux` / `@windows` files and a two-target file, checked for linux with `-v` and for windows) and `file_names_bad` (two parts,
  unknown target, repeated target, the old-style warning).

## 14. How step 2b was done

- The lexer already makes `#params` a `Hash` token; `Parser::parse_module` reads it at the top level (`parse_params_directive`),
  sharing `parse_param_list` with the `module` line. The list goes to `ModuleAST::m_parameters`, and in a file without a `module`
  line `m_module_span` points at the directive, so the codec (unchanged, `BMI_FORMAT_VERSION` 1) carries both. Syntax errors: an
  empty list, a second `#params` in the file, a `module` line and `#params` both giving parameters, `pub` / `pkg` / `mod #params`,
  and `#params` after an attribute or `@if` (read by `parse_declaration`, which skips it without recording it).
- `ModuleGraphPass1::add_source_file` checks the place of `#params` in a file without a `module` line: the module's main file is
  `stem.fo` when it exists, else `stem.fl`; a part, a platform file or any other file gets an error naming that main file.
  Files with a `module` line keep the old rules until 2e.
- Moved to `#params`: `tests/programs/template_args`, `tests/build_fail/template_conflict`, `tests/project/ok` (in `engine.fo`
  only), `bad_template`, `parts_args`, `parts_args_error`, and `examples/07_import_templates.fo`. `module_params_twice` keeps its
  `module` lines (it tests two units of one named module) until 2e.
- Tests: `tests/negative/params_syntax.fl` and `tests/project/params_bad` (a second file, a part and a platform file).

## 15. How step 2c was done

- Checked first: a rough graph of which `core` unit uses which other unit's types and free functions has no cycle, and no method
  or `impl` is written outside its type's unit. The stdlib had no `mod`, `pkg`, `#friend` or `#grant`, so every name one unit
  used from another was already `pub`.
- Each stdlib unit is now a module of its own, named by its path (`std:core:vec`, `std:io:sys:ffi`): the 83 `module` lines are
  gone, and each unit imports the units it uses (`#import interfaces;`; `io/sys/file@*.fex` imports `ffi`). Order in `core`:
  `interfaces`, `string_view` and `heap` first; `allocator`, `hash`, `memory`, `panic`, `parse`, `iter`; then `string`, `span`,
  `vec`, `hashmap`; `utf8` last.
- Each folder has a re-export module beside it (`stdlib/core.fo`, `io.fo`, `async.fo`, `math.fo`, `net.fo`, `sync.fo`, `sys.fo`)
  that writes `pub #import core:vec;` and so on for each unit, so `#import @std:core;` keeps working and now names a file.
- A path that names both a unit and a folder names the unit: the file/folder ambiguity error is gone (the fixture
  `module_ambiguous` became the positive `unit_and_folder`). Folder imports still work until 2e.
- About 360 fixture and example files moved off `module` lines (done in four parallel batches, each checked with the commands
  CMake uses, then the whole suite together). Where a golden file or regex quotes line numbers, the line became the comment
  `// (module named by its path)`; the 12 `tests/llvm` goldens changed only in module names (`tests:llvm:x.f` -> `x.f`); six
  `CMakeLists.txt` regexes moved up a line or two; `tests/project/vis_private/other.fl` now imports `lib`.
- Still on `module` lines, for 2e: the fixtures that test them (`tests/negative/module_*.fl`, `named_module_ok`, `unit_split`,
  `module_clash`, `module_params_twice`, `pkg_module_prefix`), which become migration-error tests or go; `friend_ok`,
  `friend_grants`, `friend_private`, which D5 deletes; and `pkg_vis_ok`, whose `util_extra.fl` shows `mod` across two files of
  one module and must be rewritten with a part (`util.extra.fl`).

## 16. How step 2d was done

- VS Code: `package.json` contributes `explorer.fileNesting.patterns`, so `http.fo` folds `http.fl`, `http.fex`, the parts
  (`http.*.f*`) and the platform files (`http@*.f*`), and `http.fl` does the same when there is no `.fo`. New snippets `params`
  (`#params NAME = 0;`) and `import_part` (`#import [part];`) replace the `module` snippet.
- Grammars (VS Code JSON, the JetBrains bundle's JSON and plist): the directive rule is `(?<![\w#])#(import|friend|grant|params)\b`.
  The old `\b#import\b` never matched, because `\b` needs a word character before the `#`. The plist also had a broken entity
  (`&const amp;` for `&amp;const`) that made it invalid XML; fixed.
- JetBrains IDEs nest by fixed suffixes only, so `editors/clion/README.md` documents a File Nesting rule for `.fl`, `.fex` and the
  common `@target` files; parts are not folded there.
- The packaged `fool-vscode-0.1.0.vsix` and `Fool.tmbundle.zip` (in `editors/` and the repository root) were rebuilt with
  `build_vsix.py` and `package_clion.py`. They had not been rebuilt since earlier grammar changes (`pkg`, `mod`).
- The plist is generated from the bundle's JSON by `package_clion.py`, so the rebuild also brought it level with the JSON
  grammar (it had been missing the macro rules); all three grammars now match. After 2e the JetBrains README says files carry
  no `module` line.

## 17. How step 2e was done

- Parser: `parse_module_header` still reads a `module` line (path, `[part]`, `<params>`) but only to report it: "'module' lines
  are gone: a file's module is named by its path, so remove 'module X;'", adding "write its parameters as '#params A = ...;' in
  the module's main file" for `<...>` and "a part is a file named '<module>.p.fl'" for `[p]`. `ModuleAST::m_module_part` is no
  longer set.
- Module graph: `place_in_module` names a file by its path only (plus `[part]` for a part file); gone are
  `main_unit_module`, `declared_module_line`, `load_module_units` and `m_module_lines` (the package scan), and the checks
  `m_named_modules` / `m_file_modules` / `m_unit_modules`. `match_files` and `load_from_disk` look at one unit in one folder; an
  import of a folder says to import one of its modules or to write a re-export module beside it.
- Macros: a `mod` macro in a part is now visible to the module's other files and parts that import the part (an import of a
  part resolved with no unit filter, and the part counts as the same module). `pkg_vis_ok` found this when rewritten.
- Tests: `module_line.fl` (the three migration messages), `part_import_syntax.fl`, `folder_import`; `pkg_vis_ok` uses the
  parts `util.base.fl` and `util.extra.fl` instead of a second unit with the same `module` line. The BMI selftest samples and
  `tests/limits` sources lost their `module` lines. Removed, because they tested only `module`-line rules:
  `tests/negative/module_{name_double_colon,part_params,part_syntax,second_line,std_prefix}.fl`, `named_module_ok`,
  `module_clash`, `unit_split`, `module_params_twice`, `pkg_module_prefix`.
- Also removed: `friend_ok`, `friend_grants`, `friend_private` (and their 14 CMake cases). They depended on several units sharing
  one declared module (`fr:data`), which no longer exists, and `#friend` / `#grant` go in D5. D5 should take its cases from
  these fixtures in commit 98c31b2 when it writes the `pkg interface` replacements.

## 18. How D5 was done

- Syntax: `#friend` and `#grant` (every form, with or without `pub`) are parse errors: "'#friend' is removed" and "'#grant' is
  removed", pointing to `mod`, `pkg` or a `pkg interface`. The compiler side (grants, friend access, the AST nodes and the
  `.flbmi` grant records) was removed in `src/`.
- Tests: `tests/negative/friend_removed.fl` (the two errors); the friend/grant lines left `visibility_syntax.fl` and
  `member_privacy.fl`. The cases of `friend_ok` / `friend_private` (commit 98c31b2) became `tests/project/pkg_iface_ok` (a `pkg`
  field, a `pkg` method, a `pkg` function and a `pkg interface` impl used from another module of the package; private members
  used by their own file) and `pkg_iface_bad` (the same type in an installed package: its private member, `pkg` members,
  `pkg interface` method and `pkg` function are each an error in the app).
- Docs and editors: the "Friends" section of `language.md` §3 is gone; the grammars of `editors/vscode` and `editors/clion` no
  longer highlight `#friend` / `#grant`.

## 19. How step 4 (D4) was done

- `String::asView()` and `String::fromView(view)` already existed. This step added `pub interface IntoString { fn toString(this &const self) -> String; }`
  to `stdlib/core/string.fo`, with `impl IntoString for StringView;` there and the block in `string.fl` (it builds the string with
  `String::fromView`). `string_view` is unchanged and mentions no `String`; the dependency still runs from `string` to `string_view`.
- Test: `tests/run/into_string.fl`.

