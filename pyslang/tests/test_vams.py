# SPDX-FileCopyrightText: Chunzheng Wang
# SPDX-License-Identifier: MIT

import json
from pathlib import Path

from pyslang.ast import (
    BranchAccessExpression,
    BranchSymbol,
    Compilation,
    CompilationOptions,
    ContributionStatement,
    DisciplineDomain,
    DisciplineSource,
    DisciplineSymbol,
    NatureAttributeExpression,
    NatureSymbol,
    ParamsetSymbol,
    PotentialOrFlow,
    ProceduralBlockKind,
    ResolutionMode,
    SymbolKind,
    VisitAction,
    getDiscipline,
    getDisciplineResolution,
    getNetDomain,
    hasVamsSource,
    isConnectModule,
    isContinuousNet,
    serializeResolution,
)
from pyslang.driver import CommandLineOptions, Driver
from pyslang.parsing import KeywordVersion, PreprocessorOptions
from pyslang.syntax import SyntaxKind, SyntaxTree

from pyslang import Bag, SourceManager

DECLARATIONS = """
nature Voltage; units = "V"; access = V; abstol = 1e-6; endnature
nature Current; units = "A"; access = I; abstol = 1e-12; endnature
nature Charge; units = "coul"; access = Q; abstol = 1e-14; endnature
nature Flux : Voltage; abstol = 1e-9; endnature
discipline electrical; potential Voltage; flow Current; enddiscipline
discipline magnetic; potential Flux; enddiscipline
discipline logic; domain discrete; enddiscipline

connectmodule d2a(d, a);
    input d; output a; logic d; electrical a;
    analog V(a) <+ d ? 1.0 : 0.0;
endmodule
connectrules rules; connect d2a split; endconnectrules
"""


def vams(text):
    """Wraps text in the Verilog-AMS keyword set, as a .vams file gets it from the driver."""
    return f'`begin_keywords "VAMS-2.3"\n{text}\n`end_keywords\n'


def compile_vams(text, options=None):
    tree = SyntaxTree.fromText(vams(DECLARATIONS + text), "test.vams")
    compilation = Compilation(Bag([options])) if options else Compilation()
    compilation.addSyntaxTree(tree)
    diags = compilation.getAllDiagnostics()
    assert not diags, [str(d.code) for d in diags]
    return compilation


RESISTOR = """
module res(p, n);
    inout p, n; electrical p, n;
    parameter real r = 1k;
    branch (p, n) b;
    analog I(b) <+ V(b) / r + 0 * n.potential.abstol;
endmodule
module dig(q); output q; logic q; reg q; endmodule
module top;
    electrical [0:1] bus = '{1.0, 2.0};
    electrical a, g; ground g;
    wire w;
    res r1(a, g);
    dig u(w);
    res r2(w, g);
endmodule
"""


def test_syntax_nodes():
    tree = SyntaxTree.fromText(vams(DECLARATIONS), "test.vams")
    kinds = [member.kind for member in tree.root.members]
    assert kinds[0] == SyntaxKind.NatureDeclaration
    assert SyntaxKind.DisciplineDeclaration in kinds
    assert SyntaxKind.ConnectRulesDeclaration in kinds


def test_keyword_mapping():
    # Without the driver, PreprocessorOptions.keywordMapping does what the
    # driver's mapping of .vams files does.
    options = PreprocessorOptions()
    options.keywordMapping = [(".../*.vams", KeywordVersion.vams_2_3)]
    tree = SyntaxTree.fromText(
        DECLARATIONS, SourceManager(), "test.vams", "dir/test.vams", Bag([options])
    )
    assert not tree.diagnostics
    assert tree.root.members[0].kind == SyntaxKind.NatureDeclaration


def test_natures_and_disciplines():
    compilation = compile_vams("")
    unit = compilation.getRoot().compilationUnits[0]
    natures = {m.name: m for m in unit if isinstance(m, NatureSymbol)}
    disciplines = {m.name: m for m in unit if isinstance(m, DisciplineSymbol)}

    voltage = natures["Voltage"]
    assert voltage.accessFunctionName == "V"
    assert voltage.findAttribute("abstol").value.value == 1e-6
    assert [a.name for a in voltage.ownAttributes] == ["units", "access", "abstol"]
    assert voltage.parent is None

    flux = natures["Flux"]
    assert flux.parent == voltage
    assert flux.baseNature == voltage
    assert flux.findAttribute("abstol").owner == flux
    assert flux.findAttribute("units").owner == voltage
    assert voltage.ddtNature == voltage
    assert flux.isCompatibleWith(voltage)

    electrical = disciplines["electrical"]
    assert electrical.potential == voltage
    assert electrical.flow == natures["Current"]
    assert electrical.getNature(PotentialOrFlow.Flow) == natures["Current"]
    assert electrical.domain == DisciplineDomain.Continuous
    assert disciplines["logic"].domain == DisciplineDomain.Discrete
    assert disciplines["magnetic"].flow is None
    assert not electrical.isCompatibleWith(disciplines["logic"])


def test_nets_branches_and_contributions():
    compilation = compile_vams(RESISTOR)
    top = compilation.getRoot().topInstances[0].body
    assert top.find("a").discipline.name == "electrical"
    assert top.find("g").isGround
    assert getDiscipline(top.find("a")).name == "electrical"
    assert top.find("w").discipline is None
    assert getNetDomain(top.find("w")) == DisciplineDomain.Discrete
    assert isContinuousNet(top.find("w"))

    body = top.find("r1").body
    branch = body.find("b")
    assert isinstance(branch, BranchSymbol)
    assert [t.symbol.name for t in branch.terminals] == ["p", "n"]
    assert branch.port is None
    assert branch.getNature(PotentialOrFlow.Potential).name == "Voltage"

    block = next(m for m in body if m.kind == SymbolKind.ProceduralBlock)
    assert block.procedureKind == ProceduralBlockKind.Analog
    assert block.isAnalog

    contribution = block.body
    assert isinstance(contribution, ContributionStatement)
    assert contribution.equation is None
    target = contribution.target
    assert isinstance(target, BranchAccessExpression)
    assert target.quantity == PotentialOrFlow.Flow
    assert target.nature.name == "Current"
    assert target.operands[0].symbol == branch


