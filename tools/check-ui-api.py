#!/usr/bin/env python3
"""Check that the bridge and the markup agree, without building anything.

`src/ui/bridge.cpp` talks to the window through the C++ that `slint-compiler`
generates from `ui/app.slint`: `ui_->set_messages(...)`, `on_send(...)`, and so
on. Rename a property in the markup and those calls stop compiling - which is
fine, but only after the whole engine has been rebuilt. This script runs the
Slint compiler on its own, reads the names out of the header it produced, and
compares them with the calls and field assignments in the bridge. It catches the
same mistake in about a second.

Usage:
    python3 tools/check-ui-api.py [--compiler PATH] [--bridge PATH]

The compiler is found in $SLINT_COMPILER, then next to $SLINT_DIR, then on
$PATH. Exit status is 0 when everything matches, 1 otherwise.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
UI = ROOT / "ui" / "app.slint"
BRIDGE = ROOT / "src" / "ui" / "bridge.cpp"


def find_compiler(explicit: str | None) -> str:
    for candidate in (explicit, os.environ.get("SLINT_COMPILER")):
        if candidate and Path(candidate).exists():
            return candidate
    slint_dir = os.environ.get("SLINT_DIR")
    if slint_dir:
        candidate = Path(slint_dir) / "bin" / "slint-compiler"
        if candidate.exists():
            return str(candidate)
    from shutil import which

    found = which("slint-compiler")
    if found:
        return found
    sys.exit(
        "check-ui-api: no slint-compiler found. Set SLINT_COMPILER or SLINT_DIR,\n"
        "              or put slint-compiler on PATH."
    )


def generated_header(compiler: str) -> str:
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "app_ui.hpp"
        result = subprocess.run(
            [compiler, str(UI), "-o", str(out)],
            capture_output=True,
            text=True,
        )
        text = result.stdout + result.stderr
        if result.returncode != 0 or not out.exists():
            print("check-ui-api: the markup does not compile:\n" + text, file=sys.stderr)
            sys.exit(1)
        # Warnings are not fatal, but the compiler is the only thing that can
        # see them; show the ones that are not about editions.
        for line in text.splitlines():
            if "warning" in line and "edition" not in line:
                print("check-ui-api: slint: " + re.sub(r"\x1b\[[0-9;]*m", "", line))
        return out.read_text()


def public_members(header: str) -> dict[str, set[str]]:
    """Property accessors and callbacks of every generated class."""
    members: dict[str, set[str]] = {}
    current: str | None = None
    depth = 0
    for line in header.splitlines():
        m = re.match(r"class (\w+) \{", line)
        if m:
            current = m.group(1)
            members.setdefault(current, set())
            depth = 1
            continue
        if current is None:
            continue
        depth += line.count("{") - line.count("}")
        if depth <= 0:
            current = None
            continue
        # `auto set_x (...)` for properties, and
        # `template<...> auto on_x (...)` for callbacks: the line the name is on
        # differs, so look for the accessor anywhere in it.
        m = re.search(r"\bauto ((?:set|get|on|invoke)_\w+)\s*\(", line)
        if m:
            members[current].add(m.group(1))
    return members


def struct_fields(header: str) -> dict[str, set[str]]:
    """The public data members of the structs generated for .slint structs."""
    fields: dict[str, set[str]] = {}
    current: str | None = None
    depth = 0
    for line in header.splitlines():
        m = re.match(r"class (Ui\w+) \{", line)
        if m:
            current = m.group(1)
            fields[current] = set()
            depth = 1
            continue
        if current is None:
            continue
        depth += line.count("{") - line.count("}")
        if depth <= 0:
            current = None
            continue
        m = re.match(r"\s*(?:bool|int|float|double|::[\w:]+|\w+)\s+(\w+);", line)
        if m and m.group(1) != "operator":
            fields[current].add(m.group(1))
    return fields


CALL_RE = re.compile(r"ui_->(set|get|on|invoke)_(\w+)\s*\(")
GLOBAL_RE = re.compile(r"global<(\w+)>\(\)\.(set|get)_(\w+)\s*\(")
ROW_RE = re.compile(r"\b(row|note)\.(\w+)\s*=")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler")
    parser.add_argument("--bridge", default=str(BRIDGE))
    parser.add_argument("--source", default=str(UI))
    args = parser.parse_args()

    compiler = find_compiler(args.compiler)
    header = generated_header(compiler)
    members = public_members(header)
    fields = struct_fields(header)

    window = members.get("AppWindow", set())
    global_names = {name for name in members if name != "AppWindow"}

    bridge = Path(args.bridge).read_text()
    problems: list[str] = []

    for kind, name in CALL_RE.findall(bridge):
        full = f"{kind}_{name}"
        if full not in window:
            problems.append(
                f"bridge calls ui_->{full}(), but AppWindow has no such "
                f"{ 'callback' if kind == 'on' else 'property' }"
            )

    for cls, kind, name in GLOBAL_RE.findall(bridge):
        full = f"{kind}_{name}"
        if cls not in members:
            problems.append(f"bridge uses the global {cls}, which the markup does not export")
        elif full not in members[cls]:
            problems.append(f"bridge calls {cls}.{full}(), which the markup does not have")

    # Each collector declares its row first (`UiGuild row;`), so the type of
    # every `row.field = ...` is the declaration above it.
    declared: dict[str, str] = {}
    row_fields: set[str] = set()
    for line in bridge.splitlines():
        m = re.match(r"\s*(Ui\w+)\s+(\w+);", line)
        if m:
            declared[m.group(2)] = m.group(1)
        m = ROW_RE.search(line)
        if not m:
            continue
        obj, field = m.group(1), m.group(2)
        struct = declared.get(obj)
        if struct is None:
            problems.append(f"bridge sets {obj}.{field} on a row it never declared")
            continue
        known = fields.get(struct, set())
        row_fields |= known
        if field not in known:
            problems.append(f"bridge sets {obj}.{field}, which {struct} does not have")

    if problems:
        print("check-ui-api: the bridge and the markup disagree:", file=sys.stderr)
        for p in problems:
            print("  - " + p, file=sys.stderr)
        return 1

    print(
        "check-ui-api: ok ({} properties/callbacks, {} globals, {} struct fields)"
        .format(len(window), len(global_names), len(row_fields))
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
