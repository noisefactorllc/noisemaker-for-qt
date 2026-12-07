#pragma once

// dim.h — texture-dimension spec parse/scope helpers. Port of the DimSpec
// handling embedded in the REFERENCE shaders/src/runtime/expander.js
// (scopeDimSpec, reference/03 §6.3), cross-checked against
// td/noisemaker/compiler/graph/dim.py (a dedicated module in that port;
// godot inlines the same logic directly in expander.gd). This repo follows
// TD's factoring (a separate translation unit), since the T10 brief names
// dim.h/dim.cpp explicitly as compiler-track files.
//
// A texture dimension (width/height/depth) is kept as its RAW JSON value
// end to end here — this module never resolves a dimension to pixels (that
// is `resolveDimension`, a RENDERER concern living in
// qt/noisemaker/runtime/surface.h, reference/04 §9). The only transform
// the expander itself applies is renaming a `{param}`/`{screenDivide}`
// dimension's referenced uniform name to a scope-suffixed variant, so two
// chain/particle-pipeline instances of the same effect don't collide on a
// single shared sizing uniform (e.g. `stateSize` -> `stateSize_node_7`).
//
// A dimension is one of: a number; "screen"/"auto"; a "N%" string;
// {param, paramDefault?, multiply?, power?, default?};
// {screenDivide, default?}; {scale, clamp?}. Only the {param}/{screenDivide}
// forms are scopable; every other shape (including plain numbers/strings)
// passes through `scopeDim` completely unchanged.

#include <QJsonValue>
#include <QMap>
#include <QString>
#include <functional>

namespace nm::dim {

// Returns the FINAL scoped name for a base `${param}_${scopeSuffix}` sizing
// reference (see the header comment on `scope`).
using SizeParamClaim = std::function<QString(const QString& scopedParam, bool inherit)>;

// True iff `d` is a JSON object carrying a `param` or `screenDivide` key
// (reference/03 §6.3 `dimReferencesParam` / hasParamRef). Any other shape
// (number, "screen", "N%", {scale}, undefined) returns false.
bool referencesParam(const QJsonValue& d);

// Rewrites a {param}/{screenDivide} dimension's referenced name to
// `${original}_${scopeSuffix}`, recording the old->new mapping in
// `scopedParamMap` (insertion order irrelevant — reference/03 §4.9 step 12
// consumes it by key lookup only, never by iteration order). Every other
// dimension shape is returned unchanged. Mirrors the reference's
// `scopeDimSpec` exactly, including that a dimension with BOTH `param` and
// `screenDivide` never occurs in practice (the reference itself only ever
// checks one or the other, `param` first) — ported the same one-or-the-
// other precedence.
//
// `stateSizeScope`, when non-empty, overrides `scopeSuffix` SPECIFICALLY for
// a `{param: "stateSize"}` dimension (never `screenDivide`) — a non-global,
// non-particle-pipeline-scoped texture (e.g. points/heightGrid's own
// pass-through/agent programs) that still sizes itself off the pipeline's
// agent-state resolution must scope `stateSize` to the PARTICLE PIPELINE id,
// not this texture's own chain scope, so it agrees with the pipeline's real
// state-texture dimensions instead of picking up an unrelated chain-scoped
// default. Mirrors reference expander.js's inline `dimensionScope` ternary.
//
// `volumeSizeParam` is the plan-scoped `volumeSize_chain_N` name; a
// `{param: "volumeSize"}` dimension always resolves to it (never to
// `${param}_${scopeSuffix}`), matching the reference's own ternary.
//
// `chainSizeParam` receives the base `${param}_${scopeSuffix}` name and the
// dimension's `inherit` flag and returns the FINAL name: particle-scoped or
// inherited dimensions pass through unchanged, everything else goes through
// the expander's size-param claim (reference `claimSizeParam` — the first
// node that sizes private state from a param keeps the legacy chain-scoped
// name; every later node appends its own node id). A default-constructed
// callback means "no claim": the base name passes through, which reproduces
// the pre-GAP-059 behavior exactly.
QJsonValue scope(const QJsonValue& d, const QString& scopeSuffix, QMap<QString, QString>& scopedParamMap,
                  const QString& stateSizeScope = QString(), const QString& volumeSizeParam = QString(),
                  const SizeParamClaim& chainSizeParam = SizeParamClaim(),
                  bool recordStateSizeParam = true);

} // namespace nm::dim

