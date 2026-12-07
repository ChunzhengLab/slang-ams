// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/symbols/AttributeSymbol.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/NetType.h"
#include "slang/ast/types/Type.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/diagnostics/AnalysisDiags.h"
#include "slang/diagnostics/ExpressionsDiags.h"
#include "slang/diagnostics/LookupDiags.h"
#include "slang/diagnostics/SysFuncsDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/driver/CompatSettings.h"
#include "slang/driver/Driver.h"
#include "slang/parsing/Preprocessor.h"

namespace {

constexpr std::string_view vamsDisciplines = R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
discipline electrical; potential Voltage; domain continuous; enddiscipline
discipline ddiscrete; domain discrete; enddiscipline
)";

Bag synopsysBag(std::vector<std::string> predefines = {}, std::vector<std::string> undefines = {}) {
    PreprocessorOptions pp;
    pp.enableSynopsysAmsMacros = true;
    pp.predefines = std::move(predefines);
    pp.undefines = std::move(undefines);

    CompilationOptions co;
    co.vamsCompat = vams::VendorCompat::Synopsys;

    Bag bag;
    bag.set(pp);
    bag.set(co);
    return bag;
}

std::shared_ptr<SyntaxTree> parseSvWithBag(std::string_view text, const Bag& bag) {
    return SyntaxTree::fromFileInMemory(text, SyntaxTree::getDefaultSourceManager(), {}, {}, bag);
}

std::shared_ptr<SyntaxTree> parseVamsWithBag(std::string_view text, const Bag& bag) {
    return SyntaxTree::fromFileInMemory(withKeywords("VAMS-2023", text),
                                        SyntaxTree::getDefaultSourceManager(), {}, {}, bag);
}

std::vector<DiagCode> runErrors(Compilation& compilation, bool withAnalysis = false) {
    std::vector<DiagCode> codes;
    for (auto& diag : compilation.getAllDiagnostics()) {
        if (diag.isError())
            codes.push_back(diag.code);
    }
    if (withAnalysis && codes.empty()) {
        compilation.freeze();
        analysis::AnalysisManager analysis;
        analysis.analyze(compilation);
        for (auto& diag : analysis.getDiagnostics()) {
            if (diag.isError())
                codes.push_back(diag.code);
        }
    }
    return codes;
}

std::vector<DiagCode> synopsysSvErrors(std::string_view source, bool withAnalysis = false) {
    auto bag = synopsysBag();
    Compilation compilation(bag);
    compilation.addSyntaxTree(parseSvWithBag(source, bag));
    return runErrors(compilation, withAnalysis);
}

std::vector<DiagCode> synopsysVamsErrors(std::string_view source, bool withAnalysis = false) {
    auto bag = synopsysBag();
    Compilation compilation(bag);
    compilation.addSyntaxTree(parseVamsWithBag(source, bag));
    return runErrors(compilation, withAnalysis);
}

/// Errors of a design with SystemVerilog and Verilog-AMS parts. Only the
/// SystemVerilog part can import snps_msv_nettype_pkg, since Verilog-AMS has no
/// import; its wreal resolves as --wreal says.
std::vector<DiagCode> synopsysMixedErrors(std::string_view sv, std::string_view vams,
                                          bool withAnalysis = false) {
    auto bag = synopsysBag();
    Compilation compilation(bag);
    compilation.addSyntaxTree(parseSvWithBag(sv, bag));
    compilation.addSyntaxTree(parseVamsWithBag(vams, bag));
    return runErrors(compilation, withAnalysis);
}

} // namespace

