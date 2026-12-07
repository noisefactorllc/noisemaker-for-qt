#include "compiler/diagnostics.h"
#include "compiler/discrete_int.h"
#include "compiler/dsl_compiler.h"
#include "compiler/effect_registry.h"
#include "compiler/effect_validator.h"
#include "compiler/expander.h"
#include "compiler/lexer.h"
#include "compiler/noisemaker_hash.h"
#include "compiler/parser.h"
#include "compiler/validator.h"
#include "runtime/backend.h"
#include "runtime/device_limits.h"
#include "runtime/parameters.h"
#include "runtime/pingpong.h"
#include "runtime/shader_assembly.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QString>

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++g_failures;
    }
}

bool hasDiagCode(const QJsonObject& validated, const QString& code) {
    const QJsonArray diags = validated.value(QStringLiteral("diagnostics")).toArray();
    for (const QJsonValue& dv : diags) {
        if (dv.toObject().value(QStringLiteral("code")).toString() == code) return true;
    }
    return false;
}

QJsonObject compileValidate(const QString& source, nm::EffectRegistry& reg) {
    const QJsonArray tokens = nm::lex(source);
    const QJsonObject ast = nm::parseKeepingPrivateKeys(tokens);
    return nm::validate(ast, reg);
}

void testSharedHashAndIncludes() {
    // Bit-exact hash vectors from hash-bitexact.json (PCG-RXS-M-XS 32-bit + PCG3D)
    check(nm::hash::hashU32(0u) == 129708002u, "hashU32(0) matches exact vector");
    check(nm::hash::hashU32(1u) == 2831084092u, "hashU32(1) matches exact vector");
    check(nm::hash::hashU32(42u) == 1223963391u, "hashU32(42) matches exact vector");
    check(nm::hash::hashU32(0xffffffffu) == 3861530882u, "hashU32(UINT32_MAX) matches exact vector");
    check(nm::hash::hashUvec2(1u, 2u) == 2112726488u, "hashUvec2(1, 2) matches exact vector");
    check(nm::hash::hashUvec3(1u, 2u, 3u) == 1493219802u, "hashUvec3(1, 2, 3) matches exact vector");
    check(nm::hash::hashUvec4(1u, 2u, 3u, 4u) == 4257183816u, "hashUvec4(1, 2, 3, 4) matches exact vector");
    const auto p3 = nm::hash::pcg3d(1u, 2u, 3u);
    check(p3[0] == 4204755366u && p3[1] == 1223881804u && p3[2] == 1500469937u, "pcg3d(1, 2, 3) matches exact vector");
    check(nm::hash::hashToUnorm(0u) == 0.0f, "hashToUnorm(0) == 0");
    check(nm::hash::hashToUnorm(0xffffffffu) == static_cast<float>(0x00ffffffu) * (1.0f / 16777216.0f),
          "hashToUnorm(UINT32_MAX) uses top 24 bits");
    check(nm::hash::seedU32(-1) == 0xffffffffu, "seedU32(-1) wraps to UINT32_MAX");
    check(nm::hash::latticeI32(-0.25f) == -1 && nm::hash::latticeI32(2.9f) == 2, "latticeI32 floors");
    check(nm::hash::cellHash2(-123, 456, 42u) == 944083597u, "cellHash2 matches exact vector");
    check(nm::hash::cellHash3(-1, -2, -3, 7u) == 2712296320u, "cellHash3 matches exact vector");

    // Fail-closed comment-aware #include expansion + deduplication
    const QString src = QStringLiteral(
        "#version 300 es\n"
        "// #include \"shared/nonexistent.glsl\"\n"
        "/* #include \"../escape.glsl\" */\n"
        "#include \"shared/hash.glsl\"\n"
        "#include \"shared/hash.glsl\"\n"
        "void main() { uint h = nm_hash_u32(1u); }\n");
    const QString expanded = nm::expandShaderIncludes(src);
    check(expanded.count(QStringLiteral("uint nm_hash_u32(")) == 1,
          "expandShaderIncludes expands shared/hash.glsl once and deduplicates");
    check(expanded.contains(QStringLiteral("// #include \"shared/nonexistent.glsl\"")),
          "commented #include is ignored");

    const QByteArray assembled = nm::assembleShader(src, QJsonObject(), false);
    check(assembled.startsWith("#version 330 core\n"), "assembleShader emits desktop 330 core header");
    check(assembled.contains("uint nm_hash_u32("), "assembleShader expands shared/hash.glsl");

    const QStringList badIncludes = {
        QStringLiteral("#include <shared/hash.glsl>\n"),
        QStringLiteral("#include \"shared/../hash.glsl\"\n"),
        QStringLiteral("#include \"other/hash.glsl\"\n"),
        QStringLiteral("#include \"shared/missing.glsl\"\n"),
        QStringLiteral("#include \"shared/hash.glsl\" trailing\n"),
    };
    for (const QString& bad : badIncludes) {
        bool threw = false;
        try {
            (void)nm::expandShaderIncludes(bad);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "invalid or missing #include throws fail-closed");
    }

    QMap<QString, QString> cyclic;
    cyclic.insert(QStringLiteral("shared/a.glsl"), QStringLiteral("#include \"shared/b.glsl\"\n"));
    cyclic.insert(QStringLiteral("shared/b.glsl"), QStringLiteral("#include \"shared/a.glsl\"\n"));
    bool cycleThrew = false;
    try {
        (void)nm::expandShaderIncludes(QStringLiteral("#include \"shared/a.glsl\"\n"), cyclic);
    } catch (const std::runtime_error&) {
        cycleThrew = true;
    }
    check(cycleThrew, "circular #include throws fail-closed");
}

