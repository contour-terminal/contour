#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Prepares the folder of packages vcpkg built, so that CI can keep it from one run to the next.

vcpkg names each package archive after its ABI hash, which covers everything the build depended on: the port,
the triplet, the compiler, vcpkg's own scripts. A cache entry keyed by the manifest alone therefore goes
stale unnoticed: it is still found, holds nothing vcpkg can use, and is never replaced, because its key
exists already. So the key is made here, from the hashes of the packages in the folder:

    vcpkg-package-cache.py --archives <folder> --installed <vcpkg_installed> --prefix <key prefix>

Archives of packages that are not installed (those of an earlier compiler, from the restored entry) are
deleted, so that an entry holds one set. An installed package without an archive came from another binary cache
(the NuGet feed), which the next run can ask again. The key goes to the step output `key`, which is empty when
there is nothing to keep.
See docs/internals/build-times.md ("vcpkg's packages").
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import sys
import tempfile
from pathlib import Path

# A package's paragraph in vcpkg's status database names the archive it came from: `Abi: <SHA-256>`.
_ABI_FIELD = re.compile(r"^Abi: ([0-9a-f]{64})\s*$", re.MULTILINE)


def installed_abis(installed: Path) -> set[str]:
    """The ABI hashes of the packages in the @p installed tree."""
    database = installed / "vcpkg"
    # vcpkg writes each change to `updates` and merges them into `status` at its next start.
    files = [database / "status", *sorted((database / "updates").glob("*"))]
    return {abi for file in files if file.is_file() for abi in _ABI_FIELD.findall(file.read_text(encoding="utf-8"))}


def drop_unused(archives: Path, abis: set[str]) -> int:
    """Deletes every archive in @p archives that is not of @p abis; returns how many."""
    unused = [archive for archive in archives.rglob("*.zip") if archive.stem not in abis]
    for archive in unused:
        archive.unlink()
    return len(unused)


def cache_key(prefix: str, abis: set[str]) -> str:
    """The key of the entry that holds exactly the archives of @p abis."""
    return f"{prefix}-{hashlib.sha256(chr(10).join(sorted(abis)).encode()).hexdigest()}"


def prepare(archives: Path, installed: Path, prefix: str) -> str:
    """Reduces @p archives to the installed packages; returns the key to save it under, "" when none is left."""
    abis = installed_abis(installed)
    if not abis:
        print(f"::warning::{installed} names no installed vcpkg package; not keeping any")
        return ""
    dropped = drop_unused(archives, abis)
    kept = {archive.stem for archive in archives.rglob("*.zip")}
    key = cache_key(prefix, kept) if kept else ""
    print(f"vcpkg-package-cache: {len(abis)} packages installed, {len(kept)} archives kept, "
          f"{dropped} unused ones deleted; key: {key or 'none'}")
    return key


def self_test() -> int:
    old, zlib, png = "a" * 64, "b" * 64, "c" * 64
    failures: list[str] = []

    def expect(name: str, actual: object, expected: object) -> None:
        if actual != expected:
            failures.append(f"{name}: expected {expected!r}, got {actual!r}")

    with tempfile.TemporaryDirectory() as directory:
        archives, installed = Path(directory, "archives"), Path(directory, "vcpkg_installed")
        updates = installed / "vcpkg" / "updates"
        updates.mkdir(parents=True)

        def archive(abi: str) -> Path:
            file = archives / abi[:2] / f"{abi}.zip"
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(b"")
            return file

        stale = archive(old)
        expect("nothing installed: no key", prepare(archives, installed, "p"), "")
        expect("nothing installed: nothing deleted", stale.exists(), True)

        (installed / "vcpkg" / "status").write_text(f"Package: zlib\nAbi: {zlib}\nStatus: install ok installed\n")
        (updates / "00000000001").write_text(f"Package: libpng\nAbi: {png}\nStatus: install ok installed\n")
        expect("status and updates are both read", installed_abis(installed), {zlib, png})

        expect("no archive of an installed package: no key", prepare(archives, installed, "p"), "")
        expect("an unused archive is deleted", stale.exists(), False)
        archive(zlib)
        expect("a part of the packages is kept too", prepare(archives, installed, "p"), cache_key("p", {zlib}))
        archive(png)
        key = prepare(archives, installed, "p")
        expect("the key depends on the set alone", key, cache_key("p", {png, zlib}))
        expect("another set, another key", key == cache_key("p", {png, old}), False)
        expect("installed ones stay", len(list(archives.rglob("*.zip"))), 2)

    for failure in failures:
        print(f"vcpkg-package-cache self-test: FAILED: {failure}", file=sys.stderr)
    if failures:
        return 1
    print("vcpkg-package-cache self-test: OK.")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--self-test", action="store_true", help="check the rules against a temporary tree")
    parser.add_argument("--archives", type=Path, help="the folder vcpkg keeps its package archives in")
    parser.add_argument("--installed", type=Path, help="the vcpkg_installed directory of the build")
    parser.add_argument("--prefix", help="what the cache key starts with")
    arguments = parser.parse_args()
    if arguments.self_test:
        return self_test()
    if not arguments.archives or not arguments.installed or not arguments.prefix:
        parser.error("--archives, --installed and --prefix are required")
    key = prepare(arguments.archives, arguments.installed, arguments.prefix)
    if output := os.environ.get("GITHUB_OUTPUT"):
        with open(output, "a", encoding="utf-8") as file:
            file.write(f"key={key}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
