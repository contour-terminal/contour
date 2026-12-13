#! /usr/bin/env python3
"""Keeps font family literals out of the chrome QML: a face comes from chromeStyle.type or the session.

A family named in QML is a family the platform may not have. "monospace" in particular resolves only
through fontconfig: macOS and Windows substitute a proportional face of their own. The chrome's faces
are published by UiStyleProvider (`chromeStyle.type`, whose `monospace` and `monospaceFootnote` are the
platform's fixed font, QFontDatabase::systemFont(FixedFont)), and a pane's own text uses the session's
font family. This gate fails on, in src/contour/qml/**/*.qml and src/contour/styles/**/*.qml, outside
comments:

1. A non-empty string literal assigned to a family: `family: "…"`, `font.family: "…"`, `lineFamily: "…"`.
2. A CSS generic family name as a string literal anywhere ("monospace", "sans-serif", "serif"), which
   catches the fallback arm of a ternary.

`--self-test` checks the scanner against inline samples and needs no tree. Python rather than shell, so
that ctest runs it on every platform.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

# Python puts this script's directory first on sys.path, so the shared helper imports as a sibling.
from qml_lint import code_lines

REPO_ROOT = Path(__file__).resolve().parent.parent
SCAN_ROOTS = (Path("src/contour/qml"), Path("src/contour/styles"))

FAMILY_ASSIGNMENT = re.compile(r"""\b\w*[Ff]amily\s*:\s*(?:"[^"]|'[^'])""")
GENERIC_FAMILY = re.compile(r"""["'](?:monospace|sans-serif|serif)["']""", re.IGNORECASE)


def offences(text: str) -> list[tuple[int, str]]:
    """Returns (1-based line number, original line) for every font family literal in code."""
    originals = text.splitlines()
    return [
        (number, originals[number - 1])
        for number, code in enumerate(code_lines(text), start=1)
        if FAMILY_ASSIGNMENT.search(code) or GENERIC_FAMILY.search(code)
    ]


def check_tree() -> int:
    failures = 0
    for root in SCAN_ROOTS:
        for path in sorted((REPO_ROOT / root).rglob("*.qml")):
            relative = path.relative_to(REPO_ROOT).as_posix()
            for number, line in offences(path.read_text(encoding="utf-8")):
                failures += 1
                print(f"{relative}:{number}: font family literal: {line.strip()}")
    if failures:
        print(
            f"check-qml-fonts: {failures} font family literal(s). Take the face from chromeStyle.type "
            "(UiStyleProvider) or the session; see scripts/check-qml-fonts.py.",
            file=sys.stderr,
        )
        return 1
    print("check-qml-fonts: no font family literals.")
    return 0


def self_test() -> int:
    cases: list[tuple[str, bool, str]] = [
        ('font.family: "monospace"', True, "dotted family literal"),
        ("font { family: 'Menlo' }", True, "grouped family literal, single quotes"),
        ('font: Qt.font({ family: "monospace", pixelSize: 12 })', True, "Qt.font family literal"),
        ('property string lineFamily: "monospace"', True, "family property declaration"),
        ('lineFamily: s.fontFamily ? s.fontFamily : "monospace"', True, "generic family as a fallback"),
        ('x: "Sans-Serif"', True, "generic family, any case"),
        ("font.family: chromeStyle.type.monospace.family", False, "family from a token"),
        ("font: chromeStyle.type.monospaceFootnote", False, "font token"),
        ("lineFamily: header.session.fontFamily", False, "family from the session"),
        ('property string fontFamily: ""', False, "an empty family is no face"),
        ('// font.family: "monospace"', False, "family in a comment"),
        ('text: qsTr("a monospace face")', False, "the word inside a longer string"),
    ]
    failures = [description for source, expected, description in cases if bool(offences(source)) != expected]
    for description in failures:
        print(f"check-qml-fonts self-test: FAILED: {description}", file=sys.stderr)
    if failures:
        print(f"check-qml-fonts self-test: {len(failures)} case(s) failed.", file=sys.stderr)
        return 1
    print(f"check-qml-fonts self-test: {len(cases)} cases OK.")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--self-test", action="store_true", help="check the scanner against inline samples")
    arguments = parser.parse_args()
    return self_test() if arguments.self_test else check_tree()


if __name__ == "__main__":
    sys.exit(main())
