#!/usr/bin/env python3
"""Checks deps/ubuntu-packages.lock and the workflows that install it (work package X-005), and the artifacts that the jobs of every
workflow hand each other (FU-36), run by CTest (tests/CMakeLists.txt).

The Linux jobs of CI and of the CodeQL workflow run in a container from the base image that the lock's header names, and install
exactly the package files that the lock lists, with scripts/ubuntu-packages.sh. This test checks that the lock is well formed, as the
script's lock command writes it; that its snapshot date is not before its base image was created (a -dev package of an older date could
need an older version of its library than the image has); that every package it unpacks is configured afterwards, at the same version;
and that every job that installs it runs in that base image, so that the plan apt made for that image is the one that dpkg replays. It
also checks that no workflow runs apt or names a snapshot date: the lock is the only place where the packages are chosen. And it checks
that no job that installs the packages unpacks the cache of package files, and that the jobs that do run without a container, may only
read and install nothing (FU-31): actions/cache unpacks an entry with tar's absolute-names option, so an entry planted by an earlier run
could write anywhere in the job that restores it, which therefore hands only the checked files on, as an artifact. A job that installs the
packages also runs CodeQL's init action only with every cache of CodeQL turned off, for the same reason. Every required check that needs
such a job, directly or through other jobs, runs even when the job it needs failed, and fails at its first step unless that job succeeded,
because GitHub skips a job whose needs failed and counts a skipped required check as passed. It replaces
tests/workflows/test_ubuntu_packages.py, which kept the snapshot date and package list of two workflows equal (X-002).

It also checks the artifacts that one job of a workflow hands to another job of the same run, in every workflow of this repository
(FU-36): an artifact is found by its name, and a later upload in the same run, by any job, can put another artifact under that name, so
every actions/download-artifact step downloads by the ID that the artifact service gave the upload (upload-artifact's artifact-id output,
passed on through the outputs of the producing job, which the consuming job needs; a matrix job passes each run's ID in an output of its
own, which only the run of that matrix value sets), never by a name or a pattern, and not from another run or repository. download-artifact
downloads every artifact of the run when it is given an empty ID, so the consuming job's first step stops it unless the ID is a number.
That first step is a guard, as is the first step of a required check that needs a job that unpacks the cache, and nothing may skip a
guard, let its job go on after it failed or make it run something else than its script: no if:, continue-on-error: or shell: on it, no
continue-on-error: on its job, no defaults: run: shell: of the job or the workflow, and no BASH_ENV or SHELLOPTS, in any letter case, in an
env: that reaches it (bash runs the file that BASH_ENV names before the script, and SHELLOPTS=noexec makes it read the script without
running it; Windows reads the names of environment variables in any letter case), nor an env: from an expression, whose variables this
test cannot see. GitHub finds an action's owner and repository whatever their letter case, so the actions are recognised in any letter
case and with any ref, and the runner hands an action its inputs (with:) by their names in upper case, so the test reads them in any letter
case (FU-41); a download whose ref is not a full commit SHA fails, and so does a line that names download-artifact outside a step that the
test checks. Every step's uses: names an action of a GitHub repository as <owner>/<repository>[/<path>]@<ref>, with one / between its
parts, none of them . or .., and a repository whose name does not end in .git, the one form in which the checks recognise an action: never a
local action (./, .\\ or $/) or a Docker image (docker://), inside which no check looks, nor another spelling that GitHub runs as an action
that the checks would not recognise; and no job calls another workflow (a uses: of the job's own), whose steps no check reads (FU-41).
.github/supply-chain/test_shared_workflows.py, the same in all five BayanDocs repositories, checks the shared workflows (codeql.yml and
scorecard.yml) in the same way, and their SARIF files and CodeQL caches.

The workflows are read as text, with the Python standard library only, by a reader of the plain layout that they use: two spaces per
level, "key: value", lists as "[a, b]" or "- a" below their key, literal block scalars ("|"), "{}", plain and quoted values, comments.
It fails closed: it raises ReadError on every line outside a literal block scalar that is not in that layout (a quoted or explicit key, a
space before a key's colon, a flow mapping other than "{}", an anchor, an alias, a tag, a merge key, a folded block scalar (">"), whose
lines YAML joins into one, a value or list continued on the next line, an escape in a double-quoted value, a colon that YAML reads as a
key's, a list at the indentation of its key), on a key that its mapping already has, in any letter case, which GitHub refuses too (FU-41),
and, anywhere, on a character that YAML parsers may read as a line break or that does not show: every control character but the line feed
(a tab, or a carriage return that does not end a line), every format character, the line and paragraph separators, and every space but
ASCII's. So a workflow that it would misread fails the test instead of passing unchecked. Each check is also tested on a broken example, so
that a check that can no longer fail is noticed. Environment: BAYAN_SOURCE_DIR (the repository; by default the one this file is in).
"""

from __future__ import annotations

import os
import re
import tempfile
import unicodedata
import unittest
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(os.environ.get("BAYAN_SOURCE_DIR", Path(__file__).resolve().parents[2]))
LOCK = ROOT / "deps" / "ubuntu-packages.lock"
WORKFLOWS = ROOT / ".github" / "workflows"
INSTALL_COMMAND = "scripts/ubuntu-packages.sh install"

IMAGE = re.compile(r"[a-z0-9][a-z0-9._/:-]*@sha256:[0-9a-f]{64}")
CREATED = re.compile(r"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2})(?:\.(\d{1,9}))?Z")
SNAPSHOT = re.compile(r"\d{8}T\d{6}Z")
PACKAGE = re.compile(r"[a-z0-9][a-z0-9.+-]+")
VERSION = re.compile(r"[0-9][0-9A-Za-z.+~:-]*")
# pool/<component>/<prefix>/<source package>/<file>; neither directory may be "." or "..".
POOL = re.compile(r"pool/[a-z0-9-]+/(?!\.\.?/)[a-z0-9+.-]+/(?!\.\.?/)[a-z0-9+.-]+/[A-Za-z0-9+.~_-]+\.deb")
SHA256 = re.compile(r"[0-9a-f]{64}")


@dataclass
class Lock:
    image: str
    created: datetime
    architecture: str
    snapshot: datetime
    requests: list[str]
    # ("unpack", package, version, architecture, pool path, size, sha256) or ("configure", package, version), in apt's order.
    steps: list[tuple[str, ...]] = field(default_factory=list)


def parse_lock(text: str) -> Lock:
    """Reads a lock as scripts/ubuntu-packages.sh writes it; raises ValueError, naming the line, for anything else."""
    lines = [(number, line) for number, line in enumerate(text.splitlines(), start=1) if line.strip() and not line.startswith("#")]
    header: dict[str, str] = {}
    requests: list[str] = []
    steps: list[tuple[str, ...]] = []
    expected = ["format", "image", "created", "architecture", "snapshot"]
    for number, line in lines:
        words = line.split(" ")
        if expected:
            key = expected.pop(0)
            if len(words) != 2 or words[0] != key:
                raise ValueError(f"line {number}: expected '{key} <value>', found {line!r}")
            header[key] = words[1]
            continue
        if words[0] == "request" and not steps:
            if len(words) != 2 or not PACKAGE.fullmatch(words[1]):
                raise ValueError(f"line {number}: not a requested package: {line!r}")
            requests.append(words[1])
        elif words[0] == "unpack" and len(words) == 7:
            _, package, version, architecture, pool, size, sha256 = words
            if not (PACKAGE.fullmatch(package) and VERSION.fullmatch(version) and architecture in ("amd64", "all")):
                raise ValueError(f"line {number}: malformed package, version or architecture: {line!r}")
            plain_version = version.split(":", 1)[1] if ":" in version else version
            if not POOL.fullmatch(pool) or pool.rsplit("/", 1)[1] != f"{package}_{plain_version}_{architecture}.deb":
                raise ValueError(f"line {number}: not the pool path of {package} {version}: {pool}")
            if not (size.isdigit() and int(size) > 0 and not size.startswith("0") and SHA256.fullmatch(sha256)):
                raise ValueError(f"line {number}: malformed size or SHA-256: {line!r}")
            steps.append(tuple(words))
        elif words[0] == "configure" and len(words) == 3 and requests:
            steps.append(tuple(words))
        else:
            raise ValueError(f"line {number}: unexpected line {line!r}")
    if expected:
        raise ValueError(f"the header has no '{expected[0]}' line")
    if header["format"] != "1":
        raise ValueError(f"unknown format {header['format']}")
    if not IMAGE.fullmatch(header["image"]):
        raise ValueError(f"not an image with a digest: {header['image']}")
    created = CREATED.fullmatch(header["created"])
    if not created:
        raise ValueError(f"not a UTC time: {header['created']}")
    if not SNAPSHOT.fullmatch(header["snapshot"]):
        raise ValueError(f"not a snapshot ID: {header['snapshot']}")
    if not requests:
        raise ValueError("no requested packages")
    if requests != sorted(set(requests)):
        raise ValueError("the requested packages must be sorted and named once")
    if not steps:
        raise ValueError("no plan")
    fraction = (created.group(2) or "").ljust(6, "0")[:6]  # Python keeps microseconds; enough to order against whole-second dates
    return Lock(
        image=header["image"],
        created=datetime.strptime(created.group(1), "%Y-%m-%dT%H:%M:%S").replace(microsecond=int(fraction), tzinfo=timezone.utc),
        architecture=header["architecture"],
        snapshot=datetime.strptime(header["snapshot"], "%Y%m%dT%H%M%SZ").replace(tzinfo=timezone.utc),
        requests=requests,
        steps=steps,
    )


def lock_problems(lock: Lock) -> list[str]:
    """What is wrong with a lock that parses: its dates, its architecture, and the order of its plan."""
    problems = []
    if lock.architecture != "amd64":
        problems.append(f"the architecture is {lock.architecture}, not amd64")
    if lock.snapshot < lock.created:
        problems.append(f"the snapshot date {lock.snapshot:%Y%m%dT%H%M%SZ} is before the base image was created ({lock.created.isoformat()})")
    unpacked: dict[str, str] = {}
    configured: set[str] = set()
    files: set[str] = set()
    for step in lock.steps:
        if step[0] == "unpack":
            _, package, version, _, pool, _, _ = step
            if package in unpacked:
                problems.append(f"{package} is unpacked twice")
            if pool in files:
                problems.append(f"{pool} is listed twice")
            unpacked[package] = version
            files.add(pool)
        else:
            _, package, version = step
            if unpacked.get(package) != version:
                problems.append(f"{package} {version} is configured, but not unpacked before at that version")
            if package in configured:
                problems.append(f"{package} is configured twice")
            configured.add(package)
    problems.extend(f"{package} is unpacked but never configured" for package in sorted(set(unpacked) - configured))
    return problems


# The reader of the workflows (FU-36, as bayan-web's tests/unit/workflows.ts): it reads the plain layout that the workflows use and raises
# ReadError on everything else, so that a workflow it would misread fails the tests instead of passing unchecked.


class ReadError(Exception):
    """A workflow that this reader cannot read as YAML parsers do, or that shows otherwise than it is read."""


# A key of a mapping, possibly the first key of a list item, as this reader reads it: a plain name directly followed by its colon, and its
# value after one or more spaces.
KEY_LINE = re.compile(r"( *)(- )?([A-Za-z0-9_-]+):(?: +(.*))?")
# A literal block scalar's indicator, | with or without - or +: this reader reads no indentation indicator and no comment after it.
BLOCK_SCALAR = re.compile(r"\|[-+]?")
# A folded block scalar's indicator, > with or without - or +, which this reader refuses: YAML joins the lines of a folded block scalar into
# one, so a script would run otherwise than its lines show, for example with an "exit 1" that becomes the arguments of the line before it.
FOLDED_SCALAR = re.compile(r">[-+]?")
# A comment after a value, or nothing.
COMMENT_OR_NOTHING = re.compile(r"(?: +#.*)?")


def refused_character(character: str) -> bool:
    """A character that YAML parsers may read as a line break (U+0085, U+2028, U+2029, a carriage return) or that does not show: every
    control character but the line feed (a tab included), every format character (such as U+200B or the bidirectional controls), the line
    and paragraph separators, and every space but ASCII's, as .github/supply-chain/test_shared_workflows.py refuses them."""
    return character not in "\n " and unicodedata.category(character) in ("Cc", "Cf", "Zl", "Zp", "Zs")


def indent_of(line: str) -> int:
    return len(line) - len(line.lstrip(" "))


def check_scalar(text: str, where: str) -> None:
    """Raises ReadError unless `text`, a value or a list item, is a plain or quoted value that YAML reads as this reader does."""
    quote = text[:1]
    if quote in ("'", '"'):
        end = 1
        while True:
            end = text.find(quote, end)
            if end < 0:
                raise ReadError(f"{where}: a quoted value that does not end on its line: {text}")
            if quote == "'" and text[end + 1 : end + 2] == "'":
                end += 2
                continue
            break
        if not COMMENT_OR_NOTHING.fullmatch(text[end + 1 :]):
            raise ReadError(f"{where}: text after a quoted value: {text}")
        if quote == '"' and "\\" in text[1:end]:
            raise ReadError(f"{where}: an escape in a double-quoted value: {text}")
        return
    # An anchor, an alias, a tag, a directive, a reserved character, a flow collection, a block scalar with a comment, a nested list item,
    # an explicit key or an empty value; and a colon that YAML reads as a key's.
    if not text or re.match(r"[&*!%@`{}\[\]|>,#]", text) or re.match(r"[-?:](?: |$)", text):
        raise ReadError(f"{where}: a value this reader cannot read: {text}")
    if re.search(r": |:$", re.sub(r" #.*$", "", text)):
        raise ReadError(f"{where}: a value with a colon that YAML reads as a key's: {text}")


