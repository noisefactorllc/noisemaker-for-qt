// nm::Backend lifecycle for embedding hosts: resize(), the render surface
// texture for GPU presentation, and teardown on owned and host-owned
// contexts. Plain executable, run from the repo root (WORKING_DIRECTORY in
// CMakeLists.txt).

#include "../noisemaker/compiler/dsl_compiler.h"
#include "../noisemaker/compiler/effect_registry.h"
#include "../noisemaker/runtime/backend.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QImage>
#include <QList>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions_4_1_Core>
#include <QSet>
#include <QSurfaceFormat>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <vector>

namespace nm {
struct BackendTestAccess {
    static QList<unsigned int> programHandles(const Backend& backend) {
        QList<unsigned int> out;
        for (auto it = backend.m_programs.cbegin(); it != backend.m_programs.cend(); ++it) {
            out.append(it->handle);
        }
        return out;
    }
    static qsizetype programCount(const Backend& backend) { return backend.m_programs.size(); }
    static const GpuSurface* findSurface(const Backend& backend, const QString& key) {
        return backend.m_surfaces ? backend.m_surfaces->find(key) : nullptr;
    }
    static QHash<QString, GpuSurface> allocatedSurfaces(const Backend& backend, const QSet<QString>& keys) {
        QHash<QString, GpuSurface> out;
        if (!backend.m_surfaces) return out;
        for (const QString& key : keys) {
            if (const GpuSurface* s = backend.m_surfaces->find(key)) {
                out.insert(key, *s);
            }
        }
        return out;
    }
};
} // namespace nm

