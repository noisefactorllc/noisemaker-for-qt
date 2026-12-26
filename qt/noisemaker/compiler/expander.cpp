#include "expander.h"
#include "js_number.h"

#include "effect_registry.h"
#include "dim.h"

#include <QHash>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <utility>

namespace nm {

namespace {

// ---------------------------------------------------------------------
// Small value helpers (reference/03 §1.1 ArgValue / §4.5 stringification)
// ---------------------------------------------------------------------

const QSet<QString>& textureArgKinds() {
    // TEXTURE_ARG_KINDS, expander.js line 6. NOT the abbreviated
    // "{temp,output,source,feedback,xyz,vel,rgba}" list reference/03 §4.8
    // itself writes out — the LIVE source's actual Set also has 'vol',
    // 'geo', and 'pipeline' (added by upstream commit ad984822, per TD's
    // expander.py header comment, independently corroborated by reading
    // expander.js directly: `new Set(['temp','output','source','feedback',
    // 'vol','geo','xyz','vel','rgba','pipeline'])`). Missing vol/geo/
    // pipeline here would leak a 3D generator's `source`/`geoSource` (or a
    // heightMap-style `{kind:'pipeline'}` synthesized default) into
    // pass.uniforms as a raw {kind,name} object.
    static const QSet<QString> kinds = {
        QStringLiteral("temp"), QStringLiteral("output"), QStringLiteral("source"),
        QStringLiteral("feedback"), QStringLiteral("vol"), QStringLiteral("geo"),
        QStringLiteral("xyz"), QStringLiteral("vel"), QStringLiteral("rgba"),
        QStringLiteral("pipeline"),
    };
    return kinds;
}

bool isTextureArg(const QJsonValue& arg) {
    if (!arg.isObject()) return false;
    return textureArgKinds().contains(arg.toObject().value(QStringLiteral("kind")).toString());
}

// `(isObjectArg && arg.value !== undefined) ? arg.value : arg` — every
// call site in expander.js resolves an arg this same way.
QJsonValue resolveArgValue(const QJsonValue& arg) {
    if (arg.isObject()) {
        const QJsonObject o = arg.toObject();
        if (o.contains(QStringLiteral("value"))) return o.value(QStringLiteral("value"));
    }
    return arg;
}

bool isMissing(const QJsonValue& v) { return v.isUndefined() || v.isNull(); }

// The expander's OWN local `resolveEnum` closure (expander.js lines
// 120-131) walks ONLY the fixed std-enum tree — `let node = stdEnums`,
// never the dynamic per-effect project/choices tree. This is deliberately
// narrower than Validator::resolveEnum (project-before-std); by the time a
// value reaches the expander, any per-effect `choices` member has ALREADY
// been resolved to its integer by the validator, so only fixed std paths
// (e.g. a `member`-typed global's STRING default like "oscKind.sine")
// remain to resolve here.
QJsonValue resolveEnumStd(const QJsonObject& stdTree, const QString& path) {
    const QStringList parts = path.split(QLatin1Char('.'));
    if (parts.isEmpty()) return QJsonValue(QJsonValue::Undefined);
    QJsonValue node = stdTree;
    for (const QString& part : parts) {
        if (!node.isObject()) return QJsonValue(QJsonValue::Undefined);
        const QJsonObject obj = node.toObject();
        if (!obj.contains(part)) return QJsonValue(QJsonValue::Undefined);
        node = obj.value(part);
    }
    if (node.isObject()) {
        const QJsonObject leaf = node.toObject();
        if (leaf.contains(QStringLiteral("value"))) return leaf.value(QStringLiteral("value"));
    }
    return QJsonValue(QJsonValue::Undefined);
}

// def.type==='member' && typeof value==='string' -> try resolveEnumStd,
// keep original value if resolution fails (reference/03 §4.5/§4.7/§4.9).
QJsonValue resolveMemberIfNeeded(const QJsonObject& stdTree, const QJsonObject& def, QJsonValue value) {
    if (def.value(QStringLiteral("type")).toString() == QStringLiteral("member") && value.isString()) {
        const QJsonValue resolved = resolveEnumStd(stdTree, value.toString());
        if (!isMissing(resolved)) return resolved;
    }
    return value;
}

QString jsStringOf(const QJsonValue& v) {
    if (v.isBool()) return v.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    if (v.isDouble()) return js::numberToString(v.toDouble());
    if (v.isString()) return v.toString();
    if (v.isObject()) return QStringLiteral("[object Object]");
    return QString();
}

// ---------------------------------------------------------------------
// Declaration-order recovery (QJsonObject does not preserve source order
// — effect_registry.cpp's objectKeyOrder() comment; T9's own established
// hazard). Two independent needs here:
//   (a) `effectDef.globals` iteration order, wherever a "first write wins"
//       rule could depend on it (reference/03 §4.7, §4.9 steps 5/6/9).
//       Solved by reusing T9's ALREADY-CORRECT declaration order, exposed
//       via EffectRegistry::getOp()->args (proven exact by test_registry.cpp).
//   (b) `passDef.inputs`/`passDef.outputs` iteration order, needed so
//       resources.cpp's allocateResources() assigns the same phys_N the
//       reference does for a MULTI-attachment pass (reference/04 §1.3).
//       Verified corpus-relevant: 21 passes across 12 effects declare 2+
//       output attachments, 9 of which are NOT already alphabetical in
//       their source JSON (e.g. points/physarum.json's agent pass
//       `{outXYZ,outVel,outRGBA}` — physarum.dsl is a real corpus fixture).
//       Solved with a small raw-text scanner here, parallel to (but
//       independent of, since it is file-local in effect_registry.cpp)
//       T9's objectKeyOrder().
// ---------------------------------------------------------------------

QStringList orderedGlobalKeys(EffectRegistry& registry, const QString& effectKey, const QJsonObject& globals) {
    const OpSpec* op = registry.getOp(effectKey);
    if (op) {
        QStringList keys;
        keys.reserve(op->args.size());
        for (const ParamDef& pd : op->args) keys.append(pd.name);
        if (keys.size() == globals.size()) return keys;
    }
    // Defensive fallback (should not happen — every effectKey reaching the
    // expander was already resolved through the same registry's ops_
    // table by the validator). Alphabetical is still a VALID key set, just
    // not guaranteed order-faithful for the rare same-uniform-name-alias
    // case (reference/03 §4.7/§4.9 step 5's "only if still undefined"
    // first-write-wins guard).
    return globals.keys();
}

// Recovers the declaration-order key list of a JSON object's DIRECT
// children from raw text, given the exact character span `[start,end)`
// that brace-delimits that object (end points one past the closing '}').
// Quote/escape-aware; does not descend into nested object/array values.
// Mirrors effect_registry.cpp's objectKeyOrder() scanning loop exactly
// (duplicated here — that one is file-local to a different translation
// unit — but operating on a caller-supplied span instead of searching for
// a named top-level key, so it works for ANY of the repeated "inputs"/
// "outputs" objects nested inside the `passes` array).
QStringList directKeyOrder(const QString& text, int start, int end) {
    QStringList keys;
    int i = start;
    int depth = 0;
    while (i < end) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('"')) {
            const int stringStart = i;
            ++i;
            while (i < end) {
                if (text.at(i) == QLatin1Char('\\')) { i += 2; continue; }
                if (text.at(i) == QLatin1Char('"')) { ++i; break; }
                ++i;
            }
            if (depth == 0) {
                int j = i;
                while (j < end && text.at(j).isSpace()) ++j;
                if (j < end && text.at(j) == QLatin1Char(':')) {
                    keys.append(text.mid(stringStart + 1, i - stringStart - 2));
                }
            }
            continue;
        }
        if (c == QLatin1Char('{') || c == QLatin1Char('[')) { ++depth; ++i; continue; }
        if (c == QLatin1Char('}') || c == QLatin1Char(']')) { --depth; ++i; continue; }
        ++i;
    }
    return keys;
}

// Given raw effect-JSON text, returns [{inputsOrder, outputsOrder}] — one
// entry per element of the top-level `passes` array, IN ARRAY ORDER
// (QJsonArray order is reliable; only QJsonObject key order is not — see
// file header). Returns an empty list if `passes` cannot be located
// (defensive; callers fall back to QJsonObject's own — alphabetical —
// order, which is still a VALID mapping, just not guaranteed phys_N-exact).
struct PassKeyOrder {
    QStringList inputs;
    QStringList outputs;
};

QVector<PassKeyOrder> passKeyOrders(const QString& text) {
    QVector<PassKeyOrder> out;
    const QString marker = QStringLiteral("\"passes\"");
    const int markerIdx = text.indexOf(marker);
    if (markerIdx < 0) return out;
    const int openBracket = text.indexOf(QLatin1Char('['), markerIdx + marker.size());
    if (openBracket < 0) return out;

    int i = openBracket + 1;
    int depth = 1;
    const int n = text.size();
    int passStart = -1;
    int passDepthAtStart = 0;
    while (i < n && depth > 0) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('"')) {
            ++i;
            while (i < n) {
                if (text.at(i) == QLatin1Char('\\')) { i += 2; continue; }
                if (text.at(i) == QLatin1Char('"')) { ++i; break; }
                ++i;
            }
            continue;
        }
        if (c == QLatin1Char('{')) {
            if (depth == 1 && passStart < 0) { passStart = i + 1; passDepthAtStart = depth; }
            ++depth;
            ++i;
            continue;
        }
        if (c == QLatin1Char('[')) { ++depth; ++i; continue; }
        if (c == QLatin1Char(']') || c == QLatin1Char('}')) {
            --depth;
            ++i;
            if (c == QLatin1Char('}') && depth == passDepthAtStart && passStart >= 0) {
                PassKeyOrder pko;
                pko.inputs = QStringList();
                pko.outputs = QStringList();
                // Locate "inputs"/"outputs" markers within [passStart, i-1)
                // and recover THEIR direct-child key order via directKeyOrder.
                const int passEnd = i - 1; // one past the closing '}' body (exclusive of '}')
                const QString passText = text.mid(passStart, passEnd - passStart);
                for (const QString& fieldName : {QStringLiteral("inputs"), QStringLiteral("outputs")}) {
                    const QString fieldMarker = QStringLiteral("\"%1\"").arg(fieldName);
                    const int fIdx = passText.indexOf(fieldMarker);
                    if (fIdx < 0) continue;
                    const int fOpen = passText.indexOf(QLatin1Char('{'), fIdx + fieldMarker.size());
                    if (fOpen < 0) continue;
                    // find matching close brace
                    int d = 1, k = fOpen + 1;
                    while (k < passText.size() && d > 0) {
                        const QChar fc = passText.at(k);
                        if (fc == QLatin1Char('"')) {
                            ++k;
                            while (k < passText.size()) {
                                if (passText.at(k) == QLatin1Char('\\')) { k += 2; continue; }
                                if (passText.at(k) == QLatin1Char('"')) { ++k; break; }
                                ++k;
                            }
                            continue;
                        }
                        if (fc == QLatin1Char('{') || fc == QLatin1Char('[')) ++d;
                        else if (fc == QLatin1Char('}') || fc == QLatin1Char(']')) --d;
                        ++k;
                    }
                    const QStringList order = directKeyOrder(passText, fOpen + 1, k - 1);
                    if (fieldName == QStringLiteral("inputs")) pko.inputs = order;
                    else pko.outputs = order;
                }
                out.append(pko);
                passStart = -1;
            }
            continue;
        }
        ++i;
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------
// Expander — per-expand() mutable state, mirroring the reference's
// per-plan local variables (expander.js `expand()`'s closure locals;
// TD's `_Expander` class fields, verified to be the same shape).
// ---------------------------------------------------------------------

namespace {

QJsonArray vec3Bound(const QJsonValue& bound) {
    auto finite = [](const QJsonValue& v) { return v.isDouble() && std::isfinite(v.toDouble()); };
    if (finite(bound)) return QJsonArray{bound, bound, bound};
    const QJsonArray components = bound.toArray();
    if (components.size() == 3 && std::all_of(components.begin(), components.end(), finite)) return components;
    return QJsonArray();
}

class Expander {
public:
    explicit Expander(EffectRegistry& registry, bool legacy1x = false)
        : registry_(registry), legacy1x_(legacy1x) {}

    ExpandResult run(const QJsonArray& plans, const QJsonValue& renderDirective) {
        for (int planIndex = 0; planIndex < plans.size(); ++planIndex) {
            expandPlan(plans.at(planIndex).toObject(), planIndex);
        }
        resolveVolumeHandoffs();
        ExpandResult result;
        if (!isMissing(renderDirective) && renderDirective.isString() && !renderDirective.toString().isEmpty()) {
            result.renderSurface = renderDirective;
        } else if (!lastWrittenSurface_.isEmpty()) {
            result.renderSurface = lastWrittenSurface_;
        } else {
            QJsonObject err;
            err.insert(QStringLiteral("message"),
                       QStringLiteral("No render surface specified and no write() found - add render(oN) or write(oN)"));
            errors_.append(err);
            result.renderSurface = QJsonValue(QJsonValue::Null);
        }
        result.passes = passes_;
        result.errors = errors_;
        result.programs = programs_;
        result.textureSpecs = textureSpecs_;
        result.mediaSteps = mediaSteps_;
        result.elementKeys = elementKeys_;
        result.stepStateKeys = stepStateKeys_;
        result.cooperatingBindings = cooperatingBindings_;
        return result;
    }

private:
    EffectRegistry& registry_;
    bool legacy1x_ = false;
    bool inheritsUpstreamStateSize_ = false;
    QVector<ExpandedPass> passes_;
    QJsonArray errors_;
    QJsonObject programs_;
    QJsonObject textureSpecs_;
    QMap<QString, QString> textureMap_;
    QString lastWrittenSurface_;
    QJsonArray mediaSteps_;
    QSet<QString> mediaStepIds_;
    // Volume handoffs (reference expander): exported volume -> {param, value} of its
    // producer's sizing uniform; reader sizing scope -> {surface[, writer]}; exported
    // atlas -> source texture.
    QMap<QString, QJsonObject> writtenVolumes_;
    QMap<QString, QJsonObject> readVolumes_;
    QMap<QString, QString> exportedTextures_;
    QString volumeSizeParam_;
    QString currentVolumeSizeParam_;
    QString stepVolumeSizeParam_;
    QJsonObject elementKeys_;
    QJsonObject stepStateKeys_;
    QJsonArray cooperatingBindings_;

    // per-plan state (reset in expandPlan)
    QString currentInput_;
    QString currentInput3d_;
    QString currentInputGeo_;
    QString currentInputXyz_;
    QString currentInputVel_;
    QString currentInputRgba_;
    QJsonValue lastInlineWriteTarget_ = QJsonValue(QJsonValue::Null);
    QString currentParticlePipelineId_;
    QString currentParticleHeightTex_;
    QString currentParticleDiffuseTex_;
    int currentParticleFieldActive_ = 0;
    int currentParticleDiffuseActive_ = 0;
    QJsonObject pipelineUniforms_;
    QString chainScopeId_;

