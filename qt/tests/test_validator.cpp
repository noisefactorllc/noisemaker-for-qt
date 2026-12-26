// Unit tests for nm::validate (qt/noisemaker/compiler/validator.{h,cpp}).
// Plain assert-style checks, no test framework dependency (matches
// test_lexer.cpp / test_parser.cpp / test_registry.cpp convention).
//
// Every non-trivial expected value here traces back to a small .dsl probe
// run through the LIVE reference oracle (NM_REFERENCE_ROOT=... node
// tools/dump-validate.mjs qt/noisemaker/effects <probe>.dsl) before being
// hard-coded -- see task report "TDD RED/GREEN evidence" and "hazards
// encountered". Several hazards this suite specifically locks in:
//   - isStarterOp's bare-name limitation: a starter chain with NO write()
//     produces S006 only when reached through an explicit from()-resolved
//     namespace, never for a plain bare call (verified: `search synth
//     \nsolid(0.1,0.2,0.3)` alone produces ONLY S001, never S006).
//   - "member"-typed params (filter.channel et al.) silently fall back to
//     default on an unresolved value -- NO diagnostic. Every OTHER
//     enum/choices-bearing param (declared plain "int"/"float"/"palette")
//     falls through to the numeric resolver's branches, pushing S003 on failure.
//   - diagnostic `location` is `{line, column}` when loc is present (upstream e5bd2013).
//   - `nodeId` is present (possibly null) only for Subchain-triggered
//     diagnostics (the only AST node type with a literal `id` field).
//
// RED (before validator.cpp existed): this binary failed to link
// ("undefined symbols: nm::validate(...)"). GREEN: all checks below print
// PASS and the process exits 0.

#include "../noisemaker/compiler/ast.h"
#include "../noisemaker/compiler/diagnostics.h"
#include "../noisemaker/compiler/dsl_compiler.h"
#include "../noisemaker/compiler/effect_registry.h"
#include "../noisemaker/compiler/lexer.h"
#include "../noisemaker/compiler/parser.h"
#include "../noisemaker/compiler/tokens.h"
#include "../noisemaker/compiler/validator.h"

#include <QJsonArray>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <cstdio>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <stdexcept>
#include <thread>
#include <vector>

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

nm::EffectRegistry& registry() {
    static nm::EffectRegistry reg;
    static bool loaded = false;
    if (!loaded) {
        reg.loadAll(nm::EffectRegistry::defaultDataRoot());
        loaded = true;
    }
    return reg;
}

QJsonObject validateSrc(const QString& src) {
    // The production pipeline parses with the private keys kept (dsl_compiler
    // compileGraphJson, nm-render --dump-validated); validate() strips them
    // from everything it emits.
    return nm::validate(nm::parseKeepingPrivateKeys(nm::lex(src)), registry());
}

// One chain step out of plans[0].chain, by 0-based index.
QJsonObject step(const QJsonObject& out, int planIdx, int stepIdx) {
    return out.value(QStringLiteral("plans")).toArray().at(planIdx).toObject()
        .value(QStringLiteral("chain")).toArray().at(stepIdx).toObject();
}

QJsonObject args(const QJsonObject& out, int planIdx, int stepIdx) {
    return step(out, planIdx, stepIdx).value(QStringLiteral("args")).toObject();
}

QJsonArray diags(const QJsonObject& out) { return out.value(QStringLiteral("diagnostics")).toArray(); }

bool anyDiagCode(const QJsonObject& out, const QString& code) {
    for (const QJsonValue& d : diags(out)) {
        if (d.toObject().value(QStringLiteral("code")).toString() == code) return true;
    }
    return false;
}

void testScopedSeeds() {
    // Expected draws from tools/dump-validate.mjs with the pinned engine.
    const auto program = [](const QString& body, bool seeded = true) {
        return validateSrc(QStringLiteral("search synth, filter, mixer\n")
            + (seeded ? QStringLiteral("seed 7\n") : QString())
            + body + QStringLiteral("\nrender(o0)\n"));
    };
    const auto seed = [](const QJsonObject& out, int index = 0) {
        return args(out, 0, index).value(QStringLiteral("seed")).toInt(-1);
    };
    const auto branchSeed = [&](const QJsonArray& plans) {
        return seed(QJsonObject{{QStringLiteral("plans"), plans}});
    };
    const auto let = program(QStringLiteral("let n = noise()\nn().write(o0)\nn().write(o1)"));
    check(diags(let).isEmpty() && seed(let) == 74
              && args(let, 1, 0).value(QStringLiteral("seed")) == 74,
          "a let draws once under its declaration key across uses");
    const auto rebound = program(QStringLiteral("let n = noise()\nn().write(o0)\nlet n = noise()\nn().write(o1)"));
    check(seed(rebound) == 74 && args(rebound, 1, 0).value(QStringLiteral("seed")) == 18,
          "a repeated let gets the next declaration key");
    check(seed(program(QStringLiteral("let n = noise(_id: \"pin\")\nn().write(o0)"))) == 75,
          "a let honors an explicit element id");
    check(seed(program(QStringLiteral("let a = noise()\nlet b = a()\nb().write(o0)"))) == 22
              && seed(program(QStringLiteral("let a = noise()\nlet b = a(_id: \"x\")\nb().write(o0)"))) == 42,
          "a let calling an earlier let draws under its own declaration");
    const auto overrideDraws = [&](const QString& effect, int next) {
        const auto out = program(QStringLiteral(
            "part p { let c = %1()\nc().write(o0)\nnoise().write(o1) }\nuse(p, c: noise())").arg(effect));
        const auto body = out.value(QStringLiteral("plans")).toArray().at(0).toObject()
                            .value(QStringLiteral("then")).toArray();
        const QJsonObject partPlans{{QStringLiteral("plans"), body}};
        return diags(out).isEmpty() && seed(partPlans) == 68
            && args(partPlans, 1, 0).value(QStringLiteral("seed")) == next;
    };
    check(overrideDraws(QStringLiteral("cell"), 24) && overrideDraws(QStringLiteral("noise"), 25),
          "a part argument counts its calls independently of the part body");
    check(seed(program(QStringLiteral("noise().kaleido().write(o0)")), 1) == 88
              && seed(program(QStringLiteral("noise().kaleido(_seed: 3).write(o0)")), 1) == 50
              && seed(program(QStringLiteral("noise().cellRefract().write(o0)")), 1) == 81,
          "renamed effects keep the draw keys of their original namespace");
    const auto mixerSeed = [&](const QString& name, const QString& generator) {
        const auto out = validateSrc(QStringLiteral(
            "search synth, mixer\nseed 5\nnoise().%1(blendTex: %2()).write(o0)\nrender(o0)\n")
            .arg(name, generator));
        return diags(out).isEmpty() ? seed(out, 1) : -1;
    };
    check(mixerSeed(QStringLiteral("composite"), QStringLiteral("perlin")) == 72,
          "composite retains the original draw key for a nested perlin");
    check(mixerSeed(QStringLiteral("coalesce"), QStringLiteral("perlin")) == 72,
          "coalesce retains the original draw key for a nested perlin");
    check(mixerSeed(QStringLiteral("composite"), QStringLiteral("noise")) == 21
              && mixerSeed(QStringLiteral("coalesce"), QStringLiteral("noise")) == 26,
          "renamed mixers keep distinct draw keys for nested noise");
    const auto nested = program(QStringLiteral("noise().blendMode(blendTex: noise()).write(o0)"));
    check(diags(nested).isEmpty() && seed(nested) == 8 && seed(nested, 1) == 93,
          "a surface argument draws under its parent's original parameter name");
    const auto named = program(QStringLiteral("noise().blendMode(tex: cell()).write(o0)"));
    const auto positional = program(QStringLiteral("noise().blendMode(cell()).write(o0)"));
    check(seed(named, 1) == 97 && seed(positional, 1) == 97 && diags(positional).isEmpty(),
          "both named and positional surface inputs give cell the same draw");
    const auto deep = program(QStringLiteral("noise().blendMode(tex: cell().blendMode(tex: noise())).write(o0)"));
    check(seed(deep, 1) == 97 && seed(deep, 2) == 40, "nested inputs retain the full surface path");
    const auto surfaceLet = program(QStringLiteral("let n = noise()\nnoise().blendMode(tex: n()).write(o0)"));
    check(seed(surfaceLet) == 22 && seed(surfaceLet, 1) == 74, "a let passed as an input keeps its declaration draw");
    const auto cond = program(QStringLiteral(
        "if (1) { noise().write(o0) } elif (0) { noise().write(o1) } else { noise().write(o2) }"));
    const auto branch = cond.value(QStringLiteral("plans")).toArray().at(0).toObject();
    check(branchSeed(branch.value(QStringLiteral("then")).toArray()) == 53
              && branchSeed(branch.value(QStringLiteral("elif")).toArray().at(0).toObject()
                                .value(QStringLiteral("then")).toArray()) == 50
              && branchSeed(branch.value(QStringLiteral("else")).toArray()) == 14,
          "if, elif and else draw under distinct branch keys");
    const auto local = program(QStringLiteral("noise(_seed: 4).write(o0)"), false);
    check(diags(local).isEmpty() && seed(local) == 79 && local.value(QStringLiteral("draws")).toBool()
              && step(local, 0, 0).value(QStringLiteral("inheritedSeeds")).toObject().value(QStringLiteral("seed")).toBool(),
          "an element _seed starts a draw scope without a program seed");
    const auto authored = program(QStringLiteral("noise(_seed: 4, seed: 17).write(o0)"), false);
    check(diags(authored).isEmpty() && seed(authored) == 17 && !authored.contains(QStringLiteral("draws"))
              && step(authored, 0, 0).value(QStringLiteral("authoredSeeds")).toArray() == QJsonArray{QStringLiteral("seed")},
          "an authored seed takes precedence over an element _seed");
    const auto inner = program(QStringLiteral("noise().blendMode(blendTex: noise(), _seed: 4).write(o0)"), false);
    check(seed(inner) == 1 && seed(inner, 1) == 10, "a local seed reaches nested surface calls only");
    const auto part = program(QStringLiteral("part p { noise().write(o0) }\nuse(p, _seed: 4)\nnoise().write(o1)"));
    check(diags(part).isEmpty()
              && branchSeed(part.value(QStringLiteral("plans")).toArray().at(0).toObject().value(QStringLiteral("then")).toArray()) == 32
              && args(part, 1, 0).value(QStringLiteral("seed")) == 8,
          "use(_seed:) restarts draws under the part and restores the outer seed");
    const auto uses = program(QStringLiteral("part p { let n = noise()\nn().write(o0) }\nuse(p, _seed: 4)\nuse(p, _seed: 4)"));
    const auto plans = uses.value(QStringLiteral("plans")).toArray();
    check(diags(uses).isEmpty() && plans.size() == 2
              && branchSeed(plans.at(0).toObject().value(QStringLiteral("then")).toArray()) == 88
              && branchSeed(plans.at(1).toObject().value(QStringLiteral("then")).toArray()) == 88,
          "the same part seed restarts the declaration scope on each use");
    const auto siblings = program(QStringLiteral("noise(_seed: 4).write(o0)\nnoise().write(o1)"));
    check(args(siblings, 0, 0).value(QStringLiteral("_seed")) == 4 && seed(siblings) == 79
              && args(siblings, 1, 0).value(QStringLiteral("seed")) == 22,
          "a local seed survives in the arguments without affecting the next element");
    check(seed(program(QStringLiteral("noise(_seed: 0).write(o0)"))) == 86
              && seed(program(QStringLiteral("noise(_seed: 4294967295).write(o0)"))) == 17,
          "both endpoints of the unsigned seed range are accepted");
    check(anyDiagCode(program(QStringLiteral("noise(_seed: 1.25).write(o0)")), QStringLiteral("S012"))
              && anyDiagCode(program(QStringLiteral("part p { noise().write(o0) }\nuse(p, _seed: 4294967296)")), QStringLiteral("S012")),
          "invalid element and part seeds are rejected");
    check(anyDiagCode(program(QStringLiteral("noise(_seed: rand(0,1)).write(o0)")), QStringLiteral("S013")),
          "a random call cannot supply _seed");
    const auto overridden = program(QStringLiteral("let n = noise(_seed: 4)\nn(seed: 17).write(o0)"));
    const auto raw = step(overridden, 0, 0).value(QStringLiteral("rawKwargs")).toObject();
    check(seed(overridden) == 17 && raw.keys() == QStringList{QStringLiteral("seed")},
          "a let's element seed is not an authored keyword on its caller");

    const auto graph = nm::compileGraphJson(QStringLiteral(
        "search synth, filter, mixer\nseed 7\nlet n = noise(_seed: 4)\n"
        "n().blendMode(blendTex: noise(), _seed: 4).kaleido(_seed: 3).write(o0)\nrender(o0)\n"), registry());
    const auto passes = graph.value(QStringLiteral("passes")).toArray();
    bool leaksSeed = false;
    for (const auto& pass : passes) {
        if (pass.toObject().value(QStringLiteral("uniforms")).toObject().contains(QStringLiteral("_seed"))) {
            leaksSeed = true;
        }
    }
    check(!passes.isEmpty() && !leaksSeed
              && passes.first().toObject().value(QStringLiteral("uniforms")).toObject().value(QStringLiteral("seed")) == 79,
          "nested effects inherit draws without exporting _seed as a uniform");

    const auto random = program(QStringLiteral("noise(_seed: randInt(0, 4)).write(o0)"));
    const auto randomNode = step(random, 0, 0).value(QStringLiteral("rawKwargs")).toObject()
                                .value(QStringLiteral("_seed")).toObject();
    check(randomNode.value(QStringLiteral("type")) == QStringLiteral("Random")
              && randomNode.value(QStringLiteral("fn")) == QStringLiteral("randInt"),
          "the raw element seed keeps the authored random expression");
    const auto kwarg = program(QStringLiteral("noise(_seed: rand(min: 0, max: 1)).write(o0)"));
    const auto randomArgs = step(kwarg, 0, 0).value(QStringLiteral("rawKwargs")).toObject()
                                .value(QStringLiteral("_seed")).toObject();
    check(randomArgs.value(QStringLiteral("kwargs")).toObject().size() == 2
              && !randomArgs.contains(QStringLiteral("_kwargOrder")),
          "random seed keyword order stays private");
    const auto held = program(QStringLiteral("let n = noise(_seed: rand(0,1))\nn(seed: 7).write(o0)"));
    check(diags(held).size() == 2
              && diags(held).first().toObject().value(QStringLiteral("message"))
                  == QStringLiteral("Random calls in an effect held by a let are not supported yet: 'n'")
              && diags(held).last().toObject().value(QStringLiteral("code")) == QStringLiteral("S013"),
          "random element seeds report the declaration before the use");
    try {
        const auto invalid = program(QStringLiteral("noise(_seed: 2 + -rand(0, 1) * 3).write(o0)"));
        check(diags(invalid).size() == 1 && anyDiagCode(invalid, QStringLiteral("S013")),
              "a random call inside element seed arithmetic is diagnosed during validation");
    } catch (const nm::DslSyntaxError&) {
        check(false, "random element seed arithmetic must reach validation");
    }
}