void testShadersPragma(nm::EffectRegistry& reg) {
    for (const QString& ver : {QStringLiteral("1"), QStringLiteral("1.0"), QStringLiteral("1.0.353")}) {
        const QString src = QStringLiteral("search synth\nshaders %1\nnoise().write(o0)\nrender(o0)").arg(ver);
        const QJsonObject ast = nm::parse(nm::lex(src));
        check(ast.value(QStringLiteral("shaders")).toObject().value(QStringLiteral("value")).toString() == ver,
              "parser preserves exact shaders pragma precision");
        const QJsonObject val = compileValidate(src, reg);
        check(val.value(QStringLiteral("shaders")).toString() == ver,
              "validator propagates exact shaders pragma precision");
    }

    const QJsonObject plainAst = nm::parse(nm::lex(QStringLiteral("search synth\nnoise().write(o0)\nrender(o0)")));
    check(!plainAst.contains(QStringLiteral("shaders")), "omitted shaders pragma leaves AST without shaders key");

    const QStringList invalidPrograms = {
        QStringLiteral("shaders 1\nsearch synth\nnoise().write(o0)"),
        QStringLiteral("search synth\nshaders 1\nshaders 1\nnoise().write(o0)"),
        QStringLiteral("search synth\nnoise().write(o0)\nshaders 1"),
        QStringLiteral("search synth\nshaders 2\nnoise().write(o0)"),
        QStringLiteral("search synth\nshaders 1.0 .353\nnoise().write(o0)"),
        QStringLiteral("search synth\nshaders 1.00\nnoise().write(o0)"),
        QStringLiteral("search synth\nshaders 1.0.01\nnoise().write(o0)"),
        QStringLiteral("search synth\nshaders 1.0.353.1\nnoise().write(o0)"),
    };
    for (const QString& prog : invalidPrograms) {
        bool threwP014 = false;
        try {
            (void)nm::parse(nm::lex(prog));
        } catch (const nm::DslSyntaxError& e) {
            threwP014 = (e.diagnostic().value(QStringLiteral("code")).toString() == QStringLiteral("P014"));
        }
        check(threwP014, "invalid shaders pragma throws P014");
    }
}