    QHash<QString, QSet<QString>> globalTextureUsers_;
    QHash<QString, QString> seenPrivateGlobals_;
    QSet<QString> seenEffects_;
    QHash<QString, QString> sizeParamOwners_;
    QString claimNodeId_;
    bool inheritsUpstreamVolumeSize_ = false;
    bool ownsVolumeSize_ = false;
    bool currentCreatesParticleTextures_ = false;
    struct GroupOwner {
        QJsonValue step = QJsonValue(QJsonValue::Null);
        QJsonValue op = QJsonValue(QJsonValue::Null);
        QJsonValue identity = QJsonValue(QJsonValue::Null);
        QJsonValue key = QJsonValue(QJsonValue::Null);
    };
    struct CooperatingGroup {
        QString scopeId;
        GroupOwner owner;
    };
    struct CoopResourceInfo {
        QString group;
        QString role;
        QJsonValue resourceRole;
    };
    QMap<QString, CooperatingGroup> chainCooperatingGroups_;
    GroupOwner currentParticleOwner_;
    QSet<QString> ownedTextures_;
    QString instanceScopeId_;
    QJsonValue stepIdentity_ = QJsonValue(QJsonValue::Null);
    QString currentStateKey_;
    QString stepStateId_;
    QJsonObject stepOwnState_;
    QJsonObject stepShared_;
    QJsonObject stepElementState_;
    bool inlineBoundVolume_ = false;
    bool inlineBoundGeo_ = false;
    QJsonObject currentEffectDef_;
    QJsonObject currentStep_;
    QJsonObject currentStepArgs_;
    QMap<QString, QString> nodePrivateScopes_;
    QMap<QString, QString> inlineBoundInputs_;
    QMap<QString, int> stepColorModeUniforms_;

    static QString nodeIdOf(int temp) { return QStringLiteral("node_%1").arg(temp); }

    static QJsonValue stepElementIdentity(const QJsonObject& step, const QJsonObject& stepArgs) {
        const QJsonValue id = stepArgs.value(QStringLiteral("_id"));
        if (!id.isString() || step.value(QStringLiteral("idDuplicate")).toBool(false)) return QJsonValue(QJsonValue::Null);
        const QJsonValue scope = step.value(QStringLiteral("idScope"));
        if (scope.isString() && !scope.toString().isEmpty()) return scope.toString() + QLatin1Char('/') + id.toString();
        return id;
    }
    static QString elementStateKey(const QJsonValue& identity, const QString& effectName) {
        return identity.isString() ? QStringLiteral("id_") + identity.toString() + QLatin1Char('@') + effectName : QString();
    }

    void recordState(const QString& name, const QString& keyed, bool own) {
        if (own) stepOwnState_.insert(name, keyed);
        if (!currentStateKey_.isEmpty() && keyed.contains(currentStateKey_)) stepElementState_.insert(name, keyed);
    }

    void recordSharedBinding(const QString& texName, const CoopResourceInfo& resource, const GroupOwner& owner,
                             const QString& virtualTexId) {
        if (stepShared_.contains(texName)) return;
        QJsonObject entry;
        entry.insert(QStringLiteral("step"), currentStep_.value(QStringLiteral("temp")));
        entry.insert(QStringLiteral("op"), currentStep_.value(QStringLiteral("op")));
        entry.insert(QStringLiteral("identity"), stepIdentity_);
        entry.insert(QStringLiteral("group"), resource.group);
        entry.insert(QStringLiteral("role"), resource.role);
        entry.insert(QStringLiteral("resource"), texName);
        entry.insert(QStringLiteral("resourceRole"), resource.resourceRole);
        entry.insert(QStringLiteral("ownerStep"), owner.step);
        entry.insert(QStringLiteral("ownerOp"), owner.op);
        entry.insert(QStringLiteral("ownerIdentity"), owner.identity);
        entry.insert(QStringLiteral("ownerKey"), owner.key);
        entry.insert(QStringLiteral("key"), virtualTexId);
        stepShared_.insert(texName, entry);
        cooperatingBindings_.append(entry);
    }

    static bool isGroupOwnerRole(const QString& role) {
        return role == QStringLiteral("owner") || role == QStringLiteral("writer") || role == QStringLiteral("host-filled");
    }

    static QJsonArray cooperatingGroupsForEffect(const QJsonObject& effectDef) {
        const QJsonValue groupsVal = effectDef.value(QStringLiteral("cooperatingGroups"));
        if (groupsVal.isArray()) return groupsVal.toArray();
        // Legacy definitions predating 2.x metadata fields (`tiling`, `loopLevel`, `format`)
        // in `points` / `render` namespaces derive built-in cooperating groups matching the
        // reference (`particles` for global_xyz/vel/rgba only, `loop` for global_accum,
        // `mesh` for global_mesh[0-7]_(positions|normals)).
        if (effectDef.contains(QStringLiteral("tiling")) || effectDef.contains(QStringLiteral("loopLevel"))
            || effectDef.contains(QStringLiteral("format"))) {
            return QJsonArray();
        }
        const QString ns = effectDef.value(QStringLiteral("namespace")).toString();
        if (ns != QStringLiteral("points") && ns != QStringLiteral("render")) return QJsonArray();

        static const QSet<QString> kLegacyParticleGlobals = {
            QStringLiteral("global_xyz"),
            QStringLiteral("global_vel"),
            QStringLiteral("global_rgba"),
        };
        static const QRegularExpression kLegacyMeshGlobalRe(
            QStringLiteral("^global_mesh[0-7]_(?:positions|normals)$"));

        QJsonObject particleRes;
        QJsonObject loopRes;
        QJsonObject meshRes;
        bool writesParticles = false;
        bool writesLoop = false;
        bool writesMesh = false;

        auto markAccess = [](QJsonObject& res, const QString& name, const QString& mode) {
            const QString prev = res.value(name).toString();
            if (prev.isEmpty()) {
                res.insert(name, mode);
            } else if (prev != mode) {
                res.insert(name, QStringLiteral("read-write"));
            }
        };

        auto visitName = [&](const QString& name, const QString& mode) {
            if (!name.startsWith(QStringLiteral("global_"))) return;
            if (kLegacyParticleGlobals.contains(name)) {
                markAccess(particleRes, name, mode);
                if (mode != QStringLiteral("read")) writesParticles = true;
            } else if (name == QStringLiteral("global_accum")) {
                markAccess(loopRes, name, mode);
                if (mode != QStringLiteral("read")) writesLoop = true;
            } else if (kLegacyMeshGlobalRe.match(name).hasMatch()) {
                markAccess(meshRes, name, mode);
                if (mode != QStringLiteral("read")) writesMesh = true;
            }
        };

        const QJsonObject textures = effectDef.value(QStringLiteral("textures")).toObject();
        for (auto it = textures.constBegin(); it != textures.constEnd(); ++it) {
            visitName(it.key(), QStringLiteral("write"));
        }
        for (const char* declKey : {"outputXyz", "outputVel", "outputRgba", "outputTex", "outputGeo"}) {
            const QJsonValue v = effectDef.value(QLatin1String(declKey));
            if (v.isString()) visitName(v.toString(), QStringLiteral("write"));
        }
        for (const QJsonValue& pv : effectDef.value(QStringLiteral("passes")).toArray()) {
            const QJsonObject pass = pv.toObject();
            const QJsonObject ins = pass.value(QStringLiteral("inputs")).toObject();
            for (auto it = ins.constBegin(); it != ins.constEnd(); ++it) {
                if (it.value().isString()) visitName(it.value().toString(), QStringLiteral("read"));
            }
            const QJsonObject outs = pass.value(QStringLiteral("outputs")).toObject();
            for (auto it = outs.constBegin(); it != outs.constEnd(); ++it) {
                if (it.value().isString()) visitName(it.value().toString(), QStringLiteral("write"));
            }
        }

        QJsonArray derived;
        const bool isOwnerParticles = !textures.isEmpty() && (textures.contains(QStringLiteral("global_xyz"))
            || textures.contains(QStringLiteral("global_vel")) || textures.contains(QStringLiteral("global_rgba")));
        if (!particleRes.isEmpty()) {
            const QString role = isOwnerParticles ? QStringLiteral("owner")
                                                  : (writesParticles ? QStringLiteral("reader-writer") : QStringLiteral("reader"));
            derived.append(QJsonObject{
                {QStringLiteral("group"), QStringLiteral("particles")},
                {QStringLiteral("role"), role},
                {QStringLiteral("resources"), particleRes},
            });
        }
        if (!loopRes.isEmpty()) {
            const bool isOwnerLoop = textures.contains(QStringLiteral("global_accum"));
            const QString role = isOwnerLoop ? QStringLiteral("owner")
                                             : (writesLoop ? QStringLiteral("reader-writer") : QStringLiteral("reader"));
            derived.append(QJsonObject{
                {QStringLiteral("group"), QStringLiteral("loop")},
                {QStringLiteral("role"), role},
                {QStringLiteral("resources"), loopRes},
            });
        }
        if (!meshRes.isEmpty()) {
            const bool isOwnerMesh = effectDef.contains(QStringLiteral("externalMesh")) || !textures.isEmpty();
            const QString role = isOwnerMesh ? QStringLiteral("owner")
                                             : (writesMesh ? QStringLiteral("reader-writer") : QStringLiteral("reader"));
            derived.append(QJsonObject{
                {QStringLiteral("group"), QStringLiteral("mesh")},
                {QStringLiteral("role"), role},
                {QStringLiteral("resources"), meshRes},
            });
        }
        return derived;
    }

    static std::optional<CoopResourceInfo> findCooperatingGroupResource(const QJsonObject& effectDef,
                                                                        const QString& texName) {
        const QJsonArray groups = cooperatingGroupsForEffect(effectDef);
        for (const QJsonValue& gv : groups) {
            if (!gv.isObject()) continue;
            const QJsonObject entry = gv.toObject();
            const QJsonObject resources = entry.value(QStringLiteral("resources")).toObject();
            if (resources.contains(texName)) {
                return CoopResourceInfo{
                    entry.value(QStringLiteral("group")).toString(),
                    entry.value(QStringLiteral("role")).toString(),
                    resources.value(texName),
                };
            }
        }
        return std::nullopt;
    }

    void collectChainCooperatingGroups(const QJsonArray& chain) {
        chainCooperatingGroups_.clear();
        for (const QJsonValue& stepValue : chain) {
            const QJsonObject step = stepValue.toObject();
            if (step.value(QStringLiteral("builtin")).toBool(false)) continue;
            const QJsonObject stepArgs = step.value(QStringLiteral("args")).toObject();
            if (stepArgs.value(QStringLiteral("_skip")).toBool(false)) continue;
            const QString op = step.value(QStringLiteral("op")).toString();
            if (!registry_.hasEffect(op)) continue;
            const QJsonArray groups = cooperatingGroupsForEffect(registry_.getEffect(op));
            if (groups.isEmpty()) continue;
            const QJsonValue identity = stepElementIdentity(step, stepArgs);
            const QString stateKey = elementStateKey(identity, op);
            for (const QJsonValue& entryVal : groups) {
                if (!entryVal.isObject()) continue;
                const QJsonObject entry = entryVal.toObject();
                const QString group = entry.value(QStringLiteral("group")).toString();
                if (group == QStringLiteral("particles")) continue;
                const bool isOwner = isGroupOwnerRole(entry.value(QStringLiteral("role")).toString());
                if (!chainCooperatingGroups_.contains(group)) chainCooperatingGroups_.insert(group, CooperatingGroup{chainScopeId_, {}});
                CooperatingGroup& info = chainCooperatingGroups_[group];
                if (!isOwner || !info.owner.step.isNull()) continue;
                if (!stateKey.isEmpty()) info.scopeId = stateKey;
                info.owner = {step.value(QStringLiteral("temp")), op, identity,
                              stateKey.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(stateKey)};
            }
        }
    }

    // GAP-059: find globals deliberately shared by different effects in a chain.
    // Mirrors the reference's collectGlobalTextureUsers: every non-builtin,
    // non-skipped step's effect contributes every `global_` ref it names —
    // texture names, 3D texture names, surface-global defaults, outputTex/3d/
    // Geo/Xyz/Vel/Rgba declarations and each pass's input/output refs.
    QHash<QString, QSet<QString>> collectGlobalTextureUsers(const QJsonArray& chain) const {
        QSet<QString> effectNames;
        for (const QJsonValue& sv : chain) {
            const QJsonObject step = sv.toObject();
            if (step.value(QStringLiteral("builtin")).toBool(false)) continue;
            if (step.value(QStringLiteral("args")).toObject().value(QStringLiteral("_skip")).toBool(false)) continue;
            effectNames.insert(step.value(QStringLiteral("op")).toString());
        }
        QHash<QString, QSet<QString>> users;
        for (const QString& name : std::as_const(effectNames)) {
            if (!registry_.hasEffect(name)) continue;
            const QJsonObject effect = registry_.getEffect(name);
            QStringList refs;
            const QJsonObject effectTextures = effect.value(QStringLiteral("textures")).toObject();
            for (auto it = effectTextures.constBegin(); it != effectTextures.constEnd(); ++it) {
                refs.append(it.key());
            }
            const QJsonObject effectTextures3d = effect.value(QStringLiteral("textures3d")).toObject();
            for (auto it = effectTextures3d.constBegin(); it != effectTextures3d.constEnd(); ++it) {
                refs.append(it.key());
            }
            for (const QJsonValue& gv : effect.value(QStringLiteral("globals")).toObject()) {
                const QJsonValue def = gv.toObject().value(QStringLiteral("default"));
                if (def.isString()) refs.append(def.toString());
            }
            for (const char* declKey : {"outputTex", "outputTex3d", "outputGeo", "outputXyz", "outputVel", "outputRgba"}) {
                const QJsonValue decl = effect.value(QLatin1String(declKey));
                if (decl.isString()) refs.append(decl.toString());
            }
            for (const QJsonValue& pv : effect.value(QStringLiteral("passes")).toArray()) {
                const QJsonObject pass = pv.toObject();
                for (const QJsonValue& iv : pass.value(QStringLiteral("inputs")).toObject()) {
                    if (iv.isString()) refs.append(iv.toString());
                }
                for (const QJsonValue& ov : pass.value(QStringLiteral("outputs")).toObject()) {
                    if (ov.isString()) refs.append(ov.toString());
                }
            }
            for (const QString& ref : std::as_const(refs)) {
                if (!ref.startsWith(QStringLiteral("global_"))) continue;
                users[ref].insert(name);
            }
        }
        return users;
    }

    // Under 2.x, two effects share a `global_*` texture only when both declare the
    // same `cooperatingGroups` group and resource; any other owned `global_*` is private
    // state (keyed by `_id` state key when present, else isolated per instance).
    // Under `shaders 1*`, legacy multi-effect name sharing applies.
    bool isPrivateGlobal(const QString& texName) const {
        if (legacy1x_) {
            return ownedTextures_.contains(texName) && globalTextureUsers_.contains(texName)
                && globalTextureUsers_.value(texName).size() == 1;
        }
        return !findCooperatingGroupResource(currentEffectDef_, texName);
    }
    QString resolvePrivateGlobalScope(const QString& texName, const QString& nodeId) {
        if (!currentStateKey_.isEmpty()) return currentStateKey_;
        if (nodePrivateScopes_.contains(texName)) return nodePrivateScopes_.value(texName);
        QString scope;
        if (!seenPrivateGlobals_.contains(texName) || seenPrivateGlobals_.value(texName) == nodeId) {
            seenPrivateGlobals_.insert(texName, nodeId);
            scope = chainScopeId_;
        } else {
            scope = chainScopeId_ + QLatin1Char('_') + nodeId;
        }
        nodePrivateScopes_.insert(texName, scope);
        return scope;
    }

    bool isParticleForwardedFlag(const QString& globalName, const QString& uniformName) const {
        return !currentParticlePipelineId_.isEmpty()
            && ((globalName == QStringLiteral("heightTex") && uniformName == QStringLiteral("fieldActive"))
                || (globalName == QStringLiteral("diffuseTex") && uniformName == QStringLiteral("diffuseActive")));
    }

