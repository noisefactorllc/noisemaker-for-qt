#include "legacy_1x_store.h"

#include "effect_registry.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>

#include <stdexcept>

namespace nm {

namespace {

QJsonObject readJsonObjectFile(const QString& path, const char* errPrefix) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        throw std::runtime_error(
            QStringLiteral("%1: failed to open '%2'").arg(QString::fromLatin1(errPrefix), path).toStdString());
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        throw std::runtime_error(
            QStringLiteral("%1: invalid JSON in '%2'").arg(QString::fromLatin1(errPrefix), path).toStdString());
    }
    return doc.object();
}

} // namespace

Legacy1xStore::~Legacy1xStore() = default;

bool Legacy1xStore::isAvailable(const QString& dataRoot) {
    if (dataRoot.isEmpty()) return false;
    const QString editionsPath = QDir::cleanPath(QDir(dataRoot).absoluteFilePath(QStringLiteral("legacy_1x/editions.json")));
    return QFile::exists(editionsPath);
}

std::shared_ptr<Legacy1xStore> Legacy1xStore::cachedFor(const QString& dataRoot) {
    if (dataRoot.isEmpty()) return nullptr;
    const QString key = QDir::cleanPath(QDir(dataRoot).absolutePath());
    if (!isAvailable(key)) return nullptr;

    static QMutex mutex;
    static QHash<QString, std::shared_ptr<Legacy1xStore>> cache;
    QMutexLocker locker(&mutex);
    auto it = cache.find(key);
    if (it != cache.end()) return it.value();

    auto store = std::make_shared<Legacy1xStore>();
    store->load(key);
    cache.insert(key, store);
    return store;
}

void Legacy1xStore::load(const QString& dataRoot) {
    if (dataRoot.isEmpty()) {
        throw std::runtime_error("ERR_UNSUPPORTED_SHADERS_EDITION: legacy 1.x store dataRoot is empty");
    }
    const QString cleanRoot = QDir::cleanPath(QDir(dataRoot).absolutePath());
    const QString legacyDir = QDir::cleanPath(QDir(cleanRoot).absoluteFilePath(QStringLiteral("legacy_1x")));

    const QJsonObject editionsDoc = readJsonObjectFile(
        legacyDir + QStringLiteral("/editions.json"), "ERR_UNSUPPORTED_SHADERS_EDITION");
    const QJsonObject catalogDoc = readJsonObjectFile(
        legacyDir + QStringLiteral("/catalog.json"), "ERR_UNSUPPORTED_SHADERS_EDITION");
    const QJsonObject shadersDoc = readJsonObjectFile(
        legacyDir + QStringLiteral("/shaders.json"), "ERR_UNSUPPORTED_SHADERS_EDITION");

    QHash<QString, QString> nextLineMap;
    const QJsonObject lm = editionsDoc.value(QStringLiteral("lineMap")).toObject();
    for (auto it = lm.constBegin(); it != lm.constEnd(); ++it) {
        if (it.value().isString()) nextLineMap.insert(it.key(), it.value().toString());
    }

    QHash<QString, QString> nextCatalog;
    nextCatalog.reserve(catalogDoc.size());
    for (auto it = catalogDoc.constBegin(); it != catalogDoc.constEnd(); ++it) {
        if (it.value().isString()) nextCatalog.insert(it.key(), it.value().toString());
    }

    QHash<QString, QString> nextShaders;
    nextShaders.reserve(shadersDoc.size());
    for (auto it = shadersDoc.constBegin(); it != shadersDoc.constEnd(); ++it) {
        if (it.value().isString()) nextShaders.insert(it.key(), it.value().toString());
    }

    QHash<QString, EditionData> nextEditions;
    const QJsonObject eds = editionsDoc.value(QStringLiteral("editions")).toObject();
    for (auto it = eds.constBegin(); it != eds.constEnd(); ++it) {
        if (!it.value().isObject()) continue;
        const QJsonObject edObj = it.value().toObject();
        EditionData ed;
        ed.version = it.key();
        ed.tag = edObj.value(QStringLiteral("tag")).toString();
        ed.revision = edObj.value(QStringLiteral("revision")).toString();
        ed.contentDigest = edObj.value(QStringLiteral("contentDigest")).toString();
        const QJsonObject effs = edObj.value(QStringLiteral("effects")).toObject();
        ed.effects.reserve(effs.size());
        for (auto eit = effs.constBegin(); eit != effs.constEnd(); ++eit) {
            if (eit.value().isString()) ed.effects.insert(eit.key(), eit.value().toString());
        }
        const QJsonObject shs = edObj.value(QStringLiteral("shaders")).toObject();
        ed.shaders.reserve(shs.size());
        for (auto sit = shs.constBegin(); sit != shs.constEnd(); ++sit) {
            if (sit.value().isString()) ed.shaders.insert(sit.key(), sit.value().toString());
        }
        nextEditions.insert(it.key(), std::move(ed));
    }

    if (nextEditions.isEmpty()) {
        throw std::runtime_error("ERR_UNSUPPORTED_SHADERS_EDITION: legacy 1.x store contains no editions");
    }

    dataRoot_ = cleanRoot;
    lineMap_ = std::move(nextLineMap);
    catalog_ = std::move(nextCatalog);
    shaders_ = std::move(nextShaders);
    editions_ = std::move(nextEditions);
    loaded_ = true;
}

