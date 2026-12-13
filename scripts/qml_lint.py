"""Shared by the QML lint gates (check-qml-colors.py, -sizes.py, -fonts.py): what they scan, one
comment/string scanner, and the self-test runner."""

from __future__ import annotations

import sys
from collections.abc import Callable, Iterator, Sequence
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SCAN_ROOTS = (Path("src/contour/qml"), Path("src/contour/styles"))


def iter_qml_files() -> Iterator[tuple[str, Path]]:
    """Yields (repository-relative posix path, path) for every scanned .qml file, in a stable order."""
    for root in SCAN_ROOTS:
        for path in sorted((REPO_ROOT / root).rglob("*.qml")):
            yield path.relative_to(REPO_ROOT).as_posix(), path


def run_self_test(name: str, cases: Sequence[tuple[str, bool, str]], flags: Callable[[str], bool]) -> int:
    """Checks each (source, expected, description) case: whether flags(source) is expected.

    Prints each failure and a summary under the gate's name; returns the process exit code.
    """
    failures = [description for source, expected, description in cases if flags(source) != expected]
    for description in failures:
        print(f"{name} self-test: FAILED: {description}", file=sys.stderr)
    if failures:
        print(f"{name} self-test: {len(failures)} case(s) failed.", file=sys.stderr)
        return 1
    print(f"{name} self-test: {len(cases)} cases OK.")
    return 0


def code_lines(text: str) -> list[str]:
    """Returns text's lines with comments blanked out and string literals kept.

    A scanner rather than a regex because `//` inside a string ("https://...") is not a comment and a
    quote inside a comment does not open a string. Block comments carry across lines.
    """
    result: list[str] = []
    in_block = False
    for line in text.splitlines():
        out: list[str] = []
        quote = ""
        index = 0
        while index < len(line):
            char = line[index]
            pair = line[index : index + 2]
            if in_block:
                if pair == "*/":
                    in_block = False
                    index += 2
                else:
                    index += 1
            elif quote:
                out.append(char)
                if char == "\\" and index + 1 < len(line):
                    out.append(line[index + 1])
                    index += 2
                    continue
                if char == quote:
                    quote = ""
                index += 1
            elif pair == "//":
                break
            elif pair == "/*":
                in_block = True
                index += 2
            else:
                if char in "\"'":
                    quote = char
                out.append(char)
                index += 1
        result.append("".join(out))
    return result