def check_value(value: str, where: str) -> None:
    """Raises ReadError unless `value`, a key's value on its line or a list item, is "{}", a list on one line ("[a, b]") or a plain or
    quoted value."""
    text = value.rstrip()
    if text.startswith("{}") and COMMENT_OR_NOTHING.fullmatch(text[2:]):
        return
    if text.startswith("["):
        end = text.find("]")
        inner = None if end < 0 else text[1:end]
        if inner is None or re.search(r"[\[{}]", inner) or not COMMENT_OR_NOTHING.fullmatch(text[end + 1 :]):
            raise ReadError(f"{where}: a list this reader cannot read: {text}")
        for item in inner.split(","):
            if item.strip():
                check_scalar(item.strip(), where)
        return
    check_scalar(text, where)


def workflow_lines(workflow: str) -> list[str]:
    """The lines of a workflow, a carriage return before a line feed removed, after checking that this reader reads every one of them as
    YAML parsers do: raises ReadError, naming the line, on a character that YAML parsers may read as a line break or that does not show, on
    a folded block scalar (whose lines YAML joins into one), on a list item at the indentation of the key whose value it is (which the
    reader would not take as that value), on a key that its mapping already has, in any letter case (FU-41: GitHub refuses it too, in
    actions/runner's TemplateReader.cs, "already defined", and the checks read the inputs of an action and the variables that change how a
    guard runs in any letter case, so at most one of them may match), and on a line outside a literal block scalar that is not blank, a
    comment, a key with a value that this reader reads, or a list item."""
    lines = workflow.replace("\r\n", "\n").split("\n")
    scalar_of = None  # the indent of the key whose block scalar the lines below belong to, while they do
    parent = None  # the indent of the last key whose value is below it, until the next line with content
    keys: dict[int, set[str]] = {}  # the keys, in lower case, of each mapping that is open, by the indent of its keys
    for number, line in enumerate(lines, start=1):
        where = f"line {number}"
        for character in line:
            if refused_character(character):
                raise ReadError(f"{where}: the character U+{ord(character):04X}, which YAML parsers may read as a line break, or which does not show")
        indent = indent_of(line)
        if scalar_of is not None:
            if not line.strip() or indent > scalar_of:
                continue
            scalar_of = None
        rest = line[indent:]
        if not rest or rest.startswith("#"):
            continue
        if parent is not None and indent == parent and rest.startswith("- "):
            raise ReadError(f"{where}: a list at the indentation of its key, which this reader does not read: {rest}")
        parent = None
        # A line ends every mapping whose keys are indented deeper than it, and a list item the mapping of the item before it.
        for deeper in [at for at in keys if at > indent]:
            del keys[deeper]
        match = KEY_LINE.fullmatch(line)
        if match is None:
            if not rest.startswith("- "):
                raise ReadError(f"{where}: a line this reader cannot read: {rest}")
            check_value(rest[2:], where)
            continue
        value = match.group(4) or ""
        key_indent = len(match.group(1)) + len(match.group(2) or "")
        mapping = keys.setdefault(key_indent, set())
        if match.group(3).lower() in mapping:
            raise ReadError(f"{where}: the key {match.group(3)} twice in one mapping, in any letter case, which GitHub refuses too")
        mapping.add(match.group(3).lower())
        if FOLDED_SCALAR.fullmatch(value.rstrip()):
            raise ReadError(f"{where}: a folded block scalar, whose lines YAML joins into one: {value.strip()}")
        if BLOCK_SCALAR.fullmatch(value.rstrip()):
            scalar_of = key_indent
        elif value.strip() and not value.startswith("#"):
            check_value(value, where)
        else:
            parent = key_indent
    return lines


def strip_comment(value: str) -> str:
    """A YAML scalar without its trailing comment, and a quoted one without its quotes."""
    text = value.strip()
    quote = text[:1]
    if quote in ("'", '"'):
        end = 1
        while True:
            end = text.find(quote, end)
            if end < 0:
                return text
            if quote == "'" and text[end + 1 : end + 2] == "'":
                end += 2
                continue
            break
        inner = text[1:end]
        return inner.replace("''", "'") if quote == "'" else inner
    return re.sub(r"(?:^|\s+)#.*$", "", text).strip()


def key_of(line: str) -> tuple[int, str, str] | None:
    """A line that is a key of a mapping, possibly the first key of a list item: the indent of its key, its name, and its value without
    comment or quotes; None for any other line."""
    match = KEY_LINE.fullmatch(line)
    if match is None:
        return None
    return len(match.group(1)) + len(match.group(2) or ""), match.group(3), strip_comment(match.group(4) or "")


def content_lines(workflow: str) -> list[str]:
    """The lines of a workflow that this reader reads (workflow_lines), blank lines and comment lines left out."""
    return [line for line in workflow_lines(workflow) if line.strip() and not line.lstrip().startswith("#")]


def top_level(workflow: str) -> dict[str, tuple[str, list[str]]]:
    """The keys of a workflow's top level, each with its value on its line and the lines below it; blank lines and comment lines are left
    out."""
    keys: dict[str, tuple[str, list[str]]] = {}
    below: list[str] | None = None
    for line in content_lines(workflow):
        if indent_of(line) == 0:
            entry = key_of(line)
            below = None if entry is None or entry[1] in keys else []
            if entry is not None and below is not None:
                keys[entry[1]] = (entry[2], below)
            continue
        if below is not None:
            below.append(line)
    return keys


def job_bodies(workflow: str) -> dict[str, list[str]]:
    """The jobs of a workflow, each with the lines of its body; blank lines and comment lines are left out.

    It reads the workflow as text: jobs are the keys one level below the top-level "jobs:". Raises ReadError for a workflow that the
    reader cannot read."""
    jobs: dict[str, list[str]] = {}
    job_indent = None
    current: list[str] | None = None
    in_jobs = False
    for line in content_lines(workflow):
        indent = indent_of(line)
        if indent == 0:
            entry = key_of(line)
            in_jobs = entry is not None and entry[1] == "jobs"
            current = None
            continue
        if not in_jobs:
            continue
        if job_indent is None:
            job_indent = indent
        if indent == job_indent:
            entry = key_of(line)
            current = None if entry is None else []
            if entry is not None and current is not None:
                jobs[entry[1]] = current
            continue
        if current is not None:
            current.append(line)
    return jobs


def lines_below(lines: list[str], index: int) -> list[str]:
    """The lines below line `index` that are indented deeper than its key: the value of a key whose value is a mapping or a list."""
    entry = key_of(lines[index])
    key_indent = entry[0] if entry is not None else indent_of(lines[index])
    end = index + 1
    while end < len(lines) and indent_of(lines[end]) > key_indent:
        end += 1
    return lines[index + 1 : end]


def job_keys(body: list[str]) -> dict[str, tuple[int, str]]:
    """The keys of a job's own mapping, each with the index of its line in the body and its value without comment or quotes."""
    keys: dict[str, tuple[int, str]] = {}
    for index, line in enumerate(body):
        entry = key_of(line)
        if entry is not None and indent_of(line) == indent_of(body[0]) and entry[1] not in keys:
            keys[entry[1]] = (index, entry[2])
    return keys


def list_items(value: str, below: list[str]) -> list[str]:
    """The items of a list, as "[a, b]" on the key's line (`value`) or as lines "- a" below it (`below`), each without comment or quotes."""
    if value.startswith("["):
        return [item for item in (strip_comment(part) for part in value[1:].removesuffix("]").split(",")) if item]
    if value:
        return [value]
    item_indent = indent_of(below[0]) if below else 0
    return [strip_comment(line.lstrip()[2:]) for line in below if indent_of(line) == item_indent and line.lstrip().startswith("- ")]


def job_needs(body: list[str]) -> list[str]:
    """The jobs that a job needs: "needs: <job>", "needs: [<job>, ...]" or a list below "needs:"."""
    keys = job_keys(body)
    if "needs" not in keys:
        return []
    index, value = keys["needs"]
    return list_items(value, lines_below(body, index))


def matrix_lines(body: list[str]) -> list[str] | None:
    """The lines of a job's matrix (below strategy: and its matrix:), or None when the job has none."""
    keys = job_keys(body)
    if "strategy" not in keys:
        return None
    lines = lines_below(body, keys["strategy"][0])
    for index, line in enumerate(lines):
        entry = key_of(line)
        if entry is not None and entry[1] == "matrix" and indent_of(line) == indent_of(lines[0]):
            return lines_below(lines, index)
    return None


def matrix_values(job: str, body: list[str], key: str) -> list[str]:
    """Every value that a job's matrix gives `key`, in its own list and in its include entries. It reads more values than runs may have
    (an exclude entry, for example, is read as more values), which only makes the checks that use them stricter. Raises ReadError for a
    value from an expression, which a reader of the text cannot know."""
    lines = matrix_lines(body) or []
    values: list[str] = []
    for index, line in enumerate(lines):
        entry = key_of(line)
        if entry is None or entry[1] != key:
            continue
        if entry[2].startswith("${{"):
            raise ReadError(f"job {job}: its matrix gives {key} the value of an expression")
        for value in list_items(entry[2], lines_below(lines, index)):
            if value not in values:
                values.append(value)
    return values


def step_ranges(body: list[str]) -> list[tuple[int, int]]:
    """The steps of a job, each as the range of its lines in the body (from its "-" line up to the next step's): the list items below
    steps:."""
    keys = job_keys(body)
    if "steps" not in keys:
        return []
    start = keys["steps"][0] + 1
    end = start + len(lines_below(body, keys["steps"][0]))
    ranges: list[tuple[int, int]] = []
    for index in range(start, end):
        line = body[index]
        if indent_of(line) == indent_of(body[start]) and line.lstrip().startswith("-"):
            if ranges:
                ranges[-1] = (ranges[-1][0], index)
            ranges.append((index, end))
    return ranges


def job_steps(body: list[str]) -> list[list[str]]:
    """The lines of each of a job's steps: each list item below "steps:", up to the next item or the end of the steps."""
    return [body[start:end] for start, end in step_ranges(body)]


def first_step(body: list[str]) -> list[str]:
    """The lines of a job's first step."""
    steps = job_steps(body)
    return steps[0] if steps else []


def step_keys(step: list[str]) -> dict[str, tuple[int, str]]:
    """A step's own keys (name, id, if, uses, with, env, run, ...), each with the index of its line in the step and its value."""
    first = key_of(step[0]) if step else None
    keys: dict[str, tuple[int, str]] = {}
    if first is None:
        return keys
    for index, line in enumerate(step):
        entry = key_of(line)
        if entry is not None and entry[0] == first[0] and entry[1] not in keys:
            keys[entry[1]] = (index, entry[2])
    return keys


def mapping_below(lines: list[str], index: int) -> dict[str, str]:
    """The keys and values of the mapping below the key on line `index` (a job's outputs:, a step's with: or env:), without comment or
    quotes."""
    below = lines_below(lines, index)
    mapping: dict[str, str] = {}
    for line in below:
        entry = key_of(line)
        if entry is not None and indent_of(line) == indent_of(below[0]) and entry[1] not in mapping:
            mapping[entry[1]] = entry[2]
    return mapping


def step_mapping(step: list[str], key: str) -> dict[str, str]:
    """The entries of a step's own mapping `key` (such as with: or env:), each value without comment or quotes; empty without one."""
    entry = step_keys(step).get(key)
    return {} if entry is None else mapping_below(step, entry[0])


def step_input(step: list[str], name: str) -> str | None:
    """The input `name` (in lower case) that a step gives its action (below with:), found in any letter case, else None: the runner hands
    each input to the action as the environment variable INPUT_<NAME>, the name in upper case (actions/runner,
    src/Runner.Worker/Handlers/Handler.cs, AddInputsToEnvironment), so the action reads Name: as name: (FU-41). The reader refuses two keys
    of a mapping that differ only in letter case, as GitHub does, so at most one input matches."""
    return next((value for key, value in step_mapping(step, "with").items() if key.lower() == name), None)


def step_script(step: list[str]) -> list[str]:
    """A step's script: the value of its run: key, or the lines of the literal block scalar below it, each trimmed; comment lines are left
    out. Raises ReadError for a folded block scalar, whose lines YAML joins into one, which the reader refuses too."""
    run = step_keys(step).get("run")
    if run is None:
        return []
    if FOLDED_SCALAR.fullmatch(run[1]):
        raise ReadError(f"a run: script as a folded block scalar, whose lines YAML joins into one: {run[1]}")
    if not BLOCK_SCALAR.fullmatch(run[1]):
        return [run[1]]
    return [line.strip() for line in lines_below(step, run[0])]


# The actions that the checks recognise: an owner and repository, and the path of the action in it (None for any path, the repository's
# own action included). GitHub finds an action's owner and repository whatever their letter case, so a step is recognised in any letter
# case and with any ref.
DOWNLOAD = ("actions/download-artifact", None)
UPLOAD = ("actions/upload-artifact", None)
CODEQL_INIT = ("github/codeql-action", "init")
# A full commit SHA as pins write it: 40 hexadecimal digits in lower case.
FULL_SHA = re.compile(r"[0-9a-f]{40}")
NOT_PINNED = "is not pinned to a full commit SHA (40 lower-case hexadecimal digits)"


