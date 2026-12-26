#include "validator.h"
#include "discrete_int.h"
#include "js_number.h"

#include "ast.h"
#include "diagnostics.h"
#include "draws.h"
#include "effect_registry.h"
#include "enums.h"
#include "js_syntax.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <optional>
#include <stdexcept>

namespace nm {

namespace {

// PARITY-CRITICAL behaviors replicated exactly from the reference
// shaders/src/lang/validator.js (source of truth), cross-checked against
// td/noisemaker/compiler/lang/validator.py (registry-passed-in class
// shape; UnsupportedDsl fail-loud sites) and godot/addons/noisemaker/
// compiler/lang/validator.gd (full non-throwing argument-resolution
// fidelity -- used to verify the SHARED logic paths, since godot never
// diverges from the reference there), and spot-verified against the
// reference oracle (NM_REFERENCE_ROOT tools/dump-validate.mjs) for every
// hazard called out below -- see task report "hazards encountered":
//   - `nodeId` in a diagnostic is `node?.id` -- NOT a validator-assigned
//     id. It is present (possibly `null`) IFF the triggering AST node
//     literally has an "id" FIELD, which only Subchain nodes ever do; for
//     every other node type the key is entirely absent after JSON
//     serialization (undefined-valued keys are dropped).
//   - `location` in a diagnostic is `{line, column}` when loc is present:
//     the reference reads `node.loc.column ?? node.loc.col` (upstream
//     e5bd2013), preserving column coordinates with precedence.
//   - ALLOWED_STRING_PARAMS includes the four text fields plus the
//     name/id identity fields accepted by midi() and audio().
//   - "member"-typed params (`def.type === 'member'`, e.g. filter.channel,
//     filter.palette, filter3d.palette3d, synth.osc2d -- FOUR effects
//     total) are the ONLY ones dispatched through the dedicated member
//     resolver; an unrecognized value SILENTLY falls back to the default,
//     NO diagnostic. Every other choices/enum-bearing global (e.g.
//     synth.noise's `type`/`loopOffset`/`colorMode`, any `palette`-typed
//     global) is declared plain "int"/"float"/"palette" and falls through
//     to the NUMERIC resolver's `def.enum`/`def.choices` Ident branches
//     instead, which DO push S003 on failure. Verified against the oracle
//     with both `filter.channel(channel: bogus)` (silent, default 0, no
//     diagnostic) and `noise(type: bogus)` (S003, default 10).
//   - vec2/mat3/palette (and anything else not one of the eight explicitly
//     dispatched types) fall through to the numeric resolver too -- a
//     bare Number argument clamps as a SCALAR even though the default may
//     be an array (verified: synth.media's vec2 imageSize with no
//     override keeps its [1024,1024] array default verbatim; with
//     `imageSize: 5` becomes the scalar 5). The ONE exception is the
//     vec2()/vec4() constructor Call (reference 0553e242):
//     vec2(x, y) on a vec2 parameter and vec4(x, y, z, w) on a color
//     parameter whose default is a 4-component array set the written
//     components; every other form keeps the dispatch above.
//   - `clamp()` requires `typeof min/max === 'number'`; an array-valued
//     min/max (vec3 params' per-component bounds, e.g.
//     render.renderLit3d's cameraPosition min:[-1,-1,-1]) is never used
//     for clamping -- only ever relevant to numeric-typed params, whose
//     min/max are always plain numbers in the catalog, but ported as an
//     explicit type check (not assumed) for fidelity.
//   - Subchain begin/end steps carry NO `iterations` field -- TD's port
//     adds one (an intra-frame ping-pong loop count) that does not exist
//     anywhere in the JS reference; the parser (T8) does not produce an
//     `iterations` key on Subchain nodes either. Not ported.
//   - Control flow (if/elif/else, break, continue, return) compiles to the
//     reference's Branch/Break/Continue/Return plan entries, including the
//     shared temp counter, `evalExpr`'s JSON clone (a non-finite Number
//     condition reads back as null, so it is false) and the TypeError a
//     `let` inside a block raises. Nothing downstream executes these plans:
//     the reference expander fails on them, and so does nm::expand.
//   - `isStarterOp`'s bare-canonical-name fallback branch is
//     STRUCTURALLY DEAD on this catalog: STARTER_OPS (registerStarterOps)
//     is only ever populated with NAMESPACED "<ns>.<func>" keys -- by the
//     real reference (canvas.js's non-lazy path, export-graph.mjs) AND by
//     this port's EffectRegistry -- so a bare query name (the common case
//     for an un-namespaced call) NEVER matches STARTER_OPS directly, and
//     the `parts.length > 1` guard requires the QUERY name to already be
//     dotted. Net effect (verified against the oracle): a starter chain
//     with no explicit write() only produces S006 when reached via an
//     explicit from()-resolved namespace; `search synth\nsolid(...)` with
//     no write() produces ONLY S001, never S006. Ported bug-for-bug.

const QSet<QString>& stateSurfaces() {
    static const QSet<QString> s = {
        QStringLiteral("time"), QStringLiteral("frame"), QStringLiteral("mouse"),
        QStringLiteral("resolution"), QStringLiteral("seed"), QStringLiteral("a"),
    };
    return s;
}

const QSet<QString>& stateValues() {
    static const QSet<QString> s = {
        QStringLiteral("time"),  QStringLiteral("frame"),     QStringLiteral("mouse"), QStringLiteral("resolution"),
        QStringLiteral("seed"),  QStringLiteral("a"),         QStringLiteral("u1"),    QStringLiteral("u2"),
        QStringLiteral("u3"),    QStringLiteral("u4"),        QStringLiteral("s1"),    QStringLiteral("s2"),
        QStringLiteral("b1"),    QStringLiteral("b2"),        QStringLiteral("a1"),    QStringLiteral("a2"),
        QStringLiteral("deltaTime"),
    };
    return s;
}

// !! Do not expand -- strict allowlist for string params (reference
// ALLOWED_STRING_PARAMS; effect fields and input-identity fields only).
const QSet<QString>& allowedStringParams() {
    static const QSet<QString> s = {
        QStringLiteral("text.text"),
        QStringLiteral("text.font"),
        QStringLiteral("text.justify"),
        QStringLiteral("text.style"),
        QStringLiteral("midi.name"),
        QStringLiteral("midi.id"),
        QStringLiteral("audio.name"),
        QStringLiteral("audio.id"),
    };
    return s;
}

const QMap<QString, QStringList>& automationFields() {
    static const QMap<QString, QStringList> fields = {
        {NodeKind::Oscillator,
         {QStringLiteral("oscType"), QStringLiteral("min"), QStringLiteral("max"),
          QStringLiteral("speed"), QStringLiteral("offset"), QStringLiteral("seed")}},
        {NodeKind::Midi,
         {QStringLiteral("channel"), QStringLiteral("mode"), QStringLiteral("min"),
          QStringLiteral("max"), QStringLiteral("sensitivity"), QStringLiteral("name"),
          QStringLiteral("id"), QStringLiteral("cc"), QStringLiteral("nrpn"),
          QStringLiteral("zone"), QStringLiteral("members")}},
        {NodeKind::Audio,
         {QStringLiteral("band"), QStringLiteral("min"), QStringLiteral("max"),
          QStringLiteral("channel"), QStringLiteral("name"), QStringLiteral("id")}},
    };
    return fields;
}

constexpr int kMaxAutomationDepth = 8;
constexpr int kMaxCallDepth = 32;
constexpr int kMaxEvalDepth = 128;

struct DepthGuard {
    int& depth;
    DepthGuard(int& d, int limit) : depth(d) {
        if (++depth > limit) {
            --depth;
            throw std::runtime_error("Maximum call stack size exceeded");
        }
    }
    ~DepthGuard() { --depth; }
    DepthGuard(const DepthGuard&) = delete;
    DepthGuard& operator=(const DepthGuard&) = delete;
};

struct ActiveLetGuard {
    QSet<QString>& active;
    QString key;
    bool inserted = false;
    ActiveLetGuard(QSet<QString>& set, const QString& k) : active(set), key(k) {
        if (!key.isEmpty()) {
            if (active.contains(key)) {
                throw std::runtime_error("Maximum call stack size exceeded");
            }
            active.insert(key);
            inserted = true;
        }
    }
    ~ActiveLetGuard() {
        if (inserted) active.remove(key);
    }
    ActiveLetGuard(const ActiveLetGuard&) = delete;
    ActiveLetGuard& operator=(const ActiveLetGuard&) = delete;
};

QString decodeJsonStringLiteralContent(const QString& raw) {
    QJsonParseError error{};
    const QByteArray encoded = QByteArrayLiteral("[\"") + raw.toUtf8() + QByteArrayLiteral("\"]");
    const QJsonDocument parsed = QJsonDocument::fromJson(encoded, &error);
    if (error.error == QJsonParseError::NoError && parsed.isArray()
        && !parsed.array().isEmpty() && parsed.array().first().isString()) {
        return parsed.array().first().toString();
    }

    QString decoded;
    for (int i = 0; i < raw.size(); ++i) {
        if (raw.at(i) != QLatin1Char('\\') || i + 1 >= raw.size()) {
            decoded.append(raw.at(i));
            continue;
        }
        const QChar next = raw.at(++i);
        if (next == QLatin1Char('n')) decoded.append(QLatin1Char('\n'));
        else if (next == QLatin1Char('r')) decoded.append(QLatin1Char('\r'));
        else if (next == QLatin1Char('t')) decoded.append(QLatin1Char('\t'));
        else if (next == QLatin1Char('b')) decoded.append(QLatin1Char('\b'));
        else if (next == QLatin1Char('f')) decoded.append(QLatin1Char('\f'));
        else if (next == QLatin1Char('v')) decoded.append(QChar(0x0b));
        else if (next == QLatin1Char('0')) decoded.append(QChar(0));
        else if (next == QLatin1Char('\\') || next == QLatin1Char('\'') || next == QLatin1Char('"')) decoded.append(next);
        else {
            decoded.append(QLatin1Char('\\'));
            decoded.append(next);
        }
    }
    return decoded;
}

const QSet<QString>& surfacePassthroughCalls() {
    static const QSet<QString> s = {QStringLiteral("read")};
    return s;
}

bool isTruthy(const QJsonValue& v) {
    switch (v.type()) {
        case QJsonValue::Null:
        case QJsonValue::Undefined:
            return false;
        case QJsonValue::Bool:
            return v.toBool();
        case QJsonValue::Double:
            return v.toDouble() != 0.0 && !std::isnan(v.toDouble());
        case QJsonValue::String:
            return !v.toString().isEmpty();
        case QJsonValue::Array:
        case QJsonValue::Object:
            return true;
    }
    return false;
}

QJsonValue stripTransientCallMarks(const QJsonValue& value) {
    if (value.isArray()) {
        QJsonArray result;
        for (const auto& child : value.toArray()) result.append(stripTransientCallMarks(child));
        return result;
    }
    if (!value.isObject()) return value;
    QJsonObject result = value.toObject();
    result.remove(QStringLiteral("_letCallName"));
    result.remove(QStringLiteral("_letActiveId"));
    result.remove(QStringLiteral("_letCallSiteKwargs"));
    result.remove(QStringLiteral("_letStoredPosCount"));
    for (auto it = result.begin(); it != result.end(); ++it) {
        if (it.value().isObject() || it.value().isArray()) it.value() = stripTransientCallMarks(it.value());
    }
    return result;
}

QJsonValue cloneCompilerNode(const QJsonValue& node) {
    if (!node.isObject() && !node.isArray()) return node;
    // Reference clone() performs a JSON round trip, unlike object spread, and
    // restores a negative zero's sign. Qt stores an integral double as an
    // integer in QJsonValue, so the copy holds +0; the reference's serialized
    // plan prints that zero as 0. Non-enumerable call-site markers (such as
    // _letCallName) are dropped across the clone just as JSON serialization
    // drops them in the reference.
    const QJsonArray wrapped{stripTransientCallMarks(stripPrivateCompilerKeys(node))};
    return QJsonDocument::fromJson(QJsonDocument(wrapped).toJson(QJsonDocument::Compact)).array().at(0);
}

// value -> [non-empty string segments], or an EMPTY list for "null" (no
// path) -- mirrors normalizeMemberPath's null-collapsing exactly (an
// array with only empty/falsy segments, an empty string, or a value of
// neither array/string/number type, all become "no path"; a plain number
// becomes its single-segment string form).
QStringList normalizeMemberPath(const QJsonValue& value) {
    if (value.isArray()) {
        QStringList parts;
        for (const QJsonValue& seg : value.toArray()) {
            if (seg.isString() && !seg.toString().isEmpty()) parts.append(seg.toString());
        }
        return parts;
    }
    if (value.isString()) {
        QStringList parts;
        const QStringList segs = value.toString().split(QLatin1Char('.'));
        for (const QString& seg : segs) {
            const QString t = seg.trimmed();
            if (!t.isEmpty()) parts.append(t);
        }
        return parts;
    }
    if (value.isDouble()) {
        return {js::numberToString(value.toDouble())};
    }
    return {};
}

bool pathStartsWith(const QStringList& path, const QStringList& prefix) {
    if (prefix.isEmpty()) return true;
    if (path.size() < prefix.size()) return false;
    for (int i = 0; i < prefix.size(); ++i) {
        if (path.at(i) != prefix.at(i)) return false;
    }
    return true;
}

QStringList applyEnumPrefix(const QStringList& path, const QStringList& prefix) {
    if (path.isEmpty()) return path;
    if (prefix.isEmpty()) return path;
    if (pathStartsWith(path, prefix)) return path;
    for (int i = 1; i < prefix.size(); ++i) {
        const QStringList suffix = prefix.mid(i);
        if (pathStartsWith(path, suffix)) {
            return prefix.mid(0, i) + path;
        }
    }
    return prefix + path;
}

// clamp(value, min, max): min/max only apply when they are PLAIN NUMBERS
// (reference `typeof min === 'number'`) -- an array-valued min/max (vec3
// per-component bounds) never clamps a scalar.
double clampValue(double value, const QJsonValue& min, const QJsonValue& max) {
    if (min.isDouble() && value < min.toDouble()) return min.toDouble();
    if (max.isDouble() && value > max.toDouble()) return max.toDouble();
    return value;
}

// Reference resolveEnum walks a path with
// `cur && Object.prototype.hasOwnProperty.call(cur, part)`. Arrays and
// strings have own index properties and an own `length`, so
// `let c = #ff8800` makes `c.value.length` resolve to 4.
std::optional<QJsonValue> jsOwnProperty(const QJsonValue& cur, const QString& key) {
    if (cur.isObject()) {
        const QJsonObject o = cur.toObject();
        if (o.contains(key)) return o.value(key);
        return std::nullopt;
    }
    if (!cur.isArray() && !cur.isString()) return std::nullopt;
    const qsizetype size = cur.isArray() ? cur.toArray().size() : cur.toString().size();
    if (key == QStringLiteral("length")) return QJsonValue(static_cast<double>(size));
    // Canonical array index: digits only, no leading zero except "0".
    bool isIndex = !key.isEmpty() && (key.size() == 1 || key.at(0) != QLatin1Char('0'));
    for (const QChar c : key) isIndex = isIndex && c >= QLatin1Char('0') && c <= QLatin1Char('9');
    if (!isIndex) return std::nullopt;
    bool ok = false;
    const qlonglong index = key.toLongLong(&ok);
    if (!ok || index >= size) return std::nullopt;
    if (cur.isArray()) return cur.toArray().at(static_cast<qsizetype>(index));
    return QJsonValue(QString(cur.toString().at(static_cast<qsizetype>(index))));
}

// The reference compiles a Func (`() => expr`) value with
// `new Function('state', `with(state){ return ${src}; }`)` and reports S001
// when that throws. nm::js::checkFunctionBody decides the same question for
// V8; input it cannot decide fails loud.
bool funcCompiles(const QString& src) {
    const js::CheckResult result =
        js::checkFunctionBody(QStringLiteral("state"), QStringLiteral("with(state){ return ") + src + QStringLiteral("; }"));
    if (result.verdict == js::Verdict::Unsupported) {
        throw UnsupportedDsl(QStringLiteral("Func body not decided (%1): () => %2").arg(result.detail, src.left(50)));
    }
    return result.verdict == js::Verdict::Valid;
}

// `${src?.slice(0, 50) || 'unknown'}` in the reference S001 messages.
QString funcSnippet(const QString& src) { return src.isEmpty() ? QStringLiteral("unknown") : src.left(50); }

QString nodeType(const QJsonValue& node) { return node.isObject() ? node.toObject().value(QStringLiteral("type")).toString() : QString(); }

bool isVectorCall(const QJsonValue& node) {
    if (nodeType(node) != NodeKind::Call) return false;
    const QString name = node.toObject().value(QStringLiteral("name")).toString();
    return name == QStringLiteral("vec2") || name == QStringLiteral("vec3") || name == QStringLiteral("vec4");
}

const QMap<QString, QList<QPair<QString, QString>>>& automationDrawArguments() {
    static const QMap<QString, QList<QPair<QString, QString>>> table = {
        {NodeKind::Oscillator,
         {{QStringLiteral("oscType"), QStringLiteral("type")},
          {QStringLiteral("min"), QStringLiteral("min")},
          {QStringLiteral("max"), QStringLiteral("max")},
          {QStringLiteral("speed"), QStringLiteral("speed")},
          {QStringLiteral("offset"), QStringLiteral("offset")},
          {QStringLiteral("seed"), QStringLiteral("seed")}}},
        {NodeKind::Midi,
         {{QStringLiteral("channel"), QStringLiteral("channel")},
          {QStringLiteral("mode"), QStringLiteral("mode")},
          {QStringLiteral("cc"), QStringLiteral("cc")},
          {QStringLiteral("nrpn"), QStringLiteral("nrpn")},
          {QStringLiteral("zone"), QStringLiteral("zone")},
          {QStringLiteral("members"), QStringLiteral("members")},
          {QStringLiteral("min"), QStringLiteral("min")},
          {QStringLiteral("max"), QStringLiteral("max")},
          {QStringLiteral("sensitivity"), QStringLiteral("sensitivity")}}},
        {NodeKind::Audio,
         {{QStringLiteral("band"), QStringLiteral("band")},
          {QStringLiteral("min"), QStringLiteral("min")},
          {QStringLiteral("max"), QStringLiteral("max")},
          {QStringLiteral("channel"), QStringLiteral("channel")}}},
    };
    return table;
}

bool containsRandom(const QJsonValue& nodeVal) {
    if (nodeVal.isArray()) {
        for (const QJsonValue& item : nodeVal.toArray()) {
            if (containsRandom(item)) return true;
        }
        return false;
    }
    if (!nodeVal.isObject()) return false;
    const QJsonObject node = nodeVal.toObject();
    const QString t = node.value(QStringLiteral("type")).toString();
    if (t == NodeKind::Random) return true;
    if (t == NodeKind::Binary) {
        return containsRandom(node.value(QStringLiteral("left")))
            || containsRandom(node.value(QStringLiteral("right")));
    }
    if (t == NodeKind::Unary) return containsRandom(node.value(QStringLiteral("arg")));
    if (t == NodeKind::ArrayLiteral) return containsRandom(node.value(QStringLiteral("elements")));
    if (t == NodeKind::Chain) return false;
    if (t == NodeKind::Call) {
        if (!isVectorCall(nodeVal)) return false;
        if (containsRandom(node.value(QStringLiteral("args")))) return true;
        const QJsonObject kw = node.value(QStringLiteral("kwargs")).toObject();
        for (auto it = kw.constBegin(); it != kw.constEnd(); ++it) {
            if (containsRandom(it.value())) return true;
        }
        return false;
    }
    const auto autoIt = automationDrawArguments().constFind(t);
    if (autoIt != automationDrawArguments().constEnd()) {
        for (const auto& entry : autoIt.value()) {
            if (containsRandom(node.value(entry.first))) return true;
        }
    }
    return false;
}

bool sourceCallsRandom(const QString& src) {
    static const QRegularExpression pattern(
        QStringLiteral("(^|[^A-Za-z0-9_.])(rand|randInt|pick|chance|randColor|choices)\\s*\\("));
    return pattern.match(src).hasMatch();
}

bool callsHaveRandom(const QJsonValue& nodeVal) {
    if (!nodeVal.isObject()) return false;
    const QJsonObject node = nodeVal.toObject();
    const QString t = node.value(QStringLiteral("type")).toString();
    if (t == NodeKind::Chain) {
        for (const QJsonValue& entry : node.value(QStringLiteral("chain")).toArray()) {
            if (callsHaveRandom(entry)) return true;
        }
        return false;
    }
    if (t == NodeKind::Call) {
        for (const QJsonValue& arg : node.value(QStringLiteral("args")).toArray()) {
            if (containsRandom(arg) || callsHaveRandom(arg)) return true;
        }
        const QJsonObject kw = node.value(QStringLiteral("kwargs")).toObject();
        for (auto it = kw.constBegin(); it != kw.constEnd(); ++it) {
            if (containsRandom(it.value()) || callsHaveRandom(it.value())) return true;
        }
    }
    return false;
}

struct RandomCallError : public std::runtime_error {
    QJsonValue node;
    QString code;
    bool nonFinite = false;

    RandomCallError(const QJsonValue& n, const QString& msg,
                    const QString& c = QStringLiteral("S012"), bool nf = false)
        : std::runtime_error(msg.toStdString()), node(n), code(c), nonFinite(nf) {}
};

QJsonObject withLoc(QJsonObject node, const QJsonObject& from) {
    if (from.contains(QStringLiteral("loc")) && !node.contains(QStringLiteral("loc"))) {
        node.insert(QStringLiteral("loc"), from.value(QStringLiteral("loc")));
    }
    return node;
}

double numberOf(const QJsonValue& nodeVal, const QString& what) {
    if (nodeType(nodeVal) == NodeKind::Number) {
        const QJsonValue v = nodeVal.toObject().value(QStringLiteral("value"));
        if (v.isDouble()) return v.toDouble();
        if (v.isNull()) return std::numeric_limits<double>::quiet_NaN();
    }
    throw RandomCallError(nodeVal, QStringLiteral("%1 requires a numeric argument").arg(what));
}

QStringList orderedKwargKeys(const QJsonObject& node) {
    const QJsonObject kw = node.value(QStringLiteral("kwargs")).toObject();
    QStringList keys;
    QSet<QString> seen;
    for (const QJsonValue& k : node.value(QStringLiteral("_kwargOrder")).toArray()) {
        const QString ks = k.toString();
        if (kw.contains(ks) && !seen.contains(ks)) {
            keys.append(ks);
            seen.insert(ks);
        }
    }
    for (auto it = kw.constBegin(); it != kw.constEnd(); ++it) {
        if (!seen.contains(it.key())) keys.append(it.key());
    }
    return keys;
}

// ---------------------------------------------------------------- Validator

class Validator {
public:
    explicit Validator(EffectRegistry& reg) : reg_(reg) {}

    QJsonObject run(const QJsonObject& ast);

private:
    EffectRegistry& reg_;
    QJsonArray diagnostics_;
    QMap<QString, QJsonValue> symbols_;
    QSet<QString> randomLets_;
    QSet<QString> reportedAutomationCycles_;
    QStringList programSearchOrder_;
    int tempIndex_ = 0;
    uint32_t programSeed_ = 0;  // the `seed <N>` directive's value; 0 when absent
    bool hasSeedDirective_ = false;
    std::optional<uint32_t> scopeSeed_;
    std::optional<uint32_t> localSeed(const QJsonObject& call, const QJsonObject& original);
    QString valueKey_;  // a surface argument already carries its parent's scope
    int ifCount_ = 0;
    // Whether the program draws anything (reference validator.js `let draws =
    // hasSeedDirective`, set again for a random call, a maybe decision and every
    // applied inherited seed). This port implements the seed directive and
    // inherited seeds; the compiled result reports `draws: true` for them.
    bool draws_ = false;
    QString shadersVersion_;
    bool isLegacy1x_ = false;
    QSet<QString> seenElementIds_;
    QStringList elementIdOrder_;
    QHash<QString, QList<QPair<QString, QJsonValue>>> duplicateIdGroups_;
    QSet<QString> authoredIds_, claimedNames_, givenNames_;
    int letIdOrigins_ = 0;
    QSet<int> usedLetIds_;
    QMap<QString, QSet<QString>> letNames_;
    QSet<QString> reportedLetNames_;
    QSet<QString> letCallPositions_;
    QString lastBindLetKey_;
    QMap<QString, int> letDeclarations_;
    int partInstance_ = 0;
    int partInstances_ = 0;
    int callDepth_ = 0;
    mutable int evalDepth_ = 0;
    QSet<QString> activeLetCalls_;
    QMap<QString, int> occurrences_;

    // -------------------------------------------------- parts (reference
    // validator.js partDecls/withPart/useKeyName). A part is expanded at each
    // `use` site; its body is a naming body of its own, and the enclosing use
    // key names give each expanded step its idScope.
    QMap<QString, QJsonObject> partDecls_;
    QStringList partStack_;
    // Enclosing use sites, outermost first: the use's key name (idScope, with
    // its prime marks) and whether the use carries an `_id:`.
    QVector<QPair<QString, bool>> usePath_;
    QStringList keyScope_;  // enclosing uses and conditional branches
    QString partScope_;
    int statementIndex_ = 0;
    QString idScope() const {
        QStringList names;
        for (const auto& u : usePath_) names.append(u.first);
        return names.join(QLatin1Char('/'));
    }
    QString nextOccurrence(const QString& effectName);
    QString keyNameFor(const QString& occurrence, const QJsonValue& idNode, const QJsonValue& at);
    QString useKeyName(const QJsonObject& use);
    QJsonObject resolvePartTarget(const QJsonObject& use, const QString& useKey);
    void collectPartDecls(const QJsonValue& parts);
    QSet<QString> authoredIdsIn(const QJsonValue& nodes) const;
    void enterPart(const QJsonObject& decl, const QJsonObject& use, const QString& useKey);
    void leavePart();
    void declarePartLet(const QJsonObject& item);
    struct SavedPartState {
        QSet<QString> authoredIds, claimedNames, givenNames;
        QMap<QString, int> occurrences;
        QMap<QString, QJsonValue> shadowed;  // name -> previous symbol (Undefined when absent)
        QMap<QString, bool> shadowedRandomLets;
        QMap<QString, QJsonValue> overrides;  // the enclosing use's let arguments
        QMap<QString, QJsonValue> overrideWritten;
        QSet<QString> overrideRandomLets;
        QStringList keyScope;
        QString partScope;
        std::optional<uint32_t> scopeSeed;
        int ifCount = 0;
        QMap<QString, int> letDeclarations;
        int usePathSize = 0;
        int partInstance = 0;
    };
    QVector<SavedPartState> partStates_;
    QMap<QString, QJsonValue> partOverrides_;
    QMap<QString, QJsonValue> partOverrideWritten_;
    QSet<QString> partOverrideRandomLets_;
    void reserveElementIds(const QJsonValue& node);
    void recordLetCallPositions(const QJsonValue& node);
    void markLetIds(QJsonValue& node);
    QString opNameOf(const QJsonObject& call) const;
    void markEffectValuesOfCall(QJsonObject& call);
    void markLetValue(QJsonValue& node);
    void markLetElements(QJsonValue& node, const QString& letKey, int partInst);
    void nameLetElements(QVector<QJsonObject>& own, const QString& letKey);
    void reportLetName(const QJsonValue& at, const QString& name, const QString& message);
    QString letKeyName(const QJsonObject& call, const QJsonValue& idNode, const QJsonValue& at);
    void nameElement(QJsonObject& step, const QJsonObject& original, const QJsonObject& call, bool heldByLet);
    // Move the naming scope recordElementId() carried on the args into the
    // step: an `_id:` inside a part gets `idScope`, so its identity is
    // `<use path>/id` (reference settleElementIds).
    void applyIdScope(QJsonObject& step);

