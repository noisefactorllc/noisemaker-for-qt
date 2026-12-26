#pragma once

#include "graph.h"

#include <QSet>

namespace nm::detail {

QSet<QString> graphSurfaceKeys(const Graph& graph);

struct GraphResources {
    QString id;
    QSet<QString> programs;
    QSet<QString> surfaces;

    bool differsFrom(const GraphResources& other) const {
        return id != other.id || programs != other.programs || surfaces != other.surfaces;
    }

    template<class Release>
    void releaseReplacedSurfaces(const GraphResources& next, Release release) const {
        for (const auto& key : surfaces) {
            if (!next.surfaces.contains(key)) release(key);
        }
    }
};

template<class ProgramKey>
GraphResources graphResources(const Graph& graph, ProgramKey key) {
    GraphResources result;
    result.id = graph.id;
    for (const auto& pass : graph.passes) result.programs.insert(key(pass));
    result.surfaces = graphSurfaceKeys(graph);
    return result;
}

template<class Program, class Release>
void retainPrograms(QHash<QString, Program>& cache, const QSet<QString>& keep, Release release) {
    for (auto it = cache.begin(); it != cache.end();) {
        if (keep.contains(it.key())) {
            ++it;
        } else {
            release(it.value());
            it = cache.erase(it);
        }
    }
}

} // namespace nm::detail