def action_ref(step: list[str], action: tuple[str, str | None]) -> str | None:
    """The ref after the @ when the step uses `action` (its owner, repository and path compared without regard to letter case), else None."""
    match = re.fullmatch(r"([^/@]+/[^/@]+)(?:/([^@]*))?@(.*)", step_keys(step).get("uses", (0, ""))[1], re.S)
    repository, path = action
    if match is None or match.group(1).lower() != repository or (path is not None and (match.group(2) or "").strip("/").lower() != path):
        return None
    return match.group(3)


def container_image(body: list[str]) -> str | None:
    """The image of a job's container, either "container: <image>" or the "image:" key of its "container:" mapping; None without one."""
    for index, line in enumerate(body):
        match = re.fullmatch(r"(\s*)container:\s*(.*)", line)
        if not match:
            continue
        if strip_comment(match.group(2)):
            return strip_comment(match.group(2))
        for inner in body[index + 1 :]:
            if len(inner) - len(inner.lstrip(" ")) <= len(match.group(1)):
                break
            image_match = re.fullmatch(r"\s*image:\s*(.*)", inner)
            if image_match:
                return strip_comment(image_match.group(1))
        return None
    return None


def installing_jobs(workflow: str) -> dict[str, str | None]:
    """The jobs of a workflow that run the install command, each with the image of its container (None if it has none)."""
    return {job: container_image(body) for job, body in job_bodies(workflow).items() if any(INSTALL_COMMAND in line for line in body)}


# actions/cache, or its restore or save action, named in any letter case: GitHub finds an action's owner and repository whatever their
# letter case, and a job counts as one that restores or saves a cache when any line of it but a comment names the action, in a uses:
# written in any way (quoted, or as a block scalar) or anywhere else (FU-36).
CACHE_ACTION = re.compile(r"\bactions/cache\b", re.I)


def cache_jobs(workflow: str) -> dict[str, list[str]]:
    """The jobs of a workflow that restore or save a cache with actions/cache, each with the lines of its body."""
    return {job: body for job, body in job_bodies(workflow).items() if any(CACHE_ACTION.search(line) for line in body)}


def write_permissions(body: list[str]) -> list[str]:
    """The lines of a job's permissions that let its token write: a scope set to write, or write-all for every scope."""
    found = []
    for index, line in enumerate(body):
        entry = key_of(line)
        if entry is None or entry[1] != "permissions":
            continue
        if entry[2] == "write-all":
            found.append(line.strip())
        for inner in body[index + 1 :]:
            if indent_of(inner) <= entry[0]:
                break
            scope = key_of(inner)
            if scope is not None and scope[2] == "write":
                found.append(inner.strip())
    return found


# The checks that main's ruleset requires in bayan-desktop, by the names that GitHub shows for their jobs: REPOSITORIES["bayan-desktop"] and
# EVERY_REPOSITORY_CHECKS in docs/scripts/github-settings.py (as of docs 0a4cd0b), which apply them. A job that one of them names and that needs a job that
# unpacks the cache must fail, not be skipped, when that job failed (test_the_required_jobs_that_need_a_job_that_unpacks_the_cache_...).
REQUIRED_CHECKS = {
    "Linux · verification gate",
    "Linux · AddressSanitizer and UndefinedBehaviorSanitizer",
    "macOS (arm64) · build and test",
    "Windows (MSVC) · build and test",
    "CodeQL (c-cpp)",
    "DCO",
    "REUSE lint",
    "No update bots",
    "pip-audit",
    "Names and shared workflows",
    "Workflow lint",
    "CodeQL (actions)",
    "CodeQL (python)",
}


# What can keep a job's first step, its guard, from stopping the job (FU-36).
SKIPPED_WHEN_NEEDS_FAIL = "it does not run with if: ${{ !cancelled() }}, so GitHub skips it when a job it needs failed"
JOB_CONTINUES = "it has continue-on-error:, with which a run can pass although the job failed"
GUARD_IF = "its first step has an if: of its own, which can skip it"
GUARD_CONTINUES = "its first step has continue-on-error:, with which the job goes on after the step failed"
GUARD_SHELL = "its first step has a shell: of its own, which can run something else than its script"
# The variables with which bash runs other code before a script, or reads it without running it, found in any letter case (sets_variable).
SHELL_VARIABLES = {"BASH_ENV": "runs the file that it names before the script", "SHELLOPTS": "reads the script without running it (noexec)"}
ENV_FROM_EXPRESSION = "an env: that reaches its first step comes from an expression, whose variables this reader cannot see"


def default_shell(where: str) -> str:
    return f"{where} sets defaults: run: shell:, which can run something else than the first step's script"


def shell_variable_set(variable: str) -> str:
    return f"{variable} is set in an env: that reaches its first step, with which bash {SHELL_VARIABLES[variable]}"


def sets_key(lines: list[str], key: str) -> bool:
    """Whether any of `lines` is a key `key`, at any depth."""
    return any((entry := key_of(line)) is not None and entry[1] == key for line in lines)


def sets_variable(lines: list[str], variable: str) -> bool:
    """Whether any of `lines` is a key that names the environment variable `variable` (in upper case), in any letter case, at any depth:
    Windows reads the names of environment variables in any letter case (actions/runner, src/Runner.Common/Util/VarUtil.cs,
    EnvironmentVariableKeyComparer), so there bash_env: sets BASH_ENV; on Linux and macOS another letter case only refuses more (FU-41)."""
    return any((entry := key_of(line)) is not None and entry[1].upper() == variable for line in lines)


def setting_lines(body: list[str]) -> list[str]:
    """The lines of a job's body apart from the inputs that a step gives its action (below with:), which reach no shell, and the lines of
    literal block scalars (the reader refuses folded ones)."""
    left: set[int] = set()
    for index, line in enumerate(body):
        entry = key_of(line)
        if index in left or entry is None or (entry[1] != "with" and not BLOCK_SCALAR.fullmatch(entry[2])):
            continue
        left.update(range(index + 1, index + 1 + len(lines_below(body, index))))
    return [line for index, line in enumerate(body) if index not in left]


def guard_step_problems(workflow: str, body: list[str]) -> list[str]:
    """What can keep a job's first step, its guard, from stopping the job, apart from GitHub skipping the job: continue-on-error: on the
    job lets a run pass although the job failed; an if: of the step's own can skip it, and its continue-on-error: lets the job go on after
    it failed; a shell: of its own, or the job's or the workflow's defaults: run: shell:, can run something else than its script; and
    BASH_ENV or SHELLOPTS, in any letter case, in an env: that reaches it (the workflow's, or any in the job but an action's inputs: its
    own, its steps', its container's) makes bash run other code first, or read the script without running it. An env: that reaches it and
    comes from an expression (the workflow's, the job's, the step's or the container's) hides its variables from this reader."""
    problems = []
    keys = job_keys(body)
    if "continue-on-error" in keys:
        problems.append(JOB_CONTINUES)
    step = step_keys(first_step(body))
    problems += [problem for key, problem in (("if", GUARD_IF), ("continue-on-error", GUARD_CONTINUES), ("shell", GUARD_SHELL)) if key in step]
    if "defaults" in keys and sets_key(lines_below(body, keys["defaults"][0]), "shell"):
        problems.append(default_shell("the job"))
    top = top_level(workflow)
    if sets_key(top.get("defaults", ("", []))[1], "shell"):
        problems.append(default_shell("the workflow"))
    env_value, env_below = top.get("env", (None, []))
    workflow_env = [line for line in env_below if indent_of(line) == indent_of(env_below[0])]
    settings = setting_lines(body)
    problems += [shell_variable_set(variable) for variable in SHELL_VARIABLES if sets_variable(workflow_env, variable) or sets_variable(settings, variable)]
    container = keys.get("container")
    envs = [
        env_value,
        keys.get("env", (0, None))[1],
        step.get("env", (0, None))[1],
        mapping_below(body, container[0]).get("env") if container is not None and container[1] == "" else None,
    ]
    if any(value not in (None, "", "{}") for value in envs):
        problems.append(ENV_FROM_EXPRESSION)
    return problems


def guard_problems(workflow: str, body: list[str], needed: str) -> list[str]:
    """What keeps a job that needs the job `needed` from failing when that job failed: GitHub skips a job whose needs failed, unless the
    job runs with if: ${{ !cancelled() }}, and the job's first step must then fail unless `needed` succeeded, before anything else runs,
    with nothing that can skip it, let the job go on after it failed or make it run something else than its script (guard_step_problems)."""
    problems = []
    condition = job_keys(body).get("if", (0, ""))[1]
    if re.sub(r"\s+", "", condition) not in ("${{!cancelled()}}", "!cancelled()"):
        problems.append(SKIPPED_WHEN_NEEDS_FAIL)
    problems += guard_step_problems(workflow, body)
    step = "\n".join(first_step(body))
    variables = re.findall(r"^\s*([A-Za-z_][A-Za-z0-9_]*):\s*\$\{\{\s*needs\." + re.escape(needed) + r"\.result\s*\}\}\s*(?:#.*)?$", step, re.M)
    if not any(f'"${variable}" != success' in step for variable in variables) or "exit 1" not in step:
        problems.append(f"its first step does not stop the job unless {needed} succeeded")
    return problems


def unguarded_required_jobs(workflow: str, required: set[str]) -> dict[str, list[str]]:
    """Each job that `required` names and that needs a job that unpacks the cache, directly or through other jobs, with what keeps it
    from failing when that job failed. The guard belongs on each job it needs directly on the way: a job's needs context holds only those,
    and a job skipped on the way is not a success either."""
    bodies = job_bodies(workflow)
    caching = set(cache_jobs(workflow))
    needs = {job: job_needs(body) for job, body in bodies.items()}

    def reaches_the_cache(job: str, seen: frozenset[str] = frozenset()) -> bool:
        return job in caching or any(reaches_the_cache(needed, seen | {job}) for needed in needs.get(job, []) if needed not in seen)

    result: dict[str, list[str]] = {}
    for job, body in bodies.items():
        if job_keys(body).get("name", (0, ""))[1] not in required:
            continue
        for needed in (name for name in needs[job] if reaches_the_cache(name)):
            result.setdefault(job, []).extend(guard_problems(workflow, body, needed))
    return result


# What a job that installs the lock's packages must set on CodeQL's init action, so that the action restores none of its caches, which
# actions/cache would unpack as root in the job's container: the TRAP cache, which it restores by default on GitHub's runners, the cache of
# build dependencies, and the overlay-base database cache, which GitHub's feature flags could switch on (FU-31).
CODEQL_NO_CACHE = {("with", "trap-caching"): "false", ("with", "dependency-caching"): "false", ("env", "CODEQL_OVERLAY_DATABASE_MODE"): "none"}
# CodeQL's init action, named in any letter case.
NAMES_CODEQL_INIT = re.compile(r"codeql-action/init\b", re.I)


def codeql_cache_problems(body: list[str]) -> list[str]:
    """The settings that a job's steps with CodeQL's init action lack for it to restore no cache, and every line of the job but a comment
    that names the action outside a step that uses it as this reader reads it (such as a uses: written as a block scalar)."""
    problems = []
    recognised: set[int] = set()
    for start, end in step_ranges(body):
        step = body[start:end]
        if action_ref(step, CODEQL_INIT) is None:
            continue
        recognised.update(range(start, end))
        for (mapping, key), value in CODEQL_NO_CACHE.items():
            # An input in any letter case, as the action reads it; a variable in its exact letter case, as Linux, where the job runs, reads it.
            found = step_input(step, key) if mapping == "with" else step_mapping(step, mapping).get(key)
            if found != value:
                problems.append(f"its codeql-action/init step does not set {key}: {value} in its {mapping}")
    problems += [
        f"it names CodeQL's init action outside a step that this test reads: {line.strip()}"
        for index, line in enumerate(body)
        if index not in recognised and NAMES_CODEQL_INIT.search(line)
    ]
    return problems


# download-artifact's inputs that choose artifacts by name, or from another run or repository.
REFUSED_INPUTS = {
    "name": "downloads an artifact by its name, which a later upload in the same run can take over",
    "pattern": "downloads the artifacts whose names match a pattern, which later uploads in the same run can take over",
    "github-token": "downloads from another run or repository",
    "repository": "downloads from another repository",
    "run-id": "downloads from another run",
}
NO_IDS = "gives no artifact-ids, so it downloads every artifact of the run"
# download-artifact, named in any letter case.
NAMES_DOWNLOAD = re.compile(r"download-artifact", re.I)

Read = tuple[str, "str | None"]  # an output that a consuming job reads, and the matrix value of the run that reads it, if it reads one per run


def needed_outputs(expression: str, consumer: str, body: list[str]) -> tuple[str, list[Read]] | str:
    """The job that `expression` reads from and the outputs it reads: "${{ needs.<job>.outputs.<output> }}", or, one per run of the
    consuming job's matrix, "${{ needs.<job>.outputs[format('{0}<suffix>', matrix.<key>)] }}". A string says why it is not an output of a
    job that the consuming job needs."""
    plain = re.fullmatch(r"\$\{\{\s*needs\.([A-Za-z0-9_-]+)\.outputs\.([A-Za-z0-9_-]+)\s*\}\}", expression)
    per_run = re.fullmatch(
        r"\$\{\{\s*needs\.([A-Za-z0-9_-]+)\.outputs\[\s*format\(\s*'\{0\}([A-Za-z0-9_-]*)'\s*,\s*matrix\.([A-Za-z0-9_-]+)\s*\)\s*\]\s*\}\}",
        expression,
    )
    match = plain or per_run
    if match is None:
        return f"{expression} is not an output of a job it needs"
    if match.group(1) not in job_needs(body):
        return f"{expression} is an output of the job {match.group(1)}, which it does not need"
    if plain is not None:
        return plain.group(1), [(plain.group(2), None)]
    values = matrix_values(consumer, body, per_run.group(3))
    if not values:
        return f"{expression} reads matrix.{per_run.group(3)}, which its matrix does not give"
    return per_run.group(1), [(f"{value}{per_run.group(2)}", value) for value in values]


