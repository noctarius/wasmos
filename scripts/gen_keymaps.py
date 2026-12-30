#!/usr/bin/env python3
"""Generate the vt's keyboard layout files from the XKB layouts.

For every layout and variant xkeyboard-config's evdev rules list (rules/base.xml,
installed as evdev.xml) this writes scripts/system/keymaps/<layout>[-<variant>].kmap,
the code-point layout format the vt parses (src/services/vt/vt_keymap.h; doc
19, "Keymap files"); a layout it cannot resolve, or one that types no
character, is skipped and the reason printed. Beside them it writes
COPYING.xkeyboard-config, the licence of the data, and Kconfig, the "Keyboard
layouts" menu: a switch per layout, its variants' switches under it (each
depending on it), and the "Default keyboard layout" choice, whose options each
depend on their switch (scripts/buildgen/keymap_layouts.py names them). A .kmap
in the directory that the run does not write is removed. The generated files
are checked in: a build reads them and needs no network.

Sources, downloaded once into a cache directory (default <repo>/.cache/keymaps,
gitignored) and verified against the SHA-256 keymap_layouts.py pins; a cached
archive whose checksum matches is not fetched again, and without network access
and without a valid cached copy the script fails and says so:
- xkeyboard-config: rules/base.xml (the layouts and variants, with their
  descriptions), symbols/ (the layouts and the "pc" base every layout sits on)
  and keycodes/evdev (XKB key names to keycodes);
- xorgproto: include/X11/keysymdef.h, whose "/* U+XXXX */" comments map keysym
  names to Unicode.

A layout resolves as XKB's rules build it, "pc" then the layout(variant) over
it, following include/augment/override/replace statements and merging keys a
level at a time (a level a later statement leaves empty keeps what was there,
as libxkbcommon merges groups). Group 1 only. The levels written are XKB's
levels 1-4: plain, Shift, AltGr (level 3) and Shift+AltGr (level 4); a key of
one level types its character with Shift too, a keypad key (type KEYPAD, whose
second level is Num Lock's) only its first level. A keysym is its Unicode code
point: "U20AC" and 0x1000000+cp directly, a name through keysymdef.h, Return
and KP_Enter as U+000A (the vt's line terminator) and ISO_Left_Tab as U+0009;
a keysym without a code point (modifiers, dead keys, function keys) is 0, so a
"nodeadkeys" variant keeps the spacing characters XKB gives it.

A key's scancode is its PS/2 set-1 make code: the evdev keycode less 8, which
equals the set-1 code for Linux keycodes 1-88 (the ISO key <LSGT> is 86, 0x56);
of the keys above 88 only KEY_RO (89, set-1 0x73) and KEY_YEN (124, 0x7D) have
a set-1 code without the 0xE0 prefix, and the rest (extended keys, which the vt
decodes itself) are left out.

Usage: gen_keymaps.py [--check] [--cache-dir DIR] [--out-dir DIR]
  --check   regenerate into a temporary directory and fail (exit 2) when a
            checked-in file differs, is missing, or is a .kmap the run would
            not write; needs the cached archives or the network.
"""

import argparse
import hashlib
import os
import re
import sys
import tarfile
import tempfile
import urllib.request
import xml.etree.ElementTree as ET

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if os.path.join(ROOT, "scripts", "buildgen") not in sys.path:
    sys.path.insert(0, os.path.join(ROOT, "scripts", "buildgen"))

import keymap_layouts as layouts  # noqa: E402

OUT_DIR = os.path.join(ROOT, "scripts", "system", "keymaps")
CACHE_DIR = os.path.join(ROOT, ".cache", "keymaps")
LICENSE_FILE = "COPYING.xkeyboard-config"
KCONFIG_FILE = "Kconfig"

# The most of a layout file the vt reads (VT_KEYMAP_MAX,
# src/services/vt/vt_keymap_load.h); a longer file is refused here.
KMAP_MAX = 8192

# The characters of a layout name (the vt's rule, vt_keymap_name_valid).
NAME_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]{0,62}")

# Linux keycodes above 88 with a set-1 make code without the 0xE0 prefix.
EXTRA_SCANCODES = {89: 0x73, 124: 0x7D}