namespace {

int g_failures = 0;

void check(bool condition, const char* description) {
    std::printf("%s: %s\n", condition ? "PASS" : "FAIL", description);
    if (!condition) ++g_failures;
}

const QString kDataRoot = QStringLiteral("qt/noisemaker");

// A feedback program: each frame blends the previous frame, so its output
// depends on how many frames the surfaces have lived.
const char* const kFeedback =
    "search synth, filter, mixer\n"
    "noise(seed: 3).blendMode(tex: read(o1), mode: mix, mix: 40).write(o1)\n"
    "render(o1)";

int maxDifference(const QImage& a, const QImage& b) {
    if (a.size() != b.size()) return 256;
    int worst = 0;
    for (int y = 0; y < a.height(); ++y) {
        for (int x = 0; x < a.width(); ++x) {
            const QRgb p = a.pixel(x, y);
            const QRgb q = b.pixel(x, y);
            worst = std::max({worst, std::abs(qRed(p) - qRed(q)), std::abs(qGreen(p) - qGreen(q)),
                              std::abs(qBlue(p) - qBlue(q)), std::abs(qAlpha(p) - qAlpha(q))});
        }
    }
    return worst;
}

QImage renderFresh(const nm::Graph& graph, QSize size, int frames) {
    nm::Backend backend;
    backend.setup(nullptr, kDataRoot, size);
    for (int i = 0; i < frames; ++i) backend.render(graph, 0.25 + i / 600.0);
    return backend.readSurface();
}

void testFixedSteps(nm::EffectRegistry& registry) {
    auto graph = nm::compileGraph(QString::fromUtf8(kFeedback), registry);
    const QSize size(32, 32);
    const auto first = renderFresh(graph, size, 1);
    const auto third = renderFresh(graph, size, 3);
    check(maxDifference(first, third) > 0, "feedback probe distinguishes ticks");
    nm::Backend backend;
    backend.setup(nullptr, kDataRoot, size);
    backend.render(graph, 0.25);
    backend.render(graph, 0.25);
    backend.render(graph, 0.25 + 0.5 / 600.0);
    check(maxDifference(first, backend.readSurface()) == 0, "held time and partial ticks preserve feedback");
    backend.render(graph, 0.25 + 2.0 / 600.0);
    check(maxDifference(third, backend.readSurface()) == 0, "catch up all due feedback ticks");
    backend.syncTime(0.75);
    backend.render(graph, 0.75);
    check(maxDifference(third, backend.readSurface()) == 0, "syncTime seeks without integrating the gap");
    backend.render(graph, 0.9);
    const auto afterJump = backend.readSurface();
    nm::Backend stepped;
    stepped.setup(nullptr, kDataRoot, size);
    for (int i = 0; i < 3; ++i) stepped.render(graph, 0.25 + i / 600.0);
    stepped.syncTime(0.9 - 1.0 / 600.0);
    stepped.render(graph, 0.9);
    check(maxDifference(afterJump, stepped.readSurface()) == 0, "discontinuity takes one tick at its destination");
    stepped.setUniform(graph, QStringLiteral("seed"), 9);
    stepped.render(graph, 0.9);
    const auto edited = stepped.readSurface();
    check(maxDifference(edited, afterJump) > 0, "stopped edit advances simulation");
    stepped.render(graph, 0.9);
    check(maxDifference(edited, stepped.readSurface()) == 0, "edit tick consumed once");
}

void testResize(nm::EffectRegistry& registry) {
    const nm::Graph graph = nm::compileGraph(QString::fromUtf8(kFeedback), registry);
    nm::Backend backend;
    backend.setup(nullptr, kDataRoot, QSize(64, 64));
    for (int i = 0; i < 5; ++i) backend.render(graph, 0.25 + i / 600.0);
    check(backend.readSurface().size() == QSize(64, 64), "renders at the setup size");

    backend.resize(QSize(96, 40));
    for (int i = 0; i < 3; ++i) backend.render(graph, 0.25 + i / 600.0);
    const QImage resized = backend.readSurface();
    check(resized.size() == QSize(96, 40), "resize() changes the size of the next frame");
    const int diff = maxDifference(resized, renderFresh(graph, QSize(96, 40), 3));
    std::printf("  resized vs fresh backend after 3 frames: max diff %d\n", diff);
    check(diff == 0, "after resize() feedback starts over, like a fresh Backend at that size");

    backend.resize(QSize(64, 64));
    backend.render(graph, 0.25);
    check(maxDifference(backend.readSurface(), renderFresh(graph, QSize(64, 64), 1)) == 0,
          "resizing back renders the first frame again");

    bool threw = false;
    try {
        backend.resize(QSize(0, 10));
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw, "resize() refuses an empty size");
    nm::Backend unset;
    threw = false;
    try {
        unset.resize(QSize(8, 8));
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw, "resize() before setup() throws");
}

void testSurfaceTexture(nm::EffectRegistry& registry) {
    const nm::Graph graph = nm::compileGraph(QStringLiteral(
        "search synth\nsolid(color: #ff8000).write(o0)\nrender(o0)"), registry);
    nm::Backend backend;
    backend.setup(nullptr, kDataRoot, QSize(32, 16));
    check(backend.renderSurfaceTexture().texture == 0, "no render surface texture before the first render");
    backend.render(graph, 0.0);
    const nm::Backend::SurfaceTexture surface = backend.renderSurfaceTexture();
    check(surface.texture != 0 && surface.size == QSize(32, 16), "render() exposes the presented texture and its size");

    // Read the texture through a framebuffer of our own, the way a host
    // presenting it would, and compare with readSurface().
    QOpenGLFunctions_4_1_Core f;
    f.initializeOpenGLFunctions();
    GLuint fbo = 0;
    f.glGenFramebuffers(1, &fbo);
    f.glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    f.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, surface.texture, 0);
    std::vector<unsigned char> pixels(32 * 16 * 4);
    f.glPixelStorei(GL_PACK_ALIGNMENT, 1);
    f.glReadPixels(0, 0, 32, 16, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    f.glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    f.glDeleteFramebuffers(1, &fbo);
    std::printf("  texel (0,0) = %d %d %d %d\n", pixels[0], pixels[1], pixels[2], pixels[3]);
    check(pixels[0] == 255 && std::abs(pixels[1] - 128) <= 1 && pixels[2] == 0 && pixels[3] == 255
              && f.glGetError() == GL_NO_ERROR,
          "the texture holds the rendered frame");

    backend.resize(QSize(8, 8));
    check(backend.renderSurfaceTexture().texture == 0, "resize() drops the old texture until the next render");
}

void testInterleavedOwnedContexts(nm::EffectRegistry& registry) {
    const nm::Graph red = nm::compileGraph(QStringLiteral("search synth\nsolid(color: #ff0000).write(o0)\nrender(o0)"), registry);
    const nm::Graph blue = nm::compileGraph(QStringLiteral("search synth\nsolid(color: #0000ff).write(o0)\nrender(o0)"), registry);
    nm::Backend a;
    a.setup(nullptr, kDataRoot, QSize(8, 8));
    nm::Backend b;
    b.setup(nullptr, kDataRoot, QSize(8, 8));
    a.render(red, 0.0);
    b.render(blue, 0.0);
    a.render(red, 0.0);
    const QRgb fromA = a.readSurface().pixel(4, 4);
    const QRgb fromB = b.readSurface().pixel(4, 4);
    check(fromA == qRgba(255, 0, 0, 255) && fromB == qRgba(0, 0, 255, 255),
          "two Backends with their own contexts take turns on one thread");
}

void testOwnedTeardown(nm::EffectRegistry& registry) {
    const nm::Graph graph = nm::compileGraph(QString::fromUtf8(kFeedback), registry);
    bool ok = true;
    for (int cycle = 0; cycle < 20; ++cycle) {
        auto backend = std::make_unique<nm::Backend>();
        backend->setup(nullptr, kDataRoot, QSize(48, 48));
        backend->render(graph, 0.5);
        ok = ok && backend->readSurface().size() == QSize(48, 48);
        backend.reset();
    }
    check(ok, "20 create / render / destroy cycles on owned contexts");
}

void testHostContextTeardown(nm::EffectRegistry& registry) {
    QOpenGLContext context;
    context.setFormat(QSurfaceFormat::defaultFormat());
    QOffscreenSurface surface;
    if (!context.create()) {
        check(false, "host context creation");
        return;
    }
    surface.setFormat(context.format());
    surface.create();
    context.makeCurrent(&surface);
    QOpenGLFunctions_4_1_Core f;
    f.initializeOpenGLFunctions();

    const nm::Graph graph = nm::compileGraph(QStringLiteral(
        "search synth, filter\nsolid(color: #000000).text(text: \"x\").write(o0)\nrender(o0)"), registry);
    std::vector<GLuint> textures;
    bool ok = true;
    for (int cycle = 0; cycle < 10; ++cycle) {
        nm::Backend backend;
        backend.setup(&context, kDataRoot, QSize(32, 32));
        backend.render(graph, 0.0);
        textures.push_back(backend.renderSurfaceTexture().texture);
        backend.releaseGl();
        backend.releaseGl(); // idempotent
        ok = ok && f.glGetError() == GL_NO_ERROR;
    }
    bool freed = true;
    for (GLuint texture : textures) freed = freed && !f.glIsTexture(texture);
    check(ok, "10 setup / render / releaseGl cycles on one host context leave no GL error");
    check(freed, "releaseGl() deletes the Backend's textures in the host context");
    check(QOpenGLContext::currentContext() == &context, "the host context stays current");
    context.doneCurrent();
}

bool copyTree(const QString& src, const QString& dst) {
    if (!QDir().mkpath(dst)) return false;
    const QFileInfoList entries =
        QDir(src).entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo& entry : entries) {
        const QString target = dst + QLatin1Char('/') + entry.fileName();
        if (entry.isDir()) {
            if (!copyTree(entry.filePath(), target)) return false;
        } else if (!QFile::copy(entry.filePath(), target)) {
            return false;
        }
    }
    return true;
}