def producing_step(producer: str, body: list[str], read: Read) -> list[str] | str:
    """The step of `producer` whose artifact-id output the producing job's output read[0] passes on, or why it is not one: in a job
    without a matrix "${{ steps.<id>.outputs.artifact-id }}"; in a matrix job, whose runs share one set of outputs, only
    "${{ matrix.<key> == '<value>' && steps.<id>.outputs.artifact-id || '' }}", with the consuming run's value, so that no other run sets
    it."""
    output, value = read
    keys = job_keys(body)
    expression = mapping_below(body, keys["outputs"][0]).get(output) if "outputs" in keys else None
    if expression is None:
        return f"the job {producer} has no output {output}"
    if matrix_lines(body) is None:
        match = re.fullmatch(r"\$\{\{\s*steps\.([A-Za-z0-9_-]+)\.outputs\.artifact-id\s*\}\}", expression)
        if match is None:
            return f"the output {output} of the job {producer} is not the artifact-id output of one of its steps"
        step_id = match.group(1)
    else:
        match = re.fullmatch(r"\$\{\{\s*matrix\.([A-Za-z0-9_-]+)\s*==\s*'([^']*)'\s*&&\s*steps\.([A-Za-z0-9_-]+)\.outputs\.artifact-id\s*\|\|\s*''\s*\}\}", expression)
        if match is None or match.group(2) != value or match.group(2) not in matrix_values(producer, body, match.group(1)):
            return f"the output {output} of the matrix job {producer} is not set by the run of its matrix value {value or '(none read)'} alone"
        step_id = match.group(3)
    for step in job_steps(body):
        if step_keys(step).get("id", (0, None))[1] == step_id:
            return step
    return f"the job {producer} has no step {step_id}"


def stops_unless_number(script: list[str], variable: str) -> bool:
    """Whether a script stops the job unless the variable holds a positive whole number: a case that exits for '' | 0* | *[!0-9]*."""
    line = f'case "${variable}" in'
    start = script.index(line) if line in script else -1
    if start < 0 or start + 1 >= len(script) or script[start + 1] != "'' | 0* | *[!0-9]*)":
        return False
    end = script.index(";;", start) if ";;" in script[start:] else len(script)
    return "exit 1" in script[start + 2 : end]


def first_step_checks_number(body: list[str], expression: str) -> bool:
    """Whether the first step of a job reads `expression` into a variable of its env: and stops the job unless it holds a number."""
    step = first_step(body)
    script = step_script(step)
    return any(value == expression and stops_unless_number(script, variable) for variable, value in step_mapping(step, "env").items())


def upload_problem(producer: str, output: str, step: list[str]) -> str | None:
    """Why the step whose artifact-id a producing job's output passes on is not an upload-artifact step pinned to a full commit SHA, if it
    is not."""
    ref = action_ref(step, UPLOAD)
    if ref is None:
        return f"the output {output} of the job {producer} does not come from actions/upload-artifact"
    if not FULL_SHA.fullmatch(ref):
        return f"the output {output} of the job {producer} comes from an actions/upload-artifact step that {NOT_PINNED}"
    return None


def download_problems(workflow: str) -> dict[str, list[str]]:
    """What is wrong with each download-artifact step of a workflow, by job and step: it must be pinned to a full commit SHA and give
    artifact-ids, read from the output of a job it needs that passes on the artifact-id of an upload-artifact step pinned the same way,
    and the job's first step must stop it unless the ID is a number, with nothing that can skip that step, let the job go on after it failed
    or make it run something else than its script; it must not choose artifacts by name or pattern, or from another run or repository."""
    bodies = job_bodies(workflow)
    result: dict[str, list[str]] = {}
    for job, body in bodies.items():
        for number, step in enumerate(job_steps(body), start=1):
            ref = action_ref(step, DOWNLOAD)
            if ref is None:
                continue
            problems = result.setdefault(f"{job}, step {number}", [])
            if not FULL_SHA.fullmatch(ref):
                problems.append(NOT_PINNED)
            problems += [f"{reason} ({key}:)" for key, reason in REFUSED_INPUTS.items() if step_input(step, key) is not None]
            ids = step_input(step, "artifact-ids")
            source = None if ids is None else needed_outputs(ids, job, body)
            if source is None:
                problems.append(NO_IDS)
            elif isinstance(source, str):
                problems.append(source)
            else:
                producer, reads = source
                for read in reads:
                    found = producing_step(producer, bodies.get(producer, []), read)
                    problem = found if isinstance(found, str) else upload_problem(producer, read[0], found)
                    if problem is not None:
                        problems.append(problem)
                if not first_step_checks_number(body, ids or ""):
                    problems.append(f"its job's first step does not stop the job unless {ids} is a number")
            problems += guard_step_problems(workflow, body)
    return result


def unchecked_download_lines(workflow: str) -> list[str]:
    """The lines of a workflow, comments aside, that name download-artifact, in any letter case, outside a step that download_problems
    checks: a step that uses it in a form that the reader does not take as the action, such as a uses: written as a block scalar, would
    download unchecked."""
    found = []
    in_jobs = False
    for line in content_lines(workflow):
        if indent_of(line) == 0:
            entry = key_of(line)
            in_jobs = entry is not None and entry[1] == "jobs"
        if not in_jobs and NAMES_DOWNLOAD.search(line):
            found.append(line.strip())
    for job, body in job_bodies(workflow).items():
        checked: set[int] = set()
        for start, end in step_ranges(body):
            if action_ref(body[start:end], DOWNLOAD) is not None:
                checked.update(range(start, end))
        found += [f"{job}: {line.strip()}" for index, line in enumerate(body) if index not in checked and NAMES_DOWNLOAD.search(line)]
    return found


# A step's uses: as a local action (./ and .\ name the checked-out files, $/ the workflow's own repository), as a Docker image, and in the
# one form in which the checks recognise an action (action_ref), its name (owner, repository and path) captured (FU-41, as
# .github/supply-chain/test_shared_workflows.py). GitHub runs docker:// (in lower case only) as a Docker image, ./, .\ and $/ as local
# actions, and splits any other uses: at its @ and then at both / and \, leaving empty parts out (actions/runner,
# src/Sdk/WorkflowParser/Conversion/WorkflowTemplateConverter.cs); the parts after the repository become the action's path, . and ..
# included, which the runner joins to the action's folder without normalising it (src/Runner.Worker/ActionManager.cs). The check refuses
# docker:// in any letter case, which only refuses more.
LOCAL_ACTION = re.compile(r"\.[/\\]|\$/")
DOCKER_IMAGE = re.compile(r"docker://", re.I)
ACTION_FORM = re.compile(r"([A-Za-z0-9_-][A-Za-z0-9_.-]*(?:/[A-Za-z0-9_.-]+)+)@[^\s@]+")


def uses_problem(uses: str) -> str | None:
    """Why a step's uses: is not an action in the form in which the checks recognise one (action_ref), if it is not: a local action or a
    Docker image, inside which no check looks; another spelling than <owner>/<repository>[/<path>]@<ref> with one / between its parts
    (by the runner's source, actions\\download-artifact@… runs download-artifact); a part that is . or .. (github/codeql-action/./init@…
    runs CodeQL's init action, whose path codeql_cache_problems compares as written); or a repository whose name ends in .git, which the
    checks do not take for the repository and whose resolution by GitHub nobody has shown."""
    if LOCAL_ACTION.match(uses):
        return "a local action, inside which no check looks"
    if DOCKER_IMAGE.match(uses):
        return "a Docker image, inside which no check looks"
    form = ACTION_FORM.fullmatch(uses)
    if form is None:
        return "not <owner>/<repository>[/<path>]@<ref> with one / between its parts, the form in which the checks recognise an action"
    parts = form.group(1).split("/")
    if any(part in (".", "..") for part in parts):
        return "a part . or .., which the runner keeps in the action's path, while the checks compare the path as written"
    if parts[1].lower().endswith(".git"):
        return "a repository whose name ends in .git, which the checks do not take for the repository"
    return None


def uses_problems(workflow: str) -> list[str]:
    """Each job of a workflow that calls another workflow (a uses: of the job's own), whose steps no check reads, and each step whose uses:
    uses_problem refuses (FU-41)."""
    problems = []
    for job, body in job_bodies(workflow).items():
        called = job_keys(body).get("uses")
        if called is not None:
            problems.append(f"{job}: it calls the workflow {called[1]}, whose steps no check reads")
        for number, step in enumerate(job_steps(body), start=1):
            uses = step_keys(step).get("uses")
            problem = None if uses is None else uses_problem(uses[1])
            if uses is not None and problem is not None:
                problems.append(f"{job}, step {number}: {uses[1]}: {problem}")
    return problems


# apt, its --snapshot option, or a snapshot ID such as 20261111T000000Z (for example a workflow variable that holds one).
APT_COMMAND = re.compile(
    r"\bapt(?:-get)?\s+(?:-\S+\s+)*(?:install|update|upgrade|dist-upgrade|full-upgrade)\b|--snapshot\b|\bapt-get\b|\b\d{8}T\d{6}Z\b"
)


def apt_lines(workflow: str) -> list[str]:
    """The lines of a workflow, comments aside (whole comment lines and trailing comments), that run apt or name a snapshot date."""
    return [line.strip() for line in workflow.splitlines() if not line.lstrip().startswith("#") and APT_COMMAND.search(re.sub(r"\s+#.*$", "", line))]


def workflows(folder: Path = WORKFLOWS) -> dict[str, str]:
    """The workflows in `folder` (by default .github/workflows), by file name: GitHub runs those named *.yml and *.yaml. Each is read as
    bytes, so that a carriage return that does not end a line reaches the reader, which Python's text mode would read as a line feed.
    Raises ReadError, naming the file and the line, for a workflow that this reader cannot read."""
    result = {}
    for path in sorted(folder.iterdir(), key=lambda path: path.name):
        if not re.search(r"\.ya?ml$", path.name, re.I):
            continue
        text = path.read_bytes().decode("utf-8")
        try:
            workflow_lines(text)
        except ReadError as error:
            raise ReadError(f"{path.name}: {error}") from None
        result[path.name] = text
    return result


class TheLock(unittest.TestCase):
    def test_the_lock_is_well_formed_and_its_plan_installs_every_package_it_unpacks(self) -> None:
        lock = parse_lock(LOCK.read_text(encoding="utf-8"))
        self.assertEqual(lock_problems(lock), [])

    def test_every_job_that_installs_the_lock_runs_in_its_base_image(self) -> None:
        lock = parse_lock(LOCK.read_text(encoding="utf-8"))
        found = {}
        for name, text in workflows().items():
            for job, image in installing_jobs(text).items():
                found[f"{name}: {job}"] = image
                with self.subTest(job=f"{name}: {job}"):
                    self.assertEqual(image, lock.image, f"{name}: job {job} installs {LOCK.name} but runs in another image than its header names")
        # The jobs X-005 moved into containers; if the reader stopped finding them, the check above would pass without checking anything.
        self.assertLessEqual({"ci.yml: linux", "ci.yml: sanitizers", "codeql.yml: cpp-analysis"}, set(found))

    def test_no_workflow_runs_apt_or_names_a_snapshot(self) -> None:
        for name, text in workflows().items():
            with self.subTest(workflow=name):
                self.assertEqual(apt_lines(text), [], f"{name} runs apt or names a snapshot date; install from {LOCK.name} instead")

    def test_no_job_that_installs_the_lock_unpacks_a_cache(self) -> None:
        found = set()
        for name, text in workflows().items():
            with self.subTest(workflow=name):
                both = sorted(set(installing_jobs(text)) & set(cache_jobs(text)))
                self.assertEqual(both, [], f"{name}: these jobs install {LOCK.name} and restore or save a cache; restore it in a job of its own")
            bodies = job_bodies(text)
            for job in installing_jobs(text):
                if any(action_ref(step, CODEQL_INIT) is not None for step in job_steps(bodies[job])):
                    found.add(f"{name}: {job}")
                with self.subTest(job=f"{name}: {job}"):
                    self.assertEqual(codeql_cache_problems(bodies[job]), [], f"{name}: job {job} installs {LOCK.name} and lets CodeQL restore a cache")
        # The job that installs the lock and runs CodeQL; if the reader stopped finding it, the check above would pass without checking it.
        self.assertIn("codeql.yml: cpp-analysis", found)

    def test_the_jobs_that_unpack_the_cache_run_without_a_container_may_only_read_and_keep_the_artifact_for_a_day(self) -> None:
        found = set()
        for name, text in workflows().items():
            for job, body in cache_jobs(text).items():
                found.add(f"{name}: {job}")
                with self.subTest(job=f"{name}: {job}"):
                    self.assertIsNone(container_image(body), f"{name}: job {job} restores a cache in a container")
                    self.assertEqual(write_permissions(body), [], f"{name}: job {job} restores a cache and may write")
                    self.assertEqual([line.strip() for line in body if "retention-days:" in line], ["retention-days: 1"])
        # The jobs FU-31 added; if the reader stopped finding them, the checks above would pass without checking anything.
        self.assertLessEqual({"ci.yml: ubuntu-packages", "codeql.yml: ubuntu-packages"}, found)

    def test_the_required_jobs_that_need_a_job_that_unpacks_the_cache_fail_instead_of_being_skipped(self) -> None:
        found = set()
        for name, text in workflows().items():
            for job, problems in unguarded_required_jobs(text, REQUIRED_CHECKS).items():
                found.add(f"{name}: {job}")
                with self.subTest(job=f"{name}: {job}"):
                    self.assertEqual(problems, [], f"{name}: job {job} is a required check that a failed job it needs could skip")
        # The required jobs that need a job that unpacks the cache (FU-31): ci.yml's linux and sanitizers directly, and codeql.yml's cpp
        # ("CodeQL (c-cpp)") through cpp-analysis. If the reader stopped finding them, or a job lost its name in REQUIRED_CHECKS, the
        # check above would pass without checking anything.
        self.assertLessEqual({"ci.yml: linux", "ci.yml: sanitizers", "codeql.yml: cpp"}, found)