# Keysyms whose code point the vt needs other than keysymdef.h's.
KEYSYM_OVERRIDES = {"Return": 0x0A, "KP_Enter": 0x0A, "ISO_Left_Tab": 0x09}

# The permission notice the .kmap headers carry: the X Consortium's MIT
# notice of COPYING, whose full list of holders is LICENSE_FILE.
NOTICE_HOLDER = "Copyright (c) 1996  X Consortium"


class GenError(Exception):
    pass


# --- downloads ---------------------------------------------------------------


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch(cache_dir):
    """The verified archive of every download, by name; fetched if needed."""
    os.makedirs(cache_dir, exist_ok=True)
    paths = {}
    for name, (url, sha, _top) in layouts.DOWNLOADS.items():
        path = os.path.join(cache_dir, os.path.basename(url))
        if not os.path.exists(path) or _sha256(path) != sha:
            tmp = path + ".part"
            try:
                with urllib.request.urlopen(url, timeout=60) as r, open(tmp, "wb") as f:
                    f.write(r.read())
            except OSError as e:
                raise GenError(
                    f"cannot download {url}: {e} (and no valid copy in {cache_dir})"
                )
            got = _sha256(tmp)
            if got != sha:
                os.unlink(tmp)
                raise GenError(f"{url}: SHA-256 {got}, pinned {sha}")
            os.replace(tmp, path)
        paths[name] = path
    return paths


class Sources:
    """The upstream files the generator reads, from the archives."""

    def __init__(self, paths):
        self.files = {}
        self.sha = {}
        for name, path in paths.items():
            _url, sha, top = layouts.DOWNLOADS[name]
            self.sha[name] = sha
            with tarfile.open(path) as tar:
                for m in tar.getmembers():
                    if not m.isfile() or not m.name.startswith(top + "/"):
                        continue
                    rel = m.name[len(top) + 1 :]
                    if name == "xkeyboard-config" and (
                        rel.startswith("symbols/")
                        or rel in ("keycodes/evdev", "COPYING", "rules/base.xml")
                    ):
                        self.files[rel] = tar.extractfile(m).read().decode("utf-8")
                    elif name == "xorgproto" and rel == "include/X11/keysymdef.h":
                        self.files[rel] = tar.extractfile(m).read().decode("utf-8")
        for need in (
            "keycodes/evdev",
            "COPYING",
            "rules/base.xml",
            "include/X11/keysymdef.h",
            "symbols/pc",
        ):
            if need not in self.files:
                raise GenError(f"{need} missing from the archives")

    def symbols(self):
        return {
            k[len("symbols/") :]: v
            for k, v in self.files.items()
            if k.startswith("symbols/")
        }


# --- keysymdef.h and keycodes ------------------------------------------------

_KEYSYM_RE = re.compile(
    r"^#define XK_(\w+)\s+0x([0-9a-fA-F]+)\s*(?:/\*\s*<?U\+([0-9A-Fa-f]{4,6}))?"
)


def parse_keysymdef(text):
    """(name -> code point or None, keysym value -> code point). A name
    without a "U+" comment of its own (a deprecated alias such as
    guillemotright) takes the code point of its value's other name."""
    values = {}
    by_name = {}
    by_value = {}
    for line in text.splitlines():
        m = _KEYSYM_RE.match(line)
        if not m:
            continue
        value = int(m.group(2), 16)
        cp = int(m.group(3), 16) if m.group(3) else None
        values[m.group(1)] = value
        by_name[m.group(1)] = cp
        if cp is not None:
            by_value.setdefault(value, cp)
    for name, cp in by_name.items():
        if cp is None:
            by_name[name] = by_value.get(values[name])
    return by_name, by_value


def parse_keycodes(text, section="evdev"):
    """XKB key name -> keycode, aliases resolved, from xkb_keycodes `section`."""
    m = re.search(
        r'xkb_keycodes\s+"%s"\s*\{(.*?)\n\};' % re.escape(section), text, re.S
    )
    if not m:
        raise GenError(f'keycodes: no section "{section}"')
    body = _strip_comments(m.group(1))
    codes = {k: int(v) for k, v in re.findall(r"<(\w+)>\s*=\s*(\d+)\s*;", body)}
    for alias, real in re.findall(r"alias\s+<(\w+)>\s*=\s*<(\w+)>\s*;", body):
        if real in codes:
            codes[alias] = codes[real]
    return codes


