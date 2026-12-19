// Unit tests for nm::expand (qt/noisemaker/compiler/expander.{h,cpp}) and
// nm::compileGraphJson (dsl_compiler.{h,cpp}). Plain assert-style checks,
// no test framework dependency (matches test_lexer.cpp/test_registry.cpp
// convention).
//
// Every non-obvious numeric fixture here was ground-truthed against the
// live reference oracle (NM_REFERENCE_ROOT=... node tools/dump-expand.mjs
// qt/noisemaker/effects <probe>.dsl) BEFORE being hard-coded — see task
// report "TDD RED/GREEN evidence" for the exact probe commands and their
// raw output. In particular the define-SORT-ORDER test (classicNoisedeck/
// noise.json) empirically DISPROVES the task brief's own claim that
// defines are "sorted by define name" — the live oracle's program suffix
// is `__COLOR_MODE_6__LOOP_OFFSET_300__METRIC_0__REFRACT_MODE_2__NOISE_TYPE_10`,
// i.e. REFRACT_MODE before NOISE_TYPE, which is the GLOBAL-name order
// (colorMode<loopOffset<metric<refractMode<type), not the define-name
// order (which would put NOISE_TYPE before REFRACT_MODE). See expander.h's
// file header for the full analysis.
//
// RED (before dim.cpp/resources.cpp/expander.cpp/dsl_compiler.cpp
// existed): this binary failed to link ("undefined symbols: nm::expand,
// nm::compileGraphJson, ..."). GREEN: all checks below print PASS and the
// process exits 0.

#include "../noisemaker/compiler/dsl_compiler.h"
#include "../noisemaker/compiler/effect_registry.h"
#include "../noisemaker/compiler/expander.h"
#include "../noisemaker/compiler/lexer.h"
#include "../noisemaker/compiler/parser.h"
#include "../noisemaker/compiler/validator.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QTemporaryDir>

#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace {

int g_failures = 0;

void check(bool condition, const char* description) {
    if (condition) {
        std::printf("PASS: %s\n", description);
    } else {
        std::printf("FAIL: %s\n", description);
        ++g_failures;
    }
}

bool numEq(double a, double b) { return std::fabs(a - b) <= 1e-9 * std::max(1.0, std::max(std::fabs(a), std::fabs(b))); }

nm::EffectRegistry& registry() {
    static nm::EffectRegistry reg;
    static bool loaded = false;
    if (!loaded) {
        reg.loadAll(nm::EffectRegistry::defaultDataRoot());
        loaded = true;
    }
    return reg;
}

nm::ExpandResult expandSrc(const QString& src) {
    const QJsonArray tokens = nm::lex(src);
    // The production pipeline parses with the private keys kept (statement
    // order of lets); mirror it so tests exercise the same pipeline shape.
    const QJsonObject ast = nm::parseKeepingPrivateKeys(tokens);
    const QJsonObject validated = nm::validate(ast, registry());
    return nm::expand(validated, registry());
}

const nm::ExpandedPass* findPass(const nm::ExpandResult& r, const QString& idSuffix) {
    for (const nm::ExpandedPass& p : r.passes) {
        if (p.id.endsWith(idSuffix)) return &p;
    }
    return nullptr;
}

QString findInput(const nm::ExpandedPass& pass, const QString& uniformName) {
    for (const auto& kv : pass.inputs) {
        if (kv.first == uniformName) return kv.second;
    }
    return QString();
}

QString findOutput(const nm::ExpandedPass& pass, const QString& attachment) {
    for (const auto& kv : pass.outputs) {
        if (kv.first == attachment) return kv.second;
    }
    return QString();
}

// All effect passes of one effect function, in expansion order.
QVector<const nm::ExpandedPass*> passesOf(const nm::ExpandResult& r, const QString& effectFunc) {
    QVector<const nm::ExpandedPass*> out;
    for (const nm::ExpandedPass& p : r.passes) {
        if (p.effectFunc.toString() == effectFunc) out.append(&p);
    }
    return out;
}