class TheArtifacts(unittest.TestCase):
    """The artifacts that the jobs of every workflow hand each other (FU-36)."""

    def test_every_workflow_is_one_that_the_reader_reads(self) -> None:
        # workflows() raises, naming the file and the line, for one that it cannot read; these are the workflows that the checks need.
        self.assertLessEqual({"ci.yml", "codeql.yml", "scorecard.yml"}, set(workflows()))

    def test_every_artifact_is_downloaded_by_the_id_of_a_needed_jobs_upload_which_the_job_checks_first(self) -> None:
        found = set()
        for name, text in workflows().items():
            for where, problems in download_problems(text).items():
                found.add(f"{name}: {where}")
                with self.subTest(download=f"{name}: {where}"):
                    self.assertEqual(problems, [], f"{name}: {where} downloads an artifact otherwise than by a checked ID, or behind a guard that can be skipped")
            with self.subTest(workflow=name):
                self.assertEqual(unchecked_download_lines(text), [], f"{name}: lines that name download-artifact outside the steps checked")
        # The downloads FU-36 moved to IDs; if the reader stopped finding them, the checks above would pass without checking anything.
        self.assertEqual(
            found,
            {
                "ci.yml: linux, step 4",
                "ci.yml: sanitizers, step 4",
                "codeql.yml: analyze, step 3",
                "codeql.yml: cpp-analysis, step 4",
                "codeql.yml: cpp, step 3",
                "scorecard.yml: upload, step 3",
            },
        )

    def test_every_step_uses_an_action_in_the_form_that_the_checks_recognise_and_no_job_calls_another_workflow(self) -> None:
        read = 0
        for name, text in workflows().items():
            with self.subTest(workflow=name):
                self.assertEqual(uses_problems(text), [], f"{name}: a local action, a Docker image, an action in another spelling, or a call of another workflow")
                # Every uses: of the workflow is a step's or a job's that the check read: one that it did not read fails here instead of
                # passing unchecked.
                bodies = list(job_bodies(text).values())
                uses = sum("uses" in job_keys(body) for body in bodies) + sum("uses" in step_keys(step) for body in bodies for step in job_steps(body))
                self.assertEqual(uses, len([line for line in workflow_lines(text) if re.match(r" *(?:- )?uses:", line)]))
                read += uses
        # If the reader stopped finding the steps' uses:, the check above would pass without checking anything.
        self.assertGreater(read, 0)


EXAMPLE_LOCK = """\
# comment
format 1
image docker.io/library/buildpack-deps:noble-scm@sha256:94ed690dd634b8b2f531eaa742fde9b1264077cd8ea695a3b960bd104ae4c481
created 2026-10-26T23:50:00.169696607Z
architecture amd64
snapshot 20261111T000000Z
request hello
unpack libhello1 1:1.0-1 amd64 pool/main/h/hello/libhello1_1.0-1_amd64.deb 1234 0000000000000000000000000000000000000000000000000000000000000001
unpack hello 2.10-3build2 amd64 pool/main/h/hello/hello_2.10-3build2_amd64.deb 5678 0000000000000000000000000000000000000000000000000000000000000002
configure libhello1 1:1.0-1
configure hello 2.10-3build2
"""

EXAMPLE_WORKFLOW = """\
name: Example
on:
  pull_request:
jobs:
  inside:
    runs-on: ubuntu-24.04
    container:
      image: docker.io/library/buildpack-deps:noble-scm@sha256:94ed690dd634b8b2f531eaa742fde9b1264077cd8ea695a3b960bd104ae4c481 # created 2026-10-26
    steps:
      - run: sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"
  inline:
    runs-on: ubuntu-24.04
    container: docker.io/library/ubuntu:24.04@sha256:fe81560990fae86dc4743202b2cb4d3df98d0bcf949173cecef15ce1127ef852
    steps:
      - name: Install
        run: |
          sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"
  outside:
    runs-on: ubuntu-24.04
    steps:
      - run: sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock /tmp/cache
  other:
    runs-on: ubuntu-24.04
    steps:
      # sh scripts/ubuntu-packages.sh install is only mentioned here
      - run: echo hello
"""

EXAMPLE_CACHE_WORKFLOW = """\
name: Example
on:
  pull_request:
jobs:
  files:
    runs-on: ubuntu-24.04
    permissions:
      contents: read # check out the repository
    steps:
      - uses: actions/cache/restore@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 # v6.1.0
      - run: sh scripts/ubuntu-packages.sh fetch deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"
      - uses: actions/upload-artifact@cf430e030ddbb5b0abf93d22962f4752f3646cd9 # v7.0.2
        with:
          retention-days: 1
  both:
    runs-on: ubuntu-24.04
    container: docker.io/library/ubuntu:24.04@sha256:fe81560990fae86dc4743202b2cb4d3df98d0bcf949173cecef15ce1127ef852
    permissions: write-all
    steps:
      - name: Restore
        uses: actions/cache@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 # v6.1.0
      - run: sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"
  writer:
    runs-on: ubuntu-24.04
    permissions:
      contents: read
      actions: write # for example to delete caches
    steps:
      - uses: actions/cache/save@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 # v6.1.0
  installer:
    runs-on: ubuntu-24.04
    steps:
      # uses: actions/cache/restore@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 is only mentioned here
      - run: sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"
  spelled:
    runs-on: ubuntu-24.04
    steps:
      - uses: Actions/Cache/Restore@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 # v6.1.0, which GitHub finds in any letter case
  quoted:
    runs-on: ubuntu-24.04
    permissions:
      contents: 'write'
    steps:
      - uses: "actions/cache@55cc8345863c7cc4c66a329aec7e433d2d1c52a9"
  block:
    runs-on: ubuntu-24.04
    steps:
      - uses: |-
          actions/cache/save@55cc8345863c7cc4c66a329aec7e433d2d1c52a9
"""


EXAMPLE_GUARD_WORKFLOW = """\
name: Example
on:
  pull_request:
jobs:
  files:
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/cache/restore@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 # v6.1.0
  other:
    runs-on: ubuntu-24.04
    steps:
      - run: echo other
  guarded:
    name: Guarded
    needs: files
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    steps:
      - name: Stop unless the files were fetched
        env:
          RESULT: ${{ needs.files.result }}
        run: |
          if [ "$RESULT" != success ]; then
            exit 1
          fi
      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1
  listed:
    name: Listed
    needs:
      - other
      - files
    if: "!cancelled()"
    runs-on: ubuntu-24.04
    steps:
      - env:
          FILES: ${{ needs.files.result }} # the job that unpacks the cache
        run: if [ "$FILES" != success ]; then exit 1; fi
  skipped:
    name: Skipped
    needs: [other, files]
    runs-on: ubuntu-24.04
    steps:
      - env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  always:
    name: Always
    needs: files
    if: ${{ always() }}
    runs-on: ubuntu-24.04
    steps:
      - env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  late:
    name: Late
    needs: files
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1
      - env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  wrong-job:
    name: Wrong job
    needs: [other, files]
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    steps:
      - env:
          RESULT: ${{ needs.other.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  step-if:
    name: Step if
    needs: files
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    steps:
      - if: ${{ github.event_name == 'push' }}
        env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  step-continues:
    name: Step continues
    needs: files
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    steps:
      - name: Stop unless the files were fetched
        continue-on-error: true
        env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  job-continues:
    name: Job continues
    needs: files
    if: ${{ !cancelled() }}
    continue-on-error: ${{ github.event_name != 'push' }}
    runs-on: ubuntu-24.04
    steps:
      - env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  step-shell:
    name: Step shell
    needs: files
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    steps:
      - shell: true {0}
        env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  job-shell:
    name: Job shell
    needs: files
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    defaults:
      run:
        shell: true {0}
    steps:
      - env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  bash-env:
    name: Bash env
    needs: files
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    env:
      BASH_ENV: /etc/hostname
    steps:
      - env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  shellopts:
    name: Shellopts
    needs: files
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    steps:
      - env:
          SHELLOPTS: noexec
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  container-env:
    name: Container env
    needs: files
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    container:
      image: docker.io/library/ubuntu:24.04@sha256:fe81560990fae86dc4743202b2cb4d3df98d0bcf949173cecef15ce1127ef852
      env:
        SHELLOPTS: noexec
    steps:
      - env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  env-expression:
    name: Env expression
    needs: files
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    env: ${{ fromJSON(vars.ENVIRONMENT) }}
    steps:
      - env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  not-required:
    name: Not required
    needs: files
    runs-on: ubuntu-24.04
    steps:
      - run: echo a failed files job skips this job, and no ruleset requires it
  upload:
    name: Upload
    needs: not-required
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    steps:
      - env:
          RESULT: ${{ needs.not-required.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  upload-skipped:
    name: Upload skipped
    needs: not-required
    runs-on: ubuntu-24.04
    steps:
      - env:
          RESULT: ${{ needs.not-required.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  upload-far-guard:
    name: Upload far guard
    needs: not-required
    if: ${{ !cancelled() }}
    runs-on: ubuntu-24.04
    steps:
      # A job's needs context holds only the jobs it needs directly: needs.files is empty here, so this guard checks nothing useful.
      - env:
          RESULT: ${{ needs.files.result }}
        run: if [ "$RESULT" != success ]; then exit 1; fi
  unrelated:
    name: Unrelated
    needs: other
    runs-on: ubuntu-24.04
    steps:
      - run: echo needs no job that unpacks the cache
"""

EXAMPLE_CODEQL_WORKFLOW = """\
name: Example
on:
  pull_request:
jobs:
  without:
    runs-on: ubuntu-24.04
    steps:
      - run: sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"
      - name: Initialize CodeQL
        uses: github/codeql-action/init@33d7b85da1a04171e211befe2c739303b9a4c066 # v4.39.3
        with:
          languages: c-cpp
  partly:
    runs-on: ubuntu-24.04
    steps:
      - run: sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"
      - uses: github/codeql-action/init@33d7b85da1a04171e211befe2c739303b9a4c066 # v4.39.3
        env:
          CODEQL_OVERLAY_DATABASE_MODE: overlay
        with:
          languages: c-cpp
          trap-caching: "false" # quoted, which YAML reads as the same string
          dependency-caching: true
  with:
    runs-on: ubuntu-24.04
    steps:
      - run: sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"
      - uses: github/codeql-action/init@33d7b85da1a04171e211befe2c739303b9a4c066 # v4.39.3
        env:
          CODEQL_OVERLAY_DATABASE_MODE: none
        with:
          languages: c-cpp
          trap-caching: false
          dependency-caching: false
      - uses: github/codeql-action/analyze@33d7b85da1a04171e211befe2c739303b9a4c066 # v4.39.3
  spelled:
    runs-on: ubuntu-24.04
    steps:
      - run: sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"
      - uses: GitHub/CodeQL-Action/Init@v4 # which GitHub finds in any letter case, with any ref
        with:
          languages: c-cpp
  block:
    runs-on: ubuntu-24.04
    steps:
      - run: sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"
      - uses: |-
          github/codeql-action/init@33d7b85da1a04171e211befe2c739303b9a4c066
        env:
          CODEQL_OVERLAY_DATABASE_MODE: none
        with:
          trap-caching: false
          dependency-caching: false
  not-installing:
    runs-on: ubuntu-24.04
    steps:
      - uses: github/codeql-action/init@33d7b85da1a04171e211befe2c739303b9a4c066 # v4.39.3
        with:
          languages: actions
"""


# The examples of downloads use this commit for every action, and each "<guard VARIABLE>" line stands for the first step's script that
# stops the job unless VARIABLE holds a positive whole number.
SHA = "9000827ccba6bdab643e8b6fd33ac0654aef8333"


def guard(variable: str) -> str:
    return f"""        run: |
          case "${variable}" in
            '' | 0* | *[!0-9]*)
              exit 1
              ;;
          esac"""


def example(text: str) -> str:
    """An example workflow: "@SHA" replaced by the commit above, and each "<guard VARIABLE>" line by the guard's script."""
    return re.sub(r"^ *<guard ([A-Za-z_]+)>$", lambda match: guard(match.group(1)), text.replace("@SHA", f"@{SHA}"), flags=re.M)


def inserted(text: str, after: str, lines: str) -> str:
    """`text` with `lines` inserted after the one occurrence of `after`."""
    return replaced(text, after, after + lines)


def replaced(text: str, old: str, new: str) -> str:
    """`text` with the one occurrence of `old` replaced by `new`."""
    if text.count(old) != 1:
        raise AssertionError(f"not exactly one {old!r} in the example")
    return text.replace(old, new)