    // Statement-order let declaration (reference 9cc041d0, GAP-011): a
    // top-level chain sees only the lets written before it, and the latest
    // assignment of a name wins. topLevelVars_ holds the AST's vars in
    // statement order; nextVar_ indexes the next undeclared one; pendingLets_
    // holds the names of the lets that come after the current statement.
    QJsonArray topLevelVars_;
    int nextVar_ = 0;
    QSet<QString> pendingLets_;
    // Ident nodes that already have their S003 for a read before the let
    // (reference readsBeforeLet WeakSet). QJsonObject is a value type, so
    // identity is the parser's private _nid counter; nodes without one
    // (hand-built ASTs) fall back to content equality.
    QSet<qint64> readsBeforeLetNids_;
    QList<QJsonObject> readsBeforeLetNodes_;

    // -------------------------------------------------- diagnostics
    void pushDiag(const QString& code, const QJsonValue& node, const QString& message = QString());
    bool recordElementId(const QJsonValue& id, const QJsonValue& element, QJsonObject& args);
    static QString extractIdentifierName(const QJsonValue& node);
    void declareVarsBefore(int planIndex);
    void reportReadsBeforeLet(const QJsonValue& node);

    // -------------------------------------------------- enum / symbol resolution
    QJsonValue resolveEnum(const QStringList& path);
    bool canResolveOpName(const QString& name);
    QJsonValue resolveCall(QJsonObject call);
    static QJsonValue firstChainCall(const QJsonValue& node);
    QJsonValue getStarterInfo(const QJsonValue& node);
    bool isStarterChain(const QJsonValue& node);
    QJsonValue substitute(const QJsonValue& node, const QStringList& resolving = {});
    QJsonValue substituteInternal(const QJsonValue& node, const QStringList& resolving);
    QString letKeyOf(const QString& name, const QString& kind);
    bool readsRandomLet(const QJsonValue& node) const;
    QString drawParamName(const QString& opName, const QString& paramName) const;
    QStringList choicesFor(const QJsonValue& effect, const QJsonValue& param) const;
    QJsonArray resolveChoices(const QJsonObject& node) const;
    uint32_t drawForRandom(const QJsonObject& node, uint32_t seed, const QString& baseKey,
                           const QStringList& path) const;
    QJsonValue resolveRandomPick(const QJsonObject& node, uint32_t seed, const QString& baseKey,
                                 const QStringList& path) const;
    QJsonValue resolveRandomCall(const QJsonObject& node, uint32_t seed, const QString& baseKey,
                                 const QStringList& path) const;
    QJsonValue resolveRandomNode(const QJsonValue& node, uint32_t seed, const QString& baseKey,
                                 const QStringList& path) const;
    QJsonValue resolveRandomAt(const QJsonValue& node, const QString& key,
                               std::optional<uint32_t> seed = std::nullopt, bool absolute = false,
                               const QString& nonFiniteCode = QString());
    void bindVar(const QJsonObject& v);
    static QJsonValue buildNamespaceSnapshot(const QJsonValue& callNamespace);

    // -------------------------------------------------- control flow
    QJsonValue evalExpr(const QJsonValue& node);
    QJsonValue evalCondition(const QJsonValue& node);
    QJsonArray compileBlock(const QJsonValue& body);

    // -------------------------------------------------- statement / chain compilation
    QJsonValue compileStmt(const QJsonObject& stmt); // Undefined => produced nothing
    QJsonObject compileChainStatement(const QJsonObject& stmt);
    int processChain(QJsonArray& chain, const QJsonArray& calls, int input, bool allowStarterless,
                      const QString& writeName);

    // -------------------------------------------------- surfaces
    static QJsonValue toSurface(const QJsonValue& arg);
    QJsonValue callToSurface(const QJsonValue& node);
    static QJsonValue make3dRef(const QJsonValue& node, const QString& defaultKind);
    static QString surfaceName(const QJsonValue& node);

    // -------------------------------------------------- argument resolution
    // Reference 29e76468 validator.js isOwnChoice: a bare name the parameter
    // defines itself, as an inline choice or a member of its enum, means that
    // value even where it shadows a state value such as `seed` or `a`. The
    // unparser writes choices by bare name, so `geometry: seed` and
    // `channel: a` must read back as written.
    bool isOwnChoice(const ParamDef& def, const QString& name);
    QJsonValue resolveArgs(QJsonArray& chain, const OpSpec& spec, const QJsonObject& call, const QString& opName,
                            const QJsonObject& original, QJsonObject& args, const QString& writeName,
                            QJsonArray* authoredInputs, bool* duplicateId, const QString& elementKey,
                            QJsonObject& inheritedSeeds, QJsonArray& authoredSeeds, QJsonObject& randomSources,
                            const QString& activeLetId = QString(), const QSet<QString>& callSiteKwargs = {},
                            int storedPosCount = 0);
    void resolveSurfaceArg(QJsonArray& chain, const ParamDef& def, const QJsonValue& node, const QJsonObject& call,
                            QJsonObject& args, const QString& argKey, const QString& writeName);
    static bool isVecColorConstructor(const ParamDef& def, const QJsonValue& node);
    void resolveVecColorConstructorArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call,
                                       QJsonObject& args, const QString& argKey);
    void resolveColorArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call, QJsonObject& args,
                          const QString& argKey);
    void resolveVecArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call, QJsonObject& args,
                        const QString& argKey, int n);
    void resolveBooleanArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call, QJsonObject& args,
                            const QString& argKey);
    void resolveMemberArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call, QJsonObject& args,
                           const QString& argKey);
    void resolveVolumeOrGeometryArg(const ParamDef& def, const QJsonValue& node, QJsonObject& args,
                                     const QString& argKey, const QString& kind);
    void resolveStringArg(const ParamDef& def, const QJsonValue& node, const QString& opName,
                           const QJsonObject& original, QJsonObject& args, const QString& argKey);
    void resolveNumericArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call, const OpSpec& spec,
                            QJsonObject& args, const QString& argKey);
    struct AutomationNumberOptions {
        bool allowBoolean = false;
        bool allowAutomation = false;
        bool allowMember = true;
        bool clamp01 = false;
        bool integer = false;
        std::optional<double> minimum;
        std::optional<double> maximum;
        bool* invalid = nullptr;
    };
    QJsonValue resolveAutomationEnum(const QJsonValue& node, const QString& enumName,
                                     const QJsonValue& fallback, const QSet<int>& validValues,
                                     const QString& descriptorName, const QString& fieldName);
    QJsonValue resolveAutomationString(const QJsonValue& node, const QString& descriptorName,
                                       const QString& fieldName);
    QJsonValue resolveAutomationNumber(const QJsonValue& node, const QString& descriptorName,
                                       const QString& fieldName, const QJsonValue& fallback,
                                       AutomationNumberOptions options, int depth = 0);
    QJsonValue compileAutomationDescriptor(const QJsonObject& node, int depth = 0);
};

// ---------------------------------------------------------------- diagnostics

QString Validator::extractIdentifierName(const QJsonValue& nodeVal) {
    if (!nodeVal.isObject()) return QString();
    const QJsonObject node = nodeVal.toObject();
    const QString t = node.value(QStringLiteral("type")).toString();
    if (t == NodeKind::Ident) return node.value(QStringLiteral("name")).toString();
    if (t == NodeKind::Member && node.value(QStringLiteral("path")).isArray()) {
        QStringList segs;
        for (const QJsonValue& s : node.value(QStringLiteral("path")).toArray()) segs.append(s.toString());
        return segs.join(QLatin1Char('.'));
    }
    if (t == NodeKind::Call) return node.value(QStringLiteral("name")).toString();
    if (t == NodeKind::Func && isTruthy(node.value(QStringLiteral("src")))) {
        const QString src = node.value(QStringLiteral("src")).toString();
        return QStringLiteral("{%1%2}").arg(src.left(30), src.size() > 30 ? QStringLiteral("...") : QString());
    }
    if (isTruthy(node.value(QStringLiteral("name")))) return node.value(QStringLiteral("name")).toString();
    if (isTruthy(node.value(QStringLiteral("value")))) {
        const QJsonValue v = node.value(QStringLiteral("value"));
        return v.isDouble() ? js::numberToString(v.toDouble()) : v.toVariant().toString();
    }
    return QStringLiteral("[%1]").arg(t.isEmpty() ? QStringLiteral("unknown") : t);
}

void Validator::pushDiag(const QString& code, const QJsonValue& nodeVal, const QString& message) {
    // Reference 9cc041d0: an identifier node that already has its S003 for a
    // read before the let suppresses every further diagnostic pushed with
    // that same node (readsBeforeLet WeakSet early return).
    if (nodeVal.isObject()) {
        const QJsonObject nodeObj = nodeVal.toObject();
        const QJsonValue nidVal = nodeObj.value(QStringLiteral("_nid"));
        if (nidVal.isDouble()) {
            if (readsBeforeLetNids_.contains(nidVal.toInteger())) return;
        } else if (!readsBeforeLetNodes_.isEmpty() && readsBeforeLetNodes_.contains(nodeObj)) {
            return;
        }
    }
    const QString msg = message.isEmpty() ? diagDefaultMessage(code) : message;
    const QString identName = extractIdentifierName(nodeVal);
    QString enriched = msg;
    if (!identName.isEmpty() && !msg.contains(identName) && !msg.contains(QLatin1Char('\''))) {
        enriched = QStringLiteral("%1: '%2'").arg(msg, identName);
    }

    QJsonObject diag;
    diag.insert(QStringLiteral("code"), code);
    diag.insert(QStringLiteral("message"), enriched);
    diag.insert(QStringLiteral("severity"), diagSeverity(code));
    // nodeId: node?.id -- present (possibly null) IFF the node literally
    // has an "id" key (only true of Subchain nodes; see file header).
    const QJsonObject node = nodeVal.toObject();
    if (node.contains(QStringLiteral("id"))) {
        diag.insert(QStringLiteral("nodeId"), node.value(QStringLiteral("id")));
    }
    // location: {line, column} if loc is present (upstream e5bd2013).
    const QJsonValue locVal = node.value(QStringLiteral("loc"));
    if (locVal.isObject()) {
        const QJsonObject loc = locVal.toObject();
        QJsonObject location;
        location.insert(QStringLiteral("line"), loc.value(QStringLiteral("line")));
        QJsonValue colVal = loc.value(QStringLiteral("column"));
        if (colVal.isNull() || colVal.isUndefined()) {
            colVal = loc.value(QStringLiteral("col"));
        }
        if (colVal.isDouble()) {
            location.insert(QStringLiteral("column"), colVal.toInt());
        }
        diag.insert(QStringLiteral("location"), location);
    }
    if (!identName.isEmpty()) diag.insert(QStringLiteral("identifier"), identName);
    diagnostics_.append(diag);
}

// Reference 9cc041d0: top-level lets are declared in statement order. A let
// whose statement index is <= planIndex is declared; pendingLets_ then holds
// the names of the lets that come after the current statement. `?? 0` keeps
// hand-built ASTs (no private plan index) declared before the first plan, and
// the trailing INT_MAX call declares the lets that follow the last statement
// so their own checks still run.
void Validator::declareVarsBefore(int planIndex) {
    while (nextVar_ < topLevelVars_.size()) {
        const QJsonObject v = topLevelVars_.at(nextVar_).toObject();
        const QJsonValue planIndexVal = v.value(QStringLiteral("_planIndex"));
        const int varPlanIndex = planIndexVal.isDouble() ? static_cast<int>(planIndexVal.toDouble()) : 0;
        if (varPlanIndex > planIndex) break;
        bindVar(v);
        ++nextVar_;
    }
    pendingLets_.clear();
    for (int i = nextVar_; i < topLevelVars_.size(); ++i) {
        pendingLets_.insert(topLevelVars_.at(i).toObject().value(QStringLiteral("name")).toString());
    }
}

// Reference 9cc041d0: a statement that reads a variable before any let
// assigns it gets S003 "Variable used before assignment" at the identifier,
// with the identifier's source position when the parser recorded one. Other
// diagnostics for that identifier node are not added (pushDiag's
// readsBeforeLet early return).
void Validator::reportReadsBeforeLet(const QJsonValue& nodeVal) {
    if (pendingLets_.isEmpty()) return;
    if (nodeVal.isArray()) {
        for (const QJsonValue& item : nodeVal.toArray()) reportReadsBeforeLet(item);
        return;
    }
    if (!nodeVal.isObject()) return;
    const QJsonObject node = nodeVal.toObject();
    if (node.value(QStringLiteral("type")).toString() != NodeKind::Ident) {
        for (auto it = node.begin(); it != node.end(); ++it) reportReadsBeforeLet(it.value());
        return;
    }
    const QString name = node.value(QStringLiteral("name")).toString();
    if (!pendingLets_.contains(name) || symbols_.contains(name)) return;
    const QJsonValue nidVal = node.value(QStringLiteral("_nid"));
    const bool hasNid = nidVal.isDouble();
    if (hasNid ? readsBeforeLetNids_.contains(nidVal.toInteger())
               : readsBeforeLetNodes_.contains(node)) {
        return;
    }
    QJsonObject diagNode;
    diagNode.insert(QStringLiteral("type"), NodeKind::Ident);
    diagNode.insert(QStringLiteral("name"), name);
    if (node.contains(QStringLiteral("_pos"))) {
        const QJsonObject pos = node.value(QStringLiteral("_pos")).toObject();
        QJsonObject loc;
        loc.insert(QStringLiteral("line"), pos.value(QStringLiteral("line")));
        loc.insert(QStringLiteral("column"), pos.value(QStringLiteral("column")));
        diagNode.insert(QStringLiteral("loc"), loc);
    }
    pushDiag(QStringLiteral("S003"), diagNode);
    if (hasNid) readsBeforeLetNids_.insert(nidVal.toInteger());
    else readsBeforeLetNodes_.append(node);
}

// ---------------------------------------------------------------- enum resolution

QJsonValue Validator::resolveEnum(const QStringList& path) {
    if (path.isEmpty()) return QJsonValue(QJsonValue::Undefined);
    const QString head = path.first();
    QJsonValue cur;
    if (symbols_.contains(head)) {
        cur = symbols_.value(head);
        const QString t = nodeType(cur);
        if (t == NodeKind::Number || t == NodeKind::Boolean) {
            cur = cur.toObject().value(QStringLiteral("value"));
        }
    } else {
        cur = reg_.enums().tryGetHead(head);
        if (cur.isUndefined()) return QJsonValue(QJsonValue::Undefined);
    }
    for (int i = 1; i < path.size(); ++i) {
        if (!isTruthy(cur)) return QJsonValue(QJsonValue::Undefined);
        const std::optional<QJsonValue> next = jsOwnProperty(cur, path.at(i));
        if (!next) return QJsonValue(QJsonValue::Undefined);
        cur = *next;
    }
    if (cur.isObject()) {
        const QString t = cur.toObject().value(QStringLiteral("type")).toString();
        if (t == QStringLiteral("Number") || t == QStringLiteral("Boolean")) {
            return cur.toObject().value(QStringLiteral("value"));
        }
    }
    return cur;
}

bool Validator::canResolveOpName(const QString& name) {
    for (const QString& ns : programSearchOrder_) {
        if (reg_.getOp(ns + QLatin1Char('.') + name) != nullptr) return true;
    }
    return false;
}

void copyLetMarks(const QJsonObject& from, QJsonObject& to) {
    static const QStringList kMarks = {
        QStringLiteral("_letKey"),
        QStringLiteral("_letOccurrence"),
        QStringLiteral("_letName"),
        QStringLiteral("_letPartInstance"),
        QStringLiteral("_letCounted"),
        QStringLiteral("_heldByLet"),
        QStringLiteral("_letActiveId"),
        QStringLiteral("_letCallSiteKwargs"),
        QStringLiteral("_letStoredPosCount"),
    };
    for (const QString& mark : kMarks) {
        if (from.contains(mark)) to.insert(mark, from.value(mark));
    }
}

QJsonValue dropCallMarks(const QJsonValue& value) {
    if (value.isArray()) {
        QJsonArray result;
        for (const auto& child : value.toArray()) result.append(dropCallMarks(child));
        return result;
    }
    if (!value.isObject()) return value;
    QJsonObject result = value.toObject();
    result.remove(QStringLiteral("positionalsByIndex"));
    result.remove(QStringLiteral("_letKey"));
    result.remove(QStringLiteral("_letOccurrence"));
    result.remove(QStringLiteral("_letName"));
    result.remove(QStringLiteral("_letPartInstance"));
    result.remove(QStringLiteral("_letCounted"));
    result.remove(QStringLiteral("_heldByLet"));
    result.remove(QStringLiteral("_letCallName"));
    result.remove(QStringLiteral("_letActiveId"));
    result.remove(QStringLiteral("_letCallSiteKwargs"));
    result.remove(QStringLiteral("_letStoredPosCount"));
    result.remove(QStringLiteral("_letIdOrigin"));
    for (auto it = result.begin(); it != result.end(); ++it) it.value() = dropCallMarks(it.value());
    return result;
}

bool isWrittenMixed(const QJsonObject& call) {
    return !call.contains(QStringLiteral("positionalsByIndex"))
        && !call.value(QStringLiteral("args")).toArray().isEmpty()
        && !call.value(QStringLiteral("kwargs")).toObject().isEmpty();
}

static QString sourcePosition(const QJsonObject& node) {
    const auto loc = node.value(QStringLiteral("loc")).toObject();
    if (loc.isEmpty()) return {};
    return QString::number(loc.value(QStringLiteral("line")).toInt()) + QLatin1Char(':')
        + QString::number(loc.value(QStringLiteral("col")).toInt());
}

static QString literalElementId(const QJsonValue& id) {
    static const QRegularExpression pattern(QStringLiteral("^[A-Za-z][A-Za-z0-9_]*$"));
    if (nodeType(id) != NodeKind::String) return {};
    const auto value = id.toObject().value(QStringLiteral("value")).toString();
    return pattern.match(value).hasMatch() ? value : QString();
}

void Validator::reserveElementIds(const QJsonValue& node) {
    if (node.isArray()) {
        for (const auto& item : node.toArray()) reserveElementIds(item);
    } else if (node.isObject()) {
        const auto object = node.toObject();
        const auto id = literalElementId(object.value(QStringLiteral("_id")));
        if (!id.isEmpty()) authoredIds_.insert(id);
        for (const auto& item : object) reserveElementIds(item);
    }
}

void Validator::recordLetCallPositions(const QJsonValue& node) {
    if (node.isArray()) {
        for (const auto& item : node.toArray()) recordLetCallPositions(item);
    } else if (node.isObject()) {
        const auto object = node.toObject();
        if (nodeType(node) == NodeKind::Call) {
            const auto position = sourcePosition(object);
            if (!position.isEmpty()) letCallPositions_.insert(position);
        }
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            if (it.value().isObject() || it.value().isArray()) recordLetCallPositions(it.value());
        }
    }
}

// Number each `_id:` written in a `let` value once so every cloned use carries
// the same `_letIdOrigin` (reference markLetIds).
void Validator::markLetIds(QJsonValue& node) {
    DepthGuard guard(evalDepth_, kMaxEvalDepth);
    if (node.isArray()) {
        QJsonArray arr = node.toArray();
        for (int i = 0; i < arr.size(); ++i) {
            QJsonValue item = arr.at(i);
            markLetIds(item);
            arr.replace(i, item);
        }
        node = arr;
        return;
    }
    if (!node.isObject()) return;
    QJsonObject obj = node.toObject();
    auto stamp = [&](QJsonObject& holder) {
        const QJsonValue idVal = holder.value(QStringLiteral("_id"));
        if (idVal.isObject()) {
            QJsonObject idObj = idVal.toObject();
            if (!idObj.contains(QStringLiteral("_letIdOrigin"))) {
                idObj.insert(QStringLiteral("_letIdOrigin"), ++letIdOrigins_);
                holder.insert(QStringLiteral("_id"), idObj);
            }
        }
    };
    stamp(obj);
    if (obj.value(QStringLiteral("kwargs")).isObject()) {
        QJsonObject kw = obj.value(QStringLiteral("kwargs")).toObject();
        stamp(kw);
        obj.insert(QStringLiteral("kwargs"), kw);
    }
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (it.value().isObject() || it.value().isArray()) {
            QJsonValue child = it.value();
            markLetIds(child);
            it.value() = child;
        }
    }
    node = obj;
}

QString Validator::opNameOf(const QJsonObject& call) const {
    const QJsonValue callNs = call.value(QStringLiteral("namespace"));
    QStringList searchOrder = programSearchOrder_;
    if (callNs.isObject() && callNs.toObject().value(QStringLiteral("searchOrder")).isArray()) {
        searchOrder.clear();
        for (const QJsonValue& v : callNs.toObject().value(QStringLiteral("searchOrder")).toArray()) {
            searchOrder.append(v.toString());
        }
    }
    const QString bare = call.value(QStringLiteral("name")).toString();
    QStringList candidates;
    if (callNs.isObject() && isTruthy(callNs.toObject().value(QStringLiteral("resolved")))) {
        candidates.append(callNs.toObject().value(QStringLiteral("resolved")).toString() + QLatin1Char('.') + bare);
    }
    for (const QString& ns : searchOrder) candidates.append(ns + QLatin1Char('.') + bare);
    for (const QString& candidate : candidates) {
        if (!candidate.isEmpty() && reg_.getOp(candidate) != nullptr) return candidate;
    }
    return QString();
}

void Validator::markEffectValuesOfCall(QJsonObject& call) {
    DepthGuard guard(evalDepth_, kMaxEvalDepth);
    const QString opName = opNameOf(call);
    const OpSpec* spec = opName.isEmpty() ? nullptr : reg_.getOp(opName);
    if (spec == nullptr) return;

    const bool hasKw = call.contains(QStringLiteral("kwargs"));
    QJsonObject kw = hasKw ? call.value(QStringLiteral("kwargs")).toObject() : QJsonObject();
    QJsonArray callArgs = call.value(QStringLiteral("args")).toArray();
    const QJsonObject aliases = reg_.getParamAliases(opName);
    const QStringList aliasOrder = aliases.isEmpty() ? QStringList{} : reg_.paramAliasOrder(opName);

    // Map canonical parameter name -> actual key written in kw (either itself or an alias).
    QMap<QString, QString> kwSourceKey;
    if (hasKw) {
        for (auto it = kw.constBegin(); it != kw.constEnd(); ++it) {
            kwSourceKey.insert(it.key(), it.key());
        }
        for (const QString& oldName : aliasOrder) {
            const QString newName = aliases.value(oldName).toString();
            if (kw.contains(oldName) && !kwSourceKey.contains(newName)) {
                kwSourceKey.insert(newName, oldName);
            }
        }
    }

    int posCursor = 0;
    const bool byIndex = !hasKw || call.contains(QStringLiteral("positionalsByIndex"));
    const QJsonValue limit = call.value(QStringLiteral("positionalsByIndex")).toObject().value(QStringLiteral("colorSplatLimit"));
    const int colorSplatLimit = limit.isUndefined() ? std::numeric_limits<int>::max() : limit.toInt();
    QSet<QString> splatted;
    bool argsChanged = false;
    bool kwChanged = false;

    const auto isEffectValue = [this](const QJsonValue& val) {
        const QString vt = nodeType(val);
        if (vt != NodeKind::Call && vt != NodeKind::Chain) return false;
        if (isVectorCall(val)) return false;
        if (!callToSurface(val).isUndefined()) return false;
        const QJsonArray arr = (vt == NodeKind::Chain) ? val.toObject().value(QStringLiteral("chain")).toArray() : QJsonArray();
        const QJsonValue head = (vt == NodeKind::Chain)
            ? (arr.isEmpty() ? QJsonValue(QJsonValue::Undefined) : arr.first())
            : val;
        return nodeType(head) == NodeKind::Call && !head.toObject().value(QStringLiteral("name")).toString().isEmpty();
    };

    for (int i = 0; i < spec->args.size(); ++i) {
        const ParamDef& def = spec->args.at(i);
        if (byIndex) posCursor = i;
        const bool fromKeyword = hasKw && kwSourceKey.contains(def.name);
        if (posCursor < colorSplatLimit && posCursor < callArgs.size()
            && def.type != QStringLiteral("color") && def.name == QStringLiteral("r")
            && i + 2 < spec->args.size() && spec->args.at(i + 1).name == QStringLiteral("g")
            && spec->args.at(i + 2).name == QStringLiteral("b")) {
            if (nodeType(callArgs.at(posCursor)) == NodeKind::Color) {
                ++posCursor;
                splatted.insert(def.name);
                splatted.insert(spec->args.at(i + 1).name);
                splatted.insert(spec->args.at(i + 2).name);
            }
        }
        if (!fromKeyword && splatted.contains(def.name)) continue;

        if (fromKeyword) {
            const QString actualKey = kwSourceKey.value(def.name);
            QJsonValue val = kw.value(actualKey);
            if (def.type == QStringLiteral("surface") && isEffectValue(val)) {
                markLetValue(val);
                kw.insert(actualKey, val);
                kwChanged = true;
            }
        } else if (posCursor < callArgs.size()) {
            const int idx = posCursor++;
            QJsonValue val = callArgs.at(idx);
            if (def.type == QStringLiteral("surface") && isEffectValue(val)) {
                markLetValue(val);
                callArgs.replace(idx, val);
                argsChanged = true;
            }
        }
    }

    if (argsChanged) call.insert(QStringLiteral("args"), callArgs);
    if (kwChanged) call.insert(QStringLiteral("kwargs"), kw);
}

void Validator::markLetValue(QJsonValue& node) {
    DepthGuard guard(evalDepth_, kMaxEvalDepth);
    const QString t = nodeType(node);
    if (t == NodeKind::Chain) {
        QJsonObject obj = node.toObject();
        QJsonArray chain = obj.value(QStringLiteral("chain")).toArray();
        for (int i = 0; i < chain.size(); ++i) {
            if (nodeType(chain.at(i)) != NodeKind::Call) continue;
            QJsonObject c = chain.at(i).toObject();
            if (!c.value(QStringLiteral("_letCounted")).toBool() && !c.contains(QStringLiteral("_letKey"))) {
                c.insert(QStringLiteral("_letCounted"), true);
                c.insert(QStringLiteral("_heldByLet"), true);
                (void)nextOccurrence(c.value(QStringLiteral("name")).toString());
            }
            markEffectValuesOfCall(c);
            chain.replace(i, c);
        }
        obj.insert(QStringLiteral("chain"), chain);
        node = obj;
    } else if (t == NodeKind::Call) {
        QJsonObject c = node.toObject();
        if (!c.value(QStringLiteral("_letCounted")).toBool() && !c.contains(QStringLiteral("_letKey"))) {
            c.insert(QStringLiteral("_letCounted"), true);
            c.insert(QStringLiteral("_heldByLet"), true);
            (void)nextOccurrence(c.value(QStringLiteral("name")).toString());
        }
        markEffectValuesOfCall(c);
        node = c;
    }
}

void Validator::reportLetName(const QJsonValue& at, const QString& name, const QString& message) {
    const QString pos = at.isObject() ? sourcePosition(at.toObject()) : QString();
    if (!pos.isEmpty()) {
        const QString report = pos + QLatin1Char('|') + name;
        if (reportedLetNames_.contains(report)) return;
        reportedLetNames_.insert(report);
    }
    pushDiag(QStringLiteral("S014"), at, message);
}