def test_visitor_reaches_analog_code():
    compilation = compile_vams(RESISTOR)
    found = []

    def visit(node):
        if isinstance(
            node,
            (ContributionStatement, BranchAccessExpression, NatureAttributeExpression),
        ):
            found.append(type(node).__name__)
        return VisitAction.Advance

    compilation.getRoot().topInstances[0].body.find("r1").body.visit(visit)
    assert found.count("ContributionStatement") == 1
    assert found.count("BranchAccessExpression") == 2
    assert found.count("NatureAttributeExpression") == 1


def test_nature_attribute_expression():
    compilation = compile_vams(RESISTOR)
    found = []

    def visit(node):
        if isinstance(node, NatureAttributeExpression):
            found.append(node)
        return VisitAction.Advance

    compilation.getRoot().topInstances[0].body.find("r1").body.visit(visit)
    attribute = found[0].attribute
    assert attribute.name == "abstol"
    assert attribute.owner.name == "Voltage"
    assert found[0].net.symbol.name == "n"


def test_discipline_resolution():
    compilation = compile_vams(RESISTOR)
    assert hasVamsSource(compilation)

    resolution = getDisciplineResolution(compilation)
    assert resolution.mode == ResolutionMode.Basic

    w = resolution.findSegment("top.w")
    assert w.discipline.name == "electrical"
    assert w.source == DisciplineSource.Resolved
    assert w.domain == DisciplineDomain.Continuous
    assert w.continuousSignal

    q = resolution.findSegment("top.u.q")
    assert q.discipline.name == "logic"
    assert q.source == DisciplineSource.Declared
    assert resolution.findSegment("top.nothing") is None

    bus = resolution.findSegment("top.bus")
    assert [e.value for e in bus.nodeset.value] == [1.0, 2.0]
    assert bus.nodesetFrom == "top"
    assert not bus.hierarchicalNodeset

    [insertion] = resolution.insertions
    assert insertion.instancePath == "top.u"
    assert insertion.port.name == "q"
    assert resolution.segments[insertion.upper].path == "top.w"
    assert resolution.segments[insertion.lower].path == "top.u.q"
    assert insertion.rule.module.name == "d2a"
    assert isConnectModule(insertion.rule.module)
    assert insertion.rule.continuousPort.discipline.name == "electrical"
    assert insertion.rule.discretePort.discipline.name == "logic"
    assert not insertion.simulatorDefault


def test_resolution_matches_json():
    compilation = compile_vams(RESISTOR)
    resolution = getDisciplineResolution(compilation)
    data = json.loads(serializeResolution(compilation))

    assert data["resolution"] == "Basic"
    paths = [s.path for s in resolution.segments if s.continuousSignal]
    assert [s["path"] for s in data["segments"]] == paths
    [module] = data["connectModules"]
    assert module["instance"] == "top.u"
    assert module["module"] == "d2a"
    assert module["mode"] == "split"


def test_detailed_resolution():
    options = CompilationOptions()
    options.amsDetailedResolution = True
    compilation = compile_vams(RESISTOR, options)
    assert getDisciplineResolution(compilation).mode == ResolutionMode.Detailed


def test_connect_rules():
    compilation = compile_vams("")
    unit = compilation.getRoot().compilationUnits[0]
    rules = next(m for m in unit if m.kind == SymbolKind.ConnectRules)
    [rule] = rules.insertionRules
    assert rule.module.name == "d2a"
    assert rule.continuousPort.discipline.name == "electrical"
    assert not rules.resolutionRules


def test_paramset():
    compilation = compile_vams("""
module core(t); inout t; electrical t;
    parameter real gain = 1.0;
endmodule
paramset fast core;
    parameter real size = 2.0;
    .gain = size * 2.0;
endparamset
module top; electrical x; fast #(.size(3.0)) chosen(x); endmodule
""")
    inst = compilation.getRoot().topInstances[0].body.find("chosen")
    assert inst.definition.name == "core"
    assert inst.body.find("gain").value.value == 6.0

    paramset = inst.body.paramset
    assert isinstance(paramset, ParamsetSymbol)
    assert paramset.module == inst.body
    assert paramset.declaration.name == "fast"
    assert paramset.find("size").value.value == 3.0


def test_driver_maps_vams_files(tmp_path):
    include = Path(__file__).resolve().parents[2] / "vams" / "include"
    top = tmp_path / "top.vams"
    top.write_text("""`include "disciplines.vams"
module top(p); inout p; electrical p;
    analog V(p) <+ 1.0;
endmodule
""")

    driver = Driver()
    driver.addStandardArgs()
    assert driver.parseCommandLine(
        f'slang-ams -I "{include.as_posix()}" "{top.as_posix()}"', CommandLineOptions()
    )
    assert driver.processOptions()
    assert driver.parseAllSources()
    compilation = driver.createCompilation()
    assert not compilation.getAllDiagnostics()
    p = compilation.getRoot().topInstances[0].body.find("p")
    assert p.discipline.name == "electrical"
    assert p.discipline.potential.accessFunctionName == "V"