# Downloads, good and broken: the job names say what each one shows.
EXAMPLE_DOWNLOAD_WORKFLOW = example(
    """\
name: Example
jobs:
  build:
    runs-on: ubuntu-24.04
    outputs:
      artifact-id: ${{ steps.upload.outputs.artifact-id }}
      from-run: ${{ steps.record.outputs.artifact-id }}
    steps:
      - run: echo build
      - id: upload
        uses: actions/upload-artifact@SHA # v7.0.2
        with:
          name: package
      - id: record
        run: echo "artifact-id=1" >> "$GITHUB_OUTPUT"
  good:
    needs: build
    runs-on: ubuntu-24.04
    steps:
      - env:
          PACKAGE: ${{ needs.build.outputs.artifact-id }}
        <guard PACKAGE>
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.build.outputs.artifact-id }}
  by-name:
    needs: build
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          name: package
  by-pattern-from-another-run:
    needs: build
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          pattern: pack*
          run-id: "12345"
          repository: someone/else
          github-token: ${{ github.token }}
  everything:
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          path: all
  not-needed:
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.build.outputs.artifact-id }}
  literal:
    needs: build
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: "4711"
  not-an-upload:
    needs: build
    runs-on: ubuntu-24.04
    steps:
      - env:
          PACKAGE: ${{ needs.build.outputs.from-run }}
        <guard PACKAGE>
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.build.outputs.from-run }}
  no-output:
    needs: build
    runs-on: ubuntu-24.04
    steps:
      - env:
          PACKAGE: ${{ needs.build.outputs.missing }}
        <guard PACKAGE>
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.build.outputs.missing }}
  unchecked:
    needs: build
    runs-on: ubuntu-24.04
    steps:
      - env:
          PACKAGE: ${{ needs.build.outputs.artifact-id }}
        run: echo "$PACKAGE"
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.build.outputs.artifact-id }}
  checked-later:
    needs: build
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.build.outputs.artifact-id }}
      - env:
          PACKAGE: ${{ needs.build.outputs.artifact-id }}
        <guard PACKAGE>
  checked-for-zero:
    needs: build
    runs-on: ubuntu-24.04
    steps:
      - env:
          PACKAGE: ${{ needs.build.outputs.artifact-id }}
        run: |
          case "$PACKAGE" in
            '' | *[!0-9]*)
              exit 1
              ;;
          esac
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.build.outputs.artifact-id }}
  matrix-build:
    strategy:
      matrix:
        part: [one, two]
    runs-on: ubuntu-24.04
    outputs:
      one-artifact-id: ${{ matrix.part == 'one' && steps.upload.outputs.artifact-id || '' }}
      two-artifact-id: ${{ matrix.part == 'two' && steps.upload.outputs.artifact-id || '' }}
      three-artifact-id: ${{ matrix.part == 'one' && steps.upload.outputs.artifact-id || '' }}
      shared: ${{ steps.upload.outputs.artifact-id }}
    steps:
      - id: upload
        uses: actions/upload-artifact@SHA # v7.0.2
        with:
          name: part-${{ matrix.part }}
  matrix-use:
    needs: matrix-build
    strategy:
      matrix:
        part: [one, two]
    runs-on: ubuntu-24.04
    steps:
      - env:
          PART: ${{ needs.matrix-build.outputs[format('{0}-artifact-id', matrix.part)] }}
        <guard PART>
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.matrix-build.outputs[format('{0}-artifact-id', matrix.part)] }}
  matrix-other-run:
    needs: matrix-build
    strategy:
      matrix:
        part: [one, three]
    runs-on: ubuntu-24.04
    steps:
      - env:
          PART: ${{ needs.matrix-build.outputs[format('{0}-artifact-id', matrix.part)] }}
        <guard PART>
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.matrix-build.outputs[format('{0}-artifact-id', matrix.part)] }}
  matrix-shared:
    needs: matrix-build
    runs-on: ubuntu-24.04
    steps:
      - env:
          PART: ${{ needs.matrix-build.outputs.shared }}
        <guard PART>
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.matrix-build.outputs.shared }}
"""
)

# A job that downloads by the ID of a needed job's upload, behind a guard that stops it unless the ID is a number.
GUARDED_DOWNLOAD = example(
    """\
name: Example
jobs:
  build:
    runs-on: ubuntu-24.04
    outputs:
      artifact-id: ${{ steps.upload.outputs.artifact-id }}
    steps:
      - id: upload
        uses: actions/upload-artifact@SHA # v7.0.2
  use:
    needs: build
    runs-on: ubuntu-24.04
    steps:
      - name: Stop unless the ID is a number
        env:
          ID: ${{ needs.build.outputs.artifact-id }}
        <guard ID>
      - uses: actions/download-artifact@SHA # v8.0.2
        with:
          artifact-ids: ${{ needs.build.outputs.artifact-id }}
"""
)
GUARD_LINE = "      - name: Stop unless the ID is a number\n"
# Where lines go into GUARDED_DOWNLOAD: after the workflow's name, among the consuming job's keys, among its guard's keys, into its env:.
PLACES = {"workflow": "name: Example\n", "job": "    needs: build\n", "step": GUARD_LINE, "env": GUARD_LINE + "        env:\n"}
DOWNLOAD_STEP = f"      - uses: actions/download-artifact@{SHA} # v8.0.2\n        with:\n"
# Each way to keep a guard from stopping its job: where its lines go, the lines, and the problem that the checks report.
GUARD_BREAKS = (
    ("step", "        if: ${{ github.event_name == 'push' }}\n", GUARD_IF),
    ("step", "        continue-on-error: true\n", GUARD_CONTINUES),
    ("job", "    continue-on-error: ${{ github.event_name != 'push' }}\n", JOB_CONTINUES),
    ("step", "        shell: true {0}\n", GUARD_SHELL),
    ("job", "    defaults:\n      run:\n        shell: true {0}\n", default_shell("the job")),
    ("workflow", "defaults:\n  run:\n    shell: true {0}\n", default_shell("the workflow")),
    ("workflow", "env:\n  BASH_ENV: /etc/hostname\n", shell_variable_set("BASH_ENV")),
    ("workflow", "env:\n  SHELLOPTS: noexec\n", shell_variable_set("SHELLOPTS")),
    ("job", "    env:\n      BASH_ENV: /etc/hostname\n", shell_variable_set("BASH_ENV")),
    ("env", "          SHELLOPTS: noexec\n", shell_variable_set("SHELLOPTS")),
    ("job", "    container:\n      image: ubuntu:24.04\n      env:\n        SHELLOPTS: noexec\n", shell_variable_set("SHELLOPTS")),
    ("workflow", "env: ${{ fromJSON(vars.ENVIRONMENT) }}\n", ENV_FROM_EXPRESSION),
    ("job", "    env: ${{ fromJSON(vars.ENVIRONMENT) }}\n", ENV_FROM_EXPRESSION),
    # The variables in any letter case, because Windows reads the names of environment variables so (FU-41).
    ("workflow", "env:\n  bash_env: /etc/hostname\n", shell_variable_set("BASH_ENV")),
    ("job", "    env:\n      Shellopts: noexec\n", shell_variable_set("SHELLOPTS")),
    ("env", "          Bash_Env: /etc/hostname\n", shell_variable_set("BASH_ENV")),
    ("job", "    container:\n      image: ubuntu:24.04\n      env:\n        shellopts: noexec\n", shell_variable_set("SHELLOPTS")),
)
# A key twice in one mapping, which GitHub refuses too, also in another letter case (FU-41).
TWICE = {
    "a key twice": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    needs: build\n"),
    "an input twice, in another letter case": inserted(GUARDED_DOWNLOAD, "        with:\n", "          name: package\n          Name: package\n"),
    "a variable twice, in another letter case": inserted(GUARDED_DOWNLOAD, "          ID: ${{ needs.build.outputs.artifact-id }}\n", "          id: '1'\n"),
}


def compact_steps(text: str) -> str:
    """`text` with the steps of its last job written at the indentation of their key, as YAML allows ("compact" lists)."""
    head, steps = text.rsplit("    steps:\n", 1)
    return head + "    steps:\n" + "".join(line[2:] + "\n" for line in steps.splitlines())