void Validator::nameLetElements(QVector<QJsonObject>& own, const QString& letKey) {
    QSet<QString> names;
    for (QJsonObject& c : own) {
        const QJsonValue idVal = c.value(QStringLiteral("kwargs")).toObject().value(QStringLiteral("_id"));
        const QString id = literalElementId(idVal);
        if (!id.isEmpty() && !idVal.toObject().contains(QStringLiteral("_varRef")) && !names.contains(id)) {
            c.insert(QStringLiteral("_letName"), id);
            names.insert(id);
        }
    }
    for (QJsonObject& c : own) {
        if (c.contains(QStringLiteral("_letName"))) continue;
        const QString occ = c.value(QStringLiteral("_letOccurrence")).toString();
        QString name = occ;
        while (names.contains(name)) name += QLatin1Char('\'');
        if (name != occ) {
            reportLetName(c, name,
                          QStringLiteral("'%1' is another element's _id: in this let, so this element draws as '%2'")
                              .arg(occ, name));
        }
        c.insert(QStringLiteral("_letName"), name);
        names.insert(name);
    }
    letNames_.insert(letKey, names);
}

QString Validator::letKeyName(const QJsonObject& call, const QJsonValue& idNode, const QJsonValue& at) {
    const QString own = call.contains(QStringLiteral("_letName"))
        ? call.value(QStringLiteral("_letName")).toString()
        : (call.contains(QStringLiteral("_letOccurrence"))
               ? call.value(QStringLiteral("_letOccurrence")).toString()
               : call.value(QStringLiteral("name")).toString());
    const QString id = literalElementId(idNode);
    if (id.isEmpty() || idNode.toObject().contains(QStringLiteral("_varRef"))
        || idNode.toObject().contains(QStringLiteral("_letIdOrigin"))) {
        return own;
    }
    if (claimedNames_.contains(id)) return own;
    claimedNames_.insert(id);
    const QSet<QString> names = letNames_.value(call.value(QStringLiteral("_letKey")).toString());
    QString name = id;
    while (names.contains(name)) name += QLatin1Char('\'');
    if (name != id) {
        reportLetName(at, name,
                      QStringLiteral("'%1' is the let's own name for an element, so this element draws as '%2'")
                          .arg(id, name));
    }
    return name;
}

// Count and mark the elements held directly by an effect `let`, and count any
// unmarked surface-argument calls beneath them (reference markLetElements).
void Validator::markLetElements(QJsonValue& node, const QString& letKey, int partInst) {
    DepthGuard guard(evalDepth_, kMaxEvalDepth);
    auto markOne = [&](QJsonObject& c) -> bool {
        bool isOwn = false;
        if (!c.contains(QStringLiteral("_letKey"))) {
            c.insert(QStringLiteral("_letKey"), letKey);
            c.insert(QStringLiteral("_letOccurrence"), nextOccurrence(c.value(QStringLiteral("name")).toString()));
            c.insert(QStringLiteral("_letPartInstance"), partInst);
            c.insert(QStringLiteral("_heldByLet"), true);
            c.remove(QStringLiteral("_letCallName"));
            isOwn = true;
        } else if (c.contains(QStringLiteral("_letCallName"))) {
            c.insert(QStringLiteral("_letKey"), letKey);
            c.insert(QStringLiteral("_letPartInstance"), partInst);
            c.insert(QStringLiteral("_heldByLet"), true);
            c.remove(QStringLiteral("_letName"));
            c.remove(QStringLiteral("_letCallName"));
            isOwn = true;
        }
        markEffectValuesOfCall(c);
        return isOwn;
    };
    const QString t = nodeType(node);
    if (t == NodeKind::Chain) {
        QJsonObject obj = node.toObject();
        QJsonArray chain = obj.value(QStringLiteral("chain")).toArray();
        QVector<int> ownIndices;
        QVector<QJsonObject> ownCalls;
        for (int i = 0; i < chain.size(); ++i) {
            if (nodeType(chain.at(i)) != NodeKind::Call) continue;
            QJsonObject c = chain.at(i).toObject();
            if (markOne(c)) {
                ownIndices.append(i);
                ownCalls.append(c);
            }
            chain.replace(i, c);
        }
        nameLetElements(ownCalls, letKey);
        for (int i = 0; i < ownIndices.size(); ++i) {
            chain.replace(ownIndices.at(i), ownCalls.at(i));
        }
        obj.insert(QStringLiteral("chain"), chain);
        node = obj;
    } else if (t == NodeKind::Call) {
        QJsonObject c = node.toObject();
        QVector<QJsonObject> ownCalls;
        if (markOne(c)) ownCalls.append(c);
        nameLetElements(ownCalls, letKey);
        node = ownCalls.isEmpty() ? c : ownCalls.first();
    }
}

QString Validator::nextOccurrence(const QString& effectName) {
    const int n = (occurrences_.value(effectName, 0)) + 1;
    occurrences_.insert(effectName, n);
    return effectName + QLatin1Char('_') + QString::number(n);
}

// An element's key name: its `_id:` if this is the first element of the
// naming body to claim it, otherwise its occurrence name, with `'` added
// while that name is an authored id or already given (reference keyNameFor).
QString Validator::keyNameFor(const QString& occurrence, const QJsonValue& idNode, const QJsonValue& at) {
    const QString id = literalElementId(idNode);
    if (!id.isEmpty() && !claimedNames_.contains(id)) {
        claimedNames_.insert(id);
        return id;
    }
    QString name = occurrence;
    while (authoredIds_.contains(name) || givenNames_.contains(name)) name += QLatin1Char('\'');
    givenNames_.insert(name);
    if (name != occurrence) {
        pushDiag(QStringLiteral("S014"), at,
                 QStringLiteral("'%1' is another element's _id:, so this element draws as '%2'").arg(occurrence, name));
    }
    return name;
}

// A use's key name: its `_id:`, checked as an element's, or its occurrence
// name (reference useKeyName).
QString Validator::useKeyName(const QJsonObject& use) {
    const QJsonValue idNode = use.value(QStringLiteral("kwargs")).toObject().value(QStringLiteral("_id"));
    if (!idNode.isUndefined()) {
        if (literalElementId(idNode).isEmpty()) {
            pushDiag(QStringLiteral("S001"), idNode.isObject() && idNode.toObject().contains(QStringLiteral("loc")) ? idNode : QJsonValue(use),
                     QStringLiteral("_id: takes a string literal of letters, digits and '_' that starts with a letter"));
            return keyNameFor(nextOccurrence(QStringLiteral("use")), QJsonValue(QJsonValue::Undefined), use);
        }
    }
    return keyNameFor(nextOccurrence(QStringLiteral("use")), idNode, use);
}

// Parts, by name. A duplicate declaration keeps the first (reference
// collectPartDecls loop).
void Validator::collectPartDecls(const QJsonValue& parts) {
    for (const QJsonValue& d : parts.toArray()) {
        const QJsonObject decl = d.toObject();
        const QString name = decl.value(QStringLiteral("name")).toString();
        if (partDecls_.contains(name)) {
            pushDiag(QStringLiteral("S012"), d, QStringLiteral("part '%1' is declared twice").arg(name));
        } else {
            partDecls_.insert(name, decl);
        }
        for (const QJsonValue& itemVal : decl.value(QStringLiteral("body")).toArray()) {
            const QJsonObject item = itemVal.toObject();
            // `_` names are meta keywords on a use, so a part's lets cannot take them.
            if (item.value(QStringLiteral("type")).toString() == NodeKind::VarAssign
                && item.value(QStringLiteral("name")).toString().startsWith(QLatin1Char('_'))) {
                pushDiag(QStringLiteral("S012"), d,
                         QStringLiteral("part '%1': a let name may not start with '_': '%2'")
                             .arg(name, item.value(QStringLiteral("name")).toString()));
            }
        }
    }
}

// The authored ids in one naming body, skipping nested part declarations
// (reference authoredIds).
QSet<QString> Validator::authoredIdsIn(const QJsonValue& nodes) const {
    QSet<QString> ids;
    std::function<void(const QJsonValue&)> visit = [&](const QJsonValue& node) {
        if (node.isArray()) {
            for (const QJsonValue& item : node.toArray()) visit(item);
            return;
        }
        if (!node.isObject()) return;
        const QJsonObject object = node.toObject();
        if (object.value(QStringLiteral("type")).toString() == NodeKind::PartDecl) return;
        for (const QJsonValue& idNode : {object.value(QStringLiteral("_id")),
                                         object.value(QStringLiteral("kwargs")).toObject().value(QStringLiteral("_id"))}) {
            const QString id = literalElementId(idNode);
            if (!id.isEmpty()) ids.insert(id);
        }
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            if (it.value().isObject() || it.value().isArray()) visit(it.value());
        }
    };
    visit(nodes);
    return ids;
}

// The part a `use` names, checked against the use's arguments (reference
// resolvePartTarget). A missing target returns an empty object.
QJsonObject Validator::resolvePartTarget(const QJsonObject& use, const QString& useKey) {
    QStringList argNames;
    const QJsonObject kwargs = use.value(QStringLiteral("kwargs")).toObject();
    for (const QString& key : orderedKwargKeys(use)) {
        if (!key.startsWith(QLatin1Char('_'))) argNames.append(key);
    }
    auto lookUp = [&](const QJsonObject& ident) -> QJsonObject {
        const QString name = ident.value(QStringLiteral("name")).toString();
        if (!partDecls_.contains(name)) {
            QStringList names = partDecls_.keys();
            pushDiag(QStringLiteral("S012"), use,
                     QStringLiteral("No part named '%1'. Parts: %2")
                         .arg(name, names.isEmpty() ? QStringLiteral("none") : names.join(QStringLiteral(", "))));
            return QJsonObject();
        }
        const QJsonObject decl = partDecls_.value(name);
        if (decl.value(QStringLiteral("_planIndex")).toInt(0) > statementIndex_) {
            pushDiag(QStringLiteral("S012"), use, QStringLiteral("part '%1' is used before it is declared").arg(name));
            return QJsonObject();
        }
        QSet<QString> lets;
        for (const QJsonValue& itemVal : decl.value(QStringLiteral("body")).toArray()) {
            const QJsonObject item = itemVal.toObject();
            if (item.value(QStringLiteral("type")).toString() == NodeKind::VarAssign) {
                lets.insert(item.value(QStringLiteral("name")).toString());
            }
        }
        for (const QString& argName : argNames) {
            if (!lets.contains(argName)) {
                pushDiag(QStringLiteral("S012"), use,
                         QStringLiteral("part '%1' has no let '%2'").arg(name, argName));
            }
        }
        return decl;
    };
    QJsonValue target = use.value(QStringLiteral("target"));
    if (nodeType(target) == NodeKind::Random) {
        const QJsonObject randObj = target.toObject();
        if (randObj.value(QStringLiteral("fn")).toString() != QStringLiteral("pick")) {
            pushDiag(QStringLiteral("S012"), use, QStringLiteral("use() takes a part name, or pick() of part names"));
            return QJsonObject();
        }
        for (const QJsonValue& arg : randObj.value(QStringLiteral("args")).toArray()) {
            if (nodeType(arg) != NodeKind::Ident) {
                pushDiag(QStringLiteral("S012"), use, QStringLiteral("use(pick(...)) takes part names"));
                return QJsonObject();
            }
            lookUp(arg.toObject());
        }
        target = resolveRandomAt(target, draws::joinKey({useKey, QStringLiteral("part")}));
    }
    if (nodeType(target) != NodeKind::Ident) {
        if (!target.isUndefined() && !target.isNull()) {
            pushDiag(QStringLiteral("S012"), use, QStringLiteral("use() takes a part name, or pick() of part names"));
        }
        return QJsonObject();
    }
    const QJsonObject decl = lookUp(target.toObject());
    if (!decl.isEmpty() && partStack_.contains(decl.value(QStringLiteral("name")).toString())) {
        QStringList chain = partStack_;
        chain.append(decl.value(QStringLiteral("name")).toString());
        pushDiag(QStringLiteral("S012"), use,
                 QStringLiteral("part nesting is circular: %1").arg(chain.join(QStringLiteral(" -> "))));
        return QJsonObject();
    }
    return decl;
}

std::optional<uint32_t> Validator::localSeed(const QJsonObject& call, const QJsonObject& original) {
    const auto node = call.value(QStringLiteral("kwargs")).toObject().value(QStringLiteral("_seed"));
    if (node.isUndefined()) return std::nullopt;
    const double value = node.toObject().value(QStringLiteral("value")).toDouble(-1);
    if (containsRandom(node)) {
        pushDiag(QStringLiteral("S013"), original, QStringLiteral("A random call cannot set _seed: it must be a literal"));
    } else if (nodeType(node) != NodeKind::Number || !std::isfinite(value) || value != std::floor(value)
               || value < 0 || value > std::numeric_limits<uint32_t>::max()) {
        pushDiag(QStringLiteral("S012"), nodeType(call) == NodeKind::Use || !node.toObject().contains(QStringLiteral("loc")) ? QJsonValue(original) : node,
                 QStringLiteral("_seed must be a whole number from 0 to 4294967295"));
    } else {
        return static_cast<uint32_t>(value);
    }
    return std::nullopt;
}

// Evaluate overrides at the use site, then enter the part's naming and draw scope.
void Validator::enterPart(const QJsonObject& decl, const QJsonObject& use, const QString& useKey) {
    const auto ownSeed = localSeed(use, use);
    SavedPartState saved;
    saved.authoredIds = authoredIds_;
    saved.claimedNames = claimedNames_;
    saved.givenNames = givenNames_;
    saved.occurrences = occurrences_;
    saved.keyScope = keyScope_;
    saved.partScope = partScope_;
    saved.scopeSeed = scopeSeed_;
    saved.ifCount = ifCount_;
    saved.letDeclarations = letDeclarations_;
    saved.usePathSize = usePath_.size();
    // The use's arguments replace this part's lets; a use nested inside the
    // body has arguments of its own and must not see or clobber them
    // (reference withPart keeps `overrides` per call).
    saved.overrides = partOverrides_;
    saved.overrideWritten = partOverrideWritten_;
    saved.overrideRandomLets = partOverrideRandomLets_;
    saved.partInstance = partInstance_;
    partInstance_ = ++partInstances_;
    partOverrides_.clear();
    partOverrideWritten_.clear();
    partOverrideRandomLets_.clear();
    const QSet<QString> outerRandomLets = randomLets_;
    const QJsonObject kwargs = use.value(QStringLiteral("kwargs")).toObject();
    for (const QString& name : orderedKwargKeys(use)) {
        if (name.startsWith(QLatin1Char('_'))) continue;
        const QJsonValue writtenVal = kwargs.value(name);
        QJsonValue resolved = substitute(cloneCompilerNode(writtenVal));
        bool isRandomOverride = false;
        if (containsRandom(resolved)) {
            resolved = resolveRandomAt(resolved, draws::joinKey({useKey, QStringLiteral("arg:") + name}));
            if (!resolved.isUndefined()) isRandomOverride = true;
        } else if (nodeType(writtenVal) == NodeKind::Ident
                   && outerRandomLets.contains(writtenVal.toObject().value(QStringLiteral("name")).toString())) {
            isRandomOverride = true;
        }
        if (!resolved.isUndefined()) {
            partOverrides_.insert(name, resolved);
            partOverrideWritten_.insert(name, writtenVal);
            if (isRandomOverride) partOverrideRandomLets_.insert(name);
        }
    }
    for (const QJsonValue& itemVal : decl.value(QStringLiteral("body")).toArray()) {
        const QJsonObject item = itemVal.toObject();
        if (item.value(QStringLiteral("type")).toString() != NodeKind::VarAssign) continue;
        const QString name = item.value(QStringLiteral("name")).toString();
        if (!saved.shadowed.contains(name)) {
            saved.shadowed.insert(name, symbols_.contains(name) ? symbols_.value(name)
                                                                 : QJsonValue(QJsonValue::Undefined));
            saved.shadowedRandomLets.insert(name, randomLets_.contains(name));
        }
    }
    partStates_.append(saved);

    authoredIds_ = authoredIdsIn(decl.value(QStringLiteral("body")));
    claimedNames_.clear();
    givenNames_.clear();
    occurrences_.clear();
    ifCount_ = 0;
    letDeclarations_.clear();
    if (ownSeed) {
        scopeSeed_ = ownSeed;
        keyScope_ = QStringList{QStringLiteral("part:") + decl.value(QStringLiteral("name")).toString()};
    } else {
        keyScope_.append(useKey);
    }
    partScope_ = keyScope_.join(QLatin1Char('/'));
    usePath_.append(qMakePair(useKey.mid(QStringLiteral("use@").size()),
                              !use.value(QStringLiteral("kwargs")).toObject().value(QStringLiteral("_id")).isUndefined()));
    partStack_.append(decl.value(QStringLiteral("name")).toString());
}

void Validator::declarePartLet(const QJsonObject& item) {
    bindVar(item);
    const QString name = item.value(QStringLiteral("name")).toString();
    if (partOverrides_.contains(name)) {
        // The use's argument takes the let's place; its unmarked elements draw
        // under the replaced let's key and are counted locally so they do not
        // consume the part body's occurrences (reference withPart).
        recordLetCallPositions(partOverrideWritten_.value(name));
        QJsonValue value = cloneCompilerNode(partOverrides_.value(name));
        const QString vt = nodeType(value);
        if (vt == NodeKind::Chain || vt == NodeKind::Call) {
            const QString letKey = lastBindLetKey_.isEmpty()
                ? draws::joinKey(keyScope_ + QStringList{letKeyOf(name, QStringLiteral("effect"))})
                : lastBindLetKey_;
            QMap<QString, int> counts;
            auto markOverrideCall = [&](QJsonObject& c) -> bool {
                if (c.contains(QStringLiteral("_letKey"))) return false;
                const QString cname = c.value(QStringLiteral("name")).toString();
                if (cname.isEmpty()) return false;
                const int n = ++counts[cname];
                c.insert(QStringLiteral("_letKey"), letKey);
                c.insert(QStringLiteral("_letOccurrence"), cname + QLatin1Char('_') + QString::number(n));
                c.insert(QStringLiteral("_letPartInstance"), partInstance_);
                c.insert(QStringLiteral("_heldByLet"), true);
                if (c.value(QStringLiteral("kwargs")).isObject()) {
                    QJsonObject kw = c.value(QStringLiteral("kwargs")).toObject();
                    if (kw.value(QStringLiteral("_id")).isObject()) {
                        QJsonObject idObj = kw.value(QStringLiteral("_id")).toObject();
                        if (!idObj.contains(QStringLiteral("_letIdOrigin"))) {
                            idObj.insert(QStringLiteral("_letIdOrigin"), ++letIdOrigins_);
                            kw.insert(QStringLiteral("_id"), idObj);
                            c.insert(QStringLiteral("kwargs"), kw);
                        }
                    }
                }
                return true;
            };
            if (vt == NodeKind::Chain) {
                QJsonObject obj = value.toObject();
                QJsonArray chain = obj.value(QStringLiteral("chain")).toArray();
                QVector<int> ownIndices;
                QVector<QJsonObject> ownCalls;
                for (int i = 0; i < chain.size(); ++i) {
                    if (nodeType(chain.at(i)) != NodeKind::Call) continue;
                    QJsonObject c = chain.at(i).toObject();
                    if (markOverrideCall(c)) {
                        ownIndices.append(i);
                        ownCalls.append(c);
                    }
                    chain.replace(i, c);
                }
                nameLetElements(ownCalls, letKey);
                for (int i = 0; i < ownIndices.size(); ++i) {
                    chain.replace(ownIndices.at(i), ownCalls.at(i));
                }
                obj.insert(QStringLiteral("chain"), chain);
                value = obj;
            } else {
                QJsonObject c = value.toObject();
                QVector<QJsonObject> ownCalls;
                if (markOverrideCall(c)) ownCalls.append(c);
                nameLetElements(ownCalls, letKey);
                value = ownCalls.isEmpty() ? c : ownCalls.first();
            }
        }
        symbols_.insert(name, value);
        if (partOverrideRandomLets_.contains(name)) randomLets_.insert(name);
        else randomLets_.remove(name);
    }
}

void Validator::leavePart() {
    if (partStates_.isEmpty()) return;
    const SavedPartState saved = partStates_.takeLast();
    partStack_.removeLast();
    usePath_.resize(saved.usePathSize);
    keyScope_ = saved.keyScope;
    partScope_ = saved.partScope;
    scopeSeed_ = saved.scopeSeed;
    ifCount_ = saved.ifCount;
    letDeclarations_ = saved.letDeclarations;
    authoredIds_ = saved.authoredIds;
    claimedNames_ = saved.claimedNames;
    givenNames_ = saved.givenNames;
    occurrences_ = saved.occurrences;
    for (auto it = saved.shadowed.constBegin(); it != saved.shadowed.constEnd(); ++it) {
        if (it.value().isUndefined()) symbols_.remove(it.key());
        else symbols_.insert(it.key(), it.value());
        if (saved.shadowedRandomLets.value(it.key(), false)) randomLets_.insert(it.key());
        else randomLets_.remove(it.key());
    }
    partOverrides_ = saved.overrides;
    partOverrideWritten_ = saved.overrideWritten;
    partOverrideRandomLets_ = saved.overrideRandomLets;
    partInstance_ = saved.partInstance;
}

void Validator::applyIdScope(QJsonObject& step) {
    QJsonObject args = step.value(QStringLiteral("args")).toObject();
    if (!args.contains(QStringLiteral("_idScope"))) return;
    const QString scope = args.value(QStringLiteral("_idScope")).toString();
    args.remove(QStringLiteral("_idScope"));
    step.insert(QStringLiteral("args"), args);
    if (!scope.isEmpty()) step.insert(QStringLiteral("idScope"), scope);
}

void Validator::nameElement(QJsonObject& step, const QJsonObject& original, const QJsonObject& call, bool heldByLet) {
    if (heldByLet) return;
    const QString name = call.value(QStringLiteral("name")).toString();
    const QString occurrence = nextOccurrence(name);
    const QJsonValue idNode = call.value(QStringLiteral("kwargs")).toObject().value(QStringLiteral("_id"));
    const QString key = keyNameFor(occurrence, idNode, original);
    step.insert(QStringLiteral("occurrence"), occurrence);
    step.insert(QStringLiteral("keyName"), key);
    // In a part body, an element's step also carries its use path, for a host
    // that names it (reference validator.js: step.usePath).
    if (!usePath_.isEmpty()) {
        QJsonArray path;
        for (const auto& u : usePath_) path.append(u.first);
        step.insert(QStringLiteral("usePath"), path);
    }
}

bool Validator::recordElementId(const QJsonValue& id, const QJsonValue& element, QJsonObject& args) {
    if (id.isUndefined()) return false;
    const QJsonObject node = id.toObject();
    const QJsonValue at = node.contains(QStringLiteral("loc")) ? id : element;
    if (node.contains(QStringLiteral("_varRef")) || literalElementId(id).isEmpty()) {
        pushDiag(QStringLiteral("S001"), at,
                 QStringLiteral("_id: takes a string literal of letters, digits and '_' that starts with a letter"));
        return false;
    }
    const QString idStr = node.value(QStringLiteral("value")).toString();
    args.insert(QStringLiteral("_id"), idStr);
    const QJsonValue originVal = node.value(QStringLiteral("_letIdOrigin"));
    if (originVal.isDouble()) {
        const int origin = originVal.toInt();
        if (usedLetIds_.contains(origin)) {
            pushDiag(QStringLiteral("S011"), at,
                     QStringLiteral("_id: \"%1\" is in a 'let' value used more than once, so its uses would share one id").arg(idStr));
            return false;
        }
        usedLetIds_.insert(origin);
    }
    // The naming scope travels with the args until the step exists
    // (applyIdScope), mirroring the reference's per-args element record.
    args.insert(QStringLiteral("_idScope"), idScope());
    // Duplicates are settled per naming scope in first-occurrence group order
    // (reference settleElementIds groups by `${scope}\u0000${id}`).
    const QString key = idScope() + QStringLiteral("\u0000") + idStr;
    if (seenElementIds_.contains(key)) {
        duplicateIdGroups_[key].append(qMakePair(idStr, at));
        return true;
    }
    seenElementIds_.insert(key);
    elementIdOrder_.append(key);
    return false;
}

QJsonValue Validator::resolveCall(QJsonObject call) {
    const QString name = call.value(QStringLiteral("name")).toString();
    if (!symbols_.contains(name)) return call;
    const QJsonValue val = symbols_.value(name);
    const QString vt = nodeType(val);
    if (vt == NodeKind::Ident) {
        QJsonObject out = call;
        out.insert(QStringLiteral("name"), val.toObject().value(QStringLiteral("name")));
        return out;
    }
    if (vt == NodeKind::Call) {
        const QJsonObject valObj = val.toObject();
        QJsonArray mergedArgs = valObj.value(QStringLiteral("args")).toArray();
        for (const QJsonValue& a : call.value(QStringLiteral("args")).toArray()) mergedArgs.append(a); // APPEND
        QJsonObject mergedKw;
        bool haveKw = false;
        if (valObj.contains(QStringLiteral("kwargs"))) {
            mergedKw = valObj.value(QStringLiteral("kwargs")).toObject();
            haveKw = true;
        }
        if (call.contains(QStringLiteral("kwargs"))) {
            haveKw = true;
            const QJsonObject ck = call.value(QStringLiteral("kwargs")).toObject();
            for (auto it = ck.constBegin(); it != ck.constEnd(); ++it) mergedKw.insert(it.key(), it.value());
        }
        QJsonObject merged;
        merged.insert(QStringLiteral("type"), NodeKind::Call);
        merged.insert(QStringLiteral("name"), valObj.value(QStringLiteral("name")));
        merged.insert(QStringLiteral("args"), mergedArgs);
        if (haveKw && !mergedArgs.isEmpty() && !isWrittenMixed(valObj) && !isWrittenMixed(call)) {
            bool hasBoundKeyword = false;
            const QJsonObject storedKw = valObj.value(QStringLiteral("kwargs")).toObject();
            for (auto it = storedKw.constBegin(); it != storedKw.constEnd(); ++it) {
                if (it.key() != QStringLiteral("_skip") && it.key() != QStringLiteral("_id")) hasBoundKeyword = true;
            }
            const QJsonValue oldLimit = valObj.value(QStringLiteral("positionalsByIndex")).toObject()
                .value(QStringLiteral("colorSplatLimit"));
            const int limit = hasBoundKeyword
                ? (oldLimit.isUndefined() ? static_cast<int>(valObj.value(QStringLiteral("args")).toArray().size()) : oldLimit.toInt())
                : static_cast<int>(mergedArgs.size());
            merged.insert(QStringLiteral("positionalsByIndex"), QJsonObject{{QStringLiteral("colorSplatLimit"), limit}});
        }
        copyLetMarks(valObj, merged);
        merged.insert(QStringLiteral("_letCallName"), name);
        merged.insert(QStringLiteral("_heldByLet"), true);
        const QString keyPart = valObj.value(QStringLiteral("_letKey")).toString();
        merged.insert(QStringLiteral("_letActiveId"),
                      QString::number(valObj.value(QStringLiteral("_letPartInstance")).toInt(partInstance_))
                          + QLatin1Char('\x01') + (keyPart.isEmpty() ? name : keyPart));
        merged.insert(QStringLiteral("_letStoredPosCount"),
                      static_cast<int>(valObj.value(QStringLiteral("args")).toArray().size()));
        QJsonArray callSiteKw;
        if (call.contains(QStringLiteral("kwargs"))) {
            const QJsonObject ck = call.value(QStringLiteral("kwargs")).toObject();
            for (auto it = ck.constBegin(); it != ck.constEnd(); ++it) callSiteKw.append(it.key());
        }
        merged.insert(QStringLiteral("_letCallSiteKwargs"), callSiteKw);
        const QJsonValue loc = call.contains(QStringLiteral("loc")) ? call.value(QStringLiteral("loc")) : valObj.value(QStringLiteral("loc"));
        if (!loc.isUndefined()) merged.insert(QStringLiteral("loc"), loc);
        if (haveKw) merged.insert(QStringLiteral("kwargs"), mergedKw);
        if (call.contains(QStringLiteral("namespace"))) {
            merged.insert(QStringLiteral("namespace"), call.value(QStringLiteral("namespace")));
        } else if (valObj.contains(QStringLiteral("namespace"))) {
            merged.insert(QStringLiteral("namespace"), valObj.value(QStringLiteral("namespace")));
        }
        return merged;
    }
    return call;
}