void testDiscreteIntegerCoercion(nm::EffectRegistry& reg) {
    // JS Math.round binary64 edge cases
    check(nm::discrete::jsMathRound(0.49999999999999994) == 0.0, "jsMathRound(0.49999999999999994) == 0");
    const double negHalf = nm::discrete::jsMathRound(-0.5);
    check(negHalf == 0.0 && !std::signbit(negHalf), "jsMathRound(-0.5) == +0");
    check(nm::discrete::jsMathRound(0.5) == 1.0, "jsMathRound(0.5) == 1");
    check(nm::discrete::jsMathRound(-1.5) == -1.0, "jsMathRound(-1.5) == -1");

    // Round before range check
    const auto rbc = nm::discrete::coerce(-0.4, QJsonValue(0.0), QJsonValue(10.0));
    check(rbc.ok && rbc.value == 0.0 && !rbc.outOfRange, "round before clamp: -0.4 rounds to 0 inside [0, 10]");
    // 2^24 boundary refusal
    const auto atLimit = nm::discrete::coerce(16777216.0);
    check(!atLimit.ok && !atLimit.error.isEmpty(), "2^24 rejected");
    const auto belowLimit = nm::discrete::coerce(16777215.0);
    check(belowLimit.ok && belowLimit.value == 16777215.0, "2^24 - 1 accepted");
    const auto nanRes = nm::discrete::coerce(std::numeric_limits<double>::quiet_NaN());
    check(!nanRes.ok && !nanRes.error.isEmpty(), "NaN rejected");

    // Runtime uniform conversion uses binary64 JS Math.round
    const QJsonObject intSpec{{QStringLiteral("type"), QStringLiteral("int")}};
    const QJsonValue u1 = nm::convertParameterForUniform(0.49999999999999994, intSpec, nullptr);
    check(u1.isDouble() && u1.toDouble() == 0.0, "convertParameterForUniform(0.49999999999999994) == 0");
    const QJsonValue u2 = nm::convertParameterForUniform(-0.5, intSpec, nullptr);
    check(u2.isDouble() && u2.toDouble() == 0.0 && !std::signbit(u2.toDouble()),
          "convertParameterForUniform(-0.5) == +0");

    // Validator S016 refusal on non-finite and >= 2^24 for int parameters
    const QJsonObject bigInt = compileValidate(
        QStringLiteral("search synth\nnoise(seed: 16777216).write(o0)\nrender(o0)"), reg);
    check(hasDiagCode(bigInt, QStringLiteral("S016")), "validator emits S016 for seed: 16777216");
    const QJsonObject nanInt = compileValidate(
        QStringLiteral("search synth\nnoise(seed: 0 / 0).write(o0)\nrender(o0)"), reg);
    check(hasDiagCode(nanInt, QStringLiteral("S016")), "validator emits S016 for seed: 0 / 0");
    const QJsonObject fracInt = compileValidate(
        QStringLiteral("search synth\nnoise(octaves: 1.5).write(o0)\nrender(o0)"), reg);
    check(!hasDiagCode(fracInt, QStringLiteral("S016")), "validator rounds fractional octaves: 1.5 without S016");
    const double octaves = fracInt.value(QStringLiteral("plans")).toArray().at(0).toObject()
                               .value(QStringLiteral("chain")).toArray().at(0).toObject()
                               .value(QStringLiteral("args")).toObject()
                               .value(QStringLiteral("octaves")).toDouble();
    check(octaves == 2.0, "validator rounds octaves: 1.5 -> 2");
}

