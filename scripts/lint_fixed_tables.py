#!/usr/bin/env python3
"""Refuse fixed-capacity tables in first-party C and Zig (the `lint` gate, #1277).

The project rule is "no fixed limits": a table is a growable structure
(`list_t`, `hashmap_t`, `idtable_t` in C, an allocator-backed list in Zig), and
heap exhaustion is its only refusal (docs/architecture/35, obligation 1). This
check finds every array DECLARATION whose size is

- an expression naming a capacity constant: an identifier one of whose words
  is MAX, CAP, LIMIT, SLOTS or COUNT (`FOO_MAX`, `MAX_DISKS`, `FS_BACKEND_CAP`,
  `[MAX]T`); or
- a bare integer expression greater than 1 (`T x[8]`, `[4 * 1024]u8`).

Indexing (`x[8]`), slices (`[]T`, `[*]T`), sizes taken from `sizeof` or from
any other name, and inferred sizes (`[_]T{...}`) are not declarations of a
fixed capacity and are ignored.

Each finding is keyed by its file, the name it declares and its size as
written (whitespace removed), so one entry covers every declaration of that
name and size in the file. A finding must appear in exactly one of two lists:

- the ALLOWLIST (scripts/fixed_tables_allowlist.txt): sizes something other
  than this code fixes -- a spec, a wire or on-disk format, a hardware layout,
  an ABI record, an enumeration, a constant table's content, a test's own
  scenario. Each entry names that authority; the file's header lists the
  kinds.
- the KNOWN OFFENDERS (scripts/fixed_tables_offenders.txt): real capacity
  tables that predate the gate, each with the issue that replaces it.

The gate fails on a finding in neither list, on an entry in both, and on an
entry that matches nothing: the offender list only shrinks, so whoever removes
a table deletes its entry, and an allowlist entry goes with its array.

Usage:
    lint_fixed_tables.py [--root DIR] [--allowlist F] [--offenders F]
    lint_fixed_tables.py --list     # every finding, in entry form
"""

import argparse
import os
import re
import sys

CAPACITY_WORDS = frozenset({"MAX", "CAP", "LIMIT", "SLOTS", "COUNT"})

# First-party system source, relative to the repository root. tests/ is not
# scanned: a test's arrays size its own scenario, and one sized by a system
# constant stops compiling when that constant's table becomes growable.
SCAN_ROOTS = ("src",)
C_SUFFIXES = (".c", ".h")
ZIG_SUFFIX = ".zig"
# Generated or vendored code under the scan roots. libs/ (git-subtree
# dependencies) and abi/generated are outside them already.
EXCLUDED_PREFIXES = ()

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_ROOT = os.path.dirname(HERE)
DEFAULT_ALLOWLIST = os.path.join(HERE, "fixed_tables_allowlist.txt")
DEFAULT_OFFENDERS = os.path.join(HERE, "fixed_tables_offenders.txt")

ISSUE_RE = re.compile(r"#\d+")

TOKEN_RE = re.compile(
    r"0[xX][0-9a-fA-F_]+[uUlL]*"
    r"|0[bB][01_]+[uUlL]*"
    r"|0[oO][0-7_]+"
    r"|\d[\d_]*[uUlL]*"
    r"|[A-Za-z_][A-Za-z0-9_]*"
    r"|@[A-Za-z_][A-Za-z0-9_]*"
    r"|\.\.\.|\.\.|<<|>>|->|::"
    r"|\S"
)
INT_RE = re.compile(r"^(0[xX][0-9a-fA-F_]+|0[bB][01_]+|0[oO][0-7_]+|\d[\d_]*)[uUlL]*$")
IDENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
ARITH = frozenset({"+", "-", "*", "/", "%", "<<", ">>", "(", ")", "|", "&"})


class Finding:
    def __init__(self, path, line, name, size, rule):
        self.path = path
        self.line = line
        self.name = name
        self.size = size
        self.rule = rule

    @property
    def key(self):
        return (self.path, self.name, self.size)

    def entry(self):
        return f"{self.path} {self.name} [{self.size}]"


