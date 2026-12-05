#!/usr/bin/env python3
"""Progress probe for Verilog-AMS support.

Runs a fixed list of Verilog-AMS constructs through a slang binary and reports,
for each one, the first stage that rejects it:

  SYNTAX    errors while parsing (slang-ams --parse-only)
  SEMANTIC  parses, but elaboration reports errors
  CLEAN     no errors

Each snippet is written to its own .vams file, so it is parsed with the
VAMS-2023 keyword set. The list is a progress meter, not a test suite: the
unit tests under tests/unittests/vams are what guard behavior.

Usage: python3 vams/probe.py <path-to-slang-binary>
"""

import subprocess
import sys
import tempfile
from pathlib import Path

STANDARD_DISCIPLINES = '`include "disciplines.vams"\n'

SNIPPETS = [
    (
        "nature decl",
        'nature Current;\n units = "A";\n access = I;\n abstol = 1e-12;\nendnature',
    ),
    (
        "discipline decl",
        STANDARD_DISCIPLINES
        + "discipline custom_electrical;\n potential Voltage;\n flow Current;\nenddiscipline",
    ),
    (
        "net discipline decl",
        STANDARD_DISCIPLINES + "module m(a,b); inout a,b; electrical a,b; endmodule",
    ),
    (
        "vector discipline decl",
        STANDARD_DISCIPLINES + "module m; electrical [3:0] bus; endmodule",
    ),
    (
        "ANSI port w/ discipline",
        STANDARD_DISCIPLINES
        + "module m(inout electrical a, inout electrical b); endmodule",
    ),
    (
        "wire + discipline redeclare",
        STANDARD_DISCIPLINES + "module m; wire a; electrical a; endmodule",
    ),
    ("wreal net", "module m; wreal w; endmodule"),
    (
        "ground decl",
        STANDARD_DISCIPLINES + "module m; electrical gnd; ground gnd; endmodule",
    ),
    (
        "branch decl",
        STANDARD_DISCIPLINES
        + "module m(a,b); inout a,b; electrical a,b; branch (a,b) br; endmodule",
    ),
    ("scale factor 1.5k", "module m; real x; initial x = 1.5k; endmodule"),
    ("scale factor 10n", "module m; real x; initial x = 10n; endmodule"),
    ("scale factor 1M + 3f", "module m; real x; initial x = 1M + 3f; endmodule"),
    (
        "param range from (0:inf)",
        "module m; parameter real r = 1.0 from (0:inf); endmodule",
    ),
    (
        "param range with exclude",
        "module m; parameter integer n = 1 from [0:10] exclude 5; endmodule",
    ),
    (
        "string param + range",
        'module m; parameter string s = "a" from \'{"a","b"}; endmodule',
    ),
    ("aliasparam", "module m; parameter real r = 1.0; aliasparam res = r; endmodule"),
    ("analog block", "module m; real x; analog begin x = 1.0; end endmodule"),
    ("analog initial", "module m; real x; analog initial begin x = 1.0; end endmodule"),
    (
        "analog function",
        "module m; analog function real f; input x; real x; begin f = x * 2.0; end endfunction endmodule",
    ),
    (
        "contribution <+",
        STANDARD_DISCIPLINES
        + "module m(a,b); inout a,b; electrical a,b; real r; analog V(a,b) <+ r; endmodule",
    ),
    (
        "indirect branch assignment",
        STANDARD_DISCIPLINES
        + "module m(a,b); inout a,b; electrical a,b; analog V(a) : V(a,b) == 0; endmodule",
    ),
    (
        "access fn V(a,b)",
        STANDARD_DISCIPLINES
        + "module m(a,b); inout a,b; electrical a,b; real x; analog x = V(a,b); endmodule",
    ),
    (
        "port probe I(<a>)",
        STANDARD_DISCIPLINES
        + "module m(a); inout a; electrical a; real x; analog x = I(<a>); endmodule",
    ),
    ("ddt()/idt()", "module m; real x, y; analog x = ddt(y) + idt(y, 0); endmodule"),
    (
        "sin()/ln()/pow()",
        "module m; real x, y; analog x = sin(y) + ln(y) + pow(y, 2); endmodule",
    ),
    (
        "laplace_nd",
        "module m; real x, y; analog x = laplace_nd(y, '{1.0}, '{1.0, 2.0}); endmodule",
    ),
    (
        "@(cross(...))",
        "module m; real x; analog @(cross(x - 1.0, +1)) x = 0; endmodule",
    ),
    ("@(initial_step)", "module m; real x; analog @(initial_step) x = 0; endmodule"),
    (
        '@(initial_step("ac"))',
        'module m; real x; analog @(initial_step("ac")) x = 0; endmodule',
    ),
    (
        "@(timer(...) or cross(...))",
        "module m; real x; analog @(timer(0, 1n) or cross(x)) x = 0; endmodule",
    ),
    ('analysis("ac")', 'module m; real x; analog if (analysis("ac")) x = 0; endmodule'),
    (
        "$abstime / $temperature",
        "module m; real x; analog x = $abstime + $temperature + $vt; endmodule",
    ),
    ("$strobe", 'module m; analog $strobe("x=%g", 1.0); endmodule'),
    ("`default_discipline", "`default_discipline logic\nmodule m; endmodule"),
    ("`default_transition", "`default_transition 1n\nmodule m; endmodule"),
    (
        '`begin_keywords "VAMS-2.3"',
        '`begin_keywords "VAMS-2.3"\nmodule m; endmodule\n`end_keywords',
    ),
    ("`ifdef __VAMS_ENABLE__", "`ifdef __VAMS_ENABLE__\nmodule m; endmodule\n`endif"),
    (
        "paramset",
        """module model; parameter real length = 1u; endmodule
paramset card model; parameter real size = 1u; .length = size; endparamset
module top; card #(.size(2u)) device(); endmodule""",
    ),
    (
        "connectrules",
        STANDARD_DISCIPLINES
        + "connectmodule a2d(a, d); input a; output d; electrical a; ddiscrete d; endmodule\n"
        + "connectrules mixedsignal; connect a2d input electrical, output ddiscrete; "
        + "endconnectrules",
    ),
    ("connectmodule", "connectmodule a2d(i, o); input i; output o; endmodule"),
    (
        "net.potential.abstol",
        STANDARD_DISCIPLINES
        + "module m(a); inout a; electrical a; real x; analog x = a.potential.abstol; endmodule",
    ),
    (
        "genvar for in analog",
        "module m; genvar i; real x[0:3]; analog for (i = 0; i < 4; i = i + 1) x[i] = 0; endmodule",
    ),
    (
        "attributes (* desc *)",
        'module m; (* desc="res", units="Ohm" *) parameter real r = 1.0; endmodule',
    ),
    (
        "hierarchical V(inst.n)",
        STANDARD_DISCIPLINES
        + "module child; electrical n; endmodule\n"
        + "module m; child inst(); real x; analog x = V(inst.n); endmodule",
    ),
]


