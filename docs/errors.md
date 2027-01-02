# Fool error codes

Every error foolc reports has a code: `file:3:7: error[T0046]: ...`. The letter is the phase that finds it:

| Letter | Phase |
| --- | --- |
| P | reading the source: lexer, macros and parser |
| T | checking: names, types, borrows, constants |
| L | lowering, linking, packages and fool.toml |

`foolc --explain T0046` prints a code's section. One code covers one kind of mistake, so a code may have
several messages; the messages that each code reports are listed under it (`...` stands for a name or type).
Warnings have no code.

## P0001: Unterminated block comment

A `/*` comment has no `*/` before the end of the file.

```fool
/* the rest of the file is a comment
```

**Fix:** close the comment with `*/`.

Messages:

- unterminated block comment

## P0002: Invalid character

The lexer met a character that starts no token (a stray `` ` ``, a lone `\`, a control character).

```fool
var x = 3 ` 4;
```

**Fix:** remove the character, or put it inside a string or a comment.

Messages:

- ... '...'

## P0003: Bad string literal

A string literal is not closed on its line, has an unknown escape, or (as `u8"..."`) is not valid UTF-8.

```fool
var s = "no end;
```

**Fix:** close the string with `"`; write `\u{...}` for a character, not lone `\x` bytes of a sequence.

Messages:

- a u8 string literal must be valid UTF-8 (use \u{...} for a character, not a lone \x byte of a sequence that is cut)
- unterminated string literal

## P0004: Bad raw string literal

A raw string is `r"..."` or `r#"..."#`, ending with `"` and as many `#` as it started with.

```fool
var s = r#"text";
```

**Fix:** end it with the same number of `#` it starts with: `r#"text"#`.

Messages:

- a raw string is r"..." or r#"..."# (as many '#' after it as before)
- unterminated raw string literal: it ends with '"'... and ...
- a u8 string literal must be valid UTF-8

## P0005: Bad character literal

A character literal is not closed, holds more than one character, or has an unknown escape.

```fool
var c = 'ab';
```

**Fix:** one character between single quotes (`'a'`), or a string for several.

Messages:

- unterminated character literal

## P0006: Error inside a macro's expansion

The code a macro produced has an error; the message says what, and names the macro.

**Fix:** correct the macro's template, or the arguments the call gives it.

Messages:

- ... (in the macro '...')

## P0007: `$error` in a macro

A macro's template reached `$error("...")`: the macro refuses these arguments, with its own message.

**Fix:** call the macro the way its message asks.

## P0008: Unclosed macro call

A macro call `$name(` has no matching `)`.

```fool
var x = $twice(3;
```

**Fix:** close the call: `$twice(3)`.

Messages:

- unclosed macro call '$...(': it needs a matching ')'

## P0009: No macro for these braces

Braces after a type name are expanded by a macro declared `for` that type, and none is.

**Fix:** declare `macro name(init: nested) -> expr for Type`, or build the value with a constructor.

Messages:

- no macro turns braces into ...this typea '...': declare 'macro name(init: nested) -> expr for ...Type... { ... }' in this module or in a module it imports

## P0010: Bad macro attribute

A macro attribute is `$[name]` or `$[name(arguments)]`, closed, and followed by the declaration it applies to.

```fool
$[derive(Debug)
```

**Fix:** close it with `]` and put the declaration right after it.

Messages:

- unclosed '$[': it needs a matching ']'
- an attribute is written '$[name(arguments)]' or '$[name]'
- '$[...]' must be followed by the declaration it is attached to

## P0011: Bad macro call

The macro is unknown, expands itself without end, produces the wrong kind of code for where it is called, or gets
arguments that do not match its parameters.

```fool
var x = $unknown(1);
```

**Fix:** declare or import the macro, and pass the arguments its parameters ask for.

Messages:

- unknown macro '...' (it is declared with 'macro ...(...) -> ...' in this file, `mod` in this module, `pkg` in a module of this package that this file imports, or `pub` in any module it imports)
- macro expansion is nested ... deep: '...' keeps calling itself or a macro that calls it
- '$[...]' is attached to a declaration, so the first parameter of the macro is that declaration: '...(target: item, ...)'; the macro is ...
- an attribute adds declarations beside the one it is attached to: '...' must produce 'items' or 'members', not ...
- the macro '...' produces ..., but it is called where ... is expected
- an argument of '...' is empty; the macro is ...
- the list '...' of '...' takes positional arguments
- '...' is given twice in the call of '...'
- too many arguments for '...'; the macro is ...
- '...' needs the argument '...'; the macro is ...
- the argument '...' of '...' ... (...)

## P0012: Nested too deep

Brackets, blocks or a long chain of operators nest deeper than the parser allows.

**Fix:** split the expression with variables, or the code into functions.

Messages:

- the code here is nested more than ... levels deep (brackets, blocks, or a chain like 'a + b + ...' or 'x.f().g()...'): split it into smaller pieces

## P0013: Unexpected token

The parser expected one thing (a `;`, a `)`, a name, ...) and found another.

```fool
var x = 3
```

**Fix:** write what the message says is expected.

Messages:

- ..., found '...'

## P0014: Bad call arguments

A call has two `capture=[...]` lists, a label on a pack value, or arguments after a pack passed on.

```fool
f(args..., 1);
```

**Fix:** one capture list; a pack passed on (`args...`) is the last argument and takes no label.

Messages:

- a call can have only one 'capture=[...]' list
- the values of a pack take no label: write '...' only on a single value
- a pack passed on ('args...') is always the last argument

## P0015: Bad lambda parameter

A lambda is not a method: it has no `this` parameter, and a parameter with a default value writes its type.

```fool
const f = (this &self) -> i32 { return 1; };
```

**Fix:** remove the receiver; capture what the lambda needs.

Messages:

- a lambda has no 'this' receiver
- a parameter with a default value writes its type: '(...: T = value)'

## P0016: Bad member after a value

A destructor is never called by name, a tuple's elements are `.0`, `.1`, ..., and `capture=[...]` needs a block
after the call.

```fool
v.dtor();
```

**Fix:** let the value go out of scope; name tuple elements by position.

Messages:

- a destructor is not called: the value is dropped when it goes out of scope
- a tuple element is named by its position: '.0', '.1', ...
- 'capture=[...]' needs a block after the call: name(capture=[...]) { ... }

## P0017: Integer literal out of range

The literal is above the largest value of any integer type (`u128`, 2^128 - 1).

**Fix:** use a smaller number, or a float.

Messages:

- integer literal '...' is out of range (the widest type, u128, holds up to 2^128 - 1)

## P0018: Bad literal suffix

A suffix follows a decimal number (`10_km`), and the number types are not suffixes.

```fool
var x = 10i64;
```

**Fix:** `10 as i64`, or give the variable a type (`var x: i64 = 10;`).

Messages:

- a literal suffix follows a decimal literal ('...' after '...')
- number literals take no type suffix: write '... as ...', or give the variable a type

## P0019: Bad intrinsic call

An `@` intrinsic is missing its `<type>` or takes other arguments; reflection is written with `&`.

```fool
var s = @slice(dog);
```

**Fix:** `@slice<Animal>(dog)`, as the message shows.

Messages:

- reflection is written with '&': use '&...(...)'
- Expected '<' and a base class after '@slice', e.g. @slice<Animal>(dog)
- Expected '<' and a type after '...', e.g. ...<T>()
- '...' takes no arguments

## P0020: Empty `@list`

`@list(...)` takes its element type from its values, so it needs at least one.

**Fix:** give values (`@list(1, 2, 3)`), or write the array type for an empty one.

Messages:

- '@list' needs at least one value: its type comes from them ('@list(1, 2, 3)'); an empty array has no length 0

## P0021: Bad named cast

`@static_cast<T>(value)` and the other casts take a target type in `<>` and exactly one value.

```fool
var x = @static_cast(3);
```

**Fix:** `@static_cast<i64>(3)`.

Messages:

- Expected '<' and a target type after '...', e.g. ...<T>(value)
- '...' takes exactly one operand

## P0022: Type arguments in the wrong place

In a struct literal the type arguments follow the type's name.

```fool
var p = geo::<i32>Point { 1, 2 };
```

**Fix:** `geo::Point<i32> { 1, 2 }`.

Messages:

- the type arguments of a struct literal follow the type's name: '...<...> { ... }'

## P0023: Bad braces

Braces hold either values in order or `.field = value` pairs, not both, and a field is named `.name`.

```fool
var p = Point { 1, .y = 2 };
```

**Fix:** `Point { 1, 2 }` or `Point { .x = 1, .y = 2 }`.

Messages:

- a field is named '.... = value' in braces
- '{ }' holds either values (in order) or '.field = value' pairs, not both

## P0024: Expected an expression

An expression was expected here; the empty tuple `()` does not exist yet.

```fool
var x = ;
```

**Fix:** write the value.

Messages:

- the empty tuple '()' is not supported yet
- Expected expression, found '...'
- a '?:' inside another '?:' needs parentheses, so it reads one way: 'a ? b : (c ? d : e)', or write a 'match' or an 'if' chain

## P0025: Optional of an optional

`T??` is not a type: an optional cannot be made optional again.

**Fix:** use one `?`, or a struct with a flag.

Messages:

- an optional type cannot be made optional again

## P0026: Bad type

The type is written wrongly: the `const` goes after `&`/`*`, `&auto` is only for results of `this &auto self`
methods, and only `@extern("C") fn(...)` names an ABI.

```fool
fn f(p: const*u8) {}
```

**Fix:** `*const u8` (the pointee is read-only).

Messages:

- ...'const...*&' is not a type: write '...*&const T' (the pointee is read-only)
- '&auto' is only for the result of a method with a 'this &auto self' receiver (it is '&const' for a const object, '&' for a mutable one)
- a function pointer type names its ABI as '@extern("C") fn(...)': only "C" is supported
- Expected 'fn(...)' after '@extern("C")' in a type: '@extern("C") fn(*u8) -> u32'
- Expected type, found '...'

## P0027: Bad tuple type

A one-element tuple type has a comma (`@c(T,)`); the empty tuple is not supported yet.

**Fix:** `@c(i32,)`.

Messages:

- the empty tuple '()' is not supported yet
- a one-element tuple type is written with a comma: '@c(T,)'

## P0028: Bad computed type

`@type_of`, `@if_type`, `@result_of` and the other type functions take the arguments shown in the message.

```fool
type T = @if_type<N > 0, A, B>;
```

**Fix:** `@if_type<(N > 0), A, B>`.

Messages:

- Expected type, found '...' (types computed with '@' are @type_of, @ref_type_of, @remove_ref, @remove_const, @pointee, @result_of and @if_type)
- Expected '<' after '...', e.g. ...if_type<(cond), A, B>...result_of<F, A><T>
- Expected '(' around the condition of '@if_type', e.g. @if_type<(N > 0), A, B>
- '...' takes ... type arguments, not ...
- '@result_of' needs the function type, then the argument types: @result_of<F, A, B>
- '...' takes types, not named constants

## P0029: Bad type pack

Only functions have a type pack, at most one, last, and without a default.

```fool
fn f<Ts..., T>() {}
```

**Fix:** `fn f<T, Ts...>(args: Ts...)`.

Messages:

- only a function has a type pack ('......'): types that hold packs wait for a Tuple type
- a function has at most one type pack
- the type pack is always the last type parameter
- a type pack has no default: it holds the types of the values the call gives

## P0030: Bad module path

Module names are separated by single `:` (`std:core`).

```fool
#import std::core;
```

**Fix:** `#import std:core;`.

Messages:

- Expected module name, found '...'
- write module names with single ':' separators, e.g. 'std:core', not '::'

## P0031: Bad module header

The `module` line names parameters the module does not take, or in the wrong place.

**Fix:** write the parameters as `#params NAME = ...;` in the module's main file.

## P0032: Bad `#prefix`

A file has at most one `#prefix`, followed by a name.

**Fix:** `#prefix geo;`, once.

Messages:

- Expected the module's prefix after '#prefix', found '...'
- a file has one '#prefix'

## P0033: Bad `#params`

A file has one `#params` line naming its parameters with defaults.

```fool
#params;
```

**Fix:** `#params FAST = 0, SIZE = 8;`.

Messages:

- '#params' names no parameter: write 'NAME = default', e.g. '#params FAST = 0;'
- a file has one '#params': write all its parameters there ('#params A = 0, B = 1;')
- this file's 'module' line already gives template parameters: write them only in '#params'
- a '#str' parameter has a string literal as its default: '#str ... = "text";' (for a number, use '#params')
- '#str' names no parameter: write 'NAME = "text"', e.g. '#str TITLE = "fool";'

## P0034: Bad part name

A part is named by one name in brackets.

```fool
#import geo[];
```

**Fix:** `#import geo[parse];`.

Messages:

- '...[]' names no part: write one name in the brackets, e.g. '...[parse]'
- Expected a part name after '...[', found '...'
- a part name is one name, not a path: '...[...]'

## P0035: Bad import path

The path of an `#import` is malformed.

**Fix:** `#import name;`, `#import @std:core;` or `#import {a, b} from name;`.

## P0036: Name imported under another name

The file imports this name with `as`, so the old name is not visible here.

**Fix:** use the new name the message gives.

Messages:

- '...' is imported as '...' in this file; write '...'

## P0037: Bad import list

An `#import { ... }` list names nothing, names one import twice, or has more new names after `as` than imported names.

```fool
#import {} from geo;
```

**Fix:** list the names: `#import {area, Point} from geo;`.

Messages:

- Expected a name to import, found '...'
- '#import { }' names nothing to import
- Expected a new name for an imported name, found '...'
- 'as {...}' has more names than '{...}' has imported names
- '...' names two of the imports
- 'as { }' names nothing
- Expected 'from' after the imported names
- '.......' names a part of the module '...': only the module's own files import it, as '#import [...];'; import '...' instead
- Expected the prefix after 'as', found '...'
- 'as ...' gives a prefix, but '{...} from' and '* from' bring names in without one

## P0038: Unclosed macro attribute

A `$[` has no matching `]`.

**Fix:** close it with `]`.

Messages:

- unclosed '$[': it needs a matching ']'

## P0039: Bad macro call syntax

A macro call is `$name(arguments)`, closed with `)`.

**Fix:** `$twice(3)`.

Messages:

- a macro call is written '$...(arguments)'
- unclosed macro call '$...(': it needs a matching ')'

## P0040: Bad macro definition

A macro's parameter kinds and result kind are from a fixed list, its list parameter is last, names are unique and
its template is closed.

```fool
macro twice(x: number) -> expr { $x + $x }
```

**Fix:** use a known kind (`expr`, `stmt`, `block`, `type`, `ident`, `path`, `literal`, `item`, `tokens`, `nested`).

Messages:

- unknown macro argument kind '...' (expr, stmt, block, type, ident, path, literal, item, tokens or nested)
- Expected a default value after '='
- a list parameter ('......') must be the last parameter
- macro parameter '...' is declared twice
- unknown macro result kind '...' (expr, stmts, items, members or type)
- a macro 'for ...' produces 'expr' and takes the braces as its last parameter: '(init: nested)' or '(ty: type, init: nested)'
- Expected '{' to start the template of the macro
- the template of macro '...' is not closed: it needs a matching '}'

## P0041: Bad attribute or directive

Attributes take `key = value` arguments; serialization is `$serialize`; macros are called `$name(...)`.

```fool
@serialize class P { ... }
```

**Fix:** `$serialize class P { ... }`.

Messages:

- unknown directive '$...' (the directive is $serialize; macros are called $name(...) and attached $[name(...)])
- serialization is written '$serialize', not '@serialize'
- Expected attribute argument value, found '...'

## P0042: Attribute that does not apply

The attribute does not apply to this declaration, `@else` has no `@if`, or two visibilities are given.

```fool
pub pkg fn f() {}
```

**Fix:** one of `pub`, `pkg`, `mod`; put each attribute on what it applies to.

Messages:

- '@...' without a preceding '@if'
- a declaration has one of 'pub', 'pkg' and 'mod', not two
- '...' cannot be applied to 'module'
- '...' cannot be applied to '...'; write 'pub #import' to pass imported names on
- a macro takes no attributes
- a literal fn says where its name goes: 'post literal fn' for a suffix ('250ms'), 'pre literal fn' for a prefix ('re"..."')
- '...' is removed: share members with `pkg` (visible in the package) or a `pkg interface`
- Expected 'fn' after 'async'
- an 'impl' block is written at the top level of a file, not inside a namespace or an '@if'
- Attribute is not followed by a declaration
- Unexpected '...' at declaration level
- '#params' takes no visibility: a module's parameters are set by its importers ('#import m<A = 1>;')
- '#params' is written at the top level of a file, without '@if' or attributes
- '#prefix' is written at the top level of a file, without visibility, '@if' or attributes
- '#str' is written at the top level of a file, without visibility, '@if' or attributes (its constants are private to the file)

## P0043: Bad `use`

`use` names a prefix and a name, or `*`.

**Fix:** `use sh::volume;` or `use sh::*;`.

Messages:

- 'use' names a prefix and a name: 'use sh::volume;' or 'use sh::*;'

## P0044: Type in a namespace

A namespace holds functions, constants and namespaces; types are not declared in one yet.

**Fix:** declare the type at the top level of the file.

Messages:

- only functions, constants and nested namespaces can be declared inside a namespace (types cannot yet)

## P0045: Expected a function name

`fn` is followed by the function's name.

**Fix:** `fn area(...)`.

Messages:

- Expected function name, found '...'

## P0046: Bad parameter list

A receiver is `this &self`, `this &const self` or `this self`, and `...` is the last parameter.

```fool
fn len(this const& self) -> usize;
```

**Fix:** `fn len(this &const self) -> usize;`.

Messages:

- 'this const& self' is not a receiver: write 'this &const self' (a read-only borrow)
- '...' ends the parameter list

## P0047: Bad pack parameter

A pack parameter (`args: Ts...`) is the last parameter, has no default, is the only one naming the type pack, and
excludes C's `...`.

```fool
fn f<Ts...>(args: Ts..., n: i32) {}
```

**Fix:** put `args: Ts...` last.

Messages:

- '...' names the type pack '...', which only the pack parameter can: write '...: ......'
- the pack parameter '...' is always the last parameter
- the pack parameter '...' has no default: it holds the values the call gives
- a function has either a pack parameter or C's '...', not both
- '...' takes several values, so its type is a type pack: write '<Ts...>' and '...: Ts...' (values of one type are passed as a 'Span<T>' or an 'InitList<T>')
- the type pack '...' needs a parameter that holds its values, e.g. 'args: ......' as the last parameter

## P0048: Capture list on a function

Only lambdas capture; a function uses its parameters and program-wide names.

**Fix:** remove `capture=[...]`, or pass the value as a parameter.

Messages:

- a function declaration cannot have a capture list; it can only use program-wide names
- a function declaration writes the type of each parameter: ...
- a function declaration writes its result type: ...

## P0049: Bad literal function

A `pre literal fn` takes one `StringView`; a `post literal fn` takes `i64` or `f64`; both are plain module
functions returning the value, and cannot reuse a number type's name or the built-in `u8"..."` / `r"..."`.

```fool
post literal fn km(n: i32) -> Length;
```

**Fix:** `post literal fn _km(n: i64) -> Length;`.

Messages:

- a literal fn is a plain function of a module: no receiver, owner or type parameters
- a 'pre' literal fn takes one 'StringView' parameter (for '..."..."'); numbers take a 'post' literal fn
- '...' is the name of a number type and cannot be a literal prefix
- 'u8"..."' is the built-in UTF-8 string literal and cannot be a literal prefix
- '..."..."' is the built-in raw string literal and cannot be a literal prefix
- a literal fn returns the value the literal stands for ('pre literal fn ...(text: StringView) -> T')
- '...' is the name of a number type and cannot be a literal suffix
- a 'post' literal fn takes one parameter, 'i64' (for '250...') or 'f64' (for '1.5...'); strings take a 'pre' literal fn
- a literal fn returns the value the literal stands for ('post literal fn ...(n: i64) -> T')

## P0050: Nested method path

A method definition names one owner.

```fool
fn a::b::f() {}
```

**Fix:** `fn Owner::name(...)`.

Messages:

- Nested method paths are not supported; use 'fn Owner::name'

## P0051: Bad forwarding function

A forwarding body (`fn f(...) = g(...);`) is one call of a named function, with parameters, literals or `constx`
constants as arguments.

```fool
fn twice(x: i32) -> i32 = g(x * 2);
```

**Fix:** compute in a normal body, or pass only parameters and constants.

Messages:

- a forwarding function's body is one call of a named function: 'fn area_hw(h: i32, w: i32) -> i32 = area(w, h);'
- an argument of a forwarding call is a parameter, a literal or a 'constx' constant

## P0052: Bad constructor or destructor

`~From<T>` names its source type and converts one value; `~fields` is `@implicit ctor ~fields;`; a destructor has
no name and no parameters besides its receiver.

```fool
dtor cleanup(this &self);
```

**Fix:** `dtor(this &self);`.

Messages:

- '~From' names its source type: 'ctor ~From<StringView>(...)', or 'ctor ~From<InitList<T>>(...)' for a list
- '~fields' is written '@implicit ctor ~fields;' in the type's body
- '~...' is planned but not available yet
- unknown special constructor '~...' (the known one is '~From<T>')
- a type has one destructor, so it has no name: write 'dtor(this &self)'
- inside an 'impl' a constructor writes no receiver: 'this &out self' is in its declaration
- the receiver of a constructor is 'this &out self': the object it builds, which starts uninitialized
- Expected ',' or ')' after 'this &out self'
- a constructor builds an object: write 'ctor ...(this &out self, ...)'
- 'ctor ~From<...>' converts one value of type '...': write 'ctor ~From<...>(this &out self, value: ...)'
- a destructor takes no parameters besides its receiver
- inside an 'impl' a destructor writes no receiver: 'this &self' is in its declaration
- a destructor is written 'dtor(this &self)'
- ...a constructor has no result type: its result is the type itselfa destructor has no result

## P0053: Bad `impl`

An `impl Type { ... }` holds bodies of methods declared in the class, without `pub`, `Type::` or interfaces.

```fool
impl Shape for Circle { ... }
```

**Fix:** list interfaces after the class name (`class Circle: Shape`), and write bodies in `impl Circle { fn area() ... }`.

Messages:

- 'impl Interface for Type' is not a part of Fool: list the interface after the type's name, 'class Dog: ...', and declare its functions in the class
- an 'impl' holds the bodies of a type's methods, so it has a block: 'impl ... { ... }'
- visibility is declared in the class: remove 'pub' from a method of an 'impl'
- inside an 'impl' a method is written 'fn name(...)', without the type and '::'
- a method of an 'impl' has a body; its declaration is in the class
- a 'static' function has no receiver: remove 'static' or the 'this' parameter
- a constructor or destructor of an 'impl' has a body; its declaration is in the class
- Expected 'fn', 'ctor' or 'dtor' inside 'impl', found '...'

## P0054: Bad interface member

An interface holds `fn` declarations with a receiver.

```fool
interface Shape { static fn make() -> Shape; }
```

**Fix:** give the function a `this` receiver.

Messages:

- a 'static' function has no receiver: remove 'static' or the 'this' parameter
- Expected 'fn' inside interface, found '...'

## P0055: Bad ruleset

A ruleset has type parameters and requirements that end with `;`; `nothrow` and associated types do not exist yet.

```fool
ruleset Small { fn size() -> usize { return 1; } }
```

**Fix:** `ruleset Small<T> { fn size(this &const self) -> usize; }`.

Messages:

- a ruleset is a condition on types: write its type parameters, e.g. 'ruleset Small<T> { ... }'
- 'nothrow' requirements are not supported yet: Fool does not track which functions can panic
- Expected 'field Type::name: FieldType;'
- associated types ('type C::Item;') are not supported yet: Fool types have no member types
- a function in a ruleset is a requirement: it ends with ';' and has no body
- a 'static' function has no receiver: remove 'static' or the 'this' parameter
- '...' has no receiver, so it is a static function: write 'static fn'
- '...' is not a type parameter of ruleset '...'
- Expected 'requires', 'fn', 'field' or '}' in a ruleset, found '...'

## P0056: `where` instead of `requires`

A condition on types is written with `requires`.

**Fix:** `fn f<T>(x: T) requires Hashable<T>`.

Messages:

- a condition is written with 'requires', not 'where'

## P0057: Bad condition on types

A condition is a ruleset or interface applied to types (`Hashable<T>`, `T: Shape`), a constant `(N > 0)`, or a
negation.

**Fix:** write it as the message shows.

Messages:

- Expected '<' and the types the condition is about, e.g. '...<T>' (or 'T: ...')
- Expected a condition on types, such as 'Hashable<T>', 'T: Shape', '(N > 0)' or '!Pointer<T>', found '...'

## P0058: Bad class member

A member has one visibility; dispatch words go before `fn`; a generic type has no static variables; `~fields` is
written once with `@implicit`.

```fool
pub priv x: i32;
```

**Fix:** one visibility per member.

Messages:

- a member has one of 'pub', 'pkg', 'mod' and 'priv', not two
- '...' is written twice
- 'virtual', 'override', 'shadow' and 'final' apply to a method: write them right before 'fn' of a method with a receiver
- a static variable of a generic type is not supported (it would need one per instantiation)
- 'ctor ~fields' takes only '@implicit'
- write '@implicit ctor ~fields;': braces fill the fields without a call
- 'ctor ~fields' is written twice
- a constructor is not 'static': it already belongs to the type
- a 'static fn' has no receiver: remove 'static' or the 'this' parameter of '...'
- '...' has no receiver, so it is a static function: write 'static fn'
- the two methods '...' of a const pair take the same parameters; only the receiver differs ('this &self' / 'this &const self')
- Expected 'fn', 'var', 'const' or 'constx' after 'static', found '...'
- Expected a field after 'mut' ('mut name: Type;'): only fields are 'mut', found '...'
- Expected field or method in type body, found '...'

## P0059: Bad blueprint member

A blueprint holds `fn` declarations.

**Fix:** write `fn ...;` inside it.

Messages:

- Expected 'fn' inside blueprint, found '...'

## P0060: Bad enum

An enum's name is followed by `{` and its variants.

**Fix:** `enum Mode { Read, Write }`.

Messages:

- Expected '{' after enum name, found '...'

## P0061: Variable without a value or type

A `const` needs an initializer, and a `var` needs a type or an initializer.

```fool
var x;
```

**Fix:** `var x: i32;` or `var x = 0;`.

Messages:

- '...' binding '...' requires an initializer
- variable '...' needs a type annotation or an initializer

## P0062: Expected a block

A block in `{ }` was expected.

**Fix:** add the braces.

Messages:

- Expected '{', found '...'

## P0063: Bad `|` pattern

`|` joins variants: another variant follows it.

**Fix:** `Mode::Read | Mode::Write => ...`.

Messages:

- Expected another variant after '|', e.g. 'Mode::Read | Mode::Write', found '...'

## P0064: Bad match pattern

A pattern is a literal, a name, `_`, or `Enum::Variant(...)`.

**Fix:** write the variant with its enum's name: `Shape::Circle(r)`.

Messages:

- A match pattern names a variant as 'Enum::Variant' (or is a literal value, a lowercase name that takes the value, or '_')

## P0065: Bad `match` expression

A `match` used as a value has arms `pattern => value,` and at least one arm.

```fool
var a = match s { Shape::Empty => { 0.0 } };
```

**Fix:** `Shape::Empty => 0.0,`.

Messages:

- Expected '{' after the value of 'match', found '...'
- An arm of a 'match' expression gives a value, not a block: write 'Shape::Empty => 0.0,'
- Expected ',' after the value of a match arm, found '...'
- A 'match' needs at least one arm

## P0066: Bad `match` statement

A `match` has its value, then `{`, then at least one arm.

**Fix:** `match s { Shape::Empty => { ... } }`.

Messages:

- Expected '{' after the value of 'match', found '...'
- A 'match' needs at least one arm

## P0067: Bad `for` over a range

A range gives integers: it is looped over by value, and they cannot be taken apart.

```fool
for (&i in 0..10) {}
```

**Fix:** `for (i in 0..10)`.

Messages:

- '...' is bound twice
- a range has no elements to refer to: write 'for (i in a..b)' or 'for (const i in a..b)'
- a range gives integers, which cannot be taken apart: write 'for (i in a..b)'

## P0068: Bad `for` header

A `for` is `for (init; condition; step)` or `for (x in values)`, in parentheses.

**Fix:** `for (i in 0..n) { ... }`.

Messages:

- Expected '(' after 'for', found '...': write 'for (var i: T = start; condition; step) { ... }' or 'for (x in collection) { ... }'

## P0069: Bad `@for`

`@for` goes through a pack: `@for (x in args) { ... }`.

**Fix:** write `in` and the pack.

Messages:

- Expected 'in' and a pack after the name, e.g. '@for (x in args) { ... }'

## P0070: Bad structured binding

A binding is `var` or `const` (not `constx`), names each element once, and a struct binding names a field.

```fool
constx (a, b) = pair;
```

**Fix:** `const (a, b) = pair;`.

Messages:

- a structured binding is 'var' or 'const', not 'constx'
- '...' is bound twice
- a struct binding names at least one field ('var { x } = p;')

## P0071: Bad statement attribute

`@else`/`@elif` follow an `@if`, and a destructuring declaration takes no attribute.

**Fix:** put the attribute on a plain declaration, or add the `@if`.

Messages:

- '@...' without a preceding '@if'
- an attribute cannot be given to a destructuring declaration

## T0001: Conflicting borrows

A value is borrowed mutably while another borrow of it is alive (or immutably while a mutable one is).

```fool
var a = &v; var b = &v; a.push(1); b.push(2);
```

**Fix:** end one borrow before taking the other, or use only one reference.

Messages:

- cannot borrow ... as mutable more than once at a time
- cannot borrow ... as mutable because it is also borrowed as immutable
- cannot borrow ... as immutable because it is also borrowed as mutable

## T0002: Use while mutably borrowed

A variable is read while a mutable borrow of it is still in use.

**Fix:** finish using the mutable reference first.

Messages:

- cannot use '...' because it is mutably borrowed ...

## T0003: Assignment while borrowed

A variable is assigned while a reference to it is still in use.

**Fix:** assign after the last use of the reference.

Messages:

- cannot assign to '...' because it is borrowed ...

## T0004: Returning a reference to a local

A function returns a reference to (or into) a local variable, which ends with the call.

```fool
fn f() -> &i32 { var x = 1; return &x; }
```

**Fix:** return the value itself, or a reference to something the caller passed in.

Messages:

- cannot return a reference to local variable '...': it does not live long enough
- cannot return '...': it borrows local variable '...' which does not live long enough

## T0005: Constant evaluation failed

A constant expression (`constx`, an array length, `@if`, a type argument) cannot be computed while compiling:
it calls something with no compile-time form, overflows, divides by zero or has the wrong type. The message says
which step failed and through which calls.

```fool
constx N: u8 = 200 + 100;
```

**Fix:** keep constant expressions to literals, constants and `constx` functions, within the type's range.

Messages:

- '...' takes numbers in a constant expression
- '...' ...
- '...' cannot run in a constant expression ('...' has no compile-time form)
- ... is a bool: found ...a floatan integer
- ... is an integer: found ...a float (use 'as' to convert it)a bool
- the value ... of ... does not fit its type
- ... is a float: found a bool
- this condition on types cannot be decided in a constant evaluation (IsInteger, IsFloat, IsChar and IsBool of a scalar type can)
- constant evaluation ran more than ... steps: is there a loop that does not end?
- a constant evaluation can only assign to its own local variables
- '...' is a constant (or a parameter) and cannot be assigned
- only variables can be declared in a constant evaluation
- '...' has type '...', which a constant expression cannot hold (integers, floats, bools and chars only)
- '...' needs an initial value in a constant evaluation
- this statement does nothing in a constant evaluation: assignments and calls are what it can run
- the condition of 'if' must be a bool
- the condition of 'while' must be a bool
- the condition of 'for' must be a bool
- this statement is not allowed in a constant evaluation (it can declare variables, assign, use if, while and for, return, break, continue and call constx functions)
- a call is not a constant expression here
- only a named constx function can be called in a constant expression
- '...' is not a constx function declared above this point: write 'constx fn ...(...)' before the constant that calls it
- '...' has no parameter '...'
- too many arguments for '...'
- '...' needs the argument '...'
- @option(...) takes the option's name as a string: @option("log_level")
- the package has no option '...' (options are declared in its fool.toml: [options....] default = ...)
- a string is compared only with a text option, an [info] string or a version
- a text option or [info] string is compared with '==' or '!=' and a string ('@option("mode") == "fast"')
- a text option or [info] string is compared with '==' or '!=' ('@option("mode") == "fast"')
- '...' is not allowed in a top-level @if that controls imports (only @version, @info, @has, @feature, @option, def, #params, os and arch)
- only @version, @info, @has, @feature, @option, def, #params, os and arch are allowed in a top-level @if that controls imports
- '~' matches a package version against a requirement: @version("kit") ~ "^2.1"
- '~' takes a version requirement string on the right: @version("kit") ~ "^2.1"
- invalid version requirement '...': ...
- '...' is not a valid version
- '...' is not a valid version (expected MAJOR.MINOR.PATCH)
- invalid version in comparison
- @option(...) does not take named arguments
- @option(...) takes 1 or 2 string arguments: @option("log_level") or @option("kit", "log_level")

## T0006: Object used before its fields are set

In a constructor, the object is used as a whole before every field is initialized.

**Fix:** set every field first, then call methods or pass `self` on.

Messages:

- ... before the field(s) ... of '...' are initialized

## T0007: Field read before it is set

In a constructor, a field (or a method, or a capture of `self`) is used before the fields it needs are set.

```fool
ctor(this &out self) { self.b = self.a; self.a = 1; }
```

**Fix:** set fields in the order they are needed.

Messages:

- '...' is used before the field(s) ... are initialized
- field '...' is read before it is initialized
- a method of '...' is called before the field(s) ... are initialized
- '...' is captured before the field(s) ... are initialized

## T0008: Field set twice in a constructor

A constructor sets each field once, and does not assign the whole object after setting some fields.

**Fix:** remove the second assignment.

Messages:

- '...' is assigned as a whole after some of its fields are initialized
- field '...' is already initialized; a constructor sets each field once

## T0009: Module parameter without a value

A `#params` parameter has no default and the import gives no argument for it.

**Fix:** give it a default (`#params N = 8;`) or pass it: `#import buf<N = 16>;`.

Messages:

- module parameter '...' has no default value and no argument was supplied

## T0010: Bad attribute

An attribute has wrong arguments or is placed where it does not apply: `@target`, `@extern`, `@inline`,
`@pinned`, `@link_name`, arrays across C calls, and so on. The message says what it takes.

```fool
@inline(sometimes) fn f() {}
```

**Fix:** write the attribute as the message shows.

Messages:

- @target arguments must be 'key = "value"' pairs
- unknown @target key '...' (expected os, arch or pointer_width)
- @extern requires an ABI name, e.g. @extern("C")
- C takes an array as a pointer to its first element: declare '*...' (and the length if the function needs it), and pass 'a.data()'
- a C function cannot return an array; return a pointer, or a struct that holds the array
- '@intrinsic' is for the standard library: call the functions of '@std:math' instead
- '@intrinsic' takes an LLVM intrinsic ('@intrinsic("llvm.sqrt")') or a C math function ('@intrinsic("libm.atan2")')
- '@intrinsic' applies to a function declared without a body
- $serialize applies to classes, structs and enums
- $serialize accepts only 'format = "json"', 'format = "binary"' or 'format = "text"'
- unknown $serialize format '...' (expected json, binary or text)
- '@pinned' applies to classes and structs
- '@pinned' takes no arguments
- '@no_copy' applies to classes and structs
- '@no_copy' takes no arguments
- '@unsafe_sendable' applies to classes and structs
- '@unsafe_sendable' takes no arguments
- '@format_pattern' applies to classes and structs
- '@format_pattern' takes no arguments
- '@inline' applies to functions
- '@inline' takes nothing (a hint), 'always' or 'never': '@inline(always)'
- unknown attribute '@...' (expected target, extern, intrinsic, inline, align_as, pinned, no_copy, unsafe_sendable or format_pattern)

## T0011: Receiver missing in a const pair

A method declared twice as a const pair needs its receiver written in each definition.

**Fix:** write `this &self` or `this &const self` in the definition.

Messages:

- '...' is a const pair: write the receiver of this definition ('this &self' or 'this &const self')

## T0012: Redefinition

A name is declared twice in one place, or a declaration is written where it is not allowed yet.

```fool
fn f() {} fn f() {}
```

**Fix:** rename or remove one.

Messages:

- ...redefinition of ... '...'
- a literal suffix of your own starts with '_': 'post literal fn _...(...)', written '10_...' (the suffixes without one belong to the standard library)
- 'type' is written at the top level of a file for now, not inside a namespace
- the type alias '...' is declared twice
- 'use' is written at the top level of a file for now, not inside a namespace

## T0013: Bad `use`

`use` takes names from an import's prefix, and only names that import exports.

**Fix:** `#import geo; use geo::area;`.

Messages:

- '...' is not the prefix of an import of this module; 'use' takes names from an import ('#import geo; use geometry::area;')
- '...' is not exported under '...'

## T0014: Name not importable

A selective import names something the module does not declare, or does not export (`pub`).

```fool
#import {secret} from geo;
```

**Fix:** import an exported name, or mark the declaration `pub`.

Messages:

- '...' is not declared in '...'
- the macro '...' is private to '...'; declare it `pub macro` to import it
- '...' is private to '...'; declare it `pub` to import it

## T0015: Bad type alias

A type alias stands for itself, is private to its module, or is given the wrong number of type arguments.

**Fix:** break the cycle, mark it `pub`, or pass the right arguments.

Messages:

- the type alias '...' stands for itself (directly or through other aliases)
- the type alias '...' is private to '...'; declare it `pub` to use it from another module
- the type alias '...' takes ... type argument(s), not ...

## T0016: Type arguments on a prefix

Type arguments follow the type's name, not a module prefix.

**Fix:** `geo::Point<i32>::make()`.

Messages:

- type arguments follow the type's name, not the prefix: '...::...::...<...>'

## T0017: Bad array length

An array length is a positive constant integer.

```fool
var a: [i32; n];
```

**Fix:** use a literal or a `constx`; use `Vec<T>` for a length known only at run time.

Messages:

- the length of an array is a constant integer: a literal, a 'constx' or arithmetic on them, as in [u8; 16]
- an array holds at least one element

## T0018: Not visible here

The declaration is `pkg`, `mod` or private, so this code cannot use it.

**Fix:** widen its visibility (`pub`, `pkg`, `mod`) or use it from where it is visible.

Messages:

- ... '...' is visible only in its package (it is written `pkg`); declare it `pub` to use it from another package
- ... '...' is visible only in its module '...' (it is written `mod`); declare it `pkg` or `pub` to use it from another module
- ... '...' is private to '...'; declare it `pub` to use it from another file (or `mod` for this module, `pkg` for this package)

## T0019: Unknown or unusable type

The type is not declared or imported, or it cannot cross a C function pointer.

```fool
var x: Strng;
```

**Fix:** spell or import the type; give C pointers integers, floats and pointers.

Messages:

- 'f128' is reserved for a 128-bit float, which Fool does not have yet: use 'f64'
- unknown type '...'
- a C function pointer takes integers, floats and pointers; '...' is not one... (C's bool may differ: use 'i32' or 'u8') (pass a pointer to it)
- a C function pointer returns an integer, a float, a pointer or nothing; '...' is not one

## T0020: Non-bool `@if_type` condition

The condition of `@if_type` must be a `bool` constant.

**Fix:** compare: `@if_type<(N > 0), A, B>`.

Messages:

- the condition of '@if_type' must be a 'bool' constant, not '...'

## T0021: Method more visible than its type

A member is never more visible than the type it belongs to.

**Fix:** lower the method's visibility or raise the type's.

Messages:

- method '...' is ...: a member is never more visible than its type

## T0022: Field not visible

The field is private, `pkg` or `mod`, or a base class's private part, so this code cannot use it.

**Fix:** use a method the type exposes, or widen the field's visibility.

Messages:

- ... is ...: a member is never more visible than its type
- ... is private to ...structclass '...': outside its own code the base is reached only by converting to the base type
- ... is visible only in its package (it is written `pkg`)
- ... is visible only in its module '...' (it is written `mod`)
- ...use

## T0023: Method not visible

The method is private, `pkg` or `mod`, so this code cannot call it.

**Fix:** call a visible method, or widen its visibility.

Messages:

- method '...' is visible only in its package (it is written `pkg`)
- method '...' is visible only in its module '...' (it is written `mod`)
- method '...'...call

## T0024: Used before declared

A local name is used before the line that declares it.

**Fix:** move the declaration above the use.

Messages:

- '...' is used before its declaration

## T0025: Constant does not fit

A constant initializer does not fit the declared type (range, float to integer, bool to number, chars).

```fool
const b: u8 = 300;
```

**Fix:** choose a wider type, or a value in range.

Messages:

- cannot initialize ... with a floating-point value
- cannot initialize ... with a boolean value
- value ... is not one UTF-8 code unit (a 'char8' holds 0..0x7F alone; a longer character is several code units: write it in a string)
- value ... is not a Unicode scalar value (a surrogate or above U+10FFFF)
- value ... does not fit in ...
- cannot initialize ... with a non-boolean value

## T0026: Bad base class

The base of a class is a class (not an enum, ruleset or itself), and it is declared.

**Fix:** name an existing class; meet rulesets by having what they ask for.

Messages:

- the base of '...' must be a class
- the base of '...' must be a class, not an enum
- '...' is a ruleset: a type meets it by having what it asks for, so it is not listed; remove it
- unknown base class or interface '...' of '...'
- '...' is its own base: the chain of base classes is a cycle

## T0027: Bad `virtual` / `override` / `final` / `shadow`

Dispatch words apply to class methods with a receiver, in valid combinations (`override final`, not
`virtual override`), and `override` needs a virtual method of the base with the same signature.

```fool
struct S { virtual fn f(this &self); }
```

**Fix:** use a class, or drop the word; follow the combination the message gives.

Messages:

- '...': a struct has no vtable, so its methods cannot be 'virtual', 'override' or 'final' (use a class)
- '...': 'override' keeps the method virtual, remove 'virtual'
- '...': 'shadow' hides a non-virtual method and cannot be combined with 'virtual', 'override' or 'final'
- '...': 'final' ends a chain of overrides, write 'override final'
- '...' has no receiver: 'virtual', 'override', 'shadow' and 'final' apply to methods
- '...' is marked 'override' but no base class of '...' has a virtual method '...'
- '...' is marked 'shadow' but no base class of '...' has a method '...' to hide
- 'virtual' may only be introduced in a class without a base class (the vptr sits at offset 0, so '&...' to a base stays free); '...' is in '...', which derives from a class
- '...' is 'final': '...' cannot override or hide it
- '...' is virtual: it is overridden, not shadowed, write 'override'
- '...' is already virtual: write 'override', not 'virtual'
- '...' overrides the virtual '...': write 'override'
- '...' is not virtual, so there is nothing to override (write 'shadow' to hide it)
- '...' hides the non-virtual '...': write 'shadow' ('virtual' starts only at the root of a hierarchy)
- '...' hides '...', which is not virtual: write 'shadow'

## T0028: Bad type declaration

Fields and methods of one type have unique names, `super` is reserved, and a type holding a `@pinned` value is
`@pinned` too.

**Fix:** rename the duplicate; mark the holder `@pinned`.

Messages:

- '...' holds the @pinned '...' by value, so it stays in place too: mark it '@pinned'
- 'super' names the base class of '...' and cannot be declared as a field
- duplicate field '...' in '...'
- duplicate method '...' in '...' (a name may be declared twice only as a const pair: once 'this &self', once 'this &const self')
- method '...' conflicts with a field of the same name
- duplicate variant '...' in enum '...'

## T0029: Bad interface list

After `Type:` come at most one base class, then interfaces, each once, each implemented fully.

```fool
class C: Shape, Shape {}
```

**Fix:** list each interface once and implement all its methods.

Messages:

- after '...:' come the base class and the interfaces, by name
- '...' has two base classes, '...' and '...': one entry of the list is a class at most, the others are interfaces
- '...' is a ruleset: a type meets it by having what it asks for, so it is not listed; remove it
- '...' is not an interface
- '...' lists the interface '...' twice
- interface '...' takes ... type argument(s), '...' gives ...
- '...' lists the interface '...' but does not declare its function '...'
- ... has ...
- ... takes ... parameter(s)...
- ... has ... type parameter(s)...
- ...: parameter '...' is '...'...'...'
- ... returns '...'...'...'
- ... is less visible than the interface '...' that declares it: write '... ...static fn fn ...'

## T0030: Bad condition on types

A ruleset or interface in a `requires` takes its number of types, and each name is what the condition says.

**Fix:** `requires Hashable<T>` for a ruleset, `requires Implements<T, Shape>` for an interface.

Messages:

- '...' takes ... type(s)
- '...' is a ruleset, not an interface: write '...<...>'
- '...' is not an interface
- '...' is an interface, not a ruleset: write 'Implements<..., ...>'
- '...' is not a ruleset

## T0031: Declaration and definition disagree

A definition in `.fl` (or an `impl`) does not match its `.fo` declaration, or is written in the wrong place.

**Fix:** copy the signature from the declaration.

Messages:

- declaration of '...' ... does not match its earlier declaration ...
- redefinition of '...'
- free function '...' has a 'this' receiver; declare it as 'fn Type::...'
- functions of namespace '...' are written inside its block, not as 'fn ...::...'
- '...' cannot be a member of '...', which ...: members are defined for a class or struct, in the module that declares it (write a function that takes the value)
- method '...' is not declared in class '...'
- blueprint '...' has no function '...'
- blueprint '...' has no parameter '...'

## T0032: `@pinned` passed or returned by value

A `@pinned` type stays where it was built: parameters take it by reference, and only constructors make one.

**Fix:** take `&T` or `&const T`.

Messages:

- '...' is @pinned: a parameter takes it by reference ('&...' or '&const ...'), since passing it by value would move it
- '...' is @pinned: only its constructors build one (in place), so '...' cannot return it by value

## T0033: `@pinned` moved

A `@pinned` value cannot be moved or copied.

**Fix:** use a reference or a pointer.

Messages:

- '...' is @pinned: it stays where it was built, so it cannot be moved or copied in ...; use a reference to it ('&...')

## T0034: Bad `@extern` function

An `@extern` function has no body, and only `@extern` functions have C's `...`.

**Fix:** remove the body, or use a Fool pack (`args: Ts...`).

Messages:

- '@extern' function '...' cannot have a body
- '...' without a type is C's variadic part, only for an '@extern' function: a Fool function takes a type pack ('fn ...<Ts...>(args: Ts...)')

## T0035: Bad function

Parameter names are unique, a forwarding call passes only parameters and constants, and every path returns.

```fool
fn f(x: i32) -> i32 { if (x > 0) { return 1; } }
```

**Fix:** return on every path.

Messages:

- '...' is neither a parameter of '...' nor a 'constx' constant: a forwarding call passes only those and literals
- duplicate parameter name '...'
- function '...' does not return a value on all paths

## T0036: Bad statement

A `return` matches the function's result, a call of an async fn is awaited, and similar rules for statements.

```fool
fn f() { return 1; }
```

**Fix:** follow the message (declare a result, remove the value, add `await`).

Messages:

- a constructor builds its object field by field and returns nothing: remove the value
- void function '...' cannot return a value
- function '...' never returns
- non-void function '...' must return a value of type '...'
- calling the async fn '...' only builds its future, and it is dropped here unused: write 'await ...(...)', or keep the future in a variable
- '@for' goes through a pack parameter ('args: Ts...'), and '...' is not one...: write a 'for' loop for a range or a collection
- the end ... of the range does not fit in '...', the type of the other end
- 'break' outside of a loop
- 'continue' outside of a loop

## T0037: Bad local variable

A local name is new in its scope; `null` needs a declared type; local attributes are `@unsafe_narrowed` only.

```fool
var e = null;
```

**Fix:** `var e: Entity? = null;`.

Messages:

- cannot infer the type of '...' from 'null'; declare it, e.g. 'Entity? ... = null;'
- redefinition of '...' in this scope
- unknown attribute '@...' on a local variable (expected unsafe_narrowed)
- '@unsafe_narrowed' takes no arguments
- '@unsafe_narrowed' applies to optional variables ('...' is not one)

## T0038: Bad range in `for`

A `for` over `a..b` counts integers, with both ends of one type.

```fool
for (i in 0..n as u64) {}
```

**Fix:** make both ends one integer type.

Messages:

- a range in a 'for' loop counts integers, found '...'...; loop over 'c as u32' and turn the number back with 'as'
- the two ends of a range must have the same type, found '...' and '...'; convert one with 'as'

## T0039: Reference loop over a sequence

A sequence gives values, so `for (&x in seq)` has nothing to refer to.

**Fix:** `for (x in seq)`.

Messages:

- cannot loop with '&...const ...' over '...': a sequence gives values ('next()' returns them), not elements to refer to; write 'for (... in ...)' (a walk's values are pointers: 'walk()' gives '*T', 'walkConst()' '*const T')

## T0040: Cannot loop over this collection

A `for` needs `iter()` (or `constIter()` for read-only), and changing elements needs a mutable `iter()`.

**Fix:** loop with `const x`, or over a mutable collection.

Messages:

- cannot loop over '...': it has 'constIter()' but no 'iter()'; a read-only collection names its walk 'iter()' and has its 'next()' give '&const T'
- ...: it is read-only here, and changing its elements needs the mutable 'iter()'...
- ...: its 'iter()' gives read-only elements ('...::next' returns a const reference)...

## T0041: Bad match

Arms name variants of the matched enum (or literals of its type), each case once, covering all cases.

```fool
match m { Mode::Read => {} }
```

**Fix:** add the missing arms, or `_ => { ... }`.

Messages:

- match value has type '...', but its arms name enum '...'
- '...' cannot be named in a pattern with '|': write '_', or give each variant its own arm
- the variants joined with '|' must be of one enum: expected '...', found '...'
- a match pattern is a literal value (a number, character, string or 'true' / 'false'), a name, or 'Enum::Variant'
- '...' is not an enum, so '...::...' cannot be matched
- enum '...' has no variant '...'
- variant '...::...' carries ... value(s), but the pattern binds ...
- '...' is bound twice in this pattern
- this arm can never run: an earlier '_' arm already matches everything
- this pattern names a value, but the other arms name variants of enum '...'
- all arms of a match must name the same enum: expected '...', found '...'
- match is not exhaustive: values are not all listed (add a '_' arm, or a name that takes the rest)
- ...variant '...' is already handled by an earlier arm...this arm can never run: the arms before it already take every value it matches
- this part of the pattern can never match: the patterns before it already take every value it matches
- match is not exhaustive: missing ... (or add a '_' arm)
- the patterns of this match combine in too many ways to check that every value is covered: add a '_' arm ('_ => { @unreachable(); }' when nothing is left)
- the arms of a match give different types: ...

## T0042: `@unreachable` with arguments

`@unreachable()` takes no arguments.

**Fix:** `Panic::abort("message")` to stop with a message.

Messages:

- '@unreachable()' takes no arguments (to stop with a message, call 'Panic::abort("...")')

## T0043: Not provided by any bound

Generic code uses a method, field or function on `T` that none of `T`'s bounds provide.

```fool
fn f<T>(x: T) -> usize { return x.len(); }
```

**Fix:** bound `T` by a ruleset or interface that has it: `requires Sized<T>`.

Messages:

- no bound of '...' provides the method '...': give '...' a bound that has it (an interface, or a ruleset that requires it), such as '...: Shape'
- no bound of '...' provides the field '...': require it in a ruleset ('field ...::...: ...;') and bound '...' by it
- no bound of '...' provides the function '...::...': give '...' a bound that has it (an interface, or a ruleset that requires it)

## T0044: Literal out of range in an argument

A literal does not fit the parameter type it goes to.

**Fix:** pass a value in range, or change the parameter type.

Messages:

- value ...-... does not fit in '...' in ...

## T0045: Not assignable

A value cannot convert to the type it goes to: function types differ, braces do not match an array, or there is
more than one conversion.

**Fix:** convert explicitly, or pass the right type.

Messages:

- '...' is generic, so it has no single address to use as '...'
- cannot use '...' (...an async fn...) as '...' in ...: the parameters and the result must be the same
- an array is filled with values in braces ('{ 1, 2, 3 }'), not named fields, in ...
- '...' holds ... values, and the braces give ... in ... (write all of them, or '...' for zeros)
- '...' converts to '...' through more than one constructor (..., ...) in ...: convert it yourself first
- ... in ...

## T0046: Non-bool condition

The condition of `if`, `while` and `for` must be `bool`.

```fool
if (n) {}
```

**Fix:** `if (n != 0) {}`.

Messages:

- the condition of '...' must be 'bool', found '...'...; compare explicitly, e.g. 'x != 0'

## T0047: Bad operands

The operator does not apply to these types (`null` with a non-optional, `&&` on non-bools, mixed types).

```fool
if (x == null) {}   // x: i32
```

**Fix:** convert one operand; compare optionals with `null`.

Messages:

- operand of '...' cannot be 'null'
- cannot compare '...' with 'null': it is not an optional type, so it is never null
- operator '...' cannot be applied to '...' and '...'...; compare with 'null', or check the value with 'if (x)' and compare the plain value; check the optional with 'if (x)' first...
- operand of '...' must be 'bool', found '...'
- operator '...' cannot be applied to '...' and '...'
- operator '...' cannot be applied to '...' and '...': arithmetic is not defined on characters; cast to an integer first (for example 'c as u32')
- mismatched operand types for '...': '...' and '...'; convert one side with @static_cast
- binary '~' is only for compile-time version requirement checks (for example '@if (@version("kit") ~ "^2.1")')

## T0048: Bad pointer arithmetic

Pointer arithmetic is `p + n` / `p - n` / `p - q` on pointers (not references), not on `*void`.

**Fix:** use a pointer; cast to `*u8` to count bytes.

Messages:

- operator '...' cannot be applied to ...: a reference names one object; use a pointer ('*T') to move through memory
- operator '...' cannot be applied to ...: write the pointer first ('p + n'): pointer arithmetic is 'p + n' and 'p - n' (n an integer, counted in elements) and 'p - q' (two pointers to one type)
- pointer arithmetic on '...': 'void' has no size; cast to '*u8' to count in bytes
- 'p - q' needs two pointers to one type, found ...

## T0049: Bad enum cast

An enum converts only to an integer, only when it has no payloads, and integers convert to it only where every
value names a variant.

**Fix:** use `match`, or `as` to wrap explicitly.

Messages:

- ... cannot produce enum '...' from '...': not every value names a variant
- enum '...' has variants with a payload and cannot be cast to a number; use 'match'
- ... can turn enum '...' only into an integer type, found '...'
- @static_cast of enum '...' to '...' would lose the value ... of variant '...'; use 'as' to wrap explicitly

## T0050: Bad cast

The cast cannot convert between these types (to `!`, to an optional, to `bool`, a constant that does not fit,
across pointer kinds, `as?` / `as!` of something that is not a number, ...). The message names the cast and a way that works.

```fool
var b = 3 as bool;
```

**Fix:** `3 != 0`.

Messages:

- ... can not target the never type '!'
- ... can not produce the optional type '...'; cast to '...T' and let it convert implicitly
- ... can not convert '...'; ...check it first with 'if (x)' so it is a plain value'null' has no representation to cast
- cannot ... '...' to 'bool'; compare explicitly, e.g. 'x != 0'
- constant ... does not fit in '...' (... never truncates constants; use 'as' to wrap explicitly)
- cannot ... a pointer to a reference; dereference it instead
- ... from '...' to '...' would discard 'const'
- cannot ... between unrelated pointer types '...' and '...'; use @reinterpret_cast
- ... does not convert between pointers and integers; use @reinterpret_cast
- cannot ... '...' to '...'
- ... needs a pointer target type (the result is null when the cast fails), found '...'
- ... target must point to a class or struct, found '...'
- ... needs a view of an interface (&Interface / *Interface) as operand, found '...'; use @static_cast for statically known types
- ... would discard 'const'
- ... can not produce a reference; cast to a pointer and dereference it
- ... from a pointer needs a pointer-sized integer (usize or isize); '...' has ... bits but pointers have ... on this target
- ... to a pointer needs a pointer-sized integer (usize or isize); '...' has ... bits but pointers have ... on this target
- ... only converts between pointers and pointer-sized integers ('...' to '...'); use @static_cast for numeric conversions or @bit_cast to reinterpret the bits of a value
- ... can not convert references; use @reinterpret_cast on a pointer
- ... needs types of known size; the size of '...' is not known at compile time
- ... requires types of the same size: '...' is ... byte(s) but '...' is ... byte(s)
- ... converts between number types, not '...' to '...': a reference to a derived class already converts to its base, and a checked cast down to a derived class needs the class tables of 'virtual', which are not there yet
- ... converts between number types (integers and floats), not '...' to '...'...
- the constant ... does not fit in '...', so 'as!' would always stop the program

## T0051: Bad expression

An expression uses a moved value, an undeclared name, a pack as one value, a missing variant, and similar.

```fool
var y = undeclared + 1;
```

**Fix:** follow the message: declare, import or rename.

Messages:

- '...' is a pack of values, not one value: go through it with '@for (x in ...)', count it with '@len(...)' or pass it on with '......'
- use of moved value '...'
- use of undeclared identifier '...'
- only a pack parameter ('args: Ts...') is passed on with '...'
- enum '...' has no variant or function '...'
- '...' has no function or static variable '...'
- unknown name '...' in qualified path
- 'await' is only allowed inside an 'async fn' (from ordinary code, run a future with 'block_on(...)')
- 'await' needs a future (the call of an async fn, or a value with 'fn poll(this &self, cx: &Context) -> Poll<T>'), and '...' is not one
- the prefix 'operator*' of '...' must return a reference (&T) to the current element
- '...' has no prefix 'operator*' (fn operator*(this &self) -> &T), so '*' cannot dereference it
- '!' needs a 'bool', found '...': compare with '== 0'..., or write '~' to flip the bits
- '~' flips the bits of an integer, found '...'...: write '!' for logical not
- an array index is an integer, found '...'
- index ...(128-bit)... is past the end of '...' (indexes go from 0 to ...)
- '@declval<T>()' only stands for a value inside '@type_of(...)', '@ref_type_of(...)' or a ruleset requirement, where nothing is evaluated
- '@unreachable()' gives no value: it is a statement of its own ('@unreachable();') or the whole value of a match arm ('_ => @unreachable()')
- the condition of '?:' is a 'bool' or an optional, found '...'...
- '?:' chooses a value, and its sides give none: write an 'if' statement
- the two sides of '?:' give different types: ...
- '!' takes the value out of an optional, and '...' is not one

## T0052: Bad C variadic argument

The `...` of a C function takes integers, floats, bools and pointers.

**Fix:** pass a pointer (`s.data()`) or a number.

Messages:

- an argument for the '...' of the C function '...' is an integer, a float, a bool or a pointer, not '...'

## T0053: Bad `@len`

`@len` takes a pack parameter or a type pack.

**Fix:** `@len(args)` or `@len(Ts)`.

Messages:

- '@len' takes a pack: a pack parameter ('@len(args)') or a type pack ('@len(Ts)')

## T0054: Bad `@slice`

`@slice<Base>(derived)` takes one object whose type derives from `Base`.

**Fix:** name a base of the object's type.

Messages:

- '@slice' takes one argument: the derived object, e.g. @slice<Animal>(dog)
- '...' does not derive from '...'

## T0055: No such field

The type, or the tuple, has no such field or element.

```fool
p.z
```

**Fix:** use an existing field; tuples use `.0`, `.1`, ...

Messages:

- a tuple has no field '...': its elements are '.0' to '....'
- the tuple '...' has ... elements: '....' is past the last ('....')
- '...' has no field '...'

## T0056: No list constructor

A list of values in braces needs a `~From<InitList<T>>` constructor.

**Fix:** add one, or build the value another way.

Messages:

- '...' cannot be built from a list of values: it has no constructor '~From<InitList<T>>(this &out self, items: InitList<T>)'; ...name the fields: '... { .field = value }'use one of its constructors (...)

## T0057: Bad struct literal

Braces build a type only when its fields are visible, all given, and it has no constructors or destructor of
its own (unless `@implicit ctor ~fields;`).

```fool
var s = String { };
```

**Fix:** call a constructor: `String::create()`.

Messages:

- '...' cannot be built from values in braces: it has constructors (...) and no list constructor '~From<InitList<T>>'
- '...' is built by its constructors (...), not by braces; '@implicit ctor ~fields;' in '...' lets braces fill its fields
- '...' has a destructor, so it can only be built by its own code: braces are not allowed here
- values in braces fill every field of '...' in order, and this code cannot see ...: name the fields ('{ .field = value }') or give '...' a constructor
- '...' has ... field...s, but the braces hold ... values
- missing value for field '...' of '...' (values fill the fields in order)
- '...' has no field '...'
- field '...' is initialized more than once
- missing initializer for field '...' of '...'

## T0058: Assignment through a read-only view

The place is reached through a `&const`/`*const`, an immutable binding, or a call that returns a const view.

```fool
const v = Vec<i32>::create(); v[0] = 1;
```

**Fix:** declare the binding `var`, or get a mutable reference.

Messages:

- cannot assign through '...': its '...operator[][]*' gives a read-only reference ('&const')
- cannot assign through a const reference or pointer returned by a call
- cannot assign through '...': it is a const reference or pointer
- cannot assign through '...': it is an immutable binding... (constx) (declared with 'const')

## T0059: Bad assignment target

The left side of `=` is a constant, an immutable binding, a non-variable, or undeclared.

```fool
const x = 1; x = 2;
```

**Fix:** declare `var x = 1;`.

Messages:

- cannot assign to constant '...'
- cannot assign twice to immutable binding '...' (declared with 'const')
- cannot assign to ...constantimmutable binding '...'
- cannot assign to '...': it is not a variable
- '...' is not declared; declare it with `var ... = ...;`
- left-hand side of assignment is not assignable

## T0060: Pattern type from a non-literal

A checked pattern type is built from a string literal; text known only at run time uses `::runtime(text)`.

**Fix:** `Regex::runtime(text)`.

Messages:

- a '...' is made from a string literal, which is checked while compiling; write '...::runtime(text)' for a pattern built at run time ('...' in ...)

## T0061: Bad format pattern

A format string's placeholders do not match its values, or a placeholder's options do not suit the value.

```fool
print("{} {}", 1);
```

**Fix:** give one value per `{}`.

Messages:

- format pattern: ...
- format pattern: '{...}' of value ... ('...'): ...

## T0062: Format pattern error

A format pattern is malformed or has the wrong number of values (as reported by the pattern checker).

**Fix:** write each placeholder as `{}` or `{:spec}`, `{{`/`}}` for braces.

Messages:

- the pattern has ... placeholder placeholders but ... value is values are given

## T0063: Bad arguments

The call has too many arguments, labels that match no parameter, positional after named, or labels on a pack.

```fool
f(x = 1, 2);
```

**Fix:** positional arguments first, labels that name parameters.

Messages:

- a call that passes a pack on ('args...') takes its arguments by position, without labels
- positional argument cannot follow a named argument in call to '...'
- too many arguments in call to '...': expected at most ...
- '...' has no parameter named '...'
- the pack parameter '...' takes its values by position, without a label
- multiple values for parameter '...' in call to '...'
- '...' is given ... values for its pack; a pack holds at most ...
- missing argument for parameter '...' in call to '...'

## T0064: Mutating call through a read-only view

A `this &self` method is called through a `&const`/`*const`, or on a field of an immutable binding.

**Fix:** use a mutable reference, or a `var`.

Messages:

- cannot call '...' (takes 'this &self') on a field reached through a read-only reference or pointer ('&const' / '*const')
- cannot call '...' (takes 'this &self') through a read-only reference or pointer ('&const' / '*const')
- cannot call '...' (takes 'this &self') on a field of immutable '...'

## T0065: Cannot step this value

`++`/`--` step integers, floats and classes with `operator++`/`operator--`.

**Fix:** add the operator, or use `x = x + 1`.

Messages:

- '...' has no 'operator...' (fn operator...(this &self)), so '...' cannot step it
- '...' steps an integer, a float or a class with 'operator...', not '...'

## T0066: Member through a pointer

A pointer reaches members through `(*p).name`.

```fool
p.x
```

**Fix:** `(*p).x`.

Messages:

- a pointer reaches its members through '(*pointer)....', not '....'

## T0067: Sink grows the source

A sink (`appendTo`, `refill`) would grow the container the chain is still reading: its elements could move.

```fool
v.view().appendTo(&v);
```

**Fix:** collect into a new container first, then append it.

Messages:

- '...' would grow '...' while the chain still walks it: growing moves its elements, so the walk would read freed memory. Collect into another container, or change the elements in place with '....walk().forEach(...)' (or '....retain(...)' to remove some)

## T0068: Bad call

The callee cannot be called with these arguments, is ambiguous between imports, a literal prefix/suffix is
missing, a range is used as a value without `@std:range`, and other call rules. The message says which.

**Fix:** follow the message.

Messages:

- no literal prefix '...': declare 'pre literal fn ...(text: StringView) -> T', or import the module that does
- ...the literal suffix '...' has only ...an integera float form ('post literal fn ...(n: ...i64f64)'): write the number ...without a fractionwith a fraction ('3.0...')
- no literal suffix '...': declare 'post literal fn ...(n: ...f64i64) -> T', or import the module that does (time units are in '@std:time')
- '...' is imported from more than one module (...), so this call could mean either: take the names you use from one of them ('#import {...} from ...;'), or rename one ('#import {...} as {other} from ...;')
- ...a range written as a value is a view of @std:range ('a..b' is 'range(a, b)', 'a..=b' is 'rangeInclusive(a, b)'): add '#import @std:range;' (a 'for (i in a..b)' loop needs no import)
- call to undeclared function '...'
- '...' is not generic: remove the type arguments
- '...' takes ... type argument(s), the call gives ...
- a destructor is not called: '...' values are dropped when they go out of scope
- type arguments follow the function's name: '...<...>(...)'
- 'walk()' gives pointers that change the elements, and this array is read-only here: write 'walkConst()'
- '...' has no method '...'
- a destructor is not called: '...' is dropped when it goes out of scope
- '...' is a constructor: write '...::...(...)' to build a new object
- '...' has no 'this' receiver and cannot be called on an instance
- cannot call '...' (takes 'this &self') on immutable '...'
- cannot call consuming method '...' on borrowed '...'
- a destructor is not called: the value is dropped when it goes out of scope
- cannot tell the type argument '...' of '...': give the variable a type ('var x: Vec<i32> = ...') or write '...<...>()'
- cannot tell the type argument '...' of '...': give the variable a type ('var x: Vec<i32> = ...') or write 'x....<...>()'

## T0069: Bad structured binding

`var (...)` takes tuples apart, `var { ... }` structs and classes; counts and names must match, and types with
destructors cannot be taken apart.

**Fix:** match the shape, or end with `..` to skip the rest.

Messages:

- 'var (...)' takes a tuple apart, and '...' is not a tuple...: take a struct apart by field name ('var { a, b } = value;')
- the binding names ... element...s, but '...' has ... (write '_' for one you do not need)
- 'var { ... }' takes a struct or class apart by field name, and '...' is not one...: take a tuple apart by position ('var (a, b) = value;')
- '...' has a destructor, so it cannot be taken apart: its fields are released together
- '...' also has ...: name ...itthem, or end the binding with '..' to leave the rest

## T0070: Not sendable to another task

A spawned job captures or receives a value that cannot cross tasks.

**Fix:** move an owned value in, or share it through a sendable type.

Messages:

- ...its local ...

## T0071: Spawned task borrows from its caller

A spawned job would hold a reference into code that may end before it.

**Fix:** move the data into the job, or use an awaited `scope(...)`. (`--check-level spawn-borrow=warn` lowers it.)

Messages:

- a 'scope(...)' must be awaited where it is written ('await scope(...)'): its children may borrow from this function, so the scope cannot be kept or passed on
- the job's lambda captures '...'...
- pass a named function or a lambda written here (a function value may carry captures)...
- the job's input holds a view: ...
- the task '...' would borrow from its caller: its receiver 'self' is a reference...
- the task '...' would borrow from its caller: ...
- the spawned future borrows from its caller: ...

## T0072: Not captured

A lambda uses a local or global name it does not capture.

**Fix:** add it to `capture=[...]`.

Messages:

- '...' belongs to the enclosing code and is not captured by this lambda: add it to the capture list, e.g. capture=[...]
- global variable '...' is not captured by this lambda: add it to the capture list, e.g. capture=[...]

## T0073: Bad lambda

A lambda captures each name once, from variables that exist, has unique parameters and returns on every path. A lambda that
captures refers to the captured variables by address, so it cannot outlive them: it cannot be returned, stored through a
reference, or given to a variable that lives longer (the check `lambda-escape`).

**Fix:** follow the message; for an escaping lambda, pass the values as parameters instead of capturing them.

Messages:

- '...' is captured more than once
- use of moved value '...'
- cannot capture '...': there is no variable of that name here
- duplicate parameter name '...'
- lambda does not return a value on all paths
- cannot infer the type of lambda parameter '...': write it, e.g. '(...: i32)'
- '(*...)' reads the value a reference points to, but this parameter is '...': write '(...)'
- cannot return a value that holds a lambda capturing '...': the lambda refers to '...' by address, and '...' ends with the function (pass it as a parameter, or capture nothing)
- '...' lives longer than '...', which this lambda captures by address: after '...' ends, '...' would refer to it (declare '...' in the same block, or capture nothing)
- a lambda capturing '...' cannot be stored in a field or element that may outlive '...' (the lambda refers to it by address): store a local value in the same block, or capture nothing

## T0074: Bad call of a function value

A function value takes positional arguments, as many as its type says.

**Fix:** `f(1, 2)` without labels.

Messages:

- argument '...' cannot be named: the parameter names of a function value are not part of its type '...'
- ... of type '...' takes ... argument(s) but ... were given

## T0075: May be null

An optional is used as a value before it is checked.

```fool
var n = maybe.len();
```

**Fix:** `if (maybe) { ... }`.

Messages:

- '...' may be null: check it first with 'if (...)'...
- a value of type '...' may be null: store it in a variable and check it first with 'if (...)'

## T0076: Not serializable

A field or variant of a `$serialize` type has a type that cannot be serialized.

**Fix:** make the field's type serializable, or leave it out.

Messages:

- field '...' of $serialize ...structclass '...' cannot be serialized: ...
- variant '...' of $serialize enum '...' cannot be serialized: ...

## T0077: Bad `serialize` call

`serialize` takes one unnamed value of a serializable type.

**Fix:** `serialize(value)`.

Messages:

- 'serialize' takes exactly one value, but ... were given
- the argument of 'serialize' cannot be named
- cannot serialize a value of type '...': ...

## T0078: Bad reflection

Reflection intrinsics take one type or variable, of a class or struct.

**Fix:** `&field_count(Point)`, `&type_name(p)`.

Messages:

- ... takes exactly one argument: a type or a value
- ...: '...' is neither a type nor a variable
- ... needs a class or struct, not ...the enum ''...'

## T0079: Bad contract

A `@pre` or `@post` condition is not a `bool`, or `@post` is written where there is no result to check (a constructor, a destructor, an `async fn`).

```fool
fn f(n: i32) -> i32 @pre(n) { return n; }
```

**Fix:** `@pre(n > 0)`; check a constructor's object where it is used.

Messages:

- the condition of '...' is a 'bool', found '...'
- '@post' is not available on ... yet: check the value where it is used, or in a function it calls

## T0080: Overload of a '@sole' name

A name marked `@sole`, or any name in a `@sole` class, struct or namespace, has one parameter list: a second declaration with other parameters is refused, and so is a derived class's method that adds a parameter list to a `@sole` method or to a method of a `@sole` class. A const pair (`this &self` / `this &const self`) and an `override` of a virtual method are still allowed.

```fool
@sole fn parse(text: StringView) -> Config!;
fn parse(bytes: Span<u8>) -> Config!;
```

**Fix:** give the second function a name of its own (`parseBytes`), or drop `@sole` if the name may be overloaded.

Messages:

- ... is '@sole', so '...' has one parameter list, ...: this declaration adds ... (give it a name of its own)
- '...' is '@sole', so '...' cannot add a parameter list to '...' (give the method a name of its own)

## T0081: No overload fits the call

The name has several parameter lists and the call fits none of them, or fits two or more equally well. Each argument fits an overload exactly (the same type, `7` to `i32`, `1.5` to `f64`), by fitting (a literal to another type that holds it, a wider number, `T` to `T?`) or by one conversion; the overload at least as good for every argument and better for one is chosen, and a non-generic beats a generic that fits as well.

```fool
fn f(x: u8) -> i32;
fn f(x: i64) -> i32;
const a = f(7);
```

**Fix:** give the argument the type of the overload you mean: `f(7 as u8)`, or pass a typed value.

Messages:

- no overload of '...' takes ...): it is declared for ...
- the call of '...' fits more than one overload as well: ...; give an argument its type ('7 as u8') to choose one

## T0082: Bad pack index

`args[i]` and `Ts[i]` pick one value or one type of a pack, so the index is a constant that is not negative, and only a pack parameter or a type pack of the function is indexed this way. Whether the pack holds that many values is known per instance (L0101).

```fool
fn first<Ts...>(args: Ts...) -> Ts[0] { return args[0]; }
fn bad<Ts...>(i: usize, args: Ts...) -> i32 { const x = args[i]; return 0; }   // i is not a constant
```

**Fix:** write a constant index (`args[0]`, `args[N - 1]` with a `constx N`), or go through every value with `@for (x in args)`.

Messages:

- the index of a pack element is a constant ('...[0]'): each element has a type of its own, so it is chosen when the program is compiled
- the index of a pack element is a constant integer ('...[0]')
- the index ... of '...' is negative: the first element is '...[0]'
- only a type pack of the function ('Ts...') is indexed, and '...' is not one: an array type is written '[...; N]'

## L0001: Cannot compile the modules

clang could not be started or failed on a module.

**Fix:** install clang, or point to it with `--clang <path>` or `FOOL_CLANG`.

Messages:

- cannot build: ...; is clang installed? use --clang <path> or FOOL_CLANG

## L0002: Cannot build the program

The program has no `fn main()`, more than one, or its `main` cannot be compiled yet (the reason follows).

**Fix:** one `fn main()` (no parameters, returning nothing or `i32`); fix the reason given.

Messages:

- cannot build: ...
- cannot build: 'fn main()' cannot be compiled to LLVM yet: ...
- cannot build: the program has no 'fn main()' (it takes no parameters and returns nothing or i32)
- cannot build: ... modules of the program define 'fn main()'

## L0003: Cannot link or write the output

An output file cannot be written, or the linker cannot run with these options (`--lto` needs lld).

**Fix:** check the output folder; install lld or drop `--lto`.

Messages:

- cannot build: cannot write '...'
- cannot build: --lto links with lld, so it cannot be combined with the system linker (--system-linker or linker = "system")
- cannot build: --lto needs the lld linker (lld-link for Windows, ld.lld for Linux, ld64.lld for macOS) beside clang or on the PATH
- cannot build: ...; is clang installed? use --clang <path> or FOOL_CLANG
- cannot build: '...' failed (status ...); is clang installed? use --clang <path> or FOOL_CLANG

## L0004: Internal error: invalid MIR

The compiler built invalid intermediate code. This is a bug in foolc.

**Fix:** please report it with the smallest program that shows it.

Messages:

- internal error: invalid MIR: ...

## L0005: Internal error: invalid MIR before LLVM

As L0004, found just before LLVM code is emitted. A bug in foolc.

**Fix:** please report it.

Messages:

- internal error: invalid MIR: ...

## L0006: Name exported by two modules

Two modules of a package export one name, so an importer could not tell which one it means.

**Fix:** rename one, or stop exporting it.

Messages:

- '...' is exported by two modules ...: '...' and '...'; an importer would not know which one it names, so rename one or give a module its own '#prefix'

## L0007: Droppable value where it cannot be dropped yet

A local holds a value with a destructor inside a type that cannot drop it yet (an optional or an array of it).

**Fix:** hold it directly, or in a `Vec`.

Messages:

- '...' of type '...' holds a value with a destructor where it cannot be dropped yet (an optional or an enum payload)

## L0008: Use after move

A value is used after it was moved, may have been moved on some path, is used before it is set, or is moved
where the expression may not run.

```fool
var b = a; print(a);
```

**Fix:** copy it (`a.clone()`), or stop using it after the move.

Messages:

- cannot move the captured variable '...' out of the closure: it is borrowed from the enclosing function
- use of moved value '...'
- use of '...', which may have been moved
- '...' is used before it is initialized
- cannot move '...' where the expression may not run ('&&', '||' and match arm values): use an if statement

## L0009: Bad move

A value with a destructor is moved from a place that keeps owning it: a field, an element, a reference, a global.

**Fix:** borrow it with `&`, or take it out with a method (`take`, `remove`).

Messages:

- the '...' that '...(...)' returns needs dropping, but has no name here: write 'const x = ...(...);' first and use 'x'
- this '...' needs dropping, but has no name here: store it first ('const x = ...;') and use 'x'
- a global that needs dropping cannot be moved out
- cannot move '...' out of its object: ... (borrow it with '&')
- cannot move an element out of '[]': ... (borrow it with '&')
- cannot move a value out of a reference or pointer: it has one owner (borrow it with '&')
- assigning a value that needs dropping must be a statement of its own
- a match that is a value cannot take apart an enum that owns a value needing a drop yet: use a match statement
- '@drop_in_place' is a statement of its own

## L0010: Discarded droppable value

A value with a destructor is discarded where it cannot be dropped yet.

**Fix:** store it in a variable.

Messages:

- '@drop_in_place' of a type that holds a value with a destructor where it cannot be dropped yet
- the discarded value of type '...' holds a value with a destructor where it cannot be dropped yet

## L0011: Assignment to a place that cannot drop

The place's old value has a destructor that cannot run here yet.

**Fix:** assign to a variable of the type directly.

Messages:

- assignment to a place of type '...', which holds a value with a destructor where it cannot be dropped yet

## L0012: Move in a loop header

A loop condition or step would move a droppable value on every iteration.

**Fix:** move it in the body, once.

Messages:

- a loop condition cannot move a value that needs dropping: it would be moved again on every iteration
- a loop step cannot move a value that needs dropping

## L0013: Missing destructor

A destructor is called that has no definition, or a generic type's destructor does not match its parameters.

**Fix:** define `dtor(this &self)` in the type's `.fl`.

Messages:

- '...' has no destructor
- the destructor of '...' has no definition
- destructor of a generic type whose owner arguments are not plain type parameters
- owner arguments of the destructor do not match the type's parameters

## L0014: Cannot compile this expression yet

The expression is valid but foolc cannot generate code for it yet (enum casts with payloads, wide literals in
narrow types, `null` without a type, ...).

**Fix:** write it another way, as the message suggests.

Messages:

- missing expression
- integer literal ... does not fit in '...' (only 'i128' and 'u128' hold values above 2^64 - 1)
- 'null' needs an optional type from its context
- a cast of an enum with payloads
- a cast of an enum to a non-integer type
- '@declval<T>()' outside '@type_of(...)' (it is never evaluated)
- '@slice' takes one argument
- '@slice<...>' would copy a value that has a destructor: one owner drops it. Borrow the base instead ('&...' accepts a derived object)
- '...' does not derive from '...'
- '@len' takes a pack
- reflection (not evaluated yet)
- qualified paths other than enum variants and namespace constants (not lowerable yet)
- unsupported expression

## L0015: Wrong number of arguments to a pointer intrinsic

`@ptr_read`, `@ptr_write` and the other pointer intrinsics take the arguments the message gives.

**Fix:** pass that many.

Messages:

- '@...' takes ... argument(s)

## L0016: Cannot compile this call yet

The call is valid but cannot be lowered: a missing receiver, a generic without its definition, a write through
a read-only view, and similar.

**Fix:** follow the message.

Messages:

- '@...' needs a pointer
- cannot assign through a read-only reference or pointer ('&const' / '*const')
- method call of '...', which has no receiver
- call of method '...' without a receiver
- definition of generic '...' has no definition in the module that declares it
- method of a generic type whose owner arguments are not plain type parameters
- owner arguments of '...' do not match the type's parameters
- the types of '...' come from its arguments: a function with a type pack takes no type arguments
- '...' takes ... type argument(s), the call gives ...
- constant generic arguments (not lowerable yet)
- the pack of '...' would hold ... values, more than ... (does each call add values to the pack it passes on?)
- cannot infer the type argument '...' of '...'
- '...' can only be called when '...': ...
- missing ...initializervalue for field '...'
- '...' has fewer fields than the ... values in braces
- cannot tell the type argument '...' of '...': give the variable a type ('var x: Vec<i32> = ...') or write 'x....<...>()'

## L0017: Global without a type

A global variable needs a declared type to be compiled.

**Fix:** `var COUNT: i32 = 0;`.

Messages:

- global '...' has no declared type

## L0018: Unresolved name

A name could not be bound while generating code. Usually reported earlier as T0051.

**Fix:** declare or import it.

Messages:

- unresolved name '...'

## L0019: Generic or method as a value

A generic function or a method is used as a function value.

**Fix:** wrap it in a lambda: `(x: i32) -> i32 { return twice<i32>(x); }`.

Messages:

- generic function '...' used as a value (a call instantiates it; a value needs one function)
- method '...' used as a value

## L0020: Lambda not supported here

Async lambdas, lambdas in parameter defaults, and lambdas without a body cannot be compiled yet.

**Fix:** use a named function.

Messages:

- a lambda without a body
- async lambdas
- a lambda in a parameter default
- cannot infer the type of lambda parameter '...': write it, e.g. '(...: i32)'
- '(*...)' copies the value, and a '...' has one owner: write '(...)' and use '(*...)' in the body

## L0021: Bad call of a function value

A call of a function value has the wrong number of arguments, a label, or is not bound to a function.

**Fix:** pass positional arguments, as many as the type takes.

Messages:

- call that is not bound to a function (built-ins and calls into unseen modules are not lowerable yet)
- call of a function value with the wrong number of arguments
- a labelled argument in a call of a function value

## L0022: Bad unary operator

`!` needs a `bool`, `~` an integer, and `*` a pointer, a reference or a class whose prefix `operator*` returns a
reference.

**Fix:** use the right operator for the type.

Messages:

- '!' on '...' (it needs a bool; '~' flips the bits of an integer)
- '~' on '...' (it flips the bits of an integer)
- the prefix 'operator*' of a class must return a reference (&T), not '...'
- '...' has no prefix 'operator*' (fn operator*(this &self) -> &T), so '*' cannot dereference it
- cannot dereference a value of type '...'
- unsupported unary operator

## L0023: Bad step

`++`/`--` need an integer, a float or `operator++`, on a place without side effects.

**Fix:** store the place in a variable first.

Messages:

- '...' has no 'operator...', so '...' cannot step it
- '...' steps an integer or a float, not '...'
- '...' on a place that calls a function or has another effect; put the place in a variable first

## L0024: Bad binary operator

Shifts take integers, enums with payloads have no equality, and enum values have no order.

**Fix:** compare with `match`, or convert first.

Messages:

- unsupported binary operator
- a shift of '...' (only integers can be shifted)
- a shift by '...' (the amount must be an integer)
- ordering of enum values (not defined)
- comparing values of enum '...', whose variants carry payloads (equality is not defined for them)

## L0025: Assignment to a non-place

The left side of `=` is not a variable, field, element or dereference.

**Fix:** assign to a place.

Messages:

- assignment to something that is not a place

## L0026: Declaration used as a value

`x = ...` that declares is a statement, not a value.

**Fix:** put it on its own line.

Messages:

- declaration '... = ...' used as a value

## L0027: Bad compound assignment

`+=` and friends need a place without side effects, writable.

**Fix:** `place = place + value`, or store the place in a variable.

Messages:

- compound assignment to a place that calls a function or has another effect; write 'place = place ... value' with the place in a variable
- cannot assign through a read-only reference or pointer ('&const' / '*const')

## L0028: Field not present

The field exists only when its `@if` condition holds, and here it does not.

**Fix:** check the same condition before using it.

Messages:

- field '...' of '...' exists only when '...': ...

## L0029: Member through a pointer

A pointer reaches members through `(*p).name` (see T0066).

**Fix:** `(*p).name`.

Messages:

- a pointer reaches its members through '(*pointer)....', not '....'

## L0030: No such field or element

The tuple has no such element, or the type has no such field.

**Fix:** use an existing one.

Messages:

- the tuple '...' has no element '...'
- '...' has no field '...' (methods are only lowerable when called)

## L0031: Bad index

An index is an integer, in range for an array, on a pointer, reference, array or a type with `operator[]`
returning a reference.

**Fix:** follow the message.

Messages:

- 'operator[]' of '...' must return a reference (&T)
- an index must be an integer
- index ... is past the end of '...' (indexes go from 0 to ...)
- indexing a value of type '...' (only pointers and references can be indexed)

## L0032: Bad pointer arithmetic

Pointer arithmetic needs an integer amount, not two pointers added, and not `*void`.

**Fix:** cast to `*u8` to count bytes.

Messages:

- pointer arithmetic on '...' ('void' has no size)
- 'p + q' of two pointers
- pointer arithmetic by '...' (the amount must be an integer)

## L0033: Arguments do not match parameters

A call has an extra argument, two values for one parameter, or misses one.

**Fix:** pass each parameter once.

Messages:

- call of '...' has an argument that matches no parameter
- call of '...' has two values for parameter '...'
- call of '...' is missing the argument for parameter '...'

## L0034: No such function or method

The type has no function or method of this name, or it needs a receiver.

**Fix:** call it on a value, or use an existing name.

Messages:

- type '...' has no function '...' (required through '...')
- '...' of '...' needs a receiver: call it on a value
- 'poll' of a future takes one argument, the '&Context'
- polling a frame that is computed in the call itself (keep it in a variable first)
- '...' has no method '...'

## L0035: Bad C variadic argument

C's `...` takes integers, floats, bools and pointers (see T0052).

**Fix:** pass a number or a pointer.

Messages:

- an argument of type '...' for C's '...' (integers, floats, bools and pointers only)

## L0036: Bad list of values

The element type of the braces is not known, or the target takes no `InitList<T>`.

**Fix:** write the type before the braces: `Vec<i32> { 1, 2 }`.

Messages:

- the type of the list's values is not known here: write it before the braces, e.g. 'Vec<i32> { 1, 2 }'
- a list of values goes to a constructor that takes an 'InitList<T>', not '...'

## L0037: Ambiguous conversion

More than one constructor converts the value (see T0045).

**Fix:** convert explicitly first.

Messages:

- '...' converts to '...' through more than one constructor (...)

## L0038: Bad array literal

An array literal is values in braces, all of them (or `{}` for zeros).

**Fix:** give every element.

Messages:

- an array is filled with values in braces ('{ 1, 2, 3 }'), not named fields
- '...' holds ... values, and the braces give ... (write all of them, or '...' for zeros)

## L0039: Array method with arguments

`len()`, `data()` and the other array methods take no arguments.

**Fix:** remove the arguments.

Messages:

- '...' of an array takes no arguments

## L0040: Not an array method

The method is not one of the array's, or it needs `@std:core`.

**Fix:** `#import @std:core;` for `view()`, `span()`.

Messages:

- '...' of '...', which is not an array
- '...' of an array makes a '...', which needs '#import @std:core;'
- ...'...' has no '...'

## L0041: Braces cannot build this type

Braces without a type need a target type, and a type with constructors or a destructor is not built by braces.

**Fix:** write the type and use its constructor.

Messages:

- braces without a type take the type of the place they go to, and nothing gives one here: write the type before them, e.g. 'Point { 1, 2 }'
- braces cannot build a '...'
- an 'InitList' is a list of values in braces: '{ a, b }', not named fields
- '...' is built by its constructors, not by braces... (and it has no list constructor '~From<InitList<T>>')
- '...' has a destructor, so braces without its type cannot build it: write '... { ... }' in its own code
- braces without a type fill only public fields, and '...' of '...' is not: write the type before them

## L0042: Async without `@std:async`

`Poll` and `Context` come from `@std:async`.

**Fix:** `#import @std:async;`.

Messages:

- async code needs '#import @std:async;' (or '#import @std:async:future;'): 'Poll' and 'Context' come from there

## L0043: Bad `await`

`await` works inside an async fn, on a value with `poll(&Context) -> Poll<T>`.

**Fix:** mark the function `async`, or await a future.

Messages:

- 'await' outside an async fn
- 'await' of '...', which has no 'poll' method
- the 'poll' of '...' has no definition
- the 'poll' of '...' must return 'Poll<T>'

## L0044: Cannot convert

A value cannot convert to the type it goes to (see T0045).

**Fix:** convert explicitly.

Messages:

- cannot convert '...' to '...': the parameters or the result differ
- cannot convert '...' to '...'

## L0045: No common type

The two operands (or `if` branches) have no common type.

**Fix:** convert one with `as`.

Messages:

- operands of type '...' and '...' have no common type

## L0046: Internal: generic without arguments

A generic body was reached without type arguments. A bug in foolc.

**Fix:** please report it.

Messages:

- generic function lowered without type arguments
- method of a generic type lowered without type arguments
- method without an owner type
- constructor without an owner type

## L0047: Bad type arguments

A generic type takes a given number of type arguments; constant arguments are not supported yet.

**Fix:** pass the number the type declares.

Messages:

- generic type '...' takes ... to ... type argument(s)
- constant generic arguments of '...' (not lowerable yet)

## L0048: Type argument fails a requirement

A type argument does not meet a ruleset or implement an interface the generic requires, or is `@pinned`.

```fool
Set<Point>   // Point has no hash()
```

**Fix:** give the type what the requirement asks for.

Messages:

- '...' is @pinned, so it cannot be a type argument of ...: generic code may move its values; use a pointer to it
- type '...' does not meet ruleset '...', which ... of ... requires: ...
- type '...' does not meet ruleset '...', which ... of ... requires
- type '...' does not implement interface '...', which ... of ... requires...

## L0049: Bad named condition

An interface condition needs its type, and only rulesets are used as conditions by name.

**Fix:** `Implements<T, Shape>`.

Messages:

- interface '...' needs the type that implements it
- '...' is not a ruleset

## L0050: Pack condition on a non-pack

`Cond<Ts...>` applies to a type pack.

**Fix:** name a type pack.

Messages:

- '......' is not about a type pack

## L0051: Bad condition

A condition takes types, is a known constant, and uses `Implements` for interfaces.

**Fix:** follow the message.

Messages:

- a condition on types takes types, not named constants
- '...' is an interface, not a ruleset: write 'Implements<...T..., ...>'
- 'Implements' takes a type and an interface
- '...' is not an interface
- the condition '...' is not a constant known at compile time ('@size_of' cannot be part of it yet)

## L0052: No members here

Member access on a type that has no members (an enum, a number).

**Fix:** use a class or struct.

Messages:

- member access on a value of type '...'
- '...' is not a class or struct (enum members are not lowerable yet)

## L0053: Bad pack call

A pack passed on (`args...`) is the function's own pack parameter, and the arguments must fit the parameters.

**Fix:** pass each parameter once.

Messages:

- '...' passes on the pack parameter of the function it is written in
- call of '...' has more arguments than it takes (... with the pack written out)
- call of '...' has two values for parameter '...'
- call of '...' is missing the argument for parameter '...'... (the pack passed on holds ... value(s))...

## L0054: Too many instantiations

More than 1024 generic instantiations: usually a generic that instantiates itself with a growing type.

**Fix:** break the recursion.

Messages:

- more than 1024 instantiations (recursive generic instantiation?)

## L0055: Cannot compile this statement yet

A statement that is valid but not lowerable (a `return` in a `!` function, a non-variable local declaration, a
non-constant `@elif`).

**Fix:** follow the message.

Messages:

- 'return' in a function that never returns
- declarations other than variables inside a function
- variable '...' has neither a type nor an initializer
- the condition of '@elif' is not a constant known at compile time
- unsupported statement

## L0056: Type cannot be stored

A variable cannot hold a value of this type (`void`, `!`).

**Fix:** do not store it.

Messages:

- a variable cannot hold a value of type '...'

## L0057: Bad `@for`

`@for` goes through the function's own pack parameter.

**Fix:** `@for (x in args)`.

Messages:

- '@for' goes through the pack parameter of the function it is written in
- '@for' over a pack whose values are not in scope

## L0058: Bad range in `for`

A range in a `for` counts integers (see T0038).

**Fix:** use integer ends.

Messages:

- a range in a 'for' loop counts integers, found '...'

## L0059: Bad variant pattern

A pattern binds as many values as the variant carries.

**Fix:** `Shape::Rect(w, h)`.

Messages:

- variant '...' of '...'
- variant '...::...' carries ... value(s), but the pattern binds ...

## L0060: Bad `try`

`try` unwraps a `T!E` in a statement, in a function returning a `Result`.

**Fix:** return `T!E`, or handle the error with `match`.

Messages:

- 'try' takes the value to unwrap: try f(x)
- 'try' can only be used in a statement that is an expression, a declaration, a return, or the condition of an 'if' or 'while', and not in a 'for' head or a match arm (there it would not run exactly once): write 'var r = try f();' first
- 'try' needs a value of type Result<T, E> (written T!E), found '...'
- 'try' returns the error to the caller, so the function must return a Result<T, E> (written T!E), not '...'

## L0061: Wrong result of a static function

A function the compiler calls for you (`convert`, `create`) returns the wrong type.

**Fix:** return the type the message names.

Messages:

- '...::...' returns '...', not '...'

## L0062: No `Error::convert`

The standard library's `Error` has no `convert`. A broken stdlib.

**Fix:** reinstall the standard library.

Messages:

- the standard library's 'Error' has no 'convert'

## L0063: Error type cannot convert

`try` cannot turn the error type into the function's error type.

**Fix:** return `T!` (any error), or add a conversion.

Messages:

- 'try' cannot turn an error of type '...' into the function's '...': ..., or return 'T!' (any error)

## L0064: Match not supported here

A match on this type, or with guards inside patterns of a droppable enum, cannot be compiled yet.

**Fix:** match the enum first, then check the guard inside the arm.

Messages:

- a guard (`if`) or a pattern inside a pattern on an enum that owns a value needing a drop is not supported yet: the arm would own the payload before the test has decided; test the condition inside the arm instead
- a match on '...' (only enum values, numbers, characters, booleans and strings can be matched)
- variant '...' of '...'
- a match whose arms never give a value, used as a value

## L0065: Match expression not supported here

A `match` with guards or values used as a value works only in a statement, a declaration, a return or a condition.

**Fix:** assign it to a variable first.

Messages:

- a 'match' on values or with guards can only be used in a statement that is an expression, a declaration, a return, or the condition of an 'if' or 'while', and not in a 'for' head or a match arm: write 'var r = match ...;' first
- a match whose arms never give a value, used as a value
- a match on '...' (only non-generic enum values can be matched)

## L0066: Match on a generic enum

Only non-generic enums can be matched yet.

**Fix:** match through a method on the enum.

Messages:

- a match on '...' (only non-generic enum values can be matched)

## L0067: Cannot compile this type

The type has no code form yet (C function pointers with bools, arrays of unknown or zero length, ...).

**Fix:** follow the message.

Messages:

- a C function pointer takes integers, floats and pointers ('...' is not one; for a flag use 'i32' or 'u8')
- a C function pointer returns an integer, a float, a pointer or nothing ('...' is not one)
- the length of the array type '...' is not a known constant
- an array of '...' holds nothing
- empty type path
- type '...' is not generic
- interface type '...' (interface views are not lowerable yet)
- cannot resolve type '...' (generic parameters and types of modules that are not loaded are not lowerable yet)

## L0068: `@type_of` in a free function signature

`@type_of(self...)` needs a method's owner type.

**Fix:** write the type.

Messages:

- '@type_of' in the signature of a method without an owner type

## L0069: Bad `@type_of`

`@type_of` nests too deep (the type depends on itself), or the expression has no type.

**Fix:** write the type.

Messages:

- '@type_of' nested more than ... deep: does the type depend on itself (e.g. 'fn f() -> @type_of(f())')?
- the expression of '@type_of' has no type

## L0070: Bad type function

`@if_type`, `@pointee`, `@result_of` and the others take the types the message gives.

**Fix:** follow the message.

Messages:

- '@if_type' takes a condition and two types
- the condition of '@if_type' must be a constant known at compile time (literals, constants and their operators; '@size_of' is not folded yet)
- '@...' needs a type
- '@pointee<...>': the type is not a pointer or a reference
- '@result_of<..., ...>': the first type is not a function type
- '@result_of': the function takes ... argument(s), ... given
- '@result_of' takes types
- '@result_of': argument ... is '...', the function takes '...'
- unknown type function '@...'

## L0071: Bad generic enum use

A generic enum's arguments cannot be told, or a variant is given the wrong number of payload values.

**Fix:** write the type arguments: `Option<i32>::Some(1)`.

Messages:

- generic enum '...' takes ... type argument(s)
- constant generic arguments of '...' (not lowerable yet)
- cannot tell the type argument '...' of '...': write '...<type>::...' or give the value a type
- variant '...' takes ... payload value(s), not ...
- a labelled payload value of '...' (not lowerable yet)

## L0072: Generic enum without arguments

A generic enum needs its type arguments here.

**Fix:** write them.

Messages:

- generic enum '...' needs ... type argument(s)

## L0073: Internal: lossy module cache

A module's cached interface (`.flbmi`) does not round-trip. A bug in foolc.

**Fix:** please report it; deleting the cache folder works around it.

Messages:

- internal error: the .flbmi round trip of this file is not lossless

## L0074: Bad build script step

A build step's command has an unknown placeholder or unbalanced braces, or steps wait for each other in a cycle.

**Fix:** use `{out}`, `{project}`, `{clang}`, `{os}`, `{arch}`, `{target}`; write `{{`/`}}` for braces.

Messages:

- build steps of ... wait for each other in a cycle
- ...: '{' without a '}' in '...' (write '{{' for a brace)
- ...: unknown placeholder '{...}' (known: {out} {project} {clang} {os} {arch} {target})
- ...: '}' without a '{' in '...' (write '}}' for a brace)
- ...: ...

## L0075: Build step failed

A build step's command exited with an error.

**Fix:** see the step's output above.

## L0076: Bad path

A path in fool.toml is empty, or `~` cannot be expanded.

**Fix:** write a path; set HOME / USERPROFILE.

Messages:

- a path cannot be empty
- cannot expand '~' in '...': no home folder is set (HOME / USERPROFILE)

## L0077: Not a string

The fool.toml field must be a string.

**Fix:** quote the value.

Messages:

- ...'...' must be a string, not ...

## L0078: Not a folder in the project

The fool.toml field names a folder inside the project.

**Fix:** use a relative path inside the project.

Messages:

- ...'...' must be a folder inside the project, not '...'

## L0079: Not a `.fo` file

The fool.toml field names a `.fo` file in the folder.

**Fix:** name an existing `.fo` file.

Messages:

- ...'...' names a '.fo' file in the folder, such as '...', not '...'

## L0080: Not a name

The fool.toml field is a name (letters, digits, `_`, not starting with a digit).

**Fix:** rename it.

Messages:

- ...'...' must be a name (letters, digits and '_', not starting with a digit), not '...'
- 'features....' must be a name (letters, digits, '_' and '-'), not '...'

## L0081: Bad `package.export`

`package.export` lists lib files by path without `.fo`, or folders with `/*`, all existing.

**Fix:** `export = ["solid", "geo/*"]`.

Messages:

- 'package.export' names lib files by path without '.fo' ('solid', 'geo/circle') or a folder's files ('geo/*'), not '...'
- 'package.export' names ...the folder 'the file '....fo', which is not in '.../'

## L0082: Bad `[package]` or `[features]`

`package` is a table, and its `export` an array of paths; each `[features.<name>]` is a table whose `requires`
names features of the same package.

**Fix:** follow the message.

Messages:

- ...'package' must be a table, not ...
- ...'package.export' must be an array of paths, such as ["solid", "geo/*"], not ...
- ...'features' must be a table of features ([features.<name>]), not ...
- feature '...' must be a table, not ...
- feature '...' requires '...', which is not a feature of this package

## L0083: Bad `[packages]`

`packages` is a table; collections are path strings.

**Fix:** follow the message.

Messages:

- ...'packages' must be a table, not ...
- ...a package collection must be a path string, not ...
- ...'packages.collections' must be an array of paths, not ...

## L0084: Bad `[dependencies]`

A dependency is a version string or a table with `path` / `version`; the `features` it turns on are ones the
package declares.

**Fix:** `geo = "1.2"` or `geo = { path = "../geo" }`.

Messages:

- ...'dependencies' must be a table, not ...
- ...'path' must be a string, not ...
- dependency '...' must be a version string or a table, not ...
- dependency '...': ...
- the package '...' has no feature '...' (...)

## L0085: Not an array of strings

The fool.toml field is an array of strings.

**Fix:** `["a", "b"]`.

Messages:

- '.......' must be an array of strings, not ...
- '.......' holds strings only, not ...

## L0086: Not a bool

The fool.toml field is `true` or `false`.

**Fix:** write one.

Messages:

- ...'...' must be true or false, not ...

## L0087: Bad build step order

A step's `after` names a step of this project that runs on the same systems, without cycles.

**Fix:** follow the message.

Messages:

- build step '...' runs after '...', which is not a step of this project (steps: ...)
- build step '...' runs after '...', but '...' runs only on ... and '...' on ... (give '...' an 'os' that '...' also has)
- build steps wait for each other in a cycle (each runs after the next): ...

## L0088: Bad linker

`link.linker` is `"lld"` or `"system"`.

**Fix:** write one.

Messages:

- '...' must be "lld" (the default, used when it is found) or "system" (the platform's linker)

## L0089: Bad `[link]`

`link` is a table.

**Fix:** `[link]`.

Messages:

- ...'link' must be a table, not ...

## L0090: Bad `[checks]`

`checks` is a table of known checks, each `"error"`, `"warn"` or `"off"`.

**Fix:** `spawn_borrow = "warn"`.

Messages:

- ...'checks' must be a table, not ...
- unknown check 'checks....' (the checks are spawn_borrow, sendable, shareable and await_lock)
- 'checks....' must be "error", "warn" or "off"

## L0091: Bad `[build]`

`build` is a table: `jobs` 1 to 1024, `steps` tables with string fields and `env` tables of strings; a step's `feature` is
one that `[features]` declares.

**Fix:** follow the message.

Messages:

- ...'build' must be a table, not ...
- 'build.jobs' must be a whole number from 1 to 1024 (how many steps may run at the same time)
- ...'build.steps' must be a table of steps ([build.steps.<name>]), not ...
- build step '...' must be a table, not ...
- '....env' must be a table of strings, not ...
- environment variable '...' must be a string, not ...
- build step '...' has no 'run' (the program and its arguments, as an array)
- build step '...': unknown system '...' in 'os' (linux, macos, windows or freebsd)
- build step '...' belongs to the feature '...', which [features] does not declare

## L0092: Bad source file

A file has an unknown extension, cannot be opened, or a part of a module has no main `.fo`.

**Fix:** follow the message.

Messages:

- unsupported file extension (expected .fo, .fl or .fex)
- '...' is the part '...' of a module '...', but this folder has no '....fo'
- '...' belongs to the module '...', which has no main file '....fo': every module has one (its declarations, and its bodies too if you like)
- cannot open file
- '#prefix' is written in the module's main '.fo' file ('...'), not in '...'
- ...; write '#params' once, in '...'
- module '...' already has template parameters, written in '...'; only one unit of a module may write them
- module '...' declares a different template parameter list than '...'

## L0093: Unresolved import

The imported module has no file, is a folder, is for other targets, is a part imported from outside its
module, or belongs to a package feature that is off.

```fool
#import geo;   // no geo.fo
```

**Fix:** create or install the module, or import the right path.

Messages:

- unresolved import '...': ...
- unresolved import '...': its files are for other targets ('...' does not match ...)
- unresolved import '...': '...' is a folder, and an import names a file; import one of its modules ('...:name'), or write '....fo' beside the folder to re-export them ('pub #import ...:name;')
- unresolved import '...': no file '....fo', '.fl' or '.fex'
- '...' is the part '...' of module '...': only files of that module may import it; import the module instead
- module '...' imports itself ('...' names only its own files)
- template arguments need an import of another module, but '...' names only files of '...'
- template arguments need an import that names exactly one module, but '...' names ...
- module '...' has no template parameter '...'
- template argument '...' is specified more than once
- '...' of the package '...' belongs to its feature '...', which is off: turn it on in the dependency, '... = { ..., features = ["..."] }'
- '...' of module '...' is a '#str' parameter, which an import cannot set: pass the text at run time (a constructor argument or a 'const'), or set it on the program's entry with 'foolc -D ...=...'

## L0094: Bad part import

A part does not import itself, exists beside its module, and takes no template arguments.

**Fix:** follow the message.

Messages:

- part '...' of module '...' imports itself
- module '...' has no part '...' (no file '........fo' or '........fl' beside this one)
- a part takes the template parameters of its module: remove the template arguments from '#import ...'

## L0095: Circular module dependency

Modules import each other in a cycle.

**Fix:** move the shared declarations into a third module.

Messages:

- circular module dependency: ...

## L0096: Package resolution failed

A dependency could not be found or no version satisfies every requirement.

**Fix:** follow the message: install the package, or relax a version.

## L0097: Package problem

A package's folder name and its version disagree, a `path` dependency leads to a package with another name, fool.lock is out of date with `--locked`, or resolution gave up.

**Fix:** follow the message.

Messages:

- package resolution gave up after ... steps; the conflicts below come from a simpler pass

## L0098: Malformed fool.toml

fool.toml (or its overwrite file) is not valid TOML.

**Fix:** correct the syntax at the line given.

## L0099: One module, two template arguments

A program imports one module with different template arguments in two places.

**Fix:** use one set of arguments everywhere.

Messages:

- module '...' is imported with different template arguments in one program: ... (...) and ... (...); a build compiles one copy of each module, so its imports must agree

## L0100: No overload fits in this instance

A generic body calls an overloaded name (a function, a method or an operator of a type parameter's value) whose choice the checker left to each instance, since the argument's type is a type parameter. In this instance the arguments fit none of the overloads, or two or more equally well; the grades are the checker's (T0081). The same code is given to a function value of an overloaded name with no function type to choose by.

```fool
fn pick(x: u8) -> i32 { return 1; }
fn pick(x: i64) -> i32 { return 2; }
fn use<T>(x: T) -> i32 { return pick(x); }
const n = use(true);   // no 'pick' takes a bool
```

**Fix:** call the generic function with a type an overload takes, convert the argument in the body (`pick(x as i64)`), or give the function value its type (`const g: fn(i32) -> i32 = f;`).

Messages:

- no single overload of '...' takes (...) in this instance: ... (convert the argument with 'as T')
- '...' has several parameter lists: ...

## L0101: Pack index past the end

An instance of a generic function indexes its pack past the values it was given: `args[1]` in an instance with one value, or `args[0]` in one with none.

```fool
fn second<Ts...>(args: Ts...) -> Ts[1] { return args[1]; }
const x = second(7);   // the pack holds one value
```

**Fix:** pass enough values, or guard the use with `@if (@len(args) > 1) { ... }`, which is chosen per instance.

Messages:

- the index of '...[...]' is not a known constant
- '...[...]' is past the end of the pack: in this instance it holds ... value(s)...
- '...' indexes a type pack, and '...' is not the type pack of this function

## L0102: Bad `[profiles]`

Each `[profiles.<name>]` is a table named like a folder, and `inherits` names `debug`, `release` or another profile,
without a cycle.

```fool
[profiles.fast]
inherits = "relase"   # not a profile
```

**Fix:** name an existing profile in `inherits`.

Messages:

- 'profiles' must be a table of profiles ([profiles.<name>]), not ...
- profile '...' must be a table, not ...
- a profile is named with letters, digits, '_' and '-' (it names a folder), not '...'
- profiles inherit from each other in a cycle: ...
- profile '...' inherits '...', which is not a profile (debug, release, or one [profiles] declares)

## L0103: Bad package option

An `[options.<name>]` has a `default` (a bool, an integer or a string) and optional `values` of the same kind; every value
set for it (a dependency's `options`, a profile, `-D pkg/name=value`) has that kind and is allowed, and dependents agree.

```fool
[dependencies]
kit = { path = "../kit", options = { log_level = "2" } }   # log_level takes an integer
```

**Fix:** give a value of the option's kind, among its `values`.

Messages:

- 'options' must be a table of options ([options.<name>]), not ...
- option '...' must be a table with a 'default', not ...
- an option is named like a variable (letters, digits and '_'), not '...'
- option '...' needs a 'default' (a bool, an integer or a string)
- ... must be a bool, an integer or a string, not ...
- ....options must be a table ({ log_level = 2 }), not ...
- the option '...' takes ..., not ...
- the option '...' is one of ..., not ...
- the package '...' has no option '...' (...)
- the option '...' of the package '...' is asked to be ... (...) and ... (...); a build has one copy of each package, so they must agree (or set it once with -D .../...=...)
- ...: the build uses no package '...'
- ...: '...' has no option '...' (...)
- '@option' takes the option's name as a string: @option("log_level")
- the package has no option '...' (options are declared in its fool.toml: [options....] default = ...)

## L0104: Bad `[info]` or dependency info query

`[info]` in `fool.toml` maps identifier-like keys to bool, integer or string values promised to dependents. Queries (`@version`,
`@info`, `@has`, `@feature`, `@option`) read only this package or its direct dependencies, and name only what they declare.

```fool
[info]
wire_format = [1, 2]   # must be a bool, an integer or a string
```

**Fix:** use a bool, integer or string value in `[info]`, and query only direct dependencies and declared keys.

Messages:

- 'info' must be a table of facts ([info]), not ...
- an [info] key is named like a variable (letters, digits and '_'), not '...'
- ... must be a bool, an integer or a string, not ...
- package facts are unavailable (no fool.toml for this file)
- dependency '...' is not part of this build (guard it with @has("..."))
- '...' is not a direct dependency of this package (...)
- this package declares no [package] version in fool.toml
- dependency '...' declares no [package] version in its fool.toml
- this package has no feature '...' (...)
- dependency '...' has no feature '...' (...)
- this package has no [info] key '...' (...)
- dependency '...' has no [info] key '...' (...)
- dependency '...' has no option '...' (...)
- @version(...) takes 0 arguments (this package) or 1 dependency name: @version("kit")
- @has(...) takes one dependency name as a string: @has("kit")
- @feature(...) takes 1 or 2 string arguments: @feature("tls") or @feature("kit", "tls")
- @info(...) takes 1 or 2 string arguments: @info("key") or @info("kit", "async_io")
- @option(...) takes 1 or 2 string arguments: @option("log_level") or @option("kit", "log_level")

## L0105: The package needs a newer foolc

`[package] fool` in `fool.toml` says which foolc versions can build the package, as a version requirement. A project whose
requirement this foolc does not meet stops before anything else is read; a package copy that needs a newer foolc is skipped
while dependencies are resolved, with a warning.

```fool
[package]
fool = ">=0.3"      # this foolc is 0.1.0
```

**Fix:** install a foolc that meets the requirement, or correct the requirement (`>=0.1`).

Messages:

- 'package.fool' is the foolc versions the package needs, such as ">=0.3": ...
- ... needs foolc ... (this is ...); install a newer foolc

## L0106: Bad package metadata

The `[package]` facts for people and registries are checked: `license` is an SPDX expression (`MIT`, `MIT OR Apache-2.0`),
`repository`, `homepage` and `documentation` are web addresses, and `keywords` holds at most five single words.

```fool
[package]
license = "MIT or Apache"   # SPDX operators are AND, OR, WITH in capitals
```

**Fix:** write the license as an SPDX expression, the addresses with `https://`, and at most five short keywords.

Messages:

- 'package.license' must be an SPDX expression such as "MIT" or "MIT OR Apache-2.0", not '...'
- '...' must be a web address (https://...), not '...'
- 'package.keywords' holds at most 5 words, not ...
- the keyword '...' must be one word of at most 20 letters, digits, '-' or '_', starting with a letter

## L0107: An installed package does not match its checksum in fool.lock

`fool.lock` records a `checksum` (SHA-256 of the file paths and contents, line ends read as LF, without `.git` and
`.fool_build`) for every package that is not a `path` dependency. A copy whose files differ from the locked one, because
someone edited it or a different copy carries the same version, stops the build; the message names the changed, added and
removed files when this machine saw the locked copy.

```fool
error[L0107]: package 'shapes' 1.1.0 in 'packages/shapes@1.1.0' does not match its checksum in fool.lock; changed: lib/area.fo
```

**Fix:** undo the change, or accept it with `foolc --update-lock=shapes`.

Messages:

- package '...' ...in '...' does not match its checksum in fool.lock.... Undo the change, or accept it with `foolc --update-lock=...`

## L0108: Bad `[package] retract`

`[package] retract` in `fool.toml` is an array of non-empty version requirement strings (for example `["1.4.0", ">=1.5.0, <1.5.3"]`)
listing releases the package author takes back. The newest version of the package decides which versions are retracted. New
resolutions skip retracted versions; an existing `fool.lock` that pins one keeps working with a warning.

```fool
[package]
retract = ["", "not-a-version"]   # must be non-empty version requirements
```

**Fix:** write an array of valid, non-empty version requirement strings such as `["1.4.0", ">=1.5.0, <1.5.3"]`.

Messages:

- 'package.retract' must be an array of version requirements, such as ["1.4.0", ">=1.5.0, <1.5.3"], not ...
- an entry of 'package.retract' must be a version requirement string, not ...
- an entry of 'package.retract' cannot be empty (write a version or range such as "1.4.0" or ">=1.5.0, <1.5.3")
- invalid requirement '...' in 'package.retract': ...

## L0109: `@noalias` on a type it cannot describe

`@noalias` goes on a pointer or reference parameter, and the count in `@noalias(n)` is an integer of at most 64 bits. The
parser reports the plain cases (P0046); this one is found after a `type` alias is resolved.

```fool
type Number = u64;
fn f(@noalias n: Number) {}   // not a pointer or reference
```

**Fix:** remove `@noalias`, or take the parameter as `*T` / `&T`.
