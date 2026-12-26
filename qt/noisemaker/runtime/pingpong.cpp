#include "pingpong.h"
#include "graph_resources.h"
#include "surface.h"
#include <stdexcept>

#include <QRegularExpression>

namespace nm {

namespace {

const QString kGlobalPrefix = QStringLiteral("global_");

// texId -> bare name iff texId is a `global_`-prefixed reference; otherwise
// an empty (null) string. Mirrors the reference Pipeline.parseGlobalName /
// godot's own `t.begins_with("global_")` checks -- deliberately NOT the
// broader webgl2.js backend-level `parseGlobalName` (which also recognizes
// bare "globalFoo" camelCase), since every texId this port's graphs
// actually emit (export-graph.mjs, verified against real minted graphs
// for physarum/flow/pointsEmit/navierStokes) uses the `global_` underscore
// form exclusively, and godot -- the T5 brief's explicit structural
// cross-check for this exact rule -- matches that same narrower form
// throughout.
QString stripGlobalPrefix(const QString& texId) {
    return texId.startsWith(kGlobalPrefix) ? texId.mid(kGlobalPrefix.size()) : QString();
}

QString physicalKeyA(const QString& bareName) {
    return kGlobalPrefix + bareName + QStringLiteral("#a");
}

QString physicalKeyB(const QString& bareName) {
    return kGlobalPrefix + bareName + QStringLiteral("#b");
}

} // namespace

QSet<QString> detail::graphSurfaceKeys(const Graph& graph) {
    const auto hazards = computeHazardSurfaces(graph);
    QSet<QString> keys;
    const auto add = [&](const QString& id) {
        static const QRegularExpression mesh(QStringLiteral("^global_mesh\\d+_(positions|normals|uvs)$"));
        if (id.isEmpty() || id == QStringLiteral("none") || mesh.match(id).hasMatch()) return;
        const auto bare = stripGlobalPrefix(id);
        if (hazards.contains(bare)) {
            keys.insert(physicalKeyA(bare));
            keys.insert(physicalKeyB(bare));
        } else {
            keys.insert(id);
        }
    };
    for (auto it = graph.textures.cbegin(); it != graph.textures.cend(); ++it) add(it.key());
    for (int i = 0; i < 8; ++i) {
        add(QStringLiteral("global_o%1").arg(i));
        add(QStringLiteral("global_geo%1").arg(i));
        add(QStringLiteral("global_vol%1").arg(i));
    }
    for (const auto& pass : graph.passes) {
        for (const auto& input : pass.inputs) add(input.toString());
        for (const auto& output : pass.outputs) add(output.toString());
    }
    return keys;
}

static bool coversOutputs(const Pass& pass, const Graph& graph, QSize size, const QJsonObject& defaults) {
    if (!pass.viewport.isObject() || pass.clear || pass.outputs.isEmpty()) return true;
    const auto view = pass.viewport.toObject();
    if (view.value("x").toDouble() || view.value("y").toDouble()) return false;
    auto uniforms = defaults;
    for (auto it = pass.uniforms.begin(); it != pass.uniforms.end(); ++it)
        uniforms.insert(it.key(), it.value());
    const auto width = view.value(view.contains("width") ? "width" : "w");
    const auto height = view.value(view.contains("height") ? "height" : "h");
    if (width.isUndefined() || height.isUndefined()) return false;
    const int w = resolveDimension(width, size.width(), uniforms);
    const int h = resolveDimension(height, size.height(), uniforms);
    for (const auto& output : pass.outputs) {
        const auto spec = graph.textures.constFind(output.toString());
        if (spec == graph.textures.cend() || w != resolveDimension(spec->width, size.width(), defaults)
            || h != resolveDimension(spec->height, size.height(), defaults)) return false;
    }
    return true;
}

SimulationPlan analyzeSimulation(const Graph& graph, QSize size, const QJsonObject& defaults) {
    SimulationPlan plan;
    if (graph.isLegacy1x()) return plan;
    using Keys = QSet<QString>;
    const auto keys = [](const QJsonObject& textures) {
        static const QRegularExpression mesh(QStringLiteral("^global_mesh\\d+_(positions|normals|uvs)$"));
        Keys result;
        for (const auto& value : textures) {
            const auto id = value.toString();
            if (!id.isEmpty() && !mesh.match(id).hasMatch()) result.insert(id);
        }
        return result;
    };

    // A read before a definite write carries state between presentations.
    const int count = graph.passes.size();
    QVector<Keys> reads(count), writes(count), early(count);
    Keys definite, written, state;
    for (int i = 0; i < count; ++i) {
        const auto& pass = graph.passes[i];
        reads[i] = keys(pass.inputs);
        writes[i] = keys(pass.outputs);
        const bool partial = !pass.drawMode.isEmpty() || pass.blend.toBool() || pass.blend.isArray()
            || !coversOutputs(pass, graph, size, defaults);
        if (partial) reads[i].unite(writes[i]);
        early[i] = reads[i] - definite;
        state.unite(early[i]);
        written.unite(writes[i]);
        if (!partial && !pass.conditions.isObject()) definite.unite(writes[i]);
    }
    state.intersect(written);
    if (state.isEmpty()) return plan;
    plan.stateKeys = state;

    // Include earlier dependencies of every state writer and early reader.
    Keys laterReads, laterWrites;
    for (int i = count - 1; i >= 0; --i) {
        const bool step = writes[i].intersects(state) || early[i].intersects(state)
            || writes[i].intersects(laterReads) || writes[i].intersects(laterWrites) || reads[i].intersects(laterWrites);
        if (step) {
            plan.steps.insert(i);
            laterReads.unite(reads[i]);
            laterWrites.unite(writes[i]);
            for (const auto& input : graph.passes[i].inputs) {
                if (graph.textures.value(input.toString()).mipmaps)
                    throw std::runtime_error(("Simulation pass " + graph.passes[i].id
                        + " samples mipmapped texture " + input.toString()).toStdString());
            }
        }
        for (const auto& id : writes[i]) {
            if (id.startsWith(kGlobalPrefix))
                (step ? plan.stepSurfaces : plan.drawSurfaces).insert(stripGlobalPrefix(id));
        }
    }
    return plan;
}

QSet<QString> computeHazardSurfaces(const Graph& graph) {
    QHash<QString, int> firstWrite; // full texId -> pass index
    for (int i = 0; i < graph.passes.size(); ++i) {
        const Pass& pass = graph.passes.at(i);
        for (auto it = pass.outputs.begin(); it != pass.outputs.end(); ++it) {
            const QString texId = it.value().toString();
            if (texId.startsWith(kGlobalPrefix) && !firstWrite.contains(texId)) {
                firstWrite.insert(texId, i);
            }
        }
    }

    QSet<QString> hazardTexIds;
    for (int i = 0; i < graph.passes.size(); ++i) {
        const Pass& pass = graph.passes.at(i);

        // (a) same-pass in-place read+write.
        QSet<QString> inputSet;
        for (auto it = pass.inputs.begin(); it != pass.inputs.end(); ++it) {
            const QString texId = it.value().toString();
            if (texId.startsWith(kGlobalPrefix)) {
                inputSet.insert(texId);
            }
        }
        for (auto it = pass.outputs.begin(); it != pass.outputs.end(); ++it) {
            const QString texId = it.value().toString();
            if (inputSet.contains(texId)) {
                hazardTexIds.insert(texId);
            }
        }

        // (b) read at-or-before the surface's first write.
        for (auto it = pass.inputs.begin(); it != pass.inputs.end(); ++it) {
            const QString texId = it.value().toString();
            if (texId.isEmpty() || texId == QStringLiteral("none")) {
                continue;
            }
            if (!texId.startsWith(kGlobalPrefix)) {
                continue;
            }
            const auto writeIt = firstWrite.constFind(texId);
            if (writeIt != firstWrite.constEnd() && i <= writeIt.value()) {
                hazardTexIds.insert(texId);
            }
        }
    }

    QSet<QString> hazardBareNames;
    hazardBareNames.reserve(hazardTexIds.size());
    for (const QString& texId : hazardTexIds) {
        hazardBareNames.insert(stripGlobalPrefix(texId));
    }
    return hazardBareNames;
}

QSet<QString> computeFeedbackSurfaces(const Graph& graph) {
    // reference Pipeline.createSurfaces' scan (upstream 00fb941c): pass order,
    // a pass's inputs before its outputs; a surface read while still unwritten
    // is read-before-write, and the feedback set is read-before-write AND
    // written. Mesh data textures (mesh<N>_(positions|normals|uvs)) are
    // static uploads, never surfaces -- reference meshTexturePattern.
    static const QRegularExpression meshTextureRe(QStringLiteral("^mesh\\d+_(positions|normals|uvs)$"));
    QSet<QString> readBeforeWrite;
    QSet<QString> written;
    for (const Pass& pass : graph.passes) {
        for (auto it = pass.inputs.begin(); it != pass.inputs.end(); ++it) {
            const QString bare = stripGlobalPrefix(it.value().toString());
            if (!bare.isEmpty() && !meshTextureRe.match(bare).hasMatch() && !written.contains(bare)) {
                readBeforeWrite.insert(bare);
            }
        }
        for (auto it = pass.outputs.begin(); it != pass.outputs.end(); ++it) {
            const QString bare = stripGlobalPrefix(it.value().toString());
            if (!bare.isEmpty() && !meshTextureRe.match(bare).hasMatch()) {
                written.insert(bare);
            }
        }
    }
    QSet<QString> feedback = readBeforeWrite;
    feedback.intersect(written);
    return feedback;
}

bool isStateSurface(const QString& name) {
    if (name.isEmpty()) {
        return false;
    }
    if (name == QStringLiteral("xyz") || name == QStringLiteral("vel") || name == QStringLiteral("rgba")
        || name == QStringLiteral("trail")) {
        return true;
    }
    if (name.endsWith(QStringLiteral("_xyz")) || name.endsWith(QStringLiteral("_vel"))
        || name.endsWith(QStringLiteral("_rgba")) || name.endsWith(QStringLiteral("_trail"))) {
        return true;
    }
    if (name.contains(QStringLiteral("state")) || name.contains(QStringLiteral("State"))) {
        return true;
    }
    static const QRegularExpression stateNodeRe(
        QStringLiteral("^(xyz|vel|rgba|points_trail)_(?:node_\\d+|id_[^@]+@[^@]+)$"));
    return stateNodeRe.match(name).hasMatch();
}

QJsonObject mergeAllPassUniforms(const Graph& graph) {
    QJsonObject out;
    for (const Pass& pass : graph.passes) {
        for (auto it = pass.uniforms.begin(); it != pass.uniforms.end(); ++it) {
            out.insert(it.key(), it.value());
        }
    }
    return out;
}

void PingPongState::syncGraph(const Graph& graph) {
    m_hazardBareNames = computeHazardSurfaces(graph);
    // End-of-frame persist-vs-swap classification (reference swapBuffers,
    // upstream 00fb941c): graph feedback surfaces persist, and so do
    // surfaces whose texture spec is explicitly `persistent`
    // (`graph.textures.get('global_' + name).persistent === true`).
    m_feedbackBareNames = computeFeedbackSurfaces(graph);
    m_persistentBareNames.clear();
    for (auto it = graph.textures.begin(); it != graph.textures.end(); ++it) {
        if (!it->persistent || !it.key().startsWith(kGlobalPrefix)) {
            continue;
        }
        const QString bare = it.key().mid(kGlobalPrefix.size());
        if (!bare.isEmpty()) {
            m_persistentBareNames.insert(bare);
        }
    }
}

bool PingPongState::isHazard(const QString& bareName) const {
    return m_hazardBareNames.contains(bareName);
}

void PingPongState::startSimulation() {
    m_stepStart.clear();
    m_drawStart.clear();
}

void PingPongState::beginPhase(const QSet<QString>& surfaces, bool step) {
    auto& previous = step ? m_stepStart : m_drawStart;
    for (const auto& bare : surfaces) {
        if (!isHazard(bare) || isStateSurface(bare) || m_feedbackBareNames.contains(bare)
            || m_persistentBareNames.contains(bare)) continue;
        // Display surfaces alternate from the previous phase's starting
        // pair, independent of how often a pass wrote during that phase.
        const auto prior = previous.constFind(bare);
        if (prior != previous.cend()) {
            m_frameRead[bare] = prior->write;
            m_frameWrite[bare] = prior->read;
        }
        previous.insert(bare, Binding{m_frameRead.value(bare), m_frameWrite.value(bare)});
    }
}

void PingPongState::beginFrame() {
    m_written.clear();
    for (const QString& bare : std::as_const(m_hazardBareNames)) {
        auto it = m_persistent.find(bare);
        if (it == m_persistent.end()) {
            it = m_persistent.insert(bare, Binding{physicalKeyA(bare), physicalKeyB(bare)});
        }
        m_frameRead.insert(bare, it->read);
        m_frameWrite.insert(bare, it->write);
    }
}

QString PingPongState::physicalRead(const QString& bareName) const {
    return m_frameRead.value(bareName);
}

QString PingPongState::physicalWrite(const QString& bareName) const {
    return m_frameWrite.value(bareName);
}

void PingPongState::updateFrameBindings(const Pass& pass) {
    for (auto it = pass.outputs.begin(); it != pass.outputs.end(); ++it) {
        const QString texId = it.value().toString();
        const QString bare = stripGlobalPrefix(texId);
        if (bare.isEmpty() || !m_hazardBareNames.contains(bare)) {
            continue;
        }
        const auto writeIt = m_frameWrite.constFind(bare);
        if (writeIt == m_frameWrite.constEnd()) {
            continue;
        }
        m_written.insert(bare);
        const QString writeId = writeIt.value();
        const QString curRead = m_frameRead.value(bare);
        m_frameRead.insert(bare, writeId);
        if (!curRead.isEmpty()) {
            m_frameWrite.insert(bare, curRead);
        }
    }
}

void PingPongState::adoptIterationBindings(const Pass& pass) {
    for (auto it = pass.outputs.begin(); it != pass.outputs.end(); ++it) {
        const QString texId = it.value().toString();
        const QString bare = stripGlobalPrefix(texId);
        if (bare.isEmpty()) {
            continue;
        }
        auto persistentIt = m_persistent.find(bare);
        if (persistentIt == m_persistent.end()) {
            continue;
        }
        const auto readIt = m_frameRead.constFind(bare);
        if (readIt != m_frameRead.constEnd()) {
            persistentIt->read = readIt.value();
        }
        const auto writeIt = m_frameWrite.constFind(bare);
        if (writeIt != m_frameWrite.constEnd()) {
            persistentIt->write = writeIt.value();
        }
    }
}

void PingPongState::endFrame(bool simulation) {
    for (const QString& bare : std::as_const(m_hazardBareNames)) {
        auto persistentIt = m_persistent.find(bare);
        if (persistentIt == m_persistent.end()) {
            continue;
        }
        // reference swapBuffers (upstream 00fb941c): state surfaces, graph
        // feedback surfaces and explicitly-persistent textures all PERSIST
        // the frame's final bindings -- the next frame reads the latest
        // write even when an intervening update pass was skipped. Only the
        // remaining display surfaces swap.
        if (simulation && !m_written.contains(bare)) continue;
        if (simulation || isStateSurface(bare) || m_feedbackBareNames.contains(bare)
            || m_persistentBareNames.contains(bare)) {
            const auto readIt = m_frameRead.constFind(bare);
            const auto writeIt = m_frameWrite.constFind(bare);
            if (readIt != m_frameRead.constEnd() && writeIt != m_frameWrite.constEnd()) {
                persistentIt->read = readIt.value();
                persistentIt->write = writeIt.value();
            }
        } else {
            std::swap(persistentIt->read, persistentIt->write);
        }
    }
    // Deliberately NOT clearing m_frameRead/m_frameWrite -- see header doc:
    // a caller's readSurface() after the final render() of a settle loop
    // needs this frame's bindings to still be visible, and the next
    // beginFrame() unconditionally overwrites every hazard bare name's
    // entry before any pass reads it again.
}

} // namespace nm