void testElementIdAndCooperatingGroups(nm::EffectRegistry& reg) {
    // Duplicate _id emits S010 and marks second element idDuplicate
    const QJsonObject dupVal = compileValidate(
        QStringLiteral("search synth, filter\n"
                       "noise(_id: \"a\").write(o0)\n"
                       "noise(_id: \"a\").write(o1)\n"
                       "render(o0)"),
        reg);
    check(hasDiagCode(dupVal, QStringLiteral("S010")), "duplicate _id emits S010");
    const QJsonObject secondStep = dupVal.value(QStringLiteral("plans")).toArray().at(1).toObject()
                                       .value(QStringLiteral("chain")).toArray().at(0).toObject();
    check(secondStep.value(QStringLiteral("idDuplicate")).toBool(false), "second duplicate _id step has idDuplicate:true");

    // Invalid _id emits S001
    const QJsonObject badIdVal = compileValidate(
        QStringLiteral("search synth\nnoise(_id: \"1bad\").write(o0)\nrender(o0)"), reg);
    check(hasDiagCode(badIdVal, QStringLiteral("S001")), "invalid _id emits S001");

    // Custom registry with two distinct effects owning `global_ca_state` WITHOUT cooperatingGroups
    nm::EffectRegistry isoReg;
    const QByteArray effA = R"({
        "format": "noisemaker-portable-effect",
        "version": 2,
        "name": "Ca2dTest",
        "namespace": "synth",
        "func": "ca2dTest",
        "globals": { "stateSize": { "type": "int", "default": 64, "min": 16, "max": 256, "uniform": "stateSize" } },
        "textures": { "global_ca_state": { "width": { "param": "stateSize" }, "height": { "param": "stateSize" }, "format": "rgba16f" } },
        "passes": {
            "step": { "program": "step", "inputs": { "stateTex": "global_ca_state" }, "outputs": { "fragColor": "global_ca_state" } },
            "render": { "program": "render", "inputs": { "stateTex": "global_ca_state" }, "outputs": { "fragColor": "outputTex" } }
        }
    })";
    const QByteArray effB = R"({
        "format": "noisemaker-portable-effect",
        "version": 2,
        "name": "Ca3dTest",
        "namespace": "filter",
        "func": "ca3dTest",
        "globals": {},
        "textures": { "global_ca_state": { "width": "screen", "height": "screen", "format": "rgba16f" } },
        "passes": [
            { "name": "step", "program": "step", "inputs": { "inputTex": "inputTex", "stateTex": "global_ca_state" }, "outputs": { "fragColor": "global_ca_state" } },
            { "name": "out", "program": "out", "inputs": { "stateTex": "global_ca_state" }, "outputs": { "fragColor": "outputTex" } }
        ]
    })";
    isoReg.registerEffectJson(effA);
    isoReg.registerEffectJson(effB);

    const QJsonObject isoVal = compileValidate(
        QStringLiteral("search synth, filter\nca2dTest().ca3dTest().write(o0)\nrender(o0)"), isoReg);
    const nm::ExpandResult isoExp = nm::expand(isoVal, isoReg);
    check(isoExp.errors.isEmpty(), "isolated private global expansion succeeds");
    check(isoExp.textureSpecs.contains(QStringLiteral("global_ca_state_chain_0")),
          "first private global owner keeps chain scope");
    check(isoExp.textureSpecs.contains(QStringLiteral("global_ca_state_chain_0_node_1")),
          "second distinct effect with same global_ name gets isolated state without cooperatingGroups");

    // With _id:, state texture and sizing param carry id_<identity>@<op>
    const QJsonObject idVal = compileValidate(
        QStringLiteral("search synth, filter\nca2dTest(_id: \"simA\", stateSize: 64).ca3dTest(_id: \"simB\").write(o0)\nrender(o0)"),
        isoReg);
    const nm::ExpandResult idExp = nm::expand(idVal, isoReg);
    check(idExp.textureSpecs.contains(QStringLiteral("global_ca_state_id_simA@synth.ca2dTest")),
          "_id keys state texture by id_<identity>@<op>");
    check(idExp.textureSpecs.contains(QStringLiteral("global_ca_state_id_simB@filter.ca3dTest")),
          "second _id keys state texture by its own id_<identity>@<op>");
    check(nm::detail::isVolumeSizeUniform(QStringLiteral("volumeSize_id_v@synth3d.noise3d")),
          "isVolumeSizeUniform recognizes volumeSize_id_*");

    // Reordering chain preserves _id texture key
    const QJsonObject reorderedVal = compileValidate(
        QStringLiteral("search synth, filter\nca2dTest().ca2dTest(_id: \"simA\", stateSize: 64).write(o0)\nrender(o0)"),
        isoReg);
    const nm::ExpandResult reorderedExp = nm::expand(reorderedVal, isoReg);
    check(reorderedExp.textureSpecs.contains(QStringLiteral("global_ca_state_id_simA@synth.ca2dTest")),
          "_id state key survives chain reorder");

    // Explicit cooperatingGroups DOES share across distinct effects (keyed by owner _id)
    nm::EffectRegistry coopReg;
    const QByteArray coopOwner = R"({
        "name": "CoopOwner",
        "namespace": "synth",
        "func": "coopOwner",
        "cooperatingGroups": [{ "group": "simField", "role": "owner", "resources": { "global_field": "read-write" } }],
        "globals": {},
        "textures": { "global_field": { "width": "screen", "height": "screen", "format": "rgba16f" } },
        "passes": [{ "name": "emit", "program": "emit", "inputs": {}, "outputs": { "fragColor": "global_field" } },
                   { "name": "out", "program": "out", "inputs": { "f": "global_field" }, "outputs": { "fragColor": "outputTex" } }]
    })";
    const QByteArray coopReader = R"({
        "name": "CoopReader",
        "namespace": "filter",
        "func": "coopReader",
        "cooperatingGroups": [{ "group": "simField", "role": "reader", "resources": { "global_field": "read" } }],
        "globals": {},
        "passes": [{ "name": "read", "program": "read", "inputs": { "inputTex": "inputTex", "f": "global_field" }, "outputs": { "fragColor": "outputTex" } }]
    })";
    coopReg.registerEffectJson(coopOwner);
    coopReg.registerEffectJson(coopReader);

    const QJsonObject coopVal = compileValidate(
        QStringLiteral("search synth, filter\ncoopOwner(_id: \"owner1\").coopReader().write(o0)\nrender(o0)"),
        coopReg);
    const nm::ExpandResult coopExp = nm::expand(coopVal, coopReg);
    QString readerFieldTex;
    for (const nm::ExpandedPass& p : coopExp.passes) {
        if (p.effectKey == QStringLiteral("filter.coopReader")) {
            for (const auto& kv : p.inputs) {
                if (kv.first == QStringLiteral("f")) readerFieldTex = kv.second;
            }
        }
    }
    check(readerFieldTex == QStringLiteral("global_field_id_owner1@synth.coopOwner"),
          "cooperatingGroups shares global texture under owner's _id state key");
}

