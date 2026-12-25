#!/usr/bin/env python3
"""Tests the check of the bayan-core pin in scripts/build-engine-sdk.sh, run by CTest on Linux and macOS (tests/CMakeLists.txt).

The script builds the C SDK of the repository and commit that deps/bayan-core.json names, after checking that the commit is on that
repository's main. That check means something only for bayan-core's own repository: any GitHub repository's main holds whatever its owner
pushes there, and GitHub serves a fork's commits through the forked repository's URL too. So the script refuses every repository but
https://github.com/BayanDocs/bayan-core.git, written exactly so, before it runs git at all (FU-24's first follow-up, DESK-HYGIENE).

Each test runs a copy of the script next to a pin of its own, with stand-ins for git, rustup and cargo first on PATH that record how they
were called and fail, so nothing is ever fetched or built and no network is needed. A pin that names any other repository, in whatever
form, or a commit that is not a full hash, must stop the script before any of them runs; the one accepted form must get as far as fetching
exactly that repository and commit.

Environment: BAYAN_BUILD_ENGINE_SDK (the script; by default the one in this repository).
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(os.environ.get("BAYAN_BUILD_ENGINE_SDK", Path(__file__).resolve().parents[2] / "scripts" / "build-engine-sdk.sh"))
REPOSITORY = "https://github.com/BayanDocs/bayan-core.git"
COMMIT = "1c59fe980f30e7b24233e857c1f778dc93aa6826"
STAND_IN_FAILED = 97  # the exit status of the stand-ins, which the script never uses itself

# A stand-in for git, rustup or cargo: appends the call to the log (the program's name and its arguments, separated by tabs, on one line)
# and fails, except for `git init`, so that the script gets as far as its first fetch.
STAND_IN = """#!/bin/sh
IFS=$(printf '\\t')
printf '%s\\n' "${0##*/}$IFS$*" >> "$BAYAN_TEST_CALL_LOG"
if [ "${0##*/}" = git ] && [ "$1" = init ]; then exit 0; fi
exit 97
"""


class PinTest(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="build-engine-sdk-test-"))
        self.addCleanup(shutil.rmtree, self.root)
        (self.root / "scripts").mkdir()
        (self.root / "deps").mkdir()
        shutil.copyfile(SCRIPT, self.root / "scripts" / "build-engine-sdk.sh")
        stand_ins = self.root / "stand-ins"
        stand_ins.mkdir()
        for program in ("git", "rustup", "cargo"):
            (stand_ins / program).write_text(STAND_IN, encoding="utf-8")
            (stand_ins / program).chmod(0o755)
        self.log = self.root / "calls.log"
        self.environment = {
            **os.environ,
            "PATH": f"{stand_ins}{os.pathsep}{os.environ.get('PATH', '')}",
            "PYTHON": sys.executable,
            "BAYAN_TEST_CALL_LOG": str(self.log),
        }

    def run_script(self, pin: object, *arguments: str) -> subprocess.CompletedProcess[str]:
        """Writes the pin as deps/bayan-core.json and runs the script's copy with the stand-ins, after clearing the log of calls."""
        (self.root / "deps" / "bayan-core.json").write_text(json.dumps(pin, indent=2) + "\n", encoding="utf-8")
        self.log.unlink(missing_ok=True)
        return subprocess.run(
            ["bash", str(self.root / "scripts" / "build-engine-sdk.sh"), *arguments],
            env=self.environment,
            capture_output=True,
            text=True,
            timeout=60,
        )

    def calls(self) -> list[list[str]]:
        """The calls of the stand-ins since the last run, each as the program's name and its arguments."""
        if not self.log.exists():
            return []
        return [line.split("\t") for line in self.log.read_text(encoding="utf-8").splitlines()]

    def assert_refused_before_any_program_ran(self, result: subprocess.CompletedProcess[str]) -> None:
        self.assertEqual(result.returncode, 1, f"the script was not refused as expected:\n{result.stderr}")
        self.assertEqual(self.calls(), [], "the script ran git, rustup or cargo before it refused the pin")
        self.assertFalse((self.root / "build").exists(), "the script made build/ before it refused the pin")

    def test_refuses_every_other_repository_before_it_runs_git(self) -> None:
        for repository in (
            # Other repositories on GitHub: a fork, whose main holds whatever its owner pushes, and another repository of the project.
            "https://github.com/someone/bayan-core.git",
            "https://github.com/BayanDocs/bayan-web.git",
            # Other spellings that GitHub would answer for the same repository: not the exact form either.
            "https://github.com/bayandocs/bayan-core.git",
            "https://github.com/BayanDocs/Bayan-Core.git",
            "https://github.com/BayanDocs/bayan-core",
            "https://github.com/BayanDocs/bayan-core.git/",
            # The exact form with white space around it.
            "https://github.com/BayanDocs/bayan-core.git ",
            " https://github.com/BayanDocs/bayan-core.git",
            "https://github.com/BayanDocs/bayan-core.git\n",
            "https://github.com/BayanDocs/bayan-core.git\thttps://github.com/someone/bayan-core.git",
            # Other schemes, hosts, credentials and local repositories.
            "http://github.com/BayanDocs/bayan-core.git",
            "ssh://git@github.com/BayanDocs/bayan-core.git",
            "git@github.com:BayanDocs/bayan-core.git",
            "https://user@github.com/BayanDocs/bayan-core.git",
            "https://github.com.example/BayanDocs/bayan-core.git",
            "file:///srv/bayan-core.git",
            "/srv/bayan-core",
            "",
        ):
            with self.subTest(repository=repository):
                result = self.run_script({"repository": repository, "commit": COMMIT, "committed": "2026-12-24T11:44:50Z"})
                self.assert_refused_before_any_program_ran(result)
                self.assertIn(REPOSITORY, result.stderr, "the message does not name the one repository that is accepted")

    def test_refuses_a_pin_whose_repository_is_missing_or_not_a_string(self) -> None:
        for pin in (
            {"commit": COMMIT},
            {"repository": None, "commit": COMMIT},
            {"repository": [REPOSITORY], "commit": COMMIT},
            {"repository": {"url": REPOSITORY}, "commit": COMMIT},
        ):
            with self.subTest(pin=pin):
                result = self.run_script(pin)
                self.assert_refused_before_any_program_ran(result)
                self.assertIn(REPOSITORY, result.stderr, "the message does not name the one repository that is accepted")

    def test_refuses_another_repository_also_with_a_local_checkout(self) -> None:
        # With --core the script builds a local checkout and fetches nothing, but it reads the pin all the same: a pin that names another
        # repository is wrong whatever the script is asked to do.
        checkout = self.root / "core"
        checkout.mkdir()
        result = self.run_script({"repository": "https://github.com/someone/bayan-core.git", "commit": COMMIT}, "--core", str(checkout))
        self.assert_refused_before_any_program_ran(result)

    def test_refuses_a_commit_that_is_not_a_full_hash(self) -> None:
        for commit in (COMMIT[:12], COMMIT.upper(), COMMIT + "0", COMMIT + "\n", "main", "", None, 1):
            with self.subTest(commit=commit):
                self.assert_refused_before_any_program_ran(self.run_script({"repository": REPOSITORY, "commit": commit}))

    def test_fetches_exactly_the_pinned_commit_of_bayan_core(self) -> None:
        result = self.run_script({"repository": REPOSITORY, "commit": COMMIT, "committed": "2026-12-24T11:44:50Z"})
        # The stand-in fails the fetch, so the script stops there with the stand-in's status, having fetched nothing.
        self.assertEqual(result.returncode, STAND_IN_FAILED, result.stderr)
        calls = self.calls()
        self.assertEqual([call[:2] for call in calls], [["git", "init"], ["git", "-C"]], calls)
        fetch = calls[-1]
        self.assertIn("fetch", fetch)
        self.assertEqual(fetch[-2:], [REPOSITORY, COMMIT], "the script did not fetch exactly the pinned repository and commit")


if __name__ == "__main__":
    unittest.main(verbosity=2)