QJsonValue Validator::firstChainCall(const QJsonValue& node) {
    if (!node.isObject()) return QJsonValue(QJsonValue::Undefined);
    const QJsonObject o = node.toObject();
    const QString t = o.value(QStringLiteral("type")).toString();
    if (t == NodeKind::Call) return node;
    if (t == NodeKind::Chain) {
        const QJsonArray chain = o.value(QStringLiteral("chain")).toArray();
        if (!chain.isEmpty() && nodeType(chain.first()) == NodeKind::Call) return chain.first();
    }
    return QJsonValue(QJsonValue::Undefined);
}

// {call,index} of the first STARTER op in the chain, or Undefined. NOTE:
// the QUERY name here is the call's BARE name UNLESS its namespace was
// explicitly resolved (from()) -- see file header re: isStarterOp's
// bare-name limitation, ported bug-for-bug.
QJsonValue Validator::getStarterInfo(const QJsonValue& node) {
    if (!node.isObject()) return QJsonValue(QJsonValue::Undefined);
    const QJsonObject o = node.toObject();
    const QString t = o.value(QStringLiteral("type")).toString();
    auto queryName = [](const QJsonObject& call) {
        QString name = call.value(QStringLiteral("name")).toString();
        const QJsonValue ns = call.value(QStringLiteral("namespace"));
        if (ns.isObject() && isTruthy(ns.toObject().value(QStringLiteral("resolved")))) {
            name = ns.toObject().value(QStringLiteral("resolved")).toString() + QLatin1Char('.') + name;
        }
        return name;
    };
    if (t == NodeKind::Call) {
        if (reg_.isStarterOp(queryName(o))) {
            QJsonObject info;
            info.insert(QStringLiteral("call"), o);
            info.insert(QStringLiteral("index"), 0);
            return info;
        }
        return QJsonValue(QJsonValue::Undefined);
    }
    if (t == NodeKind::Chain) {
        const QJsonArray chain = o.value(QStringLiteral("chain")).toArray();
        for (int i = 0; i < chain.size(); ++i) {
            if (nodeType(chain.at(i)) == NodeKind::Call && reg_.isStarterOp(queryName(chain.at(i).toObject()))) {
                QJsonObject info;
                info.insert(QStringLiteral("call"), chain.at(i));
                info.insert(QStringLiteral("index"), i);
                return info;
            }
        }
    }
    return QJsonValue(QJsonValue::Undefined);
}

bool Validator::isStarterChain(const QJsonValue& node) {
    if (nodeType(node) != NodeKind::Chain) return false;
    const QJsonValue info = getStarterInfo(node);
    return info.isObject() && info.toObject().value(QStringLiteral("index")).toInt(-1) == 0;
}

QJsonValue Validator::substitute(const QJsonValue& nodeVal, const QStringList& resolving) {
    // The reference substitutes a CLONE only where it substitutes:
    // `substitute(clone(symbols.get(name)))` at the symbol branch, and
    // `{...node}` / rebuilt Call/Chain objects elsewhere. Everything else
    // returns the SAME node object, so the parser's non-enumerable position/
    // id survive a pass-through and the readsBeforeLet WeakSet can still
    // recognize the node (suppression contract, reference 9cc041d0). This
    // port keeps that shape: pass-throughs return the original value with
    // its private keys; private compiler keys are stripped exactly where the
    // reference's clone()/spread would drop them.
    return substituteInternal(nodeVal, resolving);
}

QJsonValue Validator::substituteInternal(const QJsonValue& nodeVal, const QStringList& resolving) {
    DepthGuard guard(evalDepth_, kMaxEvalDepth);
    if (!nodeVal.isObject()) return nodeVal;
    const QJsonObject node = nodeVal.toObject();
    const QString t = node.value(QStringLiteral("type")).toString();
    if (t == NodeKind::Ident) {
        const QString name = node.value(QStringLiteral("name")).toString();
        if (resolving.contains(name)) {
            const int cycleStart = resolving.indexOf(name);
            QStringList cycle = resolving.mid(cycleStart);
            cycle.append(name);
            const QString cycleKey = cycle.join(QStringLiteral(" -> "));
            if (!reportedAutomationCycles_.contains(cycleKey)) {
                reportedAutomationCycles_.insert(cycleKey);
                pushDiag(QStringLiteral("S001"), node,
                         QStringLiteral("Automation cycle detected: %1").arg(cycleKey));
            }
            QJsonObject invalid = ast::number(0);
            invalid.insert(QStringLiteral("_automationInvalid"), true);
            return invalid;
        }
    }
    if (t == NodeKind::Ident && symbols_.contains(node.value(QStringLiteral("name")).toString())) {
        const QString name = node.value(QStringLiteral("name")).toString();
        QStringList nestedResolving = resolving;
        nestedResolving.append(name);
        QJsonValue result = substitute(cloneCompilerNode(symbols_.value(name)), nestedResolving);
        // Marks the substituted node as having come from a variable
        // reference -- resolveNumericArg's Number/Boolean case and
        // compileAutomationDescriptor both read this back (verified against the
        // oracle: `let o = osc(...); noise(scaleX: o)` embeds `_varRef`
        // BOTH at the Oscillator value's top level AND nested inside its
        // `_ast` copy, because the mutation happens on the shared node
        // object here, before compileAutomationDescriptor captures it as `_ast`).
        if (result.isObject()) {
            QJsonObject r = result.toObject();
            r.insert(QStringLiteral("_varRef"), node.value(QStringLiteral("name")));
            result = r;
        }
        return result;
    }
    if (t == NodeKind::Random) {
        QJsonObject mapped = node;
        QJsonArray mappedArgs;
        for (const QJsonValue& a : node.value(QStringLiteral("args")).toArray()) {
            mappedArgs.append(substitute(a, resolving));
        }
        mapped.insert(QStringLiteral("args"), mappedArgs);
        if (node.contains(QStringLiteral("kwargs"))) {
            QJsonObject kw;
            const QJsonObject srcKw = node.value(QStringLiteral("kwargs")).toObject();
            for (auto it = srcKw.constBegin(); it != srcKw.constEnd(); ++it) {
                kw.insert(it.key(), substitute(it.value(), resolving));
            }
            mapped.insert(QStringLiteral("kwargs"), kw);
        }
        return mapped;
    }
    if (t == NodeKind::Binary) {
        QJsonObject mapped = node;
        mapped.insert(QStringLiteral("left"), substitute(node.value(QStringLiteral("left")), resolving));
        mapped.insert(QStringLiteral("right"), substitute(node.value(QStringLiteral("right")), resolving));
        return mapped;
    }
    if (t == NodeKind::Unary) {
        QJsonObject mapped = node;
        mapped.insert(QStringLiteral("arg"), substitute(node.value(QStringLiteral("arg")), resolving));
        return mapped;
    }
    if (automationFields().contains(t)) {
        // Reference `{...node}` spread: the mapped automation node drops the
        // parser's non-enumerable position/id, exactly as the stripped clone
        // here does.
        QJsonObject mapped = node;
        for (const QString& field : automationFields().value(t)) {
            if (node.contains(field)) mapped.insert(field, substitute(node.value(field), resolving));
        }
        return stripPrivateCompilerKeys(mapped);
    }
    if (t == NodeKind::Chain) {
        QJsonArray mapped;
        for (const QJsonValue& entry : node.value(QStringLiteral("chain")).toArray()) mapped.append(substitute(entry, resolving));
        return QJsonObject{{QStringLiteral("type"), NodeKind::Chain}, {QStringLiteral("chain"), mapped}};
    }
    if (t == NodeKind::Call) {
        QJsonArray mappedArgs;
        for (const QJsonValue& a : node.value(QStringLiteral("args")).toArray()) mappedArgs.append(substitute(a, resolving));
        QJsonObject mappedCall;
        mappedCall.insert(QStringLiteral("type"), NodeKind::Call);
        mappedCall.insert(QStringLiteral("name"), node.value(QStringLiteral("name")));
        mappedCall.insert(QStringLiteral("args"), mappedArgs);
        if (node.contains(QStringLiteral("loc"))) mappedCall.insert(QStringLiteral("loc"), node.value(QStringLiteral("loc")));
        mappedCall.insert(QStringLiteral("namespace"), node.value(QStringLiteral("namespace")));
        mappedCall.insert(QStringLiteral("_kwargOrder"), node.value(QStringLiteral("_kwargOrder")));
        if (node.contains(QStringLiteral("positionalsByIndex"))) mappedCall.insert(QStringLiteral("positionalsByIndex"), node.value(QStringLiteral("positionalsByIndex")));
        copyLetMarks(node, mappedCall);
        if (!resolving.isEmpty() || node.value(QStringLiteral("_heldByLet")).toBool()) {
            mappedCall.insert(QStringLiteral("_heldByLet"), true);
        }
        if (node.contains(QStringLiteral("kwargs"))) {
            QJsonObject kw;
            const QJsonObject srcKw = node.value(QStringLiteral("kwargs")).toObject();
            for (auto it = srcKw.constBegin(); it != srcKw.constEnd(); ++it) kw.insert(it.key(), substitute(it.value(), resolving));
            mappedCall.insert(QStringLiteral("kwargs"), kw);
        }
        return resolveCall(mappedCall);
    }
    return nodeVal;
}

QString Validator::letKeyOf(const QString& name, const QString& kind) {
    const QString scopeKey = keyScope_.join(QLatin1Char('/')) + QLatin1Char('|') + name + QLatin1Char('|') + kind;
    const int k = ++letDeclarations_[scopeKey];
    return k == 1 ? (QStringLiteral("let:") + name) : QStringLiteral("let:%1#%2").arg(name).arg(k);
}

bool Validator::readsRandomLet(const QJsonValue& nodeVal) const {
    if (nodeVal.isArray()) {
        for (const QJsonValue& item : nodeVal.toArray()) {
            if (readsRandomLet(item)) return true;
        }
        return false;
    }
    if (!nodeVal.isObject()) return false;
    const QJsonObject node = nodeVal.toObject();
    if (node.value(QStringLiteral("type")).toString() == NodeKind::Ident
        && randomLets_.contains(node.value(QStringLiteral("name")).toString())) {
        return true;
    }
    for (auto it = node.constBegin(); it != node.constEnd(); ++it) {
        if (it.key() == QStringLiteral("loc")) continue;
        if (readsRandomLet(it.value())) return true;
    }
    return false;
}

QString Validator::drawParamName(const QString& opName, const QString& paramName) const {
    const QJsonObject aliases = reg_.getParamAliases(opName);
    if (!aliases.isEmpty()) {
        for (const QString& oldName : reg_.paramAliasOrder(opName)) {
            if (aliases.value(oldName).toString() == paramName) return oldName;
        }
    }
    return paramName;
}

QStringList Validator::choicesFor(const QJsonValue& effectVal, const QJsonValue& paramVal) const {
    const QJsonObject effect = effectVal.toObject();
    const QString effectType = nodeType(effectVal);
    QStringList candidates;
    QString effectName;
    if (effectType == NodeKind::Member && effect.value(QStringLiteral("path")).toArray().size() == 2) {
        const QJsonArray path = effect.value(QStringLiteral("path")).toArray();
        const QString full = path.at(0).toString() + QLatin1Char('.') + path.at(1).toString();
        candidates.append(full);
        effectName = full;
    } else if (effectType == NodeKind::Ident) {
        effectName = effect.value(QStringLiteral("name")).toString();
        for (const QString& ns : programSearchOrder_) {
            const QString candidate = ns + QLatin1Char('.') + effectName;
            if (reg_.getOp(candidate) != nullptr) candidates.append(candidate);
        }
        if (candidates.size() > 1) {
            throw RandomCallError(
                effectVal,
                QStringLiteral("choices(): effect name '%1' is ambiguous: %2")
                    .arg(effectName, candidates.join(QStringLiteral(", "))));
        }
    } else {
        throw RandomCallError(effectVal, QStringLiteral("choices() requires an effect name"));
    }

    const OpSpec* spec = candidates.isEmpty() ? nullptr : reg_.getOp(candidates.first());
    if (spec == nullptr) {
        throw RandomCallError(effectVal, QStringLiteral("choices(): unknown effect '%1'").arg(effectName));
    }
    if (nodeType(paramVal) != NodeKind::Ident) {
        throw RandomCallError(paramVal, QStringLiteral("choices() requires a parameter name"));
    }
    const QString paramName = paramVal.toObject().value(QStringLiteral("name")).toString();
    const ParamDef* found = nullptr;
    for (const ParamDef& def : spec->args) {
        if (def.name == paramName) {
            found = &def;
            break;
        }
    }
    if (found == nullptr) {
        throw RandomCallError(
            paramVal,
            QStringLiteral("choices(): effect '%1' has no parameter named '%2'").arg(effectName, paramName));
    }
    if (found->choiceOrder.isEmpty()) {
        throw RandomCallError(
            paramVal,
            QStringLiteral("choices(): parameter '%1' of '%2' has no choices").arg(paramName, effectName));
    }
    return found->choiceOrder;
}

QJsonArray Validator::resolveChoices(const QJsonObject& node) const {
    const QJsonArray args = node.value(QStringLiteral("args")).toArray();
    if (args.size() != 2 || node.contains(QStringLiteral("kwargs"))) {
        throw RandomCallError(node, QStringLiteral("choices(effect, parameter) requires an effect and a parameter"));
    }
    const QStringList names = choicesFor(args.at(0), args.at(1));
    QJsonArray out;
    for (const QString& n : names) {
        QJsonObject ident{{QStringLiteral("type"), NodeKind::Ident}, {QStringLiteral("name"), n}};
        out.append(withLoc(ident, node));
    }
    return out;
}

uint32_t Validator::drawForRandom(const QJsonObject& node, uint32_t seed, const QString& baseKey,
                                  const QStringList& path) const {
    const QJsonObject kw = node.value(QStringLiteral("kwargs")).toObject();
    if (kw.contains(QStringLiteral("seed"))) {
        const QJsonValue own = kw.value(QStringLiteral("seed"));
        const QJsonValue ownVal = own.toObject().value(QStringLiteral("value"));
        const double d = ownVal.toDouble(-1.0);
        if (nodeType(own) != NodeKind::Number || !ownVal.isDouble() || !std::isfinite(d)
            || std::floor(d) != d || d < 0.0 || d > 4294967295.0) {
            throw RandomCallError(
                own,
                QStringLiteral("%1(seed:) must be a whole number from 0 to 4294967295")
                    .arg(node.value(QStringLiteral("fn")).toString()),
                nodeType(own) == NodeKind::Random ? QStringLiteral("S013") : QStringLiteral("S012"));
        }
        return draws::drawU32(static_cast<uint32_t>(d), draws::kPinKey);
    }
    QStringList segs;
    if (!baseKey.isEmpty()) segs.append(baseKey);
    segs.append(path);
    return draws::drawU32(seed, draws::joinKey(segs));
}

QJsonValue Validator::resolveRandomPick(const QJsonObject& node, uint32_t seed, const QString& baseKey,
                                        const QStringList& path) const {
    for (const QString& key : orderedKwargKeys(node)) {
        if (key != QStringLiteral("seed")) {
            throw RandomCallError(node, QStringLiteral("pick() has no argument '%1'").arg(key));
        }
    }
    QJsonArray items;
    const QJsonArray args = node.value(QStringLiteral("args")).toArray();
    for (int i = 0; i < args.size(); ++i) {
        const QJsonValue arg = args.at(i);
        if (nodeType(arg) == NodeKind::Random
            && arg.toObject().value(QStringLiteral("fn")).toString() == QStringLiteral("choices")) {
            if (symbols_.contains(QStringLiteral("choices"))) {
                throw RandomCallError(arg, QStringLiteral("'choices' is a variable here and cannot be called"));
            }
            for (const QJsonValue& choice : resolveChoices(arg.toObject())) {
                items.append(choice);
            }
        } else {
            QStringList childPath = path;
            childPath.append(draws::pathSegment::arg(i));
            items.append(resolveRandomNode(arg, seed, baseKey, childPath));
        }
    }
    if (items.isEmpty()) {
        throw RandomCallError(node, QStringLiteral("pick() needs at least one value"));
    }
    const uint32_t u = drawForRandom(node, seed, baseKey, path);
    try {
        return items.at(draws::pickIndex(u, static_cast<int>(items.size())));
    } catch (const std::out_of_range& e) {
        throw RandomCallError(node, QString::fromUtf8(e.what()));
    }
}

QJsonValue Validator::resolveRandomCall(const QJsonObject& node, uint32_t seed, const QString& baseKey,
                                        const QStringList& path) const {
    const QString fn = node.value(QStringLiteral("fn")).toString();
    if (symbols_.contains(fn)) {
        throw RandomCallError(node, QStringLiteral("'%1' is a variable here and cannot be called").arg(fn));
    }
    if (fn == QStringLiteral("choices")) {
        (void)resolveChoices(node);
        throw RandomCallError(
            node, QStringLiteral("choices() produced a list where a single value was expected. Wrap it in pick()"));
    }
    if (fn == QStringLiteral("pick")) {
        return resolveRandomPick(node, seed, baseKey, path);
    }

    QStringList names;
    if (fn == QStringLiteral("rand") || fn == QStringLiteral("randInt")) {
        names = {QStringLiteral("min"), QStringLiteral("max")};
    } else if (fn == QStringLiteral("chance")) {
        names = {QStringLiteral("p")};
    } else if (fn == QStringLiteral("randColor")) {
        names = {QStringLiteral("h"), QStringLiteral("s"), QStringLiteral("v")};
    } else {
        throw RandomCallError(node, QStringLiteral("unknown random function '%1'").arg(fn));
    }

    const QJsonArray args = node.value(QStringLiteral("args")).toArray();
    if (args.size() > names.size()) {
        throw RandomCallError(
            node,
            QStringLiteral("%1() takes at most %2 argument%3")
                .arg(fn)
                .arg(names.size())
                .arg(names.size() == 1 ? QString() : QStringLiteral("s")));
    }
    QMap<QString, QJsonValue> bound;
    for (int i = 0; i < args.size(); ++i) {
        bound.insert(names.at(i), args.at(i));
    }
    const QJsonObject kw = node.value(QStringLiteral("kwargs")).toObject();
    for (const QString& key : orderedKwargKeys(node)) {
        if (key == QStringLiteral("seed")) continue;
        if (!names.contains(key)) {
            throw RandomCallError(node, QStringLiteral("%1() has no argument '%2'").arg(fn, key));
        }
        if (bound.contains(key)) {
            throw RandomCallError(node, QStringLiteral("'%1' is passed twice to %2()").arg(key, fn));
        }
        bound.insert(key, kw.value(key));
    }

    QMap<QString, QJsonValue> value;
    for (const QString& name : names) {
        if (bound.contains(name)) {
            QStringList childPath = path;
            childPath.append(draws::pathSegment::named(name));
            value.insert(name, resolveRandomNode(bound.value(name), seed, baseKey, childPath));
        }
    }

    const uint32_t u = drawForRandom(node, seed, baseKey, path);
    try {
        if (fn == QStringLiteral("rand")) {
            const bool hasMin = value.contains(QStringLiteral("min"));
            const bool hasMax = value.contains(QStringLiteral("max"));
            if (hasMin != hasMax) {
                throw RandomCallError(node, QStringLiteral("rand(min, max) requires both bounds or neither"));
            }
            if (!hasMin) return withLoc(ast::number(draws::randFrom(u)), node);
            const double minV = numberOf(value.value(QStringLiteral("min")), QStringLiteral("rand(min, max)"));
            const double maxV = numberOf(value.value(QStringLiteral("max")), QStringLiteral("rand(min, max)"));
            return withLoc(ast::number(draws::randFrom(u, minV, maxV)), node);
        }
        if (fn == QStringLiteral("randInt")) {
            if (!value.contains(QStringLiteral("min")) || !value.contains(QStringLiteral("max"))) {
                throw RandomCallError(node, QStringLiteral("randInt(min, max) requires exactly 2 arguments"));
            }
            const double minV = numberOf(value.value(QStringLiteral("min")), QStringLiteral("randInt(min, max)"));
            const double maxV = numberOf(value.value(QStringLiteral("max")), QStringLiteral("randInt(min, max)"));
            return withLoc(ast::number(draws::randIntFrom(u, minV, maxV)), node);
        }
        if (fn == QStringLiteral("chance")) {
            if (!value.contains(QStringLiteral("p"))) {
                throw RandomCallError(node, QStringLiteral("chance(p) requires a probability"));
            }
            const double p = numberOf(value.value(QStringLiteral("p")), QStringLiteral("chance(p)"));
            QJsonObject out{{QStringLiteral("type"), NodeKind::Boolean},
                            {QStringLiteral("value"), draws::chanceFrom(u, p)}};
            return withLoc(out, node);
        }
        std::optional<double> hOpt;
        std::optional<double> sOpt;
        std::optional<double> vOpt;
        if (value.contains(QStringLiteral("h"))) {
            hOpt = numberOf(value.value(QStringLiteral("h")), QStringLiteral("randColor()"));
        }
        if (value.contains(QStringLiteral("s"))) {
            sOpt = numberOf(value.value(QStringLiteral("s")), QStringLiteral("randColor()"));
        }
        if (value.contains(QStringLiteral("v"))) {
            vOpt = numberOf(value.value(QStringLiteral("v")), QStringLiteral("randColor()"));
        }
        QJsonObject color{{QStringLiteral("type"), NodeKind::Color},
                          {QStringLiteral("value"), draws::randColorRgbaFrom(u, hOpt, sOpt, vOpt)}};
        return withLoc(color, node);
    } catch (const std::out_of_range& e) {
        throw RandomCallError(node, QString::fromUtf8(e.what()));
    }
}

QJsonValue Validator::resolveRandomNode(const QJsonValue& nodeVal, uint32_t seed, const QString& baseKey,
                                        const QStringList& path) const {
    DepthGuard guard(evalDepth_, kMaxEvalDepth);
    if (!nodeVal.isObject()) return nodeVal;
    const QJsonObject node = nodeVal.toObject();
    const QString t = node.value(QStringLiteral("type")).toString();
    if (t == NodeKind::Random) {
        return resolveRandomCall(node, seed, baseKey, path);
    }
    if (t == NodeKind::Binary) {
        const QString op = node.value(QStringLiteral("op")).toString();
        const QString opWhat = QStringLiteral("'%1'").arg(op);
        QStringList p0 = path;
        p0.append(draws::pathSegment::operand(0));
        QStringList p1 = path;
        p1.append(draws::pathSegment::operand(1));
        const double left = numberOf(resolveRandomNode(node.value(QStringLiteral("left")), seed, baseKey, p0), opWhat);
        const double right = numberOf(resolveRandomNode(node.value(QStringLiteral("right")), seed, baseKey, p1), opWhat);
        double res = 0.0;
        if (op == QStringLiteral("+")) res = left + right;
        else if (op == QStringLiteral("-")) res = left - right;
        else if (op == QStringLiteral("*")) res = left * right;
        else if (op == QStringLiteral("/")) {
            if (right == 0.0) {
                throw RandomCallError(nodeVal, QStringLiteral("division by zero"), QStringLiteral("S012"), true);
            }
            res = left / right;
        } else {
            throw RandomCallError(nodeVal, QStringLiteral("unsupported operator '%1'").arg(op));
        }
        if (!std::isfinite(res)) {
            throw RandomCallError(nodeVal, QStringLiteral("'%1' produced a non-finite number").arg(op),
                                  QStringLiteral("S012"), true);
        }
        return withLoc(ast::number(res), node);
    }
    if (t == NodeKind::Unary) {
        QStringList p0 = path;
        p0.append(draws::pathSegment::operand(0));
        const double val = numberOf(resolveRandomNode(node.value(QStringLiteral("arg")), seed, baseKey, p0),
                                    QStringLiteral("'-'"));
        return withLoc(ast::number(-val), node);
    }
    if (t == NodeKind::ArrayLiteral) {
        QJsonObject resolved = node;
        QJsonArray els;
        const QJsonArray src = node.value(QStringLiteral("elements")).toArray();
        for (int i = 0; i < src.size(); ++i) {
            QStringList childPath = path;
            childPath.append(draws::pathSegment::component(i));
            els.append(resolveRandomNode(src.at(i), seed, baseKey, childPath));
        }
        resolved.insert(QStringLiteral("elements"), els);
        return resolved;
    }
    if (t == NodeKind::Call) {
        if (!isVectorCall(nodeVal)) return nodeVal;
        QJsonObject resolved = node;
        QJsonArray mappedArgs;
        const QJsonArray srcArgs = node.value(QStringLiteral("args")).toArray();
        for (int i = 0; i < srcArgs.size(); ++i) {
            QStringList childPath = path;
            childPath.append(draws::pathSegment::component(i));
            mappedArgs.append(resolveRandomNode(srcArgs.at(i), seed, baseKey, childPath));
        }
        resolved.insert(QStringLiteral("args"), mappedArgs);
        if (node.contains(QStringLiteral("kwargs"))) {
            QJsonObject kw;
            const QJsonObject srcKw = node.value(QStringLiteral("kwargs")).toObject();
            for (const QString& key : orderedKwargKeys(node)) {
                QStringList childPath = path;
                childPath.append(draws::pathSegment::named(key));
                kw.insert(key, resolveRandomNode(srcKw.value(key), seed, baseKey, childPath));
            }
            resolved.insert(QStringLiteral("kwargs"), kw);
        }
        return resolved;
    }
    const auto autoIt = automationDrawArguments().constFind(t);
    if (autoIt != automationDrawArguments().constEnd()) {
        QJsonObject resolved = node;
        for (const auto& entry : autoIt.value()) {
            if (node.contains(entry.first)) {
                QStringList childPath = path;
                childPath.append(draws::pathSegment::named(entry.second));
                resolved.insert(entry.first, resolveRandomNode(node.value(entry.first), seed, baseKey, childPath));
            }
        }
        return resolved;
    }
    return nodeVal;
}

QJsonValue Validator::resolveRandomAt(const QJsonValue& node, const QString& key,
                                      std::optional<uint32_t> seed, bool absolute,
                                      const QString& nonFiniteCode) {
    draws_ = true;
    const uint32_t effectiveSeed = seed.value_or(scopeSeed_.value_or(programSeed_));
    const QString fullKey = absolute ? key : draws::joinKey(keyScope_ + QStringList{key});
    try {
        return resolveRandomNode(node, effectiveSeed, fullKey, {});
    } catch (const RandomCallError& err) {
        const QString code = (!nonFiniteCode.isEmpty() && err.nonFinite) ? nonFiniteCode : err.code;
        pushDiag(code, err.node.isObject() ? err.node : node, QString::fromUtf8(err.what()));
        return QJsonValue(QJsonValue::Undefined);
    }
}

