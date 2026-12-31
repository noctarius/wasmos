"""The fixed-capacity table check of the `lint` gate (scripts/lint_fixed_tables.py).

The check finds every C and Zig array declaration under src/ whose
size names a capacity constant (an identifier with a MAX, CAP, LIMIT, SLOTS or
COUNT word) or is a bare integer greater than 1. Each finding must be in
exactly one of two lists: the allowlist, whose entries name the authority that
fixes the size, and the known offenders, whose entries name the issue that
replaces the table. It fails on a finding in neither list, on an entry in both,
on an entry without its authority or issue, and on an entry that matches
nothing, so the offender list only shrinks. Each case builds a small tree in a
temporary directory; nothing here reads the repository's sources.
"""

import contextlib
import io
import os
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

from scripts import lint_fixed_tables as lint

C_SOURCE = """\
#define FOO_CAP 16
#define MAX_DISKS 4
#define NAME_LEN 32
static int g_table[FOO_CAP];          /* capacity constant */
static int g_disks[MAX_DISKS];        /* capacity constant, word first */
static char x[8];                     /* bare integer */
static char g_name[NAME_LEN];         /* another name: not a capacity */
static char one[1];                   /* a single element */
static int g_grid[2 * 4];             /* integer arithmetic */
/* static int g_commented[FOO_CAP]; */
static const char *s = "ignored[FOO_CAP]";
int read_slot(int i) { return g_table[8] + x[i] + (int)sizeof(char[4]); }
"""

ZIG_SOURCE = """\
const MAX = 8;
const max_clients = 3;
var g_slots: [MAX]u32 = undefined;
var g_clients: [max_clients]u8 = undefined;
var g_bytes: [4096]u8 = undefined;
const names = [_][]const u8{ "a", "b" };
fn take(s: []const u8, p: [*]u8) u8 {
    return s[8] + p[0];
}
// var g_commented: [MAX]u8 = undefined;
"""


class Tree:
    """A source tree and its two lists in a temporary directory."""

    def __init__(self, files, allowlist="", offenders=""):
        self.dir = tempfile.TemporaryDirectory()
        self.root = self.dir.name
        for rel, text in files.items():
            path = os.path.join(self.root, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as fh:
                fh.write(text)
        self.allowlist = os.path.join(self.root, "allow.txt")
        self.offenders = os.path.join(self.root, "known.txt")
        with open(self.allowlist, "w", encoding="utf-8") as fh:
            fh.write(allowlist)
        with open(self.offenders, "w", encoding="utf-8") as fh:
            fh.write(offenders)

    def run(self, *extra):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            code = lint.main(
                [
                    "--root",
                    self.root,
                    "--allowlist",
                    self.allowlist,
                    "--offenders",
                    self.offenders,
                    *extra,
                ]
            )
        return code, out.getvalue()

    def close(self):
        self.dir.cleanup()


class FindingsTest(unittest.TestCase):
    def listed(self, files):
        tree = Tree(files)
        self.addCleanup(tree.close)
        code, out = tree.run("--list")
        self.assertEqual(code, 0)
        return set(out.splitlines())

    def test_c_capacity_constants_and_bare_integers_are_found(self):
        found = self.listed({"src/a.c": C_SOURCE})
        self.assertEqual(
            found,
            {
                "src/a.c g_table [FOO_CAP]",
                "src/a.c g_disks [MAX_DISKS]",
                "src/a.c x [8]",
                "src/a.c g_grid [2*4]",
            },
        )

    def test_zig_capacity_constants_and_bare_integers_are_found(self):
        found = self.listed({"src/a.zig": ZIG_SOURCE})
        self.assertEqual(
            found,
            {
                "src/a.zig g_slots [MAX]",
                "src/a.zig g_clients [max_clients]",
                "src/a.zig g_bytes [4096]",
            },
        )

    def test_only_src_is_scanned(self):
        found = self.listed(
            {
                "src/drv/d.c": "static int w[8];\n",
                "tests/unit/t.c": "static int x[8];\n",
                "libs/dep/d.c": "static int y[8];\n",
                "src/a.txt": "static int z[8];\n",
            }
        )
        self.assertEqual(found, {"src/drv/d.c w [8]"})


class GateTest(unittest.TestCase):
    def tree(self, allowlist="", offenders=""):
        tree = Tree(
            {"src/a.c": C_SOURCE, "src/a.zig": ZIG_SOURCE}, allowlist, offenders
        )
        self.addCleanup(tree.close)
        return tree

    ALLOW = (
        "src/a.c g_grid [2 * 4] spec: a 2x4 grid, the layout it mirrors\n"
        "src/a.zig g_bytes [4096] format: one 4 KiB page\n"
    )
    KNOWN = (
        "# known offenders\n"
        "src/a.c g_table [FOO_CAP] #1\n"
        "src/a.c g_disks [MAX_DISKS] #1\n"
        "src/a.c x [8] #2\n"
        "src/a.zig g_slots [MAX] #2\n"
        "src/a.zig g_clients [max_clients] #2\n"
    )

    def test_every_finding_listed_passes(self):
        code, out = self.tree(self.ALLOW, self.KNOWN).run()
        self.assertEqual(code, 0, out)
        self.assertIn("7 declaration(s), all listed", out)

    def test_an_unlisted_finding_fails_and_names_its_line(self):
        known = self.KNOWN.replace("src/a.zig g_slots [MAX] #2\n", "")
        code, out = self.tree(self.ALLOW, known).run()
        self.assertEqual(code, 1)
        self.assertIn("src/a.zig:3: fixed-capacity array 'g_slots' [MAX]", out)

    def test_a_stale_known_offender_fails(self):
        known = self.KNOWN + "src/a.c g_gone [GONE_MAX] #3\n"
        code, out = self.tree(self.ALLOW, known).run()
        self.assertEqual(code, 1)
        self.assertIn("'src/a.c g_gone [GONE_MAX]' matches nothing", out)

    def test_a_stale_allowlist_entry_fails(self):
        allow = self.ALLOW + "src/b.c y [16] spec: none\n"
        code, out = self.tree(allow, self.KNOWN).run()
        self.assertEqual(code, 1)
        self.assertIn("'src/b.c y [16]' matches nothing", out)

    def test_a_known_offender_without_an_issue_fails(self):
        known = self.KNOWN.replace("src/a.c x [8] #2", "src/a.c x [8] someday")
        code, out = self.tree(self.ALLOW, known).run()
        self.assertEqual(code, 1)
        self.assertIn("entry names no issue", out)

    def test_an_allowlist_entry_without_an_authority_fails(self):
        allow = self.ALLOW.replace(" format: one 4 KiB page", "")
        code, out = self.tree(allow, self.KNOWN).run()
        self.assertEqual(code, 1)
        self.assertIn("entry names no authority", out)

    def test_an_entry_in_both_lists_fails(self):
        known = self.KNOWN + "src/a.c g_grid [2*4] #4\n"
        code, out = self.tree(self.ALLOW, known).run()
        self.assertEqual(code, 1)
        self.assertIn("also in the allowlist", out)

    def test_a_malformed_entry_fails(self):
        code, out = self.tree(self.ALLOW, self.KNOWN + "src/a.c\n").run()
        self.assertEqual(code, 1)
        self.assertIn("not 'path name [size] reason'", out)


if __name__ == "__main__":
    unittest.main()