    bool isExplicitSurfaceArg(const QString& paramName) const {
        if (inlineBoundInputs_.contains(paramName)) return true;
        if (!currentStepArgs_.contains(paramName)) return false;
        const QJsonObject rawKw = currentStep_.value(QStringLiteral("rawKwargs")).toObject();
        if (rawKw.contains(paramName)) return true;
        const QJsonObject aliases = currentEffectDef_.value(QStringLiteral("paramAliases")).toObject();
        for (auto it = aliases.constBegin(); it != aliases.constEnd(); ++it) {
            if (it.value().toString() == paramName && rawKw.contains(it.key())) return true;
        }
        const QJsonObject globalDef = currentEffectDef_.value(QStringLiteral("globals")).toObject()
                                          .value(paramName).toObject();
        const QJsonValue arg = currentStepArgs_.value(paramName);
        const QString defVal = globalDef.value(QStringLiteral("default")).toString();
        auto argName = [&]() -> QString {
            if (arg.isString()) return arg.toString();
            if (arg.isObject()) return arg.toObject().value(QStringLiteral("name")).toString();
            return QString();
        };
        if (defVal == QStringLiteral("none")) {
            return argName() != QStringLiteral("none");
        }
        if (defVal == QStringLiteral("inputTex") || defVal == QStringLiteral("inputColor")) {
            const bool isPipelineDefault = (arg.isString() && arg.toString() == defVal)
                || (arg.isObject() && arg.toObject().value(QStringLiteral("kind")).toString() == QStringLiteral("pipeline")
                    && arg.toObject().value(QStringLiteral("name")).toString() == defVal);
            return !isPipelineDefault;
        }
        return true;
    }

    bool shouldInheritParticleSurface(const QString& paramName) const {
        if (currentParticlePipelineId_.isEmpty() || currentCreatesParticleTextures_) return false;
        if (paramName != QStringLiteral("heightTex") && paramName != QStringLiteral("diffuseTex")) return false;
        const QJsonObject gdef = currentEffectDef_.value(QStringLiteral("globals")).toObject()
                                     .value(paramName).toObject();
        return gdef.value(QStringLiteral("type")).toString() == QStringLiteral("surface")
            && !isExplicitSurfaceArg(paramName);
    }

    QString resolveSurfaceArgValue(const QJsonValue& arg) const {
        if (arg.isNull() || arg.isUndefined()) return QString();
        if (arg.isObject()) {
            const QJsonObject a = arg.toObject();
            const QString kind = a.value(QStringLiteral("kind")).toString();
            const QString name = a.value(QStringLiteral("name")).toString();
            if (kind == QStringLiteral("temp")) {
                return textureMap_.value(nodeIdOf(a.value(QStringLiteral("index")).toInt()) + QStringLiteral("_out"));
            }
            if (kind == QStringLiteral("pipeline")
                && (name == QStringLiteral("inputTex") || name == QStringLiteral("inputColor"))) {
                return !currentInput_.isEmpty() ? currentInput_ : name;
            }
            if (kind == QStringLiteral("output") || kind == QStringLiteral("source")
                || kind == QStringLiteral("vol") || kind == QStringLiteral("geo")
                || kind == QStringLiteral("xyz") || kind == QStringLiteral("vel")
                || kind == QStringLiteral("rgba")) {
                return name == QStringLiteral("none") ? QString() : (QStringLiteral("global_") + name);
            }
            return QString();
        }
        if (arg.isString()) {
            const QString s = arg.toString();
            return s == QStringLiteral("none") ? QString() : resolveGlobalSurfaceRef(s);
        }
        return QString();
    }

    // The first node to size private state from a param keeps the legacy
    // chain-scoped name; any other node, of the same or another effect, gets
    // its own (reference `claimSizeParam`).
    QString claimSizeParam(const QString& scopedParam, bool isPrivate) {
        const QString owner = sizeParamOwners_.value(scopedParam);
        if (owner.isEmpty()) sizeParamOwners_.insert(scopedParam, claimNodeId_);
        return isPrivate && !owner.isEmpty() && owner != claimNodeId_
            ? scopedParam + QLatin1Char('_') + claimNodeId_ : scopedParam;
    }

    QJsonObject resolveVolume(const QString& param, QSet<QString>& visited) const {
        if (visited.contains(param)) return {};
        visited.insert(param);
        QJsonObject writer;
        if (readVolumes_.contains(param)) {
            const QJsonObject read = readVolumes_.value(param);
            writer = read.value(QStringLiteral("writer")).toObject();
            if (writer.isEmpty()) writer = writtenVolumes_.value(read.value(QStringLiteral("surface")).toString());
        }
        if (writer.isEmpty() || writer.value(QStringLiteral("param")).toString() == param) return {};
        const QJsonObject deeper = resolveVolume(writer.value(QStringLiteral("param")).toString(), visited);
        return deeper.isEmpty() ? writer : deeper;
    }

    void resolveExport(const QString& id, QSet<QString>& visited) {
        if (visited.contains(id)) return;
        visited.insert(id);
        const QString source = exportedTextures_.value(id);
        if (source.isEmpty() || source == id) return;
        resolveExport(source, visited);
        if (textureSpecs_.contains(source)) textureSpecs_.insert(id, textureSpecs_.value(source));
    }

    // Follow volume handoffs after expansion so ordering and re-export do not change atlas
    // dimensions. Cycles without a producer retain their defaults.
    void resolveVolumeHandoffs() {
        QMap<QString, QJsonObject> resolved;
        for (auto it = readVolumes_.cbegin(); it != readVolumes_.cend(); ++it) {
            QSet<QString> visited;
            const QJsonObject source = resolveVolume(it.key(), visited);
            if (!source.isEmpty()) resolved.insert(it.key(), source);
        }
        for (const QString& id : exportedTextures_.keys()) {
            QSet<QString> visited;
            resolveExport(id, visited);
        }
        for (const QString& key : textureSpecs_.keys()) {
            QJsonObject spec = textureSpecs_.value(key).toObject();
            bool changed = false;
            for (const QString& axis : {QStringLiteral("width"), QStringLiteral("height"), QStringLiteral("depth")}) {
                QJsonObject dim = spec.value(axis).toObject();
                const QString param = dim.value(QStringLiteral("param")).toString();
                if (dim.isEmpty() || !resolved.contains(param)) continue;
                dim.insert(QStringLiteral("param"), resolved.value(param).value(QStringLiteral("param")));
                spec.insert(axis, dim);
                changed = true;
            }
            if (changed) textureSpecs_.insert(key, spec);
        }
        for (ExpandedPass& pass : passes_) {
            for (auto it = resolved.cbegin(); it != resolved.cend(); ++it) {
                if (!pass.uniforms.contains(it.key())) continue;
                const QJsonObject& source = it.value();
                pass.uniforms.remove(it.key());
                pass.uniforms.insert(source.value(QStringLiteral("param")).toString(), source.value(QStringLiteral("value")));
                pass.uniforms.insert(QStringLiteral("volumeSize"), source.value(QStringLiteral("value")));
                if (pass.scopedParams.value(QStringLiteral("volumeSize")).toString() == it.key()) {
                    pass.scopedParams.insert(QStringLiteral("volumeSize"), source.value(QStringLiteral("param")));
                }
            }
        }
    }

    void ensureBlitProgram() {
        if (programs_.contains(QStringLiteral("blit"))) return;
        // Only structural presence matters for parity (RAW dump includes
        // shader source too, but neither gate nor the Qt renderer reads
        // shader text FROM the graph — the renderer resolves blit's GLSL
        // by a fixed, backend-owned constant; reference/03 §2.3 notes the
        // built-in program body verbatim for documentation only). Store a
        // minimal-but-honest program entry: empty uniformLayout + defines,
        // matching what every OTHER port's parity gate actually compares
        // (uniformLayout/defines only — see dsl_compiler.cpp's
        // normalizePrograms, which is the sole downstream consumer).
        QJsonObject blit;
        blit.insert(QStringLiteral("uniformLayout"), QJsonObject());
        blit.insert(QStringLiteral("defines"), QJsonObject());
        programs_.insert(QStringLiteral("blit"), blit);
    }

    void registerPassthrough(const QString& nodeId) {
        if (!currentInput_.isEmpty()) textureMap_.insert(nodeId + QStringLiteral("_out"), currentInput_);
        if (!currentInput3d_.isEmpty()) textureMap_.insert(nodeId + QStringLiteral("_out3d"), currentInput3d_);
        if (!currentInputGeo_.isEmpty()) textureMap_.insert(nodeId + QStringLiteral("_outGeo"), currentInputGeo_);
        if (!currentInputXyz_.isEmpty()) textureMap_.insert(nodeId + QStringLiteral("_outXyz"), currentInputXyz_);
        if (!currentInputVel_.isEmpty()) textureMap_.insert(nodeId + QStringLiteral("_outVel"), currentInputVel_);
        if (!currentInputRgba_.isEmpty()) textureMap_.insert(nodeId + QStringLiteral("_outRgba"), currentInputRgba_);
    }

    bool isSharedParticleTex(const QJsonObject& effectDef, const QString& texName) const {
        if (legacy1x_) {
            static const QRegularExpression re(QStringLiteral("^global_(xyz|vel|rgba|points_trail|life_data|[a-z]+_base_color)$"));
            return re.match(texName).hasMatch();
        }
        const auto coop = findCooperatingGroupResource(effectDef, texName);
        return coop.has_value() && coop->group == QStringLiteral("particles");
    }

    QString scopeParticleTex(const QString& texName) const {
        if (currentParticlePipelineId_.isEmpty()) return texName;
        if (isSharedParticleTex(currentEffectDef_, texName)) {
            return texName + QLatin1Char('_') + currentParticlePipelineId_;
        }
        return texName;
    }

    QString scopeChainTex(const QString& texName, const QString& nodeId) {
        if (legacy1x_) {
            const QString particleResult = scopeParticleTex(texName);
            if (particleResult != texName) return particleResult;
            if (texName.startsWith(QStringLiteral("global_"))) {
                return texName + QLatin1Char('_') + (isPrivateGlobal(texName) ? instanceScopeId_ : chainScopeId_);
            }
            return texName;
        }
        if (!texName.startsWith(QStringLiteral("global_"))) return texName;
        if (const auto resource = findCooperatingGroupResource(currentEffectDef_, texName)) {
            if (resource->group == QStringLiteral("particles")) {
                const bool inPipeline = !currentParticlePipelineId_.isEmpty();
                const QString virtualTexId = texName + QLatin1Char('_')
                    + (inPipeline ? currentParticlePipelineId_ : resolvePrivateGlobalScope(texName, nodeId));
                const bool isOwner = resource->role == QStringLiteral("owner") || currentCreatesParticleTextures_ || !inPipeline;
                recordState(texName, virtualTexId, isOwner);
                if (!isOwner) recordSharedBinding(texName, *resource, currentParticleOwner_, virtualTexId);
                return virtualTexId;
            }
            const CooperatingGroup info = chainCooperatingGroups_.value(resource->group);
            const QString virtualTexId = texName + QLatin1Char('_') + (info.scopeId.isEmpty() ? chainScopeId_ : info.scopeId);
            const bool isOwner = isGroupOwnerRole(resource->role);
            recordState(texName, virtualTexId, isOwner);
            if (!isOwner) recordSharedBinding(texName, *resource, info.owner, virtualTexId);
            return virtualTexId;
        }
        const QString virtualTexId = texName + QLatin1Char('_') + resolvePrivateGlobalScope(texName, nodeId);
        recordState(texName, virtualTexId, true);
        return virtualTexId;
    }

    ExpandedPass makeBlit(const QString& id, const QString& src, const QString& dst,
                           const QString& nodeId, int stepTemp, bool hasNodeId) {
        ExpandedPass p;
        p.id = id;
        p.isBlit = true;
        p.program = QStringLiteral("blit");
        p.inputs.append({QStringLiteral("src"), src});
        p.outputs.append({QStringLiteral("color"), dst});
        p.uniforms = QJsonObject();
        if (hasNodeId) {
            p.nodeId = nodeId;
            p.stepIndex = stepTemp;
        }
        return p;
    }