def scancode_of(keycode):
    """The set-1 make code of an evdev keycode, None when it has none."""
    linux = keycode - 8
    if 1 <= linux <= 88:
        return linux
    return EXTRA_SCANCODES.get(linux)


# --- XKB symbols -------------------------------------------------------------


def _strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


_TOKEN_RE = re.compile(r'"([^"]*)"|<([^>]+)>|([A-Za-z0-9_]+)|([{}\[\](),;=.!+\-])|(\S)')


def _tokenize(text):
    toks = []
    for m in _TOKEN_RE.finditer(_strip_comments(text)):
        if m.group(1) is not None:
            toks.append(("str", m.group(1)))
        elif m.group(2) is not None:
            toks.append(("key", m.group(2)))
        elif m.group(3) is not None:
            toks.append(("id", m.group(3)))
        elif m.group(4) is not None:
            toks.append(("p", m.group(4)))
    return toks


class Key:
    """A key's group 1: its levels' keysyms (None for an empty level, a tuple
    for a level of several keysyms) and its type, None when not given."""

    def __init__(self, levels, type_=None):
        self.levels = list(levels)
        self.type = type_

    def copy(self):
        return Key(self.levels, self.type)


def merge_key(into, new, mode):
    """`new` merged into `into` as XKB merges with `mode` (override, augment,
    replace): a level `new` leaves empty keeps `into`'s."""
    if into is None or mode == "replace":
        return new.copy()
    clobber = mode != "augment"
    out = into.copy()
    for i, sym in enumerate(new.levels):
        if i >= len(out.levels):
            out.levels.append(sym)
        elif sym is not None and (out.levels[i] is None or clobber):
            out.levels[i] = sym
    if new.type is not None and (clobber or out.type is None):
        out.type = new.type
    return out


def _split_top(toks, sep=","):
    """Split tokens at `sep` outside brackets and braces."""
    parts, cur, depth = [], [], 0
    for t in toks:
        if t[0] == "p" and t[1] in "[{(":
            depth += 1
        elif t[0] == "p" and t[1] in "]})":
            depth -= 1
        if depth == 0 and t == ("p", sep):
            parts.append(cur)
            cur = []
        else:
            cur.append(t)
    if cur:
        parts.append(cur)
    return parts


def _group1(toks):
    """Whether `[GroupN]` tokens name group 1 (no index counts as group 1)."""
    if not toks:
        return True
    names = [t[1].lower() for t in toks if t[0] == "id"]
    return names in (["group1"], ["1"])


def _keysym(word):
    """A keysym as a level holds it: None for NoSymbol (an empty level, which
    keeps what a merge finds there), "VoidSymbol" for a level that types
    nothing and replaces what was there. XKB reads both names, and their
    synonyms "any" and "none", in any case (libxkbcommon resolve_keysym)."""
    low = word.lower()
    if low in ("nosymbol", "any"):
        return None
    if low in ("voidsymbol", "none"):
        return "VoidSymbol"
    return word


def _levels(toks):
    """The keysyms of a `[ ... ]` list's tokens (the brackets stripped)."""
    out = []
    for item in _split_top(toks):
        if not item:
            out.append(None)
        elif item[0] == ("p", "{"):
            syms = [t[1] for t in item if t[0] == "id"]
            out.append(tuple(syms) if len(syms) > 1 else (syms[0] if syms else None))
        elif len(item) == 1 and item[0][0] == "id":
            out.append(_keysym(item[0][1]))
        else:
            raise GenError(f"unexpected keysym {item}")
    return out


