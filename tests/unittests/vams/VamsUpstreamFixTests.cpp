// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT

// Fixes to slang's own SystemVerilog behavior that Verilog-AMS designs ran into.

#include "VamsTest.h"

TEST_CASE("Forward hierarchical reference into an instance of an unknown module") {
    // Hierarchical names are not subject to declare-before-use [IEEE 1800 23.6], so
    // a reference into an unknown instance declared later is as silent as one into
    // an unknown instance declared earlier, or into a known one declared later.
    auto diagsFor = [](bitmask<CompilationFlags> flags) {
        CompilationOptions options;
        options.flags |= flags;
        Compilation compilation(Bag{options});
        compilation.addSyntaxTree(SyntaxTree::fromText(R"(
module known; real a; endmodule
module top;
    real x;
    always @(x) core.a = x;
    always @(x) up.sub.a = x;
    unknown_core core();
    known later();
    always @(x) later.a = x;
endmodule
module child;
    real y;
    always @(y) sub.a = y;
endmodule
module up;
    child c();
    unknown_core sub();
endmodule
)"));
        return compilation.getAllDiagnostics();
    };

    CHECK(diagsFor(CompilationFlags::IgnoreUnknownModules).empty());

    // Asking for errors on references to unknown instances still gets them.
    auto diags = diagsFor(CompilationFlags::IgnoreUnknownModules |
                          CompilationFlags::DisallowRefsToUnknownInstances);
    REQUIRE(!diags.empty());
    for (auto& diag : diags)
        CHECK(diag.code == diag::HierarchicalRefUnknownModule);
}
