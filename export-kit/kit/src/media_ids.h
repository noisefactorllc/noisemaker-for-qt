#pragma once

// media_ids.h -- the media() texture ids the export kit binds an uploaded
// image to. The expander keys a media input either by its step position
// (`imageTex_step_<N>`) or, when the element carries an `_id:` (or sits inside
// a `use` of a part), by the element state key `id_<identity>@<op>_<tex>`.
// <identity> is the reference's ELEMENT_IDENTITY: one `_id:` segment or the
// `/`-joined key names of the enclosing `use` sites and the element's `_id:`,
// each segment allowed trailing `'` marks (a collision prime, reference S014).
// Keep the identity pattern identical to shaders/src/runtime/expander.js
// ELEMENT_IDENTITY so a primed id binds the same way it names its state.

#include <QRegularExpression>
#include <QString>

namespace nm {

inline const QRegularExpression& mediaTextureIdPattern() {
    static const QRegularExpression pattern(QStringLiteral(
        "^(?:imageTex_step_(\\d+)|id_(?:[A-Za-z][A-Za-z0-9_]*'*(?:/[A-Za-z][A-Za-z0-9_]*'*)*)@[A-Za-z0-9_./]+_imageTex)$"));
    return pattern;
}

} // namespace nm