class TheChecksThemselves(unittest.TestCase):
    """Each check on a broken example, so that a check that can no longer fail is noticed (AC-4 of X-005)."""

    def test_a_lock_as_the_script_writes_it_passes(self) -> None:
        lock = parse_lock(EXAMPLE_LOCK)
        self.assertEqual(lock_problems(lock), [])
        self.assertEqual(lock.requests, ["hello"])
        self.assertEqual(len(lock.steps), 4)

    def test_a_snapshot_before_the_image_was_created_is_found(self) -> None:
        lock = parse_lock(EXAMPLE_LOCK.replace("snapshot 20261111T000000Z", "snapshot 20261026T000000Z"))
        self.assertEqual(len(lock_problems(lock)), 1)
        self.assertIn("before the base image was created", lock_problems(lock)[0])
        # The same second as the creation, but the image was created a fraction of a second later.
        lock = parse_lock(EXAMPLE_LOCK.replace("snapshot 20261111T000000Z", "snapshot 20261026T235000Z"))
        self.assertIn("before the base image was created", lock_problems(lock)[0])

    def test_a_package_that_is_unpacked_but_not_configured_is_found(self) -> None:
        lock = parse_lock(EXAMPLE_LOCK.replace("configure hello 2.10-3build2\n", ""))
        self.assertEqual(lock_problems(lock), ["hello is unpacked but never configured"])
        lock = parse_lock(EXAMPLE_LOCK.replace("configure hello 2.10-3build2", "configure hello 2.10-3"))
        self.assertIn("hello 2.10-3 is configured, but not unpacked before at that version", lock_problems(lock))

    def test_a_package_configured_before_it_is_unpacked_is_found(self) -> None:
        lines = EXAMPLE_LOCK.splitlines()
        lines[7:9], lines[9:10] = [lines[9]], lines[7:9]  # configure libhello1 first, then the two unpack lines
        self.assertIn("libhello1 1:1.0-1 is configured, but not unpacked before at that version", lock_problems(parse_lock("\n".join(lines))))

    def test_malformed_locks_are_refused(self) -> None:
        broken = {
            "no digest": EXAMPLE_LOCK.replace("@sha256:94ed690dd634b8b2f531eaa742fde9b1264077cd8ea695a3b960bd104ae4c481", ""),
            "unsorted requests": EXAMPLE_LOCK.replace("request hello\n", "request hello\nrequest abc\n"),
            "a pool path of another package": EXAMPLE_LOCK.replace("pool/main/h/hello/hello_2.10", "pool/main/h/hello/other_2.10"),
            "a path outside the pool": EXAMPLE_LOCK.replace("pool/main/h/hello/hello_", "pool/../h/hello/hello_"),
            "'..' as pool directories": EXAMPLE_LOCK.replace("pool/main/h/hello/hello_", "pool/main/../../hello_"),
            "'.' as a pool directory": EXAMPLE_LOCK.replace("pool/main/h/hello/hello_", "pool/main/h/./hello_"),
            "a short SHA-256": EXAMPLE_LOCK.replace("0000000000000000000000000000000000000000000000000000000000000002", "02"),
            "an unknown line": EXAMPLE_LOCK + "remove hello\n",
            "a missing header line": EXAMPLE_LOCK.replace("architecture amd64\n", ""),
            "no plan": "\n".join(EXAMPLE_LOCK.splitlines()[:7]) + "\n",
        }
        for name, text in broken.items():
            with self.subTest(name), self.assertRaises(ValueError):
                parse_lock(text)

    def test_a_job_in_another_image_or_without_a_container_is_found(self) -> None:
        jobs = installing_jobs(EXAMPLE_WORKFLOW)
        self.assertEqual(
            jobs,
            {
                "inside": "docker.io/library/buildpack-deps:noble-scm@sha256:94ed690dd634b8b2f531eaa742fde9b1264077cd8ea695a3b960bd104ae4c481",
                "inline": "docker.io/library/ubuntu:24.04@sha256:fe81560990fae86dc4743202b2cb4d3df98d0bcf949173cecef15ce1127ef852",
                "outside": None,
            },
        )
        image = parse_lock(EXAMPLE_LOCK).image
        self.assertEqual([job for job, job_image in jobs.items() if job_image != image], ["inline", "outside"])

    def test_a_job_that_installs_and_unpacks_a_cache_or_unpacks_it_in_a_container_or_with_write_access_is_found(self) -> None:
        jobs = cache_jobs(EXAMPLE_CACHE_WORKFLOW)
        # "installer" names actions/cache only in a comment; "spelled", "quoted" and "block" name it in a uses: written otherwise (FU-36).
        self.assertEqual(sorted(jobs), ["block", "both", "files", "quoted", "spelled", "writer"])
        self.assertEqual(sorted(set(installing_jobs(EXAMPLE_CACHE_WORKFLOW)) & set(jobs)), ["both"])
        self.assertEqual(
            {job: container_image(body) is not None for job, body in jobs.items()},
            {"files": False, "both": True, "writer": False, "spelled": False, "quoted": False, "block": False},
        )
        self.assertEqual(
            {job: write_permissions(body) for job, body in jobs.items()},
            {
                "files": [],
                "both": ["permissions: write-all"],
                "writer": ["actions: write # for example to delete caches"],
                "spelled": [],
                "quoted": ["contents: 'write'"],
                "block": [],
            },
        )

    def test_a_required_job_that_a_failed_job_it_needs_could_skip_is_found(self) -> None:
        names = {
            "guarded": "Guarded",
            "listed": "Listed",
            "skipped": "Skipped",
            "always": "Always",
            "late": "Late",
            "wrong-job": "Wrong job",
            "step-if": "Step if",
            "step-continues": "Step continues",
            "job-continues": "Job continues",
            "step-shell": "Step shell",
            "job-shell": "Job shell",
            "bash-env": "Bash env",
            "shellopts": "Shellopts",
            "container-env": "Container env",
            "env-expression": "Env expression",
            "upload": "Upload",
            "upload-skipped": "Upload skipped",
            "upload-far-guard": "Upload far guard",
            "unrelated": "Unrelated",
        }
        problems = unguarded_required_jobs(EXAMPLE_GUARD_WORKFLOW, set(names.values()))
        self.assertEqual(set(problems), set(names) - {"unrelated"})  # "unrelated" needs no job that unpacks the cache, not even through others
        # Through another job: the guard belongs on the job needed directly on the way.
        self.assertEqual(problems["upload"], [])
        self.assertEqual(problems["upload-skipped"], [SKIPPED_WHEN_NEEDS_FAIL])
        self.assertEqual(problems["upload-far-guard"], ["its first step does not stop the job unless not-required succeeded"])
        self.assertEqual((problems["guarded"], problems["listed"]), ([], []))
        self.assertEqual(problems["skipped"], [SKIPPED_WHEN_NEEDS_FAIL])
        self.assertEqual(problems["always"], [SKIPPED_WHEN_NEEDS_FAIL])
        self.assertEqual(problems["late"], ["its first step does not stop the job unless files succeeded"])
        self.assertEqual(problems["wrong-job"], ["its first step does not stop the job unless files succeeded"])
        # A guard that keeps its text but can be skipped, let the job or the run go on after it failed, or run something else than its
        # script (FU-36).
        self.assertEqual(problems["step-if"], [GUARD_IF])
        self.assertEqual(problems["step-continues"], [GUARD_CONTINUES])
        self.assertEqual(problems["job-continues"], [JOB_CONTINUES])
        self.assertEqual(problems["step-shell"], [GUARD_SHELL])
        self.assertEqual(problems["job-shell"], [default_shell("the job")])
        self.assertEqual(problems["bash-env"], [shell_variable_set("BASH_ENV")])
        self.assertEqual(problems["shellopts"], [shell_variable_set("SHELLOPTS")])
        self.assertEqual(problems["container-env"], [shell_variable_set("SHELLOPTS")])
        self.assertEqual(problems["env-expression"], [ENV_FROM_EXPRESSION])
        self.assertEqual(job_needs(job_bodies(EXAMPLE_GUARD_WORKFLOW)["listed"]), ["other", "files"])

    def test_a_guard_that_a_setting_of_its_workflow_can_make_run_something_else_than_its_script_is_found(self) -> None:
        # A guarded required job, after the workflow's own settings.
        workflow = """\
name: Example
{settings}jobs:
  files:
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/cache/restore@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 # v6.1.0
  guarded:
    name: Guarded
    needs: files
    if: ${{{{ !cancelled() }}}}
    runs-on: ubuntu-24.04
    steps:
      - env:
          RESULT: ${{{{ needs.files.result }}}}
        run: if [ "$RESULT" != success ]; then exit 1; fi
"""
        for settings, expected in (
            ("env:\n  OTHER: value\ndefaults:\n  run:\n    working-directory: src\n", []),
            ("defaults:\n  run:\n    shell: true {0}\n", [default_shell("the workflow")]),
            ("env:\n  BASH_ENV: /etc/hostname\n", [shell_variable_set("BASH_ENV")]),
            ("env:\n  SHELLOPTS: noexec\n", [shell_variable_set("SHELLOPTS")]),
            ("env: ${{ fromJSON(vars.ENVIRONMENT) }}\n", [ENV_FROM_EXPRESSION]),
            # In any letter case (FU-41).
            ("env:\n  bash_env: /etc/hostname\n", [shell_variable_set("BASH_ENV")]),
            ("env:\n  Shellopts: noexec\n", [shell_variable_set("SHELLOPTS")]),
        ):
            with self.subTest(settings):
                self.assertEqual(unguarded_required_jobs(workflow.format(settings=settings), {"Guarded"}), {"guarded": expected})

    def test_a_job_that_installs_the_lock_and_lets_codeql_restore_a_cache_is_found(self) -> None:
        bodies = job_bodies(EXAMPLE_CODEQL_WORKFLOW)
        self.assertEqual(sorted(installing_jobs(EXAMPLE_CODEQL_WORKFLOW)), ["block", "partly", "spelled", "with", "without"])
        every_setting = [
            "its codeql-action/init step does not set trap-caching: false in its with",
            "its codeql-action/init step does not set dependency-caching: false in its with",
            "its codeql-action/init step does not set CODEQL_OVERLAY_DATABASE_MODE: none in its env",
        ]
        self.assertEqual(codeql_cache_problems(bodies["without"]), every_setting)
        self.assertEqual(codeql_cache_problems(bodies["partly"]), every_setting[1:])
        self.assertEqual(codeql_cache_problems(bodies["with"]), [])
        # In any letter case and with any ref (FU-36); and a uses: that the reader does not take as the action names it on a line of its own.
        self.assertEqual(codeql_cache_problems(bodies["spelled"]), every_setting)
        self.assertEqual(
            codeql_cache_problems(bodies["block"]),
            ["it names CodeQL's init action outside a step that this test reads: github/codeql-action/init@33d7b85da1a04171e211befe2c739303b9a4c066"],
        )

    def test_a_workflow_that_runs_apt_is_found(self) -> None:
        self.assertEqual(apt_lines(EXAMPLE_WORKFLOW), [])
        self.assertEqual(len(apt_lines("      - run: sudo apt-get install -y libgl-dev\n")), 1)
        self.assertEqual(len(apt_lines("      - run: apt -y install zstd\n")), 1)
        self.assertEqual(len(apt_lines("      run: dpkg-query --snapshot 1\n")), 1)
        self.assertEqual(len(apt_lines("      # sudo apt-get update --snapshot 20261027T000000Z\n")), 0)
        # A bare snapshot ID outside a comment, such as the value of the old UBUNTU_SNAPSHOT variable, is found; one only in a comment is not.
        self.assertEqual(len(apt_lines("  UBUNTU_SNAPSHOT: 20261027T000000Z # for apt --snapshot\n")), 1)
        self.assertEqual(len(apt_lines("        run: echo 20261111T000000Z\n")), 1)
        self.assertEqual(len(apt_lines("    # the lock's snapshot, 20261111T000000Z\n")), 0)
        self.assertEqual(len(apt_lines("      image: buildpack-deps@sha256:94ed # created 2026-10-26T23:50:00Z, snapshot 20261111T000000Z\n")), 0)

    def test_every_download_that_is_not_by_the_id_of_a_needed_jobs_upload_or_whose_id_its_job_does_not_check_first_is_found(self) -> None:
        build_id = "${{ needs.build.outputs.artifact-id }}"
        unchecked = f"its job's first step does not stop the job unless {build_id} is a number"
        self.assertEqual(
            download_problems(EXAMPLE_DOWNLOAD_WORKFLOW),
            {
                "good, step 2": [],
                "by-name, step 1": [f"{REFUSED_INPUTS['name']} (name:)", NO_IDS],
                "by-pattern-from-another-run, step 1": [
                    f"{REFUSED_INPUTS['pattern']} (pattern:)",
                    f"{REFUSED_INPUTS['github-token']} (github-token:)",
                    f"{REFUSED_INPUTS['repository']} (repository:)",
                    f"{REFUSED_INPUTS['run-id']} (run-id:)",
                    NO_IDS,
                ],
                "everything, step 1": [NO_IDS],
                "not-needed, step 1": [f"{build_id} is an output of the job build, which it does not need"],
                "literal, step 1": ["4711 is not an output of a job it needs"],
                "not-an-upload, step 2": ["the output from-run of the job build does not come from actions/upload-artifact"],
                "no-output, step 2": ["the job build has no output missing"],
                "unchecked, step 2": [unchecked],
                "checked-later, step 1": [unchecked],
                # A guard that lets 0 and IDs with leading zeros through.
                "checked-for-zero, step 2": [unchecked],
                "matrix-use, step 2": [],
                # The run of "three" reads an output that the run of "one" sets.
                "matrix-other-run, step 2": ["the output three-artifact-id of the matrix job matrix-build is not set by the run of its matrix value three alone"],
                # A matrix job's runs share one set of outputs: an output that every run sets belongs to none of them.
                "matrix-shared, step 2": ["the output shared of the matrix job matrix-build is not set by the run of its matrix value (none read) alone"],
            },
        )

    def test_download_artifact_and_upload_artifact_are_recognised_in_any_letter_case_and_with_any_ref(self) -> None:
        by_name = f"{REFUSED_INPUTS['name']} (name:)"
        self.assertEqual(download_problems(GUARDED_DOWNLOAD), {"use, step 2": []})
        for spelling, expected in (
            (f"Actions/Download-Artifact@{SHA}", [by_name]),
            (f"ACTIONS/download-artifact/sub/@{SHA}", [by_name]),
            ("actions/download-artifact@v8.0.2", [NOT_PINNED, by_name]),
            (f"actions/download-artifact@{SHA.upper()}", [NOT_PINNED, by_name]),
        ):
            with self.subTest(spelling):
                text = GUARDED_DOWNLOAD.replace(DOWNLOAD_STEP, f"      - uses: {spelling}\n        with:\n          name: package\n")
                self.assertEqual(download_problems(text), {"use, step 2": expected})
        for spelling, expected in (
            (f"Actions/Upload-Artifact@{SHA}", []),
            ("actions/upload-artifact@main", [f"the output artifact-id of the job build comes from an actions/upload-artifact step that {NOT_PINNED}"]),
        ):
            with self.subTest(spelling):
                self.assertEqual(download_problems(GUARDED_DOWNLOAD.replace(f"actions/upload-artifact@{SHA}", spelling)), {"use, step 2": expected})

    def test_a_line_that_names_download_artifact_outside_a_step_that_the_checks_read_is_found(self) -> None:
        self.assertEqual(unchecked_download_lines(GUARDED_DOWNLOAD), [])
        # A uses: written as a literal block scalar, which the reader does not take as the action, while GitHub runs it as one.
        block = GUARDED_DOWNLOAD.replace(DOWNLOAD_STEP, f"      - uses: |-\n          actions/download-artifact@{SHA}\n        with:\n          name: package\n")
        self.assertEqual(download_problems(block), {})
        self.assertEqual(unchecked_download_lines(block), [f"use: actions/download-artifact@{SHA}"])
        # Anywhere else but in a comment, in the workflow or in a job.
        elsewhere = inserted(
            inserted(GUARDED_DOWNLOAD, PLACES["workflow"], "env:\n  STEP: Actions/Download-Artifact # the one to use\n"),
            PLACES["job"],
            "    env:\n      STEP: actions/DOWNLOAD-ARTIFACT\n    # actions/download-artifact in a comment\n",
        )
        self.assertEqual(unchecked_download_lines(elsewhere), ["STEP: Actions/Download-Artifact # the one to use", "use: STEP: actions/DOWNLOAD-ARTIFACT"])

    def test_every_way_to_keep_a_downloads_guard_from_stopping_its_job_is_found(self) -> None:
        for place, lines, expected in GUARD_BREAKS:
            with self.subTest(place=place, lines=lines):
                self.assertEqual(download_problems(inserted(GUARDED_DOWNLOAD, PLACES[place], lines)), {"use, step 2": [expected]})
        # Settings that change nothing in how the guard runs: other variables and defaults, and an action's inputs, which reach no shell.
        harmless = inserted(GUARDED_DOWNLOAD, PLACES["workflow"], "env:\n  OTHER: value\ndefaults:\n  run:\n    working-directory: src\n")
        harmless = inserted(harmless, PLACES["job"], "    env:\n      OTHER: value\n")
        harmless = inserted(harmless, "        with:\n", "          env: production\n          BASH_ENV: an input of the action\n")
        self.assertEqual(download_problems(harmless), {"use, step 2": []})

    def test_the_inputs_of_an_action_are_read_in_any_letter_case(self) -> None:
        # The runner hands each input to the action as INPUT_<NAME>, the name in upper case, so download-artifact reads these as its own
        # inputs (FU-41).
        for spelling, key in (("Name", "name"), ("PATTERN", "pattern"), ("GitHub-Token", "github-token"), ("Repository", "repository"), ("Run-ID", "run-id")):
            with self.subTest(spelling):
                text = inserted(GUARDED_DOWNLOAD, "        with:\n", f"          {spelling}: x\n")
                self.assertEqual(download_problems(text), {"use, step 2": [f"{REFUSED_INPUTS[key]} ({key}:)"]})
        # The inputs that the checks require, in another letter case, are the same inputs.
        self.assertEqual(download_problems(replaced(GUARDED_DOWNLOAD, "          artifact-ids: ", "          Artifact-IDs: ")), {"use, step 2": []})
        settings = "          trap-caching: false\n          dependency-caching: false\n      - uses: github/codeql-action/analyze"
        spelled = replaced(EXAMPLE_CODEQL_WORKFLOW, settings, settings.replace("trap-caching", "Trap-Caching").replace("dependency-caching", "DEPENDENCY-CACHING"))
        self.assertEqual(codeql_cache_problems(job_bodies(spelled)["with"]), [])
        # A variable is read in its exact letter case, as Linux, where the job runs, reads it: in lower case it does not reach CodeQL there.
        overlay = "          CODEQL_OVERLAY_DATABASE_MODE: none\n        with:\n          languages: c-cpp\n"
        lower = replaced(EXAMPLE_CODEQL_WORKFLOW, overlay, overlay.replace("CODEQL_OVERLAY_DATABASE_MODE", "codeql_overlay_database_mode"))
        self.assertEqual(codeql_cache_problems(job_bodies(lower)["with"]), ["its codeql-action/init step does not set CODEQL_OVERLAY_DATABASE_MODE: none in its env"])

    def test_a_step_that_uses_a_local_action_a_docker_image_or_a_spelling_that_the_checks_do_not_recognise_is_found(self) -> None:
        download = f"      - uses: actions/download-artifact@{SHA} # v8.0.2\n"
        local = "a local action, inside which no check looks"
        docker = "a Docker image, inside which no check looks"
        form = "not <owner>/<repository>[/<path>]@<ref> with one / between its parts, the form in which the checks recognise an action"
        dot_git = "a repository whose name ends in .git, which the checks do not take for the repository"
        self.assertEqual(uses_problems(GUARDED_DOWNLOAD), [])
        # GitHub finds an action's owner and repository in any letter case, and so do the checks.
        self.assertEqual(uses_problems(replaced(GUARDED_DOWNLOAD, download, f"      - uses: Actions/Download-Artifact@{SHA}\n")), [])
        for uses, problem in (
            ("./.github/actions/download", local),
            (".\\.github\\actions\\download", local),
            ("$/.github/actions/download", local),
            ("docker://docker.io/library/alpine:3.22", docker),
            ("DOCKER://docker.io/library/alpine:3.22", docker),
            # By the runner's source, GitHub takes \ for / and leaves empty parts out, so each of these runs download-artifact.
            (f"actions\\download-artifact@{SHA}", form),
            (f"actions//download-artifact@{SHA}", form),
            (f"/actions/download-artifact@{SHA}", form),
            (f"actions/download-artifact/@{SHA}", form),
            ("actions/download-artifact", form),
            # A repository whose name ends in .git, which the checks do not take for the repository.
            (f"actions/download-artifact.git@{SHA}", dot_git),
            (f"actions/download-artifact.GIT@{SHA}", dot_git),
        ):
            with self.subTest(uses):
                self.assertEqual(uses_problems(replaced(GUARDED_DOWNLOAD, download, f"      - uses: {uses}\n")), [f"use, step 2: {uses}: {problem}"])
        # A local action that downloads an artifact by its name passes every other check: none of them looks inside it.
        by_name = replaced(
            GUARDED_DOWNLOAD,
            download + "        with:\n          artifact-ids: ${{ needs.build.outputs.artifact-id }}\n",
            "      - uses: ./.github/actions/download\n        with:\n          name: package\n",
        )
        self.assertEqual((download_problems(by_name), unchecked_download_lines(by_name)), ({}, []))
        self.assertEqual(uses_problems(by_name), [f"use, step 2: ./.github/actions/download: {local}"])
        # A uses: written as a literal block scalar, which GitHub reads as the action on its line.
        block = replaced(GUARDED_DOWNLOAD, download, f"      - uses: |-\n          actions/download-artifact@{SHA}\n")
        self.assertEqual(uses_problems(block), [f"use, step 2: |-: {form}"])

    def test_a_part_of_an_actions_path_that_is_a_dot_and_a_job_that_calls_another_workflow_are_found(self) -> None:
        # The runner keeps . and .. in an action's path and joins it to the action's folder unnormalised, so each of these runs CodeQL's init
        # action, which the check of CodeQL's caches finds only by its path as written: two of them pass it.
        dots = "a part . or .., which the runner keeps in the action's path, while the checks compare the path as written"
        installing = (
            "name: Example\njobs:\n  analysis:\n    runs-on: ubuntu-24.04\n    steps:\n"
            '      - run: sh scripts/ubuntu-packages.sh install deps/ubuntu-packages.lock "$RUNNER_TEMP/ubuntu-packages"\n'
            "      - uses: {}\n        with:\n          languages: c-cpp\n"
        )
        for path, cache_problems in (
            ("./init", []),
            ("init/.", [f"it names CodeQL's init action outside a step that this test reads: - uses: github/codeql-action/init/.@{SHA}"]),
            ("analyze/../init", []),
        ):
            uses = f"github/codeql-action/{path}@{SHA}"
            with self.subTest(uses):
                text = installing.format(uses)
                self.assertEqual(codeql_cache_problems(job_bodies(text)["analysis"]), cache_problems)
                self.assertEqual(uses_problems(text), [f"analysis, step 2: {uses}: {dots}"])
        # Parts that only begin with a dot are names like any other.
        self.assertEqual(uses_problems(installing.format(f"github/codeql-action/.github/init@{SHA}")), [])
        # A job that calls another workflow passes every other check, whatever that workflow's steps do.
        called = "name: Example\njobs:\n  called:\n    uses: ./.github/workflows/called.yml\n"
        self.assertEqual((download_problems(called), unchecked_download_lines(called), installing_jobs(called), cache_jobs(called)), ({}, [], {}, {}))
        self.assertEqual(uses_problems(called), ["called: it calls the workflow ./.github/workflows/called.yml, whose steps no check reads"])

    def test_the_reader_refuses_a_key_twice_in_a_mapping_in_any_letter_case(self) -> None:
        # GitHub refuses two keys of a mapping that differ only in letter case (actions/runner, TemplateReader.cs, "already defined"), and the
        # checks read the inputs of an action and the variables that change how a guard runs in any letter case: at most one may match.
        for what, text in TWICE.items():
            with self.subTest(what), self.assertRaisesRegex(ReadError, r"^line \d+: the key (needs|Name|id) twice in one mapping"):
                workflow_lines(text)
        # The same key in different mappings: in two jobs, in two steps of a job, and in a step and its with:.
        same_keys = "jobs:\n  a:\n    runs-on: x\n    steps:\n      - name: One\n        with:\n          name: one\n      - name: Two\n  b:\n    runs-on: y\n"
        self.assertEqual(len(workflow_lines(same_keys)), 11)

    def test_the_reader_refuses_what_yaml_parsers_read_otherwise_or_what_shows_otherwise_than_it_is_read(self) -> None:
        guard_end = "              exit 1\n              ;;\n          esac\n"
        unreadable = {
            "a quoted key": inserted(GUARDED_DOWNLOAD, PLACES["step"], '        "if": ${{ false }}\n'),
            "a quoted key of a list item": GUARDED_DOWNLOAD.replace(GUARD_LINE, "      - 'if': ${{ false }}\n        name: Stop unless the ID is a number\n"),
            "an explicit key": inserted(GUARDED_DOWNLOAD, PLACES["step"], "        ? if\n        : ${{ false }}\n"),
            "a space before a key's colon": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    continue-on-error : true\n"),
            "a step as a flow mapping": GUARDED_DOWNLOAD.replace(
                DOWNLOAD_STEP + "          artifact-ids: ${{ needs.build.outputs.artifact-id }}\n",
                f"      - {{uses: actions/download-artifact@{SHA}, with: {{name: package}}}}\n",
            ),
            "a flow mapping other than {}": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    permissions: {contents: write}\n"),
            "an anchor": inserted(GUARDED_DOWNLOAD, PLACES["workflow"], "env: &environment\n  OTHER: value\n"),
            "an alias": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    timeout-minutes: *minutes\n"),
            "a tag": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    timeout-minutes: !!int 5\n"),
            "a merge key": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    <<: *defaults\n"),
            "a tab": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    timeout-minutes:\t5\n"),
            "a tab as indentation": inserted(GUARDED_DOWNLOAD, PLACES["job"], "\t\ttimeout-minutes: 5\n"),
            "a control character (escape)": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    name: a \x1b[8mb\n"),
            "a format character (zero width space)": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    time\u200bout-minutes: 5\n"),
            "a format character (right-to-left override)": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    # a \u202eb\n"),
            "a format character (byte order mark)": "\ufeff" + GUARDED_DOWNLOAD,
            "a space other than ASCII's (no-break space)": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    name:\u00a0a\n"),
            "a space other than ASCII's (ideographic space)": inserted(GUARDED_DOWNLOAD, PLACES["job"], "  \u3000name: a\n"),
            "an escape in a double-quoted value": inserted(GUARDED_DOWNLOAD, PLACES["job"], '    name: "a\\x62"\n'),
            "a value continued on the next line": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    name: a\n      b\n"),
            "a list continued on the next line": GUARDED_DOWNLOAD.replace("    needs: build\n", "    needs: [build,\n      other]\n"),
            "a colon that YAML reads as a key's": inserted(GUARDED_DOWNLOAD, PLACES["job"], "    name: a: b\n"),
            "a list at the indentation of its key": GUARDED_DOWNLOAD.replace("    needs: build\n", "    needs:\n    - build\n"),
            "steps at the indentation of their key": compact_steps(GUARDED_DOWNLOAD),
            # YAML joins the lines of a folded block scalar into one: the guard's "exit 1" would become arguments of the line before it.
            "a folded block scalar (>)": GUARDED_DOWNLOAD.replace("        run: |\n", "        run: >\n"),
            "a folded block scalar (>-)": GUARDED_DOWNLOAD.replace("        run: |\n", "        run: >-\n"),
            "a folded block scalar (>+)": GUARDED_DOWNLOAD.replace("        run: |\n", "        run: >+\n"),
            "a uses: as a folded block scalar": GUARDED_DOWNLOAD.replace(DOWNLOAD_STEP, f"      - uses: >-\n          actions/download-artifact@{SHA}\n        with:\n"),
            **TWICE,
        }
        # A character that YAML parsers take as a line break ends the guard's script, and the text after it becomes a key of its step.
        for separator in ("\r", "\x85", "\u2028", "\u2029"):
            unreadable[f"a key after U+{ord(separator):04X} at the end of the guard's last line"] = GUARDED_DOWNLOAD.replace(
                guard_end, guard_end[:-1] + separator + "        if: ${{ false }}\n"
            )
        for what, text in unreadable.items():
            with self.subTest(what):
                self.assertNotEqual(text, GUARDED_DOWNLOAD)
                with self.assertRaisesRegex(ReadError, r"^line \d+: "):
                    workflow_lines(text)
                # Every check fails with it, instead of passing unchecked.
                for check in (download_problems, unchecked_download_lines, uses_problems, installing_jobs, cache_jobs, lambda text: unguarded_required_jobs(text, {"x"})):
                    with self.assertRaises(ReadError):
                        check(text)
        with self.subTest("a matrix value from an expression"), self.assertRaises(ReadError):
            matrix_values("test", job_bodies("jobs:\n  test:\n    strategy:\n      matrix:\n        part: ${{ fromJSON(vars.PARTS) }}\n")["test"], "part")

    def test_step_script_refuses_a_folded_script_and_reads_a_literal_one(self) -> None:
        # The reader refuses a folded block scalar first; step_script refuses it too, for lines that did not pass through the reader.
        for indicator in (">", ">-", ">+"):
            with self.subTest(indicator), self.assertRaises(ReadError):
                step_script(["      - name: Guard", f"        run: {indicator}", '          echo "stop"', "          exit 1"])
        self.assertEqual(step_script(["      - name: Guard", "        run: |-", '          echo "stop"', "          exit 1"]), ['echo "stop"', "exit 1"])

    def test_the_reader_reads_line_ends_of_a_carriage_return_and_a_line_feed_as_line_feeds(self) -> None:
        crlf = GUARDED_DOWNLOAD.replace("\n", "\r\n")
        self.assertEqual(workflow_lines(crlf), workflow_lines(GUARDED_DOWNLOAD))
        self.assertEqual(download_problems(crlf), {"use, step 2": []})

    def test_the_reader_reads_the_layout_that_the_workflows_use(self) -> None:
        workflow = (
            'name: Example # a comment\non:\n  pull_request:\n  merge_group:\n    types: [checks_requested]\n  schedule:\n    - cron: "23 6 * * 2"\n'
            "permissions: {}\njobs:\n  test:\n    needs: [a, 'b']\n    steps:\n      - name: One\n        run: |\n          # a comment of the script\n"
            "          echo 'a: b' # not a comment of YAML\n\n          exit 0\n      - uses: x/y@z\n        with:\n          config: |\n            paths-ignore:\n"
            "              - a\n"
        )
        self.assertEqual(top_level(workflow)["name"], ("Example", []))
        self.assertEqual(top_level(workflow)["permissions"], ("{}", []))
        test = job_bodies(workflow)["test"]
        self.assertEqual(job_needs(test), ["a", "b"])
        steps = job_steps(test)
        self.assertEqual(step_script(steps[0]), ["echo 'a: b' # not a comment of YAML", "exit 0"])
        self.assertEqual(step_mapping(steps[1], "with"), {"config": "|"})
        self.assertEqual(action_ref(steps[1], ("x/y", None)), "z")

    def test_workflows_reads_every_file_that_github_runs_as_a_workflow_and_keeps_its_carriage_returns(self) -> None:
        with tempfile.TemporaryDirectory() as name:
            folder = Path(name)
            for file in ("ci.yml", "codeql.yaml", "Other.YML", "notes.txt", "settings.json"):
                (folder / file).write_bytes(f"name: {file}\n".encode("utf-8"))
            self.assertEqual(list(workflows(folder)), ["Other.YML", "ci.yml", "codeql.yaml"])
            # Python's text mode would read this carriage return as a line feed, and the reader would not see it.
            (folder / "codeql.yaml").write_bytes(b"name: codeql\r  if: false\n")
            with self.assertRaisesRegex(ReadError, r"^codeql\.yaml: line 1: the character U\+000D"):
                workflows(folder)


if __name__ == "__main__":
    unittest.main(verbosity=2)