void Validator::bindVar(const QJsonObject& v) {
    lastBindLetKey_.clear();
    const QString name = v.value(QStringLiteral("name")).toString();
    const QJsonValue written = v.value(QStringLiteral("expr"));
    recordLetCallPositions(written);
    const QSet<QString> outerRandomLets = randomLets_;
    bool isRandomLet = false;
    // Reference declareVar: substitute(clone(v.expr), [v.name]) — the clone
    // drops the parser's private keys before the symbol tree is stored.
    QJsonValue expr = substitute(cloneCompilerNode(written), {name});
    if ((nodeType(expr) == NodeKind::Call || nodeType(expr) == NodeKind::Chain) && !isVectorCall(expr)) {
        if (callsHaveRandom(expr)) {
            pushDiag(QStringLiteral("S013"), v,
                     QStringLiteral("Random calls in an effect held by a let are not supported yet: '%1'").arg(name));
        }
        const QString letKey = draws::joinKey(keyScope_ + QStringList{letKeyOf(name, QStringLiteral("effect"))});
        lastBindLetKey_ = letKey;
        markLetElements(expr, letKey, partInstance_);
    } else if (containsRandom(expr)) {
        const QJsonValue resolved = resolveRandomAt(expr, letKeyOf(name, QStringLiteral("value")));
        if (resolved.isUndefined()) return;
        expr = resolved;
        isRandomLet = true;
    } else if (nodeType(written) == NodeKind::Ident
               && outerRandomLets.contains(written.toObject().value(QStringLiteral("name")).toString())) {
        isRandomLet = true;
    }
    markLetIds(expr);
    if (isStarterChain(expr)) {
        const QJsonValue head = firstChainCall(expr);
        if (!head.isUndefined()) pushDiag(QStringLiteral("S006"), head);
    }
    const QString exprType = nodeType(expr);
    if (expr.isUndefined() || expr.isNull()
        || (exprType == NodeKind::Ident
            && (expr.toObject().value(QStringLiteral("name")).toString() == QStringLiteral("null")
                || expr.toObject().value(QStringLiteral("name")).toString() == QStringLiteral("undefined")))) {
        pushDiag(QStringLiteral("S004"), v);
        return;
    }
    if (exprType == NodeKind::Ident) {
        const QString identName = expr.toObject().value(QStringLiteral("name")).toString();
        if (!symbols_.contains(identName) && !stateValues().contains(identName) && reg_.getOp(identName) == nullptr
            && !canResolveOpName(identName)) {
            pushDiag(QStringLiteral("S003"), expr);
            return;
        }
    }
    if (exprType == NodeKind::Chain && expr.toObject().value(QStringLiteral("chain")).toArray().size() == 1) {
        symbols_.insert(name, expr.toObject().value(QStringLiteral("chain")).toArray().first());
    } else if (exprType == NodeKind::Member) {
        const QJsonValue resolved = resolveEnum(normalizeMemberPath(expr.toObject().value(QStringLiteral("path"))));
        if (resolved.isDouble()) {
            symbols_.insert(name, Enums::leaf(resolved.toDouble()));
        } else if (!resolved.isUndefined()) {
            symbols_.insert(name, resolved);
        } else {
            symbols_.insert(name, expr);
        }
    } else {
        symbols_.insert(name, expr);
    }
    if (isRandomLet) randomLets_.insert(name);
    else randomLets_.remove(name);
}

QJsonValue Validator::buildNamespaceSnapshot(const QJsonValue& callNamespaceVal) {
    if (!callNamespaceVal.isObject()) return QJsonValue(QJsonValue::Undefined);
    const QJsonObject cn = callNamespaceVal.toObject();
    QJsonObject callSnap;
    callSnap.insert(QStringLiteral("name"), cn.value(QStringLiteral("name")).isString()
                                                 ? cn.value(QStringLiteral("name"))
                                                 : QJsonValue(QJsonValue::Null));
    callSnap.insert(QStringLiteral("resolved"), cn.value(QStringLiteral("resolved")).isString()
                                                     ? cn.value(QStringLiteral("resolved"))
                                                     : QJsonValue(QJsonValue::Null));
    callSnap.insert(QStringLiteral("explicit"), isTruthy(cn.value(QStringLiteral("explicit"))));
    callSnap.insert(QStringLiteral("source"), cn.value(QStringLiteral("source")).isString()
                                                   ? cn.value(QStringLiteral("source"))
                                                   : QJsonValue(QJsonValue::Null));
    if (cn.value(QStringLiteral("searchOrder")).isArray()) {
        callSnap.insert(QStringLiteral("searchOrder"), cn.value(QStringLiteral("searchOrder")));
    }
    if (isTruthy(cn.value(QStringLiteral("fromOverride")))) {
        callSnap.insert(QStringLiteral("fromOverride"), true);
    }
    QJsonObject snapshot;
    snapshot.insert(QStringLiteral("call"), callSnap);
    if (isTruthy(cn.value(QStringLiteral("resolved")))) {
        snapshot.insert(QStringLiteral("resolved"), cn.value(QStringLiteral("resolved")));
    }
    return snapshot;
}

// ---------------------------------------------------------------- surfaces

QJsonValue Validator::toSurface(const QJsonValue& argVal) {
    if (!argVal.isObject()) return QJsonValue(QJsonValue::Undefined);
    const QJsonObject arg = argVal.toObject();
    const QString t = arg.value(QStringLiteral("type")).toString();
    auto ref = [&](const char* kind) {
        QJsonObject o;
        o.insert(QStringLiteral("kind"), QString::fromLatin1(kind));
        o.insert(QStringLiteral("name"), arg.value(QStringLiteral("name")));
        return QJsonValue(o);
    };
    if (t == NodeKind::OutputRef) return ref("output");
    if (t == NodeKind::SourceRef) return ref("source");
    if (t == NodeKind::XyzRef) return ref("xyz");
    if (t == NodeKind::VelRef) return ref("vel");
    if (t == NodeKind::RgbaRef) return ref("rgba");
    if (t == NodeKind::MeshRef) return ref("mesh");
    if (t == NodeKind::Ident && arg.value(QStringLiteral("name")).toString() == QStringLiteral("none")) {
        return ref("output");
    }
    if (t == NodeKind::Ident && stateSurfaces().contains(arg.value(QStringLiteral("name")).toString())) {
        return ref("state");
    }
    return QJsonValue(QJsonValue::Undefined);
}

QJsonValue Validator::callToSurface(const QJsonValue& nodeVal) {
    if (!nodeVal.isObject()) return QJsonValue(QJsonValue::Undefined);
    const QJsonObject node = nodeVal.toObject();
    if (node.value(QStringLiteral("type")).toString() == NodeKind::Chain
        && node.value(QStringLiteral("chain")).toArray().size() == 1) {
        return callToSurface(node.value(QStringLiteral("chain")).toArray().first());
    }
    if (node.value(QStringLiteral("type")).toString() != NodeKind::Call
        || !surfacePassthroughCalls().contains(node.value(QStringLiteral("name")).toString())) {
        return QJsonValue(QJsonValue::Undefined);
    }
    QJsonValue target;
    const QJsonArray args = node.value(QStringLiteral("args")).toArray();
    if (!args.isEmpty()) {
        target = args.first();
    } else if (node.value(QStringLiteral("kwargs")).isObject()) {
        target = node.value(QStringLiteral("kwargs")).toObject().value(QStringLiteral("tex"));
    }
    if (target.isUndefined() || target.isNull()) return QJsonValue(QJsonValue::Undefined);
    return toSurface(target);
}

QString Validator::surfaceName(const QJsonValue& nVal) {
    if (!nVal.isObject()) return QString();
    const QJsonObject n = nVal.toObject();
    return n.value(QStringLiteral("name")).toString();
}

QJsonValue Validator::make3dRef(const QJsonValue& nVal, const QString& defaultKind) {
    const QString name = surfaceName(nVal);
    if (name.isEmpty()) return QJsonValue(QJsonValue::Undefined);
    QString kind = defaultKind;
    if (defaultKind == QStringLiteral("vol")) {
        kind = (nodeType(nVal) == NodeKind::VolRef) ? QStringLiteral("vol") : QStringLiteral("tex3d");
    } else {
        kind = QStringLiteral("geo");
    }
    QJsonObject o;
    o.insert(QStringLiteral("kind"), kind);
    o.insert(QStringLiteral("name"), name);
    return o;
}

// ---------------------------------------------------------------- control flow

// Reference evalExpr: substitute(clone(node)), S006 for a starter chain, and
// enum resolution of a Member (a number becomes a Number node; any other
// resolved value is returned as is).
QJsonValue Validator::evalExpr(const QJsonValue& node) {
    // Reference evalExpr substitutes a JSON CLONE (substitute(clone(node))):
    // the clone drops the parser's non-enumerable position/id, so a pending
    // Ident read in a condition is a fresh node here and its S003 is NOT
    // suppressed by the readsBeforeLet mark on the original.
    const QJsonValue expr = substitute(stripPrivateCompilerKeys(node));
    if (isStarterChain(expr)) {
        const QJsonValue head = firstChainCall(expr);
        if (!head.isUndefined()) pushDiag(QStringLiteral("S006"), head);
    }
    if (nodeType(expr) == NodeKind::Member) {
        const QJsonValue resolved = resolveEnum(normalizeMemberPath(expr.toObject().value(QStringLiteral("path"))));
        if (resolved.isDouble()) return ast::number(resolved.toDouble());
        if (!resolved.isUndefined()) return resolved;
    }
    return expr;
}

// Reference evalCondition. Returns a boolean, or {} where the reference
// returns a {fn} closure (JSON drops the function; nothing calls it).
QJsonValue Validator::evalCondition(const QJsonValue& node) {
    DepthGuard guard(evalDepth_, kMaxEvalDepth);
    const QJsonValue expr = evalExpr(node);
    if (!isTruthy(expr)) return false;
    const QString t = nodeType(expr);
    const QJsonObject o = expr.toObject();
    if (t == NodeKind::Number) {
        // evalExpr's clone is a JSON round trip, so NaN and Infinity read
        // back as null, and toBoolean(null) is false.
        const QJsonValue v = o.value(QStringLiteral("value"));
        if (v.isDouble()) return std::isfinite(v.toDouble()) && v.toDouble() != 0.0;
        return isTruthy(v);
    }
    if (t == NodeKind::Boolean) return isTruthy(o.value(QStringLiteral("value")));
    if (t == NodeKind::Func) {
        const QString src = o.value(QStringLiteral("src")).toString();
        if (funcCompiles(src)) return QJsonObject();
        pushDiag(QStringLiteral("S001"), expr, QStringLiteral("Invalid function expression: '%1'").arg(funcSnippet(src)));
        return false;
    }
    if (t == NodeKind::Ident) {
        const QString name = o.value(QStringLiteral("name")).toString();
        if (symbols_.contains(name)) return evalCondition(symbols_.value(name));
        if (stateValues().contains(name)) return QJsonObject();
        pushDiag(QStringLiteral("S003"), expr);
        return false;
    }
    if (t == NodeKind::Member) {
        const QJsonValue pathVal = o.value(QStringLiteral("path"));
        const QJsonValue cur = resolveEnum(normalizeMemberPath(pathVal));
        if (!cur.isUndefined()) return isTruthy(cur);
        QStringList segs;
        for (const QJsonValue& s : pathVal.toArray()) segs.append(s.toString());
        const QString pathText = segs.join(QLatin1Char('.'));
        pushDiag(QStringLiteral("S001"), expr,
                 QStringLiteral("Unknown enum path: '%1'").arg(pathText.isEmpty() ? QStringLiteral("unknown") : pathText));
        return false;
    }
    return false;
}

QJsonArray Validator::compileBlock(const QJsonValue& body) {
    QJsonArray result;
    // Reference 4d05e186 (GAP-010): a `let` inside a block applies to the
    // rest of that block only, so a block cannot change how statements
    // outside it compile. Shadowed symbols are restored afterwards.
    QMap<QString, QJsonValue> shadowed;
    QMap<QString, bool> shadowedRandomLets;
    for (const QJsonValue& sVal : body.toArray()) {
        const QJsonObject s = sVal.toObject();
        if (s.value(QStringLiteral("type")).toString() == NodeKind::VarAssign) {
            const QString name = s.value(QStringLiteral("name")).toString();
            if (!shadowed.contains(name)) {
                shadowed.insert(name, symbols_.contains(name) ? symbols_.value(name)
                                                              : QJsonValue(QJsonValue::Undefined));
                shadowedRandomLets.insert(name, randomLets_.contains(name));
            }
            bindVar(s);
            // Kept as the parser node, like the top-level `vars` entries.
            result.append(sVal);
            continue;
        }
        const QJsonValue compiled = compileStmt(s);
        if (!compiled.isUndefined()) result.append(compiled);
    }
    for (auto it = shadowed.constBegin(); it != shadowed.constEnd(); ++it) {
        if (it.value().isUndefined()) symbols_.remove(it.key());
        else symbols_.insert(it.key(), it.value());
        if (shadowedRandomLets.value(it.key(), false)) randomLets_.insert(it.key());
        else randomLets_.remove(it.key());
    }
    return result;
}

// ---------------------------------------------------------------- statement compilation

// Reference compileStmt. Nothing downstream executes Branch, Break,
// Continue or Return plans: the reference expander iterates `plan.chain`
// and fails on them, and nm::expand does the same.
QJsonValue Validator::compileStmt(const QJsonObject& stmt) {
    DepthGuard guard(callDepth_, kMaxCallDepth);
    const QString t = stmt.value(QStringLiteral("type")).toString();
    if (t == NodeKind::IfStmt) {
        const QString ifKey = QStringLiteral("if_%1").arg(++ifCount_);
        const auto resolveCondition = [&](const QJsonValue& condition, int k) -> QJsonValue {
            if (!containsRandom(condition)) return condition;
            const QJsonValue resolved = resolveRandomAt(
                substitute(cloneCompilerNode(condition)),
                draws::joinKey({ifKey, QStringLiteral("cond%1").arg(k)}));
            if (resolved.isUndefined()) {
                return QJsonObject{{QStringLiteral("type"), NodeKind::Boolean}, {QStringLiteral("value"), false}};
            }
            return resolved;
        };
        const QString key = ifKey + QStringLiteral("/b");
        int index = 0;
        const auto inBranch = [&](const QJsonValue& block) {
            QScopedValueRollback<QStringList> restore(keyScope_);
            keyScope_.append(key + QString::number(index++));
            return compileBlock(block);
        };
        reportReadsBeforeLet(stmt.value(QStringLiteral("condition")));
        const QJsonValue cond = evalCondition(resolveCondition(stmt.value(QStringLiteral("condition")), 0));
        const QJsonArray thenBranch = inBranch(stmt.value(QStringLiteral("then")));
        QJsonArray elif;
        int branch = 0;
        for (const QJsonValue& e : stmt.value(QStringLiteral("elif")).toArray()) {
            ++branch;
            const QJsonObject eo = e.toObject();
            reportReadsBeforeLet(eo.value(QStringLiteral("condition")));
            QJsonObject entry;
            entry.insert(QStringLiteral("cond"), evalCondition(resolveCondition(eo.value(QStringLiteral("condition")), branch)));
            entry.insert(QStringLiteral("then"), inBranch(eo.value(QStringLiteral("then"))));
            elif.append(entry);
        }
        const QJsonArray elseBranch = inBranch(stmt.value(QStringLiteral("else")));
        QJsonObject branchObj;
        branchObj.insert(QStringLiteral("type"), QStringLiteral("Branch"));
        branchObj.insert(QStringLiteral("cond"), cond);
        branchObj.insert(QStringLiteral("then"), thenBranch);
        branchObj.insert(QStringLiteral("elif"), elif);
        branchObj.insert(QStringLiteral("else"), elseBranch);
        return branchObj;
    }
    if (t == NodeKind::Break || t == NodeKind::Continue) {
        QJsonObject node;
        node.insert(QStringLiteral("type"), t);
        return node;
    }
    if (t == NodeKind::Return) {
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Return);
        if (isTruthy(stmt.value(QStringLiteral("value")))) {
            reportReadsBeforeLet(stmt.value(QStringLiteral("value")));
            node.insert(QStringLiteral("value"), evalExpr(stmt.value(QStringLiteral("value"))));
        }
        return node;
    }
    // A statement that is a single use() with no write() expands the part at
    // its place in the program; the part's statements become the branches of
    // a Branch plan (reference compileStmt's Use branch).
    const QJsonArray useChain = stmt.value(QStringLiteral("chain")).toArray();
    if (useChain.size() == 1 && nodeType(useChain.first()) == NodeKind::Use
        && (stmt.value(QStringLiteral("write")).isNull() || stmt.value(QStringLiteral("write")).isUndefined())
        && (stmt.value(QStringLiteral("write3d")).isNull() || stmt.value(QStringLiteral("write3d")).isUndefined())) {
        const QJsonObject use = useChain.first().toObject();
        const QString useKey = QStringLiteral("use@") + useKeyName(use);
        const QJsonObject decl = resolvePartTarget(use, useKey);
        QJsonArray body;
        if (!decl.isEmpty()) {
            enterPart(decl, use, useKey);
            for (const QJsonValue& itemVal : decl.value(QStringLiteral("body")).toArray()) {
                const QJsonObject item = itemVal.toObject();
                const QString itemType = item.value(QStringLiteral("type")).toString();
                if (itemType == NodeKind::VarAssign) {
                    declarePartLet(item);
                } else if (itemType == NodeKind::IfStmt
                           || !item.value(QStringLiteral("write")).isNull()
                           || !item.value(QStringLiteral("write3d")).isNull()) {
                    const QJsonValue compiled = compileStmt(item);
                    if (!compiled.isUndefined()) body.append(compiled);
                } else {
                    pushDiag(QStringLiteral("S005"), use,
                             QStringLiteral("part '%1' continues a chain; use it in a chain")
                                 .arg(decl.value(QStringLiteral("name")).toString()));
                }
            }
            leavePart();
        }
        QJsonObject branch;
        branch.insert(QStringLiteral("type"), QStringLiteral("Branch"));
        QJsonObject condNode;
        condNode.insert(QStringLiteral("type"), NodeKind::Boolean);
        condNode.insert(QStringLiteral("value"), true);
        branch.insert(QStringLiteral("cond"), evalCondition(condNode));
        branch.insert(QStringLiteral("then"), body);
        branch.insert(QStringLiteral("elif"), QJsonArray());
        branch.insert(QStringLiteral("else"), QJsonArray());
        return branch;
    }
    // Any other statement goes to compileChainStatement. Only a block can
    // hold a statement with no chain (`let` inside if/elif/else); the
    // reference then reads `stmt.chain[0]` and raises this TypeError.
    if (!stmt.value(QStringLiteral("chain")).isArray()) {
        throw std::runtime_error("Cannot read properties of undefined (reading '0')");
    }
    // compileChainStatement returns an EMPTY object as its "null plan"
    // sentinel (the missing-write() error path -- JS `return null`); a
    // real plan always has at least a "chain" key, so emptiness alone
    // distinguishes the two cases.
    const QJsonObject compiled = compileChainStatement(stmt);
    return compiled.isEmpty() ? QJsonValue(QJsonValue::Undefined) : QJsonValue(compiled);
}

QJsonObject Validator::compileChainStatement(const QJsonObject& stmt) {
    QJsonArray chain;
    const QJsonArray stmtChain = stmt.value(QStringLiteral("chain")).toArray();
    reportReadsBeforeLet(stmt.value(QStringLiteral("chain")));

    QJsonObject chainNode;
    chainNode.insert(QStringLiteral("type"), NodeKind::Chain);
    chainNode.insert(QStringLiteral("chain"), stmtChain);
    const bool hasWrite = !stmt.value(QStringLiteral("write")).isNull() || !stmt.value(QStringLiteral("write3d")).isNull();

    if (!hasWrite && isStarterChain(chainNode)) {
        pushDiag(QStringLiteral("S006"), stmtChain.isEmpty() ? QJsonValue(QJsonValue::Undefined) : stmtChain.first());
    }
    if (!hasWrite) {
        pushDiag(QStringLiteral("S001"), stmtChain.isEmpty() ? QJsonValue(QJsonValue::Undefined) : stmtChain.first(),
                  QStringLiteral("Chain must have explicit write() or write3d() target"));
        return QJsonObject(); // null plan (JS `return null`)
    }

    const QJsonValue writeVal = stmt.value(QStringLiteral("write"));
    const QString writeName = writeVal.isObject() ? writeVal.toObject().value(QStringLiteral("name")).toString() : QString();

    QJsonValue write3dTarget = QJsonValue(QJsonValue::Null);
    if (!stmt.value(QStringLiteral("write3d")).isNull()) {
        const QJsonObject w3 = stmt.value(QStringLiteral("write3d")).toObject();
        QJsonObject tex3d;
        tex3d.insert(QStringLiteral("kind"), QStringLiteral("vol"));
        tex3d.insert(QStringLiteral("name"), surfaceName(w3.value(QStringLiteral("tex3d"))));
        QJsonObject geo;
        geo.insert(QStringLiteral("kind"), QStringLiteral("geo"));
        geo.insert(QStringLiteral("name"), surfaceName(w3.value(QStringLiteral("geo"))));
        QJsonObject w3out;
        w3out.insert(QStringLiteral("tex3d"), tex3d);
        w3out.insert(QStringLiteral("geo"), geo);
        write3dTarget = w3out;
    }

    const int finalIndex = processChain(chain, stmtChain, -1, false, writeName);

    QJsonValue writeSurf = QJsonValue(QJsonValue::Null);
    if (writeVal.isObject()) {
        QJsonObject ws;
        ws.insert(QStringLiteral("kind"), QStringLiteral("output"));
        ws.insert(QStringLiteral("name"), writeVal.toObject().value(QStringLiteral("name")));
        writeSurf = ws;
    }

    QJsonObject plan;
    plan.insert(QStringLiteral("chain"), chain);
    plan.insert(QStringLiteral("write"), writeSurf);
    plan.insert(QStringLiteral("write3d"), write3dTarget);
    plan.insert(QStringLiteral("final"), finalIndex < 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(finalIndex));
    plan.insert(QStringLiteral("states"), QJsonArray()); // no validatorHooks are ever registered (dead feature)
    if (stmt.contains(QStringLiteral("leadingComments"))) {
        plan.insert(QStringLiteral("leadingComments"), stmt.value(QStringLiteral("leadingComments")));
    }
    return plan;
}

// ---------------------------------------------------------------- chain flattening (reference/02 SS5)