// GAP-059 (reference cf95f49c): each stateful effect instance in a chain gets
// its own private state texture and sizing parameter; deliberately shared
// globals (the loop accumulator, mesh buffers) and read-only external uploads
// keep the chain scope, and single instances keep their legacy IDs.
// Ground-truthed against the live reference oracle
// (NM_REFERENCE_ROOT=... node tools/dump-expand.mjs) at cf95f49c.
void testStatefulInstances() {
    // Two reactionDiffusion instances in one chain: independent state and zoom.
    {
        const QString src = QStringLiteral("search synth, mixer\n"
            "reactionDiffusion(zoom: x4).blendMode(tex: reactionDiffusion(zoom: x16)).write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "stateful instances: two reactionDiffusion instances compile");
        check(r.textureSpecs.contains(QStringLiteral("global_rd_state_chain_0"))
                  && r.textureSpecs.contains(QStringLiteral("global_rd_state_chain_0_node_1")),
              "stateful instances: the first reactionDiffusion keeps the legacy chain-scoped state id, "
              "the second gets a node-suffixed one");
        const QJsonObject firstSpec = r.textureSpecs.value(QStringLiteral("global_rd_state_chain_0")).toObject();
        const QJsonObject secondSpec = r.textureSpecs.value(QStringLiteral("global_rd_state_chain_0_node_1")).toObject();
        check(firstSpec.value(QStringLiteral("width")).toObject().value(QStringLiteral("screenDivide")).toString()
                  == QStringLiteral("zoom_chain_0"),
              "stateful instances: the first instance's state width keeps the chain-scoped zoom param");
        check(secondSpec.value(QStringLiteral("width")).toObject().value(QStringLiteral("screenDivide")).toString()
                  == QStringLiteral("zoom_chain_0_node_1"),
              "stateful instances: the second instance's state width claims its own zoom param");
        const QVector<const nm::ExpandedPass*> rd = passesOf(r, QStringLiteral("reactionDiffusion"));
        check(rd.size() == 4, "stateful instances: both reactionDiffusion instances expanded");
        if (rd.size() == 4) {
            bool sized = true;
            for (const nm::ExpandedPass* p : rd) {
                const QString scoped = p->scopedParams.value(QStringLiteral("zoom")).toString();
                const bool first = p->nodeId.toString() == QStringLiteral("node_0");
                sized = sized && scoped == (first ? QStringLiteral("zoom_chain_0")
                                                  : QStringLiteral("zoom_chain_0_node_1"))
                    && p->uniforms.value(scoped).toDouble() == (first ? 4.0 : 16.0);
            }
            check(sized, "stateful instances: each instance's passes read their own zoom "
                         "(4 for the first, 16 for the second)");
        }
    }

    // Two watercolor instances: independent ping-pong state.
    {
        const QString src = QStringLiteral("search synth, filter\n"
            "perlin().watercolor().watercolor().write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "stateful instances: two watercolor instances compile");
        check(r.textureSpecs.contains(QStringLiteral("global_wc_state_chain_0"))
                  && r.textureSpecs.contains(QStringLiteral("global_wc_state_chain_0_node_2")),
              "stateful instances: watercolor instances keep distinct ping-pong state textures");
    }

    // Different stateful effects in one chain: each sizes from its own zoom;
    // the first claimant keeps the chain-scoped param name.
    {
        const QString src = QStringLiteral("search synth, mixer\n"
            "reactionDiffusion(zoom: x4).blendMode(tex: cellularAutomata(zoom: x16)).write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "stateful instances: reactionDiffusion + cellularAutomata compile");
        check(r.textureSpecs.contains(QStringLiteral("global_rd_state_chain_0"))
                  && r.textureSpecs.contains(QStringLiteral("global_ca_state_chain_0")),
              "stateful instances: distinct stateful effects keep their chain-scoped state ids");
        const QString rdParam = r.textureSpecs.value(QStringLiteral("global_rd_state_chain_0")).toObject()
            .value(QStringLiteral("width")).toObject().value(QStringLiteral("screenDivide")).toString();
        const QString caParam = r.textureSpecs.value(QStringLiteral("global_ca_state_chain_0")).toObject()
            .value(QStringLiteral("width")).toObject().value(QStringLiteral("screenDivide")).toString();
        check(rdParam == QStringLiteral("zoom_chain_0") && caParam == QStringLiteral("zoom_chain_0_node_1")
                  && rdParam != caParam,
              "stateful instances: the second stateful effect claims its own zoom param");
    }

    // loopBegin/loopEnd cooperate on one accumulator even when repeated.
    {
        const QString src = QStringLiteral("search synth, filter, render\n"
            "noise(seed: 1).loopBegin().loopEnd().loopBegin().loopEnd().write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "stateful instances: repeated loopBegin/loopEnd compile");
        bool shared = true;
        for (const nm::ExpandedPass& p : r.passes) {
            if (p.effectFunc.toString() == QStringLiteral("loopBegin")) {
                shared = shared && findInput(p, QStringLiteral("accumTex")) == QStringLiteral("global_accum_chain_0");
            }
            if (p.effectFunc.toString() == QStringLiteral("loopEnd")
                    && findOutput(p, QStringLiteral("fragColor")).startsWith(QStringLiteral("global_"))) {
                shared = shared && findOutput(p, QStringLiteral("fragColor")) == QStringLiteral("global_accum_chain_0");
            }
        }
        check(shared, "stateful instances: repeated loop pairs share the chain-scoped accumulator");
    }

    // meshRender instances share the loader's mesh buffers.
    {
        const QString src = QStringLiteral("search render\n"
            "meshLoader().meshRender().meshRender().write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "stateful instances: loader plus two meshRender instances compile");
        const QVector<const nm::ExpandedPass*> renderers = passesOf(r, QStringLiteral("meshRender"));
        bool shared = true;
        int meshBound = 0;
        for (const nm::ExpandedPass* p : renderers) {
            if (findInput(*p, QStringLiteral("meshPositions")).isEmpty()) continue;
            ++meshBound;
            shared = shared
                && findInput(*p, QStringLiteral("meshPositions")) == QStringLiteral("global_mesh0_positions_chain_0")
                && findInput(*p, QStringLiteral("meshNormals")) == QStringLiteral("global_mesh0_normals_chain_0");
        }
        check(shared && meshBound == 2,
              "stateful instances: both meshRender instances bind the loader's chain-scoped mesh buffers");
    }

    // A loader in another chain keeps the shared buffers chain-scoped too.
    {
        const QString src = QStringLiteral("search render\n"
            "meshLoader().write(o0)\nread(o0).meshRender().meshRender().write(o1)\nrender(o1)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "stateful instances: cross-chain loader plus meshRender instances compile");
        const QVector<const nm::ExpandedPass*> renderers = passesOf(r, QStringLiteral("meshRender"));
        bool shared = true;
        int meshBound = 0;
        for (const nm::ExpandedPass* p : renderers) {
            if (findInput(*p, QStringLiteral("meshPositions")).isEmpty()) continue;
            ++meshBound;
            shared = shared
                && findInput(*p, QStringLiteral("meshPositions")) == QStringLiteral("global_mesh0_positions_chain_1")
                && findInput(*p, QStringLiteral("meshNormals")) == QStringLiteral("global_mesh0_normals_chain_1");
        }
        check(shared && meshBound == 2,
              "stateful instances: cross-chain meshRender instances keep the loader's chain-scoped buffers");
    }

    // Single instances in a later plan retain their existing texture IDs.
    {
        const QString src = QStringLiteral("search synth, filter\n"
            "noise(seed: 1).write(o0)\nreactionDiffusion(zoom: x4).watercolor().write(o1)\nrender(o1)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "stateful instances: single instances in a second plan compile");
        check(r.textureSpecs.contains(QStringLiteral("global_rd_state_chain_1"))
                  && r.textureSpecs.contains(QStringLiteral("global_wc_state_chain_1")),
              "stateful instances: single instances keep their legacy chain-scoped IDs");
    }
}

void testOptionalSurfaces() {
    const QJsonObject globals = registry().getEffect(QStringLiteral("points.heightGrid"))
                                    .value(QStringLiteral("globals")).toObject();
    for (const QString& parameter : QStringList{QStringLiteral("heightTex"), QStringLiteral("diffuseTex")}) {
        const QJsonObject spec = globals.value(parameter).toObject();
        check(spec.value(QStringLiteral("type")).toString() == QStringLiteral("surface")
                  && spec.value(QStringLiteral("default")).toString() == QStringLiteral("inputTex"),
              qPrintable(QStringLiteral("heightGrid.") + parameter + QStringLiteral(": optional surface defaults to the chained input")));
    }
    for (int mode = 0; mode < 3; ++mode) {
        const QString args = mode == 0 ? QString() : QStringLiteral("heightTex: ")
            + (mode == 1 ? QStringLiteral("none") : QStringLiteral("read(o1)"));
        const QString source = QStringLiteral("search synth, render, points\n"
            "solid(color: #ff0000).write(o1)\n"
            "solid(color: #00ff00).pointsEmit(stateSize: x64).heightGrid(")
            + args + QStringLiteral(").write(o0)\nrender(o0)\n");
        try {
            const nm::ExpandResult r = expandSrc(source);
            const nm::ExpandedPass* agent = nullptr;
            for (const auto& pass : r.passes) {
                if (pass.effectFunc.toString() == QStringLiteral("heightGrid")
                        && !findOutput(pass, QStringLiteral("outRGBA")).isEmpty()) {
                    agent = &pass;
                    break;
                }
            }
            check(r.errors.isEmpty() && agent != nullptr,
                  qPrintable(QStringLiteral("heightGrid: particle source compiles")));
            if (!agent) continue;
            const QString height = findInput(*agent, QStringLiteral("heightTex"));
            const QString diffuse = findInput(*agent, QStringLiteral("diffuseTex"));
            check(diffuse == QStringLiteral("node_3_out"),
                  qPrintable(QStringLiteral("heightGrid.diffuseTex: omitted surface keeps the chained fallback")));
            if (mode == 0) {
                check(height == QStringLiteral("node_3_out"),
                      qPrintable(QStringLiteral("heightGrid.heightTex: omitted surface keeps the chained fallback")));
            } else if (mode == 1) {
                check(height == QStringLiteral("none"),
                      qPrintable(QStringLiteral("heightGrid.heightTex: explicit none binds no texture")));
            } else {
                check(height == QStringLiteral("global_o1"),
                      qPrintable(QStringLiteral("heightGrid.heightTex: selected surface is independent")));
            }
        } catch (const std::exception& error) {
            std::printf("heightGrid source error: %s\n", error.what());
            check(false, qPrintable(QStringLiteral("heightGrid: particle source compiles")));
        }
    }
}

void testParticleInputs317() {
    const QStringList effects = {QStringLiteral("attractor"), QStringLiteral("buddhabrot"),
        QStringLiteral("dla"), QStringLiteral("flock"), QStringLiteral("flow"),
        QStringLiteral("hydraulic"), QStringLiteral("lenia"), QStringLiteral("life"),
        QStringLiteral("physarum"), QStringLiteral("physical")};
    const QMap<QString, QString> fields = {{QStringLiteral("dla"), QStringLiteral("heightTex")},
        {QStringLiteral("flow"), QStringLiteral("heightTex")},
        {QStringLiteral("hydraulic"), QStringLiteral("heightTex")},
        {QStringLiteral("physarum"), QStringLiteral("heightTex")}};
    for (const QString& effect : effects) {
        const QJsonObject globals = registry().getEffect(QStringLiteral("points.") + effect)
                                        .value(QStringLiteral("globals")).toObject();
        const QStringList parameters = fields.contains(effect)
            ? QStringList{QStringLiteral("diffuseTex"), fields.value(effect)}
            : QStringList{QStringLiteral("diffuseTex")};
        for (const QString& parameter : parameters) {
            const QString flag = parameter == QStringLiteral("diffuseTex")
                ? QStringLiteral("diffuseActive") : QStringLiteral("fieldActive");
            const QJsonObject spec = globals.value(parameter).toObject();
            check(spec.value(QStringLiteral("type")).toString() == QStringLiteral("surface")
                      && spec.value(QStringLiteral("default")).toString() == QStringLiteral("none")
                      && spec.value(QStringLiteral("colorModeUniform")).toString() == flag,
                  qPrintable(effect + QLatin1Char('.') + parameter + QStringLiteral(": optional surface defaults to none")));
            for (int mode = 0; mode < 3; ++mode) {
                const QString args = mode == 0 ? QString() : parameter + QStringLiteral(": ")
                    + (mode == 1 ? QStringLiteral("none") : QStringLiteral("read(o1)"));
                const QString source = QStringLiteral("search synth, render, points\n"
                    "solid(color: #ff0000).write(o1)\n"
                    "solid(color: #00ff00).pointsEmit(stateSize: x64).")
                    + effect + QLatin1Char('(') + args + QStringLiteral(").write(o0)\nrender(o0)\n");
                try {
                    const nm::ExpandResult r = expandSrc(source);
                    const nm::ExpandedPass* agent = nullptr;
                    for (const auto& pass : r.passes) {
                        if (pass.effectFunc.toString() == effect && !findOutput(pass, QStringLiteral("outRGBA")).isEmpty()) {
                            agent = &pass;
                            break;
                        }
                    }
                    check(r.errors.isEmpty() && agent != nullptr,
                          qPrintable(effect + QStringLiteral(": particle source compiles")));
                    if (!agent) continue;
                    check(agent->uniforms.contains(flag) && agent->uniforms.value(flag).toInt() == (mode == 2 ? 1 : 0),
                          qPrintable(effect + QLatin1Char('.') + parameter + QStringLiteral(": omitted/none/selected activation")));
                    if (mode == 2) {
                        check(findInput(*agent, parameter) == QStringLiteral("global_o1"),
                              qPrintable(effect + QLatin1Char('.') + parameter + QStringLiteral(": selected surface is independent")));
                    }
                    if (parameter != QStringLiteral("diffuseTex")) {
                        check(findInput(*agent, QStringLiteral("inputTex")) == QStringLiteral("node_3_out"),
                              qPrintable(effect + QStringLiteral(": movement keeps the chained fallback")));
                    }
                } catch (const std::exception& error) {
                    std::printf("particle source error: %s\n", error.what());
                    check(false, qPrintable(effect + QStringLiteral(": particle source compiles")));
                }
            }
        }
    }
}

void testStorageTextures() {
    QFile corpusFile(QStringLiteral("parity/storage-texture-corpus.json"));
    check(corpusFile.open(QIODevice::ReadOnly), "storage textures: oracle corpus opens");
    const QJsonObject corpus = QJsonDocument::fromJson(corpusFile.readAll()).object();
    const QJsonArray cases = corpus.value(QStringLiteral("cases")).toArray();
    check(!cases.isEmpty(), "storage textures: oracle corpus contains cases");
    for (const QJsonValue& caseValue : cases) {
        const QJsonObject item = caseValue.toObject();
        const QString label = item.value(QStringLiteral("id")).toString();
        QTemporaryDir root;
        check(root.isValid() && QDir(root.path()).mkpath(QStringLiteral("effects/synth")),
              "storage textures: registry directory created");
        for (const QJsonValue& definition : {item.value(QStringLiteral("definition")), corpus.value(QStringLiteral("follower"))}) {
            const QJsonObject def = definition.toObject();
            QFile file(root.path() + QStringLiteral("/effects/synth/") + def.value(QStringLiteral("func")).toString() + QStringLiteral(".json"));
            const QByteArray bytes = QJsonDocument(def).toJson();
            check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(),
                  "storage textures: synthetic definition written");
        }
        nm::EffectRegistry reg;
        reg.loadAll(root.path());
        const QString source = item.value(QStringLiteral("source")).toString();
        QJsonObject validated = nm::validate(nm::parse(nm::lex(source)), reg);
        if (item.contains(QStringLiteral("finalWrite"))) {
            QJsonArray plans = validated.value(QStringLiteral("plans")).toArray();
            QJsonObject plan = plans.at(0).toObject();
            QJsonArray chain = plan.value(QStringLiteral("chain")).toArray();
            chain.removeLast();
            plan.insert(QStringLiteral("chain"), chain);
            plan.insert(QStringLiteral("write"), item.value(QStringLiteral("finalWrite")));
            plan.insert(QStringLiteral("final"), chain.last().toObject().value(QStringLiteral("temp")));
            plans[0] = plan;
            validated.insert(QStringLiteral("plans"), plans);
            validated.insert(QStringLiteral("render"), QJsonValue(QJsonValue::Null));
        }
        nm::ExpandResult result;
        try {
            result = nm::expand(validated, reg);
        } catch (const std::exception& error) {
            check(item.value(QStringLiteral("error")).toString() == QString::fromUtf8(error.what()),
                  qPrintable(label + QStringLiteral(": rejection matches reference")));
            continue;
        }
        check(!item.contains(QStringLiteral("error")), qPrintable(label + QStringLiteral(": invalid targets are rejected")));
        if (item.contains(QStringLiteral("error"))) continue;
        QJsonArray passes;
        for (const nm::ExpandedPass& pass : result.passes) passes.append(nm::toRawPassJson(pass));
        const QJsonObject expected = item.value(QStringLiteral("expected")).toObject();
        check(result.errors.isEmpty(), qPrintable(label + QStringLiteral(": no expansion errors")));
        check(passes == expected.value(QStringLiteral("passes")).toArray(), qPrintable(label + QStringLiteral(": raw passes match reference")));
        check(result.textureSpecs == expected.value(QStringLiteral("textureSpecs")).toObject(), qPrintable(label + QStringLiteral(": effect texture specs match reference")));
        check(result.renderSurface == expected.value(QStringLiteral("renderSurface")).toString(), qPrintable(label + QStringLiteral(": render surface matches reference")));
        if (item.contains(QStringLiteral("textures"))) {
            const QJsonObject graph = nm::compileGraphJson(source, reg);
            check(graph.value(QStringLiteral("textures")) == item.value(QStringLiteral("textures")),
                  qPrintable(label + QStringLiteral(": allocated texture specs match reference")));
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    testOptionalSurfaces();
    testParticleInputs317();
    testStatefulInstances();
    testStorageTextures();
    // ======================================================================
    // Define collection + SORT ORDER (reference/03 §4.5; expander.h file
    // header "PARITY-CRITICAL DEVIATION FROM THE TASK BRIEF").
    // Oracle probe: `search classicNoisedeck\nnoise().write(o0)\nrender(o0)`
    // ======================================================================
    {
        const QString src = QStringLiteral("search classicNoisedeck\nnoise().write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "classicNoisedeck.noise(): no expand errors");
        const nm::ExpandedPass* p0 = findPass(r, QStringLiteral("_pass_0"));
        check(p0 != nullptr, "classicNoisedeck.noise(): effect pass 0 exists");
        if (p0) {
            check(p0->program == QStringLiteral("node_0_noise__COLOR_MODE_6__LOOP_OFFSET_300__METRIC_0__REFRACT_MODE_2__NOISE_TYPE_10"),
                  "define suffix is sorted by GLOBAL name (colorMode<loopOffset<metric<refractMode<type), "
                  "NOT by define name (which would put NOISE_TYPE before REFRACT_MODE) -- oracle-verified");
            check(p0->uniforms.value(QStringLiteral("type")).toDouble() == 10.0,
                  "RAW pass.uniforms still carries 'type' (validator pre-fills step.args with EVERY "
                  "global's default, so the args-processing loop always sees it) -- only the "
                  "orchestrator's normalize step promotes/removes it");
        }
    }

    // ======================================================================
    // Define-vs-uniform routing (brief Step 1's named test): synth.noise
    // NOISE_TYPE (define, no .uniform) vs colorMode (choices+.uniform,
    // stays a runtime uniform, no .define). Oracle probe:
    // `search synth\nnoise(type: simplex, colorMode: mono).write(o0)\nrender(o0)`
    // ======================================================================
    {
        const QString src = QStringLiteral("search synth\nnoise(type: simplex, colorMode: mono).write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "synth.noise(type:simplex,colorMode:mono): no expand errors");
        const nm::ExpandedPass* p0 = findPass(r, QStringLiteral("_pass_0"));
        check(p0 != nullptr, "synth.noise: effect pass 0 exists");
        if (p0) {
            check(p0->program == QStringLiteral("node_0_noise__LOOP_OFFSET_300__NOISE_TYPE_10"),
                  "synth.noise program suffix: only NOISE_TYPE/LOOP_OFFSET (define-carrying globals) "
                  "contribute, colorMode does NOT (it has no .define)");
            check(p0->uniforms.value(QStringLiteral("type")).toDouble() == 10.0,
                  "raw pass.uniforms['type'] == 10 (simplex) -- present pre-normalization");
            check(p0->uniforms.value(QStringLiteral("colorMode")).toDouble() == 0.0,
                  "raw pass.uniforms['colorMode'] == 0 (mono) -- a genuine runtime uniform, "
                  "resolved via its OWN choices, never define-suffix-relevant");
        }

        // End-to-end through the orchestrator's normalize (dsl_compiler.cpp):
        // 'type'/'loopOffset' must be PROMOTED OUT of uniforms into defines
        // (by GLOBAL key, per export-graph.mjs normalizePass); 'colorMode'
        // must REMAIN a plain runtime uniform (no matching defineMap entry).
        try {
            const QJsonObject graph = nm::compileGraphJson(src, registry());
            const QJsonArray passes = graph.value(QStringLiteral("passes")).toArray();
            const QJsonObject effectPass = passes.at(0).toObject();
            const QJsonObject defines = effectPass.value(QStringLiteral("defines")).toObject();
            const QJsonObject uniforms = effectPass.value(QStringLiteral("uniforms")).toObject();
            check(defines.value(QStringLiteral("NOISE_TYPE")).toInt(-1) == 10,
                  "normalized graph: defines.NOISE_TYPE == 10 (promoted from uniforms.type)");
            check(defines.value(QStringLiteral("LOOP_OFFSET")).toInt(-1) == 300,
                  "normalized graph: defines.LOOP_OFFSET == 300 (default, promoted)");
            check(!uniforms.contains(QStringLiteral("type")), "normalized graph: uniforms no longer has 'type' (promoted away)");
            check(!uniforms.contains(QStringLiteral("loopOffset")), "normalized graph: uniforms no longer has 'loopOffset'");
            check(uniforms.contains(QStringLiteral("colorMode")) && uniforms.value(QStringLiteral("colorMode")).toDouble() == 0.0,
                  "normalized graph: uniforms.colorMode == 0 (mono) -- STAYS a runtime uniform, "
                  "never promoted (no defineMap entry for it)");
            check(!defines.contains(QStringLiteral("colorMode")) && !defines.contains(QStringLiteral("COLOR_MODE")),
                  "normalized graph: defines has no colorMode/COLOR_MODE entry (it isn't a define at all)");
        } catch (const std::exception& e) {
            check(false, (QStringLiteral("compileGraphJson threw: ") + e.what()).toUtf8().constData());
        }
    }

    // Numeric define promotion must preserve JSON's full number range. A
    // non-finite literal is rejected by the validator before promotion (S002
    // plus the parameter's own default), so LOOP_OFFSET keeps noise()'s 300
    // default and no non-finite value reaches a define from a number literal.
    {
        struct DefineCase {
            const char* expression;
            bool nullExpected;
            double numberExpected;
        };
        const DefineCase cases[] = {
            {"1 / 0", false, 300.0},
            {"-1 / 0", false, 300.0},
            {"0 / 0", false, 300.0},
            {"2147483648", false, 2147483648.0},
            {"-2147483649", false, -2147483649.0},
            {"300.75", false, 300.0},
            {"-300.75", false, -300.0},
        };
        for (const DefineCase& c : cases) {
            const QString src = QStringLiteral("search synth\nnoise(loopOffset: %1).write(o0)\nrender(o0)\n")
                                    .arg(QString::fromLatin1(c.expression));
            try {
                const QJsonObject graph = nm::compileGraphJson(src, registry());
                const QJsonObject effectPass = graph.value(QStringLiteral("passes")).toArray().at(0).toObject();
                const QJsonValue value = effectPass.value(QStringLiteral("defines")).toObject().value(QStringLiteral("LOOP_OFFSET"));
                const QByteArray label = QByteArray("define promotion for ") + c.expression;
                check(c.nullExpected ? value.isNull() : value.isDouble() && value.toDouble() == c.numberExpected,
                      label.constData());
            } catch (const std::exception& e) {
                const QByteArray label = QByteArray("define promotion threw for ") + c.expression + ": " + e.what();
                check(false, label.constData());
            }
        }
    }

    // ======================================================================
    // compileGraph failures carry what compiler.js throws: the code plus the
    // diagnostics (or expand errors), and what() is compiler.js
    // formatError's text. Expected strings were minted from the reference's
    // own formatError applied to compileGraph's throw (reference c9ee8a04).
    // ======================================================================
    {
        QString code;
        QString text;
        QJsonArray diagnostics;
        try {
            nm::compileGraphJson(QStringLiteral("search synth, filter\nnoise().write(o0)\nread(o0).blur().read(o1).write(o2)\n"
                                                "noise(octaves: [1, 2]).write(o3)\nnoise(seed: bogus).write(o4)\nrender(o0)\n"),
                                 registry());
        } catch (const nm::CompilationError& e) {
            code = e.code();
            text = QString::fromUtf8(e.what());
            diagnostics = e.diagnostics();
        }
        check(code == QStringLiteral("ERR_COMPILATION_FAILED"), "compile failure: code ERR_COMPILATION_FAILED");
        check(diagnostics.size() == 2 && diagnostics.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S001")
                  && diagnostics.at(1).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003"),
              "compile failure: carries the validate() diagnostics (S001, S003)");
        check(text == QStringLiteral("read() is a starter node and cannot be chained inline. Use standalone read() to start a "
                                     "new chain.: '[Read]' (line 3, col 17); Variable used before assignment: 'bogus'"),
              "compile failure: what() is the reference formatError text, with line and column");

        code.clear();
        text.clear();
        QJsonArray errors;
        try {
            nm::compileGraphJson(QStringLiteral("search synth\nlet x = 1\n"), registry());
        } catch (const nm::CompilationError& e) {
            code = e.code();
            text = QString::fromUtf8(e.what());
            errors = e.errors();
        }
        check(code == QStringLiteral("ERR_EXPANSION_FAILED") && errors.size() == 1,
              "expansion failure: code ERR_EXPANSION_FAILED with the expand() errors");
        check(text == QStringLiteral("No render surface specified and no write() found - add render(oN) or write(oN)"),
              "expansion failure: what() is the reference formatError text");
    }

    // ======================================================================
    // Palette expansion (reference/03 §7). classicNoisedeck.noise()'s
    // default `palette:2` (1-based) -> PALETTES[1] = fiveG. Distinctive
    // non-round floats rule out "still just the plain vec3 default"
    // (paletteOffset/Amp/Freq/Phase/Mode are ALSO independently-declared
    // vec3/int globals with their OWN, different, defaults).
    // ======================================================================
    {
        const QString src = QStringLiteral("search classicNoisedeck\nnoise().write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        const nm::ExpandedPass* p0 = findPass(r, QStringLiteral("_pass_0"));
        check(p0 != nullptr, "palette test: effect pass 0 exists");
        if (p0) {
            const QJsonArray amp = p0->uniforms.value(QStringLiteral("paletteAmp")).toArray();
            const QJsonArray phase = p0->uniforms.value(QStringLiteral("palettePhase")).toArray();
            check(amp.size() == 3 && numEq(amp.at(0).toDouble(), 0.56851584) && numEq(amp.at(1).toDouble(), 0.7740668)
                      && numEq(amp.at(2).toDouble(), 0.23485267),
                  "palette index 2 expands to fiveG's paletteAmp [.56851584,.7740668,.23485267] "
                  "(overwrites the plain vec3 default [.5,.5,.5])");
            check(phase.size() == 3 && numEq(phase.at(0).toDouble(), 0.727029) && numEq(phase.at(1).toDouble(), 0.08039695)
                      && numEq(phase.at(2).toDouble(), 0.10427457),
                  "palette index 2 expands to fiveG's palettePhase [.727029,.08039695,.10427457]");
            check(p0->uniforms.value(QStringLiteral("paletteMode")).toDouble() == 3.0,
                  "palette index 2 (fiveG) has classicNoisedeck mode 3 (rgb)");
        }

        // Reference palette-expansion.js expandPalette: a fractional index
        // expands to nothing, so the pass keeps the plain vec3 defaults
        // instead of truncating to palette 3 (afterimage).
        const nm::ExpandResult frac = expandSrc(
            QStringLiteral("search classicNoisedeck\nnoise(palette: 3.7).write(o0)\nrender(o0)\n"));
        const nm::ExpandedPass* f0 = findPass(frac, QStringLiteral("_pass_0"));
        check(f0 != nullptr, "palette test: fractional-index pass 0 exists");
        if (f0) {
            const QJsonArray amp = f0->uniforms.value(QStringLiteral("paletteAmp")).toArray();
            check(amp.size() == 3 && numEq(amp.at(0).toDouble(), 0.5) && numEq(amp.at(1).toDouble(), 0.5)
                      && numEq(amp.at(2).toDouble(), 0.5),
                  "palette index 3.7 expands to nothing (the vec3 default stays [.5,.5,.5])");
        }
    }

    // ======================================================================
    // Input-lane threading (2D chain) — noise().blur() must thread
    // noise's node output into blur's inputTex, not a bare placeholder.
    // ======================================================================
    {
        const QString src = QStringLiteral("search synth, filter\nnoise().blur().write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "noise().blur(): no expand errors");
        const nm::ExpandedPass* noisePass = findPass(r, QStringLiteral("node_0_pass_0"));
        const nm::ExpandedPass* blurPass = findPass(r, QStringLiteral("node_1_pass_0"));
        check(noisePass != nullptr && blurPass != nullptr, "noise().blur(): both effect passes exist");
        if (noisePass && blurPass) {
            const QString noiseOut = findOutput(*noisePass, QStringLiteral("fragColor"));
            const QString blurIn = findInput(*blurPass, QStringLiteral("inputTex"));
            check(!noiseOut.isEmpty() && noiseOut == QStringLiteral("node_0_out"),
                  "noise's fragColor output registers as node_0_out (not the last step -- write() "
                  "builtin follows, so no last-pass-to-surface fusion here)");
            check(!blurIn.isEmpty() && blurIn == noiseOut,
                  "blur's inputTex resolves to EXACTLY noise's output virtual texture id (2D lane threading)");
        }
    }

    // ======================================================================
    // Agent-lane threading + texture spec expansion + scoped params
    // (reference/03 §6.1/§6.3). Oracle probe:
    // `search points, synth, render\nsolid().pointsEmit(stateSize: 128).physarum().pointsRender().write(o0)\nrender(o0)`
    // ======================================================================
    {
        const QString src = QStringLiteral(
            "search points, synth, render\nsolid().pointsEmit(stateSize: 128).physarum().pointsRender().write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "physarum agent chain: no expand errors");
        check(r.textureSpecs.contains(QStringLiteral("global_xyz_node_1")),
              "physarum agent chain: global_xyz scoped to its creating node (pointsEmit == node_1)");
        if (r.textureSpecs.contains(QStringLiteral("global_xyz_node_1"))) {
            const QJsonObject spec = r.textureSpecs.value(QStringLiteral("global_xyz_node_1")).toObject();
            const QJsonObject width = spec.value(QStringLiteral("width")).toObject();
            check(width.value(QStringLiteral("param")).toString() == QStringLiteral("stateSize_node_1"),
                  "global_xyz_node_1's width.param is scoped: 'stateSize' -> 'stateSize_node_1'");
            check(width.value(QStringLiteral("default")).toInt(-1) == 256,
                  "scoping rewrites ONLY the param name, not other DimSpec fields (default:256 preserved)");
            check(spec.value(QStringLiteral("format")).toString() == QStringLiteral("rgba32f"),
                  "global_xyz_node_1 format passes through unchanged (rgba32f)");
        }
        // Chain-scoped (non-particle) global texture: physarum's own pheromone trail.
        check(r.textureSpecs.contains(QStringLiteral("global_physarum_pheromone_chain_0")),
              "physarum's own global_physarum_pheromone texture is CHAIN-scoped (not particle-scoped: "
              "the name doesn't match the particle regex xyz|vel|rgba|points_trail|life_data)");
    }

    // ======================================================================
    // Compute metadata stays verbatim except for scoped storage targets.
    // Expected passes use the reference expander over the same definition
    // at 5596e69f, including pass-name propagation.
    // ======================================================================
    {
        static const char kDefinition[] = R"({
  "name": "Gpgpu", "namespace": "synth", "func": "gpgpu", "starter": true,
  "globals": {"speed": {"type": "float", "default": 1, "uniform": "speed", "min": 0, "max": 4}},
  "passes": [
    {"name": "simulate", "program": "sim", "inputs": {}, "outputs": {"outputBuffer": "outputTex"},
     "entryPoint": "simulate", "workgroups": [8, 8, 1], "storageBuffers": {"state": "stateBuf"},
     "storageTextures": {"outputTex": "outputTex"}},
    {"name": "main", "program": "sim", "inputs": {}, "outputs": {"color": "outputTex"}, "entryPoint": "main"}
  ],
  "textures": {}
})";
        static const char kReferencePasses[] = R"([
{"id":"node_0_pass_0","program":"node_0_sim","entryPoint":"simulate","workgroups":[8,8,1],"storageBuffers":{"state":"stateBuf"},"storageTextures":{"outputTex":"node_0_out"},"name":"simulate","inputs":{},"outputs":{"outputBuffer":"node_0_out"},"uniforms":{"speed":2},"effectKey":"synth.gpgpu","effectFunc":"gpgpu","effectNamespace":"synth","nodeId":"node_0","stepIndex":0,"uniformSpecs":{"speed":{"min":0,"max":4}}},
{"id":"node_0_pass_1","program":"node_0_sim","entryPoint":"main","name":"main","inputs":{},"outputs":{"color":"node_0_out"},"uniforms":{"speed":2},"effectKey":"synth.gpgpu","effectFunc":"gpgpu","effectNamespace":"synth","nodeId":"node_0","stepIndex":0,"uniformSpecs":{"speed":{"min":0,"max":4}}},
{"id":"node_1_write_blit","program":"blit","type":"render","inputs":{"src":"node_0_out"},"outputs":{"color":"global_o0"},"uniforms":{},"nodeId":"node_1","stepIndex":1}
])";
        QTemporaryDir root;
        const bool dirOk = root.isValid() && QDir(root.path()).mkpath(QStringLiteral("effects/synth"));
        QFile file(root.path() + QStringLiteral("/effects/synth/gpgpu.json"));
        const bool written = dirOk && file.open(QIODevice::WriteOnly)
                             && file.write(kDefinition) == static_cast<qint64>(sizeof(kDefinition) - 1);
        file.close();
        check(written, "compute fields: synthetic definition written");
        nm::EffectRegistry computeRegistry;
        computeRegistry.loadAll(root.path());
        const QJsonObject validated = nm::validate(
            nm::parse(nm::lex(QStringLiteral("search synth\ngpgpu(speed: 2).write(o0)\nrender(o0)\n"))), computeRegistry);
        const nm::ExpandResult r = nm::expand(validated, computeRegistry);
        const QJsonArray expected = QJsonDocument::fromJson(QByteArray(kReferencePasses)).array();
        QJsonArray actual;
        for (const nm::ExpandedPass& p : r.passes) actual.append(nm::toRawPassJson(p));
        check(r.errors.isEmpty(), "compute fields: no expand errors");
        check(actual == expected, "compute fields: raw passes equal the reference expander's, field for field");
    }

    // ======================================================================
    // Pass-field propagation (reference fa83eeabf): the reference
    // expander copies name/type/clear/viewport/samplerTypes onto each
    // expanded pass verbatim and omits them when unauthored. No catalog
    // definition declares them at the pinned reference, so this synthetic
    // definition stands in. Expected passes were minted by the reference
    // expander over the equivalent definition (node 26.5.1, reference
    // fa83eeabf, via tools/dump-expand.mjs).
    // ======================================================================
    {
        static const char kDefinition[] = R"({
  "name": "Pass Field Probe", "namespace": "synth", "func": "passFieldProbe", "starter": true,
  "globals": {"vol": {"type": "int", "default": 16, "uniform": "vol", "min": 1, "max": 64, "ui": {"label": "vol", "control": "slider"}}},
  "passes": [
    {"name": "probePass", "program": "probe", "type": "compute", "clear": true,
     "samplerTypes": {"src": "nearest"}, "viewport": {"x": 2, "y": 4, "w": 16, "h": 64},
     "inputs": {}, "outputs": {"color": "outputTex"}},
    {"name": "plain", "program": "probe", "inputs": {}, "outputs": {"color": "outputTex"}}
  ],
  "textures": {}
})";
        static const char kReferencePasses[] = R"([
{"id":"node_0_pass_0","program":"node_0_probe","name":"probePass","type":"compute","clear":true,"viewport":{"x":2,"y":4,"w":16,"h":64},"samplerTypes":{"src":"nearest"},"inputs":{},"outputs":{"color":"node_0_out"},"uniforms":{"vol":16},"effectKey":"synth.passFieldProbe","effectFunc":"passFieldProbe","effectNamespace":"synth","nodeId":"node_0","stepIndex":0,"uniformSpecs":{"vol":{"min":1,"max":64}}},
{"id":"node_0_pass_1","program":"node_0_probe","name":"plain","inputs":{},"outputs":{"color":"node_0_out"},"uniforms":{"vol":16},"effectKey":"synth.passFieldProbe","effectFunc":"passFieldProbe","effectNamespace":"synth","nodeId":"node_0","stepIndex":0,"uniformSpecs":{"vol":{"min":1,"max":64}}},
{"id":"node_1_write_blit","program":"blit","type":"render","inputs":{"src":"node_0_out"},"outputs":{"color":"global_o0"},"uniforms":{},"nodeId":"node_1","stepIndex":1}
])";
        QTemporaryDir root;
        const bool dirOk = root.isValid() && QDir(root.path()).mkpath(QStringLiteral("effects/synth"));
        QFile file(root.path() + QStringLiteral("/effects/synth/passFieldProbe.json"));
        const bool written = dirOk && file.open(QIODevice::WriteOnly)
                             && file.write(kDefinition) == static_cast<qint64>(sizeof(kDefinition) - 1);
        file.close();
        check(written, "pass fields: synthetic definition written");
        nm::EffectRegistry fieldsRegistry;
        fieldsRegistry.loadAll(root.path());
        const QJsonObject validated = nm::validate(
            nm::parse(nm::lex(QStringLiteral("search synth\npassFieldProbe().write(o0)\nrender(o0)\n"))), fieldsRegistry);
        const nm::ExpandResult r = nm::expand(validated, fieldsRegistry);
        const QJsonArray expected = QJsonDocument::fromJson(QByteArray(kReferencePasses)).array();
        QJsonArray actual;
        for (const nm::ExpandedPass& p : r.passes) actual.append(nm::toRawPassJson(p));
        check(r.errors.isEmpty(), "pass fields: no expand errors");
        check(actual == expected, "pass fields: raw passes equal the reference expander's, field for field");
    }

    // ======================================================================
    // Control flow: Reference 79c7f089 (GAP-010) — Branch/Break/Continue/
    // Return plans have no chain, so expand() reports an error per plan
    // ("The runtime does not yet execute control flow ('<keyword>')") and
    // compileGraph fails with ERR_EXPANSION_FAILED, instead of the raw
    // TypeError it raised before (oracle-gated by
    // parity/corpus/control_flow_*.dsl).
    // ======================================================================
    {
        const nm::ExpandResult r = expandSrc(QStringLiteral(
            "search synth\nnoise().write(o0)\nif (1) {\n  noise().write(o1)\n}\nrender(o0)\n"));
        check(r.errors.size() == 1
                  && r.errors.at(0).toObject().value(QStringLiteral("message")).toString()
                         == QStringLiteral("The runtime does not yet execute control flow ('if')"),
              "a Branch plan expands to one control-flow error naming the 'if' keyword");
        check(r.renderSurface == QStringLiteral("o0"), "the render directive still resolves under the expand error");
        check(r.passes.size() == 2, "the chain plan before the control flow still expands (2 passes)");
        const nm::ExpandResult ret = expandSrc(QStringLiteral(
            "search synth\nnoise().write(o0)\nreturn 3\nrender(o0)\n"));
        check(ret.errors.size() == 1
                  && ret.errors.at(0).toObject().value(QStringLiteral("message")).toString()
                         == QStringLiteral("The runtime does not yet execute control flow ('return')"),
              "a Return plan expands to the control-flow error naming the 'return' keyword");
    }

    // ======================================================================
    // Chained variable alias expansion
    // ======================================================================
    {
        const QString src = QStringLiteral(
            "search synth, filter\nlet eff = rotate(1, 0.1)\nnoise().eff().write(o0)\nrender(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "chained variable alias: no expand errors");
        check(r.passes.size() == 3, "chained variable alias: exactly 3 passes (noise + rotate + write blit)");
        const nm::ExpandedPass* noisePass = findPass(r, QStringLiteral("node_0_pass_0"));
        const nm::ExpandedPass* rotatePass = findPass(r, QStringLiteral("node_1_pass_0"));
        check(noisePass != nullptr && rotatePass != nullptr, "chained variable alias: both effect passes exist");
        const nm::ExpandedPass* writePass = findPass(r, QStringLiteral("node_2_write_blit"));
        check(writePass != nullptr, "chained variable alias: terminal write blit pass exists");
        if (writePass) {
            check(writePass->isBlit, "chained variable alias: terminal pass is blit");
            check(findInput(*writePass, QStringLiteral("src")) == QStringLiteral("node_1_out"),
                  "chained variable alias: blit reads node_1_out");
            check(findOutput(*writePass, QStringLiteral("color")) == QStringLiteral("global_o0"),
                  "chained variable alias: blit writes global_o0");
        }
    }

    // ======================================================================
    // Pass-level uniform aliases (reference bd773801 expander.js +
    // runtime/uniform-aliases.js): a pass definition that feeds a shader
    // uniform from a differently named global (`uniforms: { layoutMode:
    // "layout" }`) records `{ shaderUniform: globalName }` on the expanded
    // pass; a pass that maps a global under its own name (attrition) and
    // blit passes record nothing. The normalized graph JSON carries the
    // mapping through (null when empty) for the runtime.
    // ======================================================================
    {
        const QString src = QStringLiteral(
            "search synth, filter, render, points, mixer\n"
            "perlin().subchain(name: \"emit\", id: \"e1\") {\n"
            "  .pointsEmit(stateSize: x256)\n"
            "  .pointsRender()\n"
            "}\n"
            ".write(o0)\n"
            "render(o0)\n");
        const nm::ExpandResult r = expandSrc(src);
        check(r.errors.isEmpty(), "pointsEmit subchain: no expand errors");
        const nm::ExpandedPass* aliasPass = nullptr;
        const nm::ExpandedPass* selfPass = nullptr;
        for (const nm::ExpandedPass& p : r.passes) {
            if (p.isBlit) {
                check(p.uniformAliases.isEmpty(), "pointsEmit subchain: blit pass records no uniform aliases");
                continue;
            }
            if (p.uniforms.contains(QStringLiteral("layoutMode"))) aliasPass = &p;
            if (p.uniforms.contains(QStringLiteral("attrition"))) selfPass = &p;
        }
        check(aliasPass != nullptr && selfPass != nullptr,
              "pointsEmit subchain: the init pass (layoutMode) and the step pass (attrition) both exist");
        if (aliasPass) {
            check(aliasPass->uniformAliases.value(QStringLiteral("layoutMode")).toString() == QStringLiteral("layout"),
                  "the renamed init-pass uniform records uniformAliases { layoutMode: layout }");
            check(!aliasPass->uniformAliases.contains(QStringLiteral("attrition"))
                      && !aliasPass->uniformAliases.contains(QStringLiteral("resetState")),
                  "self-mapped pass uniforms record no alias entry");
        }
        if (selfPass) {
            check(selfPass->uniformAliases.isEmpty(),
                  "a pass whose uniforms all map globals under their own name records no aliases");
        }
        const QJsonObject graph = nm::compileGraphJson(src, registry());
        const QJsonArray graphPasses = graph.value(QStringLiteral("passes")).toArray();
        bool sawAliasField = false;
        for (const QJsonValue& pv : graphPasses) {
            const QJsonObject gp = pv.toObject();
            const QJsonValue ua = gp.value(QStringLiteral("uniformAliases"));
            if (gp.value(QStringLiteral("uniforms")).toObject().contains(QStringLiteral("layoutMode"))) {
                sawAliasField = ua.isObject()
                    && ua.toObject().value(QStringLiteral("layoutMode")).toString() == QStringLiteral("layout");
            } else {
                check(ua.isNull(), "graph JSON: a pass without aliases serializes uniformAliases null");
            }
        }
        check(sawAliasField, "graph JSON: the aliased pass serializes uniformAliases { layoutMode: layout }");
    }

    if (g_failures == 0) {
        std::printf("ALL PASS (test_expander)\n");
        return 0;
    }
    std::printf("%d FAILURE(S) (test_expander)\n", g_failures);
    return 1;
}