def _parse_key_body(toks, default_type):
    key = Key([], None)
    bare_groups = 0
    for item in _split_top(toks):
        if not item:
            continue
        if item[0] == ("p", "["):
            bare_groups += 1
            if bare_groups == 1:
                key.levels = _levels(item[1:-1])
            continue
        if item[0][0] != "id":
            continue
        word = item[0][1].lower()
        eq = item.index(("p", "=")) if ("p", "=") in item else None
        if eq is None:
            continue
        index = item[2 : eq - 1] if len(item) > 1 and item[1] == ("p", "[") else []
        rhs = item[eq + 1 :]
        if word == "symbols" and _group1(index) and rhs and rhs[0] == ("p", "["):
            key.levels = _levels(rhs[1:-1])
        elif word == "type" and _group1(index) and rhs and rhs[0][0] == "str":
            key.type = rhs[0][1]
    if key.type is None:
        key.type = default_type
    return key


class Section:
    def __init__(self, name, flags, toks):
        self.name = name
        self.flags = flags
        self.toks = toks


def parse_symbols_file(text):
    """The xkb_symbols sections of a symbols file, in order."""
    toks = _tokenize(text)
    sections = []
    i = 0
    flags = []
    while i < len(toks):
        t = toks[i]
        if t == ("id", "xkb_symbols"):
            name = toks[i + 1][1]
            if toks[i + 2] != ("p", "{"):
                raise GenError(f'xkb_symbols "{name}": expected {{')
            depth, j = 0, i + 2
            while True:
                if toks[j] == ("p", "{"):
                    depth += 1
                elif toks[j] == ("p", "}"):
                    depth -= 1
                    if depth == 0:
                        break
                j += 1
            sections.append(Section(name, flags, toks[i + 3 : j]))
            flags = []
            i = j + 1
        elif t[0] == "id":
            flags.append(t[1])
            i += 1
        else:
            i += 1
    return sections


class SymbolsDB:
    """Resolves XKB symbols specs over a set of symbols files (name -> text)."""

    def __init__(self, files):
        self.files = files
        self.parsed = {}
        self.cache = {}

    def section(self, file, name):
        if file not in self.parsed:
            if file not in self.files:
                raise GenError(f"symbols/{file} not found")
            self.parsed[file] = parse_symbols_file(self.files[file])
        secs = self.parsed[file]
        if not secs:
            raise GenError(f"symbols/{file} has no xkb_symbols section")
        if name is None:
            for s in secs:
                if "default" in s.flags:
                    return s
            return secs[0]
        for s in secs:
            if s.name == name:
                return s
        raise GenError(f'symbols/{file} has no section "{name}"')

    def resolve_spec(self, spec, mode="override"):
        """The keys of an include spec such as "pc+de(nodeadkeys)"."""
        keys = {}
        for op, part in re.findall(r"(^|[+|])([^+|]+)", spec):
            m = re.fullmatch(r"([\w\-]+)(?:\(([\w\-]+)\))?(?::(\d+))?", part.strip())
            if not m:
                raise GenError(f'bad include "{part}"')
            if m.group(3) not in (None, "1"):
                continue
            part_mode = "augment" if op == "|" else mode
            for name, key in self.resolve(m.group(1), m.group(2)).items():
                keys[name] = merge_key(keys.get(name), key, part_mode)
        return keys

    def resolve(self, file, name):
        """The keys a section defines, its includes resolved."""
        ck = (file, name)
        if ck in self.cache:
            return self.cache[ck]
        sec = self.section(file, name)
        keys = {}
        default_type = None
        stmts = []
        cur = []
        depth = 0
        for t in sec.toks:
            if t[0] == "p" and t[1] in "[{(":
                depth += 1
            elif t[0] == "p" and t[1] in "]})":
                depth -= 1
            if depth == 0 and t == ("p", ";"):
                stmts.append(cur)
                cur = []
                continue
            cur.append(t)
            # An include statement ends at its string; it takes no ';'.
            if (
                len(cur) == 2
                and cur[0][0] == "id"
                and cur[0][1] in ("include", "augment", "override", "replace")
                and cur[1][0] == "str"
            ):
                stmts.append(cur)
                cur = []
        if cur:
            stmts.append(cur)
        for st in stmts:
            if not st:
                continue
            head = st[0]
            mode = "override"
            if head[0] == "id" and head[1] in (
                "include",
                "augment",
                "override",
                "replace",
            ):
                if len(st) > 1 and st[1][0] == "str":
                    inc_mode = "override" if head[1] == "include" else head[1]
                    for kname, key in self.resolve_spec(st[1][1], inc_mode).items():
                        keys[kname] = merge_key(keys.get(kname), key, inc_mode)
                    continue
                mode = head[1]
                st = st[1:]
                head = st[0] if st else None
            if head == ("id", "key") and len(st) > 1 and st[1] == ("p", "."):
                if len(st) > 2 and st[2] == ("id", "type"):
                    eq = st.index(("p", "="))
                    index = st[4 : eq - 1] if st[3] == ("p", "[") else []
                    if _group1(index) and st[eq + 1][0] == "str":
                        default_type = st[eq + 1][1]
                continue
            if head == ("id", "key") and len(st) > 1 and st[1][0] == "key":
                body = st[3:-1] if st[2] == ("p", "{") and st[-1] == ("p", "}") else []
                key = _parse_key_body(body, default_type)
                keys[st[1][1]] = merge_key(keys.get(st[1][1]), key, mode)
        self.cache[ck] = keys
        return keys


