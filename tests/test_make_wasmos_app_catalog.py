"""The packer's app catalog (make_wasmos_app --catalog).

The build ships a signed catalog of the packages it installs in the app
registry's search path, so the registry can list them at boot without reading
or verifying each (docs/architecture/23-cli-and-user-space.md, "App Registry").
The container and the payload are src/drivers/include/wasmos_signed_file_format.h;
docs/architecture/13-runtime-and-packaging.md ("Signed Files") is the contract.

Each entry carries the trust the kernel will give the package, decided with the
system key and exactly the --key keys: SYSTEM, PUBLISHER, UNSIGNED or INVALID
(altered, or signed by a key the build does not install). Its prefix is the
package's bytes through the end of its asset table, none for a package without
assets. The catalog is signed with the system seed, and the same inputs give the
same bytes whatever order they are named in.
"""

import base64
import hashlib
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

from scripts.qemu_test_framework import default_host_tool_path

TRUST = {0: "unsigned", 1: "system", 2: "publisher", 3: "invalid"}
# wasmos_signed_file_header_t and wasmos_app_catalog_header_t / _entry_t.
FILE_HEADER = "<8sHHIII"
CATALOG_HEADER = "<IIII"
ENTRY = "<HHII16sI"
SIG_HEAD = 20
ED25519_SIG = 64
# wasmos_app_header_t up to asset_size (see test_make_wasmos_app_manifest.py).
WAP_HEADER = "<8sHHIIIIIIII8sIIIII"

APP = """\
version = 1
[package]
name = "{name}"
entry = "main"
kind = "app"

[app]
display_name = "{name}"
icon = "ic/i.svg"

[[app.launcher]]
args = []
"""
PLAIN = """\
version = 1
[package]
name = "{name}"
entry = "main"
kind = "app"
"""
ICON = (
    b'<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24">'
    b'<path d="M4 4h16v16H4z" fill="#000"/></svg>'
)


def parse(data: bytes) -> dict:
    magic, version, header_size, kind, payload_size, sig_size = struct.unpack_from(
        FILE_HEADER, data, 0
    )
    assert header_size == struct.calcsize(FILE_HEADER)
    assert header_size + payload_size + sig_size == len(data)
    payload = data[header_size : header_size + payload_size]
    record = data[header_size + payload_size :]
    cversion, dir_count, entry_count, reserved = struct.unpack_from(
        CATALOG_HEADER, payload, 0
    )
    off = struct.calcsize(CATALOG_HEADER)
    dirs = []
    for _ in range(dir_count):
        (n,) = struct.unpack_from("<H", payload, off)
        dirs.append(payload[off + 2 : off + 2 + n].decode())
        off += 2 + n
    entries = []
    for _ in range(entry_count):
        path_len, res, size, trust, key_id, prefix_len = struct.unpack_from(
            ENTRY, payload, off
        )
        off += struct.calcsize(ENTRY)
        path = payload[off : off + path_len].decode()
        off += path_len
        prefix = payload[off : off + prefix_len]
        off += prefix_len
        entries.append(
            {
                "path": path,
                "size": size,
                "trust": TRUST[trust],
                "key_id": key_id,
                "prefix": prefix,
                "reserved": res,
            }
        )
    assert off == len(payload), "bytes after the last entry"
    alg, sig_len = struct.unpack_from("<HH", record, 0)
    return {
        "magic": magic,
        "version": version,
        "kind": kind,
        "catalog_version": cversion,
        "reserved": reserved,
        "dirs": dirs,
        "entries": entries,
        "sig_alg": alg,
        "sig_len": sig_len,
        "sig_key_id": record[4:SIG_HEAD],
        "sig_size": sig_size,
    }


def pem_key_id(pem: bytes) -> bytes:
    body = b"".join(
        line for line in pem.splitlines() if line and not line.startswith(b"-----")
    )
    return hashlib.blake2b(base64.b64decode(body), digest_size=32).digest()[:16]


class MakeWasmosAppCatalogTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.packer = Path(default_host_tool_path("make_wasmos_app"))
        if not cls.packer.exists():
            raise AssertionError(f"{cls.packer} must exist")
        cls._td = tempfile.TemporaryDirectory()
        td = cls.td = Path(cls._td.name)
        (td / "ic").mkdir()
        (td / "ic" / "i.svg").write_bytes(ICON)
        (td / "m.wasm").write_bytes(b"\x00asm\x01\x00\x00\x00")
        for name, byte in (("system", "11"), ("apps", "22"), ("stranger", "33")):
            (td / f"{name}.hex").write_text(byte * 32 + "\n")
            cls.run_packer(
                "--pubkey-pem", str(td / f"{name}.hex"), str(td / f"{name}.pem")
            )
        cls.run_packer("--genkey-rsa", "2048", str(td / "rsa.key"))
        cls.run_packer("--rsa-pubkey-pem", str(td / "rsa.key"), str(td / "rsa.pem"))
        cls.pkg("sys_app", APP, "--sign", td / "system.hex")
        cls.pkg("sys_plain", PLAIN, "--sign", td / "system.hex")
        cls.pkg("pub_app", APP, "--sign", td / "apps.hex")
        cls.pkg("rsa_app", APP, "--sign-rsa", td / "rsa.key")
        cls.pkg("unsigned_app", APP)
        cls.pkg("stranger_app", APP, "--sign", td / "stranger.hex")
        cls.pkg("altered_app", APP, "--sign", td / "system.hex")
        altered = bytearray((td / "altered_app.wap").read_bytes())
        altered[struct.calcsize(WAP_HEADER) + 1] ^= 0x01  # the name, signed
        (td / "altered_app.wap").write_bytes(bytes(altered))
        cls.names = [
            "sys_app",
            "sys_plain",
            "pub_app",
            "rsa_app",
            "unsigned_app",
            "stranger_app",
            "altered_app",
        ]

    @classmethod
    def tearDownClass(cls):
        cls._td.cleanup()

    @classmethod
    def run_packer(cls, *args, check=True):
        result = subprocess.run(
            [str(cls.packer), *map(str, args)], capture_output=True, text=True
        )
        if check and result.returncode != 0:
            raise AssertionError(f"make_wasmos_app {args}: {result.stderr}")
        return result

    @classmethod
    def pkg(cls, name, manifest, *sign):
        meta = cls.td / f"{name}.metadata"
        meta.write_text(manifest.format(name=name))
        cls.run_packer(
            "--manifest",
            meta,
            "--in",
            cls.td / "m.wasm",
            "--out",
            cls.td / f"{name}.wap",
            *sign,
        )

    def catalog(self, names, out="apps.catalog", keys=("apps.pem", "rsa.pem")):
        args = ["--catalog", "--sign", self.td / "system.hex", "--out", self.td / out]
        args += ["--dir", "/wasmos/examples", "--dir", "/wasmos/apps"]
        for k in keys:
            args += ["--key", self.td / k]
        for n in names:
            args += ["--entry", f"/wasmos/examples/{n}.wap={self.td / (n + '.wap')}"]
        self.run_packer(*args)
        return (self.td / out).read_bytes()

    def test_each_package_has_the_trust_the_kernel_gives_it(self):
        cat = parse(self.catalog(self.names))
        trust = {Path(e["path"]).stem: e["trust"] for e in cat["entries"]}
        self.assertEqual(
            trust,
            {
                "sys_app": "system",
                "sys_plain": "system",
                "pub_app": "publisher",
                "rsa_app": "publisher",
                "unsigned_app": "unsigned",
                "stranger_app": "invalid",
                "altered_app": "invalid",
            },
        )
        # A key the build does not install verifies nothing.
        no_keys = parse(self.catalog(["pub_app", "rsa_app"], "nokeys.catalog", ()))
        self.assertEqual(
            [e["trust"] for e in no_keys["entries"]], ["invalid", "invalid"]
        )

    def test_entries_carry_size_key_id_and_the_listing_prefix(self):
        cat = parse(self.catalog(self.names))
        by_name = {Path(e["path"]).stem: e for e in cat["entries"]}
        for name in self.names:
            e = by_name[name]
            wap = (self.td / f"{name}.wap").read_bytes()
            hdr = struct.unpack_from(WAP_HEADER, wap, 0)
            sig_size, asset_count, asset_offset, asset_size = hdr[13:17]
            self.assertEqual(e["path"], f"/wasmos/examples/{name}.wap")
            self.assertEqual(e["size"], len(wap), name)
            self.assertEqual(e["reserved"], 0)
            if asset_count:
                self.assertEqual(e["prefix"], wap[: asset_offset + asset_size], name)
            else:
                self.assertEqual(e["prefix"], b"", f"{name} has no assets")
            if sig_size:
                self.assertEqual(e["key_id"], wap[len(wap) - sig_size + 4 :][:16])
            else:
                self.assertEqual(e["key_id"], bytes(16))
        self.assertEqual(
            by_name["pub_app"]["key_id"],
            pem_key_id((self.td / "apps.pem").read_bytes()),
        )

    def test_the_catalog_is_a_system_signed_app_catalog(self):
        cat = parse(self.catalog(self.names))
        self.assertEqual(cat["magic"], b"WASMOSSF")
        self.assertEqual((cat["version"], cat["kind"]), (1, 1))
        self.assertEqual((cat["catalog_version"], cat["reserved"]), (1, 0))
        self.assertEqual(cat["dirs"], ["/wasmos/apps", "/wasmos/examples"])
        self.assertEqual((cat["sig_alg"], cat["sig_len"]), (1, ED25519_SIG))
        self.assertEqual(cat["sig_size"], SIG_HEAD + ED25519_SIG)
        self.assertEqual(
            cat["sig_key_id"], pem_key_id((self.td / "system.pem").read_bytes())
        )
        paths = [e["path"] for e in cat["entries"]]
        self.assertEqual(paths, sorted(paths))

    def test_the_same_inputs_give_the_same_bytes(self):
        first = self.catalog(self.names, "a.catalog")
        second = self.catalog(list(reversed(self.names)), "b.catalog")
        self.assertEqual(first, second)

    def test_an_entry_outside_the_directories_is_refused(self):
        result = self.run_packer(
            "--catalog",
            "--sign",
            self.td / "system.hex",
            "--out",
            self.td / "bad.catalog",
            "--dir",
            "/wasmos/apps",
            "--entry",
            f"/wasmos/examples/sys_app.wap={self.td / 'sys_app.wap'}",
            check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("lies in no --dir", result.stderr)
        self.assertFalse((self.td / "bad.catalog").exists())


if __name__ == "__main__":
    unittest.main()
