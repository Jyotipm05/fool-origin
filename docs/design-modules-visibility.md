# Design note: modules, visibility and platform files

Status: **accepted; D1 revised; steps 1a′ and 1a″ implemented** (2026-12-18). Step 1a was first built as "module = folder"; the same day
D1 was changed back to declared module names (below), and step 1a′ replaced the folder version. [language.md](language.md)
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

### D1. Declared modules, file modules and partitions (revised)

The first version of D1 made a module a folder. It was built and then reversed: a folder that holds several small programs, or
a loose `app.fl` next to `util.fl`, became one module, so `#import util;` turned into a self-import and simple programs needed
`module` lines or folders to work. The revised rule keeps names chosen by the programmer, as in C++, and keeps the parts of the
folder version that solved problems 2 and 3.

- **A unit** is still the files of one folder that share a stem (D3 says what the stem is); private visibility covers a unit.
- **File modules.** A unit with no `module` line is a module of its own. Its name is its import path from the package root
  (`net/util.fl` is `net:util`). Simple programs write no `module` line at all: every file is a module and `#import util;` imports
  the file next to it.
- **Named modules.** `module net:http;` puts the unit in the module `net:http`. Units in any folders of the same package that write
  the same name form one module, and see each other's `pub`, `pkg` and `mod` names without imports and in any order (what
  `HashMap` and `MapIter` need). A unit's `.fo` and `.fl` name the same module or none; a file has at most one `module` line. A
  named module whose name is also the name of a file module of the package (`module net:util;` while `net/util.fl` has no line)
  is an error.
- **Names belong to a package.** The `module` line is written without the package; the full identity is (package, name). From
  another package the module is reached through the package prefix the language already has: `@pack:shapes:...` for an installed
  package, `@std:...` for the standard library, so `stdlib/core/vec.fo` writes `module core;` and is the module `std:core`. A
  package that writes `module net:http;` makes its own module, never someone else's (problem 3 is closed). The project being
  built, with or without `fool.toml`, is the local package: its modules print without a prefix.
- **Partitions.** A named module can be split into parts that only its own files may import:

  ```fool
  // net/http_parse.fl
  module net:http[parse];      // a part of net:http, called parse

  // net/http.fl
  module net:http;
  #import [parse];             // only files of net:http may write this
  pub #import [parse];         // ...and this re-exports the part's pub names to the module's importers

  // anywhere else
  #import net:http;            // the module; a part's file cannot be imported from outside
  ```

  - A part sees only what it imports: other parts (`#import [lex];`) and other modules. It does not see the module's other
    files, so a part never depends on the files that import it.
  - The imports between parts of one module are acyclic. `mod` covers the parts too; private still means the unit.
  - Template parameters are written on a plain `module` line of the module (`module net:http<TLS = 0>;`), never on a part; parts
    see them, with the arguments an import of the module gives (§10).
  - The part name is one identifier; `[a:b]` and `[]` are errors.
- **Imports stay paths.** A path names a unit or a folder; `#import` brings the `pub` names of the files it names, as today.
  Naming a part's file from outside its module is an error that says which module to import instead.
- **A file and a folder with the same name** in one directory (`core.fo` beside `core/`) stays an error, and facade files such as
  `stdlib/core.fo` stay deleted (problem 2).
- **Across modules** the import graph stays acyclic; the compiler orders modules topologically as now. LLVM symbols are
  `<package>:<module>.<function>` for other packages and `<module>.<function>` for the local package, so two packages with a
  module `util` do not collide.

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

### D3. Platform variants are marked with a dot qualifier

```text
tool.fo   tool.fl   tool.linux.fl   tool.epoll.fex   my_wasm.fo
```

- The **stem** is the file name up to the first `.`; `_` is always an ordinary part of a name (`my_wasm.fo` is the unit `my_wasm`,
  `math_simd.fl` is the unit `math_simd`).
- What stands between the stem and the extension is a **qualifier**. It must be a known target key (an operating system such as
  `linux`, `windows`, `darwin`, `wasi`, the family `posix`, or a backend such as `epoll`, `kqueue`, `iocp`, `wasm`); an unknown
  qualifier is an error that lists the known ones.
- A qualified file acts as if its whole content were under the matching `@target(...)`, so `tool.linux.fl` is read only when
  building for Linux. `@target` inside a file keeps working for finer choices.
- `unit_key` then needs no word list: it cuts at the first `.`.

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
- Under D1 both units declare the module `std:core` (`module core;`) and could refer to each other freely. The standard library does not rely on
  that for these two: the one-way direction keeps the code readable whichever way the folders are split later.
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
- Facade files `stdlib/*.fo` that only `pub #import` their folder (D1), and the test that checks their lists.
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
- **One module per file** in `stdlib/core`, which is one module `std:core` so that its types may refer to each other. Fine-grained
  imports stay possible by naming a unit (`@std:core:vec`), but ordering and cycle checks are per module.

## 5. Order of work

1. **D1 + D2**, in three patches, each building and passing the suite on its own:
   - **1a. Module = folder. Built, then superseded** by the revised D1 (§7 and §8 record what it changed).
   - **1a′. Declared modules, file modules, package-owned names. Done** (§9). Replace the folder-derived name with: the declared name, or
     the import path for a unit with no line; identity (package, name). Keep from 1a: one `module` line per file, the file/folder
     error, the deleted facades, `std:core` and each `sys/` folder as one module (their lines become `module core;`,
     `module io:sys;`, ...). Undo from 1a: the folder-mismatch error, loading a unit's whole folder, the fixture moves into
     `X/X.fl` folders and the per-example folders (each example is again a file module or names its module).
   - **1a″. Partitions. Done** (§10). `module m[part];`, `#import [part];`, `pub #import [part];`, the outside-import error, cycle check
     between parts; lexer/parser, `ModuleAST`, codec, `ModuleGraphPass1`.
   - **1b. `pkg` and top-level `mod`. Done** (§11). Lexer keyword, `DeclNode` field, parser, codec, `is_accessible` / `check_access`.
   - **1c. `impl` visibility follows the interface.**
2. **D5:** remove `#friend` / `#grant`; rewrite the friend tests as `pkg interface` cases.
3. **D3:** dot qualifiers; rename `stdlib` platform files (`event_loop_epoll.fl` → `event_loop.epoll.fl`, `file_posix.fl` →
   `file.posix.fl`, and so on) and give a clear error for the old `_suffix` form for one release.
4. **D4:** `IntoString` for `StringView` in `stdlib/core`.

Each step updates `language.md`, `source-structure.md`, the editor grammars where syntax changes, and the tests in the same patch.

## 6. Answers to the open questions

These were open when the note was accepted; the answers below are the defaults step 1 implements.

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
  line is, so its errors point at it. `BMI_FORMAT_VERSION` stays 1 until release; the cache key's front-end fingerprint already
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