TEST_CASE("VAMS Synopsys --compat synopsys-ams driver wiring and predefined macros") {
    using namespace slang::driver;

    Driver driver;
    driver.addStandardArgs();
    const char* argv[] = {"slang", "--compat", "synopsys-ams"};
    REQUIRE(driver.parseCommandLine(3, argv));
    REQUIRE(driver.processOptions(false));
    REQUIRE(driver.options.compat == CompatMode::SynopsysAms);

    // VCS AMS users run VCS: the mode includes the leniencies of --compat vcs.
    CompatSettings settings, vcs;
    settings.setMode(CompatMode::SynopsysAms);
    vcs.setMode(CompatMode::Vcs);
    CHECK(settings.getVamsCompat() == vams::VendorCompat::Synopsys);
    CHECK(std::ranges::equal(settings.getCompilationFlags(), vcs.getCompilationFlags()));
    CHECK(std::ranges::equal(settings.getAnalysisFlags(), vcs.getAnalysisFlags()));

    // --wreal chooses how wreal nets resolve, as VCS's -wreal option does, only
    // under synopsys-ams; init_val_z only concerns simulation.
    auto wrealOption = [](std::vector<const char*> args) -> std::optional<std::string> {
        Driver d;
        d.addStandardArgs();
        args.insert(args.begin(), "slang");
        if (!d.parseCommandLine(int(args.size()), args.data()) || !d.processOptions(false))
            return std::nullopt;
        return d.createOptionBag().getOrDefault<CompilationOptions>().wrealResolution;
    };
    CHECK(wrealOption({"--compat", "synopsys-ams", "--wreal", "res_sum"}) == "res_sum");
    CHECK(wrealOption({"--compat", "synopsys-ams", "--wreal", "res_4state"}) == "res_4state");
    CHECK(wrealOption({"--compat", "synopsys-ams", "--wreal", "init_val_z"}) == "");
    CHECK(!wrealOption({"--compat", "synopsys-ams", "--wreal", "bogus"}));
    CHECK(!wrealOption({"--wreal", "res_sum"}));

    // --ams-discipline and --ams-dresolution, VCS's -ams_discipline and
    // -ams_dresolution, work in every mode.
    {
        Driver d;
        d.addStandardArgs();
        const char* args[] = {"slang", "--ams-discipline", "logic", "--ams-dresolution"};
        REQUIRE(d.parseCommandLine(4, args));
        REQUIRE(d.processOptions(false));
        auto options = d.createOptionBag().getOrDefault<CompilationOptions>();
        CHECK(options.amsDefaultDiscipline == "logic");
        CHECK(options.amsDetailedResolution);
    }

    auto bag = driver.createOptionBag();
    CHECK(bag.getOrDefault<CompilationOptions>().vamsCompat == vams::VendorCompat::Synopsys);
    CHECK(bag.getOrDefault<PreprocessorOptions>().enableSynopsysAmsMacros);

    // Default mode must NOT define `VCS`, `wrealXState`, or `wrealZState`.
    {
        Compilation defComp;
        defComp.addSyntaxTree(SyntaxTree::fromText(R"(
module top;
`ifdef VCS
    localparam int has_vcs = 1;
`else
    localparam int has_vcs = 0;
`endif
`ifdef wrealXState
    localparam int has_x = 1;
`else
    localparam int has_x = 0;
`endif
`ifdef wrealZState
    localparam int has_z = 1;
`else
    localparam int has_z = 0;
`endif
endmodule
)"));
        CHECK(runErrors(defComp).empty());
        auto& top = defComp.getRoot().topInstances.front()->body;
        CHECK(top.find<ParameterSymbol>("has_vcs").getValue().integer() == 0);
        CHECK(top.find<ParameterSymbol>("has_x").getValue().integer() == 0);
        CHECK(top.find<ParameterSymbol>("has_z").getValue().integer() == 0);
    }

    // synopsys-ams defines `VCS`, `wrealXState`, and `wrealZState` matching package constants.
    {
        auto sBag = synopsysBag();
        Compilation comp(sBag);
        comp.addSyntaxTree(parseSvWithBag(R"(
import snps_msv_nettype_pkg::*;
module top;
`ifdef VCS
    localparam int has_vcs = `VCS;
`else
    localparam int has_vcs = 0;
`endif
    localparam real x_val = `wrealXState;
    localparam real z_val = `wrealZState;
    localparam bit distinct = (`wrealXState != `wrealZState);
    localparam bit match_x = (`wrealXState == realX);
    localparam bit match_z = (`wrealZState == realZ);
    real r;
    initial begin
        r = `wrealZState;
        if (r === `wrealXState)
            r = 0.0;
    end
endmodule
)",
                                          sBag));
        CHECK(runErrors(comp, true).empty());
        auto& top = comp.getRoot().topInstances.front()->body;
        CHECK(top.find<ParameterSymbol>("has_vcs").getValue().integer() == 1);
        CHECK(top.find<ParameterSymbol>("distinct").getValue().integer() == 1);
        CHECK(top.find<ParameterSymbol>("match_x").getValue().integer() == 1);
        CHECK(top.find<ParameterSymbol>("match_z").getValue().integer() == 1);
        CHECK(top.find<ParameterSymbol>("x_val").getValue().isReal());
        CHECK(top.find<ParameterSymbol>("z_val").getValue().isReal());
    }

    // User -D overrides default `VCS=1`, and -U undefines it.
    {
        auto dBag = synopsysBag({"VCS=2"});
        Compilation comp(dBag);
        comp.addSyntaxTree(parseSvWithBag("module top; localparam int v = `VCS; endmodule", dBag));
        CHECK(runErrors(comp).empty());
        CHECK(comp.getRoot()
                  .topInstances.front()
                  ->body.find<ParameterSymbol>("v")
                  .getValue()
                  .integer() == 2);
    }
    {
        auto uBag = synopsysBag({}, {"VCS"});
        Compilation comp(uBag);
        comp.addSyntaxTree(parseSvWithBag(R"(
module top;
`ifdef VCS
    localparam int v = 1;
`else
    localparam int v = 0;
`endif
endmodule
)",
                                          uBag));
        CHECK(runErrors(comp).empty());
        CHECK(comp.getRoot()
                  .topInstances.front()
                  ->body.find<ParameterSymbol>("v")
                  .getValue()
                  .integer() == 0);
    }

    // `undefineall restores predefined Synopsys macros just like SV_COV_*.
    {
        auto sBag = synopsysBag();
        Compilation comp(sBag);
        comp.addSyntaxTree(parseSvWithBag(R"(
`undefineall
module top;
`ifdef VCS
    localparam real x = `wrealXState;
    localparam int ok = 1;
`else
    localparam int ok = 0;
`endif
endmodule
)",
                                          sBag));
        CHECK(runErrors(comp).empty());
        CHECK(comp.getRoot()
                  .topInstances.front()
                  ->body.find<ParameterSymbol>("ok")
                  .getValue()
                  .integer() == 1);
    }

    // real-case-eq is suppressed under --compat synopsys-ams, kept in Default.
    {
        auto checkRealCaseEq = [](CompatMode mode) {
            DiagnosticEngine engine(SyntaxTree::getDefaultSourceManager());
            CompatSettings cs;
            cs.setMode(mode);
            cs.configureDiagnostics(engine);
            return engine.getSeverity(diag::RealCaseEq, SourceLocation::NoLocation);
        };
        CHECK(checkRealCaseEq(CompatMode::Default) == DiagnosticSeverity::Warning);
        CHECK(checkRealCaseEq(CompatMode::SynopsysAms) == DiagnosticSeverity::Ignored);
    }
}

TEST_CASE("VAMS Synopsys $snps_* SPICE access, force, and VPI tasks in pure SV") {
    constexpr std::string_view svSource = R"(
module sub(input wire a);
    wire inner_w;
endmodule

module top;
    wire w_node;
    wire [3:0] w_bus;
    reg [3:0] r_bus;
    real v1, v2, cur;
    string path = "top.u_sp.n1";

    sub u1(.a(w_node));

    initial begin
        // SPICE access & force/release functions/tasks (Ch. 3 & VCS UG Ch. 33)
        v1 = $snps_get_volt(path);
        v2 = $snps_get_volt("top.u_sp.n2");
        v1 = $snps_get_volt(top.u_sp.spcell.n1);
        v1 = $snps_get_volt(snps_top.\x1_[0] .in);
        v1 = $snps_get_volt(w_node);
        v2 = $snps_get_voltage(top.u_sp.spcell.n2);
        cur = $snps_get_port_current(path);
        cur = $snps_get_port_current(top.u_sp.x1.r2.p);
        $snps_force_volt(top.u_sp.spcell.n1, 1.8);
        $snps_force_volt(path, v1);
        $snps_release_volt(top.u_sp.spcell.n1);
        $snps_release_volt(path);
        $snps_inject_current(top.u_sp.spcell.n1, 1.0e-5);
        $snps_inject_current(path, cur);

        // Appendix G VPI tasks (including 2-arg $snps_get_volt task form)
        $snps_get_volt(w_node, v1);
        $snps_a2d_node(w_node, "x1.n_a2d");
        $snps_d2a_node(w_node, "x1.n_d2a");
        $snps_inout_node(w_node, "x1.n_io");
        $snps_add_cap(w_node, 1.5e-12);
        $snps_set_volt(w_node, 1.2);
        $snps_save_waveform(w_node, w_bus[0], r_bus, r_bus[1], u1, 0, u1, 2, u1);
        $snps_module();
        $snps_module(1);
    end
endmodule
)";

    // Accepted cleanly under --compat synopsys-ams (even with zero VAMS sources!).
    CHECK(synopsysSvErrors(svSource, true).empty());

    // Rejected in Default mode: all $snps_* remain unknown system names.
    {
        auto codes = compileCodes(SyntaxTree::fromText(R"(
module top;
    real v;
    string p = "x.n";
    initial v = $snps_get_volt(p);
endmodule
)"));
        CHECK(codes == std::vector{diag::UnknownSystemName});
    }
}

TEST_CASE(
    "VAMS Synopsys $snps_get_areal/aint, $snps_get_dreal/dint, and $snps_get_driver_strength") {
    constexpr std::string_view vaModule = R"(
module va_blk(p, q);
    inout p, q;
    electrical p, q;
    real a_real;
    real a_arr [0:1];
    integer a_int;
    integer i_arr [0:1];
    real from_dreal;
    real from_darr;
    integer from_dint;
    integer from_dcfg;
    real drv_r;
    analog begin
        a_real = V(p);
        a_arr[0] = V(p);
        a_int = (V(p) > 0.5) ? 1 : 0;
        i_arr[0] = a_int;
        from_dreal = $snps_get_dreal(sv_real);
        from_darr = $snps_get_dreal(sv_arr[0]);
        from_dint = $snps_get_dint(sv_int);
        from_dcfg = $snps_get_dint(sv_cfg.k);
        drv_r = $snps_get_driver_strength(p);
        V(q) <+ from_dreal + from_darr + from_dint + from_dcfg + drv_r;
    end
endmodule
)";

    constexpr std::string_view svTop = R"(
module top;
    typedef struct { int k; } cfg_t;
    real sv_real = 1.25;
    real sv_arr [0:1] = '{0.5, 1.5};
    int sv_int = 3;
    cfg_t sv_cfg = '{k: 2};
    real r_sample, r_elem;
    integer i_sample, i_elem;
    real v_probe;
    wire n_p, n_q;

    va_blk u_va(.p(n_p), .q(n_q));

    initial begin
        r_sample = $snps_get_areal(u_va.a_real);
        r_elem = $snps_get_areal(u_va.a_arr[0]);
        i_sample = $snps_get_aint(u_va.a_int);
        i_elem = $snps_get_aint(u_va.i_arr[0]);
        v_probe = $snps_get_volt(u_va.p);
        $snps_force_volt(u_va.p, 1.8);
        $snps_a2d_node(u_va.q, "x1.q");
    end
endmodule
)";

    auto bag = synopsysBag();
    Compilation comp(bag);
    comp.addSyntaxTree(parseVamsWithBag(fmt::format("{}\n{}", vamsDisciplines, vaModule), bag));
    comp.addSyntaxTree(parseSvWithBag(svTop, bag));
    CHECK(runErrors(comp, true).empty());

    // Direct hierarchical read of the same analog variable MUST still trigger LRM 6.7.1 error.
    {
        Compilation compDirect(bag);
        compDirect.addSyntaxTree(
            parseVamsWithBag(fmt::format("{}\n{}", vamsDisciplines, vaModule), bag));
        compDirect.addSyntaxTree(parseSvWithBag(R"(
module top;
    typedef struct { int k; } cfg_t;
    real sv_real = 1.25;
    real sv_arr [0:1] = '{0.5, 1.5};
    int sv_int = 3;
    cfg_t sv_cfg = '{k: 2};
    real bad_sample;
    wire n_p, n_q;
    va_blk u_va(.p(n_p), .q(n_q));
    initial bad_sample = u_va.a_real;
endmodule
)",
                                                bag));
        // VCS reads a Verilog-A real hierarchically (VCS UG Ch. 33's snps_absdelta
        // example reads r1.areal), so a read is no error under synopsys-ams.
        CHECK(runErrors(compDirect).empty());
    }

    // Canonical instance body caching must NOT suppress parent-variable checks on sibling
    // instances when the first instance falls back to a local variable (or lacks a parent var).
    {
        Compilation compSiblings(bag);
        compSiblings.addSyntaxTree(parseVamsWithBag(fmt::format("{}\n{}", vamsDisciplines, R"(
module va_probe(p);
    inout p;
    electrical p;
    real fallback_v;
    analog begin
        V(p) <+ $snps_get_dreal(fallback_v);
    end
endmodule
)"),
                                                    bag));
        compSiblings.addSyntaxTree(parseSvWithBag(R"(
module good_parent;
    wire w;
    // Does not declare fallback_v -> falls back to local real in va_probe.
    va_probe u_ok(.p(w));
endmodule
module bad_parent;
    int fallback_v = 1; // Wrong type (int instead of real) in parent!
    wire w;
    va_probe u_bad(.p(w));
endmodule
module top;
    good_parent g();
    bad_parent b();
endmodule
)",
                                                  bag));
        CHECK(runErrors(compSiblings) == std::vector{diag::BadSystemSubroutineArg});
    }
}

TEST_CASE("VAMS Synopsys snps_above, snps_cross, and snps_absdelta digital event functions") {
    constexpr std::string_view svEvents = R"(
module top;
    reg en = 1'b1;
    real ttol = 1e-9;
    real etol = 1e-6;
    real delta = 0.1;
    integer hits = 0;

    always @(snps_above($snps_get_volt(top.sp.n1) - 1.2))
        hits = hits + 1;
    always @(snps_above($snps_get_volt(top.sp.n1) - 0.5, ttol, etol, en))
        hits = hits + 1;
    always @(snps_cross($snps_get_volt(top.sp.n1) - 0.9, 1))
        hits = hits + 1;
    always @(snps_cross($snps_get_volt(top.sp.n1) - 0.9, -1, ttol, , en))
        hits = hits + 1;
    always @(snps_cross($snps_get_volt(top.sp.n1) - 0.9, 0, , etol))
        hits = hits + 1;
    always @(snps_absdelta($snps_get_port_current(top.sp.x1.p), 2.0e-6, , , en))
        hits = hits + 1;
    always @(snps_absdelta($snps_get_voltage(top.sp.n2), delta, ttol, etol, en))
        hits = hits + 1;
endmodule
)";

    CHECK(synopsysSvErrors(svEvents, true).empty());

    // User-defined function with the same name takes precedence.
    CHECK(synopsysSvErrors(R"(
module top;
    function automatic int snps_above(real x);
        return x > 0.0;
    endfunction
    int flag;
    initial flag = snps_above(1.0);
endmodule
)")
              .empty());

    // Default mode rejects snps_above as undeclared.
    {
        Compilation defComp;
        defComp.addSyntaxTree(SyntaxTree::fromText(R"(
module top;
    real v = 0.0;
    always @(snps_above(v - 1.0)) ;
endmodule
)"));
        CHECK(runErrors(defComp) == std::vector{diag::UndeclaredIdentifier});
    }
}

TEST_CASE("VAMS Synopsys $snps_* and snps_* counterexamples") {
    constexpr std::string_view decls = R"(
module sub;
    wire w;
endmodule
)";

    const Counterexample svCases[] = {
        {"$snps_get_volt too few args",
         "module t; real r; initial r = $snps_get_volt(); endmodule",
         {diag::TooFewArguments}},
        {"$snps_get_volt too many args",
         "module t; wire w; real r; initial $snps_get_volt(w, r, r); endmodule",
         {diag::TooManyArguments}},
        {"$snps_get_volt integer literal target",
         "module t; real r; initial r = $snps_get_volt(123); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_get_volt non-string local variable",
         "module t; int k; real r; initial r = $snps_get_volt(k); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_get_volt arithmetic expression target",
         "module t; real a, b, r; initial r = $snps_get_volt(a + b); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_get_volt undeclared bare name",
         "module t; real r; initial r = $snps_get_volt(missing_sig); endmodule",
         {diag::UndeclaredIdentifier}},
        {"$snps_get_volt 2-arg string instead of net",
         "module t; real r; initial $snps_get_volt(\"x.n\", r); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_get_volt 2-arg int lvalue instead of real",
         "module t; wire w; int k; initial $snps_get_volt(w, k); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_get_volt 2-arg non-assignable literal",
         "module t; wire w; initial $snps_get_volt(w, 1.0); endmodule",
         {diag::ExpressionNotAssignable}},
        {"$snps_get_volt not constant",
         "module t; localparam real p = $snps_get_volt(a.b); endmodule",
         {diag::SysFuncNotConst}},
        {"$snps_force_volt non-numeric value",
         "module t; initial $snps_force_volt(a.b, \"bad\"); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_inject_current missing 2nd arg",
         "module t; initial $snps_inject_current(a.b); endmodule",
         {diag::TooFewArguments}},
        {"$snps_module with too many args",
         "module t; initial $snps_module(1, 2); endmodule",
         {diag::TooManyArguments}},
        {"$snps_module non-integral arg",
         "module t; initial $snps_module(\"bad\"); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_get_volt invalid member select on local wire net",
         "module t; wire w; real r; initial r = $snps_get_volt(w.foo); endmodule",
         {diag::InvalidMemberAccess}},
        {"$snps_get_volt 2-arg form used in value expression",
         "module t; wire w; real r, s; initial s = $snps_get_volt(w, r); endmodule",
         {diag::BadAssignment}},
        {"$snps_a2d_node var instead of net",
         "module t; reg r; initial $snps_a2d_node(r, \"x.n\"); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_d2a_node non-string path",
         "module t; wire w; initial $snps_d2a_node(w, 42); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_add_cap negative capacitance",
         "module t; wire w; initial $snps_add_cap(w, -1.0e-12); endmodule",
         {diag::SnpsArgumentNegative}},
        {"$snps_save_waveform no args",
         "module t; initial $snps_save_waveform(); endmodule",
         {diag::TooFewArguments}},
        {"$snps_save_waveform level after net instead of instance",
         "module t; wire w; initial $snps_save_waveform(w, 0); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_save_waveform negative level after instance",
         "module t; sub u(); initial $snps_save_waveform(u, -1); endmodule",
         {diag::SnpsArgumentNegative}},
        {"$snps_get_areal literal instead of var",
         "module t; real r; initial r = $snps_get_areal(1.5); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_get_areal integer var",
         "module t; int k; real r; initial r = $snps_get_areal(k); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_get_aint real var",
         "module t; real r; int k; initial k = $snps_get_aint(r); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_get_dreal in digital context",
         "module t; real r, s; initial s = $snps_get_dreal(r); endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"$snps_get_dint in digital context",
         "module t; int i, j; initial j = $snps_get_dint(i); endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"$snps_get_driver_strength in digital context",
         "module t; wire w; real r; initial r = $snps_get_driver_strength(w); endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"snps_above outside event control",
         "module t; event e; initial e = snps_above(1.0); endmodule",
         {diag::SnpsEventOutsideControl}},
        {"snps_above negative time_tol",
         "module t; always @(snps_above(1.0, -1e-9)) ; endmodule",
         {diag::SnpsArgumentNegative}},
        {"snps_above non-integral enable",
         "module t; always @(snps_above(1.0, 1e-9, 1e-6, 1.5)) ; endmodule",
         {diag::BadSystemSubroutineArg}},
        {"snps_cross invalid direction 2",
         "module t; always @(snps_cross(1.0, 2)) ; endmodule",
         {diag::SnpsCrossDirection}},
        {"snps_cross invalid direction -2",
         "module t; always @(snps_cross(1.0, -2)) ; endmodule",
         {diag::SnpsCrossDirection}},
        {"snps_cross negative expr_tol",
         "module t; always @(snps_cross(1.0, 1, 1e-9, -1e-6)) ; endmodule",
         {diag::SnpsArgumentNegative}},
        {"snps_absdelta missing delta",
         "module t; always @(snps_absdelta(1.0)) ; endmodule",
         {diag::TooFewArguments}},
        {"snps_absdelta negative delta",
         "module t; always @(snps_absdelta(1.0, -0.1)) ; endmodule",
         {diag::SnpsArgumentNegative}},
    };

    checkCounterexamples(decls, svCases,
                         [](std::string_view src) { return synopsysSvErrors(src); });

    // Analog-context counterexamples in VAMS.
    const Counterexample vamsCases[] = {
        {"$snps_get_volt in analog block",
         "module t(p); electrical p; real r; analog r = $snps_get_volt(p); endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"$snps_force_volt in analog block",
         "module t(p); electrical p; analog $snps_force_volt(p, 1.0); endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"$snps_get_driver_strength non-net arg",
         "module t(p); electrical p; real r; analog r = $snps_get_driver_strength(1.0); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"$snps_get_driver_strength in analog function",
         R"(
module t(p);
    electrical p;
    analog function real f(input real x);
        f = $snps_get_driver_strength(x);
    endfunction
    analog V(p) <+ f(1.0);
endmodule
)",
         {diag::AnalogConstructInRestrictedContext}},
        {"bare electrical net inside snps_above still triggers DigitalContinuousNetReference",
         R"(
module t(p);
    electrical p;
    integer k;
    always @(snps_above(p - 0.5)) k = 1;
endmodule
)",
         {diag::DigitalContinuousNetReference}},
        {"snps_above forbidden inside analog block event control",
         R"(
module t(p);
    electrical p;
    real r;
    analog begin
        @(snps_above(1.0)) r = 1.0;
    end
endmodule
)",
         {diag::AnalogConstructInRestrictedContext}},
    };

    checkCounterexamples(vamsDisciplines, vamsCases,
                         [](std::string_view src) { return synopsysVamsErrors(src); });
}

TEST_CASE("VAMS Synopsys snps_msv_nettype_pkg predefined nettypes, structs, resolvers, and driver "
          "rules") {
    // Absent in Default mode.
    {
        Compilation defComp;
        defComp.addSyntaxTree(
            SyntaxTree::fromText("import snps_msv_nettype_pkg::*; module t; endmodule"));
        CHECK(runErrors(defComp) == std::vector{diag::UnknownPackage});
    }

    // All 17 predefined nettypes, 4 struct types, realX/realZ, and reuse of resolution function.
    constexpr std::string_view pkgUsage = R"(
import snps_msv_nettype_pkg::*;

module top;
    // Reuse a built-in resolution function in a user nettype.
    nettype real custom_real with wreal_rf_4state;
    custom_real cr;

    // 6 wreal variants + voltage_r + current_r (all multi-driver capable).
    wreal1driver n_1d;
    wreal4state  n_4s;
    wrealavg     n_avg;
    wrealmax     n_max;
    wrealmin     n_min;
    wrealsum     n_sum;
    voltage_r    n_vr;
    current_r    n_cr;

    // Struct-based nettypes.
    r_wire        n_rw;
    i_wire        n_iw;
    th_wire       n_th;
    v_wire_4state n_v4;
    v_wire_avg    n_va;
    v_wire_max    n_vmx;
    v_wire_min    n_vmn;
    v_wire_one    n_vo;
    v_wire_sum    n_vs;

    // Multiple continuous drivers on resolved nettypes.
    assign n_1d  = 1.0; assign n_1d  = realZ;
    assign n_4s  = 1.0; assign n_4s  = 2.0;
    assign n_avg = 1.0; assign n_avg = 3.0;
    assign n_max = 1.0; assign n_max = 3.0;
    assign n_min = 1.0; assign n_min = 3.0;
    assign n_sum = 1.0; assign n_sum = 3.0;
    assign n_vr  = 1.0; assign n_vr  = 1.8;
    assign n_cr  = 0.1; assign n_cr  = 0.2;
    assign cr    = 0.5; assign cr    = 1.5;

    // Single driver on r_wire (no resolution function).
    assign n_rw = '{r: 100.0};

    // Multi-driver struct nettypes and field access.
    assign n_iw  = '{i: 1e-3, active: 1'b1};
    assign n_iw  = '{i: 2e-3, active: 1'b1};
    assign n_th  = '{vth: 1.8, rth: 50.0, active: 1'b1};
    assign n_th  = '{vth: 0.0, rth: 50.0, active: 1'b1};
    assign n_v4  = '{v: 1.2, active: 1'b1};
    assign n_v4  = '{v: 1.2, active: 1'b0};
    assign n_va  = '{v: 1.0, active: 1'b1};
    assign n_vmx = '{v: 1.0, active: 1'b1};
    assign n_vmn = '{v: 1.0, active: 1'b1};
    assign n_vo  = '{v: 1.0, active: 1'b1};
    assign n_vs  = '{v: 1.0, active: 1'b1};
    assign n_vs  = '{v: 2.0, active: 1'b1};

    real obs;
    always @(*) begin
        obs = n_rw.r + n_iw.i + n_th.vth + n_th.rth + n_vs.v + (n_th.active ? 1.0 : 0.0);
    end
endmodule
)";

    CHECK(synopsysSvErrors(pkgUsage, true).empty());

    // r_wire has NO resolution function -> multiple drivers must fail with MultipleUDNTDrivers.
    CHECK(synopsysSvErrors(R"(
import snps_msv_nettype_pkg::*;
module top;
    r_wire rw;
    assign rw = '{r: 1.0};
    assign rw = '{r: 2.0};
endmodule
)",
                           true) == std::vector{diag::MultipleUDNTDrivers});

    // User-defined package snps_msv_nettype_pkg overrides the built-in without DuplicateDefinition.
    CHECK(synopsysSvErrors(R"(
package snps_msv_nettype_pkg;
    localparam int custom_marker = 42;
endpackage
module top;
    localparam int v = snps_msv_nettype_pkg::custom_marker;
endmodule
)")
              .empty());
}

TEST_CASE("VAMS Synopsys wreal* variants need the package import in Verilog-AMS too") {
    // VCS UG Ch. 33: "It is mandatory to import the snps_msv_nettype_pkg package".
    // Verilog-AMS has no import, so its code uses plain wreal, which -wreal resolves.
    constexpr std::string_view svSrc = R"(
import snps_msv_nettype_pkg::*;
module child(input wreal4state a, output wrealavg b, inout wrealsum c);
    assign b = a + c;
endmodule

module non_ansi(x, y);
    input wrealmax x;
    output wrealmin y;
    assign y = x;
endmodule

module top;
    wreal1driver w1;
    wreal4state w4;
    wrealavg wavg;
    wrealmax wmax;
    wrealmin wmin;
    wrealsum wsum;
    wreal4state #1 delayed_w;
    wreal4state vec [3:0];

    assign delayed_w = 1.0;
    assign w1 = 1.0;
    assign w1 = `wrealZState;
    assign w4 = 1.2;
    assign w4 = 1.8;
    assign wsum = 0.5;
    assign wsum = 0.7;
    assign wmax = 2.0;

    child u1(.a(w4), .b(wavg), .c(wsum));
    non_ansi u2(.x(wmax), .y(wmin));
endmodule
)";

    CHECK(synopsysSvErrors(svSrc, true).empty());

    // Verilog-AMS code can't name them.
    CHECK(!synopsysVamsErrors(
               fmt::format("{}\n{}", vamsDisciplines, "module top; wreal4state x; endmodule"))
               .empty());

    // Giving a wreal4state net a continuous discipline must still be rejected.
    CHECK(synopsysMixedErrors(
              "import snps_msv_nettype_pkg::*; module top; wreal4state x; endmodule",
              fmt::format("{}\nmodule oomr; electrical top.x; endmodule", vamsDisciplines)) ==
          std::vector{diag::WrealContinuousDiscipline});

    // In SV (not VAMS), bare wreal4state without `import snps_msv_nettype_pkg::*;` is still
    // rejected.
    CHECK(!synopsysSvErrors("module top; wreal4state x; endmodule").empty());

    // In Default mode (not synopsys-ams), bare wreal4state in VAMS is rejected.
    CHECK(
        !errorCodes(fmt::format("{}\n{}", vamsDisciplines, "module top; wreal4state x; endmodule"))
             .empty());

    // Default-mode isolation: user-defined snps_msv_nettype_pkg + electrical in Default mode
    // must NOT trigger Synopsys-specific WrealContinuousDiscipline.
    {
        Compilation defComp;
        defComp.addSyntaxTree(SyntaxTree::fromText(R"(
package snps_msv_nettype_pkg;
    nettype real wreal4state;
endpackage
import snps_msv_nettype_pkg::*;
module top;
    wreal4state x;
endmodule
)"));
        defComp.addSyntaxTree(parseVams(
            fmt::format("{}\nmodule oomr; electrical top.x; endmodule", vamsDisciplines)));
        for (auto code : runErrors(defComp))
            CHECK(code != diag::WrealContinuousDiscipline);
    }

    // A user-provided snps_msv_nettype_pkg replaces the built-in one.
    {
        auto bag = synopsysBag();
        Compilation comp(bag);
        comp.addSyntaxTree(parseSvWithBag(R"(
package snps_msv_nettype_pkg;
    function automatic real custom_rf(input real d[]); return 0.0; endfunction
    nettype real wreal4state with custom_rf;
endpackage
import snps_msv_nettype_pkg::*;
module sv_drv(output wreal4state o);
    assign o = 1.5;
endmodule
)",
                                          bag));
        comp.addSyntaxTree(parseSvWithBag(R"(
import snps_msv_nettype_pkg::*;
module top;
    wreal4state net_a;
    sv_drv u(.o(net_a));
endmodule
)",
                                          bag));
        CHECK(runErrors(comp, true).empty());
        auto& top = comp.getRoot().topInstances.front()->body;
        auto& netA = top.find<NetSymbol>("net_a");
        auto& drvO = top.find<InstanceSymbol>("u").body.find<NetSymbol>("o");
        CHECK(&netA.netType == &drvO.netType);

        // The built-in package is gone, not just hidden behind the user's.
        auto pkg = comp.getPackage("snps_msv_nettype_pkg");
        REQUIRE(pkg);
        CHECK(pkg != comp.getSynopsysMsvPackage());
        CHECK(comp.getPackage("snps_msv_nettype_pkg", top) == pkg);
    }

    // String variable passed to $snps_get_volt is treated as read by unused-variable analysis.
    {
        auto bag = synopsysBag();
        Compilation comp(bag);
        comp.addSyntaxTree(parseSvWithBag(R"(
module top;
    string probe_path = "top.u1.n1";
    real v;
    initial begin
        v = $snps_get_volt(probe_path);
        $display("%f", v);
    end
endmodule
)",
                                          bag));
        CHECK(runErrors(comp).empty());
        comp.freeze();
        analysis::AnalysisOptions opts;
        opts.flags = analysis::AnalysisFlags::CheckUnused;
        analysis::AnalysisManager analysis(opts);
        analysis.analyze(comp);
        for (auto& d : analysis.getDiagnostics())
            CHECK(d.code != diag::UnusedVariable);
    }
}

TEST_CASE("VAMS Synopsys VCS predefined converter port connections") {
    // 1. logic <-> predefined converter nettypes (VCS UG Ch. 33 Table).
    constexpr std::string_view logicConverters = R"(
import snps_msv_nettype_pkg::*;

module m_wreal_in(
    input  wreal1driver i1,
    input  wreal4state  i4,
    input  wrealavg     ia,
    input  wrealmax     imx,
    input  wrealmin     imn,
    input  wrealsum     isum,
    input  voltage_r    ivr,
    input  current_r    icr,
    input  th_wire      ith,
    input  v_wire_4state iv4,
    input  v_wire_avg   iva,
    input  v_wire_max   ivmx,
    input  v_wire_min   ivmn,
    input  v_wire_one   ivo,
    input  v_wire_sum   ivs,
    output wreal4state  o4,
    output th_wire      oth,
    output v_wire_sum   ovs,
    inout  wreal4state  io4,
    input  wreal4state  arr [3:0]
);
    assign o4 = i4;
    assign oth = ith;
    assign ovs = ivs;
endmodule

module m_logic_in(input wire d_in, output wire d_out);
    assign d_out = d_in;
endmodule

module top;
    wire l0, l1, l2, l3, l4, l5, l6, l7, l8, l9, l10, l11, l12, l13, l14;
    wire lo1, lo2, lo3, lio;
    wire [3:0] lvec;
    wreal4state w4_src, w4_dst;
    wrealsum wsum_mid;

    assign l0 = 1'b1;
    assign w4_src = 1.8;
    assign w4_src = 0.0;

    m_wreal_in u1(
        .i1(l0), .i4(l1), .ia(l2), .imx(l3), .imn(l4), .isum(l5),
        .ivr(l6), .icr(l7), .ith(l8),
        .iv4(l9), .iva(l10), .ivmx(l11), .ivmn(l12), .ivo(l13), .ivs(l14),
        .o4(lo1), .oth(lo2), .ovs(lo3), .io4(lio), .arr(lvec)
    );

    // wreal4state -> logic input, logic output -> wreal4state
    m_logic_in u2(.d_in(w4_src), .d_out(w4_dst));

    // Each variant port on a net of its own variant: no converter joins two
    // different variants (VCS UG Ch. 33, Predefined Converter Modules).
    wreal1driver w1_net;
    wrealavg wavg_net;
    wrealmax wmax_net;
    wrealmin wmin_net;
    wreal4state w4_out;
    m_wreal_in u3(
        .i1(w1_net), .i4(w4_src), .ia(wavg_net), .imx(wmax_net), .imn(wmin_net), .isum(wsum_mid),
        .ivr(l6), .icr(l7), .ith(l8),
        .iv4(l9), .iva(l10), .ivmx(l11), .ivmn(l12), .ivo(l13), .ivs(l14),
        .o4(w4_out), .oth(lo2), .ovs(lo3), .io4(w4_dst), .arr(lvec)
    );
endmodule
)";

    CHECK(synopsysSvErrors(logicConverters, true).empty());

    // 2. LRM wreal <-> VCS wreal* variants (including output wreal4state -> wire -> input wreal).
    constexpr std::string_view vamsPart = R"(
module vams_wreal(input wreal a, output wreal b);
    assign b = a;
endmodule
)";
    constexpr std::string_view wrealInterop = R"(
import snps_msv_nettype_pkg::*;
module vams_w4_src(output wreal4state o);
    assign o = 1.25;
endmodule

module top;
    wreal4state s4;
    wrealsum ssum;
    wire bridge;
    wire bridge2;
    wire plain, plain2;

    assign s4 = 1.0;
    assign s4 = 2.0;

    vams_wreal u1(.a(s4), .b(ssum));
    vams_wreal u2(.a(bridge), .b(plain));
    assign bridge = 3.0;

    // output wreal4state driving a wire collapsed to LRM wreal must NOT trigger WrealDigitalDriver.
    vams_w4_src u3(.o(bridge2));
    vams_wreal u4(.a(bridge2), .b(plain2));
endmodule
)";

    CHECK(synopsysMixedErrors(wrealInterop, vamsPart, true).empty());

    // Concatenated logic wires to a wreal* array port pass both elaboration and DriverTracker.
    CHECK(synopsysSvErrors(R"(
import snps_msv_nettype_pkg::*;
module child(input wreal4state arr [1:0]); endmodule
module top;
    wire l0, l1;
    assign l0 = 1'b0;
    assign l1 = 1'b1;
    child u(.arr({l0, l1}));
endmodule
)",
                           true)
              .empty());

    // 3. Counterexamples: invalid conversions MUST still fail under --compat synopsys-ams.
    // 3a. Multi-bit logic bus to scalar wreal4state (shape mismatch).
    CHECK(!synopsysSvErrors(R"(
import snps_msv_nettype_pkg::*;
module child(input wreal4state a); endmodule
module top;
    wire [7:0] bus;
    child u(.a(bus));
endmodule
)",
                            true)
               .empty());

    // 3b. r_wire and i_wire have NO predefined logic converter in VCS UG Table.
    CHECK(!synopsysSvErrors(R"(
import snps_msv_nettype_pkg::*;
module child(input r_wire a); endmodule
module top;
    wire w;
    child u(.a(w));
endmodule
)",
                            true)
               .empty());

    CHECK(!synopsysSvErrors(R"(
import snps_msv_nettype_pkg::*;
module child(input i_wire a); endmodule
module top;
    wire w;
    child u(.a(w));
endmodule
)",
                            true)
               .empty());

    // 3c. Arbitrary user UDN has NO predefined logic converter.
    CHECK(!synopsysSvErrors(R"(
package my_pkg;
    nettype real my_nt;
endpackage
import my_pkg::*;
module child(input my_nt a); endmodule
module top;
    wire w;
    child u(.a(w));
endmodule
)",
                            true)
               .empty());

    // 3d. wreal4state <-> th_wire has NO predefined converter.
    CHECK(!synopsysSvErrors(R"(
import snps_msv_nettype_pkg::*;
module child(input th_wire a); endmodule
module top;
    wreal4state w;
    child u(.a(w));
endmodule
)",
                            true)
               .empty());

    // 3e. Default mode MUST still reject logic <-> wreal4state even with a user-defined package.
    {
        Compilation defComp;
        defComp.addSyntaxTree(SyntaxTree::fromText(R"(
package snps_msv_nettype_pkg;
    function automatic real wreal_rf_4state(input real d[]); return 0.0; endfunction
    nettype real wreal4state with wreal_rf_4state;
endpackage
import snps_msv_nettype_pkg::*;
module child(input wreal4state a); endmodule
module top;
    wire w;
    child u(.a(w));
endmodule
)"));
        CHECK(runErrors(defComp, true) == std::vector{diag::MismatchedUserDefPortConn});
    }
}