    void expandPlan(const QJsonObject& plan, int planIndex) {
        // Reference 79c7f089 (GAP-010): Branch, Break, Continue and Return
        // plans have no chain. The parser and validator accept them, but the
        // runtime does not execute them: expand reports an error per plan
        // (compileGraph then throws ERR_EXPANSION_FAILED) instead of the raw
        // TypeError the reference raised before.
        if (!plan.value(QStringLiteral("chain")).isArray()) {
            static const QHash<QString, QString> controlFlowKeywords = {
                {QStringLiteral("Branch"), QStringLiteral("if")},
                {QStringLiteral("Break"), QStringLiteral("break")},
                {QStringLiteral("Continue"), QStringLiteral("continue")},
                {QStringLiteral("Return"), QStringLiteral("return")},
            };
            const QJsonValue typeVal = plan.value(QStringLiteral("type"));
            const QString planType = typeVal.isString()
                                         ? typeVal.toString()
                                         : (typeVal.isUndefined() ? QStringLiteral("undefined")
                                                                  : typeVal.toString());
            const QString keyword = controlFlowKeywords.value(planType, planType);
            QJsonObject err;
            err.insert(QStringLiteral("message"),
                       QStringLiteral("The runtime does not yet execute control flow ('%1')").arg(keyword));
            errors_.append(err);
            return;
        }
        currentInput_.clear();
        currentInput3d_.clear();
        currentInputGeo_.clear();
        currentInputXyz_.clear();
        currentInputVel_.clear();
        currentInputRgba_.clear();
        lastInlineWriteTarget_ = QJsonValue(QJsonValue::Null);
        currentParticlePipelineId_.clear();
        currentParticleOwner_ = {};
        currentParticleHeightTex_.clear();
        currentParticleDiffuseTex_.clear();
        currentParticleFieldActive_ = 0;
        currentParticleDiffuseActive_ = 0;
        pipelineUniforms_ = QJsonObject();
        chainScopeId_ = QStringLiteral("chain_%1").arg(planIndex);
        volumeSizeParam_ = QStringLiteral("volumeSize_") + chainScopeId_;
        currentVolumeSizeParam_ = volumeSizeParam_;
        stepVolumeSizeParam_ = volumeSizeParam_;

        const QJsonArray chain = plan.value(QStringLiteral("chain")).toArray();
        globalTextureUsers_ = legacy1x_ ? collectGlobalTextureUsers(chain) : QHash<QString, QSet<QString>>();
        if (!legacy1x_) collectChainCooperatingGroups(chain);
        seenPrivateGlobals_.clear();
        seenEffects_.clear();
        sizeParamOwners_.clear();
        for (int stepPos = 0; stepPos < chain.size(); ++stepPos) {
            const QJsonObject step = chain.at(stepPos).toObject();
            const bool builtin = step.value(QStringLiteral("builtin")).toBool(false);
            const QString op = step.value(QStringLiteral("op")).toString();
            const QJsonObject stepArgs = step.value(QStringLiteral("args")).toObject();
            const int temp = step.value(QStringLiteral("temp")).toInt();
            const QString nodeId = nodeIdOf(temp);

            if (builtin && op == QStringLiteral("_read")) {
                const QJsonValue tex = stepArgs.value(QStringLiteral("tex"));
                if (tex.isObject() && tex.toObject().value(QStringLiteral("kind")).toString() == QStringLiteral("output")) {
                    currentInput_ = QStringLiteral("global_") + tex.toObject().value(QStringLiteral("name")).toString();
                }
                textureMap_.insert(nodeId + QStringLiteral("_out"), currentInput_);
                continue;
            }
            if (builtin && op == QStringLiteral("_read3d")) {
                const QJsonValue tex3d = stepArgs.value(QStringLiteral("tex3d"));
                const QJsonValue geo = stepArgs.value(QStringLiteral("geo"));
                if (tex3d.isObject()) {
                    const QJsonObject t = tex3d.toObject();
                    const QString kind = t.value(QStringLiteral("kind")).toString();
                    const QString type = t.value(QStringLiteral("type")).toString();
                    if (kind == QStringLiteral("vol") || type == QStringLiteral("VolRef")) {
                        currentInput3d_ = QStringLiteral("global_") + t.value(QStringLiteral("name")).toString();
                    } else {
                        const QJsonValue nameVal = t.value(QStringLiteral("name"));
                        currentInput3d_ = nameVal.isString() ? nameVal.toString() : QString();
                    }
                }
                if (geo.isObject()) {
                    const QJsonObject g = geo.toObject();
                    const QString kind = g.value(QStringLiteral("kind")).toString();
                    const QString type = g.value(QStringLiteral("type")).toString();
                    if (kind == QStringLiteral("geo") || type == QStringLiteral("GeoRef")) {
                        currentInputGeo_ = QStringLiteral("global_") + g.value(QStringLiteral("name")).toString();
                    } else {
                        const QJsonValue nameVal = g.value(QStringLiteral("name"));
                        currentInputGeo_ = nameVal.isString() ? nameVal.toString() : QString();
                    }
                }
                // Resolve the producer scope after all plans have been expanded: readers may
                // precede writers to consume the previous frame. Preserve the writer visible
                // at this read; a later filter may rewrite the surface without owning its size.
                if (!currentInput3d_.isEmpty()) {
                    currentVolumeSizeParam_ = volumeSizeParam_;
                    QJsonObject read;
                    read.insert(QStringLiteral("surface"), currentInput3d_);
                    QJsonValue size = 64;
                    if (writtenVolumes_.contains(currentInput3d_)) {
                        const QJsonObject writer = writtenVolumes_.value(currentInput3d_);
                        read.insert(QStringLiteral("writer"), writer);
                        size = writer.value(QStringLiteral("value"));
                    }
                    readVolumes_.insert(volumeSizeParam_, read);
                    pipelineUniforms_.insert(QStringLiteral("volumeSize"), size);
                    pipelineUniforms_.insert(volumeSizeParam_, size);
                }
                if (!currentInput3d_.isEmpty()) textureMap_.insert(nodeId + QStringLiteral("_out3d"), currentInput3d_);
                if (!currentInputGeo_.isEmpty()) textureMap_.insert(nodeId + QStringLiteral("_outGeo"), currentInputGeo_);
                continue;
            }
            if (builtin && op == QStringLiteral("_write")) {
                const QJsonValue tex = stepArgs.value(QStringLiteral("tex"));
                if (tex.isObject() && !currentInput_.isEmpty()) {
                    const QJsonObject t = tex.toObject();
                    const QString name = t.value(QStringLiteral("name")).toString();
                    if (name != QStringLiteral("none")) {
                        const QString target = QStringLiteral("global_") + name;
                        if (currentInput_ != target) {
                            passes_.append(makeBlit(nodeId + QStringLiteral("_write_blit"), currentInput_, target, nodeId, temp, true));
                            ensureBlitProgram();
                            lastWrittenSurface_ = name;
                            QJsonObject twt;
                            twt.insert(QStringLiteral("kind"), t.value(QStringLiteral("kind")));
                            twt.insert(QStringLiteral("name"), name);
                            lastInlineWriteTarget_ = twt;
                        }
                    }
                    textureMap_.insert(nodeId + QStringLiteral("_out"), currentInput_);
                }
                continue;
            }
            if (builtin && op == QStringLiteral("_write3d")) {
                const QJsonValue tex3d = stepArgs.value(QStringLiteral("tex3d"));
                const QJsonValue geo = stepArgs.value(QStringLiteral("geo"));
                if (tex3d.isObject()) {
                    const QString name = tex3d.toObject().value(QStringLiteral("name")).toString();
                    if (name != QStringLiteral("none") && !currentInput3d_.isEmpty()) {
                        const QString targetVol = QStringLiteral("global_") + name;
                        exportedTextures_.insert(targetVol, currentInput3d_);
                        if (textureSpecs_.contains(currentInput3d_)) {
                            textureSpecs_.insert(targetVol, textureSpecs_.value(currentInput3d_));
                        }
                        if (pipelineUniforms_.contains(QStringLiteral("volumeSize"))) {
                            QJsonObject writer;
                            writer.insert(QStringLiteral("param"), currentVolumeSizeParam_);
                            writer.insert(QStringLiteral("value"), pipelineUniforms_.value(QStringLiteral("volumeSize")));
                            writtenVolumes_.insert(targetVol, writer);
                        }
                        if (currentInput3d_ != targetVol) {
                            passes_.append(makeBlit(nodeId + QStringLiteral("_write3d_vol_blit"), currentInput3d_, targetVol, nodeId, temp, true));
                            ensureBlitProgram();
                        }
                    }
                }
                if (geo.isObject()) {
                    const QString name = geo.toObject().value(QStringLiteral("name")).toString();
                    if (name != QStringLiteral("none") && !currentInputGeo_.isEmpty()) {
                        const QString targetGeo = QStringLiteral("global_") + name;
                        exportedTextures_.insert(targetGeo, currentInputGeo_);
                        if (textureSpecs_.contains(currentInputGeo_)) {
                            textureSpecs_.insert(targetGeo, textureSpecs_.value(currentInputGeo_));
                        }
                        if (currentInputGeo_ != targetGeo) {
                            passes_.append(makeBlit(nodeId + QStringLiteral("_write3d_geo_blit"), currentInputGeo_, targetGeo, nodeId, temp, true));
                        }
                    }
                }
                textureMap_.insert(nodeId + QStringLiteral("_out"), currentInput_);
                textureMap_.insert(nodeId + QStringLiteral("_out3d"), currentInput3d_);
                textureMap_.insert(nodeId + QStringLiteral("_outGeo"), currentInputGeo_);
                continue;
            }
            if (builtin && (op == QStringLiteral("_subchain_begin") || op == QStringLiteral("_subchain_end"))) {
                registerPassthrough(nodeId);
                continue;
            }

            lastInlineWriteTarget_ = QJsonValue(QJsonValue::Null);

            if (stepArgs.value(QStringLiteral("_skip")).toBool(false)) {
                registerPassthrough(nodeId);
                continue;
            }

            const QString effectName = op;
            const QJsonObject effectDef = registry_.getEffect(effectName);
            if (!registry_.hasEffect(effectName)) {
                QJsonObject err;
                err.insert(QStringLiteral("message"), QStringLiteral("Effect '%1' not found").arg(effectName));
                err.insert(QStringLiteral("step"), step);
                errors_.append(err);
                continue;
            }

            expandEffectStep(effectDef, step, stepArgs, effectName, nodeId, temp, stepPos, plan);
        }

        // final chain output (reference/03 §4.11)
        const QJsonValue writeVal = plan.value(QStringLiteral("write"));
        if (writeVal.isObject() && !currentInput_.isEmpty()) {
            const QJsonObject w = writeVal.toObject();
            const QString outName = w.value(QStringLiteral("name")).toString();
            lastWrittenSurface_ = outName;
            bool alreadyWritten = false;
            if (lastInlineWriteTarget_.isObject()) {
                const QJsonObject t = lastInlineWriteTarget_.toObject();
                alreadyWritten = t.value(QStringLiteral("kind")).toString() == QStringLiteral("output")
                                  && t.value(QStringLiteral("name")).toString() == outName;
            }
            if (alreadyWritten) return;
            const QString targetSurface = QStringLiteral("global_") + outName;
            if (currentInput_ != targetSurface) {
                passes_.append(makeBlit(QStringLiteral("final_blit_") + outName, currentInput_, targetSurface, QString(), 0, false));
                ensureBlitProgram();
            }
        }
    }

    // reference/03 §4.4-§4.10 — one real effect step.
    void expandEffectStep(const QJsonObject& effectDef, const QJsonObject& step, const QJsonObject& stepArgs,
                           const QString& effectName, const QString& nodeId, int temp, int stepPos, const QJsonObject& plan) {
        QMap<QString, QString> scopedParamMap;
        claimNodeId_ = nodeId;
        currentEffectDef_ = effectDef;
        currentStep_ = step;
        currentStepArgs_ = stepArgs;
        stepIdentity_ = stepElementIdentity(step, stepArgs);
        currentStateKey_ = elementStateKey(stepIdentity_, effectName);
        stepOwnState_ = QJsonObject();
        stepShared_ = QJsonObject();
        stepElementState_ = QJsonObject();
        stepStateId_ = !currentStateKey_.isEmpty() ? currentStateKey_ : nodeId;
        nodePrivateScopes_.clear();
        inlineBoundInputs_.clear();
        inlineBoundVolume_ = false;
        inlineBoundGeo_ = false;
        stepColorModeUniforms_.clear();
        if (!currentStateKey_.isEmpty()) {
            instanceScopeId_ = currentStateKey_;
        } else {
            instanceScopeId_ = seenEffects_.contains(effectName) ? chainScopeId_ + QLatin1Char('_') + nodeId : chainScopeId_;
        }
        seenEffects_.insert(effectName);
        ownedTextures_.clear();
        for (const QString& name : effectDef.value(QStringLiteral("textures")).toObject().keys()) ownedTextures_.insert(name);
        for (const QString& name : effectDef.value(QStringLiteral("textures3d")).toObject().keys()) ownedTextures_.insert(name);
        for (const QJsonValue& passValue : effectDef.value(QStringLiteral("passes")).toArray()) {
            const QJsonObject outputs = passValue.toObject().value(QStringLiteral("outputs")).toObject();
            for (auto it = outputs.constBegin(); it != outputs.constEnd(); ++it) {
                if (it.value().isString()) ownedTextures_.insert(it.value().toString());
            }
        }
        const bool isInlineStarter = !legacy1x_ && step.value(QStringLiteral("inlineStarter")).toBool(false);
        const QJsonValue stepFromVal = step.value(QStringLiteral("from"));
        if (isInlineStarter && !stepFromVal.isNull() && !stepFromVal.isUndefined()) {
            const QString prevNodeId = nodeIdOf(stepFromVal.toInt());
            QString upstream2d = textureMap_.value(prevNodeId + QStringLiteral("_out"));
            if (upstream2d.isEmpty()) upstream2d = currentInput_;
            QString upstream3d = textureMap_.value(prevNodeId + QStringLiteral("_out3d"));
            if (upstream3d.isEmpty()) upstream3d = currentInput3d_;
            QString upstreamGeo = textureMap_.value(prevNodeId + QStringLiteral("_outGeo"));
            if (upstreamGeo.isEmpty()) upstreamGeo = currentInputGeo_;
            QSet<QString> authoredSet;
            const QJsonValue authoredVal = step.value(QStringLiteral("authoredInputs"));
            if (authoredVal.isArray()) {
                for (const QJsonValue& av : authoredVal.toArray()) {
                    if (av.isString()) authoredSet.insert(av.toString());
                }
            }
            const QJsonObject globalsObj = effectDef.value(QStringLiteral("globals")).toObject();
            const QStringList globalOrder = orderedGlobalKeys(registry_, effectName, globalsObj);
            bool bound2d = false;
            for (const QString& gName : globalOrder) {
                if (authoredSet.contains(gName)) continue;
                const QJsonObject gDef = globalsObj.value(gName).toObject();
                const QString gType = gDef.value(QStringLiteral("type")).toString();
                if (gType == QStringLiteral("surface") && !bound2d && !upstream2d.isEmpty()) {
                    inlineBoundInputs_.insert(gName, upstream2d);
                    bound2d = true;
                } else if (gType == QStringLiteral("volume") && !inlineBoundVolume_ && !upstream3d.isEmpty()) {
                    inlineBoundInputs_.insert(gName, upstream3d);
                    inlineBoundVolume_ = true;
                } else if (gType == QStringLiteral("geometry") && !inlineBoundGeo_ && !upstreamGeo.isEmpty()) {
                    inlineBoundInputs_.insert(gName, upstreamGeo);
                    inlineBoundGeo_ = true;
                }
            }
        }
        const QJsonObject textures = effectDef.value(QStringLiteral("textures")).toObject();
        currentCreatesParticleTextures_ = textures.contains(QStringLiteral("global_xyz"));
        if (currentCreatesParticleTextures_) {
            currentParticlePipelineId_ = stepStateId_;
            currentParticleOwner_ = {step.value(QStringLiteral("temp")), effectName, stepIdentity_,
                                     currentStateKey_.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(currentStateKey_)};
            currentInputXyz_.clear();
            currentInputVel_.clear();
            currentInputRgba_.clear();
            currentParticleHeightTex_.clear();
            currentParticleDiffuseTex_.clear();
            currentParticleFieldActive_ = 0;
            currentParticleDiffuseActive_ = 0;
            pipelineUniforms_.remove(QStringLiteral("fieldActive"));
            pipelineUniforms_.remove(QStringLiteral("diffuseActive"));
            auto resolveEmitterSurface = [&](const QString& paramName) -> QString {
                if (inlineBoundInputs_.contains(paramName)) return inlineBoundInputs_.value(paramName);
                if (stepArgs.contains(paramName)) return resolveSurfaceArgValue(stepArgs.value(paramName));
                return QString();
            };
            const QString hTex = resolveEmitterSurface(QStringLiteral("heightTex"));
            if (!hTex.isEmpty()) {
                currentParticleHeightTex_ = hTex;
                currentParticleFieldActive_ = 1;
            }
            const QString dTex = resolveEmitterSurface(QStringLiteral("diffuseTex"));
            if (!dTex.isEmpty()) {
                currentParticleDiffuseTex_ = dTex;
                currentParticleDiffuseActive_ = 1;
            }
        }
        const bool declaresVolumeSize = effectDef.value(QStringLiteral("globals")).toObject().contains(QStringLiteral("volumeSize"));
        inheritsUpstreamVolumeSize_ = declaresVolumeSize && !currentInput3d_.isEmpty()
            && !isInlineStarter && pipelineUniforms_.contains(QStringLiteral("volumeSize"));
        ownsVolumeSize_ = declaresVolumeSize && !inheritsUpstreamVolumeSize_;
        stepVolumeSizeParam_ = currentVolumeSizeParam_;
        if (ownsVolumeSize_) {
            if (!currentStateKey_.isEmpty()) {
                stepVolumeSizeParam_ = QStringLiteral("volumeSize_") + currentStateKey_;
            } else {
                stepVolumeSizeParam_ = claimSizeParam(volumeSizeParam_, true);
            }
            currentVolumeSizeParam_ = stepVolumeSizeParam_;
        }
        inheritsUpstreamStateSize_ = !currentParticlePipelineId_.isEmpty()
            && !currentCreatesParticleTextures_ && pipelineUniforms_.contains(QStringLiteral("stateSize"));

        // 2. Compile-time defines (§4.5) — see file header for the
        // verified GLOBAL-name sort (not define-name).
        QJsonObject compileTimeDefines;
        QString programDefineSuffix;
        collectDefines(effectDef, stepArgs, compileTimeDefines, programDefineSuffix);

        // 3. Program collection (§4.6). The reference keys this off `effectDef.shaders`, an
        // effect-instance field its live browser runtime populates by FETCHING each pass's
        // .glsl/.frag/.vert over HTTP (canvas.js loadEffectShaders()) before the effect is
        // ever registered. This port's effect JSON never carries embedded shader source at all
        // (byte-identical .frag files load from disk by namespace/func/progName convention
        // instead — ARCHITECTURE.md "Shader corpus"), so there is no `shaders` field to iterate.
        // Derive the same unique-progName set directly from `passes[].program` instead — the
        // backend never reads shader source out of `programs_` either way (graph.h: "the
        // backend never reads shader source from it"), only `uniformLayout`/`defines`.
        QSet<QString> progNames;
        for (const QJsonValue& pv : effectDef.value(QStringLiteral("passes")).toArray()) {
            const QString p = pv.toObject().value(QStringLiteral("program")).toString();
            if (!p.isEmpty()) progNames.insert(p);
        }
        for (const QString& progName : progNames) {
            const QString uniqueProgName = nodeId + QLatin1Char('_') + progName + programDefineSuffix;
            if (programs_.contains(uniqueProgName)) continue;
            QJsonValue layout = effectDef.value(QStringLiteral("uniformLayouts")).toObject().value(progName);
            if (!layout.isObject()) layout = effectDef.value(QStringLiteral("uniformLayout"));
            QJsonObject entry;
            entry.insert(QStringLiteral("uniformLayout"), layout.isObject() ? layout : QJsonValue(QJsonObject()));
            entry.insert(QStringLiteral("defines"), compileTimeDefines);
            programs_.insert(uniqueProgName, entry);
        }

        // 4. Texture-spec collection, 2D then 3D (§6).
        collectTextures2d(effectDef, nodeId, scopedParamMap);
        collectTextures3d(effectDef, nodeId);
        const QJsonValue fromVal = step.value(QStringLiteral("from"));
        if (!fromVal.isNull() && !fromVal.isUndefined()) {
            currentInput_ = textureMap_.value(nodeIdOf(fromVal.toInt()) + QStringLiteral("_out"));
        }

        // 6. Globals -> pipelineUniforms defaults + colorMode (§4.7).
        applyGlobalDefaults(effectDef, stepArgs, effectName);

        // 7/8. Args two passes (§4.8).
        QSet<QString> colorModeControlled;
        argsFirstPass(effectDef, stepArgs, colorModeControlled);
        argsSecondPass(effectDef, stepArgs, colorModeControlled);

        // 9. Per-pass expansion (§4.9).
        expandPasses(effectDef, step, stepArgs, effectName, nodeId, temp, stepPos, plan,
                     compileTimeDefines, programDefineSuffix, scopedParamMap);

        if (step.value(QStringLiteral("inlineStarter")).toBool(false)) clearReplacedChannels(effectDef, nodeId);
        updateCursorsAfterPasses(effectDef, nodeId, step.value(QStringLiteral("from")));
        QJsonObject record;
        record.insert(QStringLiteral("op"), effectName);
        record.insert(QStringLiteral("state"), stepOwnState_);
        if (!stepShared_.isEmpty()) record.insert(QStringLiteral("shared"), stepShared_);
        stepStateKeys_.insert(QString::number(temp), record);
        if (!currentStateKey_.isEmpty()) {
            QJsonObject element;
            element.insert(QStringLiteral("op"), effectName);
            element.insert(QStringLiteral("key"), currentStateKey_);
            element.insert(QStringLiteral("state"), stepElementState_);
            elementKeys_.insert(stepIdentity_.toString(), element);
        }
    }