# --- layout to rows ----------------------------------------------------------


def _is_scalar(cp):
    return 0 < cp <= 0x10FFFF and not (0xD800 <= cp <= 0xDFFF)


def keysym_code_point(sym, by_name, by_value):
    """A keysym's code point, 0 when it types no character."""
    if sym is None or isinstance(sym, tuple):
        return 0
    if sym in KEYSYM_OVERRIDES:
        return KEYSYM_OVERRIDES[sym]
    # A name keysymdef.h defines wins over the "U<hex>" form: "U" itself is
    # the capital letter. The form takes any count of hex digits, as
    # libxkbcommon's xkb_keysym_from_name does ("U458" is U+0458).
    m = re.fullmatch(r"U([0-9A-Fa-f]{1,8})", sym)
    if sym in by_name:
        cp = by_name[sym] or 0
    elif m:
        cp = int(m.group(1), 16)
    elif re.fullmatch(r"0x[0-9A-Fa-f]+", sym):
        v = int(sym, 16)
        if v >= 0x01000000:
            cp = v - 0x01000000
        elif v in by_value:
            cp = by_value[v]
        else:
            cp = v if (0x20 <= v <= 0x7E or 0xA0 <= v <= 0xFF) else 0
    elif sym.startswith("XF86"):
        cp = 0
    else:
        raise GenError(f"unknown keysym {sym}")
    return cp if _is_scalar(cp) else 0


def _auto_keypad(key):
    defined = [s for s in key.levels if s is not None]
    return (
        key.type is None
        and len(defined) >= 2
        and all(isinstance(s, str) and s.startswith("KP_") for s in defined)
    )


def key_levels(key, by_name, by_value):
    """The four code points (plain, Shift, AltGr, Shift+AltGr) a key types."""
    cps = [keysym_code_point(s, by_name, by_value) for s in key.levels[:4]]
    cps += [0] * (4 - len(cps))
    ktype = key.type or ""
    if "KEYPAD" in ktype or _auto_keypad(key):
        return [cps[0], 0, 0, 0]
    if ktype == "ONE_LEVEL" or len(key.levels) == 1:
        return [cps[0], cps[0], 0, 0]
    return cps


def layout_rows(db, keycodes, by_name, by_value, layout, variant):
    """Scancode -> four code points, for every key typing a character."""
    spec = f"pc+{layout}({variant})" if variant else f"pc+{layout}"
    keys = db.resolve_spec(spec)
    rows = {}
    for kname, key in keys.items():
        if kname not in keycodes:
            continue
        sc = scancode_of(keycodes[kname])
        if sc is None:
            continue
        cps = key_levels(key, by_name, by_value)
        if any(cps):
            rows[sc] = cps
    return rows


def notice(copying):
    """The X Consortium permission notice of xkeyboard-config's COPYING."""
    start = copying.find(NOTICE_HOLDER)
    if start < 0:
        raise GenError(f'COPYING: "{NOTICE_HOLDER}" not found')
    end = copying.find("\n\n\n", start)
    return copying[start : end if end > 0 else len(copying)].strip()


