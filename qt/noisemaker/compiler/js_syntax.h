#pragma once

// js_syntax.h -- ECMAScript syntax check for the DSL's arrow-function bodies.
//
// The reference validator compiles every Func (`() => expr`) value with
// `new Function('state', `with(state){ return ${src}; }`)` and reports S001
// when that throws. The syntax check tracks V8 as run by the parity oracle (node 24 / V8 13.6 and node 26 /
// V8 14.6 agree on every construct it accepts).
//
// Unsupported marks input that this checker cannot decide exactly (see
// js_syntax.cpp); callers fail loud on it instead of guessing.

#include <QString>
#include <QJsonObject>

namespace nm::js {

enum class Verdict { Valid, Invalid, Unsupported };

struct CheckResult {
    Verdict verdict = Verdict::Invalid;
    // Reason for Invalid or Unsupported (diagnostic text for logs and
    // tests; not a V8 message).
    QString detail;
};

// Whether V8's `new Function(param, body)` accepts `body`: `param` (one
// simple identifier) is the only formal parameter, and `body` is parsed as a
// sloppy-mode FunctionBody.
CheckResult checkFunctionBody(const QString& param, const QString& body);

// Evaluate numeric frame expressions using the parsed tree, without host code execution.
double evaluateFrameNumber(const QString& source, const QJsonObject& globals);

} // namespace nm::js