TEST_CASE("VAMS Synopsys paths to SPICE nodes") {
    // A path that the Verilog view lacks may name a node of a SPICE view: below
    // snps_sptop or an unknown module silently, otherwise with a warning; a path
    // into a net is an error.
    auto bag = synopsysBag();
    CompilationOptions co = bag.getOrDefault<CompilationOptions>();
    co.flags |= CompilationFlags::IgnoreUnknownModules;
    bag.set(co);

    auto codes = [&](std::string_view call) {
        Compilation compilation(bag);
        compilation.addSyntaxTree(parseSvWithBag(fmt::format(R"(
module leaf; wire n1; endmodule
module top; leaf i1(); spice_cell sp(); real v; wire w; initial v = {}; endmodule
)",
                                                             call),
                                                 bag));
        std::vector<DiagCode> result;
        for (auto& diag : compilation.getAllDiagnostics())
            result.push_back(diag.code);
        return result;
    };

    CHECK(codes("$snps_get_volt(top.i1.n1)").empty());
    CHECK(codes("$snps_get_volt(top.sp.inner.n2)").empty());
    CHECK(codes("$snps_get_volt(top.i1.nX)") == std::vector{diag::SnpsUnresolvedNode});
    CHECK(codes("$snps_get_port_current(top.i1.bus[0])") == std::vector{diag::SnpsUnresolvedNode});
    CHECK(codes("$snps_get_volt(nosuch.a.b)") == std::vector{diag::SnpsUnresolvedNode});
    CHECK(codes("$snps_get_volt(snps_sptop.x1.in)").empty());
    CHECK(!codes("$snps_get_volt(top.w.x)").empty());
}