void testRandomCalls() {
    const auto approx = [](double a, double b) {
        return std::fabs(a - b) <= 1e-12 * std::max({1.0, std::fabs(a), std::fabs(b)});
    };
    const auto program = [](const QString& body, bool seeded = true) {
        return validateSrc(QStringLiteral("search synth, filter, mixer\n")
            + (seeded ? QStringLiteral("seed 5\n") : QString())
            + body + QStringLiteral("\nrender(o0)\n"));
    };

    // 1. Core random calls: rand (positional & kwarg), randInt, chance, pick(choices(...))
    try {
        const auto out = program(QStringLiteral(
            "noise(scaleX: rand(1, 50), scaleY: rand(min: 2, max: 10), octaves: randInt(1, 6), "
            "ridges: chance(0.5), loopOffset: pick(choices(noise, loopOffset))).write(o0)"));
        const QJsonObject a = args(out, 0, 0);
        const QJsonObject rs = step(out, 0, 0).value(QStringLiteral("randomSources")).toObject();
        check(diags(out).isEmpty(), "rand/randInt/chance/pick(choices) validates cleanly");
        check(out.value(QStringLiteral("draws")).toBool(false), "random call marks program draws: true");
        check(approx(a.value(QStringLiteral("scaleX")).toDouble(), 35.44860678911209),
              "rand(1, 50) matches pinned draw");
        check(approx(a.value(QStringLiteral("scaleY")).toDouble(), 5.2377610206604),
              "rand(min: 2, max: 10) matches pinned draw");
        check(a.value(QStringLiteral("octaves")).toDouble() == 6.0,
              "randInt(1, 6) matches pinned draw");
        check(a.value(QStringLiteral("ridges")).toBool(true) == false,
              "chance(0.5) matches pinned draw");
        check(a.value(QStringLiteral("loopOffset")).toDouble() == 60.0,
              "pick(choices(noise, loopOffset)) honors declaration order and matches pinned draw");
        check(rs.contains(QStringLiteral("scaleX")) && rs.contains(QStringLiteral("scaleY"))
                  && rs.contains(QStringLiteral("octaves")) && rs.contains(QStringLiteral("ridges"))
                  && rs.contains(QStringLiteral("loopOffset")),
              "randomSources preserves authored random expressions");
    } catch (const std::exception& e) {
        check(false, e.what());
    }

    // 2. randColor with fixed s/v kwargs
    try {
        const auto out = program(QStringLiteral("solid(color: randColor(s: 1, v: 1)).write(o0)"));
        const QJsonArray c = args(out, 0, 0).value(QStringLiteral("color")).toArray();
        check(diags(out).isEmpty() && c.size() == 4
                  && approx(c.at(0).toDouble(), 0.8) && approx(c.at(1).toDouble(), 1.0)
                  && approx(c.at(2).toDouble(), 0.0) && approx(c.at(3).toDouble(), 1.0),
              "randColor(s: 1, v: 1) matches pinned RGBA draw");
    } catch (const std::exception& e) {
        check(false, e.what());
    }

    // 3. Unary -rand, binary arithmetic, call-level seed: pin, swapped randInt bounds
    try {
        const auto out = program(QStringLiteral(
            "noise(scaleX: -rand(1, 5) + 10, scaleY: rand(1, 5, seed: 42), octaves: randInt(6, 1)).write(o0)"));
        const QJsonObject a = args(out, 0, 0);
        check(diags(out).isEmpty(), "unary -rand + arithmetic + seed: pin + swapped randInt validates cleanly");
        check(approx(a.value(QStringLiteral("scaleX")).toDouble(), 8.045440912246704),
              "-rand(1, 5) + 10 matches pinned draw");
        check(approx(a.value(QStringLiteral("scaleY")).toDouble(), 2.3511428833007812),
              "rand(1, 5, seed: 42) draws from PIN_KEY");
        check(a.value(QStringLiteral("octaves")).toDouble() == 6.0,
              "randInt(6, 1) swaps bounds and matches pinned draw");
    } catch (const std::exception& e) {
        check(false, e.what());
    }

    // 4. Value/effect let independence, random let randomSources, nested surface arg scope
    try {
        const auto out = program(QStringLiteral(
            "let a = noise()\nlet a = randInt(2, 6) * 10\nlet c = randColor()\n"
            "solid(color: c).blendMode(blendTex: noise(scaleX: rand(1, 5))).write(o0)"));
        const QJsonArray c = args(out, 0, 0).value(QStringLiteral("color")).toArray();
        const QJsonObject solidRs = step(out, 0, 0).value(QStringLiteral("randomSources")).toObject();
        const double nestedScale = args(out, 0, 1).value(QStringLiteral("scaleX")).toDouble();
        check(diags(out).isEmpty(), "let value + nested surface random validates cleanly");
        check(c.size() == 4
                  && approx(c.at(0).toDouble(), 0.27450980392156865)
                  && approx(c.at(1).toDouble(), 0.24705882352941178)
                  && approx(c.at(2).toDouble(), 0.19607843137254902),
              "let c = randColor() resolves at let:c key");
        check(solidRs.value(QStringLiteral("color")).toObject().value(QStringLiteral("type")) == QStringLiteral("Ident")
                  && solidRs.value(QStringLiteral("color")).toObject().value(QStringLiteral("name")) == QStringLiteral("c"),
              "color arg reading random let records randomSources");
        check(approx(nestedScale, 3.8144068717956543),
              "inline surface noise(scaleX: rand(1, 5)) draws under renamed param key");
    } catch (const std::exception& e) {
        check(false, e.what());
    }

    // 5. use(pick(p1, p2)), use(p, s: rand(...)), if (chance(...)), vec4/array/osc random args, unseeded
    try {
        const auto out = program(QStringLiteral(
            "part p1 { noise(scaleX: 10) }\npart p2 { noise(scaleX: 20) }\nuse(pick(p1, p2)).write(o0)"));
        check(diags(out).isEmpty() && args(out, 0, 0).value(QStringLiteral("scaleX")).toDouble() == 20.0
                  && args(out, 0, 0).value(QStringLiteral("seed")).toDouble() == 10.0,
              "use(pick(p1, p2)) selects pinned part and scope");
        const auto useArg = program(QStringLiteral(
            "part p { let s = 1\nnoise(scaleX: s) }\nuse(p, s: rand(5, 25)).write(o0)"));
        check(diags(useArg).isEmpty()
                  && approx(args(useArg, 0, 0).value(QStringLiteral("scaleX")).toObject()
                                .value(QStringLiteral("value")).toDouble(),
                            6.2553369998931885),
              "use(p, s: rand(5, 25)) draws override under useKey/arg:s");
        const auto ifRand = program(QStringLiteral(
            "if (chance(0.5)) {\nnoise(scaleX: rand(1, 10)).write(o0)\n} else {\n"
            "noise(scaleX: rand(10, 20)).write(o0)\n}"));
        const QJsonObject branchPlan = ifRand.value(QStringLiteral("plans")).toArray().at(0).toObject();
        const double thenScale = branchPlan.value(QStringLiteral("then")).toArray().at(0).toObject()
            .value(QStringLiteral("chain")).toArray().at(0).toObject()
            .value(QStringLiteral("args")).toObject().value(QStringLiteral("scaleX")).toDouble();
        const double elseScale = branchPlan.value(QStringLiteral("else")).toArray().at(0).toObject()
            .value(QStringLiteral("chain")).toArray().at(0).toObject()
            .value(QStringLiteral("args")).toObject().value(QStringLiteral("scaleX")).toDouble();
        check(diags(ifRand).isEmpty() && branchPlan.value(QStringLiteral("cond")).toBool(true) == false
                  && approx(thenScale, 5.096868813037872) && approx(elseScale, 13.315600752830505),
              "if (chance(0.5)) resolves condition and branch draws at if_1/cond0 and b0/b1");
        const auto composite = program(QStringLiteral(
            "solid(color: vec4(rand(0, 1), 0.5, 0.25, 1)).write(o0)\n"
            "solid(color: [rand(0, 1), 0.5, 0.25, 1]).write(o1)\n"
            "noise(scaleX: osc(min: rand(0, 0.5), max: 1)).write(o2)"));
        check(diags(composite).isEmpty()
                  && approx(args(composite, 0, 0).value(QStringLiteral("color")).toArray().at(0).toDouble(),
                            0.16819530725479126)
                  && approx(args(composite, 1, 0).value(QStringLiteral("color")).toArray().at(0).toDouble(),
                            0.9136442542076111)
                  && approx(args(composite, 2, 0).value(QStringLiteral("scaleX")).toObject()
                                .value(QStringLiteral("min")).toDouble(),
                            0.3618503212928772),
              "vec4(), array literal, and osc() resolve nested random draws");
        const auto unseeded = program(QStringLiteral("noise(scaleX: rand(1, 10)).write(o0)"), false);
        check(diags(unseeded).isEmpty() && unseeded.value(QStringLiteral("draws")).toBool(false),
              "unseeded program with rand() draws from seed 0 and sets draws: true");
    } catch (const std::exception& e) {
        check(false, e.what());
    }

    // 6. Error diagnostics: S012, S013, S016
    try {
        check(anyDiagCode(program(QStringLiteral("noise(scaleX: rand(1)).write(o0)")), QStringLiteral("S012")),
              "rand(1) single-bound arity emits S012");
        check(anyDiagCode(program(QStringLiteral("noise(scaleX: pick()).write(o0)")), QStringLiteral("S012")),
              "empty pick() emits S012");
        check(anyDiagCode(program(QStringLiteral("noise(loopOffset: choices(noise, loopOffset)).write(o0)")),
                          QStringLiteral("S012")),
              "bare choices() outside pick() emits S012");
        check(anyDiagCode(program(QStringLiteral("let rand = 2\nnoise(scaleX: rand(1, 5)).write(o0)")),
                          QStringLiteral("S012")),
              "shadowed random function name emits S012");
        check(anyDiagCode(program(QStringLiteral("read(pick(o0, o1)).write(o0)")), QStringLiteral("S013")),
              "read(pick(...)) emits S013");
        check(anyDiagCode(program(QStringLiteral("noise(_skip: chance(0.5)).write(o0)")), QStringLiteral("S013")),
              "_skip: chance(...) emits S013");
        check(anyDiagCode(program(QStringLiteral("noise(scaleX: () => rand(1, 5)).write(o0)")), QStringLiteral("S013")),
              "runtime arrow function calling rand() emits S013");
        check(anyDiagCode(program(QStringLiteral("let n = noise(scaleX: rand(1, 5))\nn().write(o0)")),
                          QStringLiteral("S013")),
              "effect let with random arg emits S013");
        check(anyDiagCode(program(QStringLiteral("noise(scaleX: rand(1, 5, seed: randInt(1, 2))).write(o0)")),
                          QStringLiteral("S013")),
              "random call in seed: kwarg emits S013");
        check(anyDiagCode(program(QStringLiteral("noise(octaves: rand(1, 2) / 0).write(o0)")), QStringLiteral("S016")),
              "division by zero in int parameter emits S016");
        check(anyDiagCode(program(QStringLiteral("noise(scaleX: rand(1, 2) / 0).write(o0)")), QStringLiteral("S012")),
              "division by zero in float parameter emits S012");
    } catch (const std::exception& e) {
        check(false, e.what());
    }

    // 7. Lets holding a picked effect (rules 1 and 2: uncounted bare name until an effect let or use arg holds it)
    try {
        const auto prog5 = [&](const QString& body) {
            return validateSrc(QStringLiteral("search synth, filter, mixer\nseed 5\n")
                               + body + QStringLiteral("\nrender(o0)\n"));
        };
        const auto planSeed = [](const QJsonObject& out, int planIndex) {
            const QJsonObject plan = out.value(QStringLiteral("plans")).toArray().at(planIndex).toObject();
            const QJsonArray chain = plan.value(QStringLiteral("type")).toString() == QStringLiteral("Branch")
                ? plan.value(QStringLiteral("then")).toArray().at(0).toObject().value(QStringLiteral("chain")).toArray()
                : plan.value(QStringLiteral("chain")).toArray();
            return chain.at(0).toObject().value(QStringLiteral("args")).toObject().value(QStringLiteral("seed")).toDouble();
        };

        // A: picked effect called directly uses bare effect name and records no occurrence/keyName
        const auto a = prog5(QStringLiteral("let bg = pick(gradient(), gradient())\nbg().write(o0)"));
        check(diags(a).isEmpty() && planSeed(a, 0) == 95.0,
              "picked effect let called directly draws under bare effect name (seed 95)");
        const QJsonObject aStep = a.value(QStringLiteral("plans")).toArray().at(0).toObject()
            .value(QStringLiteral("chain")).toArray().at(0).toObject();
        check(!aStep.contains(QStringLiteral("occurrence")) && !aStep.contains(QStringLiteral("keyName")),
              "picked effect let step records no occurrence or keyName");

        // B: picked effect let does not consume an occurrence for later top-level calls
        const auto b = prog5(QStringLiteral("let bg = pick(noise(), gradient())\nnoise().write(o0)"));
        const QJsonObject bStep = b.value(QStringLiteral("plans")).toArray().at(0).toObject()
            .value(QStringLiteral("chain")).toArray().at(0).toObject();
        check(diags(b).isEmpty()
                  && bStep.value(QStringLiteral("occurrence")).toString() == QStringLiteral("noise_1")
                  && planSeed(b, 0) == 84.0,
              "picked effect let leaves noise_1 unconsumed (seed 84)");

        // C: later effect let aliasing picked let counts it under its own key while original keeps bare name
        const auto c = prog5(QStringLiteral(
            "let bg = pick(noise(), noise())\nlet g2 = bg\n"
            "bg().write(o0)\ng2().write(o1)\nnoise().write(o2)"));
        check(diags(c).isEmpty()
                  && planSeed(c, 0) == 43.0
                  && planSeed(c, 1) == 79.0
                  && planSeed(c, 2) == 42.0,
              "later effect let aliasing picked let gets own key while bg keeps bare name (43, 79, 42)");

        // C2: later effect let calling picked let with override kwargs also counts it under its own key
        const auto c2 = prog5(QStringLiteral(
            "let bg = pick(noise(), noise())\nlet g2 = bg(octaves: 3)\n"
            "bg().write(o0)\ng2().write(o1)\nnoise().write(o2)"));
        check(diags(c2).isEmpty()
                  && planSeed(c2, 0) == 43.0
                  && planSeed(c2, 1) == 79.0
                  && planSeed(c2, 2) == 42.0,
              "later effect let calling picked let with kwargs gets own key while bg keeps bare name (43, 79, 42)");

        // D: picked effect let inside a part draws under each use's scope with bare effect name
        const auto d = prog5(QStringLiteral(
            "part p { let h = pick(noise(), noise())\nh() }\n"
            "use(p).write(o0)\nuse(p).write(o1)"));
        check(diags(d).isEmpty() && planSeed(d, 0) == 16.0 && planSeed(d, 1) == 75.0,
              "picked effect let inside part draws under each use scope with bare name (16, 75)");

        // E: picked effect let passed as a use argument is counted under the replaced part let
        const auto e = prog5(QStringLiteral(
            "let bg = pick(noise(), noise())\n"
            "part p { let h = gradient()\nh() }\n"
            "use(p, h: bg).write(o0)\nnoise().write(o1)"));
        check(diags(e).isEmpty() && planSeed(e, 0) == 84.0 && planSeed(e, 1) == 84.0,
              "picked effect let passed as use argument counts under replaced part let (84, 84)");
    } catch (const std::exception& e) {
        check(false, e.what());
    }

    // 8. End-to-end compileGraphJson smoke check
    try {
        const auto graph = nm::compileGraphJson(QStringLiteral(
            "search synth\nseed 5\nnoise(scaleX: rand(1, 50), octaves: randInt(1, 6)).write(o0)\nrender(o0)\n"),
            registry());
        const auto passes = graph.value(QStringLiteral("passes")).toArray();
        const auto uniforms = passes.first().toObject().value(QStringLiteral("uniforms")).toObject();
        check(!passes.isEmpty() && approx(uniforms.value(QStringLiteral("scaleX")).toDouble(), 35.44860678911209),
              "compileGraphJson resolves rand() into pass uniform");
    } catch (const std::exception& e) {
        check(false, e.what());
    }
}

