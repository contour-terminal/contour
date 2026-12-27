#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fetches a source archive of gitlab.freedesktop.org for vcpkg, by git instead of from its archive URL.

The Windows and macOS CI jobs build freetype, cairo, fontconfig and pixman from source whenever the binary cache lacks
them, and that host's archive URLs refuse CI runners at times: with HTTP 429, or with a page that is not the
archive. GitLab makes such an archive with `git archive` and `gzip -n`, so the same bytes can be made from a
clone of the tag, taken from that host or from a mirror.

vcpkg calls this through an `x-script` asset source, before it downloads anything itself:

    fetch-gitlab-archive.py <url> <sha512> <destination>

No source is trusted: an archive whose SHA-512 is not the one the vcpkg port pins is discarded. For any other
URL, or when no source has the archive, the exit status is 1 and vcpkg downloads the original URL.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shlex
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

_HOST = "https://gitlab.freedesktop.org"

#: Other places that hold a project's tags, tried after the host itself.
_MIRRORS = {
    "freetype/freetype": ("https://github.com/freetype/freetype.git",),
}

_CLONE_TIMEOUT_SECONDS = 120

_ARCHIVE_URL = re.compile(
    re.escape(_HOST) + r"/+(?P<project>[\w.-]+/[\w.-]+)/-/archive/(?P<ref>\w[\w.-]*)/(?P<name>\w[\w.-]*)\.tar\.gz"
)


@dataclass(frozen=True)
class Archive:
    """What an archive URL of the host names."""

    project: str
    ref: str
    #: The directory every path in the archive starts with.
    name: str


def parse(url: str) -> Archive | None:
    """The archive @p url names, or None when it is not an archive URL of the host."""
    match = _ARCHIVE_URL.fullmatch(url)
    return Archive(**match.groupdict()) if match else None


def sources(archive: Archive) -> tuple[str, ...]:
    """The repositories to take @p archive from, in the order to try them."""
    return (f"{_HOST}/{archive.project}.git", *_MIRRORS.get(archive.project, ()))


def make(git: str, gzip: str, repository: str, archive: Archive) -> bytes:
    """The archive as GitLab makes it, from a clone of the tag in @p repository."""
    environment = os.environ | {"GIT_TERMINAL_PROMPT": "0"}
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        clone = str(Path(directory) / "clone.git")
        subprocess.run(
            [git, "clone", "--quiet", "--bare", "--depth=1", f"--branch={archive.ref}", repository, clone],
            check=True, env=environment, timeout=_CLONE_TIMEOUT_SECONDS,
        )
        # Git for Windows converts line endings unless told not to, in an archive too. GNU gzip,
        # because git's own compressor and macOS's gzip compress to different bytes.
        settings = ("core.autocrlf=false", "core.eol=lf", f"tar.tar.gz.command={shlex.quote(gzip)} -cn")
        return subprocess.run(
            [git, f"--git-dir={clone}", *(word for setting in settings for word in ("-c", setting)),
             "archive", "--format=tar.gz", f"--prefix={archive.name}/", archive.ref],
            check=True, env=environment, stdout=subprocess.PIPE,
        ).stdout


def fetch(git: str, gzip: str, archive: Archive, sha512: str) -> bytes | None:
    """The archive with that SHA-512 from the first source that has it, or None."""
    for repository in sources(archive):
        try:
            content = make(git, gzip, repository, archive)
        except (OSError, subprocess.SubprocessError) as error:
            print(f"{repository}: {error}", file=sys.stderr)
            continue
        actual = hashlib.sha512(content).hexdigest()
        if actual == sha512.lower():
            print(f"{archive.name}: made from {repository}")
            return content
        print(f"{repository}: the archive has SHA-512 {actual}, not {sha512}", file=sys.stderr)
    return None


def self_test() -> int:
    """Checks the URL parsing and, against a repository made here, that only the pinned bytes are accepted."""
    base = f"{_HOST}//freetype/freetype/-/archive/VER-2-13-3/freetype-VER-2-13-3.tar.gz"
    freetype = Archive("freetype/freetype", "VER-2-13-3", "freetype-VER-2-13-3")
    assert parse(base) == freetype
    assert parse("https://github.com/madler/zlib/archive/v1.3.1.tar.gz") is None
    assert parse(base + "?x=1") is None
    assert parse(f"{_HOST}/a/b/-/archive/--output/b.tar.gz") is None
    assert len(sources(freetype)) == 2

    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        identity = ("-c", "user.name=t", "-c", "user.email=t@example.org", "-c", "commit.gpgsign=false")
        repository = str(Path(directory) / "source")
        subprocess.run(["git", "init", "--quiet", repository], check=True)
        (Path(repository) / "file").write_bytes(b"one\ntwo\n")
        for command in (("add", "file"), (*identity, "commit", "--quiet", "-m", "t"), ("tag", "v1")):
            subprocess.run(["git", "-C", repository, "-c", "core.autocrlf=false", *command], check=True)
        archive = Archive("none/none", "v1", "none-v1")
        content = make("git", "gzip", Path(repository).as_uri(), archive)
        assert content == make("git", "gzip", Path(repository).as_uri(), archive), "the archive is not reproducible"

        globals()["sources"] = lambda _: ((Path(directory) / "absent").as_uri(), Path(repository).as_uri())
        assert fetch("git", "gzip", archive, hashlib.sha512(content).hexdigest()) == content
        assert fetch("git", "gzip", archive, "0" * 128) is None
    print("fetch-gitlab-archive: self-test OK")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Fetch a gitlab.freedesktop.org source archive by git.")
    parser.add_argument("--git", default="git", help="the git to run")
    parser.add_argument("--gzip", default="gzip", help="the GNU gzip git is to run")
    parser.add_argument("--self-test", action="store_true", help="test this script and exit")
    parser.add_argument("url", nargs="?")
    parser.add_argument("sha512", nargs="?")
    parser.add_argument("destination", nargs="?", type=Path)
    arguments = parser.parse_args()
    if arguments.self_test:
        return self_test()
    if arguments.destination is None:
        parser.error("url, sha512 and destination are required")

    archive = parse(arguments.url)
    content = fetch(arguments.git, arguments.gzip, archive, arguments.sha512) if archive else None
    if content is None:
        return 1
    arguments.destination.write_bytes(content)
    return 0


if __name__ == "__main__":
    sys.exit(main())