TEST_CASE("VAMS Synopsys --wreal resolves every wreal net") {
    // VCS's -wreal option gives plain wreal the resolution function of a wreal
    // nettype (VCS UG Ch. 33, Table 75), so it may have several drivers.
    auto source = R"(
module sub(output wreal o); assign o = 1.0; endmodule
module top; wreal w; assign w = 1.0; assign w = 2.0; sub s(w); endmodule
)";
    auto errors = [&](std::string_view resolution) {
        auto bag = synopsysBag();
        CompilationOptions co = bag.getOrDefault<CompilationOptions>();
        co.wrealResolution = std::string(resolution);
        bag.set(co);
        Compilation compilation(bag);
        compilation.addSyntaxTree(parseVamsWithBag(source, bag));
        return runErrors(compilation, true);
    };

    auto single = errors("");
    CHECK(!single.empty());
    CHECK(std::ranges::all_of(single, [](auto code) { return code == diag::MultipleUDNTDrivers; }));
    for (auto resolution : {"res_def", "4state", "res_avg", "res_max", "res_min", "res_sum"}) {
        INFO(resolution);
        CHECK(errors(resolution).empty());
    }
}

TEST_CASE("VAMS Synopsys simulator bridges for mixed ports") {
    // In the Verilog-AMS flow VCS bridges a mixed port itself with its default
    // connect rules when the design has none, and a nettype or real signal with
    // an interface element (-realport is the default there); with rules of the
    // design, the LRM applies.
    constexpr std::string_view vams = R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
discipline electrical; potential Voltage; domain continuous; enddiscipline
discipline logic; domain discrete; enddiscipline
module res(p); input p; electrical p; analog V(p) <+ 0; endmodule
module dig(in); input in; logic in; endmodule
module ana(out); output out; electrical out; analog V(out) <+ 1; endmodule
module mixed; wire n; dig d(n); ana a(n); endmodule
)";
    constexpr std::string_view sv = R"(