void testNonFiniteBindings() {
    const auto validate = [](const QString& body) {
        return validateSrc(QStringLiteral("search synth, filter, classicNoisedeck\n")
                           + body + QStringLiteral(".write(o0)\nrender(o0)\n"));
    };
    const auto diagnosticMatches = [](const QJsonObject& out, const QString& message) {
        const QJsonArray ds = diags(out);
        return ds.size() == 1
            && ds.at(0).toObject().value(QStringLiteral("code")) == QStringLiteral("S002")
            && ds.at(0).toObject().value(QStringLiteral("message")) == message
            && ds.at(0).toObject().value(QStringLiteral("identifier")) == QStringLiteral("[Number]");
    };

    const auto direct = validate(QStringLiteral("noise(scaleX: 0 / 0)"));
    check(diagnosticMatches(direct, QStringLiteral(
              "Argument out of range for 'scaleX' in noise() (got NaN, clamped to NaN)")),
          "direct NaN keeps its numeric diagnostic and uses the Number identifier");

    for (const QString& expression : {QStringLiteral("1 / 0"), QStringLiteral("-1 / 0"),
                                      QStringLiteral("0 / 0")}) {
        const QString binding = QStringLiteral("let x = %1; ").arg(expression);
        const auto clamped = validate(binding + QStringLiteral("noise(scaleX: x)"));
        const QJsonObject scale = args(clamped, 0, 0).value(QStringLiteral("scaleX")).toObject();
        check(scale.value(QStringLiteral("_varRef")) == QStringLiteral("x")
                  && scale.value(QStringLiteral("value")) == 1
                  && diagnosticMatches(clamped, QStringLiteral(
                      "Argument out of range for 'scaleX' in noise() (got null, clamped to 1)")),
              "a non-finite binding is null before clamping against a positive minimum");

        for (const QString& parameter : {QStringLiteral("speed"), QStringLiteral("loopOffset")}) {
            const auto rejected = validate(binding + QStringLiteral("noise(%1: x)").arg(parameter));
            bool hasS016 = false;
            for (const QJsonValue& d : diags(rejected)) {
                if (d.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S016")) hasS016 = true;
            }
            check(hasS016, "a non-finite binding on an int parameter emits S016 under 2.x discrete integer rules");
        }
        const auto adjusted = validate(binding + QStringLiteral("noise().adjust(brightness: x)"));
        check(diags(adjusted).isEmpty()
                  && args(adjusted, 0, 1).value(QStringLiteral("brightness")).toObject()
                         .value(QStringLiteral("value")).isNull(),
              "a non-finite binding stays null under a negative minimum");
        const auto choice = validate(binding + QStringLiteral("noise(type: x)"));
        bool choiceS016 = false;
        for (const QJsonValue& d : diags(choice)) {
            if (d.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S016")) choiceS016 = true;
        }
        check(choiceS016, "a non-finite int choice binding emits S016 under 2.x discrete integer rules");
    }

    const auto alias = validate(QStringLiteral("let x = 1 / 0; let y = x; noise().adjust(brightness: y)"));
    const QJsonObject aliasValue = args(alias, 0, 1).value(QStringLiteral("brightness")).toObject();
    check(diags(alias).isEmpty() && aliasValue.value(QStringLiteral("_varRef")) == QStringLiteral("y")
              && aliasValue.value(QStringLiteral("value")).isNull(),
          "identifier substitution preserves null and the consuming variable reference");

    const auto negativeZero = validate(QStringLiteral("let x = -0; noise(speed: x)"));
    const double zero = args(negativeZero, 0, 0).value(QStringLiteral("speed")).toObject()
                            .value(QStringLiteral("value")).toDouble();
    check(diags(negativeZero).isEmpty() && zero == 0.0 && !std::signbit(zero),
          "an int binding canonicalizes a negative zero to +0 under discrete rounding");

    const auto negativeZeroFloat = validate(QStringLiteral("let x = -0; noise(hueRotation: x)"));
    const QJsonObject floatArg = args(negativeZeroFloat, 0, 0).value(QStringLiteral("hueRotation")).toObject();
    check(diags(negativeZeroFloat).isEmpty()
              && QJsonDocument(floatArg).toJson(QJsonDocument::Compact)
                     == QByteArrayLiteral("{\"_varRef\":\"x\",\"value\":0}"),
          "a float negative-zero binding emits the reference's serialized argument");

    const auto oscillator = validate(QStringLiteral("noise(scaleX: osc(min: 0 / 0))"));
    check(diagnosticMatches(oscillator, QStringLiteral(
              "osc() min must resolve to a finite number: '[Number]'")),
          "direct NaN automation diagnostics use the Number identifier");
    const auto boundOscillator = validate(QStringLiteral(
        "let x = 1 / 0; noise(scaleX: osc(min: x))"));
    check(diagnosticMatches(boundOscillator, QStringLiteral(
              "osc() min must resolve to a finite number: '[Number]'"))
              && args(boundOscillator, 0, 0).value(QStringLiteral("scaleX")).toObject()
                     .value(QStringLiteral("_ast")).toObject().value(QStringLiteral("min")).toObject()
                     .value(QStringLiteral("value")).isNull(),
          "bound automation retains null in its source node and pinned diagnostics");
    check(diagnosticMatches(validate(QStringLiteral("let x = 1 / 0; noise(scaleX: midi(channel: x))")),
                            QStringLiteral("midi() channel must resolve to a finite number: '[Number]'")),
          "bound MIDI diagnostics use the Number identifier");
    check(diagnosticMatches(validate(QStringLiteral("let x = 1 / 0; noise(scaleX: audio(band: low, channel: x))")),
                            QStringLiteral("audio() channel must be a positive integer from 1 to 32 (got Number): '[Number]'")),
          "bound audio diagnostics use the Number description and identifier");
    check(diagnosticMatches(validate(QStringLiteral("let x = 1 / 0; solid(color: x)")),
                            QStringLiteral("Argument out of range for 'color' in solid()")),
          "bound color diagnostics use the Number identifier");

    const auto finite = validate(QStringLiteral("let x = 4; noise(scaleX: x)"));
    check(diags(finite).isEmpty()
              && args(finite, 0, 0).value(QStringLiteral("scaleX")).toObject()
                     .value(QStringLiteral("value")) == 4,
          "finite bindings keep their value without a warning");
    const auto finiteClamped = validate(QStringLiteral("let x = 0.5; noise(scaleX: x)"));
    check(diags(finiteClamped).size() == 1
              && diags(finiteClamped).at(0).toObject().value(QStringLiteral("identifier")) == QStringLiteral("0.5")
              && diags(finiteClamped).at(0).toObject().value(QStringLiteral("message"))
                     == QStringLiteral("Argument out of range for 'scaleX' in noise() (got 0.5, clamped to 1)"),
          "finite range diagnostics remain unchanged");
}

void testConcurrentIdentities() {
    constexpr int workers = 8;
    constexpr int iterations = 1000;
    constexpr int identifiers = 32;
    QString source = QStringLiteral("search synth\nnoise(");
    for (int i = 0; i < identifiers; ++i) {
        if (i) source += QLatin1Char(',');
        source += QStringLiteral("arg%1: name%1").arg(i);
    }
    source += QStringLiteral(").write(o0)\nrender(o0)\n");
    const QJsonArray tokens = nm::lex(source);
    std::atomic<int> ready{0};
    std::atomic<bool> start{false};
    std::vector<std::vector<qint64>> ids(workers);
    std::vector<std::thread> threads;
    for (int worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&, worker] {
            auto& values = ids[worker];
            values.reserve(iterations * identifiers);
            const std::function<void(const QJsonValue&)> collect = [&](const QJsonValue& value) {
                if (value.isArray()) {
                    for (const auto& child : value.toArray()) collect(child);
                } else if (value.isObject()) {
                    const QJsonObject object = value.toObject();
                    if (object.contains(QStringLiteral("_nid"))) {
                        values.push_back(object.value(QStringLiteral("_nid")).toInteger());
                    }
                    for (auto it = object.constBegin(); it != object.constEnd(); ++it) collect(it.value());
                }
            };
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            for (int i = 0; i < iterations; ++i) collect(nm::parseKeepingPrivateKeys(tokens));
        });
    }
    while (ready.load(std::memory_order_acquire) != workers) std::this_thread::yield();
    start.store(true, std::memory_order_release);
    for (auto& thread : threads) thread.join();
    std::vector<qint64> all;
    for (const auto& values : ids) all.insert(all.end(), values.begin(), values.end());
    std::sort(all.begin(), all.end());
    check(all.size() == workers * iterations * identifiers,
          "concurrent parser calls retain every identifier identity");
    check(std::adjacent_find(all.begin(), all.end()) == all.end(),
          "concurrent parser calls never reuse an identifier identity");
}