void testInlineStartersAndParticleForwarding() {
    nm::EffectRegistry reg;
    const QByteArray genSrc = R"({
        "name": "Gen",
        "namespace": "synth",
        "func": "gen",
        "globals": {},
        "passes": [{ "name": "main", "program": "main", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
    })";
    const QByteArray mixStarter = R"({
        "name": "TwoSurfaceStarter",
        "namespace": "mixer",
        "func": "twoSurface",
        "globals": {
            "texA": { "type": "surface", "default": "none" },
            "texB": { "type": "surface", "default": "none" }
        },
        "passes": [{ "name": "main", "program": "main", "inputs": { "a": "texA", "b": "texB" }, "outputs": { "fragColor": "outputTex" } }]
    })";
    const QByteArray emitter = R"({
        "name": "PointsEmit",
        "namespace": "render",
        "func": "pointsEmit",
        "globals": {
            "heightTex": { "type": "surface", "default": "none", "colorModeUniform": "fieldActive" },
            "diffuseTex": { "type": "surface", "default": "none", "colorModeUniform": "diffuseActive" }
        },
        "textures": {
            "global_xyz": { "width": 16, "height": 16, "format": "rgba32f" },
            "global_vel": { "width": 16, "height": 16, "format": "rgba32f" },
            "global_rgba": { "width": 16, "height": 16, "format": "rgba16f" }
        },
        "outputXyz": "global_xyz",
        "outputVel": "global_vel",
        "outputRgba": "global_rgba",
        "passes": [{ "name": "emit", "program": "emit", "inputs": { "heightTex": "heightTex", "diffuseTex": "diffuseTex" }, "outputs": { "fragColor": "global_xyz" } }]
    })";
    const QByteArray behavior = R"({
        "name": "PointsBehave",
        "namespace": "points",
        "func": "behave",
        "globals": {
            "heightTex": { "type": "surface", "default": "none", "colorModeUniform": "fieldActive" },
            "diffuseTex": { "type": "surface", "default": "none", "colorModeUniform": "diffuseActive" }
        },
        "outputXyz": "global_xyz",
        "passes": [{ "name": "step", "program": "step", "inputs": { "inputTex": "inputTex", "xyz": "inputXyz", "heightTex": "heightTex", "diffuseTex": "diffuseTex" }, "outputs": { "fragColor": "outputTex" } }]
    })";
    reg.registerEffectJson(genSrc);
    reg.registerEffectJson(mixStarter);
    reg.registerEffectJson(emitter);
    reg.registerEffectJson(behavior);

    // 2.x inline starter binds first unset surface input (texA) without overriding authored inputs
    const QJsonObject v2 = compileValidate(
        QStringLiteral("search synth, mixer\ngen().twoSurface(texB: o1).write(o0)\nrender(o0)"), reg);
    check(!hasDiagCode(v2, QStringLiteral("S005")), "2.x allows inline starter without S005");
    const nm::ExpandResult e2 = nm::expand(v2, reg);
    QString boundA, boundB;
    for (const nm::ExpandedPass& p : e2.passes) {
        if (p.effectKey == QStringLiteral("mixer.twoSurface")) {
            for (const auto& kv : p.inputs) {
                if (kv.first == QStringLiteral("a")) boundA = kv.second;
                if (kv.first == QStringLiteral("b")) boundB = kv.second;
            }
        }
    }
    check(boundA == QStringLiteral("node_0_out") && boundB == QStringLiteral("global_o1"),
          "inline starter binds upstream to first unset surface and preserves authored texB");

    // When texA IS authored, inline starter binds upstream to texB (next unset surface)
    const QJsonObject v2b = compileValidate(
        QStringLiteral("search synth, mixer\ngen().twoSurface(texA: o1).write(o0)\nrender(o0)"), reg);
    const nm::ExpandResult e2b = nm::expand(v2b, reg);
    QString boundA2, boundB2;
    for (const nm::ExpandedPass& p : e2b.passes) {
        if (p.effectKey == QStringLiteral("mixer.twoSurface")) {
            for (const auto& kv : p.inputs) {
                if (kv.first == QStringLiteral("a")) boundA2 = kv.second;
                if (kv.first == QStringLiteral("b")) boundB2 = kv.second;
            }
        }
    }
    check(boundA2 == QStringLiteral("global_o1") && boundB2 == QStringLiteral("node_0_out"),
          "inline starter does not override authored texA, binds upstream to next unset texB");

    // Under `shaders 1`, inline starter still fails with S005
    const QJsonObject v1 = compileValidate(
        QStringLiteral("search synth, mixer\nshaders 1\ngen().twoSurface(texB: o1).write(o0)\nrender(o0)"), reg);
    check(hasDiagCode(v1, QStringLiteral("S005")), "shaders 1 rejects inline starter with S005");

    // Particle surface forwarding: emitter -> behave1 (inherits) -> behave2 (overrides) -> behave3 (inherits original) -> emit2 (resets) -> behave4 (none)
    const QJsonObject pv = compileValidate(
        QStringLiteral("search render, points\n"
                       "pointsEmit(heightTex: o1, diffuseTex: o2)"
                       ".behave()"
                       ".behave(heightTex: o3)"
                       ".behave()"
                       ".pointsEmit(heightTex: none, diffuseTex: none)"
                       ".behave()"
                       ".write(o0)\nrender(o0)"),
        reg);
    const nm::ExpandResult pe = nm::expand(pv, reg);
    QVector<QPair<QString, QString>> behaveSurfaces;
    QVector<int> behaveFieldActive;
    for (const nm::ExpandedPass& p : pe.passes) {
        if (p.effectKey != QStringLiteral("points.behave")) continue;
        QString h, d;
        for (const auto& kv : p.inputs) {
            if (kv.first == QStringLiteral("heightTex")) h = kv.second;
            if (kv.first == QStringLiteral("diffuseTex")) d = kv.second;
        }
        behaveSurfaces.append({h, d});
        behaveFieldActive.append(p.uniforms.value(QStringLiteral("fieldActive")).toInt(-1));
    }
    check(behaveSurfaces.size() == 4, "4 behavior passes expanded");
    if (behaveSurfaces.size() == 4) {
        check(behaveSurfaces[0].first == QStringLiteral("global_o1")
                  && behaveSurfaces[0].second == QStringLiteral("global_o2")
                  && behaveFieldActive[0] == 1,
              "behave1 inherits emitter heightTex/diffuseTex and fieldActive=1");
        check(behaveSurfaces[1].first == QStringLiteral("global_o3")
                  && behaveSurfaces[1].second == QStringLiteral("global_o2")
                  && behaveFieldActive[1] == 1,
              "behave2 applies explicit heightTex override while inheriting diffuseTex");
        check(behaveSurfaces[2].first == QStringLiteral("global_o1")
                  && behaveSurfaces[2].second == QStringLiteral("global_o2")
                  && behaveFieldActive[2] == 1,
              "behave3 still inherits emitter heightTex without leak from behave2 override");
        check(behaveSurfaces[3].first == QStringLiteral("none")
                  && behaveSurfaces[3].second == QStringLiteral("none")
                  && behaveFieldActive[3] == 0,
              "second pointsEmit resets forwarded surfaces for behave4");
    }
}