    void clearReplacedChannels(const QJsonObject& effectDef, const QString& nodeId) {
        auto declares = [&](const char16_t* field) {
            const QJsonValue value = effectDef.value(QString::fromUtf16(field));
            return value.isString() && !value.toString().isEmpty();
        };
        if (!inlineBoundVolume_ && !declares(u"outputTex3d")
            && textureMap_.value(nodeId + QStringLiteral("_out3d")).isEmpty()) {
            currentInput3d_.clear();
        }
        if (!inlineBoundGeo_ && !declares(u"outputGeo")) currentInputGeo_.clear();
        if (!currentCreatesParticleTextures_ && !declares(u"outputXyz")
            && textureMap_.value(nodeId + QStringLiteral("_outXyz")).isEmpty()
            && !findCooperatingGroupResource(effectDef, QStringLiteral("global_xyz"))) {
            currentInputXyz_.clear();
            currentInputVel_.clear();
            currentInputRgba_.clear();
            currentParticlePipelineId_.clear();
            currentParticleOwner_ = {};
        }
    }

    // reference/03 §4.5. Sorted by GLOBAL name (verified against the live
    // JS source — see file header "PARITY-CRITICAL DEVIATION").
    void collectDefines(const QJsonObject& effectDef, const QJsonObject& stepArgs,
                         QJsonObject& outDefines, QString& outSuffix) {
        const QJsonObject globals = effectDef.value(QStringLiteral("globals")).toObject();
        if (globals.isEmpty()) return;
        QStringList sortedGlobalNames = globals.keys();
        std::sort(sortedGlobalNames.begin(), sortedGlobalNames.end());

        QVector<QPair<QString, QJsonValue>> entries; // (defineName, value), in insertion order
        for (const QString& globalName : sortedGlobalNames) {
            const QJsonObject def = globals.value(globalName).toObject();
            const QJsonValue defineNameVal = def.value(QStringLiteral("define"));
            if (!defineNameVal.isString()) continue;
            const QString defineName = defineNameVal.toString();

            QJsonValue value = def.value(QStringLiteral("default"));
            if (stepArgs.contains(globalName)) {
                value = resolveArgValue(stepArgs.value(globalName));
            }
            value = resolveMemberIfNeeded(std_(), def, value);
            if (!isMissing(value)) {
                entries.append({defineName, value});
            }
        }
        for (const auto& e : entries) {
            outDefines.insert(e.first, e.second);
            outSuffix += QStringLiteral("__") + e.first + QLatin1Char('_') + jsStringOf(e.second);
        }
    }

    const QJsonObject& std_() const { return registry_.enums().std(); }

    void collectTextures2d(const QJsonObject& effectDef, const QString& nodeId, QMap<QString, QString>& scopedParamMap) {
        const QJsonObject textures = effectDef.value(QStringLiteral("textures")).toObject();
        for (auto it = textures.constBegin(); it != textures.constEnd(); ++it) {
            const QString texName = it.key();
            const QJsonObject spec = it.value().toObject();
            const bool isParticleTex = isSharedParticleTex(effectDef, texName);
            const bool shouldScopeAsParticle = isParticleTex && !currentParticlePipelineId_.isEmpty();
            const bool isGlobal = texName.startsWith(QStringLiteral("global_"));
            const QString virtualTexId = isGlobal ? scopeChainTex(texName, nodeId) : (stepStateId_ + QLatin1Char('_') + texName);
            if (!isGlobal) {
                recordState(texName, virtualTexId, true);
            } else if (legacy1x_) {
                recordState(texName, virtualTexId,
                            shouldScopeAsParticle ? currentCreatesParticleTextures_ : isPrivateGlobal(texName));
            }

            const bool hasParamRef = dim::referencesParam(spec.value(QStringLiteral("width")))
                                      || dim::referencesParam(spec.value(QStringLiteral("height")));
            QJsonObject resolvedSpec = spec;
            const bool shouldScopeParams = hasParamRef;
            if (shouldScopeParams) {
                // Node-local textures are always this node's private state;
                // global_ textures only when this effect solely owns them here.
                const bool isPrivateTex = !texName.startsWith(QStringLiteral("global_")) || isPrivateGlobal(texName);
                const QString scopeSuffix = shouldScopeAsParticle
                    ? currentParticlePipelineId_
                    : ((isPrivateTex && !currentStateKey_.isEmpty()) ? currentStateKey_ : chainScopeId_);
                const bool inheritsEmitterState = !currentParticlePipelineId_.isEmpty() && !currentCreatesParticleTextures_;
                const QString stateSizeScope = inheritsEmitterState ? currentParticlePipelineId_ : QString();
                auto claim = [&](const QString& scoped, bool inherit) {
                    if (shouldScopeAsParticle || inherit || (isPrivateTex && !currentStateKey_.isEmpty())) return scoped;
                    return claimSizeParam(scoped, isPrivateTex);
                };
                for (const QString& axis : {QStringLiteral("width"), QStringLiteral("height")}) {
                    const QJsonValue input = spec.value(axis);
                    if (!dim::referencesParam(input)) continue;
                    const QJsonValue output = dim::scope(input, scopeSuffix, scopedParamMap, stateSizeScope,
                                                         stepVolumeSizeParam_, claim, !inheritsEmitterState);
                    resolvedSpec.insert(axis, output);
                    const QString field = input.toObject().contains(QStringLiteral("param"))
                        ? QStringLiteral("param") : QStringLiteral("screenDivide");
                    const QString name = input.toObject().value(field).toString();
                    const bool volume = field == QStringLiteral("param") && name == QStringLiteral("volumeSize");
                    const bool particle = shouldScopeAsParticle || (field == QStringLiteral("param")
                        && name == QStringLiteral("stateSize") && inheritsEmitterState);
                    recordState(name, output.toObject().value(field).toString(),
                                volume ? ownsVolumeSize_ : particle ? currentCreatesParticleTextures_ : isPrivateTex);
                }
            }
            textureSpecs_.insert(virtualTexId, resolvedSpec);
        }
    }

    void collectTextures3d(const QJsonObject& effectDef, const QString& nodeId) {
        const QJsonObject textures3d = effectDef.value(QStringLiteral("textures3d")).toObject();
        for (auto it = textures3d.constBegin(); it != textures3d.constEnd(); ++it) {
            const QString texName = it.key();
            const bool isGlobal = texName.startsWith(QStringLiteral("global_"));
            const QString virtualTexId = isGlobal ? scopeChainTex(texName, nodeId) : (stepStateId_ + QLatin1Char('_') + texName);
            if (!isGlobal || legacy1x_) recordState(texName, virtualTexId, !isGlobal || isPrivateGlobal(texName));
            QJsonObject spec = it.value().toObject();
            spec.insert(QStringLiteral("is3D"), true);
            textureSpecs_.insert(virtualTexId, spec);
        }
    }

    // reference/03 §4.7.
    void applyGlobalDefaults(const QJsonObject& effectDef, const QJsonObject& stepArgs, const QString& effectKey) {
        const QJsonObject globals = effectDef.value(QStringLiteral("globals")).toObject();
        const QStringList order = orderedGlobalKeys(registry_, effectKey, globals);
        for (const QString& globalName : order) {
            const QJsonObject def = globals.value(globalName).toObject();
            const QJsonValue uniformVal = def.value(QStringLiteral("uniform"));
            const QJsonValue defaultVal = def.value(QStringLiteral("default"));
            if (uniformVal.isString() && !isMissing(defaultVal)) {
                const QString uniformName = uniformVal.toString();
                const bool resetOwnVolume = uniformName == QStringLiteral("volumeSize") && ownsVolumeSize_;
                const bool resetOwnState = uniformName == QStringLiteral("stateSize") && currentCreatesParticleTextures_;
                if (resetOwnVolume || resetOwnState || !pipelineUniforms_.contains(uniformName)) {
                    QJsonValue val = resolveMemberIfNeeded(std_(), def, defaultVal);
                    pipelineUniforms_.insert(uniformName, val);
                }
            }
            if (def.value(QStringLiteral("type")).toString() == QStringLiteral("surface")) {
                const QJsonValue cmu = def.value(QStringLiteral("colorModeUniform"));
                if (cmu.isString()) {
                    const QString cmuName = cmu.toString();
                    if (inlineBoundInputs_.contains(globalName)) {
                        stepColorModeUniforms_.insert(cmuName, 1);
                        if (!isParticleForwardedFlag(globalName, cmuName)) {
                            pipelineUniforms_.insert(cmuName, 1);
                        }
                    } else if (shouldInheritParticleSurface(globalName)) {
                        if (globalName == QStringLiteral("heightTex") && cmuName == QStringLiteral("fieldActive")) {
                            stepColorModeUniforms_.insert(QStringLiteral("fieldActive"), currentParticleFieldActive_);
                        } else if (globalName == QStringLiteral("diffuseTex") && cmuName == QStringLiteral("diffuseActive")) {
                            stepColorModeUniforms_.insert(QStringLiteral("diffuseActive"), currentParticleDiffuseActive_);
                        }
                    } else if (!stepArgs.contains(globalName)) {
                        const bool isNone = defaultVal.isString() && defaultVal.toString() == QStringLiteral("none");
                        const int activeVal = isNone ? 0 : 1;
                        stepColorModeUniforms_.insert(cmuName, activeVal);
                        if (!isParticleForwardedFlag(globalName, cmuName)) {
                            pipelineUniforms_.insert(cmuName, activeVal);
                        }
                    }
                }
            }
        }
    }

    // reference/03 §4.8 first pass.
    void argsFirstPass(const QJsonObject& effectDef, const QJsonObject& stepArgs, QSet<QString>& colorModeControlled) {
        const QJsonObject globals = effectDef.value(QStringLiteral("globals")).toObject();
        for (auto it = inlineBoundInputs_.constBegin(); it != inlineBoundInputs_.constEnd(); ++it) {
            const QJsonValue cmu = globals.value(it.key()).toObject().value(QStringLiteral("colorModeUniform"));
            if (cmu.isString()) colorModeControlled.insert(cmu.toString());
        }
        for (auto it = stepArgs.constBegin(); it != stepArgs.constEnd(); ++it) {
            if (inlineBoundInputs_.contains(it.key())) continue;
            if (shouldInheritParticleSurface(it.key())) {
                const QJsonValue cmu = globals.value(it.key()).toObject().value(QStringLiteral("colorModeUniform"));
                if (cmu.isString()) colorModeControlled.insert(cmu.toString());
                continue;
            }
            const QJsonValue arg = it.value();
            if (!isTextureArg(arg)) continue;
            const QJsonObject globalDef = globals.value(it.key()).toObject();
            const QJsonValue cmu = globalDef.value(QStringLiteral("colorModeUniform"));
            if (cmu.isString()) {
                const QString cmuName = cmu.toString();
                const bool isNone = arg.toObject().value(QStringLiteral("name")).toString() == QStringLiteral("none");
                const int activeVal = isNone ? 0 : 1;
                stepColorModeUniforms_.insert(cmuName, activeVal);
                if (!isParticleForwardedFlag(it.key(), cmuName)) {
                    pipelineUniforms_.insert(cmuName, activeVal);
                }
                colorModeControlled.insert(cmuName);
            }
        }
    }

    // reference/03 §4.8 second pass.
    void argsSecondPass(const QJsonObject& effectDef, const QJsonObject& stepArgs, const QSet<QString>& colorModeControlled) {
        const QJsonObject globals = effectDef.value(QStringLiteral("globals")).toObject();
        for (auto it = stepArgs.constBegin(); it != stepArgs.constEnd(); ++it) {
            const QString argName = it.key();
            if (argName == QStringLiteral("_id") || argName == QStringLiteral("_seed")) continue;
            const QJsonValue arg = it.value();
            if (isTextureArg(arg)) continue;

            QString uniformName = argName;
            const QJsonObject globalDef = globals.value(argName).toObject();
            const QJsonValue uniformOverride = globalDef.value(QStringLiteral("uniform"));
            if (uniformOverride.isString()) uniformName = uniformOverride.toString();

            if (colorModeControlled.contains(uniformName)) continue;
            if (uniformName == QStringLiteral("volumeSize") && inheritsUpstreamVolumeSize_) {
                continue;
            }
            if (uniformName == QStringLiteral("stateSize") && inheritsUpstreamStateSize_) {
                continue;
            }
            pipelineUniforms_.insert(uniformName, resolveArgValue(arg));
        }
    }

