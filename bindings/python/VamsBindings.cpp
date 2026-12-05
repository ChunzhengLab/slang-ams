//------------------------------------------------------------------------------
// VamsBindings.cpp
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "pyslang.h"

#include "slang/ast/Compilation.h"
#include "slang/ast/vams/ParamsetSymbol.h"
#include "slang/ast/vams/VamsAccess.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsParameters.h"
#include "slang/ast/vams/VamsResolution.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/Json.h"

using namespace slang::ast::vams;

namespace {

// The discipline resolution of an elaborated design. Elaboration computes it for
// any design with disciplines, so elaborate first: computing it earlier would
// see the hierarchy before elaboration has checked it.
const DisciplineResolution& resolutionOf(Compilation& compilation) {
    if (!compilation.isElaborated())
        compilation.getSemanticDiagnostics();
    return compilation.getVamsState().getResolution(compilation);
}

template<typename T>
const T* optionalPtr(const std::optional<T>& value) {
    return value ? &*value : nullptr;
}

} // namespace

void registerVams(nb::module_& m) {
    EXPOSE_ENUM(m, PotentialOrFlow);
    EXPOSE_ENUM(m, DisciplineDomain);
    EXPOSE_ENUM(m, DisciplineSource);
    EXPOSE_ENUM(m, ResolutionMode);

    nb::enum_<VendorCompat>(m, "VendorCompat")
        .value("None_", VendorCompat::None)
        .value("Synopsys", VendorCompat::Synopsys);

    nb::class_<NatureAttribute>(m, "NatureAttribute")
        .def_ro("name", &NatureAttribute::name)
        .def_prop_ro("owner", [](const NatureAttribute& self) { return self.owner.get(); })
        .def_prop_ro("syntax", [](const NatureAttribute& self) { return self.syntax.get(); })
        .def_prop_ro("value", [](const NatureAttribute& self) { return self.getValue(); })
        .def_prop_ro("valueType", &NatureAttribute::getValueType)
        .def_prop_ro("assignedName", &NatureAttribute::getAssignedName)
        .def("__repr__", [](const NatureAttribute& self) {
            return fmt::format("NatureAttribute(\"{}\")", self.name);
        });

    nb::class_<NatureSymbol, Symbol>(m, "NatureSymbol")
        .def_prop_ro("ownAttributes", &NatureSymbol::getOwnAttributes, byrefint)
        .def_prop_ro("parent", &NatureSymbol::getParent)
        .def_prop_ro("parentDiscipline", &NatureSymbol::getParentDiscipline)
        .def_prop_ro("baseNature", [](const NatureSymbol& self) { return &self.getBaseNature(); })
        .def_prop_ro("accessFunctionName", &NatureSymbol::getAccessFunctionName)
        .def_prop_ro("ddtNature", [](const NatureSymbol& self) { return &self.getDdtNature(); })
        .def_prop_ro("idtNature", [](const NatureSymbol& self) { return &self.getIdtNature(); })
        .def("findAttribute", &NatureSymbol::findAttribute, byref, "name"_a)
        .def("isCompatibleWith", &NatureSymbol::isCompatibleWith, "other"_a);

    nb::class_<DisciplineSymbol, Symbol>(m, "DisciplineSymbol")
        .def_prop_ro("potential",
                     [](const DisciplineSymbol& self) {
                         return self.getNature(PotentialOrFlow::Potential);
                     })
        .def_prop_ro("flow",
                     [](const DisciplineSymbol& self) {
                         return self.getNature(PotentialOrFlow::Flow);
                     })
        .def_prop_ro("domain", &DisciplineSymbol::getDomain)
        .def("getNature", &DisciplineSymbol::getNature, byref, "which"_a)
        .def("getOverrides", &DisciplineSymbol::getOverrides, byrefint, "which"_a)
        .def("findAttribute", &DisciplineSymbol::findAttribute, byref, "which"_a, "name"_a)
        .def("isCompatibleWith", &DisciplineSymbol::isCompatibleWith, "other"_a);

    nb::class_<BranchSymbol, Symbol>(m, "BranchSymbol")
        .def_prop_ro("terminals", &BranchSymbol::getTerminals)
        .def_prop_ro("port", &BranchSymbol::getPort)
        .def_prop_ro("range", &BranchSymbol::getRange)
        .def("getNature", &BranchSymbol::getNature, byref, "which"_a);

    nb::class_<ConnectPort>(m, "ConnectPort")
        .def_ro("direction", &ConnectPort::direction)
        .def_prop_ro("discipline", [](const ConnectPort& self) { return self.discipline.get(); })
        .def_ro("wreal", &ConnectPort::wreal)
        .def("__repr__", [](const ConnectPort& self) {
            return fmt::format("ConnectPort({}, \"{}\")", toString(self.direction),
                               self.discipline->name);
        });

    nb::class_<ConnectInsertionRule>(m, "ConnectInsertionRule")
        .def_prop_ro("syntax", [](const ConnectInsertionRule& self) { return self.syntax.get(); })
        .def_ro("module", &ConnectInsertionRule::module)
        .def_prop_ro(
            "continuousPort",
            [](const ConnectInsertionRule& self) { return optionalPtr(self.continuousPort); },
            byrefint)
        .def_prop_ro(
            "discretePort",
            [](const ConnectInsertionRule& self) { return optionalPtr(self.discretePort); },
            byrefint);

    nb::class_<ConnectResolutionRule>(m, "ConnectResolutionRule")
        .def_prop_ro("syntax", [](const ConnectResolutionRule& self) { return self.syntax.get(); })
        .def_ro("disciplines", &ConnectResolutionRule::disciplines)
        .def_ro("result", &ConnectResolutionRule::result);

    nb::class_<ConnectRulesSymbol, Symbol>(m, "ConnectRulesSymbol")
        .def_prop_ro("insertionRules", &ConnectRulesSymbol::getInsertionRules, byrefint)
        .def_prop_ro("resolutionRules", &ConnectRulesSymbol::getResolutionRules, byrefint);

    auto paramset = scopeClass<ParamsetSymbol, Symbol>(m, "ParamsetSymbol");
    paramset.def_ro("declaration", &ParamsetSymbol::declaration)
        .def_ro("associatedParamset", &ParamsetSymbol::associatedParamset)
        .def_ro("module", &ParamsetSymbol::module)
        .def_ro("body", &ParamsetSymbol::body)
        .def_ro("selectedAssignments", &ParamsetSymbol::selectedAssignments)
        .def_ro("outputs", &ParamsetSymbol::outputs, byrefint)
        .def_ro("systemParameters", &ParamsetSymbol::systemParameters);

    nb::class_<ParamsetSymbol::Output>(paramset, "Output")
        .def_ro("variable", &ParamsetSymbol::Output::variable)
        .def_ro("assignment", &ParamsetSymbol::Output::assignment);

    nb::class_<BranchAccessExpression, Expression>(m, "BranchAccessExpression")
        .def_prop_ro("nature", [](const BranchAccessExpression& self) { return &self.nature; })
        .def_ro("quantity", &BranchAccessExpression::quantity)
        .def_ro("operands", &BranchAccessExpression::operands, byrefint);

    nb::class_<NatureAttributeExpression, Expression>(m, "NatureAttributeExpression")
        .def_prop_ro(
            "net", [](const NatureAttributeExpression& self) { return &self.net; }, byrefint)
        .def_prop_ro("attribute",
                     [](const NatureAttributeExpression& self) { return &self.attribute; });

    nb::class_<ContributionStatement, Statement>(m, "ContributionStatement")
        .def_prop_ro(
            "target", [](const ContributionStatement& self) { return &self.target; }, byrefint)
        .def_prop_ro(
            "value", [](const ContributionStatement& self) { return &self.value; }, byrefint)
        .def_ro("equation", &ContributionStatement::equation, byrefint);

    nb::class_<NetSegment>(m, "NetSegment")
        .def_ro("path", &NetSegment::path)
        .def_prop_ro("symbol", [](const NetSegment& self) { return self.symbol.get(); })
        .def_ro("discipline", &NetSegment::discipline)
        .def_ro("domain", &NetSegment::domain)
        .def_ro("source", &NetSegment::source)
        .def_ro("nodeset", &NetSegment::nodeset)
        .def_ro("nodesetFrom", &NetSegment::nodesetFrom)
        .def_ro("hierarchicalNodeset", &NetSegment::hierarchicalNodeset)
        .def_ro("continuousSignal", &NetSegment::continuousSignal)
        .def("__repr__",
             [](const NetSegment& self) { return fmt::format("NetSegment(\"{}\")", self.path); });

    nb::class_<ConnectInsertion>(m, "ConnectInsertion")
        .def_ro("instancePath", &ConnectInsertion::instancePath)
        .def_prop_ro("port", [](const ConnectInsertion& self) { return self.port.get(); })
        .def_ro("upper", &ConnectInsertion::upper)
        .def_ro("lower", &ConnectInsertion::lower)
        .def_ro("rule", &ConnectInsertion::rule)
        .def_ro("simulatorDefault", &ConnectInsertion::simulatorDefault)
        .def("__repr__", [](const ConnectInsertion& self) {
            return fmt::format("ConnectInsertion(\"{}\", \"{}\")", self.instancePath,
                               self.port->name);
        });

    nb::class_<DisciplineResolution>(m, "DisciplineResolution")
        .def_prop_ro("segments", &DisciplineResolution::getSegments, byrefint)
        .def_prop_ro("insertions", &DisciplineResolution::getInsertions, byrefint)
        .def_prop_ro("mode", &DisciplineResolution::getMode)
        .def("findSegment", &DisciplineResolution::findSegment, byrefint, "path"_a)
        .def("isContinuousAnywhere", &DisciplineResolution::isContinuousAnywhere, "symbol"_a);

    m.def("getDisciplineResolution", &resolutionOf, byref, nb::keep_alive<0, 1>(), "compilation"_a,
          "The discipline resolution of a Verilog-AMS design [VAMS 7.4], elaborating it "
          "first if needed. The mode comes from CompilationOptions.amsDetailedResolution.");
    m.def(
        "serializeResolution",
        [](Compilation& compilation) {
            resolutionOf(compilation);
            JsonWriter writer;
            writer.setPrettyPrint(true);
            serializeResolution(compilation, writer);
            return std::string(writer.view());
        },
        "compilation"_a,
        "The discipline resolution as JSON, the same as the 'vams' member of --ast-json.");

    m.def("getBranchNature", &getBranchNature, byref, "first"_a, "second"_a, "which"_a);
    m.def("getDiscipline", &getDiscipline, byref, "symbol"_a);
    m.def("getNetDomain", &getNetDomain, "net"_a);
    m.def("isContinuousNet", &isContinuousNet, "net"_a);
    m.def("isOutputVariable", &isOutputVariable, "variable"_a);
    m.def("isConnectModule", &isConnectModule, "definition"_a);
    m.def("isWreal", &isWreal, "net"_a);
    m.def("hasVamsSource", &hasVamsSource, "compilation"_a);
    m.def("getSystemParameterOverride", &getSystemParameterOverride, byref, "body"_a, "name"_a);
}