def capacity_name(ident):
    """True when a word of `ident` is a capacity word: words split on `_` and
    on lower-to-upper case changes, compared upper-cased."""
    words = []
    for part in ident.split("_"):
        words.extend(re.findall(r"[A-Z]+(?![a-z])|[A-Z]?[a-z0-9]+", part) or [part])
    return any(w.upper() in CAPACITY_WORDS for w in words)


def int_value(tok):
    digits = tok.rstrip("uUlL").replace("_", "")
    if digits[:2].lower() == "0o":
        return int(digits[2:], 8)
    return int(digits, 0) if not re.match(r"^0\d", digits) else int(digits, 8)


def size_rule(tokens):
    """'capacity' when the size names a capacity constant, 'literal' when it is
    a bare integer expression above 1, else None."""
    if not tokens:
        return None
    if any(IDENT_RE.match(t) and capacity_name(t) for t in tokens):
        return "capacity"
    expr = []
    for t in tokens:
        if INT_RE.match(t):
            expr.append(str(int_value(t)))
        elif t in ARITH:
            expr.append(t)
        else:
            return None
    try:
        value = eval(" ".join(expr), {"__builtins__": {}}, {})  # noqa: S307
    except (SyntaxError, ZeroDivisionError, TypeError, ValueError):
        return None
    return "literal" if isinstance(value, int) and value > 1 else None


def blank(text, start, end):
    """`text[start:end]` replaced by spaces, newlines kept for line numbers."""
    return text[:start] + re.sub(r"[^\n]", " ", text[start:end]) + text[end:]