import snps_msv_nettype_pkg::*;
module tb; voltage_r vn; real rv; assign vn = 1.0; res r1(.p(vn)); res r2(.p(rv)); endmodule
)";

    auto compile = [&](bool synopsys, std::string_view rules) {
        auto bag = synopsys ? synopsysBag() : Bag();
        auto compilation = std::make_unique<Compilation>(bag);
        compilation->addSyntaxTree(parseVamsWithBag(fmt::format("{}\n{}", vams, rules), bag));
        if (synopsys)
            compilation->addSyntaxTree(parseSvWithBag(sv, bag));
        return compilation;
    };
    auto codes = [](Compilation& compilation) {
        std::vector<DiagCode> result;
        for (auto& diag : compilation.getAllDiagnostics())
            result.push_back(diag.code);
        return result;
    };

    // Without connect rules, the LRM needs one for the logic port [3.11].
    auto lrm = compile(false, "");
    CHECK(codes(*lrm) == std::vector{diag::NoConnectModule});

    // VCS bridges all three ports itself.
    auto vcs = compile(true, "");
    CHECK(codes(*vcs).empty());
    auto insertions = vcs->getVamsState().getResolution(*vcs).getInsertions();
    std::vector<std::string> paths;
    for (auto& insertion : insertions)
        paths.push_back(insertion.instancePath + "." + std::string(insertion.port->name));
    std::ranges::sort(paths);
    CHECK(paths == std::vector<std::string>{"mixed.d.in", "tb.r1.p", "tb.r2.p"});
    for (auto& insertion : insertions) {
        CHECK(insertion.simulatorDefault);
        CHECK(!insertion.rule);
    }

    // With connect rules of the design, they govern logic ports, but nettype and
    // real signals still get VCS's interface elements.
    auto ruled = compile(true, "connectmodule l2e(d, a); input d; output a; logic d; electrical a; "
                               "endmodule\nconnectrules r; connect l2e; endconnectrules");
    CHECK(codes(*ruled) == std::vector{diag::NoConnectModule});
}

