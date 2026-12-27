#include "compiler/diagnostics.h"
#include "compiler/discrete_int.h"
#include "compiler/dsl_compiler.h"
#include "compiler/effect_registry.h"
#include "compiler/effect_validator.h"
#include "compiler/expander.h"
#include "compiler/legacy_1x_store.h"
#include "compiler/lexer.h"
#include "compiler/noisemaker_hash.h"
#include "compiler/parser.h"
#include "compiler/validator.h"
#include "runtime/backend.h"
#include "runtime/device_limits.h"
#include "runtime/parameters.h"
#include "runtime/pingpong.h"
#include "runtime/shader_assembly.h"
#include "../tools/nm-render/host_controls.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QTemporaryDir>

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace nm {

struct BackendTestAccess {
    static QJsonObject viewGlobals(Backend& b, QSize size) {
        b.m_size = size;
        return b.engineUniforms();
    }
    static void setDataRoot(Backend& b, const QString& root) {
        b.m_dataRoot = root;
        b.m_sharedShaderSources = loadSharedShaderSources(root);
        b.m_legacy1xStore.reset();
        b.m_effectDefinitionCache.clear();
    }
    static void activateGraphEdition(Backend& b, const Graph& g) {
        b.activateGraphEdition(g);
    }
    static QString editionProgramCacheKey(const Backend& b, const Pass& p) {
        return b.editionProgramCacheKey(p);
    }
    static QByteArray loadEffectSource(const Backend& b, const Pass& p) {
        return b.loadEffectSource(p);
    }
    static QByteArray loadVertexSource(const Backend& b, const Pass& p) {
        return b.loadVertexSource(p);
    }
    static const QJsonObject& effectDefinition(Backend& b, const QString& ns, const QString& func) {
        return b.effectDefinition(ns, func);
    }
    static bool isLegacy1xActive(const Backend& b) {
        return b.m_currentLegacy1x;
    }
    static QString activeEdition(const Backend& b) {
        return b.m_currentShadersEdition;
    }
};

} // namespace nm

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

    // Fail-closed comment-aware #include expansion
    const QString src = QStringLiteral(
        "#version 300 es\n"
        "// #include \"shared/nonexistent.glsl\"\n"
        "/* #include \"../escape.glsl\" */\n"
        "#include \"shared/hash.glsl\"\n"
        "void main() { uint h = nm_hash_u32(1u); }\n");
    const QString expanded = nm::expandShaderIncludes(src);
    check(expanded.count(QStringLiteral("uint nm_hash_u32(")) == 1,
          "expandShaderIncludes expands shared/hash.glsl once");
    check(expanded.contains(QStringLiteral("// #include \"shared/nonexistent.glsl\"")),
          "commented #include is ignored");

    // Duplicate #include must fail closed with duplicate-include
    bool dupThrew = false;
    try {
        (void)nm::expandShaderIncludes(QStringLiteral(
            "#version 300 es\n"
            "#include \"shared/hash.glsl\"\n"
            "#include \"shared/hash.glsl\"\n"
            "void main() {}\n"));
    } catch (const std::runtime_error& e) {
        dupThrew = QString::fromUtf8(e.what()).contains(QStringLiteral("duplicate-include"));
    }
    check(dupThrew, "duplicate #include throws duplicate-include");

    const QByteArray assembled = nm::assembleShader(src, QJsonObject(), false);
    check(assembled.startsWith("#version 330 core\n"), "assembleShader emits desktop 330 core header");
    check(assembled.contains("uint nm_hash_u32("), "assembleShader expands shared/hash.glsl");

    // Disk-backed shared/*.glsl loading + CRLF normalization + additional shared module resolution
    const QMap<QString, QString> diskShared = nm::loadSharedShaderSources(nm::EffectRegistry::defaultDataRoot());
    check(diskShared.contains(QStringLiteral("shared/hash.glsl"))
              && diskShared.value(QStringLiteral("shared/hash.glsl")) == nm::builtinSharedHashGlsl(),
          "loadSharedShaderSources loads tracked qt/noisemaker/shaders/shared/hash.glsl byte-identically");
    {
        QTemporaryDir crlfDir;
        check(crlfDir.isValid(), "crlf shared shader temp dir created");
        QDir(crlfDir.path()).mkpath(QStringLiteral("shaders/shared"));
        QFile crlfFile(crlfDir.path() + QStringLiteral("/shaders/shared/crlf_probe.glsl"));
        check(crlfFile.open(QIODevice::WriteOnly), "crlf shared shader temp file opened");
        crlfFile.write("float nm_crlf_fn() {\r\n    return 1.0;\r\n}\r\n");
        crlfFile.close();
        const QMap<QString, QString> crlfShared = nm::loadSharedShaderSources(crlfDir.path());
        check(crlfShared.value(QStringLiteral("shared/crlf_probe.glsl"))
                  == QStringLiteral("float nm_crlf_fn() {\n    return 1.0;\n}\n"),
              "loadSharedShaderSources normalizes CRLF to LF for cross-platform parity");
    }
    QMap<QString, QString> extraShared = diskShared;
    extraShared.insert(QStringLiteral("shared/extra.glsl"), QStringLiteral("float nm_extra_fn() { return 0.5; }\n"));
    const QByteArray assembledExtra = nm::assembleShader(
        QStringLiteral("#version 300 es\n#include \"shared/extra.glsl\"\nvoid main() { float v = nm_extra_fn(); }\n"),
        QJsonObject(), false, extraShared);
    check(assembledExtra.contains("float nm_extra_fn()"),
          "assembleShader resolves non-hash shared/*.glsl modules from sharedSources");

    // Canonical cross-engine nm-include-v1 digest vector
    const QMap<QString, QString> digestDeps{
        {QStringLiteral("shared/hash.glsl"), QStringLiteral("uint h(){return 1u;}\n")},
    };
    const QString digest = nm::digestShaderIncludes(
        QStringLiteral("glsl/main.glsl"),
        QStringLiteral("#include \"shared/hash.glsl\"\nvoid main(){}\n"),
        digestDeps);
    check(digest == QStringLiteral("d70f5102b3651409f6b64e5d6c92c6db88333a75576b16ececebbe3824efb5f0"),
          "digestShaderIncludes matches canonical cross-engine nm-include-v1 vector");

    const QStringList badIncludes = {
        QStringLiteral("#include <shared/hash.glsl>\n"),
        QStringLiteral("#include \"shared/../hash.glsl\"\n"),
        QStringLiteral("#include \"other/hash.glsl\"\n"),
        QStringLiteral("#include \"shared/missing.glsl\"\n"),
        QStringLiteral("#include \"shared/hash.glsl\" trailing\n"),
        QStringLiteral("#include \"shared/hash.glsl\" // comment\n"),
        QStringLiteral("#include \"shared/hash.glsl\" /* comment */\n"),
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

    QMap<QString, QString> withVersion;
    withVersion.insert(QStringLiteral("shared/bad.glsl"), QStringLiteral("#version 300 es\nfloat f(){return 0.0;}\n"));
    bool versionThrew = false;
    try {
        (void)nm::expandShaderIncludes(QStringLiteral("#include \"shared/bad.glsl\"\n"), withVersion);
    } catch (const std::runtime_error&) {
        versionThrew = true;
    }
    check(versionThrew, "#version inside shared header throws fail-closed");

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

void testMigrationDirective(nm::EffectRegistry& reg) {
    const auto value = compileValidate(QStringLiteral("search synth\nmigration 4294967295; noise().write(o0)\nrender(o0)"), reg);
    check(value.value(QStringLiteral("migration")).toDouble() == 4294967295.0, "migration revision survives validation");
    for (const QString& source : {QStringLiteral("migration 1\nsearch synth"), QStringLiteral("search synth\nmigration 0"),
                                  QStringLiteral("search synth\nmigration 2.5"), QStringLiteral("search synth\nmigration 4294967296"),
                                  QStringLiteral("search synth\nmigration 1\nmigration 2"),
                                  QStringLiteral("search synth\nnoise().write(o0)\nmigration 1")}) {
        bool rejected = false;
        try {
            (void)nm::parse(nm::lex(source));
        } catch (const nm::DslSyntaxError& e) {
            rejected = e.diagnostic().value(QStringLiteral("code")) == QStringLiteral("P013");
        }
        check(rejected, "invalid migration revision or placement emits P013");
    }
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

    // Isolated legacy 1.x edition store: definitions AND raw GLSL shaders per edition
    const QString dataRoot = nm::EffectRegistry::defaultDataRoot();
    const auto store = nm::Legacy1xStore::cachedFor(dataRoot);
    check(store != nullptr && store->isLoaded(), "Legacy1xStore loads bundled immutable 1.x editions");
    if (store) {
        check(store->resolveEdition(QStringLiteral("1")) == QStringLiteral("1.5.48"), "shaders 1 -> 1.5.48");
        check(store->resolveEdition(QStringLiteral("1.5")) == QStringLiteral("1.5.48"), "shaders 1.5 -> 1.5.48");
        check(store->resolveEdition(QStringLiteral("1.0")) == QStringLiteral("1.0.359"), "shaders 1.0 -> 1.0.359");
        check(store->resolveEdition(QStringLiteral("1.0.353")) == QStringLiteral("1.0.353"), "shaders 1.0.353 -> 1.0.353");

        const QByteArray sh1548 = store->shaderSource(
            QStringLiteral("1.5.48"), QStringLiteral("render"), QStringLiteral("renderLandscape3d"),
            QStringLiteral("landscape.frag"));
        const QByteArray sh10359 = store->shaderSource(
            QStringLiteral("1.0.359"), QStringLiteral("render"), QStringLiteral("renderLandscape3d"),
            QStringLiteral("landscape.frag"));
        const QByteArray sh10353 = store->shaderSource(
            QStringLiteral("1.0.353"), QStringLiteral("render"), QStringLiteral("renderLandscape3d"),
            QStringLiteral("landscape.frag"));
        check(!sh1548.isEmpty() && !sh10359.isEmpty() && !sh10353.isEmpty(),
              "renderLandscape3d/landscape.frag bundled across all three 1.x editions");
        check(sh1548 != sh10359 && sh10359 != sh10353,
              "renderLandscape3d/landscape.frag carries distinct immutable GLSL per 1.x edition");

        const QByteArray vert1548 = store->shaderSource(
            QStringLiteral("1.5.48"), QStringLiteral("render"), QStringLiteral("pointsRender"),
            QStringLiteral("deposit.vert"));
        check(!vert1548.isEmpty(), "legacy 1.x bundle supplies stage-named vertex shaders");

        // Compile graphs per precision and verify Backend resolves edition-isolated shaders + cache keys
        const QString p1 = QStringLiteral("search synth, render\nshaders 1\nnoise().write(o0)\nrender(o0)");
        const QString p10 = QStringLiteral("search synth, render\nshaders 1.0\nnoise().write(o0)\nrender(o0)");
        const QString p353 = QStringLiteral("search synth, render\nshaders 1.0.353\nnoise().write(o0)\nrender(o0)");
        const QString p2x = QStringLiteral("search synth, render\nnoise().write(o0)\nrender(o0)");

        const nm::Graph g1 = nm::compileGraph(p1, reg);
        const nm::Graph g10 = nm::compileGraph(p10, reg);
        const nm::Graph g353 = nm::compileGraph(p353, reg);
        const nm::Graph g2x = nm::compileGraph(p2x, reg);

        check(g1.isLegacy1x() && g1.shaders == QStringLiteral("1") && g1.shadersEdition == QStringLiteral("1.5.48"),
              "compileGraph round-trips shaders 1 -> edition 1.5.48");
        check(g10.isLegacy1x() && g10.shaders == QStringLiteral("1.0") && g10.shadersEdition == QStringLiteral("1.0.359"),
              "compileGraph round-trips shaders 1.0 -> edition 1.0.359");
        check(g353.isLegacy1x() && g353.shaders == QStringLiteral("1.0.353") && g353.shadersEdition == QStringLiteral("1.0.353"),
              "compileGraph round-trips shaders 1.0.353 -> edition 1.0.353");
        check(!g2x.isLegacy1x() && g2x.shaders.isEmpty() && g2x.shadersEdition.isEmpty(),
              "2.x compileGraph omits shaders / shadersEdition");

        nm::Backend backend;
        nm::BackendTestAccess::setDataRoot(backend, dataRoot);
        nm::Pass landscapePass;
        landscapePass.effectNamespace = QStringLiteral("render");
        landscapePass.func = QStringLiteral("renderLandscape3d");
        landscapePass.effectKey = QStringLiteral("render.renderLandscape3d");
        landscapePass.progName = QStringLiteral("landscape");

        nm::BackendTestAccess::activateGraphEdition(backend, g1);
        const QByteArray b1548 = nm::BackendTestAccess::loadEffectSource(backend, landscapePass);
        const QString k1548 = nm::BackendTestAccess::editionProgramCacheKey(backend, landscapePass);
        nm::BackendTestAccess::activateGraphEdition(backend, g10);
        const QByteArray b10359 = nm::BackendTestAccess::loadEffectSource(backend, landscapePass);
        const QString k10359 = nm::BackendTestAccess::editionProgramCacheKey(backend, landscapePass);
        nm::BackendTestAccess::activateGraphEdition(backend, g353);
        const QByteArray b10353 = nm::BackendTestAccess::loadEffectSource(backend, landscapePass);
        const QString k10353 = nm::BackendTestAccess::editionProgramCacheKey(backend, landscapePass);
        nm::BackendTestAccess::activateGraphEdition(backend, g2x);
        const QString k2x = nm::BackendTestAccess::editionProgramCacheKey(backend, landscapePass);
        check(b1548 == sh1548 && b10359 == sh10359 && b10353 == sh10353,
              "Backend::loadEffectSource serves exact bundled GLSL for each 1.x edition");
        check(k1548 != k10359 && k10359 != k10353 && k1548 != k2x,
              "Backend editionProgramCacheKey isolates compiled programs per edition");

        // Fail closed on unbundled edition, missing shader, and missing store
        bool unbundledThrew = false;
        try {
            (void)nm::compileGraph(QStringLiteral("search synth\nshaders 1.0.1\nnoise().write(o0)\nrender(o0)"), reg);
        } catch (const nm::CompilationError& e) {
            unbundledThrew = (e.code() == QStringLiteral("ERR_UNSUPPORTED_SHADERS_EDITION"));
        }
        check(unbundledThrew, "compileGraph fails closed with ERR_UNSUPPORTED_SHADERS_EDITION on unbundled edition");

        nm::EffectRegistry memReg;
        memReg.registerEffectJson(reg.rawJson(QStringLiteral("synth.noise")));
        bool memStoreThrew = false;
        try {
            (void)nm::compileGraph(QStringLiteral("search synth\nshaders 1\nnoise().write(o0)\nrender(o0)"), memReg);
        } catch (const nm::CompilationError& e) {
            memStoreThrew = (e.code() == QStringLiteral("ERR_UNSUPPORTED_SHADERS_EDITION"));
        }
        check(memStoreThrew, "compileGraph fails closed when EffectRegistry has no legacy 1.x store (no rolling fallback)");

        QTemporaryDir emptyRoot;
        nm::Backend isolatedBackend;
        nm::BackendTestAccess::setDataRoot(isolatedBackend, emptyRoot.path());
        bool missingStoreThrew = false;
        try {
            nm::BackendTestAccess::activateGraphEdition(isolatedBackend, g1);
        } catch (const std::runtime_error& e) {
            missingStoreThrew = QString::fromUtf8(e.what()).contains(QStringLiteral("ERR_UNSUPPORTED_SHADERS_EDITION"));
        }
        check(missingStoreThrew, "Backend fails closed when legacy_1x store is absent");

        nm::BackendTestAccess::activateGraphEdition(backend, g1);
        nm::Pass missingPass = landscapePass;
        missingPass.progName = QStringLiteral("doesNotExist");
        bool missingShaderThrew = false;
        try {
            (void)nm::BackendTestAccess::loadEffectSource(backend, missingPass);
        } catch (const std::runtime_error& e) {
            missingShaderThrew = QString::fromUtf8(e.what()).contains(QStringLiteral("ERR_MISSING_LEGACY_SHADER"));
        }
        check(missingShaderThrew, "Backend::loadEffectSource fails closed with ERR_MISSING_LEGACY_SHADER");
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

    bool rejectedVersion = false;
    try {
        (void)nm::parse(nm::lex(QStringLiteral("search synth\nshaders 99\nnoise().write(o0)")));
    } catch (const nm::DslSyntaxError& e) {
        const auto diagnostic = e.diagnostic();
        const auto location = diagnostic.value(QStringLiteral("location")).toObject();
        rejectedVersion = diagnostic.value(QStringLiteral("code")).toString() == QStringLiteral("P014")
                          && location.value(QStringLiteral("line")).toInt() == 2
                          && location.value(QStringLiteral("column")).toInt() == 9;
    }
    check(rejectedVersion, "unsupported shaders version reports P014 at the numeric token on line 2, column 9");
}

void testFrameIntegers(nm::EffectRegistry& reg) {
    nm::Backend b;
    const auto seeded = nm::compileGraph(QStringLiteral(
        "search synth, filter\nseed 5\nsolid().seamless(repeat: () => seed + 1).write(o0)\nrender(o0)"), reg);
    const auto& seam = seeded.passes.at(1);
    check(b.resolveUniformValue(seam.uniforms["repeat"], 0, seam.uniformSpecs["repeat"].toObject()) == 6,
          "authored seed reaches stored discrete function");
    check(seeded.camera["source"] == "default" && seeded.camera["fields"].toObject().value("pos") == QJsonArray{0,0,5}
          && seeded.camera["bound"] == QJsonArray{}, "graph stores the default program camera");
    for (const auto& source : {QStringLiteral("seed 2\nsearch synth"), QStringLiteral("search synth\nseed 1.5"),
                               QStringLiteral("search synth\nseed 4294967296"), QStringLiteral("search synth\nseed 0\nseed 1")}) {
        bool rejected = false;
        try { (void)nm::parse(nm::lex(source)); }
        catch (const nm::DslSyntaxError& e) { rejected = e.diagnostic().value("code") == "P011"; }
        check(rejected, "invalid program seed emits P011");
    }
    const auto g = nm::compileGraph(QStringLiteral("search synth\nnoise(octaves: () => Math.sin(time)*4+5, "
        "seed: () => seed + 1).write(o0)\nrender(o0)"), reg);
    const auto& pass = g.passes.first();
    auto bound = [&](const QString& key) {
        return b.resolveUniformValue(pass.uniforms[key], 0.25, pass.uniformSpecs[key].toObject());
    };
    check(bound("octaves") == 6 && bound("seed") == 1, "integer functions use frame state and default seed");
    const auto expr = [](const QString& src) {
        return QJsonObject{{"_ast", QJsonObject{{"type","Func"},{"src",src}}}};
    };
    const QJsonObject spec{{"type","int"}};
    check(b.resolveUniformValue(expr("-2.5"), 0, spec) == -2
          && b.resolveUniformValue(expr("2.5"), 0, spec) == 3, "frame function rounds ties toward positive infinity");
    check(b.resolveUniformValue(expr("16777216"), 0, pass.uniformSpecs["octaves"].toObject()) == 8,
          "frame function checks magnitude after clamping");
    check(b.resolveUniformValue(expr("time"), 0.25, spec, true).isObject(), "legacy function stays inert");
    for (const auto* source : {"16777216", "-16777216", "1 / 0"}) {
        bool rejected = false;
        try { (void)b.resolveUniformValue(expr(source), 0, spec); }
        catch (const std::range_error&) { rejected = true; }
        check(rejected, "reject non-finite or out-of-range unbounded frame function");
    }
}

void testSimulation() {
    nm::SimulationClock clock;
    const auto first = clock.advance(599.0 / 600);
    const auto wrapped = clock.advance(1.0 / 600);
    check(first.start && first.count == 1 && wrapped.count == 2 && wrapped.firstFrame == 1
          && wrapped.time(0) == 0 && wrapped.time(1) == 1.0 / 600, "simulation advances across loop wrap");
    check(clock.advance(1.0 / 600).count == 0, "same tick is held");
    clock.markEdit();
    const auto edit = clock.advance(1.0 / 600);
    check(edit.count == 1 && edit.time(0) == 2.0 / 600 && clock.advance(1.0 / 600).count == 0,
          "a stopped edit runs one prospective tick");
    check(clock.advance(32.0 / 600).start, "a jump over the catch-up limit reanchors the clock");

    nm::Graph graph;
    nm::Pass source, update, present;
    source.outputs.insert("out", "temp");
    update.inputs = QJsonObject{{"image","temp"},{"state","global_state"}};
    update.outputs.insert("next", "global_state");
    present.inputs.insert("src", "global_state");
    present.outputs.insert("color", "global_o0");
    graph.passes = {source, update, present};
    const auto plan = nm::analyzeSimulation(graph, {64,64}, {});
    check(plan.steps == QSet<int>{0,1} && plan.drawSurfaces == QSet<QString>{"o0"},
          "feedback keeps its producer and presents the held state");
    check(plan.stateKeys == QSet<QString>{"global_state"},
          "only textures read before their write carry simulation history");
    check(nm::PausedCapture::clears("global_xyz_node_1")
          && nm::PausedCapture::clears("global_life_data_node_1")
          && nm::PausedCapture::clears("global_o0")
          && nm::PausedCapture::clears("node_0__rollFb")
          && !nm::PausedCapture::clears("global_life_data_chain_0")
          && !nm::PausedCapture::clears("node_1__selfTex"),
          "the paused capture resets particle positions and output but retains chain and local history");
    graph.textures["temp"].mipmaps = true;
    bool rejected = false;
    try { (void)nm::analyzeSimulation(graph, {64,64}, {}); }
    catch (const std::runtime_error&) { rejected = true; }
    check(rejected, "simulation steps reject mipmapped input");
    graph.shaders = "1";
    check(nm::analyzeSimulation(graph, {64,64}, {}).steps.isEmpty(), "legacy execution stays per presentation");
}

void testDefaultView() {
    nm::Backend backend;
    const auto g = nm::BackendTestAccess::viewGlobals(backend, {640, 360});
    // ViewContext.latch(640, 360), writeGlobals({}, 'webgl2').
    check(g["viewMatrix"] == QJsonArray{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,-5,1}
          && g["viewPosition"] == QJsonArray{0,0,5}, "default view transform");
    check(g["projectionMatrix"] == QJsonArray{0.9742785692214966,0,0,0, 0,1.7320507764816284,0,0,
              0,0,-1.0002000331878662,-1, 0,0,-0.20002000033855438,0}, "GL projection");
    check(g["inverseViewProjection"] == QJsonArray{1.0264004468917847,0,0,0, 0,0.5773502588272095,0,0,
              0,0,-24.99749183654785,-4.99949836730957, 0,0,24.002490997314453,5.000498294830322},
          "inverse of the float-rounded view projection");
    check(g["viewNear"] == 0.1 && g["viewFar"] == 1000 && g["viewOrthoHeight"] == 2
          && g["viewTanHalfFov"] == 0.5773502691896257, "view constants");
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

    nm::Backend backend;
    auto saved = nm::compileGraph(QStringLiteral("search synth\nnoise().write(o0)\nrender(o0)"), reg);
    auto loadSpeed = [&](QJsonValue speed) {
        backend.applyStepParameterValues(saved, reg, QJsonObject{{"step_0", QJsonObject{{"speed",speed}}}});
        return saved.passes.first().uniforms.value("speed");
    };
    check(loadSpeed(-2.5) == -2 && loadSpeed("2.5") == 3, "saved integer ties round toward positive infinity");
    check(loadSpeed(-101.5) == -100 && loadSpeed(151.25) == 100, "clamp saved integers after rounding");
    for (const double bad : {-16777216.0, 16777215.5}) {
        bool threw = false;
        try { (void)loadSpeed(bad); } catch (const std::range_error&) { threw = true; }
        check(threw && saved.passes.first().uniforms.value("speed") == 100,
              "invalid integer is refused before a host write");
    }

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
    const auto names = compileValidate(
        QStringLiteral("search synth\nnoise(_id: \"noise_2\").write(o0)\nnoise().write(o1)\nrender(o0)"), reg);
    const auto plans = names.value(QStringLiteral("plans")).toArray();
    const auto first = plans.first().toObject().value(QStringLiteral("chain")).toArray().first().toObject();
    const auto next = plans.last().toObject().value(QStringLiteral("chain")).toArray().first().toObject();
    check(first.value(QStringLiteral("occurrence")) == QStringLiteral("noise_1")
          && first.value(QStringLiteral("keyName")) == QStringLiteral("noise_2"),
          "the authored id names an element without changing its occurrence");
    check(next.value(QStringLiteral("occurrence")) == QStringLiteral("noise_2")
          && next.value(QStringLiteral("keyName")) == QStringLiteral("noise_2'")
          && hasDiagCode(names, QStringLiteral("S014")), "an occurrence yields to an authored id");

    const auto feedbackHistory = [&](const QString& source, const QString& label) {
        const auto validated = compileValidate(source, reg);
        const auto graph = nm::expand(validated, reg);
        const auto element = graph.elementKeys.value(label).toObject();
        const auto history = element.value(QStringLiteral("state")).toObject().value(QStringLiteral("_selfTex")).toString();
        check(validated.value(QStringLiteral("diagnostics")).toArray().isEmpty() && graph.errors.isEmpty()
              && graph.textureSpecs.contains(history), "feedback expands with the named history texture");
        return history;
    };
    const auto hero = feedbackHistory(
        QStringLiteral("search synth, filter\nnoise().feedback(_id: \"hero\").write(o0)\nrender(o0)"), QStringLiteral("hero"));
    const auto moved = feedbackHistory(
        QStringLiteral("search synth, filter\nnoise().write(o1)\nnoise().feedback(_id: \"hero\").write(o0)\nrender(o0)"),
        QStringLiteral("hero"));
    const auto other = feedbackHistory(
        QStringLiteral("search synth, filter\nnoise().write(o1)\nnoise().feedback(_id: \"other\").write(o0)\nrender(o0)"),
        QStringLiteral("other"));
    check(hero == QStringLiteral("id_hero@filter.feedback__selfTex") && moved == hero,
          "an earlier output leaves the hero feedback history unchanged");
    check(other == QStringLiteral("id_other@filter.feedback__selfTex") && other != moved,
          "another feedback label at the same position has its own history");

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

    const auto coopSource =
        QStringLiteral("search synth, filter\ncoopOwner(_id: \"owner1\").coopReader().write(o0)\nrender(o0)");
    const QJsonObject coopVal = compileValidate(coopSource, coopReg);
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
    const auto coopGraph = nm::compileGraph(coopSource, coopReg);
    const auto ownerKey = coopGraph.elementKeys.value("owner1").toObject().value("key");
    const auto binding = coopGraph.stepStateKeys.value("1").toObject().value("shared").toObject()
                             .value("global_field").toObject();
    check(ownerKey == "id_owner1@synth.coopOwner" && binding.value("ownerKey") == ownerKey
          && binding.value("group") == "simField" && binding.value("role") == "reader"
          && binding.value("key") == readerFieldTex,
          "the runtime graph retains a reader's binding to the keyed owner");

    // Legacy points/render cooperatingGroups derivation on bundled catalog:
    // shares global_xyz/vel/rgba across instances while isolating private global_flow_base_color / global_points_trail.
    const QJsonObject multiFlowVal = compileValidate(
        QStringLiteral("search synth, points, render\n"
                       "noise().write(o1)\n"
                       "noise().pointsEmit().flow(heightTex: read(o1)).flow(heightTex: read(o1)).pointsRender().pointsRender().write(o0)\n"
                       "render(o0)"),
        reg);
    const nm::ExpandResult multiFlowExp = nm::expand(multiFlowVal, reg);
    check(multiFlowExp.errors.isEmpty(), "multi-instance legacy flow/pointsRender chain expands cleanly");
    int xyzSpecs = 0;
    int flowBaseSpecs = 0;
    int trailSpecs = 0;
    for (auto it = multiFlowExp.textureSpecs.constBegin(); it != multiFlowExp.textureSpecs.constEnd(); ++it) {
        if (it.key().startsWith(QStringLiteral("global_xyz_"))) ++xyzSpecs;
        if (it.key().startsWith(QStringLiteral("global_flow_base_color_"))) ++flowBaseSpecs;
        if (it.key().startsWith(QStringLiteral("global_points_trail_"))) ++trailSpecs;
    }
    check(xyzSpecs == 1, "legacy particles cooperatingGroup shares one global_xyz across chain");
    check(flowBaseSpecs == 2, "two flow() instances isolate distinct global_flow_base_color textures");
    check(trailSpecs == 2, "two pointsRender() instances isolate distinct global_points_trail textures");
}

void testInlineSolidAfterVolume(nm::EffectRegistry& reg) {
    const auto validated = compileValidate(
        QStringLiteral("search synth, synth3d\n"
                       "noise3d(volumeSize: x16).solid(color: #00ff00).write(o0)\nrender(o0)"), reg);
    check(validated.value(QStringLiteral("diagnostics")).toArray().isEmpty(),
          "solid after a volume validates without diagnostics");
    const auto graph = nm::expand(validated, reg);
    check(graph.errors.isEmpty() && graph.renderSurface == QStringLiteral("o0") && graph.passes.size() == 3,
          "volume, solid and write blit expand to o0");
    if (graph.passes.size() != 3) return;

    const auto& volume = graph.passes.at(0);
    const auto& solid = graph.passes.at(1);
    const auto& blit = graph.passes.at(2);
    check(volume.effectKey == QStringLiteral("synth3d.noise3d")
          && volume.outputs.contains({QStringLiteral("color"), QStringLiteral("node_0_volumeCache")}),
          "noise3d writes a separate volume texture");
    check(solid.effectKey == QStringLiteral("synth.solid") && solid.inputs.isEmpty() && !solid.inheritsVolumeSize,
          "the inline solid takes no texture or size from the volume");
    check(solid.uniforms.value(QStringLiteral("color")) == QJsonArray{0, 1, 0, 1}
          && solid.uniforms.value(QStringLiteral("alpha")) == 1,
          "the inline solid is opaque green");
    check(solid.outputs.contains({QStringLiteral("color"), QStringLiteral("node_1_out")}) && blit.isBlit
          && blit.inputs.contains({QStringLiteral("src"), QStringLiteral("node_1_out")})
          && blit.outputs.contains({QStringLiteral("color"), QStringLiteral("global_o0")}),
          "the final blit writes the solid to o0");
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

    const QJsonObject validOverlapExpr = QJsonDocument::fromJson(R"({
        "format": "noisemaker-portable-effect",
        "version": 2,
        "name": "OverlapExpr",
        "namespace": "user",
        "func": "overlapExpr",
        "tiling": "overlap",
        "samplingRadius": {
            "max": [
                { "px": 4, "renderScale": true },
                { "param": "radius", "scale": 1.5, "add": 1, "min": 0, "max": 16, "abs": true, "renderScale": true },
                { "sum": [{ "px": 1 }, { "prod": [{ "param": "radius" }, { "px": 2 }] }] }
            ]
        },
        "loopLevel": "noise",
        "globals": {
            "radius": { "type": "float", "default": 2.0, "uniform": "radius" },
            "heightTex": { "type": "surface", "default": "none", "unset": "black", "ui": { "label": "h", "control": "surface" } },
            "chainTex": { "type": "surface", "default": "inputTex", "unset": "chain" },
            "namedTex": { "type": "surface", "default": "noise", "unset": "named" }
        },
        "passes": {
            "main": { "program": "main", "inputs": { "c": "inputColor", "h": "heightTex" }, "outputs": { "fragColor": "outputTex" } }
        }
    })").object();
    check(nm::validateEffectDefinition(validOverlapExpr).empty(),
          "valid tiling=overlap expression samplingRadius, unset behaviors, ui.control=surface, and inputColor validate cleanly");

    const QJsonObject validTilingNone = QJsonDocument::fromJson(R"({
        "format": "noisemaker-portable-effect",
        "version": 2,
        "name": "TilingNone",
        "namespace": "user",
        "func": "tilingNone",
        "tiling": "none",
        "tilingReason": "reads frame history",
        "globals": {},
        "passes": { "main": { "program": "main", "inputs": {}, "outputs": { "fragColor": "outputTex" } } }
    })").object();
    check(nm::validateEffectDefinition(validTilingNone).empty(),
          "valid tiling=none with tilingReason validates cleanly");

    for (const char* badContractJson : {
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","tiling":"overlap","globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","tiling":"overlap","samplingRadius":1,"tilingReason":"forbidden","globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","tiling":"overlap","samplingRadius":-1,"globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","tiling":"overlap","samplingRadius":{},"globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","tiling":"overlap","samplingRadius":{"param":"missing"},"globals":{"r":{"type":"float","default":1}},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","tiling":"overlap","samplingRadius":{"max":[]},"globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","tiling":"exact","samplingRadius":2,"globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","tiling":"exact","tilingReason":"forbidden","globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","tiling":"none","globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","tiling":"none","tilingReason":"stateful","samplingRadius":1,"globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","samplingRadius":1,"globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","cooperatingGroups":[{"group":"g","role":"owner","resources":{"not_global":"read"}}],"globals":{},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","globals":{"x":{"type":"float","default":0.5,"ui":{"control":"surface"}}},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","globals":{"x":{"type":"float","default":0.5,"unset":"black"}},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})",
        R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"b","globals":{"s":{"type":"surface","default":"none","unset":"named"}},"passes":{"main":{"program":"main","inputs":{},"outputs":{"fragColor":"outputTex"}}}})"
    }) {
        const QJsonObject badObj = QJsonDocument::fromJson(QByteArray(badContractJson)).object();
        check(!nm::validateEffectDefinition(badObj).empty(),
              "invalid tiling/samplingRadius/unset/cooperatingGroups/ui.control declaration rejected");
    }

    // Starter derivation: inputGeo/inputXyz/o7 are non-starters; selfTex/feedback remain starters.
    {
        nm::EffectRegistry sreg;
        sreg.registerEffectJson(R"({"format":"noisemaker-portable-effect","version":2,"name":"Geo","namespace":"user","func":"geoF","globals":{},"passes":{"main":{"program":"m","inputs":{"g":"inputGeo"},"outputs":{"fragColor":"outputTex"}}}})");
        sreg.registerEffectJson(R"({"format":"noisemaker-portable-effect","version":2,"name":"Xyz","namespace":"user","func":"xyzF","globals":{},"passes":{"main":{"program":"m","inputs":{"x":"inputXyz"},"outputs":{"fragColor":"outputTex"}}}})");
        sreg.registerEffectJson(R"({"format":"noisemaker-portable-effect","version":2,"name":"O7","namespace":"user","func":"o7F","globals":{},"passes":{"main":{"program":"m","inputs":{"s":"o7"},"outputs":{"fragColor":"outputTex"}}}})");
        sreg.registerEffectJson(R"({"format":"noisemaker-portable-effect","version":2,"name":"Fb","namespace":"user","func":"fbG","globals":{},"passes":{"main":{"program":"m","inputs":{"p":"selfTex","f":"feedback"},"outputs":{"fragColor":"outputTex"}}}})");
        check(!sreg.isStarterOp(QStringLiteral("user.geoF")), "inputGeo pass input is non-starter");
        check(!sreg.isStarterOp(QStringLiteral("user.xyzF")), "inputXyz pass input is non-starter");
        check(!sreg.isStarterOp(QStringLiteral("user.o7F")), "o7 pass input is non-starter");
        check(sreg.isStarterOp(QStringLiteral("user.fbG")), "selfTex/feedback generator remains starter");
    }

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

    const QJsonObject badVer1 = QJsonDocument::fromJson(R"({
        "format": "noisemaker-portable-effect",
        "version": 1,
        "name": "BadV1",
        "namespace": "synth",
        "func": "badV1",
        "globals": {},
        "passes": [{ "name": "main", "program": "main", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
    })").object();
    check(!nm::validateEffectDefinition(badVer1).empty(), "Portable Effect v1 rejected by validator");

    const QJsonObject badVer3 = QJsonDocument::fromJson(R"({
        "format": "noisemaker-portable-effect",
        "version": 3,
        "name": "BadV3",
        "namespace": "synth",
        "func": "badV3",
        "globals": {},
        "passes": [{ "name": "main", "program": "main", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
    })").object();
    check(!nm::validateEffectDefinition(badVer3).empty(), "Portable Effect v3 rejected by validator");

    // Legacy definition without `format` remains accepted even when it carries `version`
    const QJsonObject legacyWithVersion = QJsonDocument::fromJson(R"({
        "version": 1,
        "name": "LegacyVer",
        "namespace": "synth",
        "func": "legacyVer",
        "globals": {},
        "passes": [{ "name": "main", "program": "main", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
    })").object();
    check(nm::validateEffectDefinition(legacyWithVersion).empty(),
          "legacy definition without format is accepted even with version:1");

    nm::EffectRegistry reg;
    reg.registerEffectJson(QJsonDocument(legacyWithVersion).toJson(QJsonDocument::Compact));
    check(reg.hasEffect(QStringLiteral("synth.legacyVer")),
          "registerEffectJson registers legacy definition without format even with version:1");

    for (const QJsonObject& bad : {badFormat, badVerFloat, badVer1, badVer3}) {
        bool threw = false;
        try {
            reg.registerEffectJson(QJsonDocument(bad).toJson(QJsonDocument::Compact));
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "registerEffectJson throws fail-closed on unsupported Portable format or version != 2");
    }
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
    check(legLife && legLife->inheritsStateSize && legLife->uniforms.value(QStringLiteral("stateSize")).toInt() == 64,
          "the 2.x expander also inherits emitter size for shaders 1");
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
    check(g.passes.first().stateId == "id_photo@synth.media"
          && g.elementKeys["photo"].toObject()["key"] == "id_photo@synth.media"
          && g.stepStateKeys["1"].toObject()["state"].toObject()["textTex"] == "id_title@filter.text_textTex",
          "runtime graph keeps element keys, step state and pass identity");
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

    // Discrete-int uniformSpecs and automation coercion in 2.x vs shaders 1* editions.
    const nm::Graph gNoise = nm::compileGraph(QStringLiteral("search synth\nnoise(seed: 1).write(o0)\nrender(o0)\n"), reg);
    check(!gNoise.passes.isEmpty()
              && gNoise.passes[0].uniformSpecs.value(QStringLiteral("seed")).toObject()
                     .value(QStringLiteral("type")).toString() == QStringLiteral("int"),
          "2.x uniformSpecs emits type:\"int\" for int globals");
    const nm::Graph gNoise1x = nm::compileGraph(QStringLiteral("search synth\nshaders 1\nnoise(seed: 1).write(o0)\nrender(o0)\n"), reg);
    check(!gNoise1x.passes.isEmpty()
              && gNoise1x.passes[0].uniformSpecs.value(QStringLiteral("seed")).toObject()
                     .value(QStringLiteral("type")).toString() == QStringLiteral("int"),
          "shaders 1 uniformSpecs retains type:\"int\" for int globals");

    // Conditional choice selectors (e.g. pointsBillboardRender blendMode) carry legacyRound:true in BOTH editions.
    const auto hasLegacyRound = [](const nm::Graph& g, const QString& uniformName) {
        for (const auto& p : g.passes) {
            if (p.uniformSpecs.value(uniformName).toObject().value(QStringLiteral("legacyRound")).toBool(false)) {
                return true;
            }
        }
        return false;
    };
    const nm::Graph gBb2x = nm::compileGraph(
        QStringLiteral("search synth, render\nnoise().pointsEmit().pointsBillboardRender().write(o0)\nrender(o0)\n"), reg);
    const nm::Graph gBb1x = nm::compileGraph(
        QStringLiteral("search synth, render\nshaders 1\nnoise().pointsEmit().pointsBillboardRender().write(o0)\nrender(o0)\n"), reg);
    check(hasLegacyRound(gBb2x, QStringLiteral("blendMode")),
          "2.x sets legacyRound:true on conditional choice selector uniformSpecs");
    check(hasLegacyRound(gBb1x, QStringLiteral("blendMode")),
          "shaders 1 sets legacyRound:true on conditional choice selector uniformSpecs");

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
    check(backend.resolveUniformValue(osc, 0.25, intSpec, false).toDouble() == -2.0,
          "2.x resolveUniformValue rounds -2.5 to -2 for int uniformSpec");
    check(backend.resolveUniformValue(osc, 0.75, intSpec, false).toDouble() == 3.0,
          "2.x resolveUniformValue rounds 2.5 to 3 for int uniformSpec");
    check(backend.resolveUniformValue(osc, 0.75, intSpec, true).toDouble() == 2.5,
          "1.x resolveUniformValue preserves unrounded float 2.5 for non-legacyRound int (truncated at upload)");
    QJsonObject legacyRoundSpec = intSpec;
    legacyRoundSpec.insert(QStringLiteral("legacyRound"), true);
    check(backend.resolveUniformValue(osc, 0.75, legacyRoundSpec, true).toDouble() == 3.0,
          "1.x resolveUniformValue rounds legacyRound:true int selector 2.5 -> 3");

    const QJsonObject hugeIntSpec{
        {QStringLiteral("type"), QStringLiteral("int")},
        {QStringLiteral("min"), 0},
        {QStringLiteral("max"), 20000000},
    };
    bool threwRange = false;
    try {
        (void)backend.resolveUniformValue(osc, 0.9, hugeIntSpec, false);
    } catch (const std::range_error&) {
        threwRange = true;
    }
    check(threwRange, "2.x resolveUniformValue throws std::range_error when automated int exceeds |x| < 2^24");
}

// GAP-068: part/use declarations expand at each use site, name each instance
// (S014 primes a colliding `_id:`), and carry the use path on the expanded
// step's idScope so a media() texture id is scoped and primed.
void testPartUseScopedMediaIds(nm::EffectRegistry& reg) {
    const QString src = QStringLiteral(
        "search synth, mixer\n"
        "part p {\n"
        "  .blendMode(blendTex: media(_id: \"photo\"))\n"
        "}\n"
        "noise().use(p, _id: \"use_2\").use(p, _id: \"use_2\").write(o0)\n"
        "render(o0)\n");
    const QJsonObject val = compileValidate(src, reg);

    const QJsonArray diags = val.value(QStringLiteral("diagnostics")).toArray();
    QJsonObject s014;
    for (const QJsonValue& dv : diags) {
        if (dv.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014")) s014 = dv.toObject();
    }
    check(!s014.isEmpty(), "part/use: the second use's _id: collides and emits S014");
    check(s014.value(QStringLiteral("severity")).toString() == QStringLiteral("warning"),
          "part/use: S014 is a warning");
    const QJsonObject loc = s014.value(QStringLiteral("location")).toObject();
    check(loc.value(QStringLiteral("line")).toInt() == 5 && loc.value(QStringLiteral("column")).toInt() == 30,
          "part/use: S014 points at the second use() call");
    check(s014.value(QStringLiteral("message")).toString()
              == QStringLiteral("'use_2' is another element's _id:, so this element draws as 'use_2''"),
          "part/use: S014 names the primed key");
    check(s014.value(QStringLiteral("identifier")).toString() == QStringLiteral("[Use]"),
          "part/use: S014 identifies the use node");

    const QJsonArray plans = val.value(QStringLiteral("plans")).toArray();
    check(plans.size() == 1, "part/use: the program compiles to one plan");
    const QJsonArray chain = plans.first().toObject().value(QStringLiteral("chain")).toArray();
    QStringList mediaScopes;
    QStringList mediaIds;
    QStringList blendKeyNames;
    for (const QJsonValue& sv : chain) {
        const QJsonObject step = sv.toObject();
        const QJsonObject args = step.value(QStringLiteral("args")).toObject();
        if (step.value(QStringLiteral("op")).toString() == QStringLiteral("synth.media")) {
            mediaScopes.append(step.value(QStringLiteral("idScope")).toString());
            mediaIds.append(args.value(QStringLiteral("_id")).toString());
        }
        if (step.value(QStringLiteral("op")).toString() == QStringLiteral("mixer.blendMode")) {
            blendKeyNames.append(step.value(QStringLiteral("keyName")).toString());
        }
    }
    check(mediaScopes == QStringList({QStringLiteral("use_2"), QStringLiteral("use_2'")}),
          "part/use: each expanded media step carries its use path as idScope");
    check(mediaIds == QStringList({QStringLiteral("photo"), QStringLiteral("photo")}),
          "part/use: the scoped media steps keep the part's own _id:");
    check(blendKeyNames == QStringList({QStringLiteral("blendMode_1"), QStringLiteral("blendMode_1")}),
          "part/use: each use names the part body's element from 1");

    const auto exp = nm::expand(val, reg);
    check(exp.errors.isEmpty(), "part/use: the program expands without errors");
    QStringList textureIds;
    QList<int> stepIndexes;
    for (const QJsonValue& mv : exp.mediaSteps) {
        const QJsonObject media = mv.toObject();
        textureIds.append(media.value(QStringLiteral("textureId")).toString());
        stepIndexes.append(media.value(QStringLiteral("stepIndex")).toInt());
    }
    check(textureIds.contains(QStringLiteral("id_use_2/photo@synth.media_imageTex")),
          "part/use: scoped media binds id_use_2/photo@synth.media_imageTex");
    check(textureIds.contains(QStringLiteral("id_use_2'/photo@synth.media_imageTex")),
          "part/use: primed media binds id_use_2'/photo@synth.media_imageTex");
    check(stepIndexes.contains(1) && stepIndexes.contains(3),
          "part/use: the two media steps are step 1 and step 3");
}

void testPartLetScopedIds(nm::EffectRegistry& reg) {
    const QString letsSrc = QStringLiteral(
        "search synth, mixer\n"
        "part p {\n"
        "  let g = media(_id: \"photo\")\n"
        "  noise().blendMode(blendTex: g)\n"
        "}\n"
        "noise().use(p, _id: \"a\").use(p, _id: \"b\").write(o0)\n"
        "render(o0)\n");
    const QJsonObject letsVal = compileValidate(letsSrc, reg);
    check(letsVal.value(QStringLiteral("diagnostics")).toArray().isEmpty(),
          "part let: a per-use declaration draws no diagnostic");

    const QJsonArray chain = letsVal.value(QStringLiteral("plans")).toArray().first().toObject()
        .value(QStringLiteral("chain")).toArray();
    QStringList mediaScopes;
    QStringList mediaIds;
    bool inlineStarterAuthored = false;
    for (const QJsonValue& sv : chain) {
        const QJsonObject step = sv.toObject();
        if (step.value(QStringLiteral("op")).toString() == QStringLiteral("synth.media")) {
            mediaScopes.append(step.value(QStringLiteral("idScope")).toString());
            mediaIds.append(step.value(QStringLiteral("args")).toObject()
                .value(QStringLiteral("_id")).toString());
        }
        if (step.value(QStringLiteral("inlineStarter")).toBool(false)
            && step.contains(QStringLiteral("authoredInputs"))) {
            inlineStarterAuthored = true;
        }
    }
    check(mediaScopes == QStringList({QStringLiteral("a"), QStringLiteral("b")}),
          "part let: each use scopes the let's media step to its own use path");
    check(mediaIds == QStringList({QStringLiteral("photo"), QStringLiteral("photo")}),
          "part let: each scoped media step keeps the let's own _id:");
    check(!inlineStarterAuthored,
          "part let: an inline starter with no authored input omits authoredInputs");

    const auto letsExp = nm::expand(letsVal, reg);
    QStringList textureIds;
    for (const QJsonValue& mv : letsExp.mediaSteps) {
        textureIds.append(mv.toObject().value(QStringLiteral("textureId")).toString());
    }
    check(textureIds.contains(QStringLiteral("id_a/photo@synth.media_imageTex")),
          "part let: the first use binds id_a/photo@synth.media_imageTex");
    check(textureIds.contains(QStringLiteral("id_b/photo@synth.media_imageTex")),
          "part let: the second use binds id_b/photo@synth.media_imageTex");

    const QString missingSrc = QStringLiteral(
        "search synth, mixer\n"
        "part p {\n"
        "  let g = media(_id: \"photo\")\n"
        "  noise().blendMode(blendTex: g)\n"
        "}\n"
        "noise().use(p, _id: \"a\").use(p).write(o0)\n"
        "render(o0)\n");
    const QJsonObject missingVal = compileValidate(missingSrc, reg);
    int s001 = 0;
    QString s001Message;
    for (const QJsonValue& dv : missingVal.value(QStringLiteral("diagnostics")).toArray()) {
        if (dv.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S001")) {
            ++s001;
            s001Message = dv.toObject().value(QStringLiteral("message")).toString();
        }
    }
    check(s001 == 1, "part let: an _id: with a use that has no _id: emits one S001");
    check(s001Message == QStringLiteral("an _id: inside a part needs an _id: on every use of that part: 'media'"),
          "part let: S001 names the part element");

    const QString argSrc = QStringLiteral(
        "search synth, mixer\n"
        "part p {\n"
        "  let g = noise()\n"
        "  .blendMode(blendTex: g)\n"
        "}\n"
        "noise().use(p, g: media(_id: \"argphoto\")).use(p, g: media(_id: \"argphoto\")).write(o0)\n"
        "render(o0)\n");
    const QJsonObject argVal = compileValidate(argSrc, reg);
    int argS001 = 0;
    bool argS011 = false;
    for (const QJsonValue& dv : argVal.value(QStringLiteral("diagnostics")).toArray()) {
        const QString code = dv.toObject().value(QStringLiteral("code")).toString();
        if (code == QStringLiteral("S001")) ++argS001;
        if (code == QStringLiteral("S011")) argS011 = true;
    }
    check(argS001 == 2, "use argument: each unnamed use of a part with an argument _id: emits S001");
    check(!argS011, "use argument: an argument _id: is not a shared let value");

    const QString twiceSrc = QStringLiteral(
        "search synth, mixer\n"
        "part p {\n"
        "  let g = media(_id: \"photo\")\n"
        "  noise().blendMode(blendTex: g).blendMode(blendTex: g)\n"
        "}\n"
        "noise().use(p, _id: \"a\").write(o0)\n"
        "render(o0)\n");
    const QJsonObject twiceVal = compileValidate(twiceSrc, reg);
    int twiceS011 = 0;
    for (const QJsonValue& dv : twiceVal.value(QStringLiteral("diagnostics")).toArray()) {
        if (dv.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S011")) ++twiceS011;
    }
    check(twiceS011 == 1, "part let: two reads of the let in one use emit one S011");
    QStringList twiceScopes;
    for (const QJsonValue& sv : twiceVal.value(QStringLiteral("plans")).toArray().first().toObject()
             .value(QStringLiteral("chain")).toArray()) {
        const QJsonObject step = sv.toObject();
        if (step.value(QStringLiteral("op")).toString() == QStringLiteral("synth.media")) {
            twiceScopes.append(step.value(QStringLiteral("idScope")).toString());
        }
    }
    check(twiceScopes == QStringList({QStringLiteral("a"), QString()}),
          "part let: only the first read of the let carries the use scope");

    const QString overrideTwiceSrc = QStringLiteral(
        "search synth, mixer\n"
        "part p {\n"
        "  let g = noise()\n"
        "  noise().blendMode(blendTex: g).blendMode(blendTex: g)\n"
        "}\n"
        "noise().use(p, g: media(_id: \"photo\")).write(o0)\n"
        "render(o0)\n");
    const QJsonObject overrideTwiceVal = compileValidate(overrideTwiceSrc, reg);
    int overrideS001 = 0;
    int overrideS011 = 0;
    for (const QJsonValue& dv : overrideTwiceVal.value(QStringLiteral("diagnostics")).toArray()) {
        const QString code = dv.toObject().value(QStringLiteral("code")).toString();
        if (code == QStringLiteral("S001")) ++overrideS001;
        if (code == QStringLiteral("S011")) ++overrideS011;
    }
    check(overrideS001 == 2, "use argument: two reads of an unnamed use's argument emit two S001");
    check(overrideS011 == 1, "use argument: two reads of one use's argument emit one S011");

    // A let declared in an outer part is still one let value when an inner
    // part read it: each use of the inner part realizes the same origin id.
    const QString nestedSrc = QStringLiteral(
        "search synth, mixer\n"
        "part inner {\n"
        "  .blendMode(blendTex: g)\n"
        "}\n"
        "part outer {\n"
        "  let g = media(_id: \"photo\")\n"
        "  noise().use(inner, _id: \"m1\").use(inner, _id: \"m2\")\n"
        "}\n"
        "noise().use(outer, _id: \"a\").write(o0)\n"
        "render(o0)\n");
    const QJsonObject nestedVal = compileValidate(nestedSrc, reg);
    int nestedS011 = 0;
    for (const QJsonValue& dv : nestedVal.value(QStringLiteral("diagnostics")).toArray()) {
        if (dv.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S011")) ++nestedS011;
    }
    check(nestedS011 == 1,
          "nested part: an outer let read inside two uses of an inner part emits one S011");
    QStringList nestedScopes;
    for (const QJsonValue& sv : nestedVal.value(QStringLiteral("plans")).toArray().first().toObject()
             .value(QStringLiteral("chain")).toArray()) {
        const QJsonObject step = sv.toObject();
        if (step.value(QStringLiteral("op")).toString() == QStringLiteral("synth.media")) {
            nestedScopes.append(step.value(QStringLiteral("idScope")).toString());
        }
    }
    check(nestedScopes == QStringList({QStringLiteral("a/m1"), QString()}),
          "nested part: only the first read of the outer let carries the use scope");

    const QString overrideNestedSrc = QStringLiteral(
        "search synth, mixer\n"
        "part inner {\n"
        "  let x = media(_id: \"own\")\n"
        "  .blendMode(blendTex: x)\n"
        "}\n"
        "part outer {\n"
        "  let g = media(_id: \"photo\")\n"
        "  noise().use(inner, _id: \"m1\", x: g).use(inner, _id: \"m2\", x: g)\n"
        "}\n"
        "noise().use(outer, _id: \"a\").write(o0)\n"
        "render(o0)\n");
    const QJsonObject overrideNestedVal = compileValidate(overrideNestedSrc, reg);
    int overrideNestedS011 = 0;
    for (const QJsonValue& dv : overrideNestedVal.value(QStringLiteral("diagnostics")).toArray()) {
        if (dv.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S011")) ++overrideNestedS011;
    }
    check(overrideNestedS011 == 1,
          "nested part: a let value passed as the inner use's argument emits one S011 when read twice");

    // Each use of a part marks the let again: the per-use origin is recorded
    // for the scope of that use, so a second use repeats the S011.
    const QString reusedSrc = QStringLiteral(
        "search synth, mixer\n"
        "part p {\n"
        "  let g = media(_id: \"photo\")\n"
        "  noise().blendMode(blendTex: g).blendMode(blendTex: g)\n"
        "}\n"
        "noise().use(p, _id: \"a\").use(p, _id: \"b\").write(o0)\n"
        "render(o0)\n");
    const QJsonObject reusedVal = compileValidate(reusedSrc, reg);
    int reusedS011 = 0;
    for (const QJsonValue& dv : reusedVal.value(QStringLiteral("diagnostics")).toArray()) {
        if (dv.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S011")) ++reusedS011;
    }
    check(reusedS011 == 2, "part let: a second use of the part emits its own S011");

    const QString reusedNestedSrc = QStringLiteral(
        "search synth, mixer\n"
        "part inner {\n"
        "  let x = media(_id: \"own\")\n"
        "  .blendMode(blendTex: x)\n"
        "}\n"
        "part outer {\n"
        "  let g = media(_id: \"photo\")\n"
        "  noise().use(inner, _id: \"m1\", x: g).use(inner, _id: \"m2\", x: g)\n"
        "}\n"
        "noise().use(outer, _id: \"a\").use(outer, _id: \"b\").write(o0)\n"
        "render(o0)\n");
    const QJsonObject reusedNestedVal = compileValidate(reusedNestedSrc, reg);
    int reusedNestedS011 = 0;
    for (const QJsonValue& dv : reusedNestedVal.value(QStringLiteral("diagnostics")).toArray()) {
        if (dv.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S011")) ++reusedNestedS011;
    }
    check(reusedNestedS011 == 2,
          "nested part: a second use of the outer part emits its own S011 for the outer let");

    // write() names a surface, not a chain element, so its _id: does not need
    // an _id: on the enclosing use (reference rejectValueId).
    const QString writeIdSrc = QStringLiteral(
        "search synth, mixer\n"
        "part p {\n"
        "  noise().write(o0, _id: \"w\")\n"
        "}\n"
        "use(p)\n"
        "render(o0)\n");
    check(compileValidate(writeIdSrc, reg).value(QStringLiteral("diagnostics")).toArray().isEmpty(),
          "part: an _id: on write() inside an unnamed use draws no S001");

    const QString invalidIdSrc = QStringLiteral(
        "search synth, mixer\n"
        "part p {\n"
        "  .blendMode(blendTex: media(_id: 123))\n"
        "}\n"
        "noise().use(p).write(o0)\n"
        "render(o0)\n");
    int invalidS001 = 0;
    for (const QJsonValue& dv : compileValidate(invalidIdSrc, reg)
             .value(QStringLiteral("diagnostics")).toArray()) {
        if (dv.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S001")) ++invalidS001;
    }
    check(invalidS001 == 2,
          "part: an invalid _id: inside an unnamed use reports the literal and the unnamed use");
}

void testLegacy1xUserEffectOverlay(const nm::EffectRegistry& baseReg) {
    nm::EffectRegistry callerReg = baseReg;
    const QByteArray userDef = R"({
      "format": "noisemaker-portable-effect",
      "version": 2,
      "name": "CustomTint",
      "namespace": "user",
      "func": "customTint",
      "globals": {
        "mode": { "type": "int", "default": 0, "choices": { "warm": 0, "cool": 1 }, "uniform": "mode" }
      },
      "passes": [
        { "name": "tint", "program": "tint", "inputs": { "inputTex": "inputTex" }, "outputs": { "fragColor": "outputTex" } }
      ]
    })";
    callerReg.registerEffectJson(userDef);

    const auto store = nm::Legacy1xStore::cachedFor(baseReg.dataRoot());
    check(store != nullptr, "legacy_1x store available for user overlay test");

    const struct { const char* pragma; const char* edition; } cases[] = {
        {"1", "1.5.48"},
        {"1.0", "1.0.359"},
        {"1.0.353", "1.0.353"},
    };
    for (const auto& tc : cases) {
        const QString src = QStringLiteral("search synth, user\nshaders %1\nnoise().customTint(mode: cool).write(o0)\nrender(o0)\n")
            .arg(QString::fromLatin1(tc.pragma));
        const nm::Graph g = nm::compileGraph(src, callerReg);
        check(g.isLegacy1x() && g.shadersEdition == QString::fromLatin1(tc.edition),
              "user.* Portable effect compiles under legacy 1.x pragma precision");
        bool sawUserPass = false;
        for (const nm::Pass& p : g.passes) {
            if (p.effectNamespace == QStringLiteral("user") && p.func == QStringLiteral("customTint")) {
                sawUserPass = true;
            }
        }
        check(sawUserPass, "legacy 1.x graph retains overlaid user.customTint pass");
        check(!store->registryFor(QString::fromLatin1(tc.edition)).hasEffect(QStringLiteral("user.customTint")),
              "cached immutable legacy 1.x registry is never mutated by caller user.* overlay");
    }
    check(!baseReg.hasEffect(QStringLiteral("user.customTint")),
          "base registry is never mutated by caller user.* overlay");
}

} // namespace

int main() {
    nm::EffectRegistry reg;
    reg.loadAll(nm::EffectRegistry::defaultDataRoot());

    testSharedHashAndIncludes();
    testMigrationDirective(reg);
    testShadersPragma(reg);
    testFrameIntegers(reg);
    testDefaultView();
    testSimulation();
    testDiscreteIntegerCoercion(reg);
    testElementIdAndCooperatingGroups(reg);
    testInlineSolidAfterVolume(reg);
    testInlineStartersAndParticleForwarding();
    testPortableAdmission();
    testEmitterStateSizePreservation(reg);
    testKeyedExternalTextures(reg);
    testPartUseScopedMediaIds(reg);
    testPartLetScopedIds(reg);
    testLegacy1xUserEffectOverlay(reg);

    if (g_failures > 0) {
        std::cerr << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "test_contracts_2x: ALL PASS\n";
    return 0;
}
