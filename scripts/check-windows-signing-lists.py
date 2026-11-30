#! /usr/bin/env python3
"""Keeps the Windows signing lists covering every executable of Contour's own that the packages ship.

Three files name the executables of a Windows package, and nothing at run time compares them: the package check's
$ShippedExecutables (scripts/check-windows-package.ps1), which every zip is held to; OwnBinaries in
scripts/windows-signing/signers.psd1, what a signer limited to the project's own binaries signs; and the pe-file
paths of the SignPath artifact configuration (src/contour/packaging/signpath/payload.xml), which the owner pastes into
SignPath. An executable shipped but in neither signing list would ship unsigned. Each shipped executable that is not a
third party's (THIRD_PARTY_EXECUTABLES) must be in OwnBinaries as bin/<name>, and the two signing lists must name the
same files. `--self-test` checks the parsing and the verdicts against inline fixtures and needs no tree.
"""

from __future__ import annotations

import argparse
import re
import sys
import xml.etree.ElementTree as ElementTree
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
PACKAGE_CHECK = Path("scripts/check-windows-package.ps1")
SIGNERS = Path("scripts/windows-signing/signers.psd1")
SIGNPATH_PAYLOAD = Path("src/contour/packaging/signpath/payload.xml")

# Shipped, but not ours to sign: Windows Terminal's OpenConsole.exe, which Microsoft signs.
THIRD_PARTY_EXECUTABLES = frozenset({"OpenConsole.exe"})

_SHIPPED = re.compile(r"^\$ShippedExecutables\s*=\s*(.+)$", re.MULTILINE)
_OWN_BINARIES = re.compile(r"^\s*OwnBinaries\s*=\s*@\(([^)]*)\)", re.MULTILINE)
_QUOTED = re.compile(r"'([^']*)'")
_SIGNPATH_NAMESPACE = "{http://signpath.io/artifact-configuration/v1}"


def shipped_executables(text: str) -> list[str]:
    """The names $ShippedExecutables lists in the package check's @p text."""
    match = _SHIPPED.search(text)
    if not match:
        raise ValueError(f"{PACKAGE_CHECK} assigns no $ShippedExecutables")
    return _QUOTED.findall(match.group(1))


def own_binaries(text: str) -> list[str]:
    """The paths OwnBinaries lists in the signers table's @p text."""
    match = _OWN_BINARIES.search(text)
    if not match:
        raise ValueError(f"{SIGNERS} has no OwnBinaries = @(...)")
    return _QUOTED.findall(match.group(1))


def signpath_files(text: str) -> list[str]:
    """The pe-file paths of the SignPath artifact configuration @p text."""
    root = ElementTree.fromstring(text)
    return [element.attrib["path"] for element in root.iter(f"{_SIGNPATH_NAMESPACE}pe-file")]


def problems(shipped: list[str], own: list[str], signpath: list[str]) -> list[str]:
    """What is wrong with the three lists: each a sentence; empty if they agree."""
    found: list[str] = []
    for name in shipped:
        if name not in THIRD_PARTY_EXECUTABLES and f"bin/{name}" not in own:
            found.append(f"{name} ships ({PACKAGE_CHECK}) but is not in OwnBinaries ({SIGNERS}) as bin/{name}")
    if sorted(own) != sorted(signpath):
        found.append(f"OwnBinaries ({SIGNERS}) lists {sorted(own)}, but {SIGNPATH_PAYLOAD} signs {sorted(signpath)}")
    return found


def self_test() -> int:
    package = "$ShippedExecutables = 'contour.exe', 'OpenConsole.exe', 'contour-extension-host.exe'\n"
    signers = "@{\n    # comment\n    OwnBinaries = @('bin/contour.exe', 'bin/contour-extension-host.exe')\n}\n"
    payload = (
        '<artifact-configuration xmlns="http://signpath.io/artifact-configuration/v1"><zip-file>'
        '<pe-file path="bin/contour.exe"><authenticode-sign/></pe-file>'
        '<pe-file path="bin/contour-extension-host.exe"><authenticode-sign/></pe-file>'
        "</zip-file></artifact-configuration>"
    )
    failures: list[str] = []
    shipped = shipped_executables(package)
    own = own_binaries(signers)
    signpath = signpath_files(payload)
    if shipped != ["contour.exe", "OpenConsole.exe", "contour-extension-host.exe"]:
        failures.append(f"parsed $ShippedExecutables as {shipped}")
    if own != ["bin/contour.exe", "bin/contour-extension-host.exe"]:
        failures.append(f"parsed OwnBinaries as {own}")
    if signpath != own:
        failures.append(f"parsed the SignPath payload as {signpath}")
    if problems(shipped, own, signpath):
        failures.append("agreeing lists were refused")
    if not problems(shipped, ["bin/contour.exe"], ["bin/contour.exe"]):
        failures.append("an unsigned shipped executable was accepted")
    if not problems(shipped, own, ["bin/contour.exe"]):
        failures.append("signing lists that disagree were accepted")
    if problems(["OpenConsole.exe"], [], []):
        failures.append("a third party's executable was asked to be signed")
    for failure in failures:
        print(f"self-test: {failure}", file=sys.stderr)
    return 1 if failures else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--self-test", action="store_true")
    if parser.parse_args().self_test:
        return self_test()

    found = problems(
        shipped_executables((REPO_ROOT / PACKAGE_CHECK).read_text(encoding="utf-8")),
        own_binaries((REPO_ROOT / SIGNERS).read_text(encoding="utf-8")),
        signpath_files((REPO_ROOT / SIGNPATH_PAYLOAD).read_text(encoding="utf-8")),
    )
    for problem in found:
        print(problem)
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