int Validator::processChain(QJsonArray& chain, const QJsonArray& calls, int input, bool allowStarterless,
                             const QString& writeName) {
    DepthGuard guard(callDepth_, kMaxCallDepth);
    int current = input;
    for (const QJsonValue& originalVal : calls) {
        const QJsonObject original = originalVal.toObject();
        const QString ot = original.value(QStringLiteral("type")).toString();

        // use(part): expand the part's body where the use stands. The use
        // itself produces no step (reference processChain's Use branch).
        if (ot == NodeKind::Use) {
            const QString useKey = QStringLiteral("use@") + useKeyName(original);
            const QJsonObject decl = resolvePartTarget(original, useKey);
            if (decl.isEmpty()) continue;
            enterPart(decl, original, useKey);
            for (const QJsonValue& itemVal : decl.value(QStringLiteral("body")).toArray()) {
                const QJsonObject item = itemVal.toObject();
                const QString itemType = item.value(QStringLiteral("type")).toString();
                if (itemType == NodeKind::VarAssign) {
                    declarePartLet(item);
                } else if (itemType == NodeKind::ChainTail
                           || (item.value(QStringLiteral("chain")).isArray()
                               && item.value(QStringLiteral("write")).isNull()
                               && item.value(QStringLiteral("write3d")).isNull())) {
                    current = processChain(chain, item.value(QStringLiteral("chain")).toArray(), current,
                                           allowStarterless, writeName);
                } else {
                    pushDiag(QStringLiteral("S005"), original,
                             QStringLiteral("part '%1' holds whole chains; use it as a statement, not in a chain")
                                 .arg(decl.value(QStringLiteral("name")).toString()));
                }
            }
            leavePart();
            continue;
        }

        // read() builtin -- a STARTER node; illegal to chain inline.
        if (ot == NodeKind::Read) {
            if (current != -1) {
                pushDiag(QStringLiteral("S001"), originalVal,
                          QStringLiteral("read() is a starter node and cannot be chained inline. Use standalone "
                                         "read() to start a new chain."));
                continue;
            }
            if (containsRandom(original.value(QStringLiteral("surface")))) {
                pushDiag(QStringLiteral("S013"), originalVal, QStringLiteral("A random call cannot choose a surface"));
                continue;
            }
            const QJsonValue surface = toSurface(original.value(QStringLiteral("surface")));
            if (surface.isUndefined()) {
                pushDiag(QStringLiteral("S001"), originalVal, QStringLiteral("read() requires a valid surface reference"));
                continue;
            }
            const int idx = tempIndex_++;
            QJsonObject stepArgs;
            stepArgs.insert(QStringLiteral("tex"), surface);
            if (original.value(QStringLiteral("_skip")).toBool(false)) stepArgs.insert(QStringLiteral("_skip"), true);
            QJsonObject step;
            step.insert(QStringLiteral("op"), QStringLiteral("_read"));
            if (recordElementId(original.value(QStringLiteral("_id")), originalVal, stepArgs)) {
                step.insert(QStringLiteral("idDuplicate"), true);
            }
            step.insert(QStringLiteral("args"), stepArgs);
            applyIdScope(step);
            step.insert(QStringLiteral("from"), QJsonValue(QJsonValue::Null));
            step.insert(QStringLiteral("temp"), idx);
            step.insert(QStringLiteral("builtin"), true);
            if (original.contains(QStringLiteral("leadingComments"))) {
                step.insert(QStringLiteral("leadingComments"), original.value(QStringLiteral("leadingComments")));
            }
            chain.append(step);
            current = idx;
            continue;
        }

        // read3d() two-arg starter form (single-arg read3d() is handled
        // inside volume/geometry param resolution, not here).
        if (ot == NodeKind::Read3D && !original.value(QStringLiteral("geo")).isNull()) {
            if (current != -1) {
                pushDiag(QStringLiteral("S001"), originalVal,
                          QStringLiteral("read3d() is a starter node and cannot be chained inline. Use standalone "
                                         "read3d() to start a new chain."));
                continue;
            }
            const QJsonValue tex3d = make3dRef(original.value(QStringLiteral("tex3d")), QStringLiteral("vol"));
            const QJsonValue geo = make3dRef(original.value(QStringLiteral("geo")), QStringLiteral("geo"));
            if (tex3d.isUndefined() || geo.isUndefined()) {
                pushDiag(QStringLiteral("S001"), originalVal, QStringLiteral("read3d() as starter requires tex3d and geo references"));
                continue;
            }
            const int idx = tempIndex_++;
            QJsonObject stepArgs;
            stepArgs.insert(QStringLiteral("tex3d"), tex3d);
            stepArgs.insert(QStringLiteral("geo"), geo);
            if (original.value(QStringLiteral("_skip")).toBool(false)) stepArgs.insert(QStringLiteral("_skip"), true);
            QJsonObject step;
            step.insert(QStringLiteral("op"), QStringLiteral("_read3d"));
            if (recordElementId(original.value(QStringLiteral("_id")), originalVal, stepArgs)) {
                step.insert(QStringLiteral("idDuplicate"), true);
            }
            step.insert(QStringLiteral("args"), stepArgs);
            applyIdScope(step);
            step.insert(QStringLiteral("from"), QJsonValue(QJsonValue::Null));
            step.insert(QStringLiteral("temp"), idx);
            step.insert(QStringLiteral("builtin"), true);
            if (original.contains(QStringLiteral("leadingComments"))) {
                step.insert(QStringLiteral("leadingComments"), original.value(QStringLiteral("leadingComments")));
            }
            chain.append(step);
            current = idx;
            continue;
        }

        // write() builtin -- chainable, requires an input.
        if (ot == NodeKind::Write) {
            const QJsonValue surface = toSurface(original.value(QStringLiteral("surface")));
            if (surface.isUndefined()) {
                pushDiag(QStringLiteral("S001"), originalVal, QStringLiteral("write() requires a valid surface reference"));
                continue;
            }
            if (current == -1) {
                pushDiag(QStringLiteral("S005"), originalVal, QStringLiteral("write() requires an input - cannot be first in chain"));
                continue;
            }
            const int idx = tempIndex_++;
            QJsonObject stepArgs;
            stepArgs.insert(QStringLiteral("tex"), surface);
            QJsonObject step;
            step.insert(QStringLiteral("op"), QStringLiteral("_write"));
            if (recordElementId(original.value(QStringLiteral("_id")), originalVal, stepArgs)) {
                step.insert(QStringLiteral("idDuplicate"), true);
            }
            step.insert(QStringLiteral("args"), stepArgs);
            applyIdScope(step);
            step.insert(QStringLiteral("from"), current);
            step.insert(QStringLiteral("temp"), idx);
            step.insert(QStringLiteral("builtin"), true);
            if (original.contains(QStringLiteral("leadingComments"))) {
                step.insert(QStringLiteral("leadingComments"), original.value(QStringLiteral("leadingComments")));
            }
            chain.append(step);
            current = idx;
            continue;
        }

        // write3d() chain node.
        if (ot == NodeKind::Write3D) {
            const QJsonValue tex3d = make3dRef(original.value(QStringLiteral("tex3d")), QStringLiteral("vol"));
            const QJsonValue geo = make3dRef(original.value(QStringLiteral("geo")), QStringLiteral("geo"));
            if (tex3d.isUndefined() || geo.isUndefined()) {
                pushDiag(QStringLiteral("S001"), originalVal, QStringLiteral("write3d() requires tex3d and geo references"));
                continue;
            }
            if (current == -1) {
                pushDiag(QStringLiteral("S005"), originalVal, QStringLiteral("write3d() requires an input - cannot be first in chain"));
                continue;
            }
            const int idx = tempIndex_++;
            QJsonObject stepArgs;
            stepArgs.insert(QStringLiteral("tex3d"), tex3d);
            stepArgs.insert(QStringLiteral("geo"), geo);
            QJsonObject step;
            step.insert(QStringLiteral("op"), QStringLiteral("_write3d"));
            if (recordElementId(original.value(QStringLiteral("_id")), originalVal, stepArgs)) {
                step.insert(QStringLiteral("idDuplicate"), true);
            }
            step.insert(QStringLiteral("args"), stepArgs);
            applyIdScope(step);
            step.insert(QStringLiteral("from"), current);
            step.insert(QStringLiteral("temp"), idx);
            step.insert(QStringLiteral("builtin"), true);
            if (original.contains(QStringLiteral("leadingComments"))) {
                step.insert(QStringLiteral("leadingComments"), original.value(QStringLiteral("leadingComments")));
            }
            chain.append(step);
            current = idx;
            continue;
        }

        // subchain() -- first-class grouping bracket. NOTE: no
        // "iterations" field anywhere (see file header).
        if (ot == NodeKind::Subchain) {
            // Surface parser-attached subchain-argument reports
            // once per subchain node, in source order.
            const QJsonValue argDiagsVal = original.value(QStringLiteral("subchainArgumentDiagnostics"));
            if (argDiagsVal.isArray()) {
                const QJsonArray argDiags = argDiagsVal.toArray();
                for (const QJsonValue& dv : argDiags) {
                    if (!dv.isObject()) continue;
                    const QJsonObject rep = dv.toObject();
                    QJsonObject diag;
                    diag.insert(QStringLiteral("code"), rep.value(QStringLiteral("code")));
                    diag.insert(QStringLiteral("message"), rep.value(QStringLiteral("message")));
                    diag.insert(QStringLiteral("severity"), rep.value(QStringLiteral("severity")));
                    diag.insert(QStringLiteral("nodeId"), original.value(QStringLiteral("id")));
                    if (rep.contains(QStringLiteral("location"))) {
                        diag.insert(QStringLiteral("location"), rep.value(QStringLiteral("location")));
                    }
                    diagnostics_.append(diag);
                }
            }

            if (current == -1) {
                pushDiag(QStringLiteral("S005"), originalVal, QStringLiteral("subchain() requires an input - cannot be first in chain"));
                continue;
            }
            const int beginIdx = tempIndex_++;
            QJsonObject beginArgs;
            beginArgs.insert(QStringLiteral("name"), original.value(QStringLiteral("name")));
            beginArgs.insert(QStringLiteral("id"), original.value(QStringLiteral("id")));
            QJsonObject beginStep;
            beginStep.insert(QStringLiteral("op"), QStringLiteral("_subchain_begin"));
            beginStep.insert(QStringLiteral("args"), beginArgs);
            beginStep.insert(QStringLiteral("from"), current);
            beginStep.insert(QStringLiteral("temp"), beginIdx);
            beginStep.insert(QStringLiteral("builtin"), true);
            if (original.contains(QStringLiteral("leadingComments"))) {
                beginStep.insert(QStringLiteral("leadingComments"), original.value(QStringLiteral("leadingComments")));
            }
            chain.append(beginStep);
            current = beginIdx;

            current = processChain(chain, original.value(QStringLiteral("body")).toArray(), current, false, writeName);

            const int endIdx = tempIndex_++;
            QJsonObject endArgs;
            endArgs.insert(QStringLiteral("name"), original.value(QStringLiteral("name")));
            endArgs.insert(QStringLiteral("id"), original.value(QStringLiteral("id")));
            QJsonObject endStep;
            endStep.insert(QStringLiteral("op"), QStringLiteral("_subchain_end"));
            endStep.insert(QStringLiteral("args"), endArgs);
            endStep.insert(QStringLiteral("from"), current == -1 ? QJsonValue(QJsonValue::Null) : QJsonValue(current));
            endStep.insert(QStringLiteral("temp"), endIdx);
            endStep.insert(QStringLiteral("builtin"), true);
            chain.append(endStep);
            current = endIdx;
            continue;
        }

        // regular effect call (reference/02 SS5.2)
        QJsonObject call = resolveCall(original).toObject();
        const QString activeLetId = call.value(QStringLiteral("_letActiveId")).toString();
        const int storedPosCount = call.value(QStringLiteral("_letStoredPosCount")).toInt(0);
        QSet<QString> callSiteKwargs;
        if (call.value(QStringLiteral("_letCallSiteKwargs")).isArray()) {
            for (const QJsonValue& k : call.value(QStringLiteral("_letCallSiteKwargs")).toArray()) {
                callSiteKwargs.insert(k.toString());
            }
        }
        const QJsonValue callNs = call.value(QStringLiteral("namespace"));
        QStringList searchOrder = programSearchOrder_;
        if (callNs.isObject() && callNs.toObject().value(QStringLiteral("searchOrder")).isArray()) {
            searchOrder.clear();
            for (const QJsonValue& v : callNs.toObject().value(QStringLiteral("searchOrder")).toArray()) searchOrder.append(v.toString());
        }
        QStringList candidateNames;
        if (callNs.isObject() && isTruthy(callNs.toObject().value(QStringLiteral("resolved")))) {
            candidateNames.append(callNs.toObject().value(QStringLiteral("resolved")).toString() + QLatin1Char('.')
                                   + call.value(QStringLiteral("name")).toString());
        }
        for (const QString& ns : searchOrder) candidateNames.append(ns + QLatin1Char('.') + call.value(QStringLiteral("name")).toString());
        QString opName;
        const OpSpec* spec = nullptr;
        for (const QString& candidate : candidateNames) {
            if (candidate.isEmpty()) continue;
            if (const OpSpec* s = reg_.getOp(candidate)) {
                opName = candidate;
                spec = s;
                break;
            }
        }
        if (!spec) {
            pushDiag(QStringLiteral("S001"), originalVal,
                      QStringLiteral("Unknown effect: '%1'").arg(call.value(QStringLiteral("name")).toString()));
            continue;
        }
        const QString aliasWarning = reg_.checkEffectAlias(opName);
        if (!aliasWarning.isEmpty()) pushDiag(QStringLiteral("S008"), originalVal, aliasWarning);

        if (opName == QStringLiteral("prev")) {
            const int idx = tempIndex_++;
            QJsonObject prevTex;
            prevTex.insert(QStringLiteral("kind"), QStringLiteral("output"));
            prevTex.insert(QStringLiteral("name"), writeName);
            QJsonObject prevArgs;
            prevArgs.insert(QStringLiteral("tex"), prevTex);
            QJsonObject step;
            step.insert(QStringLiteral("op"), opName);
            step.insert(QStringLiteral("args"), prevArgs);
            step.insert(QStringLiteral("from"), current == -1 ? QJsonValue(QJsonValue::Null) : QJsonValue(current));
            step.insert(QStringLiteral("temp"), idx);
            const QJsonValue nsSnap = buildNamespaceSnapshot(callNs);
            if (!nsSnap.isUndefined()) step.insert(QStringLiteral("namespace"), nsSnap);
            if (original.contains(QStringLiteral("leadingComments"))) {
                step.insert(QStringLiteral("leadingComments"), original.value(QStringLiteral("leadingComments")));
            }
            chain.append(step);
            current = idx;
            continue;
        }

        const bool starter = reg_.isStarterOp(opName);
        const bool starterlessRoot = (current == -1);
        const bool allowPassthroughRoot = allowStarterless && surfacePassthroughCalls().contains(opName);
        if (starterlessRoot && !starter && !allowPassthroughRoot) {
            pushDiag(QStringLiteral("S005"), originalVal);
            continue;
        }
        const bool starterHasInput = starter && current != -1;
        const int fromInput = (starterHasInput && isLegacy1x_) ? -1 : current;
        if (starterHasInput && isLegacy1x_) pushDiag(QStringLiteral("S005"), originalVal);
        QJsonArray authoredInputs;
        QJsonArray* authoredInputsPtr = (starterHasInput && !isLegacy1x_) ? &authoredInputs : nullptr;
        bool duplicateId = false;

        // Resolve deprecated parameter aliases (reference lang/validator.js:
        // resolveParamAliases rewrites kw in place and warns S007 per hit).
        const QJsonValue kwargsVal = call.value(QStringLiteral("kwargs"));
        if (kwargsVal.isObject()) {
            const QJsonObject sourceKw = kwargsVal.toObject();
            QJsonObject kw = sourceKw;
            const QJsonObject aliases = reg_.getParamAliases(opName);
            bool mutated = false;
            const QStringList aliasOrder = aliases.isEmpty() ? QStringList{} : reg_.paramAliasOrder(opName);
            for (const QString& oldName : aliasOrder) {
                const QString newName = aliases.value(oldName).toString();
                if (!kw.contains(oldName)) continue;
                kw.remove(oldName);
                if (!kw.contains(newName)) kw.insert(newName, sourceKw.value(oldName));
                if (callSiteKwargs.contains(oldName)) callSiteKwargs.insert(newName);
                mutated = true;
                pushDiag(QStringLiteral("S007"), originalVal,
                         QStringLiteral("param '%1' is deprecated, use '%2' instead. Aliases will be removed on %3.")
                             .arg(oldName, newName, QStringLiteral("2028-06-01")));
            }
            if (mutated) {
                call.remove(QStringLiteral("kwargs"));
                call.insert(QStringLiteral("kwargs"), kw);
            }
        }

        QJsonObject step;
        step.insert(QStringLiteral("op"), opName);
        const bool heldByLet = original.value(QStringLiteral("_heldByLet")).toBool()
            || call.value(QStringLiteral("_heldByLet")).toBool()
            || letCallPositions_.contains(sourcePosition(original));
        const QString letKeyVal = call.value(QStringLiteral("_letKey")).toString();
        const QString letOcc = call.value(QStringLiteral("_letOccurrence")).toString();
        const int letPartInst = call.value(QStringLiteral("_letPartInstance")).toInt(partInstance_);
        QString keyName;
        if (!heldByLet) {
            nameElement(step, original, call, false);
            keyName = step.value(QStringLiteral("keyName")).toString();
        } else if (!letKeyVal.isEmpty()) {
            keyName = letKeyName(call, call.value(QStringLiteral("kwargs")).toObject().value(QStringLiteral("_id")), original);
        } else {
            keyName = letOcc.isEmpty() ? call.value(QStringLiteral("name")).toString() : letOcc;
        }
        if (call.value(QStringLiteral("kwargs")).toObject().contains(QStringLiteral("_id"))) {
            for (const auto& u : usePath_) {
                if (!u.second) {
                    pushDiag(QStringLiteral("S001"), original,
                             QStringLiteral("an _id: inside a part needs an _id: on every use of that part"));
                    break;
                }
            }
        }
        // Effects moved by migration-entries.js revision 2 still draw under
        // their first name (drawKeyEffectName).
        QString drawOp = opName;
        if (opName == QStringLiteral("filter.kaleido") || opName == QStringLiteral("filter.cellRefract")
                || opName == QStringLiteral("filter.refract")
                || opName == QStringLiteral("mixer.composite") || opName == QStringLiteral("mixer.coalesce")) {
            drawOp = QStringLiteral("classicNoisedeck.") + opName.section(QLatin1Char('.'), 1);
        }
        const auto seed = localSeed(call, original);
        QScopedValueRollback<std::optional<uint32_t>> restoreSeed(scopeSeed_);
        QString elementKey;
        if (seed) {
            scopeSeed_ = seed;
            elementKey = drawOp;
        } else if (!letKeyVal.isEmpty()) {
            QString key = letKeyVal;
            if (letPartInst != partInstance_) {
                key = draws::joinKey({partScope_, QStringLiteral("outer"), key});
            }
            elementKey = key + QLatin1Char('/') + drawOp + QLatin1Char('@') + keyName;
        } else if (!valueKey_.isEmpty()) {
            elementKey = valueKey_ + QStringLiteral("/e:") + drawOp;
        } else {
            elementKey = draws::joinKey(keyScope_ + QStringList{drawOp + QLatin1Char('@') + keyName});
        }
        QJsonObject args;
        if (seed) args.insert(QStringLiteral("_seed"), static_cast<qint64>(*seed));
        QJsonObject inheritedSeeds;
        QJsonArray authoredSeeds;
        QJsonObject randomSources;
        const QJsonValue argSources = resolveArgs(chain, *spec, call, opName, original, args, writeName,
                                                   authoredInputsPtr, &duplicateId, elementKey, inheritedSeeds,
                                                   authoredSeeds, randomSources, activeLetId, callSiteKwargs,
                                                   storedPosCount);

        const int idx = tempIndex_++;
        step.insert(QStringLiteral("args"), args);
        applyIdScope(step);
        if (!inheritedSeeds.isEmpty()) step.insert(QStringLiteral("inheritedSeeds"), inheritedSeeds);
        if (!authoredSeeds.isEmpty()) step.insert(QStringLiteral("authoredSeeds"), authoredSeeds);
        step.insert(QStringLiteral("from"), fromInput == -1 ? QJsonValue(QJsonValue::Null) : QJsonValue(fromInput));
        step.insert(QStringLiteral("temp"), idx);
        if (starterHasInput && !isLegacy1x_) {
            step.insert(QStringLiteral("inlineStarter"), true);
            if (!authoredInputs.isEmpty()) step.insert(QStringLiteral("authoredInputs"), authoredInputs);
        }
        if (duplicateId) {
            step.insert(QStringLiteral("idDuplicate"), true);
        }
        const QJsonValue nsSnap = buildNamespaceSnapshot(callNs);
        if (!nsSnap.isUndefined()) step.insert(QStringLiteral("namespace"), nsSnap);
        if (original.contains(QStringLiteral("leadingComments"))) {
            step.insert(QStringLiteral("leadingComments"), original.value(QStringLiteral("leadingComments")));
        }
        if (original.value(QStringLiteral("kwargs")).isObject() && !original.value(QStringLiteral("kwargs")).toObject().isEmpty()) {
            // A let merges its declaration into a separate call. Only the
            // keywords written at the use site belong in the raw arguments.
            const bool fromLet = nodeType(symbols_.value(original.value(QStringLiteral("name")).toString())) == NodeKind::Call;
            step.insert(QStringLiteral("rawKwargs"), (fromLet ? original : call).value(QStringLiteral("kwargs")));
        }
        if (!argSources.isUndefined()) step.insert(QStringLiteral("argSources"), argSources);
        if (!randomSources.isEmpty()) step.insert(QStringLiteral("randomSources"), randomSources);
        chain.append(step);
        current = idx;
    }
    return current;
}

// ---------------------------------------------------------------- argument resolution (reference/02 SS6)

bool matchesRefPattern(const QString& name, const QString& prefix) {
    if (name.size() != prefix.size() + 1 || !name.startsWith(prefix)) return false;
    const QChar d = name.at(prefix.size());
    return d >= QLatin1Char('0') && d <= QLatin1Char('7');
}

QJsonValue Validator::resolveArgs(QJsonArray& chain, const OpSpec& spec, const QJsonObject& call,
                                   const QString& opName, const QJsonObject& original, QJsonObject& args,
                                   const QString& writeName, QJsonArray* authoredInputs, bool* duplicateId,
                                   const QString& elementKey, QJsonObject& inheritedSeeds, QJsonArray& authoredSeeds,
                                   QJsonObject& randomSources, const QString& activeLetId,
                                   const QSet<QString>& callSiteKwargs, int storedPosCount) {
    const bool hasKw = call.contains(QStringLiteral("kwargs"));
    QJsonObject kw = hasKw ? call.value(QStringLiteral("kwargs")).toObject() : QJsonObject();
    const QJsonArray callArgs = call.value(QStringLiteral("args")).toArray();
    QSet<QString> seen;
    QJsonObject argSources;
    bool haveArgSources = false;
    QStringList inheritable;

    int posCursor = 0;
    const bool byIndex = !hasKw || call.contains(QStringLiteral("positionalsByIndex"));
    const QJsonValue limit = call.value(QStringLiteral("positionalsByIndex")).toObject().value(QStringLiteral("colorSplatLimit"));
    const int colorSplatLimit = limit.isUndefined() ? std::numeric_limits<int>::max() : limit.toInt();
    QJsonObject splatValues;
    for (int i = 0; i < spec.args.size(); ++i) {
        const ParamDef& def = spec.args.at(i);
        if (byIndex) posCursor = i;
        const bool fromKeyword = hasKw && kw.contains(def.name);
        if (posCursor < colorSplatLimit && posCursor < callArgs.size()
            && def.type != QStringLiteral("color") && def.name == QStringLiteral("r")
            && i + 2 < spec.args.size() && spec.args.at(i + 1).name == QStringLiteral("g")
            && spec.args.at(i + 2).name == QStringLiteral("b")) {
            const QJsonValue positional = substitute(callArgs.at(posCursor));
            if (nodeType(positional) == NodeKind::Color) {
                ++posCursor;
                const QJsonArray rgb = positional.toObject().value(QStringLiteral("value")).toArray();
                splatValues = {{def.name, rgb.at(0)}, {spec.args.at(i + 1).name, rgb.at(1)}, {spec.args.at(i + 2).name, rgb.at(2)}};
            }
        }
        if (!fromKeyword && splatValues.contains(def.name)) {
            args.insert(def.name, splatValues.value(def.name));
            continue;
        }
        QJsonValue node(QJsonValue::Undefined);
        int usedPosIndex = -1;
        if (fromKeyword) node = kw.value(def.name);
        else if (posCursor < callArgs.size()) {
            usedPosIndex = posCursor;
            node = callArgs.at(posCursor++);
        }
        const bool fromStoredLet = !activeLetId.isEmpty() && !node.isUndefined()
            && (fromKeyword ? !callSiteKwargs.contains(def.name) : (usedPosIndex >= 0 && usedPosIndex < storedPosCount));
        if (authoredInputs != nullptr && !node.isUndefined()
            && (def.type == QStringLiteral("surface") || def.type == QStringLiteral("volume")
                || def.type == QStringLiteral("geometry"))) {
            authoredInputs->append(def.name);
        }
        const QJsonValue rawNode = node;
        node = substitute(node);
        const QString argKey = def.name;
        if (fromKeyword) seen.insert(def.name);
        // Effect seeds the program did not set inherit from the scope seed,
        // and one the program did set is recorded beside them (reference
        // validator.js: `authoredSeeds` and `inheritable`). The draw is keyed
        // by the element's key name so one element's seeds never shift
        // another's.
        const bool isSeedParam = def.name == QStringLiteral("seed") || def.inheritsSeed;
        if (isSeedParam && (hasSeedDirective_ || scopeSeed_)) {
            if (node.isUndefined()) inheritable.append(def.name);
            else authoredSeeds.append(def.name);
        }
        if (nodeType(node) == NodeKind::Chain) {
            const QJsonArray entries = node.toObject().value(QStringLiteral("chain")).toArray();
            const bool onlyCalls = std::all_of(entries.constBegin(), entries.constEnd(), [](const QJsonValue& entry) { return nodeType(entry) == NodeKind::Call; });
            if (!onlyCalls) {
                pushDiag(QStringLiteral("S001"), entries.first(),
                    QStringLiteral("Chain for argument '%1' in %2() may contain only effect calls").arg(def.name, call.value(QStringLiteral("name")).toString()));
                args.insert(argKey, QJsonValue(QJsonValue::Null));
                continue;
            }
        }
        if (nodeType(node) == NodeKind::Func
            && sourceCallsRandom(node.toObject().value(QStringLiteral("src")).toString())) {
            pushDiag(QStringLiteral("S013"), original,
                     QStringLiteral("A random call cannot be evaluated at run time, in '%1' of %2()")
                         .arg(def.name, call.value(QStringLiteral("name")).toString()));
            node = QJsonValue(QJsonValue::Undefined);
        }
        if (!node.isUndefined() && containsRandom(node)) {
            const QJsonValue source = stripPrivateCompilerKeys(node);
            const QString key = draws::joinKey({elementKey, drawParamName(opName, def.name)});
            node = resolveRandomAt(node, key, scopeSeed_.value_or(programSeed_), true,
                                   def.type == QStringLiteral("int") ? QStringLiteral("S016") : QString());
            if (!node.isUndefined()) {
                randomSources.insert(argKey, source);
            }
        } else if (!node.isUndefined() && readsRandomLet(rawNode)
                   && (def.type == QStringLiteral("color") || def.type == QStringLiteral("boolean")
                       || def.type == QStringLiteral("vec2") || def.type == QStringLiteral("vec3")
                       || def.type == QStringLiteral("vec4")
                       || automationFields().contains(nodeType(node)))) {
            randomSources.insert(argKey, stripPrivateCompilerKeys(rawNode));
        }

        // array literal -- additive numeric input form.
        if (nodeType(node) == NodeKind::ArrayLiteral) {
            QJsonArray value;
            for (const QJsonValue& el : node.toObject().value(QStringLiteral("elements")).toArray()) {
                if (nodeType(el) == NodeKind::Number) {
                    value.append(el.toObject().value(QStringLiteral("value")));
                } else {
                    pushDiag(QStringLiteral("S002"), el,
                              QStringLiteral("Array element must be a number for '%1' in %2()")
                                  .arg(def.name, call.value(QStringLiteral("name")).toString()));
                    value.append(0);
                }
            }
            args.insert(argKey, value);
            argSources.insert(argKey, QStringLiteral("array"));
            haveArgSources = true;
            continue;
        }

        const QString ty = def.type;
        if (ty == QStringLiteral("surface")) {
            // A renamed input keeps its original draw key.
            const QString parameter = drawParamName(opName, argKey);
            QScopedValueRollback<QString> restoreKey(valueKey_, elementKey + QLatin1Char('/') + parameter);
            ActiveLetGuard activeLetGuard(activeLetCalls_,
                                          fromStoredLet ? (activeLetId + QLatin1Char('\x01') + def.name) : QString());
            resolveSurfaceArg(chain, def, node, call, args, argKey, writeName);
        } else if (isVecColorConstructor(def, node)) {
            resolveVecColorConstructorArg(def, node, call, args, argKey);
        } else if (ty == QStringLiteral("color")) {
            resolveColorArg(def, node, call, args, argKey);
        } else if (ty == QStringLiteral("vec2")) {
            resolveVecArg(def, node, call, args, argKey, 2);
        } else if (ty == QStringLiteral("vec3")) {
            resolveVecArg(def, node, call, args, argKey, 3);
        } else if (ty == QStringLiteral("vec4")) {
            resolveVecArg(def, node, call, args, argKey, 4);
        } else if (ty == QStringLiteral("boolean")) {
            resolveBooleanArg(def, node, call, args, argKey);
        } else if (ty == QStringLiteral("member")) {
            resolveMemberArg(def, node, call, args, argKey);
        } else if (ty == QStringLiteral("volume")) {
            resolveVolumeOrGeometryArg(def, node, args, argKey, QStringLiteral("vol"));
        } else if (ty == QStringLiteral("geometry")) {
            resolveVolumeOrGeometryArg(def, node, args, argKey, QStringLiteral("geo"));
        } else if (ty == QStringLiteral("string")) {
            resolveStringArg(def, node, opName, original, args, argKey);
        } else {
            // numeric catch-all: int/float/palette/vec2/mat3/anything else
            // not one of the eight explicitly-dispatched types (see file
            // header).
            resolveNumericArg(def, node, call, spec, args, argKey);
        }
    }

    // Effect seeds the program did not set inherit from the scope's seed: a
    // draw over the parameter's whole-number range (reference validator.js).
    for (const QString& name : inheritable) {
        const ParamDef* found = nullptr;
        for (const ParamDef& candidate : spec.args) {
            if (candidate.name == name) {
                found = &candidate;
                break;
            }
        }
        if (found == nullptr) continue;
        const ParamDef& def = *found;
        if (!def.hasMin() || !def.hasMax() || !def.minValue.isDouble() || !def.maxValue.isDouble()) continue;
        const QString key = elementKey + QLatin1Char('/') + def.name + QStringLiteral("/inherit");
        const uint32_t draw = draws::drawU32(scopeSeed_.value_or(programSeed_), key);
        args.insert(def.name, draws::randIntFrom(draw, std::ceil(def.minAsDouble()), std::floor(def.maxAsDouble())));
        inheritedSeeds.insert(def.name, true);
        draws_ = true;  // an applied inherited seed is a draw
    }

    seen.insert(QStringLiteral("_seed"));
    if (hasKw && kw.contains(QStringLiteral("_id"))) {
        const bool dup = recordElementId(kw.value(QStringLiteral("_id")), original, args);
        if (duplicateId != nullptr && dup) *duplicateId = true;
        seen.insert(QStringLiteral("_id"));
    }
    // _skip meta-argument (reference/02 SS6.14).
    if (hasKw && kw.contains(QStringLiteral("_skip"))) {
        const QJsonValue skipNode = kw.value(QStringLiteral("_skip"));
        if (containsRandom(skipNode)) {
            pushDiag(QStringLiteral("S013"), original, QStringLiteral("A random call cannot set _skip"));
        }
        args.insert(QStringLiteral("_skip"),
                     nodeType(skipNode) == NodeKind::Boolean && skipNode.toObject().value(QStringLiteral("value")).toBool());
        seen.insert(QStringLiteral("_skip"));
    }
    // QJsonObject sorts its keys. Report invalid arguments in source order,
    // then any names introduced by alias resolution or programmatic calls.
    if (hasKw) {
        auto reportUnknown = [&](const QString& key) {
            if (!seen.contains(key) && kw.contains(key)) {
                pushDiag(QStringLiteral("S001"), kw.value(key),
                         QStringLiteral("Unknown argument '%1' for %2()").arg(key, call.value(QStringLiteral("name")).toString()));
                seen.insert(key);
            }
        };
        for (const QJsonValue& key : call.value(QStringLiteral("_kwargOrder")).toArray()) reportUnknown(key.toString());
        for (auto it = kw.constBegin(); it != kw.constEnd(); ++it) reportUnknown(it.key());
    }
    if (byIndex) posCursor = static_cast<int>(spec.args.size());
    if (posCursor < callArgs.size()) {
        pushDiag(QStringLiteral("S009"), callArgs.at(posCursor),
            QStringLiteral("Too many positional arguments for %1(): '%1' takes %2")
                .arg(call.value(QStringLiteral("name")).toString()).arg(spec.args.size()));
    }
    return haveArgSources ? QJsonValue(argSources) : QJsonValue(QJsonValue::Undefined);
}