    void updateCursorsAfterPasses(const QJsonObject& effectDef, const QString& nodeId, const QJsonValue& stepFrom) {
        currentInput_ = textureMap_.value(nodeId + QStringLiteral("_out"));

        const QJsonValue outputTexVal = effectDef.value(QStringLiteral("outputTex"));
        if (outputTexVal.isString() && currentInput_.isEmpty()) {
            const QString internalTexName = outputTexVal.toString();
            if (internalTexName == QStringLiteral("inputTex")) {
                // reference/03 §4.10: restore from the previous node's
                // output when this effect's outputTex declaration is
                // itself just "inputTex" (a 2D passthrough effect).
                if (!stepFrom.isNull() && !stepFrom.isUndefined()) {
                    const QString prevOutKey = nodeIdOf(stepFrom.toInt()) + QStringLiteral("_out");
                    const QString prevOutput = textureMap_.value(prevOutKey);
                    if (!prevOutput.isEmpty()) {
                        textureMap_.insert(nodeId + QStringLiteral("_out"), prevOutput);
                        currentInput_ = prevOutput;
                    }
                }
            } else {
                const QString virtualTexId = internalTexName.startsWith(QStringLiteral("global_"))
                                                  ? scopeChainTex(internalTexName, nodeId)
                                                  : (stepStateId_ + QLatin1Char('_') + internalTexName);
                textureMap_.insert(nodeId + QStringLiteral("_out"), virtualTexId);
                currentInput_ = virtualTexId;
            }
        }

        const QString out3d = textureMap_.value(nodeId + QStringLiteral("_out3d"));
        if (!out3d.isEmpty()) currentInput3d_ = out3d;
        const QString outXyz = textureMap_.value(nodeId + QStringLiteral("_outXyz"));
        if (!outXyz.isEmpty()) currentInputXyz_ = outXyz;
        const QString outVel = textureMap_.value(nodeId + QStringLiteral("_outVel"));
        if (!outVel.isEmpty()) currentInputVel_ = outVel;
        const QString outRgba = textureMap_.value(nodeId + QStringLiteral("_outRgba"));
        if (!outRgba.isEmpty()) currentInputRgba_ = outRgba;

        const QJsonValue outputTex3dVal = effectDef.value(QStringLiteral("outputTex3d"));
        if (outputTex3dVal.isString() && out3d.isEmpty()) {
            const QString internalTexName = outputTex3dVal.toString();
            if (internalTexName == QStringLiteral("inputTex3d")) {
                if (!currentInput3d_.isEmpty()) textureMap_.insert(nodeId + QStringLiteral("_out3d"), currentInput3d_);
            } else {
                const QString virtualTexId = internalTexName.startsWith(QStringLiteral("global_"))
                                                  ? scopeChainTex(internalTexName, nodeId)
                                                  : (stepStateId_ + QLatin1Char('_') + internalTexName);
                textureMap_.insert(nodeId + QStringLiteral("_out3d"), virtualTexId);
                currentInput3d_ = virtualTexId;
            }
        }

        const QJsonValue outputGeoVal = effectDef.value(QStringLiteral("outputGeo"));
        if (outputGeoVal.isString()) {
            const QString geoTexName = outputGeoVal.toString();
            if (geoTexName == QStringLiteral("inputGeo")) {
                if (!currentInputGeo_.isEmpty()) textureMap_.insert(nodeId + QStringLiteral("_outGeo"), currentInputGeo_);
            } else {
                const QString virtualGeoId = stepStateId_ + QLatin1Char('_') + geoTexName;
                textureMap_.insert(nodeId + QStringLiteral("_outGeo"), virtualGeoId);
                currentInputGeo_ = virtualGeoId;
            }
        }

        applyAgentPassthrough(effectDef, QStringLiteral("outputXyz"), nodeId, QStringLiteral("_outXyz"), QStringLiteral("inputXyz"),
                               outXyz, currentInputXyz_);
        applyAgentPassthrough(effectDef, QStringLiteral("outputVel"), nodeId, QStringLiteral("_outVel"), QStringLiteral("inputVel"),
                               outVel, currentInputVel_);
        applyAgentPassthrough(effectDef, QStringLiteral("outputRgba"), nodeId, QStringLiteral("_outRgba"), QStringLiteral("inputRgba"),
                               outRgba, currentInputRgba_);
    }

    void applyAgentPassthrough(const QJsonObject& effectDef, const QString& declKey, const QString& nodeId,
                                const QString& outSuffix, const QString& reuseKeyword, const QString& already,
                                QString& cursor) {
        if (!already.isEmpty()) return; // out* already set this step (§4.10 `!outXyz` guard)
        const QJsonValue declVal = effectDef.value(declKey);
        if (!declVal.isString()) return;
        const QString texName = declVal.toString();
        if (texName == reuseKeyword) {
            if (!cursor.isEmpty()) textureMap_.insert(nodeId + outSuffix, cursor);
        } else {
            const QString virtualId = texName.startsWith(QStringLiteral("global_")) ? scopeChainTex(texName, nodeId)
                                                                                     : (stepStateId_ + QLatin1Char('_') + texName);
            textureMap_.insert(nodeId + outSuffix, virtualId);
            cursor = virtualId;
        }
    }

    // reference/03 §4.9 — builds each Pass for this effect step.
    void expandPasses(const QJsonObject& effectDef, const QJsonObject& step, const QJsonObject& stepArgs,
                       const QString& effectName, const QString& nodeId, int temp, int stepPos, const QJsonObject& plan,
                       const QJsonObject& compileTimeDefines, const QString& programDefineSuffix,
                       QMap<QString, QString>& scopedParamMap) {
        const QJsonArray effectPasses = effectDef.value(QStringLiteral("passes")).toArray();
        const QJsonObject globals = effectDef.value(QStringLiteral("globals")).toObject();
        const QStringList orderedGlobals = orderedGlobalKeys(registry_, effectName, globals);

        const QString rawJson = QString::fromUtf8(registry_.rawJson(effectName));
        const QVector<PassKeyOrder> keyOrders = rawJson.isEmpty() ? QVector<PassKeyOrder>() : passKeyOrders(rawJson);

        // Uniform names gated by ANY pass's conditions.runIf/skipIf (reference expander.js
        // `conditionalUniforms`). A choice-bearing global normally has NO uniformSpecs entry
        // (percentage-based automation scaling doesn't apply to a discrete selector) — but a
        // conditional selector like viewMode/blendMode/shapeMode must resolve to the SAME
        // integer in every shader pass and in CPU-side pass selection, so it gets one anyway.
        QSet<QString> conditionalUniforms;
        for (const QJsonValue& pv : effectPasses) {
            const QJsonObject cond = pv.toObject().value(QStringLiteral("conditions")).toObject();
            for (const QJsonValue& c : cond.value(QStringLiteral("runIf")).toArray()) {
                conditionalUniforms.insert(c.toObject().value(QStringLiteral("uniform")).toString());
            }
            for (const QJsonValue& c : cond.value(QStringLiteral("skipIf")).toArray()) {
                conditionalUniforms.insert(c.toObject().value(QStringLiteral("uniform")).toString());
            }
        }

        for (int i = 0; i < effectPasses.size(); ++i) {
            const QJsonObject passDef = effectPasses.at(i).toObject();

            ExpandedPass pass;
            pass.id = QStringLiteral("%1_pass_%2").arg(nodeId).arg(i);
            pass.program = QStringLiteral("%1_%2%3").arg(nodeId, passDef.value(QStringLiteral("program")).toString(), programDefineSuffix);
            pass.entryPoint = passDef.value(QStringLiteral("entryPoint"));
            pass.drawMode = passDef.value(QStringLiteral("drawMode"));
            pass.drawBuffers = passDef.value(QStringLiteral("drawBuffers"));
            pass.count = passDef.value(QStringLiteral("count"));
            pass.countUniform = passDef.value(QStringLiteral("countUniform"));
            pass.repeat = passDef.value(QStringLiteral("repeat"));
            pass.blend = passDef.value(QStringLiteral("blend"));
            pass.conditions = passDef.value(QStringLiteral("conditions"));
            pass.workgroups = passDef.value(QStringLiteral("workgroups"));
            pass.storageBuffers = passDef.value(QStringLiteral("storageBuffers"));
            pass.storageTextures = passDef.value(QStringLiteral("storageTextures"));
            // Pass-field propagation (reference fa83eeabf): copied verbatim.
            pass.passName = passDef.value(QStringLiteral("name"));
            pass.passType = passDef.value(QStringLiteral("type"));
            pass.clear = passDef.value(QStringLiteral("clear"));
            pass.viewport = passDef.value(QStringLiteral("viewport"));
            pass.samplerTypes = passDef.value(QStringLiteral("samplerTypes"));

            // Pass-level compile-time defines (reference/03-era `.flatMap()` per-variant pass
            // cloning: several clones of the same `program` name, each carrying its own
            // `defines`, e.g. pointsBillboardRender's deposit_0/deposit_1/depositDefocus_1/...).
            // Mirrors reference expander.js: append a sorted-key suffix to the program cache id
            // and, on first use, clone the base (node-level) program entry with defines =
            // {...compileTimeDefines, ...passDef.defines}. `pass.passDefines` ALSO carries the
            // resolved value directly (consumed by normalizePass()/toRawPassJson()) rather than
            // requiring every caller to re-derive it from `programs_[pass.program]`.
            if (!compileTimeDefines.isEmpty()) pass.passDefines = compileTimeDefines;
            const QJsonValue passDefinesVal = passDef.value(QStringLiteral("defines"));
            if (passDefinesVal.isObject() && !passDefinesVal.toObject().isEmpty()) {
                const QJsonObject passDefines = passDefinesVal.toObject();
                const QJsonValue baseProgramVal = programs_.value(pass.program);
                QStringList defineKeys = passDefines.keys();
                std::sort(defineKeys.begin(), defineKeys.end());
                QString passDefineSuffix;
                for (const QString& k : defineKeys) {
                    passDefineSuffix += QStringLiteral("__") + k + QLatin1Char('_') + jsStringOf(passDefines.value(k));
                }
                pass.program += passDefineSuffix;
                QJsonObject mergedDefines = compileTimeDefines;
                for (auto dit = passDefines.constBegin(); dit != passDefines.constEnd(); ++dit) {
                    mergedDefines.insert(dit.key(), dit.value());
                }
                pass.passDefines = mergedDefines;
                if (baseProgramVal.isObject() && !programs_.contains(pass.program)) {
                    QJsonObject clonedEntry = baseProgramVal.toObject();
                    clonedEntry.insert(QStringLiteral("defines"), mergedDefines);
                    programs_.insert(pass.program, clonedEntry);
                }
            }

            pass.effectKey = effectName;
            const QJsonValue funcVal = effectDef.value(QStringLiteral("func"));
            pass.effectFunc = funcVal.isString() && !funcVal.toString().isEmpty() ? funcVal : QJsonValue(effectName);
            const QJsonValue nsVal = effectDef.value(QStringLiteral("namespace"));
            pass.effectNamespace = (nsVal.isString() && !nsVal.toString().isEmpty()) ? nsVal : QJsonValue(QJsonValue::Null);
            pass.nodeId = nodeId;
            pass.stateId = currentStateKey_;
            pass.stepIndex = temp;

            pass.inheritsVolumeSize = inheritsUpstreamVolumeSize_;
            pass.inheritsStateSize = inheritsUpstreamStateSize_;

            pass.uniforms = pipelineUniforms_;
            for (auto scIt = stepColorModeUniforms_.constBegin(); scIt != stepColorModeUniforms_.constEnd(); ++scIt) {
                pass.uniforms.insert(scIt.key(), scIt.value());
            }

            // step 5: defaults fill
            for (const QString& gk : orderedGlobals) {
                const QJsonObject def = globals.value(gk).toObject();
                const QJsonValue uniformVal = def.value(QStringLiteral("uniform"));
                const QJsonValue defaultVal = def.value(QStringLiteral("default"));
                if (!uniformVal.isString() || isMissing(defaultVal)) continue;
                const QString uName = uniformVal.toString();
                if (pass.uniforms.contains(uName)) continue;
                QJsonValue val = resolveMemberIfNeeded(std_(), def, defaultVal);
                pass.uniforms.insert(uName, val);
                pipelineUniforms_.insert(uName, val);
            }

            // step 6: uniformSpecs
            pass.hasUniformSpecs = true;
            for (const QString& gk : orderedGlobals) {
                const QJsonObject def = globals.value(gk).toObject();
                const QJsonValue uniformVal = def.value(QStringLiteral("uniform"));
                const QString uName = uniformVal.isString() ? uniformVal.toString() : gk;
                const QString type = def.value(QStringLiteral("type")).toString();
                const bool hasChoices = def.value(QStringLiteral("choices")).isObject();
                if ((type == QStringLiteral("float") || type == QStringLiteral("int")) && !hasChoices) {
                    QJsonObject range;
                    range.insert(QStringLiteral("type"), type);
                    const QJsonValue minVal = def.value(QStringLiteral("min"));
                    const QJsonValue maxVal = def.value(QStringLiteral("max"));
                    range.insert(QStringLiteral("min"), minVal.isDouble() ? minVal : QJsonValue(0));
                    range.insert(QStringLiteral("max"), maxVal.isDouble() ? maxVal : QJsonValue(100));
                    pass.uniformSpecs.insert(uName, range);
                } else if (type == QStringLiteral("int") && hasChoices && (!legacy1x_ || conditionalUniforms.contains(uName))) {
                    QJsonObject spec;
                    spec.insert(QStringLiteral("type"), QStringLiteral("int"));
                    if (conditionalUniforms.contains(uName)) {
                        spec.insert(QStringLiteral("legacyRound"), true);
                    }
                    const QJsonValue minVal = def.value(QStringLiteral("min"));
                    const QJsonValue maxVal = def.value(QStringLiteral("max"));
                    if (minVal.isDouble() && maxVal.isDouble()) {
                        spec.insert(QStringLiteral("min"), minVal);
                        spec.insert(QStringLiteral("max"), maxVal);
                    }
                    pass.uniformSpecs.insert(uName, spec);
                } else if (type == QStringLiteral("vec3")) {
                    const QJsonArray min = vec3Bound(def.value(QStringLiteral("min")));
                    const QJsonArray max = vec3Bound(def.value(QStringLiteral("max")));
                    if (min.isEmpty() || max.isEmpty()) continue;
                    QJsonObject range;
                    range.insert(QStringLiteral("type"), type);
                    range.insert(QStringLiteral("min"), min);
                    range.insert(QStringLiteral("max"), max);
                    pass.uniformSpecs.insert(uName, range);
                }
            }

            // step 7: args -> uniforms
            for (auto it = stepArgs.constBegin(); it != stepArgs.constEnd(); ++it) {
                const QString argName = it.key();
                if (argName == QStringLiteral("_id") || argName == QStringLiteral("_seed")) continue;
                const QJsonValue arg = it.value();
                if (isTextureArg(arg)) continue;

                QString uniformName = argName;
                const QJsonObject globalDef = globals.value(argName).toObject();
                const QJsonValue uniformOverride = globalDef.value(QStringLiteral("uniform"));
                if (uniformOverride.isString()) uniformName = uniformOverride.toString();

                bool isControlled = false;
                for (auto git = globals.constBegin(); git != globals.constEnd(); ++git) {
                    if (git.value().toObject().value(QStringLiteral("colorModeUniform")).toString() == uniformName
                        && git.value().toObject().contains(QStringLiteral("colorModeUniform"))) {
                        isControlled = true;
                        break;
                    }
                }
                if (isControlled) continue;
                if (uniformName == QStringLiteral("volumeSize") && inheritsUpstreamVolumeSize_) {
                    continue;
                }
                if (uniformName == QStringLiteral("stateSize") && inheritsUpstreamStateSize_) {
                    continue;
                }
                const QJsonValue resolved = resolveArgValue(arg);
                pass.uniforms.insert(uniformName, resolved);
                pipelineUniforms_.insert(uniformName, resolved);
            }

            // step 8: pass-level uniform wiring
            const QJsonObject passDefUniforms = passDef.value(QStringLiteral("uniforms")).toObject();
            for (auto it = passDefUniforms.constBegin(); it != passDefUniforms.constEnd(); ++it) {
                const QString uniformName = it.key();
                // A literal number specializes draws that share a program (e.g. depthMerge's
                // per-clone `runLength`), without exposing internal pass selection as a DSL
                // arg — reference expander.js: `if (typeof globalRef === 'number') { ...; continue }`.
                if (it.value().isDouble()) {
                    pass.uniforms.insert(uniformName, it.value());
                    continue;
                }
                const QString globalRef = it.value().toString();
                // Record a renamed mapping so runtime parameter updates reach
                // this shader uniform too (reference bd773801, expander.js:
                // `if (globalRef !== uniformName) { ... pass.uniformAliases }`,
                // consumed by runtime/uniform-aliases.js).
                if (!globalRef.isEmpty() && globalRef != uniformName) {
                    pass.uniformAliases.insert(uniformName, globalRef);
                    if (globals.contains(globalRef)) {
                        const QJsonObject gdef = globals.value(globalRef).toObject();
                        if (gdef.value(QStringLiteral("type")).toString() == QStringLiteral("int")
                            && !pass.uniformSpecs.contains(uniformName)) {
                            const QString gUniform = gdef.value(QStringLiteral("uniform")).isString()
                                ? gdef.value(QStringLiteral("uniform")).toString()
                                : globalRef;
                            if (pass.uniformSpecs.contains(gUniform)) {
                                pass.uniformSpecs.insert(uniformName, pass.uniformSpecs.value(gUniform));
                            }
                        }
                    }
                }
                if (pipelineUniforms_.contains(uniformName)) {
                    pass.uniforms.insert(uniformName, pipelineUniforms_.value(uniformName));
                } else if (!globalRef.isEmpty() && pipelineUniforms_.contains(globalRef)) {
                    pass.uniforms.insert(uniformName, pipelineUniforms_.value(globalRef));
                } else if (!globalRef.isEmpty() && globals.contains(globalRef)) {
                    const QJsonObject gdef = globals.value(globalRef).toObject();
                    const QJsonValue gdefault = gdef.value(QStringLiteral("default"));
                    if (!isMissing(gdefault)) {
                        pass.uniforms.insert(uniformName, resolveMemberIfNeeded(std_(), gdef, gdefault));
                    }
                }
            }

            // step 9: palette expansion
            expandPalettes(globals, orderedGlobals, pass);

            // steps 10/11: inputs / outputs
            mapInputs(effectDef, passDef, step, stepArgs, nodeId, plan, i, keyOrders, pass);
            mapOutputs(passDef, nodeId, plan, i, effectPasses.size(), stepPos, keyOrders, pass);

            // step 12: scoped-param propagation
            for (auto spIt = scopedParamMap.constBegin(); spIt != scopedParamMap.constEnd(); ++spIt) {
                const QString orig = spIt.key();
                const QString scoped = spIt.value();
                if (pass.uniforms.contains(orig)) {
                    pass.uniforms.insert(scoped, pass.uniforms.value(orig));
                    pipelineUniforms_.insert(scoped, pass.uniforms.value(orig));
                }
            }
            if (!scopedParamMap.isEmpty()) {
                QJsonObject sp;
                for (auto spIt = scopedParamMap.constBegin(); spIt != scopedParamMap.constEnd(); ++spIt) sp.insert(spIt.key(), spIt.value());
                pass.scopedParams = sp;
            }

            passes_.append(pass);
        }
    }