def first_error(output):
    for line in output.splitlines():
        if ": error: " in line:
            return line.split(": error: ", 1)[1].strip()
    return ""


def run(slang, path, *extra):
    include = Path(__file__).resolve().parent / "include"
    proc = subprocess.run(
        [
            slang,
            str(path),
            f"-I{include}",
            "--error-limit=1",
            "--color-diagnostics=false",
            *extra,
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    return proc.returncode, proc.stdout + proc.stderr


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    slang = sys.argv[1]

    tally = {"SYNTAX": 0, "SEMANTIC": 0, "CLEAN": 0}
    with tempfile.TemporaryDirectory() as tmp:
        for index, (name, text) in enumerate(SNIPPETS):
            path = Path(tmp) / f"probe{index}.vams"
            path.write_text(text + "\n")

            code, out = run(slang, path, "--parse-only")
            if code != 0:
                stage, msg = "SYNTAX", first_error(out)
            else:
                code, out = run(slang, path)
                stage, msg = (
                    ("SEMANTIC", first_error(out)) if code != 0 else ("CLEAN", "")
                )

            tally[stage] += 1
            print(f"{stage:8}  {name:30} {msg[:80]}")

    print(f"--- {tally} of {len(SNIPPETS)}")


if __name__ == "__main__":
    main()
