#!/usr/bin/env python3
"""Checks that every preset of CMakePresets.json runs CMake, and the programs that CMake starts, with PYTHONSAFEPATH=1 (PY-ISOLATE), run by
CTest (tests/CMakeLists.txt).

CMake's FindPython, with which tests/CMakeLists.txt finds the Python of the tests, starts the interpreters that it finds with -c and without
-I, in CMake's working folder, which is the root of the checkout when a preset runs there. Started so, Python puts that folder first on its
module path, where a file named like one of Python's standard modules (sysconfig.py, re.py) would be imported in its place.
PYTHONSAFEPATH=1 leaves the working folder off the path in Python 3.11 and later, the versions that FindPython accepts here. Older versions
ignore the variable, and FindPython probes each interpreter that it finds with a -c program that imports sysconfig before it compares the
version (in CMake 4.5.1, _python_validate_interpreter checks the interpreter's ABI first). So the variable does not cover an interpreter
older than 3.11 that FindPython meets before a suitable one, for example Apple's /usr/bin/python3 when its folder comes first on the PATH of
a Mac: that is a limit of this hardening. On CI's runners FindPython finds Python 3.12 or later first. The hidden configure preset "base"
sets the variable in its environment, which CMake sets while it configures and hands on to the build and test steps of the presets that use
the configure preset (inheritConfigureEnvironment, true unless a preset says otherwise). JSON has no comments, so this test is where the
reason is written down.

It checks that "base" sets PYTHONSAFEPATH to "1", that every other configure preset inherits "base", directly or through others, and that no
other preset of any kind sets the variable, in any letter case (Windows reads the names of environment variables in any letter case), in an
environment of its own or turns inheritConfigureEnvironment off, either of which would take it away from a step. Each rule is also tested
on broken examples. Environment: BAYAN_SOURCE_DIR (the source tree; default: two folders above this file).
"""

from __future__ import annotations

import copy
import json
import os
import unittest
from pathlib import Path

SOURCE = Path(os.environ.get("BAYAN_SOURCE_DIR", Path(__file__).resolve().parents[2]))
SAFE_PATH = "PYTHONSAFEPATH"
KINDS = {"configurePresets": "configure", "buildPresets": "build", "testPresets": "test", "packagePresets": "package", "workflowPresets": "workflow"}


def ancestors(presets: dict[str, dict], name: str, seen: tuple[str, ...] = ()) -> set[str]:
    """The names of the configure presets that the configure preset `name` inherits, directly or through others; a name that the file does
    not define counts as inherited, but inherits nothing itself."""
    if name in seen:
        raise ValueError(f'the configure preset "{name}" inherits itself')
    parents = presets.get(name, {}).get("inherits", [])
    parents = [parents] if isinstance(parents, str) else list(parents)
    found = set(parents)
    for parent in parents:
        found |= ancestors(presets, parent, seen + (name,))
    return found


def problems(document: dict) -> list[str]:
    """Every way in which a preset of `document` would run CMake, or a step that CMake runs, without PYTHONSAFEPATH=1."""
    found = []
    configure = {preset["name"]: preset for preset in document.get("configurePresets", [])}
    if (configure.get("base", {}).get("environment") or {}).get(SAFE_PATH) != "1":
        found.append(f'the configure preset "base" does not set {SAFE_PATH} to "1" in its environment')
    for name in configure:
        if name != "base" and "base" not in ancestors(configure, name):
            found.append(f'the configure preset "{name}" does not inherit "base"')
    for kind, label in KINDS.items():
        for preset in document.get(kind, []):
            if (kind, preset["name"]) != ("configurePresets", "base"):
                found += [f'the {label} preset "{preset["name"]}" sets {key} in its environment' for key in preset.get("environment") or {} if key.upper() == SAFE_PATH]
            if preset.get("inheritConfigureEnvironment") is False:
                found.append(f'the {label} preset "{preset["name"]}" does not inherit the environment of its configure preset')
    return found


EXAMPLE = {
    "configurePresets": [
        {"name": "base", "hidden": True, "environment": {SAFE_PATH: "1"}},
        {"name": "unix", "hidden": True, "inherits": "base"},
        {"name": "verify", "inherits": ["unix"]},
    ],
    "buildPresets": [{"name": "verify", "configurePreset": "verify"}],
    "testPresets": [{"name": "verify", "configurePreset": "verify", "environment": {"QT_QPA_PLATFORM": "offscreen"}}],
}


class PresetTests(unittest.TestCase):
    def test_every_preset_runs_cmake_with_pythonsafepath(self) -> None:
        document = json.loads((SOURCE / "CMakePresets.json").read_text(encoding="utf-8"))
        self.assertEqual(problems(document), [])
        # If the presets were not found where this test looks, the check above would pass without checking anything.
        self.assertGreater(len(document.get("configurePresets", [])), 1)

    def test_find_every_way_to_run_a_step_without_pythonsafepath(self) -> None:
        self.assertEqual(problems(EXAMPLE), [])
        base, unix, verify = (f'the configure preset "{name}"' for name in ("base", "unix", "verify"))
        for what, change, expected in (
            ("base sets nothing", lambda d: d["configurePresets"][0].pop("environment"), [f'{base} does not set {SAFE_PATH} to "1" in its environment']),
            ("base sets another value", lambda d: d["configurePresets"][0]["environment"].update({SAFE_PATH: "0"}), [f'{base} does not set {SAFE_PATH} to "1" in its environment']),
            # verify inherits base only through unix.
            ("a preset that does not inherit base", lambda d: d["configurePresets"][1].pop("inherits"), [f'{unix} does not inherit "base"', f'{verify} does not inherit "base"']),
            ("a configure preset that unsets it", lambda d: d["configurePresets"][2].update({"environment": {SAFE_PATH: None}}), [f"{verify} sets {SAFE_PATH} in its environment"]),
            ("a test preset, in another letter case", lambda d: d["testPresets"][0]["environment"].update({"pythonSafePath": ""}), ['the test preset "verify" sets pythonSafePath in its environment']),
            ("a build preset without the configure preset's environment", lambda d: d["buildPresets"][0].update({"inheritConfigureEnvironment": False}), ['the build preset "verify" does not inherit the environment of its configure preset']),
        ):
            with self.subTest(what):
                broken = copy.deepcopy(EXAMPLE)
                change(broken)
                self.assertEqual(problems(broken), expected)
        cycle = copy.deepcopy(EXAMPLE)
        cycle["configurePresets"][0]["inherits"] = "verify"
        with self.assertRaisesRegex(ValueError, "inherits itself"):
            problems(cycle)


if __name__ == "__main__":
    unittest.main()