def emit_kmap(layout, variant, rows, sha, license_text):
    name = layouts.layout_name(layout, variant)
    spec = f"{layout}({variant})" if variant else layout
    out = [
        f"# {name}.kmap: keyboard layout {spec}, generated by scripts/gen_keymaps.py",
        "# from XKB data; regenerate, do not edit.",
        f"# xkeyboard-config {layouts.XKEYBOARD_CONFIG_VERSION}: symbols/pc, symbols/{layout},",
        "#   the files they include, keycodes/evdev;",
        f"#   sha256 {sha['xkeyboard-config']}",
        f"# xorgproto {layouts.XORGPROTO_VERSION}: include/X11/keysymdef.h;",
        f"#   sha256 {sha['xorgproto']}",
        "# Rows: <set-1 scancode> <plain> <shift> <altgr> <shift+altgr>, each",
        '# character a Unicode code point, 0x0 for none (doc 19, "Keymap files").',
        f"# The data's licence; every copyright holder is in {LICENSE_FILE}:",
        "#",
    ]
    out += [("# " + line).rstrip() for line in license_text.splitlines()]
    out.append(f"name {name}")
    for sc in sorted(rows):
        out.append(
            " ".join(
                f"0x{v:02x}" if i == 0 else f"0x{v:x}"
                for i, v in enumerate([sc] + rows[sc])
            )
        )
    text = "\n".join(out) + "\n"
    if len(text.encode("utf-8")) > KMAP_MAX:
        raise GenError(
            f"{name}.kmap is {len(text)} bytes, more than the vt reads ({KMAP_MAX})"
        )
    return text


def parse_registry(text):
    """(layout, variant or None, description) of every layout and variant of
    an XKB registry (rules/base.xml), in its order: each layout, then its
    variants."""
    try:
        root = ET.fromstring(text)
    except ET.ParseError as e:
        raise GenError(f"rules/base.xml: {e}")
    out = []
    layouts = root.find("layoutList")
    if layouts is None:
        raise GenError("rules/base.xml: no layoutList")
    for lay in layouts.findall("layout"):
        item = lay.find("configItem")
        layout = item.findtext("name", "").strip()
        out.append((layout, None, item.findtext("description", layout).strip()))
        for var in lay.findall("variantList/variant"):
            vitem = var.find("configItem")
            out.append(
                (
                    layout,
                    vitem.findtext("name", "").strip(),
                    vitem.findtext("description", "").strip(),
                )
            )
    return out


def _prompt(text):
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"') + '"'


def emit_kconfig(entries):
    """The "Keyboard layouts" menu for `entries`, (layout, variant or None,
    description) of every layout file written, each variant after its layout."""
    out = [
        f"# Generated by scripts/gen_keymaps.py from xkeyboard-config "
        f"{layouts.XKEYBOARD_CONFIG_VERSION}",
        "# rules/base.xml; regenerate, do not edit.",
        "",
        'menu "Keyboard layouts"',
        "",
        "comment \"Each layout installs /boot/system/keymaps/<layout>[-<variant>].kmap\"",
        "",
    ]
    for layout, variant, desc in entries:
        name = layouts.layout_name(layout, variant)
        out.append(f"config {layouts.kconfig_symbol(name)}")
        out.append(f"\tbool {_prompt(desc)}")
        if variant:
            out.append(f"\tdepends on {layouts.kconfig_symbol(layout)}")
        elif layout == layouts.DEFAULT_LAYOUT:
            out.append("\tdefault y")
        out.append("")
    out += [
        "choice",
        '\tprompt "Default keyboard layout"',
        f"\tdefault {layouts.kconfig_default_symbol(layouts.DEFAULT_LAYOUT)}",
        "\thelp",
        "\t  The layout the vt loads at boot when /boot/system/keyboard names",
        "\t  none, names one that is not installed, or cannot be read. Only",
        "\t  the layouts switched on above are offered.",
        "",
    ]
    for layout, variant, desc in entries:
        name = layouts.layout_name(layout, variant)
        out.append(f"config {layouts.kconfig_default_symbol(name)}")
        out.append(f"\tbool {_prompt(desc)}")
        out.append(f"\tdepends on {layouts.kconfig_symbol(name)}")
        out.append("")
    out += ["endchoice", "", "endmenu", ""]
    return "\n".join(out)