    void expandPalettes(const QJsonObject& globals, const QStringList& orderedGlobals, ExpandedPass& pass) {
        for (const QString& gk : orderedGlobals) {
            const QJsonObject def = globals.value(gk).toObject();
            if (def.value(QStringLiteral("type")).toString() != QStringLiteral("palette")) continue;
            const QJsonValue uniformVal = def.value(QStringLiteral("uniform"));
            const QString uName = uniformVal.isString() ? uniformVal.toString() : gk;
            const QJsonValue indexVal = pass.uniforms.value(uName);
            if (!indexVal.isDouble()) continue;
            const QJsonObject expanded = expandPaletteVectors(static_cast<int>(indexVal.toDouble()));
            if (expanded.isEmpty()) continue;
            for (auto it = expanded.constBegin(); it != expanded.constEnd(); ++it) {
                if (pass.uniforms.contains(it.key())) {
                    pass.uniforms.insert(it.key(), it.value());
                    pipelineUniforms_.insert(it.key(), it.value());
                }
            }
        }
    }

    // reference/07 palette expansion — implemented in expander.cpp
    // directly (small, single caller); table lives inline below.
    static QJsonObject expandPaletteVectors(int index);

    // reference/03 §5.1
    void mapInputs(const QJsonObject& effectDef, const QJsonObject& passDef, const QJsonObject& step,
                    const QJsonObject& stepArgs, const QString& nodeId, const QJsonObject& plan, int passIndex,
                    const QVector<PassKeyOrder>& keyOrders, ExpandedPass& pass) {
        const QJsonObject inputs = passDef.value(QStringLiteral("inputs")).toObject();
        if (inputs.isEmpty()) return;
        QStringList order = (passIndex < keyOrders.size() && keyOrders.at(passIndex).inputs.size() == inputs.size())
                                 ? keyOrders.at(passIndex).inputs
                                 : inputs.keys();

        for (const QString& uniformName : order) {
            const QJsonValue texRefVal = inputs.value(uniformName);
            if (!texRefVal.isString()) continue;
            const QString texRef = texRefVal.toString();

            bool intPrefixOk = false;
            if (texRef.size() >= 2 && texRef.at(0) == QLatin1Char('o')) {
                const QChar c1 = texRef.at(1);
                intPrefixOk = c1 >= QLatin1Char('0') && c1 <= QLatin1Char('9');
            }
            const bool isPipelineInput = texRef == QStringLiteral("inputTex") || intPrefixOk;

            QString resolved;
            if (isPipelineInput) {
                resolved = !currentInput_.isEmpty() ? currentInput_ : texRef;
            } else if (texRef == QStringLiteral("inputTex3d")) {
                resolved = !currentInput3d_.isEmpty() ? currentInput3d_ : texRef;
            } else if (texRef == QStringLiteral("inputGeo")) {
                resolved = !currentInputGeo_.isEmpty() ? currentInputGeo_ : texRef;
            } else if (texRef == QStringLiteral("inputXyz")) {
                resolved = !currentInputXyz_.isEmpty() ? currentInputXyz_ : texRef;
            } else if (texRef == QStringLiteral("inputVel")) {
                resolved = !currentInputVel_.isEmpty() ? currentInputVel_ : texRef;
            } else if (texRef == QStringLiteral("inputRgba")) {
                resolved = !currentInputRgba_.isEmpty() ? currentInputRgba_ : texRef;
            } else if (texRef == QStringLiteral("noise")) {
                resolved = QStringLiteral("global_noise");
            } else if (texRef == QStringLiteral("midiNoteGrid")) {
                resolved = QStringLiteral("midiNoteGrid");
            } else if (texRef == QStringLiteral("feedback") || texRef == QStringLiteral("selfTex")) {
                const QJsonValue writeVal = plan.value(QStringLiteral("write"));
                if (writeVal.isObject()) {
                    const QJsonObject w = writeVal.toObject();
                    const QString outName = w.value(QStringLiteral("name")).toString();
                    const QString outKind = w.contains(QStringLiteral("kind")) && w.value(QStringLiteral("kind")).isString()
                                                 ? w.value(QStringLiteral("kind")).toString()
                                                 : QStringLiteral("output");
                    const QString prefix = outKind == QStringLiteral("feedback") ? QStringLiteral("feedback") : QStringLiteral("global");
                    resolved = prefix + QLatin1Char('_') + outName;
                } else {
                    resolved = !currentInput_.isEmpty() ? currentInput_ : QStringLiteral("global_inputTex");
                }
            } else if (effectDef.value(QStringLiteral("externalTexture")).isString()
                       && texRef == effectDef.value(QStringLiteral("externalTexture")).toString()) {
                resolved = !currentStateKey_.isEmpty()
                    ? (currentStateKey_ + QLatin1Char('_') + texRef)
                    : (texRef + QStringLiteral("_step_") + QString::number(step.value(QStringLiteral("temp")).toInt()));
                recordState(texRef, resolved, true);
                if (!mediaStepIds_.contains(resolved)) {
                    mediaStepIds_.insert(resolved);
                    QJsonObject media;
                    media.insert(QStringLiteral("textureId"), resolved);
                    media.insert(QStringLiteral("uniform"), uniformName);
                    media.insert(QStringLiteral("stepIndex"), step.value(QStringLiteral("temp")));
                    media.insert(QStringLiteral("effect"), step.value(QStringLiteral("op")));
                    mediaSteps_.append(media);
                }
            } else if (inlineBoundInputs_.contains(texRef)) {
                resolved = inlineBoundInputs_.value(texRef);
            } else if (shouldInheritParticleSurface(texRef)
                       && ((texRef == QStringLiteral("heightTex") && !currentParticleHeightTex_.isEmpty())
                           || (texRef == QStringLiteral("diffuseTex") && !currentParticleDiffuseTex_.isEmpty()))) {
                resolved = (texRef == QStringLiteral("heightTex"))
                    ? currentParticleHeightTex_
                    : currentParticleDiffuseTex_;
            } else if (stepArgs.contains(texRef)) {
                const QJsonValue arg = stepArgs.value(texRef);
                if (arg.isNull() || arg.isUndefined()) {
                    continue; // intentionally unbound
                }
                if (arg.isObject()) {
                    const QJsonObject a = arg.toObject();
                    const QString kind = a.value(QStringLiteral("kind")).toString();
                    if (kind == QStringLiteral("temp")) {
                        resolved = textureMap_.value(nodeIdOf(a.value(QStringLiteral("index")).toInt()) + QStringLiteral("_out"));
                    } else if (kind == QStringLiteral("pipeline")
                               && (a.value(QStringLiteral("name")).toString() == QStringLiteral("inputTex")
                                   || a.value(QStringLiteral("name")).toString() == QStringLiteral("inputColor"))) {
                        resolved = !currentInput_.isEmpty() ? currentInput_ : a.value(QStringLiteral("name")).toString();
                    } else if (kind == QStringLiteral("output") || kind == QStringLiteral("source") || kind == QStringLiteral("vol")
                               || kind == QStringLiteral("geo") || kind == QStringLiteral("xyz") || kind == QStringLiteral("vel")
                               || kind == QStringLiteral("rgba")) {
                        const QString name = a.value(QStringLiteral("name")).toString();
                        resolved = name == QStringLiteral("none") ? QStringLiteral("none") : (QStringLiteral("global_") + name);
                    }
                } else if (arg.isString()) {
                    resolved = resolveGlobalSurfaceRef(arg.toString());
                }
            } else if (effectDef.value(QStringLiteral("globals")).toObject().value(texRef).toObject().contains(QStringLiteral("default"))
                       && !isMissing(effectDef.value(QStringLiteral("globals")).toObject().value(texRef).toObject().value(QStringLiteral("default")))) {
                const QJsonValue defaultValJson = effectDef.value(QStringLiteral("globals")).toObject().value(texRef).toObject().value(QStringLiteral("default"));
                if (defaultValJson.isString()) {
                    const QString defaultVal = defaultValJson.toString();
                    if (defaultVal == QStringLiteral("none")) {
                        resolved = QStringLiteral("none");
                    } else if (defaultVal == QStringLiteral("inputTex") || defaultVal == QStringLiteral("inputColor")) {
                        resolved = !currentInput_.isEmpty() ? currentInput_ : defaultVal;
                    } else if (isSurfaceRef(defaultVal)) {
                        resolved = QStringLiteral("global_") + defaultVal;
                    } else if (defaultVal.startsWith(QStringLiteral("global_"))) {
                        resolved = scopeChainTex(defaultVal, nodeId);
                    } else {
                        resolved = defaultVal;
                    }
                } else {
                    // non-string default for a texRef key with no other match: reference
                    // falls through to the generic branches below since GlobalHasDefault
                    // (JS) only matches STRING defaults implicitly via the branches that
                    // follow (`defaultVal === 'none'` etc. all assume a string). A numeric
                    // default here is not a valid surface ref; fall through to node-local.
                    resolved = stepStateId_ + QLatin1Char('_') + texRef;
                }
            } else if (texRef.startsWith(QStringLiteral("global_"))) {
                resolved = scopeChainTex(texRef, nodeId);
            } else if (texRef == QStringLiteral("outputTex")) {
                resolved = nodeId + QStringLiteral("_out");
            } else {
                resolved = stepStateId_ + QLatin1Char('_') + texRef;
            }

            pass.inputs.append({uniformName, resolved});
        }
    }

    static bool isSurfaceRef(const QString& s) {
        static const QRegularExpression re(QStringLiteral("^(?:o|vol|geo|xyz|vel|rgba)[0-7]$"));
        return re.match(s).hasMatch();
    }

    static QString resolveGlobalSurfaceRef(const QString& name) {
        if (name == QStringLiteral("none")) return name;
        if (name.startsWith(QStringLiteral("global_"))) return name;
        if (isSurfaceRef(name)) return QStringLiteral("global_") + name;
        return name;
    }