// 6.1 surface
void Validator::resolveSurfaceArg(QJsonArray& chain, const ParamDef& def, const QJsonValue& node,
                                   const QJsonObject& call, QJsonObject& args, const QString& argKey,
                                   const QString& writeName) {
    if (nodeType(node) == NodeKind::String) {
        pushDiag(QStringLiteral("S001"), node, QStringLiteral("String literal not allowed for surface parameter '%1'").arg(def.name));
        QJsonValue dflt = QJsonValue(QJsonValue::Null);
        if (def.defaultValue.isString()) {
            QJsonObject ident;
            ident.insert(QStringLiteral("type"), NodeKind::Ident);
            ident.insert(QStringLiteral("name"), def.defaultValue);
            const QJsonValue s = toSurface(ident);
            if (!s.isUndefined()) dflt = s;
        }
        args.insert(argKey, dflt);
        return;
    }
    QJsonValue surf = QJsonValue(QJsonValue::Undefined);
    bool invalidStarterChain = false;
    const QJsonValue starter = node.isUndefined() ? QJsonValue(QJsonValue::Undefined) : getStarterInfo(node);

    if (nodeType(node) == NodeKind::Read && node.toObject().value(QStringLiteral("surface")).isObject()) {
        surf = toSurface(node.toObject().value(QStringLiteral("surface")));
    }
    const QJsonValue inlineSurface = !surf.isUndefined() ? surf : callToSurface(node);
    if (!inlineSurface.isUndefined()) {
        surf = inlineSurface;
    } else if (nodeType(node) == NodeKind::Chain) {
        const int idx = processChain(chain, node.toObject().value(QStringLiteral("chain")).toArray(), -1, true, writeName);
        if (idx != -1) {
            QJsonObject t;
            t.insert(QStringLiteral("kind"), QStringLiteral("temp"));
            t.insert(QStringLiteral("index"), idx);
            surf = t;
        }
    } else if (nodeType(node) == NodeKind::Call) {
        QJsonArray single;
        single.append(node);
        const int idx = processChain(chain, single, -1, true, writeName);
        if (idx != -1) {
            QJsonObject t;
            t.insert(QStringLiteral("kind"), QStringLiteral("temp"));
            t.insert(QStringLiteral("index"), idx);
            surf = t;
        }
    } else if (!starter.isUndefined()) {
        pushDiag(QStringLiteral("S005"), starter.toObject().value(QStringLiteral("call")));
        invalidStarterChain = true;
    } else {
        surf = toSurface(node);
    }

    if (surf.isUndefined()) {
        if (invalidStarterChain) {
            args.insert(argKey, QJsonValue(QJsonValue::Null));
            return;
        }
        const bool hasDefault = def.defaultValue.isString();
        if (!hasDefault) {
            if (node.isUndefined()) {
                pushDiag(QStringLiteral("S001"), call,
                          QStringLiteral("Missing required surface argument '%1' for %2()")
                              .arg(def.name, call.value(QStringLiteral("name")).toString()));
            } else if (nodeType(node) == NodeKind::Ident
                       && !symbols_.contains(node.toObject().value(QStringLiteral("name")).toString())) {
                pushDiag(QStringLiteral("S003"), node,
                          QStringLiteral("Undefined variable '%1' for '%2' in %3()")
                              .arg(node.toObject().value(QStringLiteral("name")).toString(), def.name,
                                   call.value(QStringLiteral("name")).toString()));
            } else {
                const QJsonObject n = node.toObject();
                QString nodeName;
                if (isTruthy(n.value(QStringLiteral("name")))) {
                    nodeName = n.value(QStringLiteral("name")).toString();
                } else if (n.value(QStringLiteral("path")).isArray()) {
                    QStringList segs;
                    for (const QJsonValue& s : n.value(QStringLiteral("path")).toArray()) segs.append(s.toString());
                    nodeName = segs.join(QLatin1Char('.'));
                } else if (isTruthy(n.value(QStringLiteral("value")))) {
                    const QJsonValue v = n.value(QStringLiteral("value"));
                    nodeName = v.isDouble() ? js::numberToString(v.toDouble()) : v.toVariant().toString();
                } else if (isTruthy(n.value(QStringLiteral("type")))) {
                    nodeName = n.value(QStringLiteral("type")).toString();
                } else {
                    nodeName = QStringLiteral("invalid");
                }
                pushDiag(QStringLiteral("S001"), node,
                          QStringLiteral("Invalid surface reference '%1' for '%2' in %3()")
                              .arg(nodeName, def.name, call.value(QStringLiteral("name")).toString()));
            }
        }
        if (hasDefault) {
            QJsonObject ident;
            ident.insert(QStringLiteral("type"), NodeKind::Ident);
            ident.insert(QStringLiteral("name"), def.defaultValue);
            const QJsonValue s = toSurface(ident);
            if (!s.isUndefined()) {
                surf = s;
            } else {
                QJsonObject pipe;
                pipe.insert(QStringLiteral("kind"), QStringLiteral("pipeline"));
                pipe.insert(QStringLiteral("name"), def.defaultValue);
                surf = pipe;
            }
        }
    }
    args.insert(argKey, surf.isUndefined() ? QJsonValue(QJsonValue::Null) : surf);
}

// 6.2a Color constructors retain their own component count regardless of
// the default color. Invalid arity falls through to the color resolver.
bool Validator::isVecColorConstructor(const ParamDef& def, const QJsonValue& node) {
    if (nodeType(node) != NodeKind::Call) return false;
    const QJsonObject callNode = node.toObject();
    const QString name = callNode.value(QStringLiteral("name")).toString();
    const QJsonArray callArgs = callNode.value(QStringLiteral("args")).toArray();
    if (def.type == QStringLiteral("vec2")) return name == QStringLiteral("vec2") && callArgs.size() == 2;
    if (def.type != QStringLiteral("color") || callNode.value(QStringLiteral("kwargs")).isObject()) return false;
    return (name == QStringLiteral("vec3") && callArgs.size() == 3)
        || (name == QStringLiteral("vec4") && callArgs.size() == 4);
}

void Validator::resolveVecColorConstructorArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call,
                                              QJsonObject& args, const QString& argKey) {
    QJsonArray value;
    bool nonFinite = false;
    const QJsonArray callArgs = node.toObject().value(QStringLiteral("args")).toArray();
    for (const QJsonValue& arg : callArgs) {
        if (nodeType(arg) == NodeKind::Number) {
            const QJsonValue component = arg.toObject().value(QStringLiteral("value"));
            if (def.type == QStringLiteral("color") && (component.isNull() || !std::isfinite(component.toDouble()))) {
                const QString got = component.isNull() ? QStringLiteral("null") : js::numberToString(component.toDouble());
                pushDiag(QStringLiteral("S002"), arg,
                         QStringLiteral("Argument out of range for '%1' in %2() (got %3, requires a finite number)")
                             .arg(def.name, call.value(QStringLiteral("name")).toString(), got));
                nonFinite = true;
            }
            value.append(component);
        } else {
            pushDiag(QStringLiteral("S002"), arg,
                      QStringLiteral("Argument out of range for '%1' in %2()")
                          .arg(def.name, call.value(QStringLiteral("name")).toString()));
            value.append(0);
        }
    }
    args.insert(argKey, nonFinite ? def.defaultValue : QJsonValue(value));
}

// 6.2 color
void Validator::resolveColorArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call,
                                 QJsonObject& args, const QString& argKey) {
    if (nodeType(node) == NodeKind::String) {
        pushDiag(QStringLiteral("S001"), node, QStringLiteral("String literal not allowed for color parameter '%1'").arg(def.name));
        args.insert(argKey, def.defaultValue);
        return;
    }
    if (nodeType(node) == NodeKind::Color) {
        // reference: node.hex || node.value -- T8's parser never emits a
        // `.hex` field on Color nodes (verified: 339/339 PARSE parity with
        // only `.value`), so this always resolves to `.value`.
        args.insert(argKey, node.toObject().value(QStringLiteral("value")));
        return;
    }
    if (nodeType(node) == NodeKind::Ident && !stateValues().contains(node.toObject().value(QStringLiteral("name")).toString())) {
        pushDiag(QStringLiteral("S003"), node);
    } else if (!node.isUndefined()) {
        pushDiag(QStringLiteral("S002"), node,
                  QStringLiteral("Argument out of range for '%1' in %2()").arg(def.name, call.value(QStringLiteral("name")).toString()));
    }
    args.insert(argKey, def.defaultValue);
}

// 6.3 / 6.4 vec3 / vec4
void Validator::resolveVecArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call, QJsonObject& args,
                               const QString& argKey, int n) {
    const QString ctor = QStringLiteral("vec%1").arg(n);
    auto defaultOrZero = [&]() -> QJsonValue {
        if (def.defaultValue.isArray()) return def.defaultValue;
        QJsonArray z;
        for (int i = 0; i < n; ++i) z.append(0.0);
        if (n == 4) z[3] = 1.0;
        return z;
    };
    if (nodeType(node) == NodeKind::String) {
        pushDiag(QStringLiteral("S001"), node, QStringLiteral("String literal not allowed for %1 parameter '%2'").arg(ctor, def.name));
        args.insert(argKey, defaultOrZero());
        return;
    }
    if (nodeType(node) == NodeKind::Call && node.toObject().value(QStringLiteral("name")).toString() == ctor
        && (n != 2 || !node.toObject().value(QStringLiteral("kwargs")).isObject())
        && node.toObject().value(QStringLiteral("args")).toArray().size() == n) {
        QJsonArray value;
        for (const QJsonValue& a : node.toObject().value(QStringLiteral("args")).toArray()) {
            if (nodeType(a) == NodeKind::Number) {
                value.append(a.toObject().value(QStringLiteral("value")));
            } else {
                pushDiag(QStringLiteral("S002"), a,
                          QStringLiteral("Argument out of range for '%1' in %2()").arg(def.name, call.value(QStringLiteral("name")).toString()));
                value.append(0);
            }
        }
        args.insert(argKey, value);
        return;
    }
    if (n != 2 && nodeType(node) == NodeKind::Color) {
        const QJsonArray cv = node.toObject().value(QStringLiteral("value")).toArray();
        QJsonArray value;
        for (int i = 0; i < n && i < cv.size(); ++i) value.append(cv.at(i));
        args.insert(argKey, value);
        return;
    }
    if (!node.isUndefined() && nodeType(node) != NodeKind::Ident) {
        pushDiag(QStringLiteral("S002"), node,
                  QStringLiteral("Argument out of range for '%1' in %2()").arg(def.name, call.value(QStringLiteral("name")).toString()));
    }
    args.insert(argKey, defaultOrZero());
}

// 6.5 boolean
void Validator::resolveBooleanArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call,
                                   QJsonObject& args, const QString& argKey) {
    auto defaultBool = [&]() { return isTruthy(def.defaultValue) ? true : false; };
    if (node.isUndefined()) {
        args.insert(argKey, defaultBool());
        return;
    }
    const QString t = nodeType(node);
    if (t == NodeKind::String) {
        pushDiag(QStringLiteral("S001"), node, QStringLiteral("String literal not allowed for boolean parameter '%1'").arg(def.name));
        args.insert(argKey, defaultBool());
        return;
    }
    if (t == NodeKind::Boolean) {
        args.insert(argKey, node.toObject().value(QStringLiteral("value")).toBool());
        return;
    }
    if (t == NodeKind::Number) {
        args.insert(argKey, node.toObject().value(QStringLiteral("value")).toDouble() != 0.0);
        return;
    }
    // `() => expr`: the reference keeps `{fn, _ast: node}` when `new
    // Function` accepts the body (JSON round-trip drops the fn closure and
    // keeps the _ast node for the unparser; nothing calls fn), else S001
    // and the default.
    if (t == NodeKind::Func) {
        const QString src = node.toObject().value(QStringLiteral("src")).toString();
        if (funcCompiles(src)) {
            QJsonObject value;
            value.insert(QStringLiteral("_ast"), node);
            args.insert(argKey, value);
        } else {
            pushDiag(QStringLiteral("S001"), node,
                     QStringLiteral("Invalid function for '%1': '%2'").arg(def.name, funcSnippet(src)));
            args.insert(argKey, defaultBool());
        }
        return;
    }
    const QString identName = node.toObject().value(QStringLiteral("name")).toString();
    // A bare state-value ident (time/frame/...): the reference stores
    // `{fn: (state) => !!state[key]}`. No runtime calls fn, and graph JSON
    // drops it, so the compiled value is the empty object (reference
    // validator.js boolean branch).
    if (t == NodeKind::Ident && stateValues().contains(identName)) {
        args.insert(argKey, QJsonObject());
        return;
    }
    if (t == NodeKind::Ident) {
        pushDiag(QStringLiteral("S003"), node);
    } else {
        pushDiag(QStringLiteral("S002"), node,
                  QStringLiteral("Argument out of range for '%1' in %2()").arg(def.name, call.value(QStringLiteral("name")).toString()));
    }
    args.insert(argKey, defaultBool());
}

// 6.6 member (dedicated enum-typed param -- e.g. filter.channel,
// filter.palette, filter3d.palette3d, synth.osc2d ONLY; see file header).
// Falls back to 0 on total failure; NEVER pushes a diagnostic for an
// unresolved value (verified against the oracle:
// `filter.channel(channel: bogus)` -> channel=0, diagnostics:[]).
bool Validator::isOwnChoice(const ParamDef& def, const QString& name) {
    // Reference 29e76468 validator.js isOwnChoice: an inline choice whose
    // value is a number, or a member of the param's own enum (enumPath or
    // enum; ParamDef.enumPath already merges `spec.enum || spec.enumPath`),
    // resolves as that choice even when the name shadows a state value.
    if (def.hasChoices() && def.choicesObject().value(name).isDouble()) return true;
    if (!def.hasEnumPath()) return false;
    const QJsonValue resolved = resolveEnum(applyEnumPrefix(QStringList{name}, normalizeMemberPath(def.enumPath)));
    return resolved.isDouble();
}

void Validator::resolveMemberArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call,
                                  QJsonObject& args, const QString& argKey) {
    if (nodeType(node) == NodeKind::String) {
        pushDiag(QStringLiteral("S001"), node, QStringLiteral("String literal not allowed for member/enum parameter '%1'").arg(def.name));
        args.insert(argKey, def.defaultValue);
        return;
    }
    const QStringList prefix = normalizeMemberPath(def.hasEnumPath() ? def.enumPath : QJsonValue(QJsonValue::Undefined));
    QStringList path;
    const QString t = nodeType(node);
    if (t == NodeKind::Member) {
        path = normalizeMemberPath(node.toObject().value(QStringLiteral("path")));
    } else if (t == NodeKind::Number || t == NodeKind::Boolean) {
        const QJsonObject n = node.toObject();
        args.insert(argKey, t == NodeKind::Boolean ? QJsonValue(n.value(QStringLiteral("value")).toBool() ? 1 : 0)
                                                     : n.value(QStringLiteral("value")));
        return;
    } else if (t == NodeKind::Ident && stateValues().contains(node.toObject().value(QStringLiteral("name")).toString())
               && !isOwnChoice(def, node.toObject().value(QStringLiteral("name")).toString())) {
        // reference member branch: `{fn: (state) => state[key]}`, which
        // serializes to the empty object (fn is never called).
        args.insert(argKey, QJsonObject());
        return;
    } else if (t == NodeKind::Ident) {
        path = {node.toObject().value(QStringLiteral("name")).toString()};
    } else if (!node.isUndefined()) {
        pushDiag(QStringLiteral("S001"), node, QStringLiteral("Invalid enum value for '%1' in %2()")
            .arg(def.name, call.value(QStringLiteral("name")).toString()));
    }
    if (path.isEmpty()) path = normalizeMemberPath(def.defaultValue);

    QJsonValue resolved = path.isEmpty() ? QJsonValue(QJsonValue::Undefined) : resolveEnum(path);
    if (!resolved.isDouble()) {
        path = applyEnumPrefix(path, prefix);
        if (!prefix.isEmpty() && !pathStartsWith(path, prefix)) {
            pushDiag(QStringLiteral("S001"), !node.isUndefined() ? node : QJsonValue(call),
                      QStringLiteral("Invalid enum value for '%1': expected path starting with '%2'").arg(def.name, prefix.join(QLatin1Char('.'))));
            path = prefix;
        }
        resolved = path.isEmpty() ? QJsonValue(QJsonValue::Undefined) : resolveEnum(path);
    }
    if (!resolved.isDouble()) {
        const QStringList fallback = normalizeMemberPath(def.defaultValue);
        const QJsonValue fallbackValue = fallback.isEmpty() ? QJsonValue(QJsonValue::Undefined) : resolveEnum(fallback);
        resolved = fallbackValue.isDouble() ? fallbackValue : QJsonValue(0.0);
    }
    args.insert(argKey, resolved);
}

// 6.7 / 6.8 volume / geometry
void Validator::resolveVolumeOrGeometryArg(const ParamDef& def, const QJsonValue& node, QJsonObject& args,
                                            const QString& argKey, const QString& kind) {
    const QString label = kind == QStringLiteral("vol") ? QStringLiteral("volume") : QStringLiteral("geometry");
    const QString refType = kind == QStringLiteral("vol") ? NodeKind::VolRef : NodeKind::GeoRef;
    // Plain concatenation (not QString::arg with a repeated placeholder
    // number) to avoid any ambiguity: "vol0-vol7" / "geo0-geo7".
    const QString rangeText = kind + QStringLiteral("0-") + kind + QStringLiteral("7");
    auto refObj = [&](const QString& name) { QJsonObject o; o.insert(QStringLiteral("kind"), kind); o.insert(QStringLiteral("name"), name); return QJsonValue(o); };
    auto defaultOrNull = [&]() { return def.defaultValue.isString() ? refObj(def.defaultValue.toString()) : QJsonValue(QJsonValue::Null); };

    if (nodeType(node) == NodeKind::String) {
        pushDiag(QStringLiteral("S001"), node, QStringLiteral("String literal not allowed for %1 parameter '%2'").arg(label, def.name));
        args.insert(argKey, defaultOrNull());
        return;
    }
    QJsonValue value = QJsonValue(QJsonValue::Null);

    if (nodeType(node) == NodeKind::Read3D && node.toObject().value(QStringLiteral("tex3d")).isObject()
        && node.toObject().value(QStringLiteral("geo")).isNull()) {
        const QString nm = surfaceName(node.toObject().value(QStringLiteral("tex3d")));
        if (matchesRefPattern(nm, kind)) {
            value = refObj(nm);
        } else {
            // NOTE: this message (unlike the Ident-branch one below) has NO
            // "or none" suffix -- verified against the exact reference text
            // (shaders/src/lang/validator.js). TD's port drops the
            // interpolated name and the whole "- expected ..." suffix here
            // entirely; that does not match the live reference -- do not
            // copy it.
            pushDiag(QStringLiteral("S001"), node,
                      QStringLiteral("Invalid %1 reference '%2' in read3d() for '%3' - expected %4").arg(label, nm, def.name, rangeText));
            value = defaultOrNull();
        }
    } else if (nodeType(node) == refType) {
        value = refObj(node.toObject().value(QStringLiteral("name")).toString());
    } else if (nodeType(node) == NodeKind::Ident) {
        const QString nm = node.toObject().value(QStringLiteral("name")).toString();
        if (nm == QStringLiteral("none")) {
            value = refObj(QStringLiteral("none"));
        } else if (matchesRefPattern(nm, kind)) {
            value = refObj(nm);
        } else {
            pushDiag(QStringLiteral("S001"), node,
                      QStringLiteral("Invalid %1 reference '%2' for '%3' - expected %4 or none").arg(label, nm, def.name, rangeText));
            value = defaultOrNull();
        }
    } else if (node.isUndefined() && def.defaultValue.isString()) {
        value = refObj(def.defaultValue.toString());
    }
    args.insert(argKey, value);
}

// 6.9 string (STRICT allowlist)
void Validator::resolveStringArg(const ParamDef& def, const QJsonValue& node, const QString& opName,
                                  const QJsonObject& original, QJsonObject& args, const QString& argKey) {
    const int dot = opName.lastIndexOf(QLatin1Char('.'));
    const QString funcName = dot >= 0 ? opName.mid(dot + 1) : opName;
    const QString allowlistKey = funcName + QLatin1Char('.') + def.name;
    if (!allowedStringParams().contains(allowlistKey)) {
        pushDiag(QStringLiteral("S001"), !node.isUndefined() ? node : QJsonValue(original),
                  QStringLiteral("String parameter '%1' on effect '%2' is NOT in the allowed string params list. "
                                 "String params are strictly controlled - use enums or choices instead.")
                      .arg(def.name, funcName));
        args.insert(argKey, def.defaultValue);
        return;
    }
    if (nodeType(node) == NodeKind::String) {
        args.insert(argKey, node.toObject().value(QStringLiteral("value")));
        return;
    }
    if (nodeType(node) == NodeKind::Ident && def.hasChoices()) {
        const QString name = node.toObject().value(QStringLiteral("name")).toString();
        const QJsonObject choices = def.choicesObject();
        if (choices.contains(name)) {
            args.insert(argKey, choices.value(name));
        } else {
            pushDiag(QStringLiteral("S001"), node, QStringLiteral("Invalid choice '%1' for string parameter '%2'").arg(name, def.name));
            args.insert(argKey, def.defaultValue);
        }
        return;
    }
    if (!node.isUndefined()) {
        pushDiag(QStringLiteral("S001"), node,
                  QStringLiteral("String parameter '%1' requires a quoted string literal, got %2").arg(def.name, nodeType(node)));
        args.insert(argKey, def.defaultValue);
        return;
    }
    args.insert(argKey, def.defaultValue);
}

// 6.10 numeric (the catch-all: int/float/palette/vec2/mat3/...)
void Validator::resolveNumericArg(const ParamDef& def, const QJsonValue& node, const QJsonObject& call,
                                   const OpSpec& spec, QJsonObject& args, const QString& argKey) {
    auto numericDefault = [&]() {
        if (def.hasDefaultFrom()) {
            QString refKey = def.defaultFromString();
            for (const ParamDef& d : spec.args) {
                if (d.name == def.defaultFromString()) {
                    refKey = d.name;
                    break;
                }
            }
            if (args.contains(refKey)) return args.value(refKey);
            return def.defaultValue;
        }
        return def.defaultValue;
    };

    if (node.isUndefined()) {
        args.insert(argKey, numericDefault());
        return;
    }
    const QString t = nodeType(node);
    if (t == NodeKind::String) {
        pushDiag(QStringLiteral("S001"), node,
                  QStringLiteral("String literal not allowed for numeric parameter '%1' - strings are only valid "
                                 "for type: \"string\" parameters")
                      .arg(def.name));
        args.insert(argKey, def.defaultValue);
        return;
    }
    if (t == NodeKind::Number || t == NodeKind::Boolean) {
        const QJsonObject n = node.toObject();
        const bool nullNumber = t == NodeKind::Number && n.value(QStringLiteral("value")).isNull();
        const double rawValue = nullNumber
            ? std::numeric_limits<double>::quiet_NaN()
            : ((t == NodeKind::Boolean) ? (n.value(QStringLiteral("value")).toBool() ? 1.0 : 0.0)
                                        : n.value(QStringLiteral("value")).toDouble());
        if (def.type == QStringLiteral("int")) {
            const nm::discrete::CoerceResult coerced = nm::discrete::coerce(rawValue, def.minValue, def.maxValue);
            if (!coerced.ok) {
                const QString gotStr = nullNumber ? QStringLiteral("null") : js::numberToString(rawValue);
                const QString detail = !std::isfinite(rawValue)
                    ? QStringLiteral("Integer parameter '%1' in %2() requires a finite number (got %3)")
                          .arg(def.name, call.value(QStringLiteral("name")).toString(), gotStr)
                    : QStringLiteral("Integer parameter '%1' in %2() must round to an exact integer within |value| < %3 (got %4)")
                          .arg(def.name, call.value(QStringLiteral("name")).toString(),
                               QString::number(static_cast<long long>(nm::discrete::kDiscreteIntLimit)), gotStr);
                pushDiag(QStringLiteral("S016"), node, detail);
                args.insert(argKey, def.defaultValue);
                return;
            }
            if (coerced.outOfRange) {
                pushDiag(QStringLiteral("S002"), node,
                         QStringLiteral("Argument out of range for '%1' in %2() (got %3, clamped to %4)")
                             .arg(def.name, call.value(QStringLiteral("name")).toString(),
                                  js::numberToString(coerced.rounded),
                                  js::numberToString(coerced.value)));
            }
            const QJsonValue resolved(coerced.value);
            if (n.contains(QStringLiteral("_varRef"))) {
                QJsonObject wrapped;
                wrapped.insert(QStringLiteral("_varRef"), n.value(QStringLiteral("_varRef")));
                wrapped.insert(QStringLiteral("value"), resolved);
                args.insert(argKey, wrapped);
            } else {
                args.insert(argKey, resolved);
            }
            return;
        }
        const double value = nullNumber ? 0.0 : rawValue;
        const double clamped = clampValue(value, def.minValue, def.maxValue);
        if (clamped != value) {
            pushDiag(QStringLiteral("S002"), node,
                      QStringLiteral("Argument out of range for '%1' in %2() (got %3, clamped to %4)")
                          .arg(def.name, call.value(QStringLiteral("name")).toString(),
                               nullNumber ? QStringLiteral("null") : js::numberToString(value),
                               js::numberToString(clamped)));
        }
        const QJsonValue resolved = nullNumber && clamped == value
            ? QJsonValue(QJsonValue::Null) : QJsonValue(clamped);
        if (n.contains(QStringLiteral("_varRef"))) {
            QJsonObject wrapped;
            wrapped.insert(QStringLiteral("_varRef"), n.value(QStringLiteral("_varRef")));
            wrapped.insert(QStringLiteral("value"), resolved);
            args.insert(argKey, wrapped);
        } else {
            args.insert(argKey, resolved);
        }
        return;
    }
    // `() => expr`: the reference stores `{fn, min: def.min, max: def.max,
    // _ast: node}` when `new Function` accepts the body (JSON round-trip
    // drops fn and an undefined bound, keeps _ast for the unparser), else
    // S001 and the default.
    if (t == NodeKind::Func) {
        const QString src = node.toObject().value(QStringLiteral("src")).toString();
        if (funcCompiles(src)) {
            QJsonObject value;
            if (def.hasMin()) value.insert(QStringLiteral("min"), def.minValue);
            if (def.hasMax()) value.insert(QStringLiteral("max"), def.maxValue);
            value.insert(QStringLiteral("_ast"), node);
            args.insert(argKey, value);
        } else {
            pushDiag(QStringLiteral("S001"), node,
                     QStringLiteral("Invalid function for '%1': '%2'").arg(def.name, funcSnippet(src)));
            args.insert(argKey, def.defaultValue);
        }
        return;
    }
    if (automationFields().contains(t)) {
        args.insert(argKey, compileAutomationDescriptor(node.toObject()));
        return;
    }
    if (t == NodeKind::Member) {
        const QJsonValue cur = resolveEnum(normalizeMemberPath(node.toObject().value(QStringLiteral("path"))));
        if (cur.isDouble()) {
            const double rawValue = cur.toDouble();
            if (def.type == QStringLiteral("int")) {
                const nm::discrete::CoerceResult coerced = nm::discrete::coerce(rawValue, def.minValue, def.maxValue);
                if (!coerced.ok) {
                    const QString gotStr = std::isnan(rawValue) ? QStringLiteral("NaN") : js::numberToString(rawValue);
                    const QString detail = !std::isfinite(rawValue)
                        ? QStringLiteral("Integer parameter '%1' in %2() requires a finite number (got %3)")
                              .arg(def.name, call.value(QStringLiteral("name")).toString(), gotStr)
                        : QStringLiteral("Integer parameter '%1' in %2() must round to an exact integer within |value| < %3 (got %4)")
                              .arg(def.name, call.value(QStringLiteral("name")).toString(),
                                   QString::number(static_cast<long long>(nm::discrete::kDiscreteIntLimit)), gotStr);
                    pushDiag(QStringLiteral("S016"), node, detail);
                    args.insert(argKey, def.defaultValue);
                    return;
                }
                if (coerced.outOfRange) {
                    pushDiag(QStringLiteral("S002"), node,
                             QStringLiteral("Argument out of range for '%1' in %2() (got %3, clamped to %4)")
                                 .arg(def.name, call.value(QStringLiteral("name")).toString(),
                                      js::numberToString(coerced.rounded),
                                      js::numberToString(coerced.value)));
                }
                args.insert(argKey, coerced.value);
            } else {
                const double v = clampValue(rawValue, def.minValue, def.maxValue);
                if (v != rawValue) {
                    pushDiag(QStringLiteral("S002"), node,
                              QStringLiteral("Argument out of range for '%1' in %2() (got %3, clamped to %4)")
                                  .arg(def.name, call.value(QStringLiteral("name")).toString(), js::numberToString(rawValue),
                                       js::numberToString(v)));
                }
                args.insert(argKey, v);
            }
        } else {
            QStringList segs;
            const QJsonValue pathVal = node.toObject().value(QStringLiteral("path"));
            QString pathText;
            if (pathVal.isArray()) {
                for (const QJsonValue& s : pathVal.toArray()) segs.append(s.toString());
                pathText = segs.join(QLatin1Char('.'));
            }
            if (pathText.isEmpty()) pathText = isTruthy(node.toObject().value(QStringLiteral("name")))
                                                    ? node.toObject().value(QStringLiteral("name")).toString()
                                                    : QStringLiteral("unknown");
            pushDiag(QStringLiteral("S001"), node, QStringLiteral("Cannot resolve enum value for '%1': '%2'").arg(def.name, pathText));
            args.insert(argKey, def.defaultValue);
        }
        return;
    }
    const QString identName = node.toObject().value(QStringLiteral("name")).toString();
    // A bare state-value ident in numeric position: the reference stores
    // `{fn, min: def.min, max: def.max, _ast: node}`; fn is never called and
    // graph JSON drops it, as it drops an undefined min or max.
    if (t == NodeKind::Ident && stateValues().contains(identName) && !isOwnChoice(def, identName)) {
        QJsonObject value;
        if (def.hasMin()) value.insert(QStringLiteral("min"), def.minValue);
        if (def.hasMax()) value.insert(QStringLiteral("max"), def.maxValue);
        value.insert(QStringLiteral("_ast"), node);
        args.insert(argKey, value);
        return;
    }
    if (t == NodeKind::Ident && def.hasEnumPath()) {
        const QStringList prefix = normalizeMemberPath(def.enumPath);
        const QStringList path = prefix.isEmpty() ? QStringList{identName} : (prefix + QStringList{identName});
        const QJsonValue resolved = resolveEnum(path);
        if (resolved.isDouble()) {
            args.insert(argKey, clampValue(resolved.toDouble(), def.minValue, def.maxValue));
        } else {
            pushDiag(QStringLiteral("S003"), node);
            args.insert(argKey, def.defaultValue);
        }
        return;
    }
    if (t == NodeKind::Ident && def.hasChoices()) {
        const QJsonValue choiceVal = def.choicesObject().value(identName);
        if (choiceVal.isDouble()) {
            args.insert(argKey, clampValue(choiceVal.toDouble(), def.minValue, def.maxValue));
        } else {
            pushDiag(QStringLiteral("S003"), node);
            args.insert(argKey, def.defaultValue);
        }
        return;
    }
    if (t == NodeKind::Ident) {
        pushDiag(QStringLiteral("S003"), node);
    } else {
        pushDiag(QStringLiteral("S002"), node,
                  QStringLiteral("Argument out of range for '%1' in %2()").arg(def.name, call.value(QStringLiteral("name")).toString()));
    }
    args.insert(argKey, numericDefault());
}