void testPortableAdmission() {
    const QJsonObject validV2 = QJsonDocument::fromJson(R"({
        "format": "noisemaker-portable-effect",
        "version": 2,
        "name": "Demo",
        "namespace": "synth",
        "func": "demo",
        "tiling": "exact",
        "tilingReason": "pure per-pixel",
        "samplingRadius": 0,
        "loopLevel": "exact",
        "cooperatingGroups": [{ "group": "g1", "role": "owner", "resources": { "global_a": "write" } }],
        "globals": {
            "seed": { "type": "int", "default": 1, "min": 1, "max": 100, "uniform": "seed", "displayOrder": 1 }
        },
        "passes": {
            "main": { "program": "main", "inputs": {}, "outputs": { "fragColor": "outputTex" } }
        }
    })").object();
    const auto errsValid = nm::validateEffectDefinition(validV2);
    check(errsValid.empty(), "valid Portable Effect v2 with object-keyed passes validates cleanly");

    const QJsonObject badFormat = QJsonDocument::fromJson(R"({
        "format": "wrong-format",
        "version": 2,
        "name": "Bad",
        "namespace": "synth",
        "func": "bad",
        "globals": {},
        "passes": [{ "name": "main", "program": "main", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
    })").object();
    check(!nm::validateEffectDefinition(badFormat).empty(), "wrong format rejected by validator");

    const QJsonObject badVerFloat = QJsonDocument::fromJson(R"({
        "format": "noisemaker-portable-effect",
        "version": 2.5,
        "name": "Bad",
        "namespace": "synth",
        "func": "bad",
        "globals": {},
        "passes": [{ "name": "main", "program": "main", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
    })").object();
    check(!nm::validateEffectDefinition(badVerFloat).empty(), "non-integer version rejected by validator");

    nm::EffectRegistry reg;
    bool threwBadFmt = false;
    try {
        reg.registerEffectJson(QJsonDocument(badFormat).toJson(QJsonDocument::Compact));
    } catch (const std::runtime_error&) {
        threwBadFmt = true;
    }
    check(threwBadFmt, "registerEffectJson throws fail-closed on wrong format");

    bool threwBadVer = false;
    try {
        reg.registerEffectJson(QJsonDocument(badVerFloat).toJson(QJsonDocument::Compact));
    } catch (const std::runtime_error&) {
        threwBadVer = true;
    }
    check(threwBadVer, "registerEffectJson throws fail-closed on non-integer version");
}

void testEmitterStateSizePreservation(nm::EffectRegistry& reg) {
    const QString src2 = QStringLiteral(
        "search synth, points, render\n"
        "solid().pointsEmit(stateSize: x64).attractor().pointsRender().pointsEmit().life().pointsBillboardRender().write(o0)\n"
        "render(o0)\n");
    const auto val2 = compileValidate(src2, reg);
    const auto exp2 = nm::expand(val2, reg);
    check(exp2.errors.isEmpty(), "2.x multi-emitter particle chain expands without errors");
    QStringList emitNodes;
    const nm::ExpandedPass* firstAttr = nullptr;
    const nm::ExpandedPass* secondLife = nullptr;
    const nm::ExpandedPass* secondBb = nullptr;
    for (const auto& p : exp2.passes) {
        if (p.effectFunc.toString() == QStringLiteral("pointsEmit")) {
            if (!emitNodes.contains(p.nodeId.toString())) emitNodes.append(p.nodeId.toString());
            check(!p.inheritsStateSize, "emitter does not set inheritsStateSize");
        }
        if (p.effectFunc.toString() == QStringLiteral("attractor") && !firstAttr) firstAttr = &p;
        if (p.effectFunc.toString() == QStringLiteral("life") && !secondLife) secondLife = &p;
        if (p.effectFunc.toString() == QStringLiteral("pointsBillboardRender") && !secondBb) secondBb = &p;
    }
    check(emitNodes.size() == 2, "two emitter nodes detected");
    check(firstAttr && firstAttr->inheritsStateSize && firstAttr->uniforms.value(QStringLiteral("stateSize")).toInt() == 64
              && firstAttr->uniforms.value(QStringLiteral("stateSize_") + emitNodes[0]).toInt() == 64,
          "2.x attractor preserves emitter stateSize x64");
    check(secondLife && secondLife->inheritsStateSize && secondLife->uniforms.value(QStringLiteral("stateSize")).toInt() == 256
              && secondLife->uniforms.value(QStringLiteral("stateSize_") + emitNodes[1]).toInt() == 256,
          "2.x second emitter resets own stateSize default 256");
    check(secondBb && secondBb->inheritsStateSize && secondBb->uniforms.value(QStringLiteral("stateSize")).toInt() == 256
              && secondBb->uniforms.value(QStringLiteral("stateSize_") + emitNodes[1]).toInt() == 256,
          "2.x billboard renderer preserves second emitter stateSize 256");

    const nm::Graph g2 = nm::compileGraph(src2, reg);
    int inheritedGraphPasses = 0;
    for (const auto& gp : g2.passes) {
        if (gp.inheritsStateSize) ++inheritedGraphPasses;
    }
    check(inheritedGraphPasses >= 3, "compiled nm::Graph round-trips inheritsStateSize");

    const QString src1 = QStringLiteral(
        "search synth, points, render\n"
        "shaders 1\n"
        "solid().pointsEmit(stateSize: x64).life().pointsRender().write(o0)\n"
        "render(o0)\n");
    const auto val1 = compileValidate(src1, reg);
    const auto exp1 = nm::expand(val1, reg);
    check(exp1.errors.isEmpty(), "shaders 1 particle chain expands without errors");
    const nm::ExpandedPass* legLife = nullptr;
    for (const auto& p : exp1.passes) {
        if (p.effectFunc.toString() == QStringLiteral("life") && !legLife) legLife = &p;
    }
    check(legLife && !legLife->inheritsStateSize && legLife->uniforms.value(QStringLiteral("stateSize")).toInt() == 256,
          "shaders 1 preserves 1.x downstream stateSize overwrite");
}

void testKeyedExternalTextures(nm::EffectRegistry& reg) {
    const QString src = QStringLiteral(
        "search synth, filter\n"
        "media(_id: \"photo\").text(_id: \"title\").write(o0)\n"
        "render(o0)\n");
    const auto val = compileValidate(src, reg);
    const auto exp = nm::expand(val, reg);
    check(exp.errors.isEmpty(), "keyed media/text expands without errors");
    QStringList mediaIds;
    for (const QJsonValue& mv : exp.mediaSteps) {
        mediaIds.append(mv.toObject().value(QStringLiteral("textureId")).toString());
    }
    check(mediaIds.contains(QStringLiteral("id_photo@synth.media_imageTex")),
          "keyed media() binds id_photo@synth.media_imageTex in mediaSteps");
    check(mediaIds.contains(QStringLiteral("id_title@filter.text_textTex")),
          "keyed text() binds id_title@filter.text_textTex in mediaSteps");

    const nm::Graph g = nm::compileGraph(src, reg);
    const QStringList extIds = nm::Backend::externalTextureIds(g);
    check(extIds.contains(QStringLiteral("id_photo@synth.media_imageTex")),
          "Backend::externalTextureIds returns keyed imageTex");
    check(extIds.contains(QStringLiteral("id_title@filter.text_textTex")),
          "Backend::externalTextureIds returns keyed textTex");
    check(nm::isStateSurface(QStringLiteral("xyz_id_a@render.pointsEmit")),
          "isStateSurface matches _id_-scoped particle xyz surface");
    check(nm::isStateSurface(QStringLiteral("points_trail_id_a@render.pointsEmit")),
          "isStateSurface matches _id_-scoped particle points_trail surface");
    check(!nm::isStateSurface(QStringLiteral("o0_id_a@render.pointsEmit")),
          "isStateSurface does not match non-particle _id_ surface");

    // F11 uniformSpecs.type == "int" on 2.x (omitted under shaders 1) and automation int coercion.
    const nm::Graph gNoise = nm::compileGraph(QStringLiteral("search synth\nnoise(seed: 1).write(o0)\nrender(o0)\n"), reg);
    check(!gNoise.passes.isEmpty()
              && gNoise.passes[0].uniformSpecs.value(QStringLiteral("seed")).toObject()
                     .value(QStringLiteral("type")).toString() == QStringLiteral("int"),
          "2.x uniformSpecs emits type:\"int\" for int globals");
    const nm::Graph gNoise1x = nm::compileGraph(QStringLiteral("search synth\nshaders 1\nnoise(seed: 1).write(o0)\nrender(o0)\n"), reg);
    check(!gNoise1x.passes.isEmpty()
              && !gNoise1x.passes[0].uniformSpecs.value(QStringLiteral("seed")).toObject()
                      .contains(QStringLiteral("type")),
          "shaders 1 omits type on non-choice uniformSpecs");

    nm::Backend backend;
    const QJsonObject osc{
        {QStringLiteral("type"), QStringLiteral("Oscillator")},
        {QStringLiteral("oscType"), 2},
        {QStringLiteral("speed"), 1},
        {QStringLiteral("offset"), 0},
        {QStringLiteral("min"), 0},
        {QStringLiteral("max"), 1},
    };
    const QJsonObject intSpec{
        {QStringLiteral("type"), QStringLiteral("int")},
        {QStringLiteral("min"), -5},
        {QStringLiteral("max"), 5},
    };
    check(backend.resolveUniformValue(osc, 0.25, intSpec).toDouble() == -2.0,
          "Backend::resolveUniformValue rounds -2.5 to -2 for int uniformSpec");
    check(backend.resolveUniformValue(osc, 0.75, intSpec).toDouble() == 3.0,
          "Backend::resolveUniformValue rounds 2.5 to 3 for int uniformSpec");
}

} // namespace

int main() {
    nm::EffectRegistry reg;
    reg.loadAll(nm::EffectRegistry::defaultDataRoot());

    testSharedHashAndIncludes();
    testShadersPragma(reg);
    testDiscreteIntegerCoercion(reg);
    testElementIdAndCooperatingGroups(reg);
    testInlineStartersAndParticleForwarding();
    testPortableAdmission();
    testEmitterStateSizePreservation(reg);
    testKeyedExternalTextures(reg);

    if (g_failures > 0) {
        std::cerr << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "test_contracts_2x: ALL PASS\n";
    return 0;
}
