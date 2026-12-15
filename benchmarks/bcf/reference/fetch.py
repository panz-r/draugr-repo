#!/usr/bin/env python3
"""Fetch and verify the pinned BreadcrumbFilter benchmark dependency.

This helper is invoked only by the explicit reference-benchmark CMake option.
Ordinary builds and CI never run it.  The checkout is generated input: it lives
under an ignored source-tree directory and must remain pristine so the report
manifest identifies the exact upstream artifact.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import tempfile
from pathlib import Path


REFERENCE_REPOSITORY = "https://github.com/saltsystemslab/BreadcrumbFilter.git"
REFERENCE_REVISION = "01e651db5bfd8478c28be62247bb58d7b82386c6"


def git(directory: Path, *arguments: str, capture: bool = False) -> str:
    environment = os.environ.copy()
    environment["GIT_TERMINAL_PROMPT"] = "0"
    completed = subprocess.run(
        ["git", *arguments],
        cwd=directory,
        env=environment,
        check=True,
        text=True,
        stdout=subprocess.PIPE if capture else None,
    )
    # Preserve leading bytes: `git submodule status` uses the first byte as a
    # state marker. Only the command's trailing line terminators are framing.
    return completed.stdout.rstrip("\r\n") if capture else ""


def verify_checkout(destination: Path, revision: str) -> None:
    if not (destination / ".git").is_dir():
        raise RuntimeError(f"{destination} is not a Git checkout")
    actual = git(destination, "rev-parse", "HEAD", capture=True)
    if actual != revision:
        raise RuntimeError(
            f"reference checkout is {actual}; expected pinned revision {revision}"
        )
    if git(destination, "status", "--porcelain", capture=True):
        raise RuntimeError(f"reference checkout is not clean: {destination}")
    submodules = git(destination, "submodule", "status", "--recursive", capture=True)
    invalid = [line for line in submodules.splitlines() if line and line[0] != " "]
    if invalid:
        raise RuntimeError(
            "reference checkout has uninitialized or modified submodules:\n"
            + "\n".join(invalid)
        )


def populate_checkout(destination: Path, repository: str, revision: str) -> None:
    git(destination, "init", "--quiet")
    git(destination, "remote", "add", "origin", repository)
    # Fetch the immutable object directly; no mutable upstream branch is
    # checked out or recorded as the benchmark input.
    git(destination, "fetch", "--quiet", "--depth=1", "origin", revision)
    git(destination, "checkout", "--quiet", "--detach", "FETCH_HEAD")
    git(destination, "submodule", "update", "--init", "--recursive")


def fetch_checkout(destination: Path, repository: str, revision: str) -> None:
    destination = destination.resolve()
    destination.parent.mkdir(parents=True, exist_ok=True)
    if destination.exists():
        verify_checkout(destination, revision)
        return

    temporary = Path(
        tempfile.mkdtemp(prefix=f".{destination.name}-", dir=destination.parent)
    )
    try:
        populate_checkout(temporary, repository, revision)
        verify_checkout(temporary, revision)
        temporary.rename(destination)
    except BaseException:
        shutil.rmtree(temporary, ignore_errors=True)
        raise


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--destination", type=Path, required=True)
    parser.add_argument("--repository", default=REFERENCE_REPOSITORY)
    parser.add_argument("--revision", default=REFERENCE_REVISION)
    parser.add_argument(
        "--verify-only",
        action="store_true",
        help="verify an application-supplied checkout without fetching",
    )
    arguments = parser.parse_args()
    if arguments.verify_only:
        verify_checkout(arguments.destination.resolve(), arguments.revision)
    else:
        fetch_checkout(
            arguments.destination, arguments.repository, arguments.revision
        )
    print(
        f"BreadcrumbFilter reference={arguments.destination.resolve()} "
        f"revision={arguments.revision}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