void testGraphSwapResourceRetirement(nm::EffectRegistry& registry) {
    const QSize size(32, 32);
    const nm::Graph graphA = nm::compileGraph(QString::fromUtf8(kFeedback), registry);
    const nm::Graph graphB = nm::compileGraph(QStringLiteral(
        "search synth\nsolid(color: #0000ff).write(o0)\nrender(o0)"), registry);
    const QSet<QString> keysA = nm::detail::graphSurfaceKeys(graphA);
    const QSet<QString> keysB = nm::detail::graphSurfaceKeys(graphB);
    const QImage expectedA2 = renderFresh(graphA, size, 2);

    QOpenGLContext context;
    context.setFormat(QSurfaceFormat::defaultFormat());
    QOffscreenSurface surface;
    if (!context.create()) {
        check(false, "graph swap host context creation");
        return;
    }
    surface.setFormat(context.format());
    surface.create();
    context.makeCurrent(&surface);
    QOpenGLFunctions_4_1_Core f;
    f.initializeOpenGLFunctions();

    nm::Backend backend;
    backend.setup(&context, kDataRoot, size);
    backend.render(graphA, 0.25);

    const QList<unsigned int> handlesA = nm::BackendTestAccess::programHandles(backend);
    const QHash<QString, nm::GpuSurface> surfacesA = nm::BackendTestAccess::allocatedSurfaces(backend, keysA);
    QSet<QString> droppedKeys;
    for (auto it = surfacesA.cbegin(); it != surfacesA.cend(); ++it) {
        if (!keysB.contains(it.key())) droppedKeys.insert(it.key());
    }
    check(!handlesA.isEmpty(), "initial graph compiles programs into the cache");
    check(!droppedKeys.isEmpty(), "initial feedback graph allocates surfaces not owned by the replacement graph");

    backend.preparePrograms(graphB);
    const qsizetype countAfterPrepare = nm::BackendTestAccess::programCount(backend);
    check(countAfterPrepare > handlesA.size(),
          "preparePrograms() adds candidate programs without evicting the accepted graph");
    bool acceptedProgramsLiveAfterPrepare = true;
    for (unsigned int handle : handlesA) {
        acceptedProgramsLiveAfterPrepare = acceptedProgramsLiveAfterPrepare && f.glIsProgram(handle) == GL_TRUE;
    }
    check(acceptedProgramsLiveAfterPrepare,
          "preparePrograms() keeps accepted programs live before swap commit");

    backend.render(graphB, 0.0);
    f.glUseProgram(0);
    check(backend.readSurface().pixel(16, 16) == qRgba(0, 0, 255, 255),
          "replacement graph renders its expected frame after swap");

    const QList<unsigned int> handlesB = nm::BackendTestAccess::programHandles(backend);
    const QSet<unsigned int> liveProgramsB(handlesB.cbegin(), handlesB.cend());
    check(countAfterPrepare > handlesB.size(),
          "committing a replacement graph evicts retired programs from the cache");
    bool programsBLive = !handlesB.isEmpty();
    for (unsigned int handle : handlesB) programsBLive = programsBLive && f.glIsProgram(handle) == GL_TRUE;
    check(programsBLive, "committed replacement graph programs are live GL programs");
    int retiredPrograms = 0;
    bool programsAFreed = true;
    for (unsigned int handle : handlesA) {
        if (liveProgramsB.contains(handle)) continue;
        ++retiredPrograms;
        programsAFreed = programsAFreed && f.glIsProgram(handle) == GL_FALSE;
    }
    check(retiredPrograms > 0 && programsAFreed,
          "committing a replacement graph deletes retired GL programs");

    const QHash<QString, nm::GpuSurface> surfacesB = nm::BackendTestAccess::allocatedSurfaces(backend, keysB);
    QSet<unsigned int> liveTexturesB;
    for (auto it = surfacesB.cbegin(); it != surfacesB.cend(); ++it) {
        liveTexturesB.insert(it->texture);
    }
    bool droppedEvicted = true;
    bool droppedTexturesFreed = true;
    for (const QString& key : droppedKeys) {
        droppedEvicted = droppedEvicted && nm::BackendTestAccess::findSurface(backend, key) == nullptr;
        const unsigned int oldTex = surfacesA.value(key).texture;
        droppedTexturesFreed = droppedTexturesFreed && !liveTexturesB.contains(oldTex)
            && f.glIsTexture(oldTex) == GL_FALSE;
    }
    check(droppedEvicted, "committing a replacement graph evicts obsolete surface entries");
    check(droppedTexturesFreed, "committing a replacement graph deletes obsolete GL textures");

    bool cyclesOk = true;
    for (int cycle = 0; cycle < 3; ++cycle) {
        backend.render(graphA, 0.25);
        backend.render(graphA, 0.25 + 1.0 / 600.0);
        cyclesOk = cyclesOk && nm::BackendTestAccess::programCount(backend) == handlesA.size()
            && maxDifference(backend.readSurface(), expectedA2) == 0;

        backend.render(graphB, 0.0);
        cyclesOk = cyclesOk && nm::BackendTestAccess::programCount(backend) == handlesB.size()
            && backend.readSurface().pixel(16, 16) == qRgba(0, 0, 255, 255);
        for (const QString& key : droppedKeys) {
            cyclesOk = cyclesOk && nm::BackendTestAccess::findSurface(backend, key) == nullptr;
        }
    }
    check(cyclesOk, "repeated graph-swap cycles keep program counts bounded, drop obsolete surfaces, and render cleanly");
    check(f.glGetError() == GL_NO_ERROR, "graph-swap retirement cycles leave no GL error");
    check(QOpenGLContext::currentContext() == &context, "host context stays current after graph swaps");
    backend.releaseGl();
    context.doneCurrent();
}

