#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QString>

#include <memory>

namespace nm {

class EffectRegistry;

// Isolated read-only store of immutable legacy 1.x release editions
// (`<dataRoot>/legacy_1x/{editions.json,catalog.json,shaders.json}`).
//
// Never reads rolling `<dataRoot>/effects/` or `<dataRoot>/shaders/effects/`.
// Any missing store, unbundled edition, or missing shader fails closed with a
// descriptive std::runtime_error (`ERR_UNSUPPORTED_SHADERS_EDITION` /
// `ERR_MISSING_LEGACY_SHADER`).
class Legacy1xStore {
public:
    Legacy1xStore() = default;
    ~Legacy1xStore();

    Legacy1xStore(const Legacy1xStore&) = delete;
    Legacy1xStore& operator=(const Legacy1xStore&) = delete;

    // True iff `<dataRoot>/legacy_1x/editions.json` exists.
    static bool isAvailable(const QString& dataRoot);

    // Returns a shared, process-cached store for `dataRoot`, or nullptr when
    // `<dataRoot>/legacy_1x/editions.json` does not exist.
    static std::shared_ptr<Legacy1xStore> cachedFor(const QString& dataRoot);

    // Loads `<dataRoot>/legacy_1x/{editions.json,catalog.json,shaders.json}`.
    // Throws std::runtime_error (`ERR_UNSUPPORTED_SHADERS_EDITION`) on any
    // missing or malformed store artifact.
    void load(const QString& dataRoot);

    bool isLoaded() const { return loaded_; }
    const QString& dataRoot() const { return dataRoot_; }

    // True iff `requested` (e.g. "1", "1.5", "1.5.48", "1.0", "1.0.359",
    // "1.0.353") maps to a bundled canonical edition.
    bool hasEdition(const QString& requested) const;

    // Resolves `requested` via `lineMap` to a canonical bundled edition string
    // (e.g. "1" -> "1.5.48"). Throws std::runtime_error with
    // `ERR_UNSUPPORTED_SHADERS_EDITION` when unbundled.
    QString resolveEdition(const QString& requested) const;

    QString editionRevision(const QString& requested) const;
    QString editionTag(const QString& requested) const;

    // Lazily builds and caches an isolated EffectRegistry populated strictly
    // from the canonical edition's content-addressed definitions.
    EffectRegistry& registryFor(const QString& requested);

    // Returns the effect definition JSON object for `ns/func` in the edition,
    // or an empty QJsonObject if that edition does not define `ns/func`.
    // Never reads rolling `<dataRoot>/effects/`.
    QJsonObject effectDefinition(const QString& requested, const QString& ns, const QString& func) const;

    // Returns raw GLSL bytes for `<ns>/<func>/<fileName>` (where `fileName` is
    // `<progName>.frag` or `<progName>.vert`) strictly from the edition's
    // bundled shader archive. Throws std::runtime_error with
    // `ERR_MISSING_LEGACY_SHADER` if missing. Never reads rolling shaders.
    QByteArray shaderSource(const QString& requested,
                            const QString& ns,
                            const QString& func,
                            const QString& fileName) const;

private:
    struct EditionData {
        QString version;
        QString tag;
        QString revision;
        QString contentDigest;
        QHash<QString, QString> effects; // "<ns>/<func>" -> sha256 in catalog_
        QHash<QString, QString> shaders; // "<ns>/<func>/<file>" -> sha256 in shaders_
        std::shared_ptr<EffectRegistry> registry;
    };

    const EditionData& editionFor(const QString& requested) const;
    EditionData& editionForMutable(const QString& requested);

    bool loaded_ = false;
    QString dataRoot_;
    QHash<QString, QString> lineMap_;
    QHash<QString, QString> catalog_; // sha256 -> raw definition JSON string
    QHash<QString, QString> shaders_; // sha256 -> raw GLSL source string
    QHash<QString, EditionData> editions_;
};

} // namespace nm
