// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/diagnostics/VamsDiags.h"

namespace {

constexpr std::string_view natures = R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
nature Current; units = "A"; access = I; abstol = 1p; endnature
discipline electrical; potential Voltage; flow Current; enddiscipline
)";

// The lint diagnostics of the source, with their first argument, sorted.
std::vector<std::pair<DiagCode, std::string>> lint(std::string_view source,
                                                   bool expectErrors = false) {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", natures, source)));

    std::vector<std::pair<DiagCode, std::string>> found;
    for (auto& diag : compilation.getAllDiagnostics()) {
        if (diag.isError()) {
            CHECK(expectErrors);
            continue;
        }
        if (diag.code != diag::VamsFloatingNode && diag.code != diag::VamsSelfBranch &&
            diag.code != diag::VamsUnusedBranch && diag.code != diag::VamsNodesetRace) {
            continue;
        }

        std::string arg;
        if (diag.code == diag::VamsNodesetRace)
            arg = std::get<std::string>(diag.args[1]);
        else
            arg = std::get<std::string>(diag.args[0]);
        found.emplace_back(diag.code, arg);
    }
    std::ranges::sort(found);
    return found;
}

using Found = std::vector<std::pair<DiagCode, std::string>>;

} // namespace

TEST_CASE("VAMS lint: a continuous net whose potential nothing determines") {
    auto found = lint(R"(
module child(x); inout x; electrical x; analog I(x) <+ V(x); endmodule
module dev(p, n);
    inout p, n; electrical p, n;
    electrical probed;      // only read: floating
    electrical fed;         // terminal of a contribution
    electrical shunted;     // terminal of a named branch with a contribution
    electrical connected;   // connected to a port of an instance
    electrical solved;      // only probed by the equation of an indirect contribution [5.6.7]
    electrical unused;      // not referenced: left to -Wunused-net
    electrical aliased;     // an alias of another node [9.20]
    electrical gnd;
    ground gnd;
    branch (shunted, n) b;
    child c(connected);
    integer found;
    analog initial found = $analog_node_alias(aliased, "$root.top.a");
    analog begin
        I(p, fed) <+ V(p, fed) + V(probed) + V(connected) + V(aliased);
        I(b) <+ V(b);
        V(n) : V(solved, gnd) == 0;
    end
endmodule
module top; electrical a, b; dev d(a, b); endmodule
)");
    CHECK(found == Found{{diag::VamsFloatingNode, "probed"}, {diag::VamsFloatingNode, "solved"}});

    // Code with errors may have lost the contribution that determines a net,
    // so a module with errors is skipped; the others are still checked.
    CHECK(lint(R"(
module broken(p); inout p; electrical p; electrical m;
    analog begin I(p, m) <+ undeclared; I(m) <+ V(m); end
endmodule
module clean(p); inout p; electrical p; electrical probed;
    branch (p, p) unused;
    analog I(p) <+ V(probed);
endmodule
module top; electrical a; broken b(a); clean c(a); endmodule
)",
               true) == Found{{diag::VamsFloatingNode, "probed"},
                              {diag::VamsSelfBranch, "p"},
                              {diag::VamsUnusedBranch, "unused"}});

    // An error outside any module may affect them all.
    CHECK(lint(R"(
discipline bad; potential Nowhere; enddiscipline
module dev(p); inout p; electrical p; electrical probed; analog I(p) <+ V(probed); endmodule
module top; electrical a; dev d(a); endmodule
)",
               true)
              .empty());

    // The check is only for continuous nets.
    CHECK(lint(R"(
module dev(input wire i, output wire o); wire w; assign o = i & w; endmodule
module top; wire a, b; dev d(a, b); endmodule
)")
              .empty());
}

TEST_CASE("VAMS lint: a branch between a net and itself") {
    auto found = lint(R"(
module dev(p, n);
    inout p, n; electrical p, n;
    electrical [0:1] bus;
    branch (p, p) loop;
    branch (bus[0], bus[1]) pair;
    analog begin
        I(loop) <+ 0;
        I(pair) <+ V(pair);
        I(p, n) <+ V(n, n) + V(bus[1], bus[1]) + V(bus[0], bus[1]);
        I(bus[0]) <+ V(bus[0]);
    end
endmodule
module top; electrical a, b; dev d(a, b); endmodule
)");
    CHECK(found == Found{{diag::VamsSelfBranch, "bus"},
                         {diag::VamsSelfBranch, "n"},
                         {diag::VamsSelfBranch, "p"}});
}

TEST_CASE("VAMS lint: a named branch that nothing accesses") {
    auto found = lint(R"(
module dev(p, n);
    inout p, n; electrical p, n;
    branch (p, n) used, probed, never;
    analog I(used) <+ V(probed) / 1k;
endmodule
module top; electrical a, b; dev d(a, b); endmodule
)");
    CHECK(found == Found{{diag::VamsUnusedBranch, "never"}});
}

TEST_CASE("VAMS lint: conflicting nodesets on one node race [3.6.3.2]") {
    auto found = lint(R"(
module leaf(p); inout p; electrical p = 1.0; analog I(p) <+ V(p); endmodule
module mid(q); inout q; electrical q = 2.0; leaf l(q); endmodule
module top;
    electrical a, b, d;
    electrical [0:1] bus = '{1.0, 2.0};
    mid m1(a);              // 2.0 and 1.0, neither hierarchical: a race
    mid m2(b);              // the hierarchical declaration wins
    electrical top.m2.q = 3.0;
    leaf l3(d);             // only one value
    leaf l4(bus[0]);        // bus elements are not compared
    analog begin I(a) <+ V(a); I(b) <+ V(b); I(d) <+ V(d); I(bus[1]) <+ V(bus[1]); end
endmodule
)");
    CHECK(found == Found{{diag::VamsNodesetRace, "top.m1.l.p"}});

    // Hierarchical declarations at the same level race too.
    found = lint(R"(
module leaf(p); inout p; electrical p; analog I(p) <+ V(p); endmodule
module top;
    electrical a = 5.0;     // loses to both
    leaf l1(a), l2(a);
    electrical top.l1.p = 1.0;
    electrical top.l2.p = 2.0;
endmodule
)");
    CHECK(found == Found{{diag::VamsNodesetRace, "top.l2.p"}});
}
