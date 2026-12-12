#pragma once

#include <algorithm>
#include <QOpenGLFunctions_4_1_Core>
#include <QRegularExpression>

#include "../../noisemaker/compiler/effect_registry.h"
#include "../../noisemaker/runtime/backend.h"
#include "../../noisemaker/runtime/parameters.h"

namespace nm {

// The demo initializes visible controls after compilation. Its numeric
// controls write their initial values through the host parameter path.
// Hidden integer expressions keep the frame function in the renderer.
inline void loadHostControls(Backend& backend, Graph& graph, const QString& dataRoot) {
    if (graph.isLegacy1x()) return;
    EffectRegistry registry;
    bool loaded = false;
    QJsonObject steps;
    for (const Pass& pass : graph.passes) {
        if (pass.stepIndex < 0 || pass.effectKey.isEmpty()) continue;
        for (auto it = pass.uniforms.begin(); it != pass.uniforms.end(); ++it) {
            if (!isFunctionValue(it.value()) || pass.scopedParams.contains(it.key())
                || pass.uniformSpecs.value(it.key()).toObject().value("type") != "int") continue;
            if (!loaded) {
                registry.loadAll(dataRoot);
                loaded = true;
            }
            const auto globals = registry.getEffect(pass.effectKey).value("globals").toObject();
            for (auto def = globals.begin(); def != globals.end(); ++def) {
                const auto spec = def.value().toObject();
                const auto uniform = spec.value(QStringLiteral("uniform")).toString();
                if ((uniform.isEmpty() ? def.key() : uniform) != it.key() || !hasHostControl(spec)) continue;
                const auto value = resolveFunctionValue(spec);
                if (value.isUndefined()) continue;
                const auto step = QStringLiteral("step_") + QString::number(pass.stepIndex);
                auto params = steps.value(step).toObject();
                params.insert(def.key(), value);
                steps.insert(step, params);
            }
        }
    }
    if (!steps.isEmpty()) backend.applyStepParameterValues(graph, registry, steps);
}

// The demo loads at the paused time before the minter clears selected
// textures. Chain data and local feedback survive that clear. Only the
// pending edit steps the simulation during the subsequent paused draws.
struct PausedCapture {
    static bool clears(const QString& id) {
        if (!id.startsWith("global_")) return id.endsWith("_rollFb");
        const auto name = id.mid(7);
        // Match parity/batch-golden.mjs, including its node-only data keys.
        static const QRegularExpression pattern(QStringLiteral(
            "^(xyz|vel|rgba|trail|o\\d+)$|_(xyz|vel|rgba|trail)$|"
            "^(xyz|vel|rgba|points_trail|life_data)_node_\\d+$|^(dla_grid|accum)_|_(pheromone|trail)_"));
        return name.contains("state", Qt::CaseInsensitive) || pattern.match(name).hasMatch();
    }

    static void begin(Backend& backend, const Graph& graph, double t, int frames) {
        const auto plan = analyzeSimulation(graph, backend.m_size, mergeAllPassUniforms(graph));
        if (plan.steps.isEmpty()) return;
        int warmup = 0;
        for (const auto& id : plan.stateKeys) {
            if (!clears(id)) warmup = std::max(warmup, id.startsWith("global_") ? 1 : frames);
        }
        if (warmup) {
            for (int i = 0; i < warmup; ++i) {
                backend.m_clock.markEdit();
                backend.render(graph, t);
            }
            auto* gl = backend.m_gl;
            const auto clear = [&](const QString& key) {
                if (const auto* surface = backend.m_surfaces->find(key)) {
                    gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, surface->fbo);
                    gl->glClearColor(0, 0, 0, 0);
                    gl->glClear(GL_COLOR_BUFFER_BIT);
                }
            };
            for (const auto& id : plan.stateKeys) {
                if (!clears(id)) continue;
                if (id.startsWith("global_") && backend.m_pingpong.isHazard(id.mid(7))) {
                    clear(backend.m_pingpong.physicalRead(id.mid(7)));
                    clear(backend.m_pingpong.physicalWrite(id.mid(7)));
                } else {
                    clear(id);
                }
            }
            gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        } else {
            backend.m_simulationGraph = graph.id;
            backend.m_clock.advance(t);
        }
        backend.m_clock.markEdit();
        backend.syncTime(t);
    }
};
} // namespace nm