QJsonValue Validator::resolveAutomationEnum(const QJsonValue& nodeVal, const QString& enumName,
                                             const QJsonValue& fallback, const QSet<int>& validValues,
                                             const QString& descriptorName, const QString& fieldName) {
    QJsonValue resolved(QJsonValue::Undefined);
    const QJsonObject node = nodeVal.toObject();
    const QString type = nodeType(nodeVal);
    if (type == NodeKind::Number) {
        resolved = node.value(QStringLiteral("value"));
    } else if (type == NodeKind::Member) {
        resolved = resolveEnum(normalizeMemberPath(node.value(QStringLiteral("path"))));
    } else if (type == NodeKind::Ident) {
        resolved = resolveEnum({enumName, node.value(QStringLiteral("name")).toString()});
    }
    if (resolved.isObject() && nodeType(resolved) == NodeKind::Number) {
        resolved = resolved.toObject().value(QStringLiteral("value"));
    }
    if (resolved.isDouble()) {
        const double value = resolved.toDouble();
        if (std::isfinite(value) && std::floor(value) == value && validValues.contains(static_cast<int>(value))) {
            return value;
        }
    }

    if (type == NodeKind::String) {
        pushDiag(QStringLiteral("S001"), nodeVal,
                 QStringLiteral("String literal not allowed for %1() %2").arg(descriptorName, fieldName));
    } else {
        QString message = QStringLiteral("%1() %2 must resolve to a supported enum value")
                              .arg(descriptorName, fieldName);
        if (descriptorName == QStringLiteral("audio") && fieldName == QStringLiteral("band")) {
            const QString got = resolved.isUndefined() ? QStringLiteral("undefined")
                                                       : (resolved.isDouble() ? js::numberToString(resolved.toDouble())
                                                                              : resolved.toVariant().toString());
            message = QStringLiteral("audio() band must resolve to an integer from 0 to 4 (got %1)").arg(got);
        }
        pushDiag(QStringLiteral("S002"), nodeVal, message);
    }
    return fallback;
}

QJsonValue Validator::resolveAutomationString(const QJsonValue& nodeVal, const QString& descriptorName,
                                               const QString& fieldName) {
    if (nodeVal.isUndefined() || nodeVal.isNull()) return QJsonValue(QJsonValue::Undefined);
    const QString allowlistKey = descriptorName + QLatin1Char('.') + fieldName;
    if (!allowedStringParams().contains(allowlistKey)) {
        pushDiag(QStringLiteral("S001"), nodeVal,
                 QStringLiteral("String parameter '%1' is not allowlisted").arg(allowlistKey));
        return QJsonValue(QJsonValue::Undefined);
    }
    const QJsonObject node = nodeVal.toObject();
    if (nodeType(nodeVal) != NodeKind::String) {
        pushDiag(QStringLiteral("S001"), nodeVal,
                 QStringLiteral("%1() %2 requires a quoted string").arg(descriptorName, fieldName));
        return QJsonValue(QJsonValue::Undefined);
    }
    const QString raw = node.value(QStringLiteral("value")).toString();
    if (raw.isEmpty()) {
        pushDiag(QStringLiteral("S001"), nodeVal,
                 QStringLiteral("%1() %2 must not be empty").arg(descriptorName, fieldName));
        return QJsonValue(QJsonValue::Undefined);
    }
    return decodeJsonStringLiteralContent(raw);
}

QJsonValue Validator::resolveAutomationNumber(const QJsonValue& nodeVal, const QString& descriptorName,
                                               const QString& fieldName, const QJsonValue& fallback,
                                               AutomationNumberOptions options, int depth) {
    if (nodeVal.isUndefined() || nodeVal.isNull()) return fallback;
    auto reject = [&](const QString& code, const QString& message) {
        if (options.invalid) *options.invalid = true;
        pushDiag(code, nodeVal, message);
        return fallback;
    };

    const QJsonObject node = nodeVal.toObject();
    const QString type = nodeType(nodeVal);
    QJsonValue resolved(QJsonValue::Undefined);
    if (type == NodeKind::Number) {
        resolved = node.value(QStringLiteral("value"));
    } else if (options.allowBoolean && type == NodeKind::Boolean) {
        resolved = node.value(QStringLiteral("value")).toBool() ? 1.0 : 0.0;
    } else if (type == NodeKind::Member && options.allowMember) {
        resolved = resolveEnum(normalizeMemberPath(node.value(QStringLiteral("path"))));
        if (resolved.isObject() && nodeType(resolved) == NodeKind::Number) {
            resolved = resolved.toObject().value(QStringLiteral("value"));
        }
    } else if (automationFields().contains(type) && options.allowAutomation) {
        const QJsonValue compiled = compileAutomationDescriptor(node, depth + 1);
        if (compiled.isObject() && compiled.toObject().value(QStringLiteral("_invalid")).toBool(false)
            && options.invalid) {
            *options.invalid = true;
        }
        return compiled;
    } else if (type == NodeKind::String) {
        return reject(QStringLiteral("S001"),
                      QStringLiteral("String literal not allowed for %1() %2").arg(descriptorName, fieldName));
    } else if (type == NodeKind::Ident) {
        return reject(QStringLiteral("S003"),
                      QStringLiteral("Undefined automation source '%1' for %2() %3")
                          .arg(node.value(QStringLiteral("name")).toString(), descriptorName, fieldName));
    } else {
        return reject(QStringLiteral("S002"),
                      QStringLiteral("%1() %2 must be a number%3")
                          .arg(descriptorName, fieldName,
                               options.allowAutomation ? QStringLiteral(" or automation source") : QString()));
    }

    if (!resolved.isDouble() || !std::isfinite(resolved.toDouble())) {
        return reject(QStringLiteral("S002"),
                      QStringLiteral("%1() %2 must resolve to a finite number").arg(descriptorName, fieldName));
    }
    double value = resolved.toDouble();
    if (options.integer && std::floor(value) != value) {
        return reject(QStringLiteral("S002"), QStringLiteral("%1() %2 must be an integer").arg(descriptorName, fieldName));
    }
    if (options.minimum && value < *options.minimum) {
        return reject(QStringLiteral("S002"), QStringLiteral("%1() %2 must be at least %3 (got %4)")
            .arg(descriptorName, fieldName, js::numberToString(*options.minimum), js::numberToString(value)));
    }
    if (options.maximum && value > *options.maximum) {
        return reject(QStringLiteral("S002"), QStringLiteral("%1() %2 must be at most %3 (got %4)")
            .arg(descriptorName, fieldName, js::numberToString(*options.maximum), js::numberToString(value)));
    }
    if (options.clamp01) value = std::clamp(value, 0.0, 1.0);
    return value;
}

QJsonValue Validator::compileAutomationDescriptor(const QJsonObject& node, int depth) {
    if (depth > kMaxAutomationDepth) {
        pushDiag(QStringLiteral("S001"), node,
                 QStringLiteral("Automation nesting exceeds the maximum depth of %1").arg(kMaxAutomationDepth));
        return 0.0;
    }

    const QString type = node.value(QStringLiteral("type")).toString();
    if (type == NodeKind::Oscillator) {
        AutomationNumberOptions nestedUnit;
        nestedUnit.allowBoolean = true;
        nestedUnit.allowAutomation = true;
        nestedUnit.clamp01 = true;
        AutomationNumberOptions nestedNumber;
        nestedNumber.allowBoolean = true;
        nestedNumber.allowAutomation = true;

        QJsonObject value;
        value.insert(QStringLiteral("type"), NodeKind::Oscillator);
        value.insert(QStringLiteral("oscType"), resolveAutomationEnum(
            node.value(QStringLiteral("oscType")), QStringLiteral("oscKind"), 0.0,
            {0, 1, 2, 3, 4, 5, 6}, QStringLiteral("osc"), QStringLiteral("type")));
        value.insert(QStringLiteral("min"), resolveAutomationNumber(
            node.value(QStringLiteral("min")), QStringLiteral("osc"), QStringLiteral("min"), 0.0, nestedUnit, depth));
        value.insert(QStringLiteral("max"), resolveAutomationNumber(
            node.value(QStringLiteral("max")), QStringLiteral("osc"), QStringLiteral("max"), 1.0, nestedUnit, depth));
        value.insert(QStringLiteral("speed"), resolveAutomationNumber(
            node.value(QStringLiteral("speed")), QStringLiteral("osc"), QStringLiteral("speed"), 1.0, nestedNumber, depth));
        value.insert(QStringLiteral("offset"), resolveAutomationNumber(
            node.value(QStringLiteral("offset")), QStringLiteral("osc"), QStringLiteral("offset"), 0.0, nestedNumber, depth));
        value.insert(QStringLiteral("seed"), resolveAutomationNumber(
            node.value(QStringLiteral("seed")), QStringLiteral("osc"), QStringLiteral("seed"), 1.0, nestedNumber, depth));
        value.insert(QStringLiteral("_ast"), node);
        if (node.contains(QStringLiteral("_varRef"))) value.insert(QStringLiteral("_varRef"), node.value(QStringLiteral("_varRef")));
        return value;
    }

    if (type == NodeKind::Midi) {
        const auto undefined = QJsonValue(QJsonValue::Undefined);
        const auto mode = resolveAutomationEnum(node.value(QStringLiteral("mode")), QStringLiteral("midiMode"), 4.0,
            {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, QStringLiteral("midi"), QStringLiteral("mode"));
        const bool hasZone = node.contains(QStringLiteral("zone"));
        const auto zone = hasZone ? resolveAutomationEnum(node.value(QStringLiteral("zone")), QStringLiteral("midiZone"), undefined,
            {0, 1}, QStringLiteral("midi"), QStringLiteral("zone")) : undefined;
        bool invalidSelection = hasZone && (zone.isUndefined() || node.contains(QStringLiteral("channel")));
        bool invalidChannel = false;
        bool invalidCc = false;
        auto selectorOptions = [](double minimum, double maximum, bool* invalid) {
            AutomationNumberOptions options;
            options.integer = true; options.allowMember = false;
            options.minimum = minimum; options.maximum = maximum; options.invalid = invalid;
            return options;
        };
        auto members = undefined;
        if (node.contains(QStringLiteral("members"))) {
            members = resolveAutomationNumber(node.value(QStringLiteral("members")), QStringLiteral("midi"), QStringLiteral("members"), undefined,
                selectorOptions(1, 15, &invalidSelection), depth);
            if (!hasZone) invalidSelection = true;
        }
        const auto channel = hasZone ? undefined : resolveAutomationNumber(node.value(QStringLiteral("channel")), QStringLiteral("midi"), QStringLiteral("channel"), 1.0,
            selectorOptions(1, 16, &invalidChannel), depth);
        auto cc = undefined;
        if (node.contains(QStringLiteral("cc")) || mode.toInt() == 5 || mode.toInt() == 6) {
            cc = resolveAutomationNumber(node.value(QStringLiteral("cc")), QStringLiteral("midi"), QStringLiteral("cc"), 1.0,
                selectorOptions(0, mode.toInt() == 6 ? 31 : 127, &invalidCc), depth);
        }
        auto nrpn = undefined;
        if (node.contains(QStringLiteral("nrpn")) || mode.toInt() == 7) {
            if (!node.contains(QStringLiteral("nrpn"))) {
                pushDiag(QStringLiteral("S002"), node, QStringLiteral("midi() nrpn mode requires a parameter number"));
                invalidSelection = true;
            }
            nrpn = resolveAutomationNumber(node.value(QStringLiteral("nrpn")), QStringLiteral("midi"), QStringLiteral("nrpn"), undefined,
                selectorOptions(0, 16382, &invalidSelection), depth);
        }
        AutomationNumberOptions nestedUnit;
        nestedUnit.allowBoolean = true; nestedUnit.allowAutomation = true; nestedUnit.clamp01 = true;
        AutomationNumberOptions nestedSensitivity;
        nestedSensitivity.allowBoolean = true; nestedSensitivity.allowAutomation = true;
        QJsonObject value;
        value.insert(QStringLiteral("type"), NodeKind::Midi);
        value.insert(QStringLiteral("channel"), channel);
        value.insert(QStringLiteral("mode"), mode);
        value.insert(QStringLiteral("cc"), cc);
        value.insert(QStringLiteral("nrpn"), nrpn);
        if (hasZone) value.insert(QStringLiteral("zone"), zone);
        if (node.contains(QStringLiteral("members"))) value.insert(QStringLiteral("members"), members);
        if (invalidSelection || invalidChannel || invalidCc) value.insert(QStringLiteral("_invalid"), true);
        value.insert(QStringLiteral("min"), resolveAutomationNumber(
            node.value(QStringLiteral("min")), QStringLiteral("midi"), QStringLiteral("min"), 0.0, nestedUnit, depth));
        value.insert(QStringLiteral("max"), resolveAutomationNumber(
            node.value(QStringLiteral("max")), QStringLiteral("midi"), QStringLiteral("max"), 1.0, nestedUnit, depth));
        value.insert(QStringLiteral("sensitivity"), resolveAutomationNumber(
            node.value(QStringLiteral("sensitivity")), QStringLiteral("midi"), QStringLiteral("sensitivity"), 1.0,
            nestedSensitivity, depth));
        for (const QString& field : {QStringLiteral("name"), QStringLiteral("id")}) {
            const QJsonValue resolved = resolveAutomationString(node.value(field), QStringLiteral("midi"), field);
            if (!resolved.isUndefined()) value.insert(field, resolved);
        }
        value.insert(QStringLiteral("_ast"), node);
        if (node.contains(QStringLiteral("_varRef"))) value.insert(QStringLiteral("_varRef"), node.value(QStringLiteral("_varRef")));
        return value;
    }

    if (type == NodeKind::Audio) {
        const QJsonValue band = resolveAutomationEnum(
            node.value(QStringLiteral("band")), QStringLiteral("audioBand"), QJsonValue(QJsonValue::Undefined),
            {0, 1, 2, 3, 4}, QStringLiteral("audio"), QStringLiteral("band"));
        bool invalidMin = false;
        bool invalidMax = false;
        AutomationNumberOptions minOptions;
        minOptions.allowAutomation = true;
        minOptions.allowMember = false;
        minOptions.clamp01 = true;
        minOptions.invalid = &invalidMin;
        AutomationNumberOptions maxOptions = minOptions;
        maxOptions.invalid = &invalidMax;
        const QJsonValue minimum = resolveAutomationNumber(
            node.value(QStringLiteral("min")), QStringLiteral("audio"), QStringLiteral("min"), 0.0, minOptions, depth);
        const QJsonValue maximum = resolveAutomationNumber(
            node.value(QStringLiteral("max")), QStringLiteral("audio"), QStringLiteral("max"), 1.0, maxOptions, depth);

        QJsonValue channel(QJsonValue::Undefined);
        bool validChannel = true;
        if (node.contains(QStringLiteral("channel"))) {
            const QJsonValue channelNode = node.value(QStringLiteral("channel"));
            const QJsonValue raw = channelNode.toObject().value(QStringLiteral("value"));
            if (nodeType(channelNode) == NodeKind::Number && raw.isDouble()
                && std::floor(raw.toDouble()) == raw.toDouble() && raw.toDouble() >= 1.0 && raw.toDouble() <= 32.0) {
                channel = raw;
            } else {
                validChannel = false;
                if (nodeType(channelNode) == NodeKind::String) {
                    pushDiag(QStringLiteral("S001"), channelNode,
                             QStringLiteral("String literal not allowed for audio() channel"));
                } else {
                    QString got = nodeType(channelNode);
                    if (raw.isDouble()) got = js::numberToString(raw.toDouble());
                    else if (raw.isBool()) got = raw.toBool() ? QStringLiteral("true") : QStringLiteral("false");
                    else if (channelNode.toObject().value(QStringLiteral("name")).isString()) {
                        got = channelNode.toObject().value(QStringLiteral("name")).toString();
                    }
                    pushDiag(QStringLiteral("S002"), channelNode,
                             QStringLiteral("audio() channel must be a positive integer from 1 to 32 (got %1)").arg(got));
                }
            }
        }
        const QJsonValue name = resolveAutomationString(
            node.value(QStringLiteral("name")), QStringLiteral("audio"), QStringLiteral("name"));
        const QJsonValue id = resolveAutomationString(
            node.value(QStringLiteral("id")), QStringLiteral("audio"), QStringLiteral("id"));
        const bool validName = !node.contains(QStringLiteral("name")) || !name.isUndefined();
        const bool validId = !node.contains(QStringLiteral("id")) || !id.isUndefined();

        QJsonObject value;
        value.insert(QStringLiteral("type"), NodeKind::Audio);
        if (!band.isUndefined()) value.insert(QStringLiteral("band"), band);
        value.insert(QStringLiteral("min"), minimum);
        value.insert(QStringLiteral("max"), maximum);
        if (!channel.isUndefined()) value.insert(QStringLiteral("channel"), channel);
        if (!name.isUndefined()) value.insert(QStringLiteral("name"), name);
        if (!id.isUndefined()) value.insert(QStringLiteral("id"), id);
        value.insert(QStringLiteral("_invalid"), band.isUndefined() || invalidMin || invalidMax
                                                       || !validName || !validId || !validChannel);
        value.insert(QStringLiteral("_ast"), node);
        if (node.contains(QStringLiteral("_varRef"))) value.insert(QStringLiteral("_varRef"), node.value(QStringLiteral("_varRef")));
        return value;
    }

    return 0.0;
}

// ---------------------------------------------------------------- entry point

QJsonObject Validator::run(const QJsonObject& ast) {
    const QJsonValue shadersVal = ast.value(QStringLiteral("shaders"));
    if (shadersVal.isObject() && shadersVal.toObject().value(QStringLiteral("value")).isString()) {
        shadersVersion_ = shadersVal.toObject().value(QStringLiteral("value")).toString();
    } else if (shadersVal.isString()) {
        shadersVersion_ = shadersVal.toString();
    } else {
        shadersVersion_.clear();
    }
    isLegacy1x_ = shadersVersion_.startsWith(QStringLiteral("1"));
    // A program without a seed directive draws from 0 (reference validator.js:
    // `programSeed = ast.seed ? ast.seed.value : 0`).
    const QJsonValue seedDirective = ast.value(QStringLiteral("seed"));
    if (seedDirective.isObject()
        && seedDirective.toObject().value(QStringLiteral("value")).isDouble()) {
        programSeed_ = static_cast<uint32_t>(seedDirective.toObject().value(QStringLiteral("value")).toDouble());
        hasSeedDirective_ = true;
    }
    // A program with a seed directive draws (reference validator.js: `let draws =
    // hasSeedDirective`).
    draws_ = hasSeedDirective_;
    reserveElementIds(ast.value(QStringLiteral("plans")));
    reserveElementIds(ast.value(QStringLiteral("vars")));

    const QJsonValue renderVal = ast.value(QStringLiteral("render"));
    const QJsonValue render = renderVal.isObject() ? renderVal.toObject().value(QStringLiteral("name")) : QJsonValue(QJsonValue::Null);

    const QJsonValue nsMeta = ast.value(QStringLiteral("namespace"));
    if (nsMeta.isObject() && nsMeta.toObject().value(QStringLiteral("searchOrder")).isArray()) {
        for (const QJsonValue& v : nsMeta.toObject().value(QStringLiteral("searchOrder")).toArray()) {
            programSearchOrder_.append(v.toString());
        }
    }
    if (programSearchOrder_.isEmpty()) {
        // Dead in practice: nm::parse (T8) already guarantees a non-empty
        // search directive, mirroring the reference's OWN parser.js
        // enforcement (identical message text) -- this validator-level
        // check exists only for callers that hand-build an AST bypassing
        // the parser (e.g. unit tests exercising this function directly).
        throw std::runtime_error(
            "Missing required 'search' directive. Every program must start with 'search <namespace>, ...' "
            "to specify namespace search order.");
    }

    // Reference 9cc041d0: statements compile in order. Each one sees the lets
    // written before it, and the latest assignment of a name wins. Lets that
    // come after the last statement are still declared, so their own checks
    // run.
    topLevelVars_ = ast.value(QStringLiteral("vars")).toArray();
    nextVar_ = 0;
    pendingLets_.clear();
    // Parts are collected before any statement compiles, so a use knows every
    // declared part (reference collectPartDecls loop).
    collectPartDecls(ast.value(QStringLiteral("parts")));
    const QJsonArray statements = ast.value(QStringLiteral("plans")).toArray();
    QJsonArray plans;
    for (int index = 0; index < statements.size(); ++index) {
        statementIndex_ = index;
        declareVarsBefore(index);
        const QJsonValue compiled = compileStmt(statements.at(index).toObject());
        if (!compiled.isUndefined()) plans.append(compiled);
    }
    declareVarsBefore(std::numeric_limits<int>::max());
    for (const QString& key : elementIdOrder_) {
        for (const auto& duplicate : duplicateIdGroups_.value(key)) {
            pushDiag(QStringLiteral("S010"), duplicate.second,
                     QStringLiteral("Duplicate _id: \"%1\": another element, compiled before this one, keeps it").arg(duplicate.first));
        }
    }

    QJsonObject result;
    result.insert(QStringLiteral("plans"), dropCallMarks(plans));
    result.insert(QStringLiteral("diagnostics"), diagnostics_);
    result.insert(QStringLiteral("render"), render);
    result.insert(QStringLiteral("vars"), ast.value(QStringLiteral("vars")).isArray() ? ast.value(QStringLiteral("vars")) : QJsonValue(QJsonArray()));
    QJsonArray searchNamespaces;
    for (const QString& ns : programSearchOrder_) searchNamespaces.append(ns);
    result.insert(QStringLiteral("searchNamespaces"), searchNamespaces);
    if (ast.contains(QStringLiteral("gamut"))) {
        result.insert(QStringLiteral("gamut"), ast.value(QStringLiteral("gamut")).toObject().value(QStringLiteral("value")));
    }
    if (ast.contains(QStringLiteral("seed"))) {
        result.insert(QStringLiteral("seed"), ast.value(QStringLiteral("seed")).toObject().value(QStringLiteral("value")));
    }
    if (ast.contains(QStringLiteral("migration"))) {
        result.insert(QStringLiteral("migration"), ast.value(QStringLiteral("migration")).toObject().value(QStringLiteral("value")));
    }
    if (!shadersVersion_.isEmpty()) {
        result.insert(QStringLiteral("shaders"), shadersVersion_);
    }
    // The program's part declarations travel with the compiled result, as the
    // parser nodes they are (reference validator.js: `if (ast.parts)
    // result.parts = ast.parts`).
    if (ast.contains(QStringLiteral("parts"))) {
        result.insert(QStringLiteral("parts"), ast.value(QStringLiteral("parts")));
    }
    // Recorded only for a program that draws, so the compiled output of every
    // other program is unchanged (reference validator.js: `if (draws)
    // result.draws = true`).
    if (draws_) {
        result.insert(QStringLiteral("draws"), true);
    }
    if (ast.contains(QStringLiteral("trailingComments"))) {
        result.insert(QStringLiteral("trailingComments"), ast.value(QStringLiteral("trailingComments")));
    }
    // The pipeline parses with the parser's private keys kept (parser.h
    // parseKeepingPrivateKeys); this port's substitutes only mirror the
    // reference's clone boundaries, so raw nodes embedded verbatim (block
    // `let` statements, rawKwargs captures) still carry them here. Strip at
    // this single output boundary -- the reference's non-enumerables are
    // equally invisible in every serialized form of this result.
    return stripPrivateCompilerKeys(result).toObject();
}

} // namespace

QJsonObject validate(const QJsonObject& ast, EffectRegistry& registry) {
    Validator v(registry);
    return v.run(ast);
}

} // namespace nm