TEST_CASE("VAMS Synopsys connect module power attributes") {
    // (* snps_cm_power = "...", snps_cm_ground = "..." *) on a connect module
    // instance or net tells VCS its supplies (PrimeSim AMS UG Ch. 7); attributes
    // need no new syntax, and the AST keeps them.
    auto bag = synopsysBag();
    Compilation compilation(bag);
    compilation.addSyntaxTree(parseVamsWithBag(R"(
module top;
    (* snps_cm_power = "top.vdd", snps_cm_ground = "top.vss" *) wire n;
endmodule
)",
                                               bag));
    CHECK(runErrors(compilation).empty());
    auto& n = compilation.getRoot().lookupName<NetSymbol>("top.n");
    auto attributes = compilation.getAttributes(n);
    REQUIRE(attributes.size() == 2);
    CHECK(attributes[0]->name == "snps_cm_power");
    CHECK(attributes[1]->name == "snps_cm_ground");
}

TEST_CASE("VAMS Synopsys mode corner cases") {
    constexpr std::string_view disciplines = R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
nature Current; units = "A"; access = I; abstol = 1p; endnature
discipline electrical; potential Voltage; flow Current; enddiscipline
)";
    auto vams = [&](std::string_view text) { return fmt::format("{}\n{}", disciplines, text); };

    // The package's resolution functions are the simulator's; they have no
    // constant value rather than crashing the evaluator.
    CHECK(synopsysSvErrors("module top; localparam real x = "
                           "snps_msv_nettype_pkg::rf_sum_of_drivers('{1.0}); endmodule") ==
          std::vector{diag::SnpsResolverNotConstant});

    // Struct nettypes meet electrical ports, and an electrical parent meets
    // a nettype child, through VCS's n2e and e2n interface elements.
    CHECK(synopsysMixedErrors(
              "import snps_msv_nettype_pkg::*; module top; v_wire_sum vs; th_wire tw; "
              "ain a1(vs); ain a2(tw); endmodule",
              vams("module ain(in); input in; electrical in; analog V(in) <+ 0; endmodule"), true)
              .empty());
    CHECK(synopsysMixedErrors(
              "import snps_msv_nettype_pkg::*; module svchild(input voltage_r p); endmodule",
              vams("module top; electrical e; svchild c(e); endmodule"), true)
              .empty());

    // VCS takes wreal in SystemVerilog; the LRM mode doesn't.
    constexpr std::string_view svWreal = "module mid; wreal wr[1:2]; real r; "
                                         "assign wr[1] = r; endmodule";
    CHECK(synopsysSvErrors(svWreal).empty());
    {
        Compilation lrm;
        lrm.addSyntaxTree(SyntaxTree::fromText(svWreal));
        CHECK(!runErrors(lrm).empty());
    }

    // VCS reads a Verilog-A real hierarchically; writing it is still an error.
    constexpr std::string_view res = R"(
