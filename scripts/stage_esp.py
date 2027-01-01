#!/usr/bin/env python3
"""Populate a staged tree -- the ESP, or the system volume's wasmos/ tree --
from a staging plan and write a stamp.

The plan is JSON written by the build generator:

    {"files":    [[dest, src], ...],   # copy src to <esp>/dest
     "trees":    [[dest, srcdir], ...],# replace <esp>/dest with a copy of srcdir
     "optional": [[dest, src], ...],   # copy src if it exists, else an empty file
     "dirs":     [dest, ...],          # directories that exist even when empty
     "remove":   [dest, ...]}          # files and trees the configuration turned off

Files are copied only when their content differs, so an unchanged tree keeps
its timestamps. An optional tree or package the configuration no longer stages
is named under "remove", which deletes it from an existing tree and tells the
test harness the configuration switched it off (switched_off_packages,
scripts/qemu_test_framework.py).

With --prune, every entry that is not in the plan is deleted, so the staged
tree holds exactly the plan. Both trees are staged that way
(scripts/system/BUILD.py esp): nothing but this script writes them -- the ESP
is attached read-only (`fat:`, docs/architecture/42-system-volumes-and-search-
paths.md, "Test Harness") -- and mkfs_wfs --populate copies all of wasmos/
into wasmos.img, so a file dropped from a plan must leave its tree.
"""

from __future__ import annotations

import argparse
import filecmp
import json
import shutil
import sys
from pathlib import Path


def copy_if_different(src: Path, dst: Path):
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists() and filecmp.cmp(src, dst, shallow=False):
        return
    shutil.copyfile(src, dst)


def prune(root: Path, plan: dict):
    """Delete every file and directory under `root` that the plan does not
    stage: a planned file, a file inside a planned tree, a planned directory
    or an ancestor of any of them is kept."""
    keep_files = {Path(d).as_posix() for d, _ in plan.get("files", [])}
    keep_files |= {Path(d).as_posix() for d, _ in plan.get("optional", [])}
    keep_trees = [Path(d).as_posix() for d, _ in plan.get("trees", [])]
    keep_dirs = {Path(d).as_posix() for d in plan.get("dirs", [])}
    for entry in [*keep_files, *keep_trees, *keep_dirs]:
        keep_dirs.update(p.as_posix() for p in Path(entry).parents if p != Path("."))
    # Deepest first, so a directory is visited after everything inside it.
    for path in sorted(root.rglob("*"), key=lambda p: len(p.parts), reverse=True):
        rel = path.relative_to(root).as_posix()
        if any(rel == t or rel.startswith(t + "/") for t in keep_trees):
            continue
        if path.is_dir() and not path.is_symlink():
            if rel not in keep_dirs:
                shutil.rmtree(path)
        elif rel not in keep_files:
            path.unlink()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--plan", type=Path, required=True)
    ap.add_argument("--esp", type=Path, required=True)
    ap.add_argument("--stamp", type=Path, required=True)
    ap.add_argument(
        "--prune",
        action="store_true",
        help="delete every entry the plan does not stage",
    )
    args = ap.parse_args()

    plan = json.loads(args.plan.read_text())
    esp = args.esp
    esp.mkdir(parents=True, exist_ok=True)
    for dest in plan.get("remove", []):
        target = esp / dest
        if target.is_dir():
            shutil.rmtree(target, ignore_errors=True)
        elif target.exists():
            target.unlink()
    for dest in plan.get("dirs", []):
        (esp / dest).mkdir(parents=True, exist_ok=True)
    for dest, src in plan.get("files", []):
        copy_if_different(Path(src), esp / dest)
    for dest, src in plan.get("trees", []):
        target = esp / dest
        shutil.rmtree(target, ignore_errors=True)
        shutil.copytree(src, target)
    for dest, src in plan.get("optional", []):
        if Path(src).is_file():
            copy_if_different(Path(src), esp / dest)
        else:
            (esp / dest).parent.mkdir(parents=True, exist_ok=True)
            (esp / dest).write_bytes(b"")
    if args.prune:
        prune(esp, plan)
    args.stamp.write_text("staged\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
