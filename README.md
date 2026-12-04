slang-ams - SystemVerilog and Verilog-AMS Language Services
============================================================
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

slang-ams is a fork of [slang](https://github.com/MikePopoloski/slang) that adds support for
Verilog-AMS, the analog and mixed-signal extensions to Verilog (Accellera VAMS-2023). It can
compile and check Verilog-A device models and mixed-signal designs, and Verilog-AMS modules
can sit in the same design as SystemVerilog ones. The SystemVerilog side is just upstream
slang, so the documentation at https://sv-lang.com applies there.

It follows upstream slang, but isn't meant to be merged back into it.

### Features
-   Parse and elaborate Verilog-A and Verilog-AMS the way the LRM describes them, from
    natures and disciplines down to analog operators, paramsets, and connect modules.
-   Resolve disciplines across the whole hierarchy and work out where connect modules go,
    with either of the algorithms in Annex F.
-   Accept the Synopsys VCS AMS extensions when you ask for them with
    `--compat synopsys-ams`. Cadence extensions are not supported.
-   Catch the mistakes that matter in analog code, like floating nodes, a branch from a
    net to itself, or conflicting nodesets. slang's unused-code warnings understand AMS
    too, so a net driven only by contributions isn't reported as undriven.
-   Dump what elaboration works out (each net's discipline, nodesets, where connect
    modules go) with `--ast-json`, for tools that want to sit behind it.

### Getting Started

It builds the same way as slang:
```
git clone https://github.com/ChunzhengLab/slang-ams.git
cd slang-ams
cmake -B build
cmake --build build -j
```

Then point it at your code. The standard headers like `disciplines.vams` are in
`vams/include`:
```
build/bin/slang -I vams/include top.vams
```

Files ending in `.va` or `.vams` are treated as Verilog-AMS automatically. The rest of the
options, like `--ams-dresolution` for the detailed resolution algorithm, are in the
Verilog-AMS section of `docs/command-line-ref.dox`. Add `-Wunused` if you also want to hear
about unused branches, nets, and variables.

### How Well Does It Work?

Besides the unit tests, it gets checked against real code that nobody wrote for it:

-   102 open-source compact models, including BSIM, HiSIM, PSP, and VBIC. 99 of them
    elaborate cleanly. The other three have bugs of their own: one uses names it never
    declares, and two have parameter defaults outside their own ranges.
-   427 mixed-signal files from 34 open-source projects. Every file that fails has been
    looked at by hand, and none of them fail because of a gap in the Verilog-AMS support.
    They use other vendors' extensions or simulator dialects, are missing files, are just
    invalid, or hit one of a few SystemVerilog issues in slang itself.

The code is in `source/ast/vams/`, `include/slang/ast/vams/`, and
`source/parsing/Parser_vams.cpp`, with small hooks into the rest of slang. Tests are in
`tests/unittests/vams/`.

### License

Like slang, this is licensed under the MIT license; see [LICENSE](LICENSE). The
Verilog-AMS support is copyright Chunzheng Wang, and the rest is copyright Michael Popoloski.

The Verilog-AMS standard is copyright Accellera Systems Initiative. The headers in
`vams/include` are verbatim copies of the ones in the standard, which its license allows to
be shared freely.
