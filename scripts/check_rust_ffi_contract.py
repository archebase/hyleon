#!/usr/bin/env python3
"""Checks the C ABI contract the Lance extension keeps across the C++/Rust boundary.

`lance_ffi.hpp` is the only declaration of the exported entry points and the crate's
`#[no_mangle] pub extern "C"` functions are their only implementations. C does not mangle names, so a
symbol present on one side only shows up at the downstream link, and a symbol whose signature drifted
links silently and misbehaves at call time: the caller pushes the old argument registers while the
callee reads them with the new signature. A Rust export that lost `extern "C"` keeps its `#[no_mangle]`
name but no longer uses the C calling convention, and a declaration outside every `extern "C"` block
is mangled by the C++ side. This compares the two name sets in both directions, compares the signature
of every entry point both sides agree on parameter by parameter and return type included, requires
every Rust export and every header declaration to sit in the C ABI, and compares the layout of every
cross-boundary struct: field count and order, per-field offset and size, and total size and alignment.

Types are compared as the ABI class they occupy at the boundary, not as text. Every pointer is one
class; integers are compared by width and signedness (`int8_t` with `i8` through `int64_t` with `i64`,
`size_t` with `usize`); floats by width (`float` with `f32`, `double` with `f64`); `bool` with `bool`;
and a `void` return with `()`. Parameter names, the const of a pointee and the identity of a pointee's
struct do not change the ABI, so the signature comparison ignores them. A struct that the boundary
passes by pointer or by value is laid out from its header definition and from the `#[repr(C)]` struct
the Rust export pairs it with at the same parameter position, then compared field by field. Pointers
are 8 bytes and 8-aligned; C integers by bit width, `size_t` 8 bytes, `bool`/`uint8_t`/`u8` 1 byte,
`float`/`f32` 4 bytes, `double`/`f64` 8 bytes, a fixed-underlying-type enum by its underlying type; a
by-value nested header struct is expanded recursively, offsets follow the alignment rules C++ and
`#[repr(C)]` share, and the total size rounds up to the struct alignment.

The same file also requires the release and dev profiles to stay on `panic = "unwind"`. `ffi_guard!`
turns a Rust panic into an error code through `catch_unwind`; under `panic = "abort"` the guard is
unreachable and a panic inside the boundary kills the server process instead of returning an error.

Guarding is also a property of each export body, not only of the profile: every `#[no_mangle]` function
body is read, and its first statement chain has to invoke `ffi_guard!`. Work that starts before the
guard runs outside `catch_unwind`, so a panic there unwinds through the `extern "C"` boundary and Rust
aborts the process before the C++ caller can read an error code.

An export also has to be reachable from inside the crate. The C++ side is the only production caller of
these symbols, so an export that no Rust code calls is never exercised by `cargo test` and its failure
contract (what a null argument returns, whether `lance_last_error_code` is set, which function frees the
returned handle or string) is pinned by nothing. Every `#[no_mangle]` export is therefore required to
appear at least once under `src/storage/lance/rust` outside its own definition: a call written as
`lance_<name>(` whose preceding token is not `fn`. The test crate is what supplies those call sites, so
deleting an export's tests takes the export back out of coverage and fails this check.

Pointer channels are checked the same way. An export writes an out parameter through a `*mut`
parameter, and reads a cross-boundary struct the C side passes through a `*const` parameter. Rust
requires the address of a raw pointer access to satisfy `align_of::<T>()` and the C side is not
obliged to provide it, so a plain `*out = value` or `*options` is an access the contract cannot
promise; a misaligned one is undefined behaviour that `ffi_guard!` does not catch. Every write to a
`*mut` parameter has to go through `std::ptr::write_unaligned` and every read of a `*const` struct
parameter through `std::ptr::read_unaligned`. Building a reference out of a pointer cast to a
cross-boundary struct, `&*(expr as *const T)` or `&mut *(expr as *mut T)`, is the same read without
the `*` syntax and is reported as well. `FFI_ArrowSchema` and `FFI_ArrowArray` count as
cross-boundary structs even though the `arrow` crates define them: the C side owns them and Rust only
borrows them, so an access to either has to satisfy the same alignment requirement. A pointer the C
side hands over inside an argument struct reaches the body through the struct's destructuring
pattern, so those fields count as parameters too. Every function body under
`src/storage/lance/rust` is read with its parameter and destructured field types, and every
pointer access that does not go through those two functions is reported with its file and line.

A whole-struct read is that channel's other half. `ptr::read` copies every byte of `T`, padding
included, and a `#[repr(C)]` struct's padding bytes are uninitialised whenever the C side builds it
field by field instead of value-initialising it; turning them into a `T` is undefined behaviour the
alignment check cannot catch, and two of the cross-boundary structs have padding. Every function body
under `src/storage/lance/rust` that takes a `*const` to a struct defined in the same tree is
therefore reported when it reads its parameter whole through `ptr::read`, and has to read it field by
field through `std::ptr::addr_of!((*ptr).field)` plus `std::ptr::read_unaligned` instead.
`FFI_ArrowSchema` and `FFI_ArrowArray` keep their ownership-transfer rules above.

Taking ownership of an import is the same channel with one more step. `FFI_ArrowArray::from_raw` and
`FFI_ArrowSchema::from_raw` read the caller's struct and overwrite it with the empty value, the way
`std::ptr::replace` does, so both halves need `align_of::<T>()` and neither can be promised. An import
that takes ownership reads through `std::ptr::read_unaligned` and writes the empty value back through
`std::ptr::write_unaligned` itself, keeping the caller's release callback unset; a call to either
`from_raw` is reported.

Return channels are checked too. Some entry points answer with a return value or an out parameter that
can mean either "the call succeeded and produced nothing" or "the call failed": `lance_stream_next`
answers 0 for a batch, 1 for the end of the stream and -1 for a failure, and a transaction entry point
answers a null `out_transaction` both when nothing changed and when the commit could not be built. When
both meanings share one channel the caller cannot tell them apart, so the failure reads as a successful
empty result. Each of those entry points therefore has to complete through `ffi/outcome.rs`, the one
place that maps an outcome to a return value: the entry body, or a helper it calls, has to call one of
`finish`, `finished`, `rejected`, `status_of`, `reset`, `require_out`, `handle_out` or `done`, or a
`to_c_*` wrapper that itself completes through that module. The module's `Done`/`Empty`/`Failed` mapping
is also read back and compared with the `LANCE_STATUS_*` constants the header publishes, so the two
sides cannot drift to different values for the same outcome.

The checks are text only, so this runs in the lint stage with no build tree. Exit status is 0 when the
name sets are equal, every shared signature agrees, every Rust export is `extern "C"`, every exported
body opens with `ffi_guard!`, every export has a call site outside its definition, every `lance_*`
declaration sits in an `extern "C"` block, every cross-boundary struct agrees on layout, every raw
pointer access, every whole-struct read and every `FFI_Arrow*` ownership transfer goes through the
unaligned channel, every three-state entry completes through `ffi/outcome.rs`, that module and the
header publish the same outcome values, and both profiles unwind, 1 otherwise.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

import gate_cli

HEADER = Path("src/storage/lance/include/duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp")
RUST_ROOT = Path("src/storage/lance/rust")
CARGO_MANIFEST = Path("src/storage/lance/Cargo.toml")
PROFILES = ("release", "dev")
EXPECTED_PANIC = "unwind"
C_DATA_INTERFACE_STRUCTS = frozenset({"FFI_ArrowSchema", "FFI_ArrowArray"})

COMMENT = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)
DECLARATION = re.compile(r"\b(lance_[a-z0-9_]+)\b\s*\(")
NO_MANGLE = re.compile(r"#\[no_mangle\]")
EXPORT = re.compile(
    r"#\[no_mangle\]\s*"
    r"((?:(?:pub|unsafe|const|async)\s+|extern\s+\"[A-Za-z]+\"\s+)*)"
    r"fn\s+([A-Za-z_][A-Za-z0-9_]*)"
)
EXTERN_C = re.compile(r'extern\s+"C"')
SECTION = re.compile(r"^\[([^\]]+)\]\s*$")
PANIC = re.compile(r"^\s*panic\s*=\s*\"([^\"]*)\"")
TOKEN = re.compile(r"[A-Za-z_][A-Za-z0-9_]*|\d+|::|->|\.\.\.|[^\sA-Za-z0-9_]")

QUALIFIERS = ("const", "volatile", "struct", "class", "enum", "register", "restrict", "static")
RETURN_STOP = (";", "{", "}", ")", "(")
POINTER_SIZE = 8
POINTER_ALIGN = 8
SCALAR_LAYOUT = {
    "i8": (1, 1),
    "u8": (1, 1),
    "i16": (2, 2),
    "u16": (2, 2),
    "i32": (4, 4),
    "u32": (4, 4),
    "i64": (8, 8),
    "u64": (8, 8),
    "isize": (8, 8),
    "usize": (8, 8),
    "i128": (16, 16),
    "u128": (16, 16),
    "f32": (4, 4),
    "f64": (8, 8),
    "bool": (1, 1),
}
IDENTIFIER = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
FUNCTION = re.compile(r"\bfn\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(")
OUT_WRITE = re.compile(r"(?<![A-Za-z0-9_\)\]])\*\s*([A-Za-z_][A-Za-z0-9_]*)\s*=(?!=)")
POINTER_READ = re.compile(r"(?<![A-Za-z0-9_\)\]])\*\s*([A-Za-z_][A-Za-z0-9_]*)")
REFERENCE_READ = re.compile(
    r"&[ \t]*(?P<reference>mut[ \t]+)?\*[ \t]*\([ \t]*"
    r"([A-Za-z_][A-Za-z0-9_]*)[ \t]+as[ \t]+"
    r"\*[ \t]*(?:const|mut)[ \t]+"
    r"(?P<pointee>(?:[A-Za-z_][A-Za-z0-9_]*[ \t]*::[ \t]*)*[A-Za-z_][A-Za-z0-9_]*)"
    r"[ \t]*\)"
)
FROM_RAW = re.compile(r"\b(FFI_ArrowArray|FFI_ArrowSchema)\s*::\s*from_raw\s*\(")
WHOLE_STRUCT_READ = re.compile(r"(?<![A-Za-z0-9_])ptr\s*::\s*read(?![A-Za-z0-9_])")
STRUCT_DEFINITION = re.compile(r"\bstruct\s+([A-Za-z_][A-Za-z0-9_]*)[^{;]*\{")
DECONSTRUCTION = re.compile(r"\blet\s+([A-Za-z_][A-Za-z0-9_]*)\s*\{", re.DOTALL)

C_INTEGERS = {
    "int8_t": "i8",
    "uint8_t": "u8",
    "int16_t": "i16",
    "uint16_t": "u16",
    "int32_t": "i32",
    "uint32_t": "u32",
    "int64_t": "i64",
    "uint64_t": "u64",
    "size_t": "usize",
    "ssize_t": "isize",
    "intptr_t": "isize",
    "uintptr_t": "usize",
    "ptrdiff_t": "isize",
    "intmax_t": "i64",
    "uintmax_t": "u64",
    "char": "i8",
    "signed char": "i8",
    "unsigned char": "u8",
    "short": "i16",
    "short int": "i16",
    "unsigned short": "u16",
    "unsigned short int": "u16",
    "int": "i32",
    "unsigned": "u32",
    "unsigned int": "u32",
    "long": "i64",
    "long int": "i64",
    "unsigned long": "u64",
    "unsigned long int": "u64",
    "long long": "i64",
    "long long int": "i64",
    "unsigned long long": "u64",
    "unsigned long long int": "u64",
}
C_FLOATS = {"float": "f32", "double": "f64"}
C_BOOLEANS = {"bool": "bool", "_Bool": "bool"}
RUST_INTEGERS = {
    "i8": "i8",
    "u8": "u8",
    "i16": "i16",
    "u16": "u16",
    "i32": "i32",
    "u32": "u32",
    "i64": "i64",
    "u64": "u64",
    "i128": "i128",
    "u128": "u128",
    "isize": "isize",
    "usize": "usize",
}
RUST_FLOATS = {"f32": "f32", "f64": "f64"}


def tokenize(text: str) -> list[str]:
    return TOKEN.findall(text)


def split_parameters(tokens: list[str]) -> list[list[str]]:
    parts: list[list[str]] = []
    current: list[str] = []
    depth = 0
    for token in tokens:
        if token == "," and depth == 0:
            if current:
                parts.append(current)
            current = []
            continue
        if token == "(":
            depth += 1
        elif token == ")":
            depth -= 1
        current.append(token)
    if current:
        parts.append(current)
    return parts


def matching_paren(tokens: list[str], open_index: int) -> int | None:
    depth = 0
    for index in range(open_index, len(tokens)):
        if tokens[index] == "(":
            depth += 1
        elif tokens[index] == ")":
            depth -= 1
            if depth == 0:
                return index
    return None


def brace_span(tokens: list[str], open_index: int) -> int | None:
    depth = 0
    for index in range(open_index, len(tokens)):
        if tokens[index] == "{":
            depth += 1
        elif tokens[index] == "}":
            depth -= 1
            if depth == 0:
                return index
    return None


def split_top_level(tokens: list[str], separator: str) -> list[list[str]]:
    parts: list[list[str]] = []
    current: list[str] = []
    depth = 0
    for token in tokens:
        if token in ("(", "[", "{"):
            depth += 1
        elif token in (")", "]", "}"):
            depth -= 1
        if token == separator and depth == 0:
            if current:
                parts.append(current)
            current = []
            continue
        current.append(token)
    if current:
        parts.append(current)
    return parts


def align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) // alignment * alignment


def extern_c_ranges(tokens: list[str]) -> list[tuple[int, int]]:
    ranges: list[tuple[int, int]] = []
    index = 0
    while index + 4 < len(tokens):
        if (
            tokens[index] == "extern"
            and tokens[index + 1] == '"'
            and tokens[index + 2] == "C"
            and tokens[index + 3] == '"'
            and tokens[index + 4] == "{"
        ):
            close = brace_span(tokens, index + 4)
            if close is None:
                break
            ranges.append((index + 4, close))
            index = close + 1
            continue
        index += 1
    return ranges


def has_repr_c(tokens: list[str], struct_index: int) -> bool:
    cursor = struct_index - 1
    if cursor >= 0 and tokens[cursor] == "pub":
        cursor -= 1
    while cursor >= 0 and tokens[cursor] == "]":
        start = None
        depth = 0
        for index in range(cursor, -1, -1):
            if tokens[index] == "]":
                depth += 1
            elif tokens[index] == "[":
                depth -= 1
                if depth == 0:
                    start = index
                    break
        if start is None:
            return False
        if tokens[start + 1 : cursor] == ["repr", "(", "C", ")"]:
            return True
        cursor = start - 1
        if cursor >= 0 and tokens[cursor] == "#":
            cursor -= 1
    return False


def header_definitions(
    path: Path, failures: list[str]
) -> tuple[dict[str, list[tuple[str, list[str]]]], dict[str, str]]:
    structs: dict[str, list[tuple[str, list[str]]]] = {}
    enums: dict[str, str] = {}
    if not path.is_file():
        return structs, enums
    tokens = tokenize(COMMENT.sub("", gate_cli.read_text(path)))
    index = 0
    while index < len(tokens):
        if tokens[index] == "struct" and index + 2 < len(tokens) and tokens[index + 2] == "{":
            name = tokens[index + 1]
            close = brace_span(tokens, index + 2)
            if close is None:
                failures.append(f"the definition of {name} in {path} cannot be read")
                index += 1
                continue
            fields: list[tuple[str, list[str]]] = []
            for field in split_top_level(tokens[index + 3 : close], ";"):
                if len(field) < 2 or not IDENTIFIER.fullmatch(field[-1]):
                    failures.append(f"a field of {name} in {path} cannot be read")
                    continue
                fields.append((field[-1], field[:-1]))
            structs[name] = fields
            index = close + 1
            continue
        if tokens[index] == "enum":
            cursor = index + 1
            if cursor < len(tokens) and tokens[cursor] == "class":
                cursor += 1
            if cursor + 1 >= len(tokens) or not IDENTIFIER.fullmatch(tokens[cursor]):
                index += 1
                continue
            name = tokens[cursor]
            cursor += 1
            underlying = ""
            if cursor + 1 < len(tokens) and tokens[cursor] == ":":
                underlying = tokens[cursor + 1]
                cursor += 2
            if cursor >= len(tokens) or tokens[cursor] != "{":
                index += 1
                continue
            close = brace_span(tokens, cursor)
            if close is None:
                failures.append(f"the definition of {name} in {path} cannot be read")
                index += 1
                continue
            enums[name] = underlying
            index = close + 1
            continue
        index += 1
    return structs, enums


def rust_definitions(root: Path, failures: list[str]) -> dict[str, list[tuple[str, list[str]]]]:
    structs: dict[str, list[tuple[str, list[str]]]] = {}
    if not root.is_dir():
        return structs
    for source in sorted(root.rglob("*.rs")):
        tokens = tokenize(COMMENT.sub("", gate_cli.read_text(source)))
        index = 0
        while index < len(tokens):
            if tokens[index] != "struct":
                index += 1
                continue
            if (
                index + 2 >= len(tokens)
                or not IDENTIFIER.fullmatch(tokens[index + 1])
                or tokens[index + 2] != "{"
            ):
                index += 1
                continue
            name = tokens[index + 1]
            if not has_repr_c(tokens, index):
                index += 1
                continue
            close = brace_span(tokens, index + 2)
            if close is None:
                failures.append(f"the definition of {name} in {source} cannot be read")
                index += 1
                continue
            fields: list[tuple[str, list[str]]] = []
            for field in split_top_level(tokens[index + 3 : close], ","):
                if field and field[0] == "pub":
                    field = field[1:]
                if ":" not in field:
                    failures.append(f"a field of {name} in {source} cannot be read")
                    continue
                colon = field.index(":")
                if colon == 0 or not IDENTIFIER.fullmatch(field[colon - 1]):
                    failures.append(f"a field of {name} in {source} cannot be read")
                    continue
                fields.append((field[colon - 1], field[colon + 1 :]))
            structs[name] = fields
            index = close + 1
    return structs


def c_abi(tokens: list[str]) -> tuple[str, str]:
    raw = " ".join(tokens)
    if "*" in tokens:
        return "pointer", raw
    words = [token for token in tokens if token not in QUALIFIERS]
    text = " ".join(words)
    if not text:
        return "", raw
    if text in C_INTEGERS:
        return C_INTEGERS[text], raw
    if text in C_FLOATS:
        return C_FLOATS[text], raw
    if text in C_BOOLEANS:
        return C_BOOLEANS[text], raw
    if text == "void":
        return "void", raw
    return text, raw


def rust_abi(tokens: list[str]) -> tuple[str, str]:
    raw = " ".join(tokens)
    if "*" in tokens:
        return "pointer", raw
    text = " ".join(tokens)
    if text == "()" or not text:
        return "void", raw
    if text in RUST_INTEGERS:
        return RUST_INTEGERS[text], raw
    if text in RUST_FLOATS:
        return RUST_FLOATS[text], raw
    if text == "bool":
        return "bool", raw
    return text, raw


class StructSide:
    def __init__(
        self,
        label: str,
        definitions: dict[str, list[tuple[str, list[str]]]],
        integers: dict[str, str],
        floats: dict[str, str],
        booleans: frozenset[str],
        dropped: frozenset[str],
        enums: dict[str, str],
        pointee_dropped: frozenset[str],
        pointee_name_before_pointer: bool,
        failures: list[str],
    ) -> None:
        self.label = label
        self.definitions = definitions
        self.integers = integers
        self.floats = floats
        self.booleans = booleans
        self.dropped = dropped
        self.enums = enums
        self.pointee_dropped = pointee_dropped
        self.pointee_name_before_pointer = pointee_name_before_pointer
        self.failures = failures
        self.cache: dict[str, tuple[list, int, int]] = {}
        self.active: set[str] = set()

    def field_type(self, tokens: list[str]) -> tuple[str, int, int, str | None] | None:
        if "*" in tokens:
            return "pointer", POINTER_SIZE, POINTER_ALIGN, None
        text = " ".join(token for token in tokens if token not in self.dropped)
        if text in self.integers:
            size, alignment = SCALAR_LAYOUT[self.integers[text]]
            return "scalar", size, alignment, None
        if text in self.floats:
            size, alignment = SCALAR_LAYOUT[self.floats[text]]
            return "scalar", size, alignment, None
        if text in self.booleans:
            return "scalar", 1, 1, None
        if text in self.enums:
            underlying = self.enums[text] or "int"
            size, alignment = SCALAR_LAYOUT[self.integers.get(underlying, "i32")]
            return "scalar", size, alignment, None
        if text in self.definitions:
            layout = self.layout(text)
            if layout is None:
                return None
            return "struct", layout[1], layout[2], text
        self.failures.append(
            f"the {self.label} field type '{' '.join(tokens)}' is not a type this check can lay out"
        )
        return None

    def layout(self, name: str) -> tuple[list, int, int] | None:
        if name in self.cache:
            return self.cache[name]
        if name in self.active:
            self.failures.append(f"{name} is nested inside itself by value")
            return None
        self.active.add(name)
        try:
            fields = []
            offset = 0
            alignment = 1
            for field_name, type_tokens in self.definitions[name]:
                field_type = self.field_type(type_tokens)
                if field_type is None:
                    return None
                kind, size, field_alignment, nested = field_type
                offset = align_up(offset, field_alignment)
                fields.append((field_name, offset, size, kind, nested))
                offset += size
                alignment = max(alignment, field_alignment)
            layout = (fields, align_up(offset, alignment), alignment)
            self.cache[name] = layout
            return layout
        finally:
            self.active.discard(name)

    def pointee(self, raw: str) -> str | None:
        tokens = tokenize(raw)
        if tokens.count("*") != 1:
            return None
        star = tokens.index("*")
        names = tokens[:star] if self.pointee_name_before_pointer else tokens[star + 1 :]
        text = " ".join(token for token in names if token not in self.pointee_dropped)
        return text if text in self.definitions else None


class Layouts:
    def __init__(
        self,
        header: dict[str, list[tuple[str, list[str]]]],
        enums: dict[str, str],
        rust: dict[str, list[tuple[str, list[str]]]],
        failures: list[str],
    ) -> None:
        self.header = StructSide(
            label="header",
            definitions=header,
            integers=C_INTEGERS,
            floats=C_FLOATS,
            booleans=frozenset(C_BOOLEANS),
            dropped=frozenset(QUALIFIERS),
            enums=enums,
            pointee_dropped=frozenset(QUALIFIERS),
            pointee_name_before_pointer=True,
            failures=failures,
        )
        self.rust = StructSide(
            label="Rust",
            definitions=rust,
            integers=RUST_INTEGERS,
            floats=RUST_FLOATS,
            booleans=frozenset({"bool"}),
            dropped=frozenset({"pub"}),
            enums={},
            pointee_dropped=frozenset({"mut", "const"}),
            pointee_name_before_pointer=False,
            failures=failures,
        )


def compare_structs(
    header_name: str,
    rust_name: str,
    layouts: Layouts,
    failures: list[str],
    visited: set[tuple[str, str]],
) -> None:
    pair = (header_name, rust_name)
    if pair in visited:
        return
    visited.add(pair)
    declared = layouts.header.layout(header_name)
    exported = layouts.rust.layout(rust_name)
    if declared is None or exported is None:
        return
    declared_fields, declared_size, declared_alignment = declared
    exported_fields, exported_size, exported_alignment = exported
    if declared_size != exported_size:
        failures.append(
            f"layout drift in {header_name} and {rust_name}: the header struct is "
            f"{declared_size} byte(s), the Rust struct is {exported_size}"
        )
    if declared_alignment != exported_alignment:
        failures.append(
            f"layout drift in {header_name} and {rust_name}: alignment "
            f"{declared_alignment} in the header, {exported_alignment} in the Rust struct"
        )
    if len(declared_fields) != len(exported_fields):
        failures.append(
            f"field drift in {header_name} and {rust_name}: the header has "
            f"{len(declared_fields)} field(s), the Rust struct has {len(exported_fields)}"
        )
    for index, (declared_field, exported_field) in enumerate(
        zip(declared_fields, exported_fields), start=1
    ):
        field_name = declared_field[0]
        if declared_field[0] != exported_field[0]:
            failures.append(
                f"field drift in {header_name} field {index}: the header names it "
                f"'{declared_field[0]}', the Rust struct {rust_name} names it "
                f"'{exported_field[0]}'"
            )
        if declared_field[1] != exported_field[1]:
            failures.append(
                f"field drift in {header_name} field {index} ({field_name}): offset "
                f"{declared_field[1]} in the header, {exported_field[1]} in {rust_name}"
            )
        if declared_field[2] != exported_field[2]:
            failures.append(
                f"field drift in {header_name} field {index} ({field_name}): size "
                f"{declared_field[2]} in the header, {exported_field[2]} in {rust_name}"
            )
        if declared_field[3] != exported_field[3]:
            failures.append(
                f"field drift in {header_name} field {index} ({field_name}): a "
                f"{declared_field[3]} in the header, a {exported_field[3]} in {rust_name}"
            )
        if declared_field[3] == "struct" and exported_field[3] == "struct":
            compare_structs(declared_field[4], exported_field[4], layouts, failures, visited)


def struct_pairs(
    declared: dict[str, tuple[list, tuple[str, str]]],
    exported: dict[str, tuple[list, tuple[str, str]]],
    layouts: Layouts,
    failures: list[str],
) -> dict[str, str]:
    pairs: dict[str, str] = {}
    for name in sorted(set(declared) & set(exported)):
        declared_parameters, declared_return = declared[name]
        exported_parameters, exported_return = exported[name]
        positions = [
            (f"parameter {index}", declared_parameter, exported_parameter)
            for index, (declared_parameter, exported_parameter) in enumerate(
                zip(declared_parameters, exported_parameters), start=1
            )
        ]
        positions.append(("the return type", declared_return, exported_return))
        for label, declared_type, exported_type in positions:
            if declared_type[0] != "pointer" or exported_type[0] != "pointer":
                continue
            header_name = layouts.header.pointee(declared_type[1])
            if header_name is None:
                continue
            rust_name = layouts.rust.pointee(exported_type[1])
            if rust_name is None:
                failures.append(
                    f"{name}: {header_name}* at {label} has no paired Rust #[repr(C)] struct"
                )
                continue
            previous = pairs.get(header_name)
            if previous is not None and previous != rust_name:
                failures.append(f"{header_name} is paired with both {previous} and {rust_name}")
                continue
            pairs[header_name] = rust_name
    return pairs


def header_signatures(path: Path, failures: list[str]) -> dict[str, tuple[list, tuple[str, str]]]:
    signatures: dict[str, tuple[list, tuple[str, str]]] = {}
    if not path.is_file():
        failures.append(f"declaration header is missing: {path}")
        return signatures
    text = COMMENT.sub("", gate_cli.read_text(path))
    tokens = tokenize(text)
    names = DECLARATION.findall(text)
    extern_ranges = extern_c_ranges(tokens)
    index = 0
    while index + 1 < len(tokens):
        token = tokens[index]
        if token.startswith("lance_") and tokens[index + 1] == "(":
            close = matching_paren(tokens, index + 1)
            if close is None:
                failures.append(f"{token} is declared with a parameter list this check cannot read")
                index += 1
                continue
            parameters = []
            for part in split_parameters(tokens[index + 2 : close]):
                c_tokens = part
                if (
                    "*" not in c_tokens
                    and len(c_tokens) > 1
                    and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", c_tokens[-1])
                ):
                    c_tokens = c_tokens[:-1]
                parameters.append(c_abi(c_tokens))
            return_tokens: list[str] = []
            cursor = index - 1
            while cursor >= 0 and tokens[cursor] not in RETURN_STOP:
                return_tokens.append(tokens[cursor])
                cursor -= 1
            return_tokens.reverse()
            if not any(start < index < end for start, end in extern_ranges):
                failures.append(f'{token} in {path} is declared outside every extern "C" block')
            if token in signatures:
                failures.append(f"{token} is declared more than once in {path}")
            signatures[token] = (parameters, c_abi(return_tokens))
            index = close + 1
            continue
        index += 1
    for name in sorted(set(names) - set(signatures)):
        failures.append(f"{name} appears in {path} but not in a declaration this check can read")
    if not signatures:
        failures.append(f"no lance_* declaration found in {path}")
    return signatures


def first_statement(tokens: list[str]) -> list[str]:
    depth = 0
    statement: list[str] = []
    for token in tokens:
        if token in ("(", "[", "{"):
            depth += 1
        elif token in (")", "]", "}"):
            depth -= 1
        if token == ";" and depth == 0:
            break
        statement.append(token)
    return statement


def guarded_body(tokens: list[str], open_index: int) -> bool:
    close = brace_span(tokens, open_index)
    if close is None:
        return False
    statement = first_statement(tokens[open_index + 1 : close])
    return any(
        statement[index] == "ffi_guard" and statement[index + 1] == "!"
        for index in range(len(statement) - 1)
    )


def exported_signatures(root: Path, failures: list[str]) -> dict[str, tuple[list, tuple[str, str]]]:
    signatures: dict[str, tuple[list, tuple[str, str]]] = {}
    if not root.is_dir():
        failures.append(f"Rust source directory is missing: {root}")
        return signatures
    names: set[str] = set()
    attributes = 0
    for source in sorted(root.rglob("*.rs")):
        text = COMMENT.sub("", gate_cli.read_text(source))
        attributes += len(NO_MANGLE.findall(text))
        for match in EXPORT.finditer(text):
            if not EXTERN_C.search(match.group(1)):
                failures.append(f'{match.group(2)} in {source} is #[no_mangle] but not extern "C"')
            tokens = tokenize(text[match.start() :])
            if "fn" not in tokens:
                failures.append(f"an export in {source} is not in the shape this check can read")
                continue
            fn_index = tokens.index("fn")
            if fn_index + 2 >= len(tokens) or tokens[fn_index + 2] != "(":
                failures.append(f"an export in {source} is not in the shape this check can read")
                continue
            name = tokens[fn_index + 1]
            close = matching_paren(tokens, fn_index + 2)
            if close is None:
                failures.append(f"the signature of {name} in {source} cannot be read")
                continue
            body = close + 1
            while body < len(tokens) and tokens[body] not in ("{", ";"):
                body += 1
            if body >= len(tokens) or tokens[body] != "{":
                failures.append(f"the body of {name} in {source} cannot be read")
            elif not guarded_body(tokens, body):
                failures.append(
                    f"{source}:{name} is #[no_mangle] but its first statement chain "
                    "does not call ffi_guard!"
                )
            parameters = []
            for part in split_parameters(tokens[fn_index + 3 : close]):
                rust_tokens = part
                if ":" in rust_tokens:
                    rust_tokens = rust_tokens[rust_tokens.index(":") + 1 :]
                parameters.append(rust_abi(rust_tokens))
            if close + 1 < len(tokens) and tokens[close + 1] == "->":
                return_tokens: list[str] = []
                cursor = close + 2
                while cursor < len(tokens) and tokens[cursor] not in ("{", ";"):
                    return_tokens.append(tokens[cursor])
                    cursor += 1
                return_class = rust_abi(return_tokens)
            else:
                return_class = ("void", "()")
            if name in signatures:
                failures.append(f"{name} is exported more than once")
            signatures[name] = (parameters, return_class)
            names.add(name)
    if not names:
        failures.append(f"no #[no_mangle] export found under {root}")
    if len(names) != attributes:
        failures.append(
            f"{attributes} #[no_mangle] attributes but {len(names)} distinct exported names; "
            "an export is not in the shape this check can read"
        )
    return signatures


OUTCOME_COMPLETION = (
    "finish",
    "finished",
    "rejected",
    "status_of",
    "reset",
    "require_out",
    "handle_out",
    "done",
    "to_c_status",
    "rejected_list",
)
OUTCOME_WRAPPERS = (
    "to_c_status",
    "to_c_status_with_out",
    "to_c_status_with_string_out",
    "to_c_status_with_two_string_outs",
    "to_c_handle",
    "to_c_handle_with_string_out",
    "to_c_i64",
    "to_c_owned_string",
    "to_c_pointer_with_len_tracked",
)
OUTCOME_INDIRECTION = 2
OUTCOME_ENTRIES = frozenset(
    {
        "lance_stream_next",
        "lance_merge_begin_with_storage_options",
        "lance_merge_deleted_rowids_count",
        "lance_merge_finish_uncommitted",
        "lance_delete_transaction_with_storage_options",
        "lance_overwrite_update_transaction_with_irs_and_storage_options",
        "lance_writer_finish_uncommitted",
        "lance_dataset_compact_files_with_options",
        "lance_dataset_cleanup_old_versions_with_options",
        "lance_dataset_optimize_index_with_options",
        "lance_dataset_list_fragments",
        "lance_dataset_list_fragment_stats",
        "lance_dataset_list_named_field_stats",
        "lance_dataset_list_scalar_indexed_columns",
        "lance_object_store_read_bytes",
        "lance_object_store_read_range",
        "lance_object_store_exists",
        "lance_object_store_write_if_absent",
        "lance_session_get_stats",
        "lance_namespace_describe_table",
        "lance_namespace_create_empty_table",
        "lance_json_arrow_schema_to_c",
        "lance_schema_to_arrow",
        "lance_batch_to_arrow",
    }
)
OUTCOME_MODULE = "outcome"
OUTCOME_CONSTANT = re.compile(
    r"static\s+constexpr\s+int32_t\s+(LANCE_STATUS_[A-Z_]+)\s*=\s*(-?\d+)\s*;"
)
ERROR_CODE_HEADER_CONSTANT = re.compile(r"LANCE_ERROR_[A-Z0-9_]+")

STATE_HEADER_CONSTANT = re.compile(
    r"static\s+constexpr\s+int32_t\s+(LANCE_[A-Z0-9_]+)\s*=\s*(-?\d+)\s*;"
)
STATE_STATUS_CONSTANTS = ("LANCE_STATUS_DONE", "LANCE_STATUS_EMPTY", "LANCE_STATUS_FAILED")
RUST_ERROR_CODE = r"^\s*([A-Za-z][A-Za-z0-9_]*)\s*=\s*(\d+)\s*,"
STATE_RUST_MODULES = (Path("error.rs"), Path("ffi") / "outcome.rs")
STATE_ERROR_CODE_HEADER = re.compile(
    r"header_integer_constant\(\s*\"(LANCE_ERROR_[A-Z0-9_]+)\"\s*\)"
)
STATE_STATUS_MAGNITUDE_LIMIT = 1000


def contract_state_constants(path: Path, failures: list[str]) -> dict[str, int]:
    if not path.is_file():
        failures.append(f"contract header is missing: {path}")
        return {}
    constants: dict[str, int] = {}
    for name, value in STATE_HEADER_CONSTANT.findall(gate_cli.read_text(path)):
        if name in constants:
            failures.append(f"{HEADER} declares the state constant {name} more than once")
            continue
        constants[name] = int(value)
    for required in STATE_STATUS_CONSTANTS:
        if required not in constants:
            failures.append(f"{HEADER} does not declare the outcome status constant {required}")
    return constants


def normalize_variant_name(name: str) -> str:
    return name.replace("_", "").lower()


def lookup_error_code(values: dict[str, int], head: str) -> tuple[str | None, int | None]:
    wanted = normalize_variant_name(head)
    for name, value in values.items():
        if normalize_variant_name(name) == wanted:
            return name, value
    return None, None


def rust_error_code_values(root: Path, failures: list[str]) -> dict[str, int]:
    source = root / "error.rs"
    if not source.is_file():
        failures.append(f"the error module is missing: {source}")
        return {}
    text = COMMENT.sub("", gate_cli.read_text(source))
    match = re.search(r"pub\s+enum\s+ErrorCode\s*\{(.*?)\n\}", text, re.DOTALL)
    if match is None:
        failures.append(f"{source} does not declare a pub enum ErrorCode this check can read")
        return {}
    variants: dict[str, int] = {}
    holders: dict[int, str] = {}
    for line in match.group(1).splitlines():
        found = re.match(RUST_ERROR_CODE, line)
        if found is None:
            continue
        name, value = found.group(1), int(found.group(2))
        if value in holders:
            failures.append(f"{source} gives {name} and {holders[value]} the same value {value}")
            continue
        variants[name] = value
        holders[value] = name
    if not variants:
        failures.append(f"{source} declares no ErrorCode discriminant this check can read")
    return variants


def rust_registered_header_constants(root: Path) -> dict[str, int]:
    """`ErrorCode` variants the crate pins to a header constant, keyed by that constant.

    The pin is the `header_integer_constant("<name>")` assertion written beside the variant.
    """
    registered: dict[str, int] = {}
    for relative in STATE_RUST_MODULES:
        source = root / relative
        if not source.is_file():
            continue
        text = COMMENT.sub("", gate_cli.read_text(source))
        for name in STATE_ERROR_CODE_HEADER.findall(text):
            registered[name] = registered.get(name, 0) + 1
    return registered


def state_constants_match_rust(constants: dict[str, int], root: Path, failures: list[str]) -> None:
    values = rust_error_code_values(root, failures)
    registered = rust_registered_header_constants(root)
    for name, value in sorted(constants.items()):
        if name in STATE_STATUS_CONSTANTS:
            if abs(value) >= STATE_STATUS_MAGNITUDE_LIMIT:
                failures.append(
                    f"{HEADER} publishes {name} = {value}, which is inside the range the "
                    "negative error codes reserve"
                )
            continue
        if not name.startswith("LANCE_ERROR_"):
            failures.append(
                f"{HEADER} publishes the state constant {name} = {value} outside both the "
                "three-state status set and the LANCE_ERROR_ error-code set, so an entry point "
                "returns a value the contract does not publish"
            )
            continue
        head = name[len("LANCE_ERROR_") :]
        variant, expected = lookup_error_code(values, head)
        if variant is None:
            failures.append(
                f"{HEADER} publishes {name} but no ErrorCode variant in the crate keeps that "
                "value, so the entry point cannot report the error the header names"
            )
            continue
        if expected != value:
            holder = next(
                (other for other, number in values.items() if number == value),
                None,
            )
            detail = (
                f"; ErrorCode::{holder} already holds {value}"
                if holder is not None and holder != variant
                else ""
            )
            failures.append(
                f"{HEADER} publishes {name} = {value} but ErrorCode::{variant} "
                f"holds {expected}; an entry point returning the header value reports a "
                f"different error than its name says{detail}"
            )
            continue
        if registered.get(name, 0) == 0:
            failures.append(
                f"{HEADER} publishes {name} = {value} but no Rust test pins it with "
                f'header_integer_constant("{name}"), so nothing keeps the two sides equal'
            )
        elif registered[name] > 1:
            failures.append(
                f"{HEADER} publishes {name} and the Rust tests pin it "
                f"{registered[name]} times; one pin is enough and a second copy can drift"
            )


def outcome_codes_match_header(path: Path, failures: list[str]) -> dict[str, int]:
    if not path.is_file():
        failures.append(f"contract header is missing: {path}")
        return {}
    declared: dict[str, int] = {}
    for name, value in OUTCOME_CONSTANT.findall(gate_cli.read_text(path)):
        declared[name] = int(value)
    for required in ("LANCE_STATUS_DONE", "LANCE_STATUS_EMPTY", "LANCE_STATUS_FAILED"):
        if required not in declared:
            failures.append(f"{HEADER} does not declare the outcome status constant {required}")
    return declared


def outcome_module_codes(root: Path, failures: list[str]) -> dict[str, str]:
    source = root / "ffi" / "outcome.rs"
    if not source.is_file():
        failures.append(f"the outcome module is missing: {source}")
        return {}
    text = COMMENT.sub("", gate_cli.read_text(source))
    codes: dict[str, str] = {}
    for variant, symbol in re.findall(
        r"Self::(Done|Empty|Failed)\s*=>\s*((?:LANCE_STATUS_)?[A-Z0-9_]+|\d+)", text
    ):
        codes[variant] = symbol
    for variant in ("Done", "Empty", "Failed"):
        if variant not in codes:
            failures.append(f"{source} does not map the {variant} outcome to a return value")
    return codes


def crate_function_bodies(root: Path) -> dict[Path, str]:
    combined: list[str] = []
    for source in sorted(root.rglob("*.rs")):
        combined.append(COMMENT.sub("", gate_cli.read_text(source)))
    whole = "\n".join(combined)
    return {source: whole for source in root.rglob("*.rs")}


def rust_function_body(text: str, name: str) -> str | None:
    pattern = re.compile(r"\bfn\s+" + re.escape(name) + r"\b")
    match = pattern.search(text)
    if match is None:
        return None
    tokens = tokenize(text[match.start() :])
    if "fn" not in tokens:
        return None
    fn_index = tokens.index("fn")
    open_index = fn_index + 2
    if open_index < len(tokens) and tokens[open_index] == "<":
        depth = 0
        while open_index < len(tokens):
            if tokens[open_index] == "<":
                depth += 1
            elif tokens[open_index] == ">":
                depth -= 1
                if depth == 0:
                    open_index += 1
                    break
            open_index += 1
    if open_index >= len(tokens) or tokens[open_index] != "(":
        return None
    close = matching_paren(tokens, open_index)
    if close is None:
        return None
    body = close + 1
    while body < len(tokens) and tokens[body] not in ("{", ";"):
        body += 1
    if body >= len(tokens) or tokens[body] != "{":
        return None
    end = brace_span(tokens, body)
    if end is None:
        return None
    return " ".join(tokens[body + 1 : end])


def entry_completion_callees(tokens: list[str]) -> set[str]:
    return {tokens[index] for index in range(len(tokens) - 1) if tokens[index + 1] == "("}


def completes_through_outcome(body_tokens: list[str], text: str) -> bool:
    callees = entry_completion_callees(body_tokens)
    if callees & set(OUTCOME_COMPLETION):
        return True
    if callees & set(OUTCOME_WRAPPERS):
        return True
    joined = "".join(body_tokens)
    if OUTCOME_MODULE in joined:
        return True
    for callee in sorted(callees):
        body = rust_function_body(text, callee)
        if body is None:
            continue
        if OUTCOME_MODULE in "".join(tokenize(body)):
            return True
    return False


def check_outcome_completion(
    root: Path,
    exported: dict[str, tuple[list, tuple[str, str]]],
    failures: list[str],
) -> int:
    if not root.is_dir() or not exported:
        return 0
    checked = 0
    bodies = crate_function_bodies(root)
    for source in sorted(root.rglob("*.rs")):
        if source.parent.name == "ffi" and source.name in ("outcome.rs", "failure_paths.rs"):
            continue
        text = COMMENT.sub("", gate_cli.read_text(source))
        for match in EXPORT.finditer(text):
            tokens = tokenize(text[match.start() :])
            if "fn" not in tokens:
                continue
            fn_index = tokens.index("fn")
            if fn_index + 2 >= len(tokens) or tokens[fn_index + 2] != "(":
                continue
            name = tokens[fn_index + 1]
            if name not in OUTCOME_ENTRIES:
                continue
            close = matching_paren(tokens, fn_index + 2)
            if close is None:
                continue
            body = close + 1
            while body < len(tokens) and tokens[body] not in ("{", ";"):
                body += 1
            if body >= len(tokens) or tokens[body] != "{":
                continue
            end = brace_span(tokens, body)
            if end is None:
                continue
            body_tokens = tokens[body + 1 : end]
            text = bodies.get(source, text)
            if not completes_through_outcome(body_tokens, text):
                failures.append(
                    f"{source}:{name} returns a value but never completes through "
                    f"{OUTCOME_MODULE}; its success and empty values share a channel"
                )
                continue
            checked += 1
    for name in sorted(OUTCOME_ENTRIES - set(exported)):
        failures.append(f"{name} is listed as a three-state entry but is not an export any more")
    return checked


def panic_profiles(path: Path, failures: list[str]) -> dict[str, str]:
    if not path.is_file():
        failures.append(f"crate manifest is missing: {path}")
        return {}
    found: dict[str, str] = {}
    current = ""
    for line in gate_cli.read_text(path).splitlines():
        header = SECTION.match(line)
        if header:
            current = header.group(1).strip()
            continue
        panic = PANIC.match(line)
        if panic and current.startswith("profile."):
            found[current] = panic.group(1)
    for profile in PROFILES:
        section = f"profile.{profile}"
        value = found.get(section)
        if value is None:
            failures.append(f'{section} does not set panic = "{EXPECTED_PANIC}"')
        elif value != EXPECTED_PANIC:
            failures.append(f'{section} sets panic = "{value}", expected "{EXPECTED_PANIC}"')
    return found


def comment_free(text: str) -> str:
    return COMMENT.sub(lambda match: "\n" * match.group(0).count("\n"), text)


def matching_character(text: str, open_index: int, opening: str, closing: str) -> int | None:
    depth = 0
    for index in range(open_index, len(text)):
        if text[index] == opening:
            depth += 1
        elif text[index] == closing:
            depth -= 1
            if depth == 0:
                return index
    return None


def split_arguments(parameters: str) -> list[str]:
    parts: list[str] = []
    depth = 0
    current: list[str] = []
    for character in parameters:
        if character in "([{<":
            depth += 1
        elif character in ")]}>":
            depth -= 1
        if character == "," and depth == 0:
            parts.append("".join(current))
            current = []
            continue
        current.append(character)
    parts.append("".join(current))
    return [part.strip() for part in parts if part.strip()]


def rust_functions(text: str) -> list[tuple[str, str, str, int]]:
    functions: list[tuple[str, str, str, int]] = []
    for match in FUNCTION.finditer(text):
        open_index = match.end() - 1
        close = matching_character(text, open_index, "(", ")")
        if close is None:
            continue
        cursor = close + 1
        while cursor < len(text) and text[cursor] not in "{;":
            cursor += 1
        if cursor >= len(text) or text[cursor] != "{":
            continue
        body_close = matching_character(text, cursor, "{", "}")
        if body_close is None:
            continue
        functions.append(
            (
                match.group(1),
                text[open_index + 1 : close],
                text[cursor + 1 : body_close],
                cursor + 1,
            )
        )
    return functions


def struct_fields(text: str) -> dict[str, dict[str, list[str]]]:
    fields: dict[str, dict[str, list[str]]] = {}
    for match in STRUCT_DEFINITION.finditer(text):
        open_index = match.end() - 1
        close = matching_character(text, open_index, "{", "}")
        if close is None:
            continue
        body = text[open_index + 1 : close]
        declared: dict[str, list[str]] = {}
        for field in split_arguments(body):
            if ":" not in field:
                continue
            left, _, right = field.partition(":")
            words = left.split()
            if not words:
                continue
            declared[words[-1]] = tokenize(right)
        if declared:
            fields[match.group(1)] = declared
    return fields


def destructured_parameters(
    name: str, body: str, fields: dict[str, dict[str, list[str]]]
) -> list[tuple[str, list[str]]]:
    if name not in fields:
        return []
    declared = fields[name]
    bindings: list[tuple[str, list[str]]] = []
    for match in DECONSTRUCTION.finditer(body):
        if match.group(1) != name:
            continue
        close = matching_character(body, match.end() - 1, "{", "}")
        if close is None:
            continue
        for binding in split_arguments(body[match.end() : close]):
            if binding == "..":
                continue
            left, _, right = binding.partition(":")
            words = left.split()
            if not words:
                continue
            source = words[-1]
            target = right.split()[-1] if right.split() else source
            if source in declared:
                bindings.append((target, declared[source]))
    return bindings


def pointed_struct_name(tokens: list[str]) -> str | None:
    words = tokens[2:]
    names = [token for token in words if IDENTIFIER.fullmatch(token)]
    separators = [token for token in words if not IDENTIFIER.fullmatch(token)]
    if not names or len(names) != len(separators) + 1:
        return None
    if any(separator != "::" for separator in separators):
        return None
    return names[-1]


def pointer_parameters(
    parameters: list[tuple[str, list[str]]], structures: set[str]
) -> tuple[set[str], set[str]]:
    outs: set[str] = set()
    inputs: set[str] = set()
    for name, tokens in parameters:
        if len(tokens) < 2 or tokens[0] != "*":
            continue
        if tokens[1] == "mut":
            outs.add(name)
        elif tokens[1] == "const":
            pointee = pointed_struct_name(tokens)
            if pointee in structures:
                inputs.add(name)
    return outs, inputs


def function_parameters(parameters: str) -> tuple[list[tuple[str, list[str]]], list[str]]:
    parsed: list[tuple[str, list[str]]] = []
    structs: list[str] = []
    for parameter in split_arguments(parameters):
        if ":" not in parameter:
            continue
        binding, _, type_text = parameter.partition(":")
        tokens = tokenize(type_text)
        parsed.append((binding.split()[-1], tokens))
        if len(tokens) == 1 and IDENTIFIER.fullmatch(tokens[0]):
            structs.append(tokens[0])
    return parsed, structs


def read_source(path: Path, relative: str, failures: list[str]) -> str | None:
    try:
        return comment_free(gate_cli.read_text(path))
    except OSError as error:
        failures.append(f"{relative}: cannot be read: {error}")
        return None


def unaligned_pointer_accesses(root: Path, structures: set[str], failures: list[str]) -> int:
    accesses = 0
    for path, relative in gate_cli.source_files(root, RUST_ROOT, frozenset({".rs"})):
        text = read_source(path, relative, failures)
        if text is None:
            continue
        fields = struct_fields(text)
        for name, parameters, body, body_offset in rust_functions(text):
            parsed, argument_structs = function_parameters(parameters)
            for argument_struct in argument_structs:
                parsed += [
                    (binding, tokens)
                    for binding, tokens in destructured_parameters(argument_struct, body, fields)
                ]
            outs, inputs = pointer_parameters(parsed, structures)
            for match in OUT_WRITE.finditer(body):
                if match.group(1) not in outs:
                    continue
                line = text.count("\n", 0, body_offset + match.start()) + 1
                failures.append(
                    f"{relative}:{line}: {name} writes its out parameter "
                    f"'{match.group(1)}' through '*', expected std::ptr::write_unaligned"
                )
            for match in POINTER_READ.finditer(body):
                if match.group(1) not in inputs:
                    continue
                line = text.count("\n", 0, body_offset + match.start()) + 1
                failures.append(
                    f"{relative}:{line}: {name} reads its struct parameter "
                    f"'{match.group(1)}' through '*', expected std::ptr::read_unaligned"
                )
                accesses += 1
            for match in REFERENCE_READ.finditer(body):
                pointee = IDENTIFIER.findall(match.group("pointee"))[-1]
                if pointee not in structures:
                    continue
                line = text.count("\n", 0, body_offset + match.start()) + 1
                form = "&mut *" if match.group("reference") else "&*"
                failures.append(
                    f"{relative}:{line}: {name} builds a reference to {pointee} "
                    f"through '{form}', expected std::ptr::read_unaligned"
                )
                accesses += 1
            for match in FROM_RAW.finditer(body):
                line = text.count("\n", 0, body_offset + match.start()) + 1
                failures.append(
                    f"{relative}:{line}: {name} takes over {match.group(1)} through "
                    "'from_raw', expected std::ptr::read_unaligned plus "
                    "std::ptr::write_unaligned of the empty value"
                )
                accesses += 1
    return accesses


def whole_struct_reads(root: Path, failures: list[str]) -> int:
    sources: list[tuple[str, str]] = []
    structures: set[str] = set()
    for path, relative in gate_cli.source_files(root, RUST_ROOT, frozenset({".rs"})):
        text = read_source(path, relative, failures)
        if text is None:
            continue
        sources.append((relative, text))
        structures.update(struct_fields(text))
    reads = 0
    for relative, text in sources:
        for name, parameters, body, body_offset in rust_functions(text):
            for binding, tokens in function_parameters(parameters)[0]:
                if len(tokens) < 3 or tokens[0] != "*" or tokens[1] != "const":
                    continue
                pointee = pointed_struct_name(tokens)
                if pointee not in structures:
                    continue
                for match in WHOLE_STRUCT_READ.finditer(body):
                    line = text.count("\n", 0, body_offset + match.start()) + 1
                    failures.append(
                        f"{relative}:{line}: {name} reads its struct parameter "
                        f"'{binding}' of type {pointee} whole through 'ptr::read', "
                        "expected a field-wise reader through std::ptr::addr_of! and "
                        "std::ptr::read_unaligned"
                    )
                    reads += 1
    return reads


def called_exports(
    root: Path, exported: dict[str, tuple[list, tuple[str, str]]], failures: list[str]
) -> int:
    if not exported:
        return 0
    if not root.is_dir():
        return 0
    pattern = re.compile(
        r"\b(" + "|".join(re.escape(name) for name in sorted(exported)) + r")\s*\("
    )
    called: set[str] = set()
    for path in sorted(root.rglob("*.rs")):
        text = read_source(path, str(path), failures)
        if text is None:
            continue
        for match in pattern.finditer(text):
            if text[: match.start()].rstrip().endswith("fn"):
                continue
            called.add(match.group(1))
    for name in sorted(set(exported) - called):
        failures.append(
            f"{name} is exported but has no call site under {root}: its failure contract is "
            "not exercised by cargo test"
        )
    return len(called)


def compare_signature(
    name: str,
    declared: tuple[list, tuple[str, str]],
    exported: tuple[list, tuple[str, str]],
    failures: list[str],
) -> None:
    declared_parameters, declared_return = declared
    exported_parameters, exported_return = exported
    if len(declared_parameters) != len(exported_parameters):
        failures.append(
            f"signature drift in {name}: {HEADER} declares "
            f"{len(declared_parameters)} parameter(s), the Rust export takes "
            f"{len(exported_parameters)}"
        )
        return
    for index, (declared_parameter, exported_parameter) in enumerate(
        zip(declared_parameters, exported_parameters), start=1
    ):
        if declared_parameter[0] != exported_parameter[0]:
            failures.append(
                f"signature drift in {name}: parameter {index} is "
                f"'{declared_parameter[1]}' in {HEADER} but "
                f"'{exported_parameter[1]}' in the Rust export"
            )
    if declared_return[0] != exported_return[0]:
        failures.append(
            f"signature drift in {name}: {HEADER} returns "
            f"'{declared_return[1]}' but the Rust export returns "
            f"'{exported_return[1]}'"
        )


def check() -> tuple[list[str], set[str], set[str], int]:
    failures: list[str] = []
    declared = header_signatures(gate_cli.DEFAULT_ROOT / HEADER, failures)
    exported = exported_signatures(gate_cli.DEFAULT_ROOT / RUST_ROOT, failures)
    called_exports(gate_cli.DEFAULT_ROOT / RUST_ROOT, exported, failures)
    panic_profiles(gate_cli.DEFAULT_ROOT / CARGO_MANIFEST, failures)
    header, enums = header_definitions(gate_cli.DEFAULT_ROOT / HEADER, failures)
    rust = rust_definitions(gate_cli.DEFAULT_ROOT / RUST_ROOT, failures)
    unaligned_pointer_accesses(
        gate_cli.DEFAULT_ROOT, set(rust) | C_DATA_INTERFACE_STRUCTS, failures
    )
    whole_struct_reads(gate_cli.DEFAULT_ROOT, failures)
    for name in sorted(set(declared) - set(exported)):
        failures.append(f"declared in {HEADER} but not exported by Rust: {name}")
    for name in sorted(set(exported) - set(declared)):
        failures.append(f"exported by Rust but not declared in {HEADER}: {name}")
    for name in sorted(set(declared) & set(exported)):
        compare_signature(name, declared[name], exported[name], failures)
    declared_codes = outcome_codes_match_header(gate_cli.DEFAULT_ROOT / HEADER, failures)
    source_codes = outcome_module_codes(gate_cli.DEFAULT_ROOT / RUST_ROOT, failures)
    for variant, symbol in (
        ("Done", "LANCE_STATUS_DONE"),
        ("Empty", "LANCE_STATUS_EMPTY"),
        ("Failed", "LANCE_STATUS_FAILED"),
    ):
        if symbol in declared_codes and source_codes.get(variant) not in (symbol, None):
            failures.append(
                f"the {variant} outcome maps to {source_codes[variant]} but should map to {symbol}"
            )
    check_outcome_completion(gate_cli.DEFAULT_ROOT / RUST_ROOT, exported, failures)
    state_constants_match_rust(
        contract_state_constants(gate_cli.DEFAULT_ROOT / HEADER, failures),
        gate_cli.DEFAULT_ROOT / RUST_ROOT,
        failures,
    )
    layouts = Layouts(header, enums, rust, failures)
    pairs = struct_pairs(declared, exported, layouts, failures)
    visited: set[tuple[str, str]] = set()
    for header_name in sorted(pairs):
        compare_structs(header_name, pairs[header_name], layouts, failures, visited)
    return failures, set(declared), set(exported), len(visited)


def main() -> int:
    gate_cli.parse_description(__doc__)
    failures, declared, exported, structures = check()
    counts = f"lance_ffi contract: {len(declared)} C declarations, {len(exported)} Rust exports"
    profiles = " and ".join(f"profile.{profile}" for profile in PROFILES)
    return gate_cli.report(
        failures,
        f"{counts}, {structures} cross-boundary struct(s); the two sides disagree, the C ABI is "
        "not kept, a profile no longer unwinds, an export body skips ffi_guard, an export has no "
        "call site, a pointer access, a whole-struct read or an Arrow import skips the unaligned "
        "channel, a three-state entry bypasses the outcome module, or that module and the header "
        "publish different outcome values",
        f'{counts}, {structures} cross-boundary structs, panic = "{EXPECTED_PANIC}" for {profiles}',
    )


if __name__ == "__main__":
    sys.exit(main())
