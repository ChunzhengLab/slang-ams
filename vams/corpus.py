#!/usr/bin/env python3
"""Parse a corpus of Verilog-A / Verilog-AMS models with slang.

Every .va / .vams file under the corpus directory that declares a module is
treated as a top-level model and run through `slang-ams --parse-only`; files that
only hold macros or code fragments are skipped, since they are parsed through
the models that include them.

Usage: python3 vams/corpus.py <slang> <corpus-dir> [-I <dir>]... [-D <macro>]...
                              [--elaborate] [--quiet] [--suffix <.ext>]...
                              [--exclude <dir-name>]... [--slang-arg <arg>]...

Pass -I vams/include for the standard disciplines.vams / constants.vams.
Some models include simulator-specific names (discipline.h, constants.h) or
depend on simulator macros (e.g. __OPENVAF__); supply those with -I / -D.

For multi-file designs (the mixed-signal corpus), each file is still compiled
on its own, with its directory on the include path; pass
--slang-arg=--ignore-unknown-modules so that instances of modules from other
files don't count as errors.
"""

import argparse
import re
import subprocess
import sys
from collections import Counter
from pathlib import Path

# Design elements that make a file worth compiling on its own.
MODULE_RE = re.compile(
    rb"^\s*(module|macromodule|connectmodule|connectrules|paramset)\s", re.MULTILINE
)


def find_models(corpus, suffixes, excluded):
    for path in sorted(corpus.rglob("*")):
        parts = set(path.parts)
        is_source = (
            path.suffix in suffixes and ".git" not in parts and not parts & excluded
        )
        if is_source and path.is_file() and MODULE_RE.search(path.read_bytes()):
            yield path


def error_lines(output):
    return [line for line in output.splitlines() if ": error: " in line]


def crash_message(proc):
    """What slang said when it crashed, or None if it did not crash."""
    if proc.returncode < 0:
        return f"killed by signal {-proc.returncode}"
    for line in (proc.stdout + proc.stderr).splitlines():
        if line.startswith("internal compiler error"):
            return line
    return None


def error_category(line):
    # Collapse quoted names so that errors of the same kind are counted together.
    message = line.split(": error: ", 1)[1]
    return re.sub(r"'[^']*'", "'X'", message)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("slang")
    parser.add_argument("corpus", type=Path)
    parser.add_argument("-I", dest="includes", action="append", default=[])
    parser.add_argument("-D", dest="defines", action="append", default=[])
    parser.add_argument(
        "--elaborate",
        action="store_true",
        help="elaborate instead of only parsing, and summarize the most common errors",
    )
    parser.add_argument(
        "-q", "--quiet", action="store_true", help="only print the summary"
    )
    parser.add_argument(
        "--all-errors",
        action="store_true",
        help="list every error of a failing model, not only the first three",
    )
    parser.add_argument(
        "--suffix",
        dest="suffixes",
        action="append",
        help="file suffixes to compile (default: .va and .vams)",
    )
    parser.add_argument(
        "--exclude",
        action="append",
        default=[],
        help="directory names to skip",
    )
    parser.add_argument(
        "--prelude",
        dest="preludes",
        action="append",
        default=[],
        help="file compiled ahead of each model, as its own compilation unit "
        "(e.g. disciplines.vams for code that expects the tool to provide it)",
    )
    parser.add_argument(
        "--slang-arg",
        dest="slang_args",
        action="append",
        default=[],
        help="extra argument passed to slang",
    )
    args = parser.parse_args()
    suffixes = set(args.suffixes or [".va", ".vams"])

    mode = (
        ["--error-limit=0"] if args.elaborate else ["--parse-only", "--error-limit=3"]
    )
    extra = [f"-I{d}" for d in args.includes] + [f"-D{d}" for d in args.defines]
    extra += args.slang_args

    models = list(find_models(args.corpus, suffixes, set(args.exclude)))
    failures = 0
    crashes = 0
    categories = Counter()
    for model in models:
        proc = subprocess.run(
            [
                args.slang,
                "--color-diagnostics=false",
                *mode,
                *extra,
                f"-I{model.parent}",
                *args.preludes,
                str(model),
            ],
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
        )
        name = model.relative_to(args.corpus)
        errors = error_lines(proc.stdout + proc.stderr)
        categories.update({error_category(line) for line in errors})
        if proc.returncode == 0:
            if not args.quiet:
                print(f"ok    {name}")
            continue

        # A crash is always a bug in slang, whatever else is wrong with the model,
        # so it is reported as such rather than as an ordinary failure.
        failures += 1
        crash = crash_message(proc)
        if crash:
            crashes += 1
            categories[crash] += 1
        if not args.quiet:
            print(f"{'CRASH' if crash else 'FAIL '} {name}")
            shown = errors if args.all_errors else errors[:3]
            for line in ([crash] if crash else []) + shown:
                print("        " + line.replace(str(args.corpus) + "/", ""))

    if args.elaborate and categories:
        print("--- most common errors (number of models affected):")
        for category, count in categories.most_common(15):
            print(f"  {count:4}  {category[:120]}")

    verb = "elaborate" if args.elaborate else "parse"
    crashed = f", {crashes} crashed" if crashes else ""
    print(
        f"--- {len(models) - failures} of {len(models)} models {verb} cleanly{crashed}"
    )
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
