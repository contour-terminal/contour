#! /usr/bin/env python3
r"""Keeps recorded fixtures free of what names a person, their home, their machine's address or a credential.

Fixtures recorded from real tools -- a Claude Code session log, a forge CLI's JSON -- are scrubbed before they
are committed (scripts/scrub-session-log.py); this gate checks that the scrubbing held. Every file beneath the
fixture trees below is read -- every one of them must exist, and hold a file -- and a line fails on any of the
following, in the line as written and in the line with its JSON string escapes (`\/`, `\uXXXX`) decoded:

- any `@` (an e-mail address, a mention, an account);
- a UUID other than the scrubber's placeholders `00000000-0000-4000-8000-NNNNNNNNNNNN`, or 32 hexadecimal
  digits in a row (a UUID written without its dashes);
- a tool-use id other than the scrubber's placeholders `toolu_NNNNNNNNNNNNNNNNNNNNNNNN`;
- a home directory but the scrubbed `/home/user`: `/home/<name>`, `/Users/<name>`, `C:\Users\<name>` in
  either slash form, root's `/root`, and the forms Claude Code escapes into a project directory name
  (`-home-<name>-`, `-root-`);
- an IPv4 address, but loopback, `0.0.0.0` and the documentation ranges (RFC 5737);
- a token or key: `glpat-`, `ghp_`, `gho_`, `ghs_`, `ghu_`, `ghr_`, `github_pat_`, `ATATT`, `xoxb-`, `xoxp-`,
  `sk-ant-`, an AWS key id (`AKIA` and 16 more), a PEM private key, and `bearer ` in any case.

Every offending line is printed as file:line: reason. `--self-test` holds every rule to an offending and a
clean sample and needs no tree. Python rather than shell, so that ctest runs it on every platform.

It does not look for host names: one cannot be told from an ordinary dotted word without a list of them, and
the scrubber's allowlist of keys is what keeps them out.
"""

from __future__ import annotations

import argparse
import ipaddress
import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

# The trees holding recorded (or recorded-shaped) fixtures. A tree that is missing fails the gate: a moved tree
# would otherwise go unchecked without anyone noticing.
FIXTURE_TREES = (
    Path("src/contour/cli/testdata/agent-transcript"),
    Path("src/vtextension/contract/agent-transcript"),
    Path("src/contour/cli/testdata/agent-stats"),
    Path("src/vtextension/contract/agent-stats/format-1"),
    Path("src/vtextension/contract/agent-runs/format-1"),
    Path("extensions/testing/daemon-probe/testdata"),
)

UUID = re.compile(r"[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}")
PLACEHOLDER_UUID = re.compile(r"00000000-0000-4000-8000-[0-9]{12}")
TOOL_USE_ID = re.compile(r"toolu_[A-Za-z0-9]*")
PLACEHOLDER_TOOL_USE_ID = re.compile(r"toolu_[0-9]{24}")

# A name that is not the scrubbed `user`: what follows a home directory's parent.
NOT_USER = r"(?!user(?![A-Za-z0-9._-]))"

# One row per rule: what it is called in a finding, and the pattern a line must not hold.
RULES = (
    ("an @", re.compile(r"@")),
    ("a home directory other than /home/user", re.compile(r"/home/" + NOT_USER)),
    ("a macOS home directory", re.compile(r"/Users/" + NOT_USER, re.IGNORECASE)),
    ("a Windows home directory", re.compile(r"[A-Za-z]:(?:\\\\|\\|/)+Users(?:\\\\|\\|/)+" + NOT_USER, re.IGNORECASE)),
    ("an escaped home directory", re.compile(r"-(?:home|Users)-(?!user(?:-|$|[^A-Za-z0-9._]))", re.IGNORECASE)),
    ("root's home directory", re.compile(r"(?<![A-Za-z0-9._-])/root(?![A-Za-z0-9._-])|(?:^|[\\/\"\s])-root-")),
    ("a dashless UUID", re.compile(r"(?<![0-9A-Fa-f])[0-9A-Fa-f]{32}(?![0-9A-Fa-f])")),
    (
        "a token",
        re.compile(r"glpat-|gh[pousr]_|github_pat_|ATATT|xox[bp]-|sk-ant-|(?i:bearer )|AKIA[0-9A-Z]{16}"),
    ),
    ("a private key", re.compile(r"-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----")),
)


# A candidate IPv4 address, as dotted decimal not inside a longer run of digits and dots (a version such as
# 2.1.328.4.5); ipaddress decides whether it is one.
IPV4_CANDIDATE = re.compile(r"(?<![0-9.])((?:[0-9]{1,3}\.){3}[0-9]{1,3})(?![0-9.])")

# RFC 5737's documentation ranges, which name no one's machine.
DOCUMENTATION_NETWORKS = tuple(
    ipaddress.ip_network(network) for network in ("192.0.2.0/24", "198.51.100.0/24", "203.0.113.0/24")
)

# A JSON string escape that can spell a character a rule looks for: `\/` and `\uXXXX`.
JSON_ESCAPE = re.compile(r"\\(?:u([0-9A-Fa-f]{4})|/)")


def decoded(line: str) -> str:
    r"""Returns @p line with its JSON string escapes `\/` and `\uXXXX` decoded; other text as it is."""
    return JSON_ESCAPE.sub(lambda match: chr(int(match.group(1), 16)) if match.group(1) else "/", line)