def generate(src, out_dir, log=None):
    """Write every layout, the licence and the Kconfig menu into out_dir, and
    remove a .kmap there that this run does not write; returns the names
    written. `log` receives a line per layout skipped."""
    by_name, by_value = parse_keysymdef(src.files["include/X11/keysymdef.h"])
    keycodes = parse_keycodes(src.files["keycodes/evdev"])
    db = SymbolsDB(src.symbols())
    lic = notice(src.files["COPYING"])
    written = []
    entries = []
    seen = {}
    skipped_layouts = set()
    os.makedirs(out_dir, exist_ok=True)
    for layout, variant, desc in parse_registry(src.files["rules/base.xml"]):
        name = layouts.layout_name(layout, variant)
        reason = None
        rows = None
        if not NAME_RE.fullmatch(name):
            reason = "its name holds a character the vt refuses"
        elif variant and layout in skipped_layouts:
            reason = f"its layout {layout} is skipped"
        elif name.lower() in seen or layouts.kconfig_symbol(name) in seen.values():
            reason = "its file name or Kconfig symbol is another layout's"
        else:
            try:
                rows = layout_rows(db, keycodes, by_name, by_value, layout, variant)
            except GenError as e:
                reason = str(e)
            else:
                if not rows:
                    reason = "it types no character"
        if reason is not None:
            if variant is None:
                skipped_layouts.add(layout)
            if log:
                log(f"skipped {name}: {reason}")
            continue
        seen[name.lower()] = layouts.kconfig_symbol(name)
        fname = name + ".kmap"
        with open(
            os.path.join(out_dir, fname), "w", encoding="utf-8", newline="\n"
        ) as f:
            f.write(emit_kmap(layout, variant, rows, src.sha, lic))
        written.append(fname)
        entries.append((layout, variant, desc))
    if layouts.DEFAULT_LAYOUT + ".kmap" not in written:
        raise GenError(f"the default layout {layouts.DEFAULT_LAYOUT} was not written")
    for stale in sorted(os.listdir(out_dir)):
        if stale.endswith(".kmap") and stale not in written:
            os.unlink(os.path.join(out_dir, stale))
    with open(
        os.path.join(out_dir, LICENSE_FILE), "w", encoding="utf-8", newline="\n"
    ) as f:
        f.write(src.files["COPYING"])
    written.append(LICENSE_FILE)
    with open(
        os.path.join(out_dir, KCONFIG_FILE), "w", encoding="utf-8", newline="\n"
    ) as f:
        f.write(emit_kconfig(entries))
    written.append(KCONFIG_FILE)
    return written


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument(
        "--check", action="store_true", help="fail if a checked-in file is stale"
    )
    ap.add_argument("--cache-dir", default=CACHE_DIR)
    ap.add_argument("--out-dir", default=OUT_DIR)
    args = ap.parse_args(argv)

    def log(line):
        print(f"gen_keymaps: {line}", file=sys.stderr)

    try:
        src = Sources(fetch(args.cache_dir))
        if not args.check:
            written = generate(src, args.out_dir, log)
            print(
                f"gen_keymaps: wrote {len(written)} files into {args.out_dir}"
            )
            return 0
        with tempfile.TemporaryDirectory() as tmp:
            stale = []
            written = generate(src, tmp)
            for f in written:
                with open(os.path.join(tmp, f), "rb") as a:
                    want = a.read()
                try:
                    with open(os.path.join(args.out_dir, f), "rb") as b:
                        have = b.read()
                except OSError:
                    have = None
                if want != have:
                    stale.append(f)
            extra = sorted(
                f
                for f in os.listdir(args.out_dir)
                if f.endswith(".kmap") and f not in written
            )
            for f in stale:
                log(f"{f} is stale; run scripts/gen_keymaps.py")
            for f in extra:
                log(f"{f} is no longer generated; run scripts/gen_keymaps.py")
            return 2 if stale or extra else 0
    except GenError as e:
        log(str(e))
        return 1


if __name__ == "__main__":
    sys.exit(main())