void testRefusedCandidateRollback(nm::EffectRegistry&) {
    QTemporaryDir temp;
    const QString copiedRoot = temp.path() + QStringLiteral("/data");
    const bool copied = temp.isValid() && copyTree(kDataRoot, copiedRoot)
        && QFile::remove(copiedRoot + QStringLiteral("/shaders/effects/filter/blur/blurV.frag"));
    check(copied, "copied data tree removes filter/blur's second shader stage");
    if (!copied) return;

    nm::EffectRegistry copiedRegistry;
    copiedRegistry.loadAll(copiedRoot);
    const QSize size(32, 32);

    const nm::Graph graphAccepted = nm::compileGraph(QString::fromUtf8(kFeedback), copiedRegistry);
    const nm::Graph graphBroken = nm::compileGraph(QStringLiteral(
        "search synth, filter\nnoise().blur().write(o0)\nrender(o0)"), copiedRegistry);
    const nm::Graph graphLateFailure = nm::compileGraph(QStringLiteral(
        "search synth, filter\n"
        "solid(color: #ff0000).write(o2)\n"
        "noise(seed: 6).blur().write(o0)\n"
        "render(o0)"), copiedRegistry);
    const QImage expectedAccepted2 = renderFresh(graphAccepted, size, 2);

    QOpenGLContext context;
    context.setFormat(QSurfaceFormat::defaultFormat());
    QOffscreenSurface surface;
    if (!context.create()) {
        check(false, "rollback host context creation");
        return;
    }
    surface.setFormat(context.format());
    surface.create();
    context.makeCurrent(&surface);
    QOpenGLFunctions_4_1_Core f;
    f.initializeOpenGLFunctions();

    nm::Backend backend;
    backend.setup(&context, copiedRoot, size);
    backend.render(graphAccepted, 0.25);

    const QImage acceptedFrame1 = backend.readSurface();
    const QList<unsigned int> acceptedHandles = nm::BackendTestAccess::programHandles(backend);
    const qsizetype acceptedProgramCount = nm::BackendTestAccess::programCount(backend);
    const QSet<QString> acceptedKeys = nm::detail::graphSurfaceKeys(graphAccepted);
    const QHash<QString, nm::GpuSurface> acceptedSurfaces =
        nm::BackendTestAccess::allocatedSurfaces(backend, acceptedKeys);
    check(acceptedProgramCount > 0 && !acceptedSurfaces.isEmpty(),
          "accepted feedback graph compiles programs and allocates surfaces");

    bool prepareThrew = false;
    try {
        backend.preparePrograms(graphBroken);
    } catch (const std::exception&) {
        prepareThrew = true;
    }
    check(prepareThrew, "preparePrograms() rejects a candidate missing a shader stage");
    check(nm::BackendTestAccess::programCount(backend) == acceptedProgramCount,
          "rejected preparePrograms() leaves no partial candidate programs in the cache");
    bool acceptedProgramsLive = true;
    for (unsigned int handle : acceptedHandles) {
        acceptedProgramsLive = acceptedProgramsLive && f.glIsProgram(handle) == GL_TRUE;
    }
    check(acceptedProgramsLive, "accepted programs survive a rejected preparePrograms()");

    bool lateRenderThrew = false;
    try {
        backend.render(graphLateFailure, 0.0);
    } catch (const std::exception&) {
        lateRenderThrew = true;
    }
    check(lateRenderThrew, "render() rejects a candidate whose later pass fails to compile");
    check(nm::BackendTestAccess::programCount(backend) == acceptedProgramCount,
          "failed candidate render rolls back candidate programs");

    bool acceptedProgramsSurviveRender = true;
    for (unsigned int handle : acceptedHandles) {
        acceptedProgramsSurviveRender = acceptedProgramsSurviveRender && f.glIsProgram(handle) == GL_TRUE;
    }
    check(acceptedProgramsSurviveRender, "failed candidate render preserves accepted programs");

    bool acceptedSurfacesIntact = true;
    for (auto it = acceptedSurfaces.cbegin(); it != acceptedSurfaces.cend(); ++it) {
        const nm::GpuSurface* current = nm::BackendTestAccess::findSurface(backend, it.key());
        acceptedSurfacesIntact = acceptedSurfacesIntact && current != nullptr
            && current->texture == it->texture && current->width == it->width && current->height == it->height
            && f.glIsTexture(current->texture) == GL_TRUE;
    }
    check(acceptedSurfacesIntact, "failed candidate render preserves accepted surface handles and textures");

    const QSet<QString> lateKeys = nm::detail::graphSurfaceKeys(graphLateFailure);
    bool candidateSurfacesReclaimed = true;
    for (const QString& key : lateKeys) {
        if (acceptedSurfaces.contains(key)) continue;
        candidateSurfacesReclaimed = candidateSurfacesReclaimed
            && nm::BackendTestAccess::findSurface(backend, key) == nullptr;
    }
    check(candidateSurfacesReclaimed, "failed candidate render reclaims candidate-only surfaces");
    bool acceptedFrameUnchanged = false;
    try {
        acceptedFrameUnchanged = maxDifference(backend.readSurface(), acceptedFrame1) == 0;
    } catch (const std::exception&) {
        acceptedFrameUnchanged = false;
    }
    check(acceptedFrameUnchanged, "failed candidate render leaves accepted output frame unchanged");

    bool rerenderThrew = false;
    try {
        backend.render(graphAccepted, 0.25 + 1.0 / 600.0);
    } catch (const std::exception&) {
        rerenderThrew = true;
    }
    check(!rerenderThrew, "accepted graph keeps rendering after a refused candidate");
    bool feedbackContinued = false;
    if (!rerenderThrew) {
        try {
            feedbackContinued = maxDifference(backend.readSurface(), expectedAccepted2) == 0;
        } catch (const std::exception&) {
            feedbackContinued = false;
        }
    }
    check(feedbackContinued, "accepted feedback continues uninterrupted after candidate rollback");

    // Reshaping candidate: re-specifies accepted state surfaces at a smaller
    // size before a later pass throws; parked accepted handles and dimensions
    // must be restored and candidate additions reclaimed.
    const nm::Graph graphEmitAccepted = nm::compileGraph(QStringLiteral(
        "search synth, render\n"
        "noise(seed: 5).pointsEmit(stateSize: x128).write(o0)\n"
        "render(o0)"), copiedRegistry);
    const nm::Graph graphReshapeBroken = nm::compileGraph(QStringLiteral(
        "search synth, render, filter\n"
        "noise(seed: 5).pointsEmit(stateSize: x64).write(o0)\n"
        "noise(seed: 6).blur().write(o1)\n"
        "render(o1)"), copiedRegistry);

    nm::Backend reshapeBackend;
    reshapeBackend.setup(&context, copiedRoot, size);
    reshapeBackend.render(graphEmitAccepted, 0.0);
    const QImage emitFrame = reshapeBackend.readSurface();
    const QList<unsigned int> emitHandles = nm::BackendTestAccess::programHandles(reshapeBackend);
    const qsizetype emitProgramCount = nm::BackendTestAccess::programCount(reshapeBackend);
    const QSet<QString> emitKeys = nm::detail::graphSurfaceKeys(graphEmitAccepted);
    const QHash<QString, nm::GpuSurface> emitSurfaces =
        nm::BackendTestAccess::allocatedSurfaces(reshapeBackend, emitKeys);
    bool hasState128 = false;
    for (auto it = emitSurfaces.cbegin(); it != emitSurfaces.cend(); ++it) {
        if (it->width == 128 && it->height == 128) hasState128 = true;
    }
    check(hasState128, "accepted pointsEmit graph allocates 128x128 state surfaces");

    bool reshapeThrew = false;
    try {
        reshapeBackend.render(graphReshapeBroken, 0.0);
    } catch (const std::exception&) {
        reshapeThrew = true;
    }
    check(reshapeThrew, "reshaping candidate whose later pass cannot compile fails the render");
    check(nm::BackendTestAccess::programCount(reshapeBackend) == emitProgramCount,
          "failed reshaping candidate rolls back candidate programs");

    bool emitProgramsLive = true;
    for (unsigned int handle : emitHandles) {
        emitProgramsLive = emitProgramsLive && f.glIsProgram(handle) == GL_TRUE;
    }
    check(emitProgramsLive, "failed reshaping candidate preserves accepted programs");

    bool reshapedHandlesRestored = true;
    for (auto it = emitSurfaces.cbegin(); it != emitSurfaces.cend(); ++it) {
        const nm::GpuSurface* current = nm::BackendTestAccess::findSurface(reshapeBackend, it.key());
        reshapedHandlesRestored = reshapedHandlesRestored && current != nullptr
            && current->texture == it->texture && current->width == it->width && current->height == it->height
            && f.glIsTexture(current->texture) == GL_TRUE;
    }
    check(reshapedHandlesRestored,
          "failed reshaping candidate restores parked surface handles and original dimensions");

    const QSet<QString> reshapeKeys = nm::detail::graphSurfaceKeys(graphReshapeBroken);
    bool reshapeCandidateReclaimed = true;
    for (const QString& key : reshapeKeys) {
        if (emitSurfaces.contains(key)) continue;
        reshapeCandidateReclaimed = reshapeCandidateReclaimed
            && nm::BackendTestAccess::findSurface(reshapeBackend, key) == nullptr;
    }
    check(reshapeCandidateReclaimed, "failed reshaping candidate reclaims candidate-only surfaces");
    bool emitFrameUnchanged = false;
    try {
        emitFrameUnchanged = maxDifference(reshapeBackend.readSurface(), emitFrame) == 0;
    } catch (const std::exception&) {
        emitFrameUnchanged = false;
    }
    check(emitFrameUnchanged, "failed reshaping candidate leaves accepted output frame unchanged");

    bool emitRerenderThrew = false;
    try {
        reshapeBackend.render(graphEmitAccepted, 0.25);
    } catch (const std::exception&) {
        emitRerenderThrew = true;
    }
    check(!emitRerenderThrew, "accepted pointsEmit graph keeps rendering after reshape rollback");

    check(f.glGetError() == GL_NO_ERROR, "refused candidate rollback leaves no GL error");
    check(QOpenGLContext::currentContext() == &context, "host context stays current after rollback");
    backend.releaseGl();
    reshapeBackend.releaseGl();
    context.doneCurrent();
}

} // namespace

int main(int argc, char** argv) {
    QSurfaceFormat format;
    format.setVersion(4, 1);
    format.setProfile(QSurfaceFormat::CoreProfile);
    QSurfaceFormat::setDefaultFormat(format);
    QGuiApplication app(argc, argv);
    nm::EffectRegistry registry;
    registry.loadAll(kDataRoot);

    testFixedSteps(registry);
    testResize(registry);
    testSurfaceTexture(registry);
    testInterleavedOwnedContexts(registry);
    testOwnedTeardown(registry);
    testHostContextTeardown(registry);
    testGraphSwapResourceRetirement(registry);
    testRefusedCandidateRollback(registry);

    std::printf("%s (%d failure%s)\n", g_failures == 0 ? "ALL PASS" : "FAILED", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
