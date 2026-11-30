#!/usr/bin/env python3
"""Parse a corpus of Verilog-A / Verilog-AMS models with slang.

Every .va / .vams file under the corpus directory that declares a module is
treated as a top-level model and run through `slang --parse-only`; files that
only hold macros or code fragments are skipped, since they are parsed through
the models that include them.

Usage: python3 vams/corpus.py <slang> <corpus-dir> [-I <dir>]... [-D <macro>]...

Pass -I vams/include for the standard disciplines.vams / constants.vams.
Some models include simulator-specific names (discipline.h, constants.h) or
depend on simulator macros (e.g. __OPENVAF__); supply those with -I / -D.
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

MODULE_RE = re.compile(rb"^\s*module\s", re.MULTILINE)


def find_models(corpus):
    for path in sorted(corpus.rglob("*")):
        is_source = path.suffix in (".va", ".vams") and ".git" not in path.parts
        if is_source and MODULE_RE.search(path.read_bytes()):
            yield path


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("slang")
    parser.add_argument("corpus", type=Path)
    parser.add_argument("-I", dest="includes", action="append", default=[])
    parser.add_argument("-D", dest="defines", action="append", default=[])
    args = parser.parse_args()

    extra = [f"-I{d}" for d in args.includes] + [f"-D{d}" for d in args.defines]
    models = list(find_models(args.corpus))
    failures = 0
    for model in models:
        proc = subprocess.run(
            [args.slang, "--parse-only", "--error-limit=3", "--color-diagnostics=false"]
            + extra
            + [str(model)],
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
        )
        name = model.relative_to(args.corpus)
        if proc.returncode == 0:
            print(f"ok    {name}")
            continue

        failures += 1
        print(f"FAIL  {name}")
        output = proc.stdout + proc.stderr
        for line in [line for line in output.splitlines() if ": error: " in line][:3]:
            print("        " + line.replace(str(args.corpus) + "/", ""))

    print(f"--- {len(models) - failures} of {len(models)} models parse cleanly")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