    // reference/03 §5.2 + §5.3 last-pass-to-surface optimization.
    void mapOutputs(const QJsonObject& passDef, const QString& nodeId, const QJsonObject& plan, int passIndex,
                     int passCount, int stepPos, const QVector<PassKeyOrder>& keyOrders, ExpandedPass& pass) {
        const QJsonObject outputs = passDef.value(QStringLiteral("outputs")).toObject();
        if (outputs.isEmpty()) return;
        QStringList order = (passIndex < keyOrders.size() && keyOrders.at(passIndex).outputs.size() == outputs.size())
                                 ? keyOrders.at(passIndex).outputs
                                 : outputs.keys();

        const QJsonArray chain = plan.value(QStringLiteral("chain")).toArray();
        const bool isLastStep = stepPos == chain.size() - 1;
        const bool isLastPass = passIndex == passCount - 1;
        const QJsonValue writeVal = plan.value(QStringLiteral("write"));

        for (const QString& attachment : order) {
            const QJsonValue texRefVal = outputs.value(attachment);
            if (!texRefVal.isString()) continue;
            const QString texRef = texRefVal.toString();
            QString virtualTex;

            if (texRef == QStringLiteral("outputTex")) {
                if (isLastStep && isLastPass && writeVal.isObject()) {
                    const QJsonObject w = writeVal.toObject();
                    const QString outName = w.value(QStringLiteral("name")).toString();
                    const QString outKind = w.contains(QStringLiteral("kind")) && w.value(QStringLiteral("kind")).isString()
                                                 ? w.value(QStringLiteral("kind")).toString()
                                                 : QStringLiteral("output");
                    const QString prefix = outKind == QStringLiteral("feedback") ? QStringLiteral("feedback") : QStringLiteral("global");
                    virtualTex = prefix + QLatin1Char('_') + outName;
                    lastWrittenSurface_ = outName;
                } else {
                    virtualTex = nodeId + QStringLiteral("_out");
                }
                textureMap_.insert(virtualTex, virtualTex);
                textureMap_.insert(nodeId + QStringLiteral("_out"), virtualTex);
            } else if (texRef == QStringLiteral("outputTex3d")) {
                virtualTex = nodeId + QStringLiteral("_out3d");
                textureMap_.insert(nodeId + QStringLiteral("_out3d"), virtualTex);
            } else if (texRef == QStringLiteral("outputXyz")) {
                virtualTex = nodeId + QStringLiteral("_outXyz");
                textureMap_.insert(nodeId + QStringLiteral("_outXyz"), virtualTex);
            } else if (texRef == QStringLiteral("outputVel")) {
                virtualTex = nodeId + QStringLiteral("_outVel");
                textureMap_.insert(nodeId + QStringLiteral("_outVel"), virtualTex);
            } else if (texRef == QStringLiteral("outputRgba")) {
                virtualTex = nodeId + QStringLiteral("_outRgba");
                textureMap_.insert(nodeId + QStringLiteral("_outRgba"), virtualTex);
            } else if (texRef == QStringLiteral("inputTex3d")) {
                virtualTex = !currentInput3d_.isEmpty() ? currentInput3d_ : (nodeId + QStringLiteral("_inputTex3d"));
            } else if (texRef == QStringLiteral("inputGeo")) {
                virtualTex = !currentInputGeo_.isEmpty() ? currentInputGeo_ : (nodeId + QStringLiteral("_inputGeo"));
            } else if (texRef == QStringLiteral("inputXyz")) {
                virtualTex = !currentInputXyz_.isEmpty() ? currentInputXyz_ : (nodeId + QStringLiteral("_inputXyz"));
            } else if (texRef == QStringLiteral("inputVel")) {
                virtualTex = !currentInputVel_.isEmpty() ? currentInputVel_ : (nodeId + QStringLiteral("_inputVel"));
            } else if (texRef == QStringLiteral("inputRgba")) {
                virtualTex = !currentInputRgba_.isEmpty() ? currentInputRgba_ : (nodeId + QStringLiteral("_inputRgba"));
            } else if (texRef.startsWith(QStringLiteral("global_"))) {
                virtualTex = scopeChainTex(texRef, nodeId);
            } else if (texRef.startsWith(QStringLiteral("feedback_"))) {
                virtualTex = texRef;
            } else {
                virtualTex = stepStateId_ + QLatin1Char('_') + texRef;
            }

            pass.outputs.append({attachment, virtualTex});
        }
    }
};

// ---------------------------------------------------------------------
// Palette expansion (reference/03 §7, shaders/src/runtime/
// palette-expansion.js — read in full, table transcribed verbatim
// including the non-round floats per that file's own §7 hazard warning).
// Legacy classicNoisedeck support only; a `type:'palette'` global holds a
// 1-based index. mode: 0=none,1=hsv,2=oklab,3=rgb (already in
// classicNoisedeck convention, NOT the same numbering as the modern
// filter/palette 0=rgb/1=hsv/2=oklab — see palette-expansion.js header).
// ---------------------------------------------------------------------

struct PaletteEntry {
    double amp[3];
    double freq[3];
    double offset[3];
    double phase[3];
    int mode;
};

const PaletteEntry kPalettes[55] = {
    /* 1  seventiesShirt */ {{0.76, 0.88, 0.37}, {1, 1, 1}, {0.93, 0.97, 0.52}, {0.21, 0.41, 0.56}, 3},
    /* 2  fiveG          */ {{0.56851584, 0.7740668, 0.23485267}, {1, 1, 1}, {0.5, 0.5, 0.5}, {0.727029, 0.08039695, 0.10427457}, 3},
    /* 3  afterimage     */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.5, 0.5, 0.5}, {0.3, 0.2, 0.2}, 3},
    /* 4  barstow        */ {{0.45, 0.2, 0.1}, {1, 1, 1}, {0.7, 0.2, 0.2}, {0.5, 0.4, 0.0}, 3},
    /* 5  bloob          */ {{0.09, 0.59, 0.48}, {1, 1, 1}, {0.2, 0.31, 0.98}, {0.88, 0.4, 0.33}, 3},
    /* 6  blueSkies      */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.1, 0.4, 0.7}, {0.1, 0.1, 0.1}, 3},
    /* 7  brushedMetal   */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.5, 0.5, 0.5}, {0.0, 0.1, 0.2}, 3},
    /* 8  burningSky     */ {{0.7259015, 0.7004237, 0.9494409}, {1, 1, 1}, {0.63290054, 0.37883538, 0.29405284}, {0.0, 0.1, 0.2}, 3},
    /* 9  california     */ {{0.94, 0.33, 0.27}, {1, 1, 1}, {0.74, 0.37, 0.73}, {0.44, 0.17, 0.88}, 3},
    /* 10 columbia       */ {{1.0, 0.7, 1.0}, {1, 1, 1}, {1.0, 0.4, 0.9}, {0.4, 0.5, 0.6}, 3},
    /* 11 cottonCandy    */ {{0.51, 0.39, 0.41}, {1, 1, 1}, {0.59, 0.53, 0.94}, {0.15, 0.41, 0.46}, 3},
    /* 12 darkSatin      */ {{0.0, 0.0, 0.51}, {1, 1, 1}, {0.0, 0.0, 0.43}, {0.0, 0.0, 0.36}, 1},
    /* 13 dealerHat      */ {{0.83, 0.45, 0.19}, {1, 1, 1}, {0.79, 0.45, 0.35}, {0.28, 0.91, 0.61}, 3},
    /* 14 dreamy         */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.5, 0.5, 0.5}, {0.0, 0.2, 0.25}, 3},
    /* 15 eventHorizon   */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.22, 0.48, 0.62}, {0.1, 0.3, 0.2}, 3},
    /* 16 ghostly        */ {{0.02, 0.92, 0.76}, {1, 1, 1}, {0.51, 0.49, 0.51}, {0.71, 0.23, 0.66}, 1},
    /* 17 grayscale      */ {{0.5, 0.5, 0.5}, {2, 2, 2}, {0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, 3},
    /* 18 hazySunset     */ {{0.79, 0.56, 0.22}, {1, 1, 1}, {0.96, 0.5, 0.49}, {0.15, 0.98, 0.87}, 3},
    /* 19 heatmap        */ {{0.75804377, 0.62868536, 0.2227562}, {1, 1, 1}, {0.35536355, 0.12935615, 0.17060602}, {0.0, 0.25, 0.5}, 3},
    /* 20 hypercolor     */ {{0.79, 0.5, 0.23}, {1, 1, 1}, {0.75, 0.47, 0.45}, {0.08, 0.84, 0.16}, 3},
    /* 21 jester         */ {{0.7, 0.81, 0.73}, {1, 1, 1}, {0.1, 0.22, 0.27}, {0.99, 0.12, 0.94}, 3},
    /* 22 justBlue       */ {{0.5, 0.5, 0.5}, {0.0, 0.0, 1.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 23 justCyan       */ {{0.5, 0.5, 0.5}, {0.0, 1.0, 1.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 24 justGreen      */ {{0.5, 0.5, 0.5}, {0.0, 1.0, 0.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 25 justPurple     */ {{0.5, 0.5, 0.5}, {1.0, 0.0, 1.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 26 justRed        */ {{0.5, 0.5, 0.5}, {1.0, 0.0, 0.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 27 justYellow     */ {{0.5, 0.5, 0.5}, {1.0, 1.0, 0.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 28 mars           */ {{0.74, 0.33, 0.09}, {1, 1, 1}, {0.62, 0.2, 0.2}, {0.2, 0.1, 0.0}, 3},
    /* 29 modesto        */ {{0.56, 0.68, 0.39}, {1, 1, 1}, {0.72, 0.07, 0.62}, {0.25, 0.4, 0.41}, 3},
    /* 30 moss           */ {{0.78, 0.39, 0.07}, {1, 1, 1}, {0.0, 0.53, 0.33}, {0.94, 0.92, 0.9}, 3},
    /* 31 neptune        */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.2, 0.64, 0.62}, {0.15, 0.2, 0.3}, 3},
    /* 32 netOfGems      */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.64, 0.12, 0.84}, {0.1, 0.25, 0.15}, 3},
    /* 33 organic        */ {{0.42, 0.42, 0.04}, {1, 1, 1}, {0.47, 0.27, 0.27}, {0.41, 0.14, 0.11}, 3},
    /* 34 papaya         */ {{0.65, 0.4, 0.11}, {1, 1, 1}, {0.72, 0.45, 0.08}, {0.71, 0.8, 0.84}, 3},
    /* 35 radioactive    */ {{0.62, 0.79, 0.11}, {1, 1, 1}, {0.22, 0.56, 0.17}, {0.15, 0.1, 0.25}, 3},
    /* 36 royal          */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.41, 0.22, 0.67}, {0.2, 0.25, 0.2}, 3},
    /* 37 santaCruz      */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.5, 0.5, 0.5}, {0.25, 0.5, 0.75}, 3},
    /* 38 sherbet        */ {{0.6059281, 0.17591387, 0.17166573}, {1, 1, 1}, {0.5224456, 0.3864609, 0.36020845}, {0.0, 0.25, 0.5}, 3},
    /* 39 sherbetDouble  */ {{0.6059281, 0.17591387, 0.17166573}, {2, 2, 2}, {0.5224456, 0.3864609, 0.36020845}, {0.0, 0.25, 0.5}, 3},
    /* 40 silvermane     */ {{0.42, 0.0, 0.0}, {2, 2, 2}, {0.45, 0.5, 0.42}, {0.63, 1.0, 1.0}, 2},
    /* 41 skykissed      */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.83, 0.6, 0.63}, {0.3, 0.1, 0.0}, 3},
    /* 42 solaris        */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.6, 0.4, 0.1}, {0.3, 0.2, 0.1}, 3},
    /* 43 spooky         */ {{0.46, 0.73, 0.19}, {1, 1, 1}, {0.27, 0.79, 0.78}, {0.27, 0.16, 0.04}, 2},
    /* 44 springtime     */ {{0.67, 0.25, 0.27}, {1, 1, 1}, {0.74, 0.48, 0.46}, {0.07, 0.79, 0.39}, 3},
    /* 45 sproingtime    */ {{0.9, 0.43, 0.34}, {1, 1, 1}, {0.56, 0.69, 0.32}, {0.03, 0.8, 0.4}, 3},
    /* 46 sulphur        */ {{0.73, 0.36, 0.52}, {1, 1, 1}, {0.78, 0.68, 0.15}, {0.74, 0.93, 0.28}, 3},
    /* 47 summoning      */ {{1.0, 0.0, 0.8}, {1, 1, 1}, {0.0, 0.0, 0.0}, {0.0, 0.5, 0.1}, 3},
    /* 48 superhero      */ {{1.0, 0.25, 0.5}, {0.5, 0.5, 0.5}, {0.0, 0.0, 0.25}, {0.5, 0.0, 0.0}, 3},
    /* 49 toxic          */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.26, 0.57, 0.03}, {0.0, 0.1, 0.3}, 3},
    /* 50 tropicalia     */ {{0.28, 0.08, 0.65}, {1, 1, 1}, {0.48, 0.6, 0.03}, {0.1, 0.15, 0.3}, 2},
    /* 51 tungsten       */ {{0.65, 0.93, 0.73}, {1, 1, 1}, {0.31, 0.21, 0.27}, {0.43, 0.45, 0.48}, 3},
    /* 52 vaporwave      */ {{0.9, 0.76, 0.63}, {1, 1, 1}, {0.0, 0.19, 0.68}, {0.43, 0.23, 0.32}, 3},
    /* 53 vibrant        */ {{0.78, 0.63, 0.68}, {1, 1, 1}, {0.41, 0.03, 0.16}, {0.81, 0.61, 0.06}, 3},
    /* 54 vintage        */ {{0.97, 0.74, 0.23}, {1, 1, 1}, {0.97, 0.38, 0.35}, {0.34, 0.41, 0.44}, 3},
    /* 55 vintagePhoto   */ {{0.68, 0.79, 0.57}, {1, 1, 1}, {0.56, 0.35, 0.14}, {0.73, 0.9, 0.99}, 3},
};

QJsonObject Expander::expandPaletteVectors(int index) {
    if (index <= 0 || index > 55) return QJsonObject();
    const PaletteEntry& e = kPalettes[index - 1];
    auto vec3 = [](const double v[3]) {
        QJsonArray a;
        a.append(v[0]);
        a.append(v[1]);
        a.append(v[2]);
        return a;
    };
    QJsonObject out;
    out.insert(QStringLiteral("paletteOffset"), vec3(e.offset));
    out.insert(QStringLiteral("paletteAmp"), vec3(e.amp));
    out.insert(QStringLiteral("paletteFreq"), vec3(e.freq));
    out.insert(QStringLiteral("palettePhase"), vec3(e.phase));
    out.insert(QStringLiteral("paletteMode"), e.mode);
    return out;
}

} // namespace

ExpandResult expand(const QJsonObject& validated, EffectRegistry& registry) {
    const QJsonValue shadersVal = validated.value(QStringLiteral("shaders"));
    const bool legacy1x = shadersVal.isString() && shadersVal.toString().startsWith(QStringLiteral("1"));
    Expander expander(registry, legacy1x);
    const QJsonArray plans = validated.value(QStringLiteral("plans")).toArray();
    const QJsonValue render = validated.value(QStringLiteral("render"));
    return expander.run(plans, render);
}

QJsonObject toRawPassJson(const ExpandedPass& pass) {
    QJsonObject out;
    out.insert(QStringLiteral("id"), pass.id);
    out.insert(QStringLiteral("program"), pass.program);

    if (pass.isBlit) {
        out.insert(QStringLiteral("type"), QStringLiteral("render"));
    } else {
        if (!pass.entryPoint.isUndefined()) out.insert(QStringLiteral("entryPoint"), pass.entryPoint);
        if (!pass.drawMode.isUndefined()) out.insert(QStringLiteral("drawMode"), pass.drawMode);
        if (!pass.drawBuffers.isUndefined()) out.insert(QStringLiteral("drawBuffers"), pass.drawBuffers);
        if (!pass.count.isUndefined()) out.insert(QStringLiteral("count"), pass.count);
        if (!pass.countUniform.isUndefined()) out.insert(QStringLiteral("countUniform"), pass.countUniform);
        if (!pass.repeat.isUndefined()) out.insert(QStringLiteral("repeat"), pass.repeat);
        if (!pass.blend.isUndefined()) out.insert(QStringLiteral("blend"), pass.blend);
        if (!pass.conditions.isUndefined()) out.insert(QStringLiteral("conditions"), pass.conditions);
        if (!pass.workgroups.isUndefined()) out.insert(QStringLiteral("workgroups"), pass.workgroups);
        if (!pass.storageBuffers.isUndefined()) out.insert(QStringLiteral("storageBuffers"), pass.storageBuffers);
        if (!pass.storageTextures.isUndefined()) out.insert(QStringLiteral("storageTextures"), pass.storageTextures);
        // Pass-field propagation (reference fa83eeabf): the same five
        // fields the reference copies, serialized only when authored.
        if (!pass.passName.isUndefined()) out.insert(QStringLiteral("name"), pass.passName);
        if (!pass.passType.isUndefined()) out.insert(QStringLiteral("type"), pass.passType);
        if (!pass.clear.isUndefined()) out.insert(QStringLiteral("clear"), pass.clear);
        if (!pass.viewport.isUndefined()) out.insert(QStringLiteral("viewport"), pass.viewport);
        if (!pass.samplerTypes.isUndefined()) out.insert(QStringLiteral("samplerTypes"), pass.samplerTypes);
    }

    QJsonObject inputs;
    for (const auto& kv : pass.inputs) inputs.insert(kv.first, kv.second);
    out.insert(QStringLiteral("inputs"), inputs);
    QJsonObject outputs;
    for (const auto& kv : pass.outputs) outputs.insert(kv.first, kv.second);
    out.insert(QStringLiteral("outputs"), outputs);
    out.insert(QStringLiteral("uniforms"), pass.uniforms);
    if (!pass.uniformAliases.isEmpty()) out.insert(QStringLiteral("uniformAliases"), pass.uniformAliases);

    if (pass.isBlit) {
        if (!pass.nodeId.isUndefined()) out.insert(QStringLiteral("nodeId"), pass.nodeId);
        if (!pass.stepIndex.isUndefined()) out.insert(QStringLiteral("stepIndex"), pass.stepIndex);
    } else {
        out.insert(QStringLiteral("effectKey"), pass.effectKey);
        out.insert(QStringLiteral("effectFunc"), pass.effectFunc);
        out.insert(QStringLiteral("effectNamespace"), pass.effectNamespace);
        out.insert(QStringLiteral("nodeId"), pass.nodeId);
        out.insert(QStringLiteral("stepIndex"), pass.stepIndex);
        if (!pass.stateId.isEmpty()) out.insert(QStringLiteral("stateId"), pass.stateId);
        if (pass.inheritsVolumeSize) out.insert(QStringLiteral("inheritsVolumeSize"), true);
        if (pass.inheritsStateSize) out.insert(QStringLiteral("inheritsStateSize"), true);
        if (pass.hasUniformSpecs) out.insert(QStringLiteral("uniformSpecs"), pass.uniformSpecs);
        if (!pass.scopedParams.isEmpty()) out.insert(QStringLiteral("scopedParams"), pass.scopedParams);
    }
    return out;
}

} // namespace nm