void testWideIdentities() {
    QJsonObject ast = nm::parseKeepingPrivateKeys(nm::lex(QStringLiteral(
        "search synth\nnoise(speed: x, scale: y).write(o0)\nlet x = 1\nlet y = 2\nrender(o0)\n")));
    const std::function<QJsonValue(QJsonValue)> widen = [&](QJsonValue value) -> QJsonValue {
        if (value.isArray()) {
            QJsonArray array = value.toArray();
            for (int i = 0; i < array.size(); ++i) array[i] = widen(array.at(i));
            return array;
        }
        if (value.isObject()) {
            QJsonObject object = value.toObject();
            if (object.contains(QStringLiteral("_nid"))) {
                const qint64 id = Q_INT64_C(9007199254740992)
                    + (object.value(QStringLiteral("name")).toString() == QStringLiteral("y") ? 1 : 0);
                object.insert(QStringLiteral("_nid"), id);
            }
            for (auto it = object.begin(); it != object.end(); ++it) *it = widen(it.value());
            return object;
        }
        return value;
    };
    ast = widen(ast).toObject();
    const QJsonArray diagnostics = diags(nm::validate(ast, registry()));
    QStringList names;
    bool onlyUnassignedReads = true;
    for (const QJsonValue& diagnostic : diagnostics) {
        names.append(diagnostic.toObject().value(QStringLiteral("identifier")).toString());
        onlyUnassignedReads = onlyUnassignedReads
            && diagnostic.toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003");
    }
    names.sort();
    const bool distinct = onlyUnassignedReads && names == QStringList{QStringLiteral("x"), QStringLiteral("y")};
    if (!distinct) {
        std::fprintf(stderr, "%s\n", QJsonDocument(diagnostics).toJson(QJsonDocument::Compact).constData());
    }
    check(distinct,
          "identifier identities above the double integer boundary remain distinct in validation");
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--scoped-seeds-only")) {
        testScopedSeeds();
        return g_failures ? 1 : 0;
    }
    if (argc == 2 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--random-calls-only")) {
        testRandomCalls();
        return g_failures ? 1 : 0;
    }
    if (argc == 2 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--non-finite-bindings-only")) {
        testNonFiniteBindings();
        return g_failures ? 1 : 0;
    }
    if (argc == 2 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--wide-identities-only")) {
        testWideIdentities();
        return g_failures ? 1 : 0;
    }
    {
        const auto gamut = QStringLiteral("gamut");
        const auto p3 = QStringLiteral("p3");
        const auto src = QStringLiteral("search synth\nseed 5; gamut p3;;\nsolid().write(o0)\nrender(o0)");
        try {
            const auto directive = nm::parse(nm::lex(src)).value(gamut).toObject();
            check(directive.value(QStringLiteral("value")) == p3
                      && directive.value(QStringLiteral("loc")) == nm::ast::loc(2, 9),
                  "gamut p3 preserves the directive location");
            check(validateSrc(src).value(gamut) == p3 && nm::compileGraphJson(src, registry()).value(gamut) == p3,
                  "gamut p3 reaches validation and the compiled graph");
        } catch (const nm::DslSyntaxError&) {
            check(false, "gamut p3 is a valid directive");
        }
        const auto plain = QStringLiteral("search synth\nsolid().write(o0)\nrender(o0)");
        check(!nm::compileGraphJson(plain, registry()).contains(gamut), "no implicit gamut directive");
        for (const auto& invalid : {QStringLiteral("gamut p3\nsearch synth"), QStringLiteral("search synth\ngamut srgb"),
                                    QStringLiteral("search synth\ngamut p3; gamut p3"),
                                    QStringLiteral("search synth\nlet x = 1; gamut p3")}) {
            bool rejected = false;
            try {
                nm::parse(nm::lex(invalid));
            } catch (const nm::DslSyntaxError& error) {
                rejected = error.diagnostic().value(QStringLiteral("code")) == QStringLiteral("P012");
            }
            check(rejected, "misplaced, invalid or duplicate gamut gives P012");
        }
    }
    {
        const auto color = QStringLiteral("color");
        const auto solid = [](const QString& body) {
            return validateSrc(QStringLiteral("search synth\n") + body + QStringLiteral(".write(o0)\nrender(o0)"));
        };
        for (const auto& body : {QStringLiteral("solid(color: vec3(1,0,0))"),
                                 QStringLiteral("let c = vec3(1,0,0); solid(c)")}) {
            const auto out = solid(body);
            check(diags(out).isEmpty() && args(out, 0, 0).value(color) == QJsonArray{1, 0, 0},
                  "named or let-bound vec3 supplies RGB");
        }
        for (const auto& body : {QStringLiteral("solid(vec4(1,0,0,0.25))"),
                                 QStringLiteral("let c = vec4(1,0,0,0.25); solid(color: c)")}) {
            const auto out = solid(body);
            check(diags(out).isEmpty() && args(out, 0, 0).value(color) == QJsonArray{1, 0, 0, 0.25},
                  "positional or let-bound vec4 preserves alpha on RGB defaults");
        }
        for (const auto& body : {QStringLiteral("solid(red)"), QStringLiteral("solid(color: red)")}) {
            const auto out = solid(body);
            const auto ds = diags(out);
            check(ds.size() == 1 && ds.first().toObject().value(QStringLiteral("code")) == QStringLiteral("S003")
                      && ds.first().toObject().value(QStringLiteral("identifier")) == QStringLiteral("red")
                      && args(out, 0, 0).value(color) == QJsonArray{0.5, 0.5, 0.5},
                  "an unknown color identifier reports S003 and keeps the default");
        }
        const auto unbound = diags(solid(QStringLiteral("let tint = red; solid(color: tint)")));
        check(unbound.size() == 2 && unbound.first().toObject().value(QStringLiteral("code")) == QStringLiteral("S003")
                  && unbound.last().toObject().value(QStringLiteral("code")) == QStringLiteral("S003")
                  && unbound.last().toObject().value(QStringLiteral("identifier")) == QStringLiteral("tint"),
              "a failed color binding reports S003 at its declaration and use");
        check(anyDiagCode(solid(QStringLiteral("solid(color: time)")), QStringLiteral("S002")),
              "a state value is a known name but not a color");
        const auto tint = solid(QStringLiteral("let tint = #aabbcc; solid(color: tint)"));
        check(diags(tint).isEmpty() && args(tint, 0, 0).value(color) == args(solid(QStringLiteral("solid(#aabbcc)")), 0, 0).value(color),
              "a bound hex color matches the literal");
        const auto rgb = solid(QStringLiteral("remap(zone0_bounds: vec3(1,0,0))"));
        check(diags(rgb).isEmpty() && args(rgb, 0, 0).value(QStringLiteral("zone0_bounds")) == QJsonArray{1, 0, 0},
              "vec3 preserves RGB on a four-component default");
        for (const auto& body : {QStringLiteral("solid(vec3(1 / 0,1,0))"),
                                 QStringLiteral("let c = vec3(1 / 0,1,0); solid(c)"),
                                 QStringLiteral("solid(vec3(0,0))"), QStringLiteral("solid(vec4(x:0,y:1,z:0,w:0.1))")}) {
            const auto out = solid(body);
            check(anyDiagCode(out, QStringLiteral("S002")) && args(out, 0, 0).value(color) == QJsonArray{0.5, 0.5, 0.5},
                  "non-finite, wrong-arity or keyword color constructors retain the default and report S002");
        }
    }
    {
        for (const auto& name : {QStringLiteral("o1a"), QStringLiteral("s1_"), QStringLiteral("vol0x"),
                                 QStringLiteral("geo1a"), QStringLiteral("xyz2b"), QStringLiteral("vel3c"),
                                 QStringLiteral("rgba4d"), QStringLiteral("mesh56e")}) {
            const auto tokens = nm::lex(name);
            check(tokens.size() == 2 && tokens.first().toObject().value(QStringLiteral("type")) == nm::TokenType::IDENT,
                  "a surface prefix inside an identifier does not split it");
        }
        try {
            const auto out = validateSrc(QStringLiteral("search synth\nlet o1a = 3; let vol0x = 3; solid().write(o0)\nrender(o0)"));
            check(diags(out).isEmpty(), "surface-prefixed names work in let declarations");
        } catch (const nm::DslSyntaxError&) {
            check(false, "surface-prefixed let names parse");
        }
    }
    testConcurrentIdentities();
    testWideIdentities();
    if (argc == 2 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--identities-only")) {
        return g_failures ? 1 : 0;
    }
    testNonFiniteBindings();
    testScopedSeeds();
    testRandomCalls();
    // ==================================================================
    // numeric arg resolution: clamp + S002, and pass-through when in range
    // ==================================================================
    {
        QTemporaryDir root;
        QDir(root.path()).mkpath(QStringLiteral("effects/synth"));
        QFile file(root.path() + QStringLiteral("/effects/synth/rgbProbe.json"));
        check(file.open(QIODevice::WriteOnly), "open synthetic RGB definition");
        file.write(R"json({"namespace":"synth","func":"rgbProbe","globals":{
            "r":{"type":"float","default":0,"min":0,"max":1},
            "g":{"type":"float","default":0,"min":0,"max":1},
            "b":{"type":"float","default":0,"min":0,"max":1},
            "alpha":{"type":"float","default":0,"min":0,"max":1}},"passes":[]})json");
        file.close();
        nm::EffectRegistry probe;
        probe.loadAll(root.path());
        const auto evaluate = [&](const QString& code) {
            return nm::validate(nm::parseKeepingPrivateKeys(nm::lex(QStringLiteral("search synth\n")
                + code + QStringLiteral(".write(o0)\nrender(o0)"))), probe);
        };
        const auto stored = evaluate(QStringLiteral("let c = rgbProbe(#804020)\nc(g: 0.7)"));
        const QJsonObject expected{{"r",128.0/255.0},{"g",0.7},{"b",32.0/255.0},{"alpha",0}};
        check(args(stored, 0, 0) == expected && diags(stored).isEmpty(), "stored RGB color retains its components around a keyword override");
        const auto added = evaluate(QStringLiteral("let c = rgbProbe(g: 0.7)\nc(#804020)"));
        check(args(added, 0, 0) == QJsonObject{{"r",0},{"g",0.7},{"b",0},{"alpha",0}}
            && anyDiagCode(added, "S002"), "a color added after stored keywords keeps indexed argument binding");
        const auto nested = evaluate(QStringLiteral("let c = rgbProbe(#804020)\nlet d = c(r: 0.25)\nd(b: 0.8)"));
        check(args(nested, 0, 0) == QJsonObject{{"r",0.25},{"g",64.0/255.0},{"b",0.8},{"alpha",0}}
            && diags(nested).isEmpty(), "nested lets preserve the original color splat and each override");
    }
    {
        const QJsonObject out = validateSrc(QStringLiteral("search synth\nnoise(octaves: 20).write(o0)\nrender(o0)\n"));
        check(args(out, 0, 0).value(QStringLiteral("octaves")).toDouble() == 8.0, "octaves: 20 clamps to max 8");
        const QJsonArray ds = diags(out);
        check(ds.size() == 1 && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S002"),
              "exactly one S002 diagnostic for the clamp");
        check(ds.at(0).toObject().value(QStringLiteral("message")).toString()
                  == QStringLiteral("Argument out of range for 'octaves' in noise() (got 20, clamped to 8)"),
              "S002 message text matches the oracle exactly (JS-style number formatting)");

        const QJsonObject ok = validateSrc(QStringLiteral("search synth\nnoise(octaves: 5).write(o0)\nrender(o0)\n"));
        check(args(ok, 0, 0).value(QStringLiteral("octaves")).toDouble() == 5.0, "octaves: 5 (in range) passes through unclamped");
        check(diags(ok).isEmpty(), "no diagnostics when the value is in range");
    }

    // ==================================================================
    // enum resolution: numeric-with-synthesized-enum path (int-typed
    // globals with `choices`, e.g. noise.type) -- DIFFERENT from the
    // dedicated "member" type (see below): resolves via def.enum on the
    // numeric resolver, pushes S003 on failure.
    // ==================================================================
    {
        const QJsonObject out = validateSrc(QStringLiteral("search synth\nnoise(type: simplex).write(o0)\nrender(o0)\n"));
        check(args(out, 0, 0).value(QStringLiteral("type")).toDouble() == 10.0, "type: simplex resolves to choices value 10");
        check(diags(out).isEmpty(), "no diagnostics on a valid enum choice");

        const QJsonObject bad = validateSrc(QStringLiteral("search synth\nnoise(type: bogus).write(o0)\nrender(o0)\n"));
        check(args(bad, 0, 0).value(QStringLiteral("type")).toDouble() == 10.0, "type: bogus (unresolvable) falls back to default 10");
        const QJsonArray bd = diags(bad);
        check(bd.size() == 1 && bd.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003")
                  && bd.at(0).toObject().value(QStringLiteral("message")).toString()
                         == QStringLiteral("Variable used before assignment: 'bogus'"),
              "numeric-with-enum path pushes S003 on an unresolvable Ident (matches the oracle's exact message)");
    }

    // ==================================================================
    // dedicated "member" type (filter.channel, filter.palette,
    // filter3d.palette3d, synth.osc2d ONLY) -- resolves against a STD
    // enum via an explicit `enum` field; SILENTLY falls back on failure,
    // no diagnostic at all (verified against the oracle).
    // ==================================================================
    {
        const QJsonObject out = validateSrc(
            QStringLiteral("search filter, synth\nnoise().channel(channel: g).write(o0)\nrender(o0)\n"));
        check(args(out, 0, 1).value(QStringLiteral("channel")).toDouble() == 1.0, "channel: g resolves via stdEnums.channel.g == 1");
        check(diags(out).isEmpty(), "no diagnostics on a valid member value");

        const QJsonObject bad = validateSrc(
            QStringLiteral("search filter, synth\nnoise().channel(channel: bogus).write(o0)\nrender(o0)\n"));
        check(args(bad, 0, 1).value(QStringLiteral("channel")).toDouble() == 0.0,
              "channel: bogus (unresolvable) SILENTLY falls back to default 'channel.r' == 0");
        check(diags(bad).isEmpty(),
              "member-type dispatch pushes NO diagnostic on failure (unlike the numeric-with-enum path above)");
    }

    // ==================================================================
    // A bare name the parameter defines itself, as an inline choice or a
    // member of its enum, wins over the DSL's state values (reference
    // 29e76468 validator.js isOwnChoice, upstream
    // shaders/tests/test_reserved_choice_names.mjs): the unparser writes
    // choices by bare name, so `geometry: seed` and `channel: a` have to
    // compile back to the choice, not to the `seed` or `a` state value.
    // ==================================================================
    {
        const QJsonObject out = validateSrc(
            QStringLiteral("search synth\nsacredGeometry(geometry: seed).write(o0)\nrender(o0)\n"));
        check(args(out, 0, 0).value(QStringLiteral("geometry")).toDouble() == 4.0,
              "an inline choice named `seed` selects the choice (sacredGeometry geometry: seed == 4)");
        check(diags(out).isEmpty(), "no diagnostics when the bare name is the param's own choice");

        const QJsonObject member = validateSrc(
            QStringLiteral("search synth, filter\nsacredGeometry().channel(channel: a).write(o0)\nrender(o0)\n"));
        check(args(member, 0, 1).value(QStringLiteral("channel")).toDouble() == 3.0,
              "an enum member named `a` selects the member (filter.channel channel: a == 3)");
        check(diags(member).isEmpty(), "no diagnostics when the bare member name shadows a state value");

        const QJsonObject state = validateSrc(
            QStringLiteral("search synth\nsacredGeometry(scale: seed).write(o0)\nrender(o0)\n"));
        const QJsonObject scale = args(state, 0, 0).value(QStringLiteral("scale")).toObject();
        check(scale.value(QStringLiteral("min")).toDouble() == 1.0 && scale.value(QStringLiteral("max")).toDouble() == 20.0
                  && scale.value(QStringLiteral("_ast")).toObject().value(QStringLiteral("name")).toString() == QStringLiteral("seed"),
              "a state value still binds a parameter that has no such choice (sacredGeometry scale: seed)");
    }

    // ==================================================================
    // vec3 arg resolution (+ default passthrough)
    // ==================================================================
    {
        const QJsonObject out = validateSrc(
            QStringLiteral("search classicNoisedeck\nfractal(paletteOffset: vec3(0.1,0.2,0.3)).write(o0)\nrender(o0)\n"));
        const QJsonArray po = args(out, 0, 0).value(QStringLiteral("paletteOffset")).toArray();
        check(po.size() == 3 && po.at(0).toDouble() == 0.1 && po.at(1).toDouble() == 0.2 && po.at(2).toDouble() == 0.3,
              "vec3(0.1,0.2,0.3) resolves to [0.1,0.2,0.3]");

        const QJsonObject dflt = validateSrc(QStringLiteral("search classicNoisedeck\nfractal().write(o0)\nrender(o0)\n"));
        const QJsonArray poDflt = args(dflt, 0, 0).value(QStringLiteral("paletteOffset")).toArray();
        check(poDflt.size() == 3 && poDflt.at(0).toDouble() == 0.5 && poDflt.at(1).toDouble() == 0.5 && poDflt.at(2).toDouble() == 0.5,
              "paletteOffset defaults to [0.5,0.5,0.5] when omitted");
    }

    // ==================================================================
    // A malformed vec2 keeps the declared default and emits S002.
    {
        const QJsonObject dflt = validateSrc(QStringLiteral("search synth\nmedia().write(o0)\nrender(o0)\n"));
        const QJsonArray sz = args(dflt, 0, 0).value(QStringLiteral("imageSize")).toArray();
        check(sz.size() == 2 && sz.at(0).toDouble() == 1024.0 && sz.at(1).toDouble() == 1024.0,
              "vec2-typed imageSize keeps its [1024,1024] array default verbatim");

        const QJsonObject scalar = validateSrc(QStringLiteral("search synth\nmedia(imageSize: 5).write(o0)\nrender(o0)\n"));
        check(args(scalar, 0, 0).value(QStringLiteral("imageSize")).toArray() == sz
                  && anyDiagCode(scalar, QStringLiteral("S002")),
              "a scalar cannot replace a vec2 parameter");
    }

    // ==================================================================
    // vec2()/vec4() constructor arguments (reference 0553e242):
    // vec2(x, y) on a vec2 parameter sets the written components; a wrong
    // component count takes the default with S002.
    // The vec4() leg needs a color-typed param whose default is a
    // 4-component array: the loader registers vec4 globals as `color`
    // (effect_registry.cpp's vec4->color rewrite), so synth.remap's
    // zone*_bounds (vec4 default [0, 0, 1, 1]) qualify. Verified against
    // the oracle; parity/corpus/vec_constructor_args.dsl gates all legs.
    // ==================================================================
    {
        const QJsonObject out = validateSrc(QStringLiteral("search synth\nmedia(imageSize: vec2(64, 48)).write(o0)\nrender(o0)\n"));
        const QJsonArray sz = args(out, 0, 0).value(QStringLiteral("imageSize")).toArray();
        check(sz.size() == 2 && sz.at(0).toDouble() == 64.0 && sz.at(1).toDouble() == 48.0,
              "vec2(64, 48) on a vec2-typed param resolves to [64, 48]");
        check(diags(out).isEmpty(), "no diagnostics for a correct vec2() component count");

        const QJsonObject bad = validateSrc(QStringLiteral("search synth\nmedia(imageSize: vec2(64, 48, 9)).write(o0)\nrender(o0)\n"));
        const QJsonArray bd = diags(bad);
        check(bd.size() == 1 && bd.first().toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S002")
                  && bd.first().toObject().value(QStringLiteral("identifier")).toString() == QStringLiteral("vec2")
                  && bd.first().toObject().value(QStringLiteral("message")).toString()
                         == QStringLiteral("Argument out of range for 'imageSize' in media()"),
              "a wrong vec2() component count falls to the numeric catch-all: S002, identifier 'vec2'");
        const QJsonArray kept = args(bad, 0, 0).value(QStringLiteral("imageSize")).toArray();
        check(kept.size() == 2 && kept.at(0).toDouble() == 1024.0 && kept.at(1).toDouble() == 1024.0,
              "the wrong component count keeps the [1024, 1024] default");

        const QJsonObject vec4ok = validateSrc(
            QStringLiteral("search synth\nremap(zone0_bounds: vec4(0.1, 0.2, 0.3, 0.4)).write(o0)\nrender(o0)\n"));
        const QJsonArray zb = args(vec4ok, 0, 0).value(QStringLiteral("zone0_bounds")).toArray();
        check(zb.size() == 4 && zb.at(0).toDouble() == 0.1 && zb.at(1).toDouble() == 0.2 && zb.at(2).toDouble() == 0.3
                  && zb.at(3).toDouble() == 0.4,
              "vec4(0.1, 0.2, 0.3, 0.4) on a color-typed param with a 4-component default resolves to [0.1, 0.2, 0.3, 0.4]");
        check(diags(vec4ok).isEmpty(), "no diagnostics for a correct vec4() component count");

        const QJsonObject vec4bad = validateSrc(
            QStringLiteral("search synth\nremap(zone0_bounds: vec4(0.1, 0.2, 0.3)).write(o0)\nrender(o0)\n"));
        const QJsonArray vb = diags(vec4bad);
        check(vb.size() == 1 && vb.first().toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S002")
                  && vb.first().toObject().value(QStringLiteral("identifier")).toString() == QStringLiteral("vec4")
                  && vb.first().toObject().value(QStringLiteral("message")).toString()
                         == QStringLiteral("Argument out of range for 'zone0_bounds' in remap()"),
              "a wrong vec4() component count falls to the color resolver: S002, identifier 'vec4'");
        const QJsonArray zbKept = args(vec4bad, 0, 0).value(QStringLiteral("zone0_bounds")).toArray();
        check(zbKept.size() == 4 && zbKept.at(0).toDouble() == 0.0 && zbKept.at(1).toDouble() == 0.0
                  && zbKept.at(2).toDouble() == 1.0 && zbKept.at(3).toDouble() == 1.0,
              "the wrong vec4() count keeps the verbatim [0, 0, 1, 1] color default");

        const QJsonObject vec2onColor = validateSrc(
            QStringLiteral("search synth\nsolid(color: vec2(1, 2)).write(o0)\nrender(o0)\n"));
        const QJsonArray sc = diags(vec2onColor);
        check(sc.size() == 1 && sc.first().toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S002")
                  && sc.first().toObject().value(QStringLiteral("identifier")).toString() == QStringLiteral("vec2"),
              "vec2() on a color-typed param does NOT dispatch to the constructor resolver: S002 from the color resolver");
        const QJsonArray cKept = args(vec2onColor, 0, 0).value(QStringLiteral("color")).toArray();
        check(cKept.size() == 3 && cKept.at(0).toDouble() == 0.5 && cKept.at(1).toDouble() == 0.5 && cKept.at(2).toDouble() == 0.5,
              "vec2() on a color-typed param keeps the [0.5, 0.5, 0.5] default");

        // A non-Number argument inside the constructor takes the
        // constructor resolver's S002 branch: the diagnostic names the
        // argument node (identifier 'x' for the bare Ident), severity is
        // warning, and that component resolves to 0 (verified against the
        // oracle: vec4(0.1, x, 0.3, 0.4) -> [0.1, 0, 0.3, 0.4]).
        const QJsonObject vec4nonNum = validateSrc(
            QStringLiteral("search synth\nremap(zone0_bounds: vec4(0.1, x, 0.3, 0.4)).write(o0)\nrender(o0)\n"));
        const QJsonArray nn = diags(vec4nonNum);
        check(nn.size() == 1 && nn.first().toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S002")
                  && nn.first().toObject().value(QStringLiteral("severity")).toString() == QStringLiteral("warning")
                  && nn.first().toObject().value(QStringLiteral("identifier")).toString() == QStringLiteral("x")
                  && nn.first().toObject().value(QStringLiteral("message")).toString()
                         == QStringLiteral("Argument out of range for 'zone0_bounds' in remap()"),
              "a non-Number argument inside vec4() hits the constructor resolver's S002 branch (identifier 'x', warning)");
        const QJsonArray nnVal = args(vec4nonNum, 0, 0).value(QStringLiteral("zone0_bounds")).toArray();
        check(nnVal.size() == 4 && nnVal.at(0).toDouble() == 0.1 && nnVal.at(1).toDouble() == 0.0
                  && nnVal.at(2).toDouble() == 0.3 && nnVal.at(3).toDouble() == 0.4,
              "the non-Number component resolves to 0: vec4(0.1, x, 0.3, 0.4) -> [0.1, 0, 0.3, 0.4]");
    }

    // ==================================================================
    // boolean arg resolution
    // ==================================================================
    {
        const QJsonObject out = validateSrc(QStringLiteral("search synth\nnoise(wrap: false).write(o0)\nrender(o0)\n"));
        check(args(out, 0, 0).value(QStringLiteral("wrap")).toBool(true) == false, "wrap: false resolves to false");
        check(diags(out).isEmpty(), "no diagnostics for a valid boolean literal");
    }

    // ==================================================================
    // color arg resolution (hex literal -> RGBA array; T8's parser never
    // emits Color.hex, so this always goes through Color.value)
    // ==================================================================
    {
        const QJsonObject out = validateSrc(QStringLiteral("search synth\nsolid(color: #ff0000).write(o0)\nrender(o0)\n"));
        const QJsonArray c = args(out, 0, 0).value(QStringLiteral("color")).toArray();
        check(c.size() == 4 && c.at(0).toDouble() == 1.0 && c.at(1).toDouble() == 0.0 && c.at(2).toDouble() == 0.0 && c.at(3).toDouble() == 1.0,
              "#ff0000 resolves to color [1,0,0,1]");

        // A bare Number positional arg cannot satisfy a color-typed param
        // (solid's sole global is "color", not separate r/g/b) -- falls
        // back to the default with S002 (verified against the oracle).
        const QJsonObject positional = validateSrc(QStringLiteral("search synth\nsolid(0.1,0.2,0.3).write(o0)\nrender(o0)\n"));
        const QJsonArray pc = args(positional, 0, 0).value(QStringLiteral("color")).toArray();
        check(pc.size() == 3 && pc.at(0).toDouble() == 0.5 && pc.at(1).toDouble() == 0.5 && pc.at(2).toDouble() == 0.5,
              "solid(0.1,0.2,0.3): a bare Number can't satisfy the single color-typed param, falls back to default [0.5,0.5,0.5]");
        check(anyDiagCode(positional, QStringLiteral("S002")), "S002 pushed for the out-of-type positional color arg");
    }

    // ==================================================================
    // surface arg resolution: read() passthrough AND an inline nested
    // chain (a second effect call used directly as a surface argument,
    // flattened into its own temp step)
    // ==================================================================
    {
        const QJsonObject viaRead = validateSrc(QStringLiteral(
            "search mixer, synth\nnoise().blendMode(tex: read(o0), mode: hardLight, mix: 0.5).write(o1)\nrender(o1)\n"));
        check(step(viaRead, 0, 1).value(QStringLiteral("op")).toString() == QStringLiteral("mixer.blendMode"), "blendMode step present");
        const QJsonObject texArg = args(viaRead, 0, 1).value(QStringLiteral("blendTex")).toObject();
        check(texArg.value(QStringLiteral("kind")).toString() == QStringLiteral("output") && texArg.value(QStringLiteral("name")).toString() == QStringLiteral("o0"),
              "tex: read(o0) resolves to {kind:output,name:o0} (no extra chain step)");

        const QJsonObject inline_ = validateSrc(QStringLiteral(
            "search mixer, synth\nnoise().blendMode(tex: noise(seed: 2), mode: hardLight, mix: 0.5).write(o1)\nrender(o1)\n"));
        // chain: [0]=noise(), [1]=noise(seed:2) (flattened FIRST, since arg
        // resolution recurses via processChain before the blendMode step's
        // own temp index is allocated), [2]=blendMode, [3]=_write.
        check(step(inline_, 0, 0).value(QStringLiteral("chain")).isUndefined(), "sanity: step() indexes the flattened chain array directly");
        const QJsonArray chain = inline_.value(QStringLiteral("plans")).toArray().first().toObject().value(QStringLiteral("chain")).toArray();
        check(chain.size() == 4, "inline surface chain: noise() + noise(seed:2) + blendMode + _write == 4 steps");
        check(chain.at(1).toObject().value(QStringLiteral("op")).toString() == QStringLiteral("synth.noise")
                  && chain.at(1).toObject().value(QStringLiteral("args")).toObject().value(QStringLiteral("seed")).toDouble() == 2.0,
              "the inline noise(seed:2) becomes its OWN temp step, allocated before blendMode's");
        const QJsonObject blendStep = chain.at(2).toObject();
        check(blendStep.value(QStringLiteral("op")).toString() == QStringLiteral("mixer.blendMode"), "blendMode is temp index 2");
        const QJsonObject texObj = blendStep.value(QStringLiteral("args")).toObject().value(QStringLiteral("blendTex")).toObject();
        check(texObj.value(QStringLiteral("kind")).toString() == QStringLiteral("temp") && texObj.value(QStringLiteral("index")).toInt(-1) == 1,
              "tex: noise(seed:2) resolves to {kind:temp,index:1} (points at the inline chain's own step)");
    }

    // ==================================================================
    // search-order resolution: a bare call resolves to the FIRST
    // namespace (in program order) that registers it
    // ==================================================================
    {
        nm::EffectRegistry collision;
        for (const QByteArray& ns : {QByteArray("synth"), QByteArray("filter")}) {
            collision.registerEffectJson(R"({"namespace":")" + ns + R"(","func":"shared","globals":{},"passes":[]})");
        }
        auto resolveFirst = [&](const QString& order) {
            const QString src = QStringLiteral("search %1\nshared().write(o0)\nrender(o0)\n").arg(order);
            const auto out = nm::validate(nm::parseKeepingPrivateKeys(nm::lex(src)), collision);
            return step(out, 0, 0).value(QStringLiteral("op")).toString();
        };
        check(resolveFirst(QStringLiteral("synth, filter")) == QStringLiteral("synth.shared"), "first namespace wins");
        check(resolveFirst(QStringLiteral("filter, synth")) == QStringLiteral("filter.shared"), "reversing search order changes resolution");
    }

    // ==================================================================
    // Explicit from() resolution identifies the starter both directly
    // and after substitution in a let binding.
    // ==================================================================
    {
        const QJsonObject bare = validateSrc(QStringLiteral("search synth\nsolid(0.1,0.2,0.3)\n"));
        check(!anyDiagCode(bare, QStringLiteral("S006")), "a bare starter call with no write() does NOT produce S006 (reference bug-for-bug)");
        check(anyDiagCode(bare, QStringLiteral("S001")), "...it produces S001 'Chain must have explicit write()...' instead");

        const QJsonObject viaFromStmt = validateSrc(QStringLiteral("search filter\nfrom(synth, solid()).noise()\nrender(o0)\n"));
        check(anyDiagCode(viaFromStmt, QStringLiteral("S006")),
              "a STATEMENT-level chain starting with a from()-resolved starter DOES produce S006 "
              "(compileChainStatement checks the raw, un-substituted chain)");

        const QJsonObject viaFromLet = validateSrc(QStringLiteral("search filter\nlet x = from(synth, solid()).noise()\nrender(o0)\n"));
        check(anyDiagCode(viaFromLet, QStringLiteral("S006")),
              "substitution preserves the namespace of a from()-resolved starter inside let");
    }

    // ==================================================================
    // diagnostic shape: location is {line, column}; nodeId is
    // present (possibly null) ONLY for a Subchain-triggered diagnostic
    // ==================================================================
    {
        const QJsonObject out = validateSrc(
            QStringLiteral("search filter\nbogus().subchain(){.solid()}.write(o0)\n"));
        const QJsonArray ds = diags(out);
        check(ds.size() == 3, "bogus().subchain(){...}.write(o0): 3 diagnostics (unknown effect, subchain-no-input, write-no-input)");
        bool foundSubchainDiag = false, foundWriteDiag = false;
        for (const QJsonValue& dv : ds) {
            const QJsonObject d = dv.toObject();
            if (d.value(QStringLiteral("code")).toString() == QStringLiteral("S005")
                && d.value(QStringLiteral("identifier")).toString() == QStringLiteral("[Subchain]")) {
                foundSubchainDiag = true;
                check(d.contains(QStringLiteral("nodeId")) && d.value(QStringLiteral("nodeId")).isNull(),
                      "Subchain-triggered diagnostic has nodeId:null present (Subchain nodes carry a literal 'id' field)");
                check(d.value(QStringLiteral("location")).toObject().value(QStringLiteral("line")).toInt() == 2
                          && d.value(QStringLiteral("location")).toObject().value(QStringLiteral("column")).toInt() == 9,
                      "Subchain location preserves line 2, column 9 (preserving source column from loc)");
            }
            if (d.value(QStringLiteral("code")).toString() == QStringLiteral("S005")
                && d.value(QStringLiteral("identifier")).toString() == QStringLiteral("[Write]")) {
                foundWriteDiag = true;
                check(!d.contains(QStringLiteral("nodeId")), "Write-triggered diagnostic has NO nodeId key at all (Write nodes have no 'id' field)");
                check(d.value(QStringLiteral("location")).toObject().value(QStringLiteral("line")).toInt() == 2
                          && d.value(QStringLiteral("location")).toObject().value(QStringLiteral("column")).toInt() == 30,
                      "Write location preserves line 2, column 30 (preserving source column from loc)");
            }
        }
        check(foundSubchainDiag && foundWriteDiag, "both the subchain-no-input and write-no-input diagnostics were found");
    }

    // ==================================================================
    // column coordinate precedence and fallback (upstream e5bd2013)
    // ==================================================================
    {
        auto makeAstWithLoc = [](const QJsonObject& loc, bool includeLoc) {
            QJsonObject ast;
            QJsonObject nsObj;
            QJsonArray searchOrder;
            searchOrder.append(QStringLiteral("synth"));
            nsObj.insert(QStringLiteral("searchOrder"), searchOrder);
            ast.insert(QStringLiteral("namespace"), nsObj);

            QJsonArray plans;
            QJsonObject stmt;
            QJsonArray chain;
            QJsonObject writeNode;
            writeNode.insert(QStringLiteral("type"), nm::NodeKind::Write);
            QJsonObject surf;
            surf.insert(QStringLiteral("type"), nm::NodeKind::OutputRef);
            surf.insert(QStringLiteral("name"), QStringLiteral("o0"));
            writeNode.insert(QStringLiteral("surface"), surf);
            if (includeLoc) {
                writeNode.insert(QStringLiteral("loc"), loc);
            }
            chain.append(writeNode);
            stmt.insert(QStringLiteral("chain"), chain);
            plans.append(stmt);
            ast.insert(QStringLiteral("plans"), plans);
            return ast;
        };

        // loc with explicit column
        QJsonObject loc1;
        loc1.insert(QStringLiteral("line"), 4);
        loc1.insert(QStringLiteral("column"), 12);
        const QJsonObject out1 = nm::validate(makeAstWithLoc(loc1, true), registry());
        const QJsonArray ds1 = diags(out1);
        check(ds1.size() == 1, "AST Write node with loc.column produces 1 diagnostic");
        check(ds1.first().toObject().value(QStringLiteral("location")).toObject().value(QStringLiteral("line")).toInt() == 4
                  && ds1.first().toObject().value(QStringLiteral("location")).toObject().value(QStringLiteral("column")).toInt() == 12,
              "diagnostic preserves loc.column coordinate");

        // loc with column and col: column takes precedence
        QJsonObject loc2;
        loc2.insert(QStringLiteral("line"), 7);
        loc2.insert(QStringLiteral("column"), 15);
        loc2.insert(QStringLiteral("col"), 99);
        const QJsonObject out2 = nm::validate(makeAstWithLoc(loc2, true), registry());
        const QJsonArray ds2 = diags(out2);
        check(ds2.first().toObject().value(QStringLiteral("location")).toObject().value(QStringLiteral("column")).toInt() == 15,
              "diagnostic prefers loc.column over loc.col fallback");

        // loc with col only: falls back to col
        QJsonObject locFallback;
        locFallback.insert(QStringLiteral("line"), 5);
        locFallback.insert(QStringLiteral("col"), 42);
        const QJsonObject outFallback = nm::validate(makeAstWithLoc(locFallback, true), registry());
        const QJsonArray dsFallback = diags(outFallback);
        check(dsFallback.first().toObject().value(QStringLiteral("location")).toObject().value(QStringLiteral("column")).toInt() == 42,
              "diagnostic falls back to loc.col when loc.column is absent");

        // unlocated node: no location object
        const QJsonObject out3 = nm::validate(makeAstWithLoc(QJsonObject(), false), registry());
        const QJsonArray ds3 = diags(out3);
        check(ds3.size() == 1, "unlocated AST node produces 1 diagnostic");
        check(!ds3.first().toObject().contains(QStringLiteral("location")),
              "unlocated AST node produces diagnostic without location object");
    }

    // ==================================================================
    // Func (`() => expr`) values: the reference compiles the body with
    // `new Function('state', `with(state){ return ${src}; }`)`. Accepted
    // bodies compile to {min, max} (numeric) or {} (boolean, condition);
    // rejected ones push S001 and keep the default (oracle-gated by
    // parity/corpus/func_*.dsl). Body verdicts here were checked in V8.
    // ==================================================================
    {
        const QJsonObject valid = validateSrc(QStringLiteral(
            "search synth\nnoise(octaves: () => Math.sin(time) * 4, wrap: () => frame > 3).write(o0)\nrender(o0)\n"));
        check(diags(valid).isEmpty(), "valid Func bodies: no diagnostics");
        check(args(valid, 0, 0).value(QStringLiteral("octaves")).toObject()
                  == QJsonObject{{QStringLiteral("min"), 1}, {QStringLiteral("max"), 8},
                                 {QStringLiteral("_ast"), valid.value(QStringLiteral("plans")).toArray().first().toObject()
                                       .value(QStringLiteral("chain")).toArray().first().toObject()
                                       .value(QStringLiteral("rawKwargs")).toObject().value(QStringLiteral("octaves"))}},
              "valid numeric Func -> {min, max, _ast} (reference {fn, min, max, _ast}; _ast is the Func node itself)");
        check(args(valid, 0, 0).value(QStringLiteral("wrap")).toObject()
                  == QJsonObject{{QStringLiteral("_ast"), valid.value(QStringLiteral("plans")).toArray().first().toObject()
                                       .value(QStringLiteral("chain")).toArray().first().toObject()
                                       .value(QStringLiteral("rawKwargs")).toObject().value(QStringLiteral("wrap"))}},
              "valid boolean Func -> {_ast} (reference {fn, _ast}; the JSON round-trip drops the closure, keeps _ast)");

        const QJsonObject invalid = validateSrc(QStringLiteral(
            "search synth\nnoise(octaves: () => time +, wrap: () => time // note\n).write(o0)\nrender(o0)\n"));
        const QJsonArray ds = diags(invalid);
        check(ds.size() == 2 && ds.at(0).toObject().value(QStringLiteral("message")).toString()
                                    == QStringLiteral("Invalid function for 'octaves': 'time +'"),
              "invalid numeric Func -> S001 \"Invalid function for 'octaves': 'time +'\"");
        check(args(invalid, 0, 0).value(QStringLiteral("octaves")).toDouble() == 2.0
                  && args(invalid, 0, 0).value(QStringLiteral("wrap")) == QJsonValue(true),
              "invalid Func keeps the defaults (octaves 2, wrap true)");
        check(ds.size() == 2 && ds.at(1).toObject().value(QStringLiteral("identifier")).toString()
                                    == QStringLiteral("{time // note}"),
              "a trailing // comment joins the body and swallows the reference's `; }`: S001");

        const QJsonObject cond = validateSrc(QStringLiteral(
            "search synth\nif (() => time > 1) {\n  noise().write(o0)\n} elif (() => time >) {\n}\n"));
        const QJsonObject branch = cond.value(QStringLiteral("plans")).toArray().first().toObject();
        check(branch.value(QStringLiteral("cond")) == QJsonValue(QJsonObject()),
              "valid Func condition -> {} (reference {fn})");
        check(branch.value(QStringLiteral("elif")).toArray().first().toObject().value(QStringLiteral("cond")) == QJsonValue(false)
                  && diags(cond).size() == 1
                  && diags(cond).first().toObject().value(QStringLiteral("message")).toString()
                         == QStringLiteral("Invalid function expression: 'time >'"),
              "invalid Func condition -> false and S001 \"Invalid function expression\"");

        bool threw = false;
        try {
            validateSrc(QStringLiteral("search synth\nnoise(octaves: () => ") + QString(200, QLatin1Char('('))
                        + QStringLiteral("1") + QString(200, QLatin1Char(')')) + QStringLiteral(").write(o0)\n"));
        } catch (const nm::UnsupportedDsl&) {
            threw = true;
        }
        check(threw, "a Func body nested deeper than the checker follows -> UnsupportedDsl");
    }

    // Control flow compiles to the reference's Branch/Break/Continue/Return
    // plan entries (oracle-gated by parity/corpus/control_flow_*.dsl).
    {
        const QJsonObject out = validateSrc(QStringLiteral(
            "search synth\nlet depth = 4\nnoise().write(o0)\n"
            "if (depth) {\n  noise().write(o1)\n  break\n} elif (time) {\n  continue\n} elif (bogus) {\n} else {\n  solid().write(o2)\n  return 5\n}\n"
            "if (0 / 0) {} elif (foo.bar) {}\nreturn\nrender(o0)\n"));
        const QJsonArray plans = out.value(QStringLiteral("plans")).toArray();
        check(plans.size() == 4, "control flow: 4 plans (chain, Branch, Branch, Return)");
        const QJsonObject branch = plans.at(1).toObject();
        check(branch.value(QStringLiteral("type")).toString() == QStringLiteral("Branch")
                  && branch.value(QStringLiteral("cond")) == QJsonValue(true),
              "if (depth): Branch whose cond is true (let-bound Number 4)");
        const QJsonArray thenBranch = branch.value(QStringLiteral("then")).toArray();
        check(thenBranch.size() == 2 && thenBranch.at(0).toObject().value(QStringLiteral("final")).toInt() == 3
                  && thenBranch.at(1).toObject().value(QStringLiteral("type")).toString() == QStringLiteral("Break"),
              "then block: a chain plan continuing the shared temp counter, then Break");
        const QJsonArray elif = branch.value(QStringLiteral("elif")).toArray();
        check(elif.size() == 2 && elif.at(0).toObject().value(QStringLiteral("cond")) == QJsonValue(QJsonObject())
                  && elif.at(1).toObject().value(QStringLiteral("cond")) == QJsonValue(false),
              "elif (time) -> {} (reference {fn}); elif (bogus) -> false");
        const QJsonArray elseBranch = branch.value(QStringLiteral("else")).toArray();
        check(elseBranch.size() == 2 && elseBranch.at(1).toObject().value(QStringLiteral("value")).toObject()
                                             .value(QStringLiteral("value")).toDouble() == 5.0,
              "else block: chain plan, then Return with a Number value");
        const QJsonObject second = plans.at(2).toObject();
        check(second.value(QStringLiteral("cond")) == QJsonValue(false)
                  && second.value(QStringLiteral("else")).toArray().isEmpty(),
              "if (0 / 0): the clone turns NaN into null, so cond is false; no else -> []");
        check(plans.at(3).toObject() == QJsonObject{{QStringLiteral("type"), QStringLiteral("Return")}},
              "bare return -> {type: Return}");
        const QJsonArray ds = diags(out);
        check(ds.size() == 2 && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003")
                  && ds.at(1).toObject().value(QStringLiteral("message")).toString() == QStringLiteral("Unknown enum path: 'foo.bar'"),
              "diagnostics: S003 for bogus, S001 'Unknown enum path' for foo.bar, in evaluation order");

        // Reference 4d05e186 (GAP-010): a let inside a block compiles instead
        // of throwing a TypeError. It stays in the block as the parser node
        // and applies to the rest of that block only (k/e probes).
        {
            const QJsonObject letInBlock = validateSrc(QStringLiteral("search synth\nif (1) {\n  let x = 1\n}\n"));
            check(diags(letInBlock).isEmpty(), "let inside a block: no diagnostics");
            const QJsonArray letPlans = letInBlock.value(QStringLiteral("plans")).toArray();
            check(letPlans.size() == 1
                      && letPlans.at(0).toObject().value(QStringLiteral("type")).toString() == QStringLiteral("Branch"),
                  "let inside a block compiles to the Branch plan");
            const QJsonArray thenNodes = letPlans.at(0).toObject().value(QStringLiteral("then")).toArray();
            check(thenNodes.size() == 1
                      && thenNodes.at(0).toObject().value(QStringLiteral("type")).toString() == QStringLiteral("VarAssign")
                      && thenNodes.at(0).toObject().value(QStringLiteral("name")).toString() == QStringLiteral("x")
                      && thenNodes.at(0).toObject().value(QStringLiteral("expr")).toObject().value(QStringLiteral("value")).toDouble() == 1.0,
                  "block let is kept as the parsed VarAssign node in the block");
        }
        {
            const QJsonObject blockScope = validateSrc(QStringLiteral(
                "search synth\nif (1) { let x = 2\nnoise(speed: x).write(o0) }\nrender(o0)\n"));
            check(diags(blockScope).isEmpty(), "a block chain reads the block's own let");
            const QJsonArray thenNodes = blockScope.value(QStringLiteral("plans")).toArray()
                                             .at(0).toObject().value(QStringLiteral("then")).toArray();
            const double blockSpeed = thenNodes.at(1).toObject().value(QStringLiteral("chain")).toArray()
                                          .at(0).toObject().value(QStringLiteral("args")).toObject()
                                          .value(QStringLiteral("speed")).toObject().value(QStringLiteral("value")).toDouble();
            check(blockSpeed == 2.0, "block chain resolves the block let (speed 2 with _varRef)");
        }
        // Block shadowing + restoration (l/m probes): a block let shadows a
        // top-level symbol for the rest of that block only; afterwards the
        // previous symbol returns (l) or the name is unassigned again (m).
        {
            const QJsonObject shadow = validateSrc(QStringLiteral(
                "search synth\nlet x = 1\nnoise(speed: x).write(o0)\n"
                "if (0) { let x = 9\nnoise(speed: x).write(o2) }\nnoise(speed: x).write(o1)\nrender(o0)\n"));
            check(diags(shadow).isEmpty(), "block shadowing: no diagnostics");
            const QJsonArray shadowPlans = shadow.value(QStringLiteral("plans")).toArray();
            check(shadowPlans.size() == 3, "block shadowing: 3 plans (chain, Branch, chain)");
            const double afterSpeed = shadowPlans.at(2).toObject().value(QStringLiteral("chain")).toArray()
                                          .at(0).toObject().value(QStringLiteral("args")).toObject()
                                          .value(QStringLiteral("speed")).toObject().value(QStringLiteral("value")).toDouble();
            check(afterSpeed == 1.0, "after the block, the shadowed top-level let is restored (speed 1)");
        }
        {
            const QJsonObject unshadowed = validateSrc(QStringLiteral(
                "search synth\nif (0) { let x = 9\nnoise(speed: x).write(o2) }\nnoise(speed: x).write(o1)\nrender(o0)\n"));
            const QJsonArray unshadowedDiags = diags(unshadowed);
            check(unshadowedDiags.size() == 1 && unshadowedDiags.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003")
                      && !unshadowedDiags.at(0).toObject().contains(QStringLiteral("location")),
                  "a block let does not leak: the name is unassigned again after the block (S003, no location)");
        }
    }

    // Bare state values (time/frame/...) compile to the values the reference
    // graph JSON carries: its `{fn}` closures are never called and do not
    // serialize (oracle-gated by parity/corpus/state_values.dsl).
    {
        const QJsonObject boolean = validateSrc(QStringLiteral("search synth\nnoise(wrap: time).write(o0)\nrender(o0)\n"));
        check(args(boolean, 0, 0).value(QStringLiteral("wrap")) == QJsonValue(QJsonObject()),
              "state-value boolean param compiles to {} (reference {fn})");
        const QJsonObject member = validateSrc(QStringLiteral("search synth\nosc2d(oscType: time).write(o0)\nrender(o0)\n"));
        check(args(member, 0, 0).value(QStringLiteral("oscType")) == QJsonValue(QJsonObject()),
              "state-value member param compiles to {} (reference {fn})");
        const QJsonObject numeric = validateSrc(QStringLiteral("search synth\nnoise(octaves: frame).write(o0)\nrender(o0)\n"));
        const QJsonObject octaves = args(numeric, 0, 0).value(QStringLiteral("octaves")).toObject();
        check(octaves.value(QStringLiteral("min")).toDouble() == 1.0 && octaves.value(QStringLiteral("max")).toDouble() == 8.0
                  && octaves.value(QStringLiteral("_ast")).toObject().value(QStringLiteral("name")).toString() == QStringLiteral("frame"),
              "state-value numeric param compiles to {min, max, _ast} (reference {fn, min, max, _ast})");
    }

    // Oscillator (osc()) is explicitly NOT in the UnsupportedDsl set --
    // its descriptor is compiled for deterministic runtime evaluation.
    {
        const QJsonObject out = validateSrc(
            QStringLiteral("search synth\nnoise(scaleX: osc(min: 10, max: 90, speed: 2)).write(o0)\nrender(o0)\n"));
        const QJsonObject osc = args(out, 0, 0).value(QStringLiteral("scaleX")).toObject();
        check(osc.value(QStringLiteral("type")).toString() == QStringLiteral("Oscillator") && osc.value(QStringLiteral("oscType")).toDouble() == 0.0
                  && osc.value(QStringLiteral("min")).toDouble() == 1.0 && osc.value(QStringLiteral("max")).toDouble() == 1.0
                  && osc.value(QStringLiteral("speed")).toDouble() == 2.0,
              "osc(min:10,max:90,speed:2) resolves fully (NOT UnsupportedDsl); min/max clamp into 0..1 (both -> 1)");
        check(osc.value(QStringLiteral("_ast")).isObject(), "the resolved Oscillator value embeds its _ast subtree");
    }

    // ==================================================================
    // _varRef propagation: a let-bound variable used as a numeric arg
    // wraps the clamped value in {_varRef,value}; used as an Oscillator
    // source, the marker appears BOTH at the value's top level AND nested
    // inside its _ast copy (verified against the oracle).
    // ==================================================================
    {
        const QJsonObject out = validateSrc(QStringLiteral("search synth\nlet n = 33\nnoise(octaves: n).write(o0)\nrender(o0)\n"));
        const QJsonObject wrapped = args(out, 0, 0).value(QStringLiteral("octaves")).toObject();
        check(wrapped.value(QStringLiteral("_varRef")).toString() == QStringLiteral("n") && wrapped.value(QStringLiteral("value")).toDouble() == 8.0,
              "let n = 33; noise(octaves: n) -> {_varRef:'n', value:8} (clamped)");

        const QJsonObject viaOsc = validateSrc(
            QStringLiteral("search synth\nlet o = osc(min: 0.2, max: 0.8)\nnoise(scaleX: o).write(o0)\nrender(o0)\n"));
        const QJsonObject oscVal = args(viaOsc, 0, 0).value(QStringLiteral("scaleX")).toObject();
        check(oscVal.value(QStringLiteral("_varRef")).toString() == QStringLiteral("o"), "_varRef present at the Oscillator value's top level");
        check(oscVal.value(QStringLiteral("_ast")).toObject().value(QStringLiteral("_varRef")).toString() == QStringLiteral("o"),
              "_varRef is ALSO present nested inside _ast (same underlying node object in the reference)");
    }

    // ==================================================================
    // Nested automation descriptors: numeric fields may themselves be
    // oscillator/MIDI/audio sources; enum/string selector fields may not.
    // ==================================================================
    {
        const QJsonObject out = validateSrc(QStringLiteral(
            "search synth\n"
            "let rate = osc(type: oscKind.sine, min: 0.25, max: 0.75)\n"
            "let carrier = osc(type: oscKind.saw, speed: rate)\n"
            "noise(scaleX: carrier).write(o0)\nrender(o0)\n"));
        const QJsonObject carrier = args(out, 0, 0).value(QStringLiteral("scaleX")).toObject();
        const QJsonObject rate = carrier.value(QStringLiteral("speed")).toObject();
        check(diags(out).isEmpty(), "nested oscillator compiles without diagnostics");
        check(carrier.value(QStringLiteral("type")).toString() == QStringLiteral("Oscillator")
                  && rate.value(QStringLiteral("type")).toString() == QStringLiteral("Oscillator"),
              "oscillator speed preserves its nested automation descriptor");
        check(rate.value(QStringLiteral("_varRef")).toString() == QStringLiteral("rate"),
              "nested automation preserves the referenced variable name");
    }

    {
        const QJsonObject out = validateSrc(QStringLiteral(
            "search synth\n"
            "let movement = midi(channel: 1, name: \"Controller\", id: \"port-a\")\n"
            "let gate = audio(band: audioBand.vol, min: movement, channel: 2, "
            "name: \"Interface\", id: \"device-b\")\n"
            "noise(scaleX: gate).write(o0)\nrender(o0)\n"));
        const QJsonObject audio = args(out, 0, 0).value(QStringLiteral("scaleX")).toObject();
        check(diags(out).isEmpty(), "nested selected MIDI/audio descriptors compile without diagnostics");
        check(audio.value(QStringLiteral("type")).toString() == QStringLiteral("Audio")
                  && audio.value(QStringLiteral("min")).toObject().value(QStringLiteral("type")).toString()
                         == QStringLiteral("Midi"),
              "audio numeric bounds preserve a nested MIDI source");
        check(audio.value(QStringLiteral("name")).toString() == QStringLiteral("Interface")
                  && audio.value(QStringLiteral("id")).toString() == QStringLiteral("device-b")
                  && audio.value(QStringLiteral("channel")).toInt() == 2,
              "compiled audio descriptor preserves its selected-device identity");
    }

    {
        const QJsonObject invalidBand = validateSrc(QStringLiteral(
            "search synth\nlet movement = midi(channel: 1)\n"
            "noise(scaleX: audio(band: movement)).write(o0)\nrender(o0)\n"));
        check(anyDiagCode(invalidBand, QStringLiteral("S002")),
              "automation remains invalid for literal-only audio band");

        const QJsonObject invalidMin = validateSrc(QStringLiteral(
            "search synth\nnoise(scaleX: audio(band: audioBand.vol, min: \"bad\"))"
            ".write(o0)\nrender(o0)\n"));
        const QJsonObject audio = args(invalidMin, 0, 0).value(QStringLiteral("scaleX")).toObject();
        check(anyDiagCode(invalidMin, QStringLiteral("S001"))
                  && audio.value(QStringLiteral("_invalid")).toBool(),
              "invalid audio numeric fields diagnose and mark the descriptor invalid");
    }

    {
        const QJsonObject cycle = validateSrc(QStringLiteral(
            "search synth\n"
            "let first = osc(type: oscKind.sine, speed: second)\n"
            "let second = osc(type: oscKind.tri, speed: first)\n"
            "noise(scaleX: first).write(o0)\nrender(o0)\n"));
        bool foundCycle = false;
        for (const QJsonValue& diagnostic : diags(cycle)) {
            if (diagnostic.toObject().value(QStringLiteral("message")).toString().contains(
                    QStringLiteral("Automation cycle detected"))) {
                foundCycle = true;
            }
        }
        check(foundCycle, "automation reference cycle produces a diagnostic instead of recursing");
    }

    {
        const QJsonObject tooDeep = validateSrc(QStringLiteral(
            "search synth\n"
            "let rate9 = osc(type: oscKind.sine)\n"
            "let rate8 = osc(type: oscKind.sine, speed: rate9)\n"
            "let rate7 = osc(type: oscKind.sine, speed: rate8)\n"
            "let rate6 = osc(type: oscKind.sine, speed: rate7)\n"
            "let rate5 = osc(type: oscKind.sine, speed: rate6)\n"
            "let rate4 = osc(type: oscKind.sine, speed: rate5)\n"
            "let rate3 = osc(type: oscKind.sine, speed: rate4)\n"
            "let rate2 = osc(type: oscKind.sine, speed: rate3)\n"
            "let rate1 = osc(type: oscKind.sine, speed: rate2)\n"
            "let carrier = osc(type: oscKind.saw, speed: rate1)\n"
            "noise(scaleX: carrier).write(o0)\nrender(o0)\n"));
        bool foundDepth = false;
        for (const QJsonValue& diagnostic : diags(tooDeep)) {
            if (diagnostic.toObject().value(QStringLiteral("message")).toString().contains(
                    QStringLiteral("maximum depth of 8"))) {
                foundDepth = true;
            }
        }
        check(foundDepth, "automation nesting beyond eight levels produces the reference diagnostic");
    }

    // ==================================================================
    // vars / searchNamespaces / render pass through in the top-level shape
    // ==================================================================
    {
        const QJsonObject out = validateSrc(QStringLiteral("search synth\nlet n = 33\nnoise(octaves: n).write(o0)\nrender(o0)\n"));
        check(out.value(QStringLiteral("render")).toString() == QStringLiteral("o0"), "render name passes through");
        check(out.value(QStringLiteral("searchNamespaces")).toArray().size() == 1
                  && out.value(QStringLiteral("searchNamespaces")).toArray().first().toString() == QStringLiteral("synth"),
              "searchNamespaces echoes the program's search order");
        const QJsonArray vars = out.value(QStringLiteral("vars")).toArray();
        check(vars.size() == 1 && vars.first().toObject().value(QStringLiteral("name")).toString() == QStringLiteral("n"),
              "vars carries the original (unresolved) var declarations");

        const QJsonObject noVars = validateSrc(QStringLiteral("search synth\nnoise().write(o0)\nrender(o0)\n"));
        check(noVars.value(QStringLiteral("vars")).toArray().isEmpty(), "vars is [] (present, empty) when the program has no `let` bindings");
    }

    {
        try {
            const QStringList modes{"cc", "cc14", "nrpn", "pitchBend", "pressure", "polyPressure"};
            for (int i = 0; i < modes.size(); ++i) {
                const auto out = validateSrc(QStringLiteral("search synth\nnoise(scaleX: midi(1, midiMode.%1, nrpn: 42)).write(o0)\nrender(o0)\n").arg(modes.at(i)));
                const auto midi = args(out, 0, 0).value("scaleX").toObject();
                check(diags(out).isEmpty() && midi.value("mode").toInt() == i + 5,
                      "expression MIDI mode compiles to its canonical number");
            }
            const auto zone = validateSrc(QStringLiteral("search synth\nnoise(scaleX: midi(zone: midiZone.upper, members: 3, mode: midiMode.pressure)).write(o0)\nrender(o0)\n"));
            const auto midi = args(zone, 0, 0).value("scaleX").toObject();
            check(diags(zone).isEmpty() && midi.value("zone").toInt() == 1 && !midi.contains("channel"),
                  "MPE zone compiles without an implicit channel");
            for (const QString& expression : {QStringLiteral("midi(17, midiMode.cc)"), QStringLiteral("midi(1, midiMode.cc14, cc: 32)"), QStringLiteral("midi(1, midiMode.nrpn)"), QStringLiteral("midi(zone: midiZone.lower, members: 0)")}) {
                const auto invalid = validateSrc(QStringLiteral("search synth\nnoise(scaleX: %1).write(o0)\nrender(o0)\n").arg(expression));
                check(!diags(invalid).isEmpty() && args(invalid, 0, 0).value("scaleX").toObject().value("_invalid").toBool(),
                      "invalid static MIDI selectors fail closed");
            }
            const QStringList noteModes{"noteChange", "gateNote", "gateVelocity", "triggerNote", "velocity"};
            for (const QString& m : noteModes) {
                for (int ch : {1, 16}) {
                    const auto valid = validateSrc(QStringLiteral("search synth\nnoise(scaleX: midi(%1, midiMode.%2)).write(o0)\nrender(o0)\n").arg(ch).arg(m));
                    const auto validMidi = args(valid, 0, 0).value("scaleX").toObject();
                    check(diags(valid).isEmpty() && validMidi.value("channel").toInt() == ch && !validMidi.value("_invalid").toBool(),
                          "legacy note mode accepts static channel within 1..16");
                }
                for (const QString& badCh : {QStringLiteral("0"), QStringLiteral("17"), QStringLiteral("1.5"), QStringLiteral("true")}) {
                    const auto invalid = validateSrc(QStringLiteral("search synth\nnoise(scaleX: midi(%1, midiMode.%2)).write(o0)\nrender(o0)\n").arg(badCh).arg(m));
                    check(!diags(invalid).isEmpty() && args(invalid, 0, 0).value("scaleX").toObject().value("_invalid").toBool(),
                          "legacy note mode rejects non-integer or out-of-range static channel");
                }
            }
            const auto audio = validateSrc(QStringLiteral("search synth\nnoise(scaleX: audio(audioBand.raw, channel: 32)).write(o0)\nrender(o0)\n"));
            check(diags(audio).isEmpty() && args(audio, 0, 0).value("scaleX").toObject().value("channel").toInt() == 32,
                  "default-device audio accepts its highest supported channel");
            const auto badAudio = validateSrc(QStringLiteral("search synth\nnoise(scaleX: audio(audioBand.raw, channel: 33)).write(o0)\nrender(o0)\n"));
            check(args(badAudio, 0, 0).value("scaleX").toObject().value("_invalid").toBool(),
                  "audio rejects channels above 32");
        } catch (const std::exception&) {
            check(false, "new MIDI and audio selectors parse successfully");
        }
    }

    {
        const QJsonObject out = validateSrc(QStringLiteral(
            "search synth, filter\nlet eff = rotate(1, 0.1)\nnoise().eff().write(o0)\nrender(o0)\n"));
        check(diags(out).isEmpty(), "chained variable alias: no validator diagnostics");
        const QJsonArray plans = out.value(QStringLiteral("plans")).toArray();
        check(plans.size() == 1, "chained variable alias: exactly 1 plan");
        if (!plans.isEmpty()) {
            const QJsonArray chain = plans.first().toObject().value(QStringLiteral("chain")).toArray();
            check(chain.size() == 3, "chained variable alias: plan chain has exactly 3 steps");
            if (chain.size() >= 3) {
                check(chain.at(0).toObject().value(QStringLiteral("op")).toString() == QStringLiteral("synth.noise"),
                      "chained variable alias: step 0 is synth.noise");
                check(chain.at(1).toObject().value(QStringLiteral("op")).toString() == QStringLiteral("filter.rotate"),
                      "chained variable alias: step 1 is filter.rotate");
                check(chain.at(2).toObject().value(QStringLiteral("op")).toString() == QStringLiteral("_write"),
                      "chained variable alias: step 2 is terminal _write");
            }
        }
    }

    // Member paths walk own properties like the reference's
    // hasOwnProperty check: arrays and strings expose `length` (oracle-gated
    // by parity/corpus/member_own_properties.dsl).
    {
        const QJsonObject out = validateSrc(QStringLiteral(
            "search synth\nlet n = noise(3)\nlet c = #ff8800\nlet label = n.name\n"
            "noise(octaves: c.value.length, seed: label.length, scaleX: n.args.length).write(o0)\nrender(o0)\n"));
        check(diags(out).isEmpty(), "member own properties: no diagnostics");
        check(args(out, 0, 0).value(QStringLiteral("octaves")).toDouble() == 4.0,
              "array length: c.value.length resolves to 4");
        check(args(out, 0, 0).value(QStringLiteral("seed")).toDouble() == 5.0,
              "string length: label.length resolves to 5 (\"noise\")");
        check(args(out, 0, 0).value(QStringLiteral("scaleX")).toDouble() == 1.0,
              "array length: n.args.length resolves to 1");
        const QJsonObject missing = validateSrc(QStringLiteral(
            "search synth\nlet c = #ff8800\nnoise(octaves: c.value.size).write(o0)\nrender(o0)\n"));
        check(diags(missing).size() == 1 && diags(missing).first().toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S001"),
              "an array has no own `size`: S001, as before");
    }

    // Subchain argument reports surfaced by validate()
    {
        const QJsonObject out = validateSrc(QStringLiteral(
            "search synth\nnoise().subchain(nme: \"typo\", name: \"ok\") {\n.bloom()\n}.write(o0)\nrender(o0)\n"));
        const QJsonArray ds = diags(out);
        bool foundP008 = false;
        for (const QJsonValue& dv : ds) {
            const QJsonObject d = dv.toObject();
            if (d.value(QStringLiteral("code")).toString() == QStringLiteral("P008")) {
                foundP008 = true;
                check(d.value(QStringLiteral("severity")).toString() == QStringLiteral("warning"), "surfaced P008 severity is warning");
                check(d.contains(QStringLiteral("nodeId")), "surfaced P008 contains nodeId");
                check(d.value(QStringLiteral("nodeId")).isNull(), "surfaced P008 nodeId is null");
                check(d.value(QStringLiteral("message")).toString().contains(QStringLiteral("nme")), "surfaced P008 message mentions 'nme'");
                check(d.contains(QStringLiteral("location")), "surfaced P008 contains location");
                const QJsonObject loc = d.value(QStringLiteral("location")).toObject();
                check(loc.value(QStringLiteral("line")).toInt() == 2, "surfaced P008 location line is 2");
            }
        }
        check(foundP008, "validate() surfaces P008 diagnostic from Subchain node");

        // Strict compile rejects unknown subchain key through compileGraphJson
        {
            QJsonObject opts;
            opts.insert(QStringLiteral("subchainArguments"), QStringLiteral("strict"));
            bool caught = false;
            try {
                nm::compileGraphJson(QStringLiteral("search synth\nnoise().subchain(nme: \"typo\") {\n.bloom()\n}.write(o0)\nrender(o0)\n"), registry(), opts);
            } catch (const nm::DslSyntaxError& err) {
                caught = true;
                check(err.diagnostic().value(QStringLiteral("code")).toString() == QStringLiteral("P008"),
                      "compileGraphJson strict unknown key emits P008");
            }
            check(caught, "compileGraphJson in strict mode throws for unknown subchain key");
        }
    }

    // ==================================================================
    // Reference 9cc041d0 (GAP-011): statement-order let declaration.
    // A chain sees only the lets written before it, and the latest
    // assignment of a name wins. A chain that reads a variable before any
    // let assigns it gets S003 at the identifier, with the identifier's
    // source position, and other diagnostics for that identifier node are
    // not added. (h/a/j/g/c/n probes against the live oracle.)
    // ==================================================================
    {
        // h: a chain reads x before the only `let x` -> one S003 WITH location.
        const QJsonObject h = validateSrc(QStringLiteral(
            "search synth\nnoise(speed: x).write(o0)\nlet x = 1\nrender(o0)\n"));
        {
            const QJsonArray ds = diags(h);
            check(ds.size() == 1 && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003"),
                  "read before let: exactly one S003 (the arg-level S003 on the same node is suppressed)");
            const QJsonObject d = ds.at(0).toObject();
            check(d.value(QStringLiteral("message")).toString() == QStringLiteral("Variable used before assignment: 'x'")
                      && d.value(QStringLiteral("severity")).toString() == QStringLiteral("error")
                      && d.value(QStringLiteral("identifier")).toString() == QStringLiteral("x"),
                  "read before let: message/severity/identifier match the oracle");
            const QJsonObject loc = d.value(QStringLiteral("location")).toObject();
            check(loc.value(QStringLiteral("line")).toInt() == 2 && loc.value(QStringLiteral("column")).toInt() == 14,
                  "read before let: S003 carries the identifier's source position {line 2, column 14}");
        }
        // a: no let anywhere -> pendingLets is empty, so the S003 comes from
        // the pre-existing argument path WITHOUT a location.
        const QJsonObject a = validateSrc(QStringLiteral("search synth\nnoise(speed: x).write(o0)\nrender(o0)\n"));
        {
            const QJsonArray ds = diags(a);
            check(ds.size() == 1 && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003")
                      && ds.at(0).toObject().value(QStringLiteral("message")).toString() == QStringLiteral("Variable used before assignment: 'x'")
                      && !ds.at(0).toObject().contains(QStringLiteral("location")),
                  "an unknown identifier with no lets at all keeps the old S003 (no location)");
        }
        // j: the condition's original Ident node gets the located S003; the
        // substituted clone inside evalCondition still produces its own
        // unlocated S003 (the reference's WeakSet only suppresses the exact
        // parser node).
        const QJsonObject j = validateSrc(QStringLiteral(
            "search synth\nif (x) { noise().write(o0) }\nlet x = 1\nrender(o0)\n"));
        {
            const QJsonArray ds = diags(j);
            check(ds.size() == 2 && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003")
                      && ds.at(1).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003"),
                  "read before let in a condition: two S003s (located original + clone)");
            const QJsonObject firstLoc = ds.at(0).toObject().value(QStringLiteral("location")).toObject();
            check(firstLoc.value(QStringLiteral("line")).toInt() == 2 && firstLoc.value(QStringLiteral("column")).toInt() == 5,
                  "the first S003 carries the condition identifier's position {line 2, column 5}");
            check(!ds.at(1).toObject().contains(QStringLiteral("location")),
                  "the second S003 (evalCondition clone) has no location");
        }
        // g: the latest assignment of a name wins.
        {
            const QJsonObject g = validateSrc(QStringLiteral(
                "search synth\nlet x = 1\nnoise(speed: x).write(o0)\nlet x = 2\nnoise(speed: x).write(o1)\nrender(o0)\n"));
            check(diags(g).isEmpty(), "let reassignment: no diagnostics");
            const QJsonArray gPlans = g.value(QStringLiteral("plans")).toArray();
            const auto speedOf = [&](const QJsonObject& plan) {
                return plan.value(QStringLiteral("chain")).toArray().at(0).toObject()
                    .value(QStringLiteral("args")).toObject().value(QStringLiteral("speed"))
                    .toObject().value(QStringLiteral("value")).toDouble();
            };
            check(gPlans.size() == 2 && speedOf(gPlans.at(0).toObject()) == 1.0 && speedOf(gPlans.at(1).toObject()) == 2.0,
                  "each chain sees the latest assignment of the name before it (1 then 2)");
        }
        // c: lets in the pending set may still refer to each other in any
        // order -- but a let whose name is read before the other let binds
        // still reports S003 at the bind, with the un-enriched default
        // message (the message already contains the single-letter name).
        {
            const QJsonObject c = validateSrc(QStringLiteral(
                "search synth\nlet a = b\nnoise().write(o0)\nlet b = 1\nrender(o0)\n"));
            const QJsonArray ds = diags(c);
            check(ds.size() == 1 && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003")
                      && ds.at(0).toObject().value(QStringLiteral("message")).toString() == QStringLiteral("Variable used before assignment")
                      && ds.at(0).toObject().value(QStringLiteral("identifier")).toString() == QStringLiteral("b"),
                  "a let referring to a later let reports S003 at the bind (un-enriched message)");
        }
        // n: diagnostics interleave in statement order -- each plan compiles
        // after the lets written before it, so the S003 for a late `let q =
        // bogus` lands between the second and third chain's S002s (the old
        // all-vars-first order was S003 first).
        {
            const QJsonObject n = validateSrc(QStringLiteral(
                "search synth\nnoise(octaves: 20).write(o0)\nnoise(octaves: 20).write(o1)\n"
                "let q = bogus\nnoise(octaves: 20).write(o2)\nrender(o0)\n"));
            const QJsonArray ds = diags(n);
            check(ds.size() == 4
                      && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S002")
                      && ds.at(1).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S002")
                      && ds.at(2).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S003")
                      && ds.at(3).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S002"),
                  "diagnostics compile in statement order (S002, S002, S003, S002)");
        }
    }

    // ==================================================================
    // deprecated parameter aliases (reference lang/paramAliases.js +
    // 27a2b58f): points.dla/flow/physarum accept fieldTex as a deprecated
    // alias of heightTex; the alias rewrite happens before arg validation,
    // so only S007 (never S001) is reported, args carry the canonical key,
    // and the message carries the alias EOL date.
    // ==================================================================
    {
        const QJsonObject aliased = validateSrc(QStringLiteral(
            "search synth, points\nnoise().write(o1)\nnoise().dla(fieldTex: read(o1)).write(o0)\nrender(o0)\n"));
        const QJsonArray ads = diags(aliased);
        bool hasS007 = false;
        bool hasError = false;
        for (const QJsonValue& d : ads) {
            const QJsonObject obj = d.toObject();
            if (obj.value(QStringLiteral("code")).toString() == QStringLiteral("S007")) hasS007 = true;
            if (obj.value(QStringLiteral("severity")).toString() == QStringLiteral("error")) hasError = true;
        }
        check(hasS007, "dla(fieldTex:) reports S007 (deprecated parameter alias)");
        check(!hasError, "dla(fieldTex:) reports no error diagnostic");
        check(ads.size() == 1
                  && ads.at(0).toObject().value(QStringLiteral("message")).toString()
                         == QStringLiteral("param 'fieldTex' is deprecated, use 'heightTex' instead. Aliases will be removed on 2028-06-01."),
              "S007 message matches the oracle exactly");
        const QJsonObject aargs = args(aliased, 1, 1);
        check(aargs.contains(QStringLiteral("heightTex")) && !aargs.contains(QStringLiteral("fieldTex")),
              "dla(fieldTex:) args carry canonical heightTex after the rewrite");

        const QJsonObject canonical = validateSrc(QStringLiteral(
            "search synth, points\nnoise().write(o1)\nnoise().dla(heightTex: read(o1)).write(o0)\nrender(o0)\n"));
        check(diags(canonical).isEmpty(), "dla(heightTex:) compiles with no S007");
        const QJsonObject cargs = args(canonical, 1, 1);
        check(cargs == aargs, "aliased and canonical args are equal");

        const QJsonObject retired = validateSrc(QStringLiteral(
            "search synth\nnoise(xScale: 4).write(o0)\nrender(o0)\n"));
        const QJsonArray rds = diags(retired);
        check(rds.size() == 1 && rds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S001"),
              "noise(xScale:) is S001 (xScale is not an alias of scaleX in the registry)");
    }

    // ==================================================================
    // inheritsSeed: an unauthored `seed` or `inheritsSeed: true` parameter
    // inherits the program seed's draw. Expected values come from the
    // reference engine on this exact program:
    //   synth.noise seed 84, render.pointsEmit seed 81, points.life
    //   matrixSeed 935 (seed 1234).
    // ==================================================================
    {
        const QJsonObject out = validateSrc(QStringLiteral(
            "search synth, points, render\nseed 1234\n"
            "noise().pointsEmit().life().pointsRender().write(o0)\nrender(o0)\n"));
        check(diags(out).isEmpty(), "seed 1234 life() program validates with no diagnostics");
        const QJsonArray chain = out.value(QStringLiteral("plans")).toArray().at(0).toObject()
            .value(QStringLiteral("chain")).toArray();
        QJsonObject noiseArgs, emitArgs, lifeArgs, lifeInherited;
        for (const QJsonValue& entry : chain) {
            const QJsonObject entryObj = entry.toObject();
            const QString op = entryObj.value(QStringLiteral("op")).toString();
            if (op == QStringLiteral("synth.noise")) noiseArgs = entryObj.value(QStringLiteral("args")).toObject();
            else if (op == QStringLiteral("render.pointsEmit")) emitArgs = entryObj.value(QStringLiteral("args")).toObject();
            else if (op == QStringLiteral("points.life")) {
                lifeArgs = entryObj.value(QStringLiteral("args")).toObject();
                lifeInherited = entryObj.value(QStringLiteral("inheritedSeeds")).toObject();
            }
        }
        check(noiseArgs.value(QStringLiteral("seed")).toDouble() == 84.0,
              "seed 1234 derives synth.noise seed 84");
        check(emitArgs.value(QStringLiteral("seed")).toDouble() == 81.0,
              "seed 1234 derives render.pointsEmit seed 81");
        check(lifeArgs.value(QStringLiteral("matrixSeed")).toDouble() == 935.0,
              "seed 1234 derives points.life matrixSeed 935 through inheritsSeed");
        check(lifeInherited.value(QStringLiteral("matrixSeed")).toBool(false),
              "points.life reports matrixSeed as an inherited seed");
        check(!lifeInherited.contains(QStringLiteral("typeCount")),
              "points.life reports typeCount as authored-default, not inherited");

        const QJsonObject authored = validateSrc(QStringLiteral(
            "search synth, points, render\nseed 1234\n"
            "noise().pointsEmit().life(matrixSeed: 7).pointsRender().write(o0)\nrender(o0)\n"));
        const QJsonArray authoredChain = authored.value(QStringLiteral("plans")).toArray().at(0).toObject()
            .value(QStringLiteral("chain")).toArray();
        bool foundAuthored = false;
        for (const QJsonValue& entry : authoredChain) {
            const QJsonObject entryObj = entry.toObject();
            if (entryObj.value(QStringLiteral("op")).toString() != QStringLiteral("points.life")) continue;
            const QJsonArray authoredSeeds = entryObj.value(QStringLiteral("authoredSeeds")).toArray();
            foundAuthored = entryObj.value(QStringLiteral("args")).toObject()
                .value(QStringLiteral("matrixSeed")).toDouble() == 7.0
                && !entryObj.contains(QStringLiteral("inheritedSeeds"))
                && authoredSeeds.size() == 1
                && authoredSeeds.at(0).toString() == QStringLiteral("matrixSeed");
        }
        check(foundAuthored, "an authored matrixSeed overrides the inherited draw");

        // The compiled result reports `draws` exactly as the reference does
        // (validator.js: `if (draws) result.draws = true`; `let draws =
        // hasSeedDirective`), so a seeded program is marked and an unseeded one
        // carries no field.
        check(out.value(QStringLiteral("draws")).toBool(false),
              "a program with a seed directive reports draws: true");
        check(authored.value(QStringLiteral("draws")).toBool(false),
              "a seeded program with an authored seed still reports draws: true");
        const QJsonObject unseeded = validateSrc(QStringLiteral(
            "search synth\nnoise().write(o0)\nrender(o0)\n"));
        check(!unseeded.contains(QStringLiteral("draws")),
              "a program without a seed directive carries no draws field");
    }

    // ==================================================================
    // let element naming, _id / S014 collisions, S010/S011 ownership,
    // non-Call argument chains, and recursive let stack-depth guard.
    // Expected seeds and diagnostics come from the pinned reference engine.
    // ==================================================================
    {
        auto collectSeeds = [](const QJsonObject& out) {
            QVector<double> seeds;
            std::function<void(const QJsonValue&)> walk = [&](const QJsonValue& node) {
                if (node.isArray()) {
                    for (const QJsonValue& item : node.toArray()) walk(item);
                    return;
                }
                if (!node.isObject()) return;
                const QJsonObject obj = node.toObject();
                if (obj.value(QStringLiteral("chain")).isArray()) {
                    for (const QJsonValue& sv : obj.value(QStringLiteral("chain")).toArray()) {
                        const QJsonObject a = sv.toObject().value(QStringLiteral("args")).toObject();
                        if (a.value(QStringLiteral("seed")).isDouble()) {
                            seeds.append(a.value(QStringLiteral("seed")).toDouble());
                        }
                    }
                }
                for (const QString& key : {QStringLiteral("then"), QStringLiteral("elif"),
                                           QStringLiteral("else"), QStringLiteral("body")}) {
                    if (obj.contains(key)) walk(obj.value(key));
                }
            };
            walk(out.value(QStringLiteral("plans")));
            return seeds;
        };

        auto hasLeakedCompilerMark = [](const QJsonValue& root) {
            static const QSet<QString> kForbidden = {
                QStringLiteral("_letKey"), QStringLiteral("_letOccurrence"), QStringLiteral("_letName"),
                QStringLiteral("_letPartInstance"), QStringLiteral("_letCounted"), QStringLiteral("_heldByLet"),
                QStringLiteral("_letCallName"), QStringLiteral("_letIdOrigin"), QStringLiteral("_idScope"),
                QStringLiteral("_letActiveId"), QStringLiteral("_letCallSiteKwargs"), QStringLiteral("_letStoredPosCount"),
            };
            bool leaked = false;
            std::function<void(const QJsonValue&)> walk = [&](const QJsonValue& v) {
                if (leaked) return;
                if (v.isArray()) {
                    for (const QJsonValue& item : v.toArray()) walk(item);
                    return;
                }
                if (!v.isObject()) return;
                const QJsonObject obj = v.toObject();
                for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
                    if (kForbidden.contains(it.key())) {
                        leaked = true;
                        return;
                    }
                    walk(it.value());
                }
            };
            walk(root);
            return leaked;
        };

        // Call-site _id colliding with a let's own element name emits S014 and primes the key.
        {
            const QJsonObject out = validateSrc(QStringLiteral(
                "search synth\nseed 5\nlet x = noise()\nx(_id: \"noise_1\").write(o0)\nrender(o0)\n"));
            const QJsonArray ds = diags(out);
            check(ds.size() == 1
                      && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014")
                      && ds.at(0).toObject().value(QStringLiteral("message")).toString()
                             == QStringLiteral("'noise_1' is the let's own name for an element, so this element draws as 'noise_1''"),
                  "let call _id colliding with let's own name emits S014");
            check(collectSeeds(out) == QVector<double>({6.0}),
                  "let call _id colliding with let's own name draws seed 6");
            check(!hasLeakedCompilerMark(out), "let call collision leaks no internal compiler marks");
        }

        // Reused call-site _id across two calls of a let: first claims "b", second falls back to own name + S010 + idDuplicate.
        {
            const QJsonObject out = validateSrc(QStringLiteral(
                "search synth\nseed 5\nlet x = noise()\nx(_id: \"b\").write(o0)\nx(_id: \"b\").write(o1)\nrender(o0)\n"));
            const QJsonArray ds = diags(out);
            check(ds.size() == 1
                      && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S010"),
                  "reused call-site _id on let emits S010");
            check(collectSeeds(out) == QVector<double>({86.0, 3.0}),
                  "reused call-site _id on let draws seeds 86 then 3");
            check(!step(out, 0, 0).value(QStringLiteral("idDuplicate")).toBool(false)
                      && step(out, 1, 0).value(QStringLiteral("idDuplicate")).toBool(false),
                  "reused call-site _id marks only the second step idDuplicate");
        }

        // Reused call-site _id that also collides with the let's own name: S014 on first, S010 + own name on second.
        {
            const QJsonObject out = validateSrc(QStringLiteral(
                "search synth\nseed 5\nlet x = noise()\nx(_id: \"noise_1\").write(o0)\nx(_id: \"noise_1\").write(o1)\nrender(o0)\n"));
            const QJsonArray ds = diags(out);
            check(ds.size() == 2
                      && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014")
                      && ds.at(1).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S010"),
                  "reused colliding call-site _id emits S014 then S010");
            check(collectSeeds(out) == QVector<double>({6.0, 3.0}),
                  "reused colliding call-site _id draws seeds 6 then 3");
        }

        // Top-level element claiming an _id before a let call prevents the let call from claiming it.
        {
            const QJsonObject out = validateSrc(QStringLiteral(
                "search synth\nseed 5\nnoise(_id: \"k\").write(o0)\nlet a = noise()\na(_id: \"k\").write(o1)\nrender(o0)\n"));
            const QJsonArray ds = diags(out);
            check(ds.size() == 1
                      && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S010"),
                  "top-level _id claimed before let call emits S010");
            check(collectSeeds(out) == QVector<double>({98.0, 30.0}),
                  "let call with already-claimed _id falls back to its own name (seeds 98, 30)");
        }

        // _seed: on a let call still runs letKeyName so S014 is emitted before local seed restarts the key.
        {
            const QJsonObject out = validateSrc(QStringLiteral(
                "search synth\nseed 5\nlet x = noise()\nx(_id: \"noise_1\", _seed: 9).write(o0)\nrender(o0)\n"));
            const QJsonArray ds = diags(out);
            check(ds.size() == 1
                      && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014"),
                  "let call with _id collision and _seed still emits S014");
            check(collectSeeds(out) == QVector<double>({92.0}),
                  "let call with _seed draws local seed 92");
        }

        // Part-local and outer let S014 diagnostics deduplicate across repeated part uses.
        {
            const QJsonObject local = validateSrc(QStringLiteral(
                "search synth\nseed 5\npart p {\n  let x = noise()\n  x(_id: \"noise_1\").write(o0)\n}\n"
                "use(p, _id: \"u1\")\nuse(p, _id: \"u2\")\nrender(o0)\n"));
            check(diags(local).size() == 1
                      && diags(local).at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014"),
                  "part-local let S014 deduplicates across repeated use()");
            check(collectSeeds(local) == QVector<double>({96.0, 39.0}),
                  "part-local let S014 draws distinct seeds 96, 39 across uses");

            const QJsonObject outer = validateSrc(QStringLiteral(
                "search synth\nseed 5\nlet x = noise()\npart p {\n  x(_id: \"noise_1\").write(o0)\n}\n"
                "use(p, _id: \"u1\")\nuse(p, _id: \"u2\")\nrender(o0)\n"));
            check(diags(outer).size() == 1
                      && diags(outer).at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014"),
                  "outer let used inside part deduplicates S014 across repeated use()");
            check(collectSeeds(outer) == QVector<double>({6.0, 90.0}),
                  "outer let used inside part draws seeds 6, 90 across uses");
        }

        // Chained let-calling-let renames its element under the outer let and preserves S014 collision checks.
        {
            const QJsonObject overrideId = validateSrc(QStringLiteral(
                "search synth\nseed 5\nlet a = noise(_id: \"c\")\nlet b = a(_id: \"a\")\nb(_id: \"a\").write(o0)\nrender(o0)\n"));
            check(diags(overrideId).size() == 1
                      && diags(overrideId).at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014")
                      && diags(overrideId).at(0).toObject().value(QStringLiteral("message")).toString()
                             == QStringLiteral("'a' is the let's own name for an element, so this element draws as 'a''"),
                  "let-calling-let overriding _id detects collision with new own name");
            check(collectSeeds(overrideId) == QVector<double>({55.0}),
                  "let-calling-let overriding _id draws seed 55");

            const QJsonObject autoName = validateSrc(QStringLiteral(
                "search synth\nseed 5\nlet a = noise()\nlet b = a()\nb(_id: \"noise_1\").write(o0)\nrender(o0)\n"));
            check(diags(autoName).size() == 1
                      && diags(autoName).at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014"),
                  "let-calling-let inheriting occurrence name detects S014 collision");
            check(collectSeeds(autoName) == QVector<double>({80.0}),
                  "let-calling-let inheriting occurrence name draws seed 80");
        }

        // Call-site _id override vs let's own _id (S014 + S010, and S011 on reused let-authored _id).
        {
            const QJsonObject overrideThenUse = validateSrc(QStringLiteral(
                "search synth\nseed 5\nlet x = noise(_id: \"a\")\nx(_id: \"a\").write(o0)\nx().write(o1)\nrender(o0)\n"));
            const QJsonArray ds = diags(overrideThenUse);
            check(ds.size() == 2
                      && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014")
                      && ds.at(1).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S010"),
                  "call-site override of let's own _id followed by plain use emits S014 then S010");
            check(collectSeeds(overrideThenUse) == QVector<double>({85.0, 21.0}),
                  "call-site override of let's own _id followed by plain use draws seeds 85, 21");

            const QJsonObject useThenOverride = validateSrc(QStringLiteral(
                "search synth\nseed 5\nlet x = noise()\nx().write(o0)\nx(_id: \"noise_1\").write(o1)\nrender(o0)\n"));
            check(diags(useThenOverride).size() == 1
                      && diags(useThenOverride).at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014"),
                  "plain let use followed by colliding call-site _id emits S014");
            check(collectSeeds(useThenOverride) == QVector<double>({3.0, 6.0}),
                  "plain let use followed by colliding call-site _id draws seeds 3, 6");

            const QJsonObject ownIdReused = validateSrc(QStringLiteral(
                "search synth\nseed 5\nlet a = noise(_id: \"k\")\na().write(o0)\na().write(o1)\nrender(o0)\n"));
            check(diags(ownIdReused).size() == 1
                      && diags(ownIdReused).at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S011"),
                  "reusing a let-authored _id emits S011");
            check(collectSeeds(ownIdReused) == QVector<double>({70.0, 70.0}),
                  "reusing a let-authored _id draws seeds 70, 70");
            check(!hasLeakedCompilerMark(ownIdReused), "let-authored _id leaks no _letIdOrigin mark");
        }

        // Multi-element let internal _id collision and part override let naming.
        {
            const QJsonObject internal = validateSrc(QStringLiteral(
                "search synth, mixer\nseed 5\n"
                "let a = noise().noise(_id: \"noise_1\").noise(_id: \"noise_1\")\n"
                "noise().blendMode(blendTex: a).write(o0)\nrender(o0)\n"));
            const QJsonArray ds = diags(internal);
            check(ds.size() == 2
                      && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014")
                      && ds.at(0).toObject().value(QStringLiteral("message")).toString()
                             == QStringLiteral("'noise_1' is another element's _id: in this let, so this element draws as 'noise_1''")
                      && ds.at(1).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S010"),
                  "multi-element let internal _id collision emits S014 then S010");
            check(collectSeeds(internal) == QVector<double>({1.0, 77.0, 57.0, 89.0}),
                  "multi-element let internal _id collision draws seeds 1, 77, 57, 89");

            const QJsonObject partOverride = validateSrc(QStringLiteral(
                "search synth\nseed 5\npart p {\n  let h = noise()\n  h(_id: \"noise_1\")\n}\n"
                "use(p, h: noise()).write(o0)\nrender(o0)\n"));
            const QJsonArray pds = diags(partOverride);
            check(pds.size() == 2
                      && pds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S014")
                      && pds.at(1).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S001"),
                  "part override let collision emits S014 then unnamed-use S001");
            check(collectSeeds(partOverride) == QVector<double>({67.0}),
                  "part override let collision draws seed 67");
        }

        // Duplicate _id diagnostics emit in first-occurrence group order.
        {
            const QJsonObject out = validateSrc(QStringLiteral(
                "search synth\nseed 5\n"
                "noise(_id: \"b\").write(o0)\nnoise(_id: \"a\").write(o1)\n"
                "noise(_id: \"a\").write(o2)\nnoise(_id: \"b\").write(o3)\nrender(o0)\n"));
            const QJsonArray ds = diags(out);
            check(ds.size() == 2
                      && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S010")
                      && ds.at(0).toObject().value(QStringLiteral("message")).toString().contains(QStringLiteral("\"b\""))
                      && ds.at(1).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S010")
                      && ds.at(1).toObject().value(QStringLiteral("message")).toString().contains(QStringLiteral("\"a\"")),
                  "multiple duplicate _ids emit S010 in first-occurrence group order (b before a)");
            check(collectSeeds(out) == QVector<double>({31.0, 57.0, 69.0, 1.0}),
                  "multiple duplicate _ids draw seeds 31, 57, 69, 1");
        }

        // Non-Call argument chains (read() via let and inline subchain()) report S001 and leak no marks.
        {
            const QJsonObject out = validateSrc(QStringLiteral(
                "search synth, filter, mixer\nseed 5\n"
                "noise().write(o1)\nlet bad = read(o1).blur()\n"
                "noise().blendMode(blendTex: bad).write(o0)\n"
                "noise().blendMode(blendTex: noise().subchain() { .blur() }).write(o2)\nrender(o0)\n"));
            const QJsonArray ds = diags(out);
            check(ds.size() == 2
                      && ds.at(0).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S001")
                      && ds.at(0).toObject().value(QStringLiteral("message")).toString()
                             == QStringLiteral("Chain for argument 'blendTex' in blendMode() may contain only effect calls")
                      && ds.at(1).toObject().value(QStringLiteral("code")).toString() == QStringLiteral("S001")
                      && ds.at(1).toObject().value(QStringLiteral("message")).toString()
                             == QStringLiteral("Chain for argument 'blendTex' in blendMode() may contain only effect calls"),
                  "non-Call argument chains report S001 for read() via let and subchain()");
            check(collectSeeds(out) == QVector<double>({84.0, 42.0, 69.0}),
                  "non-Call argument chains preserve surrounding seeds 84, 42, 69");
            check(!hasLeakedCompilerMark(out), "non-Call argument chains leak no internal compiler marks");
        }

        // Self-referential and redeclared recursive lets fail cleanly instead of overflowing the stack.
        {
            const QList<QPair<const char*, QString>> recursiveCases = {
                {"self-referential let throws cleanly",
                 QStringLiteral("search synth, mixer\nlet a = blendMode(blendTex: noise().a())\nsolid().a().write(o0)\nrender(o0)\n")},
                {"redeclared self-referential let throws cleanly",
                 QStringLiteral("search synth, mixer\nlet a = blendMode(blendTex: noise().a())\nlet a = a()\nsolid().a().write(o0)\nrender(o0)\n")},
                {"mutually recursive redeclared lets throw cleanly",
                 QStringLiteral("search synth, mixer\nlet a = blendMode(blendTex: noise().b())\nlet b = a()\nlet a = b()\nsolid().a().write(o0)\nrender(o0)\n")},
                {"picked self-referential let throws cleanly",
                 QStringLiteral("search synth, mixer\nseed 5\nlet a = blendMode(blendTex: noise().a())\nlet a = pick(a(), noise())\nsolid().a().write(o0)\nrender(o0)\n")},
                {"self-referential let inside part throws cleanly",
                 QStringLiteral("search synth, mixer\npart p {\n  let a = blendMode(blendTex: noise().a())\n  let a = a()\n  solid().a()\n}\nuse(p).write(o0)\nrender(o0)\n")},
                {"positional self-referential let throws cleanly",
                 QStringLiteral("search synth, mixer\nlet a = blendMode(noise().a())\nsolid().a().write(o0)\nrender(o0)\n")},
                {"multi-input self-referential let throws cleanly",
                 QStringLiteral("search synth, mixer\nseed 5\nlet f = channelCombine(rTex: noise(), gTex: f())\nf().write(o0)\nrender(o0)\n")},
                {"alternating-input self-referential let throws cleanly",
                 QStringLiteral("search synth, mixer\nseed 5\nlet f = channelCombine(rTex: f(rTex: noise()), gTex: f(gTex: solid()))\nf().write(o0)\nrender(o0)\n")},
                {"ring of lets throws cleanly",
                 QStringLiteral("search synth, mixer\nseed 5\nlet a = blendMode(blendTex: noise().b())\nlet b = blendMode(blendTex: noise().a())\nsolid().a().write(o0)\nrender(o0)\n")},
            };
            for (const auto& entry : recursiveCases) {
                bool caught = false;
                QString errorText;
                try {
                    (void)validateSrc(entry.second);
                } catch (const std::runtime_error& err) {
                    caught = true;
                    errorText = QString::fromUtf8(err.what());
                }
                check(caught && errorText == QStringLiteral("Maximum call stack size exceeded"), entry.first);
            }

            // Valid finite nested let calls (caller-supplied overrides and nested let-in-let) do not false-positive.
            const QJsonObject nestedOverride = validateSrc(QStringLiteral(
                "search synth, mixer\nseed 5\nlet f = blendMode()\n"
                "solid().f(blendTex: noise().f(blendTex: solid())).write(o0)\nrender(o0)\n"));
            check(diags(nestedOverride).isEmpty(), "nested call-site overrides of the same let succeed cleanly");

            const QJsonObject brokenCycle = validateSrc(QStringLiteral(
                "search synth, mixer\nseed 5\nlet a = blendMode(blendTex: noise().a())\n"
                "solid().a(blendTex: noise().a(blendTex: solid())).write(o0)\nrender(o0)\n"));
            check(diags(brokenCycle).isEmpty(), "call-site overrides breaking a self-referential let succeed cleanly");

            const QJsonObject nestedLetInLet = validateSrc(QStringLiteral(
                "search synth, mixer\nseed 5\nlet f = blendMode()\n"
                "let g = f(blendTex: noise().f(blendTex: noise().f(blendTex: solid())))\n"
                "solid().g().write(o0)\nrender(o0)\n"));
            check(diags(nestedLetInLet).isEmpty(), "nested let-in-let static expansion succeeds cleanly");

            const QJsonObject selfOverrideInBody = validateSrc(QStringLiteral(
                "search synth, mixer\nseed 5\nlet a = blendMode(blendTex: noise().a(blendTex: solid()))\n"
                "solid().a().write(o0)\nrender(o0)\n"));
            check(diags(selfOverrideInBody).isEmpty(), "let whose body calls itself with a terminating override succeeds cleanly");

            const QJsonObject multiInputSelfOverride = validateSrc(QStringLiteral(
                "search synth, mixer\nseed 5\nlet f = channelCombine(rTex: noise(), gTex: f(gTex: solid()))\n"
                "f().write(o0)\nrender(o0)\n"));
            check(diags(multiInputSelfOverride).isEmpty(),
                  "multi-input let calling itself with a terminating override on one input succeeds cleanly");
            check(!hasLeakedCompilerMark(selfOverrideInBody) && !hasLeakedCompilerMark(nestedLetInLet)
                      && !hasLeakedCompilerMark(multiInputSelfOverride),
                  "nested let cycle-guard metadata never leaks into compiled plans");
        }
    }

    if (g_failures == 0) {
        std::printf("ALL PASS (test_validator)\n");
        return 0;
    }
    std::printf("%d FAILURE(S) (test_validator)\n", g_failures);
    return 1;
}
