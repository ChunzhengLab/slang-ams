Pyslang
===============

The Slang project contains Python bindings, packaged as a library called ``pyslang``.

This library provides a Pythonic interface to the Slang parser and evaluator, allowing you to load SystemVerilog source files, inspect the syntax tree, and evaluate expressions.

slang-ams isn't on PyPI; ``pip install pyslang`` gets upstream slang's bindings, which
don't know Verilog-AMS. Install from a checkout instead:

.. code-block:: bash

    git clone https://github.com/ChunzhengLab/slang-ams.git
    cd slang-ams
    pip install .

The module is still imported as ``pyslang``, so it replaces upstream's in the same
environment.

Example Python Usage
====================

Given a ``test.sv`` source file:

.. code-block:: systemverilog

    module memory(
        address,
        data_in,
        data_out,
        read_write,
        chip_en
      );

      input wire [7:0] address, data_in;
      output reg [7:0] data_out;
      input wire read_write, chip_en;

      reg [7:0] mem [0:255];

      always @ (address or data_in or read_write or chip_en)
        if (read_write == 1 && chip_en == 1) begin
          mem[address] = data_in;
      end

      always @ (read_write or chip_en or address)
        if (read_write == 0 && chip_en)
          data_out = mem[address];
        else
          data_out = 0;

    endmodule

We can use slang to load the syntax tree and inspect it:

.. code-block:: python

    from pyslang.syntax import SyntaxTree

    tree = SyntaxTree.fromFile('test.sv')
    mod = tree.root.members[0]
    print(mod.header.name.value)
    print(mod.members[0].kind)
    print(mod.members[1].header.dataType)

Expected output:

.. code-block:: text

    memory
    SyntaxKind.PortDeclaration
    reg [7:0]

We can also evaluate arbitrary SystemVerilog expressions:

.. code-block:: python

    from pyslang.ast import ScriptSession

    session = ScriptSession()
    session.eval("logic bit_arr [16] = '{0:1, 1:1, 2:1, default:0};")
    result = session.eval("bit_arr.sum with ( int'(item) );")
    print(result)

Expected output:

.. code-block:: text

    3

Verilog-AMS
===========

The Verilog-AMS natures, disciplines, branches, contributions and paramsets are in
``pyslang.ast`` with the rest of the AST. ``ast.getDisciplineResolution`` gives what
elaboration worked out about each net: its discipline, any nodeset, and the ports where
connect modules go. Given a ``top.vams`` source file:

.. code-block:: systemverilog

    `include "disciplines.vams"
    module res(p, n);
        inout p, n; electrical p, n;
        analog I(p, n) <+ V(p, n) / 1k;
    endmodule
    module top;
        electrical a, gnd; ground gnd;
        wire w;
        res r1(a, gnd);
        res r2(w, gnd);
    endmodule

.. code-block:: python

    from pyslang import ast
    from pyslang.driver import CommandLineOptions, Driver

    driver = Driver()
    driver.addStandardArgs()
    driver.parseCommandLine("slang-ams -I vams/include top.vams", CommandLineOptions())
    driver.processOptions()
    driver.parseAllSources()
    compilation = driver.createCompilation()

    for segment in ast.getDisciplineResolution(compilation).segments:
        print(segment.path, segment.discipline.name, segment.source)

Expected output:

.. code-block:: text

    top.a electrical DisciplineSource.Declared
    top.gnd electrical DisciplineSource.Declared
    top.w electrical DisciplineSource.Resolved
    top.r1.p electrical DisciplineSource.Declared
    top.r1.n electrical DisciplineSource.Declared
    top.r2.p electrical DisciplineSource.Declared
    top.r2.n electrical DisciplineSource.Declared

The driver parses files ending in ``.va`` or ``.vams`` with the Verilog-AMS keywords.
``SyntaxTree.fromFile`` and ``SyntaxTree.fromText`` don't look at the extension, so wrap the
text in the ``begin_keywords "VAMS-2.3"`` and ``end_keywords`` directives, or map the files
in ``PreprocessorOptions.keywordMapping``:

.. code-block:: python

    from pyslang import Bag, SourceManager
    from pyslang.parsing import KeywordVersion, PreprocessorOptions
    from pyslang.syntax import SyntaxTree

    options = PreprocessorOptions()
    options.keywordMapping = [(".../*.vams", KeywordVersion.vams_2_3)]
    options.additionalIncludePaths = ["vams/include"]
    tree = SyntaxTree.fromFile("top.vams", SourceManager(), Bag([options]))