def findings(line: str) -> list[str]:
    """Returns the reasons @p line, or its JSON-decoded form, may not be committed in a fixture; empty when it
    may."""
    forms = dict.fromkeys((line, decoded(line)))
    return list(dict.fromkeys(reason for form in forms for reason in form_findings(form)))


def names_a_machine(candidate: str) -> bool:
    """Tells whether @p candidate is an IPv4 address that may name someone's machine: not loopback, not the
    unspecified address, not in a documentation range. Dotted decimal that is no address names none; one
    whose octets carry leading zeros (010.1.2.3, which inet_aton reads as octal) is judged by its decimal
    reading rather than passed, since Python's ipaddress refuses that spelling outright."""
    octets = candidate.split(".")
    if len(octets) != 4 or not all(octet.isdigit() and int(octet) <= 255 for octet in octets):
        return False
    address = ipaddress.ip_address(".".join(str(int(octet)) for octet in octets))
    return not (
        address.is_loopback
        or address.is_unspecified
        or any(address in network for network in DOCUMENTATION_NETWORKS)
    )


def form_findings(line: str) -> list[str]:
    """Returns the reasons @p line, as it is, may not be committed in a fixture."""
    reasons = [name for name, pattern in RULES if pattern.search(line)]
    if any(names_a_machine(match.group(1)) for match in IPV4_CANDIDATE.finditer(line)):
        reasons.append("an IPv4 address")
    if any(not PLACEHOLDER_UUID.fullmatch(match.group(0)) for match in UUID.finditer(line)):
        reasons.append("a UUID that is not a placeholder")
    if any(not PLACEHOLDER_TOOL_USE_ID.fullmatch(match.group(0)) for match in TOOL_USE_ID.finditer(line)):
        reasons.append("a tool-use id that is not a placeholder")
    return reasons


def self_test() -> int:
    clean = (
        '{"sessionId":"00000000-0000-4000-8000-000000000001","cwd":"/home/user/proj"}',
        '{"cwd":"/home/user"}',
        "/home/user/proj/sub",
        '{"uuid":"00000000-0000-4000-8000-000000000012"}',
        '{"id":"toolu_000000000000000000000001"}',
        "plain text without anything personal",
        "/Users/user/proj and C:\\Users\\user\\proj and -home-user-proj",
        "a git object 4b825dc642cb6eb9a060e54bf8d69288fbee4904",
        "version 2.1.328 and 1.2.3.4.5, listening on 127.0.0.1 and 0.0.0.0, example 192.0.2.7",
        "127.1.2.3 and 198.51.100.200 and 203.0.113.9, and no address at all: 999.1.2.3",
        '{"cwd":"\\/home\\/user\\/proj"} /rooted /home/user/root -rooted-',
    )
    offending = (
        "someone@example.invalid",
        '{"uuid":"7da9cb6b-fec6-41fe-9c88-8a955b2975aa"}',
        "/home/alice/proj",
        "/home/username",
        "token glpat-x",
        "key sk-ant-x",
        "ghp_x gho_x github_pat_x",
        "ATATTx",
        "xoxb-x",
        "Authorization: Bearer x",
        "authorization: bearer x",
        '{"id":"toolu_01Qa7kf38XTBU4AajUeaQbUQ"}',
        "toolu_1",
        "/Users/alice/proj",
        "C:\\Users\\alice\\proj",
        "C:/Users/alice/proj",
        '"C:\\\\Users\\\\alice"',
        "projects/-home-alice-proj/",
        "projects/-Users-alice-proj/",
        "7da9cb6bfec641fe9c888a955b2975aa",
        "ghs_x",
        "ghu_x",
        "ghr_x",
        "github_pat_x",
        "AKIAABCDEFGHIJKLMNOP",
        "-----BEGIN OPENSSH PRIVATE KEY-----",
        "-----BEGIN PRIVATE KEY-----",
        '{"cwd":"\\/home\\/alice\\/proj"}',
        '"someone\\u0040example.invalid"',
        "/root/proj",
        '{"cwd":"/root"}',
        "projects/-root-proj/",
        "ssh to 10.1.2.3 or 93.184.216.34",
        "ping 010.001.002.003",
        "198.51.101.1 is next door to a documentation range",
    )
    failures = [line for line in clean if findings(line)]
    failures += [line for line in offending if not findings(line)]
    for line in failures:
        print(f"self-test: wrong verdict for: {line}", file=sys.stderr)
    return 1 if failures else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--self-test", action="store_true", help="check the rules against inline samples")
    args = parser.parse_args()
    if args.self_test:
        return self_test()

    failed = False
    scanned = 0
    for tree in FIXTURE_TREES:
        root = REPO_ROOT / tree
        if not root.is_dir():
            print(f"{tree.as_posix()}: the fixture tree is missing; update FIXTURE_TREES if it moved")
            failed = True
            continue
        for path in sorted(p for p in root.rglob("*") if p.is_file()):
            scanned += 1
            text = path.read_text(encoding="utf-8", errors="replace")
            for number, line in enumerate(text.splitlines(), 1):
                for reason in findings(line):
                    print(f"{path.relative_to(REPO_ROOT)}:{number}: {reason}")
                    failed = True
    if scanned == 0:
        print("check-fixture-privacy: no fixture file found; the gate would pass vacuously")
        return 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
