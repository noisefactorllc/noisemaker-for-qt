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
#include <QImage>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions_4_1_Core>
#include <QRegularExpression>
#include <QSurfaceFormat>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <vector>

namespace nm {
struct BackendTestAccess {
    static unsigned int firstProgramUboBuffer(const Backend& backend) {
        for (auto it = backend.m_programs.cbegin(); it != backend.m_programs.cend(); ++it) {
            if (it->hasUbo && it->uboBuffer != 0) return it->uboBuffer;
        }
        return 0;
    }
    static QList<unsigned int> programHandles(const Backend& backend) {
        QList<unsigned int> out;
        for (auto it = backend.m_programs.cbegin(); it != backend.m_programs.cend(); ++it) {
            out.append(it->handle);
        }
        return out;
    }
    static int programCount(const Backend& backend) { return backend.m_programs.size(); }
    static QSet<QString> surfaceKeys(const Backend& backend) { return backend.m_surfaces->surfaceKeys(); }
    static const QSet<unsigned int>& deletedTextureNames(const Backend& backend) {
        return backend.m_surfaces->m_deletedTextureNames;
    }
    static const GpuSurface* findSurface(const Backend& backend, const QString& key) {
        return backend.m_surfaces->find(key);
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

void testUboRelease(nm::EffectRegistry& registry) {
    QOpenGLContext context;
    context.setFormat(QSurfaceFormat::defaultFormat());
    QOffscreenSurface surface;
    if (!context.create()) {
        check(false, "UBO host context creation");
        return;
    }
    surface.setFormat(context.format());
    surface.create();
    context.makeCurrent(&surface);
    QOpenGLFunctions_4_1_Core f;
    f.initializeOpenGLFunctions();

    const nm::Graph graph = nm::compileGraph(QStringLiteral(
        "search synth\nremap(bgColor: #336699, bgAlpha: 1).write(o0)\nrender(o0)"), registry);
    nm::Backend backend;
    backend.setup(&context, kDataRoot, QSize(32, 32));
    backend.render(graph, 0.0);
    const GLuint ubo = nm::BackendTestAccess::firstProgramUboBuffer(backend);
    check(ubo != 0, "a graph with the std140 UBO effect compiles a program with a uniform block buffer");
    backend.releaseGl();
    backend.releaseGl(); // idempotent
    check(f.glIsBuffer(ubo) == GL_FALSE,
          "releaseGl() deletes the compiled program's uniform block buffer with the program");
    check(f.glGetError() == GL_NO_ERROR, "the UBO release cycle leaves no GL error");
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

void testProgramEviction(nm::EffectRegistry& registry) {
    QOpenGLContext context;
    context.setFormat(QSurfaceFormat::defaultFormat());
    QOffscreenSurface surface;
    if (!context.create()) {
        check(false, "eviction host context creation");
        return;
    }
    surface.setFormat(context.format());
    surface.create();
    context.makeCurrent(&surface);
    QOpenGLFunctions_4_1_Core f;
    f.initializeOpenGLFunctions();

    const nm::Graph graphA = nm::compileGraph(QString::fromUtf8(kFeedback), registry);
    const nm::Graph graphB = nm::compileGraph(QStringLiteral(
        "search synth, filter\nsolid(color: #000000).text(text: \"x\").write(o0)\nrender(o0)"), registry);
    nm::Backend backend;
    backend.setup(&context, kDataRoot, QSize(32, 32));

    backend.render(graphA, 0.0);
    const QList<unsigned int> handlesA = nm::BackendTestAccess::programHandles(backend);
    check(!handlesA.isEmpty(), "the first graph compiles programs into the cache");

    backend.preparePrograms(graphB);
    const int countAfterPrepare = nm::BackendTestAccess::programCount(backend);
    check(countAfterPrepare > handlesA.size(),
          "the candidate graph's programs join the running graph's in the cache");

    backend.render(graphB, 0.0);
    f.glUseProgram(0);
    const QList<unsigned int> handlesAfterRender = nm::BackendTestAccess::programHandles(backend);
    const QSet<unsigned int> liveAfterRender(handlesAfterRender.cbegin(), handlesAfterRender.cend());
    check(countAfterPrepare > handlesAfterRender.size(),
          "rendering a committed second graph evicts the previous graph's left-behind programs");
    bool live = true;
    for (unsigned int handle : handlesAfterRender) live = live && f.glIsProgram(handle) == GL_TRUE;
    check(live, "the committed second graph's programs are live GL programs");
    bool freed = true;
    for (unsigned int handle : handlesA) {
        if (liveAfterRender.contains(handle)) continue;
        freed = freed && f.glIsProgram(handle) == GL_FALSE;
    }
    check(freed, "rendering a second graph releases the first graph's programs");
    check(f.glGetError() == GL_NO_ERROR, "the graph-switch cycles leave no GL error");
    check(QOpenGLContext::currentContext() == &context, "the host context stays current");
    context.doneCurrent();
}

void testProgramRollback(nm::EffectRegistry&) {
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

    QTemporaryDir temp;
    const QString copiedRoot = temp.path() + QStringLiteral("/data");
    const bool copied = copyTree(QStringLiteral("qt/noisemaker"), copiedRoot)
        && QFile::remove(copiedRoot + QStringLiteral("/shaders/effects/filter/blur/blurV.frag"));
    check(copied, "a copied data tree without filter/blur's second shader stage");

    nm::EffectRegistry copiedRegistry;
    copiedRegistry.loadAll(copiedRoot);
    const nm::Graph graphAccepted = nm::compileGraph(QString::fromUtf8(kFeedback), copiedRegistry);
    const nm::Graph graphBroken = nm::compileGraph(QStringLiteral(
        "search synth, filter\nnoise().blur().write(o0)\nrender(o0)"), copiedRegistry);

    nm::Backend backend;
    backend.setup(&context, copiedRoot, QSize(32, 32));
    backend.render(graphAccepted, 0.0);
    const QList<unsigned int> acceptedHandles = nm::BackendTestAccess::programHandles(backend);
    const int acceptedCount = nm::BackendTestAccess::programCount(backend);
    check(acceptedCount > 0, "the running graph compiles its accepted programs");
    const QSet<QString> acceptedSurfaceKeys = nm::BackendTestAccess::surfaceKeys(backend);
    QHash<QString, unsigned int> acceptedSurfaceHandles;
    for (const QString& key : acceptedSurfaceKeys) {
        if (const nm::GpuSurface* s = nm::BackendTestAccess::findSurface(backend, key)) {
            acceptedSurfaceHandles.insert(key, s->texture);
        }
    }

    bool threw = false;
    try {
        backend.preparePrograms(graphBroken);
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, "preparePrograms rejects the graph whose shader stage file is missing");
    check(nm::BackendTestAccess::programCount(backend) == acceptedCount,
          "a rejected candidate leaves no compiled programs in the cache");
    bool live = true;
    for (unsigned int handle : acceptedHandles) live = live && f.glIsProgram(handle) == GL_TRUE;
    check(live, "the accepted graph's programs survive the rejected recompile");
    // reference swapGraph's refused-swap contract (0c96a71a): the accepted
    // graph's GPU resources survive intact. The rejected candidate never
    // commits, so the prune sees no committed-graph change.
    bool surfacesLive = !acceptedSurfaceKeys.isEmpty();
    for (const QString& key : acceptedSurfaceKeys) {
        const nm::GpuSurface* s = nm::BackendTestAccess::findSurface(backend, key);
        surfacesLive = surfacesLive && s != nullptr && s->texture == acceptedSurfaceHandles.value(key)
            && f.glIsTexture(s->texture) == GL_TRUE;
    }
    check(surfacesLive, "the accepted graph's surfaces survive the rejected recompile");
    // reference swapGraph's failure path (0c96a71a) also covers a candidate
    // that fails mid-render: the swap records the reclamation at commit and
    // runs it only after the candidate's passes execute, so a pass that
    // throws leaves the accepted graph's resources intact and the
    // candidate's additions reclaimed.
    const nm::Graph graphLateFailure = nm::compileGraph(QStringLiteral(
        "search synth, filter\n"
        "solid(color: #ff0000).write(o2)\n"
        "noise(seed: 6).blur().write(o0)\n"
        "render(o0)"), copiedRegistry);
    bool renderThrew = false;
    try {
        backend.render(graphLateFailure, 0.0);
    } catch (const std::exception&) {
        renderThrew = true;
    }
    check(renderThrew, "a candidate whose later pass cannot compile fails the render");
    check(nm::BackendTestAccess::surfaceKeys(backend) == acceptedSurfaceKeys,
          "a failed candidate render leaves the accepted graph's surface set");
    bool handlesUnchanged = true;
    for (const QString& key : acceptedSurfaceKeys) {
        const nm::GpuSurface* s = nm::BackendTestAccess::findSurface(backend, key);
        handlesUnchanged = handlesUnchanged && s != nullptr
            && s->texture == acceptedSurfaceHandles.value(key);
    }
    check(handlesUnchanged, "a failed candidate render preserves the accepted surfaces' textures");
    bool programsLive = true;
    for (unsigned int handle : acceptedHandles) {
        programsLive = programsLive && f.glIsProgram(handle) == GL_TRUE;
    }
    check(programsLive, "a failed candidate render preserves the accepted programs");
    bool rerenderThrew = false;
    try {
        backend.render(graphAccepted, 0.5);
    } catch (const std::exception&) {
        rerenderThrew = true;
    }
    check(!rerenderThrew, "the accepted graph renders after the failed candidate render");
    // reference lifecycle test 'a swap refused mid-rebuild restores the
    // accepted graph and its GPU resources' (0c96a71a): the candidate
    // re-specs an accepted surface at a smaller size (the pointsEmit state
    // globals are stateSize-sized) before a later pass throws; the parked
    // accepted records must come back with the same handles, and the
    // candidate's additions must be reclaimed.
    const nm::Graph graphReshape = nm::compileGraph(QStringLiteral(
        "search synth, render, points, filter\n"
        "noise(seed: 5).pointsEmit(stateSize: x64).write(o0)\n"
        "noise(seed: 6).blur().write(o1)\n"
        "render(o1)"), copiedRegistry);
    const QImage frameBeforeReshape = backend.readSurface();
    bool reshapeThrew = false;
    try {
        backend.render(graphReshape, 0.0);
    } catch (const std::exception&) {
        reshapeThrew = true;
    }
    check(reshapeThrew, "the reshaping candidate's late pass fails the render");
    check(nm::BackendTestAccess::surfaceKeys(backend) == acceptedSurfaceKeys,
          "a failed reshaping candidate leaves the accepted graph's surface set");
    bool reshapedHandlesUnchanged = true;
    for (const QString& key : acceptedSurfaceKeys) {
        const nm::GpuSurface* s = nm::BackendTestAccess::findSurface(backend, key);
        reshapedHandlesUnchanged = reshapedHandlesUnchanged && s != nullptr
            && s->texture == acceptedSurfaceHandles.value(key);
    }
    check(reshapedHandlesUnchanged,
          "a failed reshaping candidate hands the accepted surfaces back with the same handles");
    check(backend.readSurface() == frameBeforeReshape,
          "a failed reshaping render leaves the accepted output selection and its cached frame");
    check(f.glGetError() == GL_NO_ERROR, "the rejected recompile leaves no GL error");
    check(QOpenGLContext::currentContext() == &context, "the host context stays current");
    context.doneCurrent();
}

void testSurfaceEviction(nm::EffectRegistry& registry) {
    // reference Pipeline.pruneReplacedResources + _activeSurfaceNames
    // (0c96a71a): when a graph replaces the committed one on the same
    // Backend, the surfaces the previous graph owned and the new one does
    // not are reclaimed — the texture/surface half of the program eviction
    // testProgramEviction covers. The two graphs below own disjoint dynamic
    // surfaces: the feedback graph double-buffers o1 (hazard rule), the
    // solid graph presents o0.
    QOpenGLContext context;
    context.setFormat(QSurfaceFormat::defaultFormat());
    QOffscreenSurface surface;
    if (!context.create()) {
        check(false, "surface eviction host context creation");
        return;
    }
    surface.setFormat(context.format());
    surface.create();
    context.makeCurrent(&surface);
    QOpenGLFunctions_4_1_Core f;
    f.initializeOpenGLFunctions();

    const nm::Graph graphA = nm::compileGraph(QString::fromUtf8(kFeedback), registry);
    const nm::Graph graphB = nm::compileGraph(QStringLiteral(
        "search synth\nsolid(color: #0000ff).write(o0)\nrender(o0)"), registry);
    nm::Backend backend;
    backend.setup(&context, kDataRoot, QSize(32, 32));

    backend.render(graphA, 0.0);
    const QSet<QString> keysA = nm::BackendTestAccess::surfaceKeys(backend);
    check(!keysA.isEmpty(), "the first graph allocates its surfaces");
    QHash<QString, unsigned int> handlesA;
    for (const QString& key : keysA) {
        if (const nm::GpuSurface* s = nm::BackendTestAccess::findSurface(backend, key)) {
            handlesA.insert(key, s->texture);
        }
    }

    backend.render(graphB, 0.0);
    const QSet<QString> keysB = nm::BackendTestAccess::surfaceKeys(backend);
    const QSet<QString> dropped = keysA - keysB;
    const QSet<QString> created = keysB - keysA;
    check(!dropped.isEmpty() && !created.isEmpty(),
          "the two graphs own different surface sets");
    bool gone = true;
    for (const QString& key : dropped) gone = gone && !nm::BackendTestAccess::findSurface(backend, key);
    check(gone, "rendering a committed second graph drops the previous graph's surface entries");
    bool freed = true;
    const QSet<unsigned int> deletedNames = nm::BackendTestAccess::deletedTextureNames(backend);
    for (const QString& key : dropped) {
        freed = freed && deletedNames.contains(handlesA.value(key));
    }
    check(freed, "rendering a second graph deletes the dropped surfaces' GL textures");
    bool kept = true;
    for (const QString& key : keysA & keysB) {
        kept = kept && nm::BackendTestAccess::findSurface(backend, key) != nullptr;
    }
    check(kept, "surfaces both graphs declare survive the switch");

    // Alternating swaps stay bounded: every render of a graph restores that
    // graph's dynamic surfaces and never accumulates beyond the union of
    // the two graphs' sets. Base display surfaces (o0-o7, geo0-7, vol0-7)
    // are permanent fixtures the reference's createSurfaces allocates for
    // every graph, so one created by the other graph may linger; every
    // dynamic surface the current graph does not own must be gone.
    static const QRegularExpression baseSurfacePattern(
        QStringLiteral("^global_(o|geo|vol)[0-7](#a|#b)?$"));
    const auto dynamicKeys = [](const QSet<QString>& keys) {
        QSet<QString> out;
        for (const QString& k : keys) {
            if (!baseSurfacePattern.match(k).hasMatch()) out.insert(k);
        }
        return out;
    };
    const QSet<QString> unionKeys = keysA | keysB;
    bool bounded = true;
    for (int cycle = 0; cycle < 3; ++cycle) {
        backend.render(graphA, 0.0);
        const QSet<QString> backA = nm::BackendTestAccess::surfaceKeys(backend);
        bounded = bounded && (backA - unionKeys).isEmpty()
            && dynamicKeys(backA) == dynamicKeys(keysA);
        backend.render(graphB, 0.0);
        const QSet<QString> backB = nm::BackendTestAccess::surfaceKeys(backend);
        bounded = bounded && (backB - unionKeys).isEmpty()
            && dynamicKeys(backB) == dynamicKeys(keysB);
    }
    check(bounded, "alternating graph swaps reclaim each side's stale dynamic surfaces");
    check(f.glGetError() == GL_NO_ERROR, "the surface eviction cycles leave no GL error");
    check(QOpenGLContext::currentContext() == &context, "the host context stays current");
    context.doneCurrent();
}

} // namespace

void testPassViewportAndClear(nm::EffectRegistry& registry) {
    // reference 26a49581 + a3d53a4d: a pass with clear:true wipes its bound
    // colour attachments to transparent black, and an authored pass viewport
    // clips the draw to the resolved box on the presented surface.
    nm::Graph graph = nm::compileGraph(QStringLiteral(
        "search synth\nsolid(color: #00ff00).write(o0)\nrender(o0)"), registry);
    // The DSL-compiled graph has no authored viewport or clear (the solid
    // effect defines neither), so the compiled render must first reproduce
    // the unmodified frame. Then the test authors a viewport box and a clear
    // directly on the passes, the way the reference's manual-graph contract
    // accepts an already-numeric box.
    nm::Backend backend;
    backend.setup(nullptr, kDataRoot, QSize(32, 16));
    backend.render(graph, 0.25);
    const QImage plain = backend.readSurface();
    check(!plain.isNull() && plain.pixelColor(16, 8).alpha() == 255,
          "the unmodified graph presents the solid normally");

    // Author a half-screen viewport (numeric box, the legacy passthrough
    // contract) plus clear on the LAST pass -- the presented blit.
    nm::Pass& blit = graph.passes.last();
    blit.clear = QJsonValue(true);
    blit.viewport = QJsonValue(QJsonObject{{"x", 0}, {"y", 0}, {"w", 16}, {"h", 8}});
    backend.render(graph, 0.25);
    const QImage clipped = backend.readSurface();
    // readSurface() flips to top-down, so the GL box (x 0..15, y 0..7) is
    // the image's LEFT-BOTTOM quadrant.
    check(clipped.pixelColor(8, 12).alpha() == 255,
          "inside the authored viewport box the pass still draws the solid");
    check(clipped.pixelColor(24, 8).alpha() == 0 && clipped.pixelColor(8, 4).alpha() == 0,
          "outside the authored viewport box the clear left the surface transparent");

    // restore passthrough: without the authored viewport the same graph
    // renders as before (no viewport branch takes the authored path).
    blit.clear = QJsonValue();
    blit.viewport = QJsonValue();
    backend.render(graph, 0.25);
    check(maxDifference(backend.readSurface(), plain) == 0,
          "removing the authored viewport and clear restores the unmodified frame");

    nm::Graph scoped = nm::compileGraph(QStringLiteral(
        "search synth\nsolid(color: #00ff00).write(o0)\nrender(o0)"), registry);
    nm::Pass& solidPass = scoped.passes.first();
    solidPass.viewport = QJsonValue(QJsonObject{{"width", QJsonObject{{"param", "size"}}}});
    solidPass.uniforms.insert(QStringLiteral("size"), 8.0);
    nm::Pass& scopedBlit = scoped.passes.last();
    scopedBlit.uniforms.insert(QStringLiteral("size"), 16.0);

    nm::Backend scopedBackend;
    scopedBackend.setup(nullptr, kDataRoot, QSize(32, 16));
    scopedBackend.render(scoped, 0.25);
    const QImage perPass = scopedBackend.readSurface();
    check(perPass.pixelColor(4, 8).alpha() == 255,
          "the solid pass drew inside its own 8-wide viewport box");
    check(perPass.pixelColor(12, 8).alpha() == 0,
          "the solid pass did not draw past its own 8-wide box (a frame-wide "
          "uniform merge would have resolved 16 columns)");
    check(perPass.pixelColor(24, 8).alpha() == 0,
          "the blit presents only what the solid pass wrote");
}

int main(int argc, char** argv) {
    QSurfaceFormat format;
    format.setVersion(4, 1);
    format.setProfile(QSurfaceFormat::CoreProfile);
    QSurfaceFormat::setDefaultFormat(format);
    QGuiApplication app(argc, argv);
    nm::EffectRegistry registry;
    registry.loadAll(kDataRoot);

    testResize(registry);
    testSurfaceTexture(registry);
    testInterleavedOwnedContexts(registry);
    testOwnedTeardown(registry);
    testHostContextTeardown(registry);
    testUboRelease(registry);
    testProgramEviction(registry);
    testProgramRollback(registry);
    testSurfaceEviction(registry);
    testPassViewportAndClear(registry);

    std::printf("%s (%d failure%s)\n", g_failures == 0 ? "ALL PASS" : "FAILED", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