module res(p, n); inout p, n; electrical p, n; real areal;
    analog begin areal = V(p, n); I(p, n) <+ V(p, n) / 1k; end
endmodule
)";
    CHECK(synopsysMixedErrors("module top; real d; wire p, n; res r1(p, n); "
                              "always @(snps_absdelta(r1.areal, d)) $display(); endmodule",
                              vams(res))
              .empty());
    auto writeErrors = synopsysMixedErrors("module top; wire p, n; res r1(p, n); "
                                           "initial r1.areal = 1.0; endmodule",
                                           vams(res));
    CHECK(std::ranges::find(writeErrors, diag::VamsHierarchicalAnalogVariable) !=
          writeErrors.end());

    // VCS selects the connect module whose port is wreal for a wreal signal.
    CHECK(synopsysVamsErrors(vams(R"(
discipline dlogic; domain discrete; enddiscipline
module bot(output wreal p1); dlogic p1; asrc a(p1); endmodule
module asrc(e1); output e1; electrical e1; endmodule
connectmodule a2d_wreal(ain, dout); input ain; electrical ain;
    output dout; wreal dout; dlogic dout; endmodule
connectmodule a2d_logic(ain, dout); input ain; electrical ain;
    output dout; dlogic dout; endmodule
connectrules r; connect a2d_logic input electrical, output dlogic;
    connect a2d_wreal input electrical, output dlogic; endconnectrules
)"))
              .empty());

    // $snps_get_areal and $snps_get_aint read variables of Verilog-A modules.
    CHECK(synopsysSvErrors("module dig; real x; endmodule\n"
                           "module top; real r; dig d(); initial r = $snps_get_areal(d.x); "
                           "endmodule") == std::vector{diag::SnpsNotAnalogVariable});

    // No converter joins two different wreal variants.
    CHECK(!synopsysSvErrors("import snps_msv_nettype_pkg::*; module child(input wrealavg p); "
                            "endmodule\nmodule top; wrealsum n; child c(n); endmodule",
                            true)
               .empty());

    // D2: the snps_* event functions are digital ones.
    CHECK(synopsysSvErrors("module top; real r; int i; initial i = snps_above(r); endmodule") ==
          std::vector{diag::SnpsEventOutsideControl});

    // D1: a wreal with several drivers points at --wreal under Synopsys compatibility.
    {
        auto bag = synopsysBag();
        Compilation compilation(bag);
        compilation.addSyntaxTree(parseVamsWithBag(
            "module top; wreal w; real a, b; assign w = a; assign w = b; endmodule", bag));
        compilation.getAllDiagnostics();
        compilation.freeze();
        analysis::AnalysisManager analysis;
        analysis.analyze(compilation);
        bool noted = false;
        for (auto& diag : analysis.getDiagnostics()) {
            for (auto& note : diag.notes)
                noted |= note.code == diag::NoteWrealResolution;
        }
        CHECK(noted);
    }
}
