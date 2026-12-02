#!/usr/bin/env python3
"""Fail if docs/FUNCTIONS.md drifts from the functions registered in schema rvbbit."""

import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
DOC = ROOT / "docs" / "FUNCTIONS.md"
README = ROOT / "README.md"
DUCKDB = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "build" / "release" / "duckdb"

SQL = """
LOAD rvbbit;
SELECT function_name
FROM duckdb_functions()
WHERE schema_name = 'rvbbit'
GROUP BY function_name
ORDER BY function_name;
"""


def registered_names():
    if not DUCKDB.is_file():
        sys.exit(f"duckdb binary not found: {DUCKDB}")
    out = subprocess.check_output(
        [str(DUCKDB), "-unsigned", "-no-agent", "-csv", "-c", SQL],
        text=True,
    )
    names = []
    for line in out.splitlines():
        name = line.strip()
        if not name or name == "function_name":
            continue
        names.append(name)
    if not names:
        sys.exit("duckdb_functions() returned no rvbbit functions")
    return names


def documented_names(text):
    return set(re.findall(r"rvbbit\.([A-Za-z_][A-Za-z0-9_]*)", text))


def main():
    text = DOC.read_text()
    readme = README.read_text()
    if "docs/FUNCTIONS.md" not in readme:
        sys.exit("README.md does not link to docs/FUNCTIONS.md")
    names = registered_names()
    documented = documented_names(text)
    missing = [name for name in names if name not in documented]
    extra = sorted(documented - set(names))
    if missing or extra:
        if missing:
            print("registered but not documented:", ", ".join(missing), file=sys.stderr)
        if extra:
            print("documented but not registered:", ", ".join(extra), file=sys.stderr)
        sys.exit(1)
    print(f"ok: {len(names)} rvbbit functions match docs/FUNCTIONS.md")


if __name__ == "__main__":
    main()