def strip_c(text):
    """Comments, string and character literals and preprocessor lines
    blanked, so neither a commented-out array nor a macro body is a finding."""
    out = []
    i = 0
    n = len(text)
    line_start = True
    while i < n:
        c = text[i]
        if line_start and c == "#":
            # A preprocessor line, with its continuations.
            j = i
            while j < n:
                if text[j] == "\n" and text[j - 1] != "\\":
                    break
                j += 1
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
            continue
        if c in " \t":
            out.append(c)
            i += 1
            continue
        line_start = c == "\n"
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def strip_zig(text):
    """Comments, string, multiline-string and character literals blanked."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if text.startswith("//", i) or text.startswith("\\\\", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def tokenize(text):
    toks = []
    line = 1
    pos = 0
    for m in TOKEN_RE.finditer(text):
        line += text.count("\n", pos, m.start())
        pos = m.start()
        toks.append((m.group(0), line))
    return toks


def closing(toks, i, open_tok, close_tok):
    """Index of the token closing the group opened at `toks[i]`, or None."""
    depth = 0
    for j in range(i, len(toks)):
        t = toks[j][0]
        if t == open_tok:
            depth += 1
        elif t == close_tok:
            depth -= 1
            if depth == 0:
                return j
    return None


# --- C -----------------------------------------------------------------------

C_NOT_TYPE = frozenset(
    {
        "return",
        "case",
        "sizeof",
        "goto",
        "else",
        "do",
        "typeof",
        "__typeof__",
        "_Alignof",
        "alignof",
        "offsetof",
    }
)
C_QUALIFIERS = frozenset(
    {"const", "volatile", "restrict", "__restrict", "__restrict__", "_Atomic"}
)
C_BOUNDARY = frozenset({";", "{", "}", "(", ","})


def c_type_segment(toks, start, end):
    """True when `toks[start:end]` reads as the type part of a declaration:
    identifiers and keywords, `*`, and attribute groups, nothing else."""
    if start >= end:
        return False
    j = start
    saw_type = False
    while j < end:
        t = toks[j][0]
        if t in ("__attribute__", "alignas", "_Alignas", "__declspec"):
            k = j + 1
            if k < end and toks[k][0] == "(":
                k = closing(toks, k, "(", ")")
                if k is None or k >= end:
                    return False
            j = k + 1
            continue
        if t == "*":
            j += 1
            continue
        if IDENT_RE.match(t) and t not in C_NOT_TYPE:
            saw_type = True
            j += 1
            continue
        return False
    return saw_type


def c_segment_start(toks, i):
    """Start of the comma- or statement-delimited segment ending before `i`,
    and the delimiter token there (or None at the file's start)."""
    depth = 0
    j = i - 1
    while j >= 0:
        t = toks[j][0]
        if t in (")", "]"):
            depth += 1
        elif t in ("(", "["):
            if depth == 0:
                return j + 1, t
            depth -= 1
        elif depth == 0 and t in C_BOUNDARY:
            return j + 1, t
        j -= 1
    return 0, None


def c_is_declarator(toks, i):
    """True when the identifier at `toks[i]` is being declared."""
    start, delim = c_segment_start(toks, i)
    if c_type_segment(toks, start, i):
        return True
    # `int a, b[8]`: the declarator list's first segment carries the type.
    if delim != "," or start != i:
        return False
    j = start - 1
    while True:
        seg, d = c_segment_start(toks, j)
        if d != ",":
            break
        j = seg - 1
    seg_toks = [t for t, _ in toks[seg:j]]
    if any(t in ("=", "(", "{", "[") for t in seg_toks):
        return False
    return c_type_segment(toks, seg, j - 1) and IDENT_RE.match(toks[j - 1][0])


def c_findings(path, text):
    toks = tokenize(strip_c(text))
    found = []
    for i in range(len(toks) - 1):
        name, line = toks[i]
        if not IDENT_RE.match(name) or toks[i + 1][0] != "[":
            continue
        if name in C_NOT_TYPE or name in C_QUALIFIERS:
            continue
        if not c_is_declarator(toks, i):
            continue
        j = i + 1
        while j < len(toks) and toks[j][0] == "[":
            k = closing(toks, j, "[", "]")
            if k is None:
                break
            size = [t for t, _ in toks[j + 1 : k]]
            rule = size_rule(size)
            if rule:
                found.append(Finding(path, line, name, "".join(size), rule))
            j = k + 1
    return found


# --- Zig ---------------------------------------------------------------------

# Keywords that may follow an index expression, so a `]` before them closes
# an index rather than an array type's length.
ZIG_EXPR_KEYWORDS = frozenset({"and", "or", "orelse", "catch", "else"})
ZIG_PREFIX = frozenset({"*", "?", "const", "volatile", "allowzero", "!"})


def zig_type_follows(toks, k):
    """True when the token after the `]` at `k` starts a type."""
    if k + 1 >= len(toks):
        return False
    t = toks[k + 1][0]
    if t in ("[", "*", "?"):
        return True
    if t.startswith("@"):
        return True
    return bool(IDENT_RE.match(t)) and t not in ZIG_EXPR_KEYWORDS


def zig_declared_name(toks, j):
    """The name the array type opened at `toks[j]` is declared for: a
    field, variable or parameter (`name: [8]T`) or a constant (`const name =
    [8]T`); "-" when it is anonymous."""
    k = j - 1
    while k >= 0:
        t = toks[k][0]
        if t in ZIG_PREFIX:
            k -= 1
        elif t == "]":
            depth = 0
            while k >= 0:
                if toks[k][0] == "]":
                    depth += 1
                elif toks[k][0] == "[":
                    depth -= 1
                    if depth == 0:
                        break
                k -= 1
            k -= 1
        else:
            break
    if k >= 1 and toks[k][0] in (":", "=") and IDENT_RE.match(toks[k - 1][0]):
        return toks[k - 1][0]
    return "-"


def zig_findings(path, text):
    toks = tokenize(strip_zig(text))
    found = []
    for j in range(len(toks)):
        if toks[j][0] != "[":
            continue
        k = closing(toks, j, "[", "]")
        if k is None or k == j + 1:
            continue
        size = [t for t, _ in toks[j + 1 : k]]
        if size[0] in ("*", "_", ":") or ".." in size:
            continue
        if ":" in size:
            # A sentinel-terminated array, `[N:0]T`: N is its length.
            size = size[: size.index(":")]
        if not zig_type_follows(toks, k):
            continue
        rule = size_rule(size)
        if rule:
            name = zig_declared_name(toks, j)
            found.append(Finding(path, toks[j][1], name, "".join(size), rule))
    return found


# --- the gate ----------------------------------------------------------------


def source_files(root):
    for top in SCAN_ROOTS:
        base = os.path.join(root, top)
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames.sort()
            for f in sorted(filenames):
                path = os.path.relpath(os.path.join(dirpath, f), root)
                path = path.replace(os.sep, "/")
                if path.startswith(EXCLUDED_PREFIXES):
                    continue
                if f.endswith(C_SUFFIXES) or f.endswith(ZIG_SUFFIX):
                    yield path


def scan(root):
    found = []
    for path in source_files(root):
        with open(os.path.join(root, path), encoding="utf-8", errors="replace") as fh:
            text = fh.read()
        if path.endswith(ZIG_SUFFIX):
            found.extend(zig_findings(path, text))
        else:
            found.extend(c_findings(path, text))
    return found


ENTRY_RE = re.compile(r"^(\S+)\s+(\S+)\s+\[([^\]]+)\]\s*(.*)$")


def load_entries(path):
    """{key: (line number, reason)} of an entry file, and its format errors."""
    entries = {}
    errors = []
    with open(path, encoding="utf-8") as fh:
        for n, raw in enumerate(fh, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            m = ENTRY_RE.match(line)
            if not m:
                errors.append(f"{path}:{n}: not 'path name [size] reason'")
                continue
            key = (m.group(1), m.group(2), re.sub(r"\s+", "", m.group(3)))
            if key in entries:
                errors.append(f"{path}:{n}: duplicate entry")
            entries[key] = (n, m.group(4).strip())
    return entries, errors


def check(found, allowlist_path, offenders_path):
    """Problems, one line each; empty when the gate passes."""
    allowed, problems = load_entries(allowlist_path)
    known, errors = load_entries(offenders_path)
    problems += errors
    for key, (n, reason) in allowed.items():
        if not reason:
            problems.append(f"{allowlist_path}:{n}: entry names no authority")
    for key, (n, reason) in known.items():
        if not ISSUE_RE.search(reason):
            problems.append(f"{offenders_path}:{n}: entry names no issue (#N)")
        if key in allowed:
            problems.append(f"{offenders_path}:{n}: also in the allowlist")
    seen = set()
    for f in found:
        seen.add(f.key)
        if f.key in allowed or f.key in known:
            continue
        what = "capacity constant" if f.rule == "capacity" else "bare integer size"
        problems.append(
            f"{f.path}:{f.line}: fixed-capacity array '{f.name}' [{f.size}] "
            f"({what}): use a growable table, or list it with its authority"
        )
    for path, entries in ((allowlist_path, allowed), (offenders_path, known)):
        for key, (n, _) in entries.items():
            if key not in seen:
                problems.append(
                    f"{path}:{n}: '{key[0]} {key[1]} [{key[2]}]' matches nothing: "
                    "delete the entry"
                )
    return problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", default=DEFAULT_ROOT)
    ap.add_argument("--allowlist", default=DEFAULT_ALLOWLIST)
    ap.add_argument("--offenders", default=DEFAULT_OFFENDERS)
    ap.add_argument("--list", action="store_true", help="print every finding")
    args = ap.parse_args(argv)

    found = scan(args.root)
    if args.list:
        for key in sorted({f.key for f in found}):
            print(f"{key[0]} {key[1]} [{key[2]}]")
        return 0
    problems = check(found, args.allowlist, args.offenders)
    for p in problems:
        print(p)
    if problems:
        print(
            f"fixed-tables: {len(problems)} problem(s); see docs/BUILD_SYSTEM.md "
            '"Fixed-capacity tables"',
            file=sys.stderr,
        )
        return 1
    print(f"fixed-tables: {len({f.key for f in found})} declaration(s), all listed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
