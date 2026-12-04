slang-vams - SystemVerilog and Verilog-AMS Language Services
=============================================================
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

This is a fork of [slang](https://github.com/MikePopoloski/slang), the SystemVerilog compiler
front end, that adds Verilog-AMS (Accellera VAMS-2023). Everything slang does for
SystemVerilog still works unchanged; Verilog-AMS and SystemVerilog modules can be mixed in
one design. The work lives on the `vams` branch and is not intended for upstream.

For SystemVerilog itself, the slang documentation applies: https://sv-lang.com

### What it handles
-   **Verilog-A**: natures and disciplines, branches, access functions and contributions,
    analog operators and filters, events, analog functions, parameter ranges, paramsets,
    and the system functions and parameters of the LRM.
-   **Mixed signal**: discipline resolution by the basic or detailed algorithm of Annex F,
    connect rules and the connect modules they insert, `wreal`, driver access functions,
    and the domain rules between analog and digital code.
-   **Synopsys VCS AMS** (`--compat synopsys-ams`): the `$snps_*` functions, real-valued
    nettypes, `wreal` in Verilog and SystemVerilog, and the simulator's default connect rules.
    Cadence extensions are not supported.
-   **Lint**: slang's unused-code analysis follows AMS semantics, so contributions drive
    nets and output variables count as used. There are also AMS rules for floating nodes,
    branches between a net and itself, unused branches, and conflicting nodesets.
-   **Export**: `--ast-json` carries the elaborated AMS results, such as each net's
    discipline and domain, nodesets, and where connect modules go.

Files ending in `.va` and `.vams` are read as Verilog-AMS; see the Verilog-AMS section of
`docs/command-line-ref.dox` for the options and the keyword versions.

### Getting Started

```
git clone -b vams https://github.com/ChunzhengLab/slang.git
cd slang
cmake -B build
cmake --build build -j
build/bin/slang -I vams/include design.vams
```

`vams/include` holds the standard headers, such as `disciplines.vams`, so
`` `include "disciplines.vams" `` works as in any AMS simulator. Some useful options:

| Option | Effect |
|---|---|
| `--compat synopsys-ams` | Accept the VCS AMS extensions |
| `--ams-dresolution` | Use the detailed discipline resolution algorithm |
| `--ams-discipline <name>` | Default discrete discipline of unresolved nets |
| `--ast-json <file>` | Dump the AST, with a `vams` member for the AMS results |
| `-Wunused` | Also report unused branches, nets, and variables |

### Status

Validated against real code as well as the unit tests (`build/bin/unittests "*VAMS*"`):

-   102 open-source compact models (BSIM, HiSIM, PSP, VBIC, and others): 99 elaborate
    without errors. The other three are invalid: one uses undeclared names, and two have
    parameter defaults outside their own declared ranges.
-   427 mixed-signal files from 34 open-source projects: every failure has been reviewed
    and none comes from a gap in the Verilog-AMS support. The causes are other vendors'
    extensions, simulator dialects, missing files, invalid code, and a few SystemVerilog
    issues in slang itself.

The implementation is in `source/ast/vams/`, `include/slang/ast/vams/`, and
`source/parsing/Parser_vams.cpp`, apart from small hooks into slang's own code. The tests
are in `tests/unittests/vams/`.

### License

slang and this fork are licensed under the MIT license; see [LICENSE](LICENSE).
The Verilog-AMS LRM is © Accellera Systems Initiative. The headers in `vams/include`
are verbatim copies of the standard's, which its license allows to be distributed.