bool Legacy1xStore::hasEdition(const QString& requested) const {
    if (!loaded_ || requested.isEmpty()) return false;
    const QString canonical = lineMap_.value(requested, requested);
    return editions_.contains(canonical);
}

QString Legacy1xStore::resolveEdition(const QString& requested) const {
    if (!loaded_) {
        throw std::runtime_error("ERR_UNSUPPORTED_SHADERS_EDITION: legacy 1.x store is not loaded");
    }
    const QString trimmed = requested.trimmed();
    const QString canonical = lineMap_.value(trimmed, trimmed);
    if (!editions_.contains(canonical)) {
        throw std::runtime_error(
            QStringLiteral("ERR_UNSUPPORTED_SHADERS_EDITION: shaders %1 is not bundled in this build")
                .arg(requested)
                .toStdString());
    }
    return canonical;
}

const Legacy1xStore::EditionData& Legacy1xStore::editionFor(const QString& requested) const {
    const QString canonical = resolveEdition(requested);
    return editions_.constFind(canonical).value();
}

Legacy1xStore::EditionData& Legacy1xStore::editionForMutable(const QString& requested) {
    const QString canonical = resolveEdition(requested);
    return editions_[canonical];
}

QString Legacy1xStore::editionRevision(const QString& requested) const {
    return editionFor(requested).revision;
}

QString Legacy1xStore::editionTag(const QString& requested) const {
    return editionFor(requested).tag;
}

EffectRegistry& Legacy1xStore::registryFor(const QString& requested) {
    EditionData& ed = editionForMutable(requested);
    if (!ed.registry) {
        auto reg = std::make_shared<EffectRegistry>();
        QStringList keys = ed.effects.keys();
        keys.sort();
        for (const QString& key : keys) {
            const QString hash = ed.effects.value(key);
            const auto cit = catalog_.constFind(hash);
            if (cit == catalog_.constEnd()) {
                throw std::runtime_error(
                    QStringLiteral("ERR_UNSUPPORTED_SHADERS_EDITION: missing catalog entry for %1 in edition %2")
                        .arg(key, ed.version)
                        .toStdString());
            }
            reg->registerEffectJson(cit.value().toUtf8());
        }
        ed.registry = std::move(reg);
    }
    return *ed.registry;
}

QJsonObject Legacy1xStore::effectDefinition(const QString& requested, const QString& ns, const QString& func) const {
    const EditionData& ed = editionFor(requested);
    const QString key = ns + QLatin1Char('/') + func;
    const auto eit = ed.effects.constFind(key);
    if (eit == ed.effects.constEnd()) return QJsonObject();
    const auto cit = catalog_.constFind(eit.value());
    if (cit == catalog_.constEnd()) return QJsonObject();
    const QJsonDocument doc = QJsonDocument::fromJson(cit.value().toUtf8());
    return doc.isObject() ? doc.object() : QJsonObject();
}

QByteArray Legacy1xStore::shaderSource(const QString& requested,
                                       const QString& ns,
                                       const QString& func,
                                       const QString& fileName) const {
    const EditionData& ed = editionFor(requested);
    const QString key = ns + QLatin1Char('/') + func + QLatin1Char('/') + fileName;
    const auto sit = ed.shaders.constFind(key);
    if (sit == ed.shaders.constEnd()) {
        throw std::runtime_error(
            QStringLiteral("ERR_MISSING_LEGACY_SHADER: shader '%1' is not bundled in legacy 1.x edition %2")
                .arg(key, ed.version)
                .toStdString());
    }
    const auto bit = shaders_.constFind(sit.value());
    if (bit == shaders_.constEnd()) {
        throw std::runtime_error(
            QStringLiteral("ERR_MISSING_LEGACY_SHADER: missing shader blob '%1' for '%2' in edition %3")
                .arg(sit.value(), key, ed.version)
                .toStdString());
    }
    return bit.value().toUtf8();
}

} // namespace nm
