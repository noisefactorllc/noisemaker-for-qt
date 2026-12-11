#include "async_overlay.h"

#include "backend.h"
#include "graph.h"
#include "stroke_canvas.h"

#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>
#include <QSemaphore>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>
#include <thread>
#include <time.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <sys/qos.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#endif

namespace nm {

namespace {

// Called first on a background trace's worker thread (GAP-038). Lower its
// priority relative to the renderer, but keep the trace able to finish.
// Linux uses the fair scheduler with nice 19: SCHED_IDLE can starve the
// trace while a software renderer keeps presenting frames. macOS uses
// utility QoS, and Windows uses the lowest normal thread priority.
void lowerTraceThreadPriority() {
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#elif defined(__linux__)
    sched_param param{};
    param.sched_priority = 0;
    pthread_setschedparam(pthread_self(), SCHED_OTHER, &param);
    setpriority(PRIO_PROCESS, 0, 19);
#endif
}

std::int64_t traceCpuNanoseconds() {
#if defined(_WIN32)
    FILETIME creation, exit, kernel, user;
    if (GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) {
        const auto ticks = [](const FILETIME& value) {
            return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
        };
        return static_cast<std::int64_t>((ticks(kernel) + ticks(user)) * 100);
    }
#elif defined(CLOCK_THREAD_CPUTIME_ID)
    timespec value{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) == 0) {
        return static_cast<std::int64_t>(value.tv_sec) * 1000000000 + value.tv_nsec;
    }
#endif
    return -1;
}

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// ECMAScript StringToNumber for decimal strings and Infinity. Other strings
// are NaN here; JavaScript also reads 0x, 0o and 0b integer strings, which
// the DSL does not produce for seed or density.
double stringToNumber(const QString& text) {
    // Not static: background traces call this from worker threads.
    const QRegularExpression decimal(QStringLiteral("^[+-]?(\\d+\\.?\\d*|\\.\\d+)([eE][+-]?\\d+)?$"));
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return 0.0;
    if (trimmed == QStringLiteral("Infinity") || trimmed == QStringLiteral("+Infinity")) {
        return std::numeric_limits<double>::infinity();
    }
    if (trimmed == QStringLiteral("-Infinity")) return -std::numeric_limits<double>::infinity();
    if (!decimal.match(trimmed).hasMatch()) return kNaN;
    return trimmed.toDouble();
}

// ECMAScript ToNumber for a JSON value (arrays through Array.prototype.join).
double jsToNumber(const QJsonValue& value) {
    switch (value.type()) {
    case QJsonValue::Null: return 0.0;
    case QJsonValue::Bool: return value.toBool() ? 1.0 : 0.0;
    case QJsonValue::Double: return value.toDouble();
    case QJsonValue::String: return stringToNumber(value.toString());
    case QJsonValue::Array: {
        const QJsonArray array = value.toArray();
        if (array.isEmpty()) return 0.0;
        if (array.size() > 1) return kNaN; // "a,b" is not a number
        const QJsonValue element = array.at(0);
        if (element.isNull() || element.isUndefined()) return 0.0; // join() writes ""
        if (element.isBool()) return kNaN;                           // "true" / "false"
        return jsToNumber(element);
    }
    default: return kNaN; // an object ("[object Object]") or undefined
    }
}

bool jsTruthy(const QJsonValue& value) {
    switch (value.type()) {
    case QJsonValue::Bool: return value.toBool();
    case QJsonValue::Double: {
        const double d = value.toDouble();
        return d != 0.0 && !std::isnan(d);
    }
    case QJsonValue::String: return !value.toString().isEmpty();
    case QJsonValue::Array:
    case QJsonValue::Object: return true;
    default: return false; // null or undefined
    }
}

// `params.seed || 1`
double seedParam(const QJsonObject& params) {
    const QJsonValue seed = params.value(QStringLiteral("seed"));
    return jsTruthy(seed) ? jsToNumber(seed) : 1.0;
}

// `params.density !== undefined ? params.density : fallback`
double densityParam(const QJsonObject& params, double fallback) {
    const QJsonValue density = params.value(QStringLiteral("density"));
    return density.isUndefined() ? fallback : jsToNumber(density);
}

double jsMax(double a, double b) {
    if (std::isnan(a) || std::isnan(b)) return kNaN;
    return std::max(a, b);
}

const QString kOverlayTex = QStringLiteral("overlayTex");

// shaders/effects/filter/fibers/definition.js asyncInit.
TraceResult fibers(StrokeCanvas& canvas, const QJsonObject& params,
                   const std::function<bool()>& isCancelled, const std::function<void()>& progress) {
    const double width = static_cast<double>(canvas.width());
    const double seed = seedParam(params);
    const double density = densityParam(params, 0.5);
    // Python reference: 4 layers of chaotic worms; density scales the count.
    const double baseDensity = 0.5 + density * 2.0;
    for (int layer = 0; layer < 4; ++layer) {
        if (isCancelled && isCancelled()) return TraceResult::Cancelled;
        const double layerSeed = seed * 1000.0 + static_cast<double>(layer) * 137.0;
        WormTraceOptions opts;
        opts.width = canvas.width();
        opts.height = canvas.height();
        opts.seed = layerSeed;
        opts.density = baseDensity;
        opts.kink = 5.0 + std::fmod(layerSeed, 5.0);
        opts.stride = 0.75;
        opts.strideDeviation = 0.125;
        opts.duration = 1.0;
        opts.behavior = WormBehavior::Chaotic;
        opts.flowFreq = 4.0;
        opts.lineWidth = jsMax(1.5, width / 384.0);
        opts.colorFn = [](SeededRng& rng, int) {
            WormColor color;
            color.r = std::floor(rng.nextFloat() * 200.0 + 55.0);
            color.g = std::floor(rng.nextFloat() * 200.0 + 55.0);
            color.b = std::floor(rng.nextFloat() * 200.0 + 55.0);
            color.a = 0.5;
            return color;
        };
        const TraceResult result = traceWorms(canvas, opts, isCancelled, progress);
        if (result != TraceResult::Completed) return result;
    }
    return TraceResult::Completed;
}

// shaders/effects/filter/scratches/definition.js asyncInit.
TraceResult scratches(StrokeCanvas& canvas, const QJsonObject& params,
                      const std::function<bool()>& isCancelled, const std::function<void()>& progress) {
    const double width = static_cast<double>(canvas.width());
    const double seed = seedParam(params);
    const double density = densityParam(params, 0.3);
    // Python reference: 4 layers alternating obedient/unruly, low kink.
    for (int layer = 0; layer < 4; ++layer) {
        if (isCancelled && isCancelled()) return TraceResult::Cancelled;
        const double layerSeed = seed * 1000.0 + static_cast<double>(layer) * 251.0;
        const bool isObedient = std::fmod(layerSeed, 2.0) == 0.0;
        WormTraceOptions opts;
        opts.width = canvas.width();
        opts.height = canvas.height();
        opts.seed = layerSeed;
        opts.density = 0.1 + density * 0.4;
        opts.kink = 0.125 + std::fmod(layerSeed, 50.0) / 400.0;
        opts.stride = 0.75;
        opts.strideDeviation = 0.5;
        opts.duration = 2.0 + std::fmod(layerSeed, 3.0);
        opts.behavior = isObedient ? WormBehavior::Obedient : WormBehavior::Unruly;
        opts.flowFreq = 2.0 + std::fmod(layerSeed, 3.0);
        opts.lineWidth = jsMax(0.5, width / 1024.0);
        opts.colorFn = [](SeededRng&, int) {
            WormColor color;
            color.r = 255.0;
            color.g = 255.0;
            color.b = 255.0;
            color.a = 1.0;
            return color;
        };
        const TraceResult result = traceWorms(canvas, opts, isCancelled, progress);
        if (result != TraceResult::Completed) return result;
    }
    return TraceResult::Completed;
}

// shaders/effects/filter/strayHair/definition.js asyncInit.
TraceResult strayHair(StrokeCanvas& canvas, const QJsonObject& params,
                      const std::function<bool()>& isCancelled, const std::function<void()>& progress) {
    const double width = static_cast<double>(canvas.width());
    const double seed = seedParam(params);
    const double density = densityParam(params, 0.5);
    // Python reference: one layer of sparse unruly worms, dark strands.
    const double layerSeed = seed * 1000.0 + 42.0;
    WormTraceOptions opts;
    opts.width = canvas.width();
    opts.height = canvas.height();
    opts.seed = layerSeed;
    opts.density = 0.001 + density * 0.004;
    opts.kink = 5.0 + std::fmod(layerSeed, 45.0);
    opts.stride = 0.5;
    opts.strideDeviation = 0.25;
    opts.duration = 8.0 + std::fmod(layerSeed, 8.0);
    opts.behavior = WormBehavior::Unruly;
    opts.flowFreq = 4.0;
    opts.lineWidth = jsMax(1.0, width / 400.0);
    opts.colorFn = [](SeededRng& rng, int) {
        WormColor color;
        color.r = std::floor(rng.nextFloat() * 30.0);
        color.g = std::floor(rng.nextFloat() * 30.0);
        color.b = std::floor(rng.nextFloat() * 30.0);
        color.a = 0.666;
        return color;
    };
    return traceWorms(canvas, opts, isCancelled, progress);
}

using AsyncInitFn = TraceResult (*)(StrokeCanvas&, const QJsonObject&, const std::function<bool()>&,
                                    const std::function<void()>&);

AsyncInitFn asyncInitFor(const QString& effectKey) {
    if (effectKey == QStringLiteral("filter.fibers")) return &fibers;
    if (effectKey == QStringLiteral("filter.scratches")) return &scratches;
    if (effectKey == QStringLiteral("filter.strayHair")) return &strayHair;
    return nullptr;
}

} // namespace

bool hasAsyncInit(const QString& effectKey) {
    return asyncInitFor(effectKey) != nullptr;
}

QStringList asyncInitTextures(const QString& effectKey) {
    if (!hasAsyncInit(effectKey)) return {};
    return {kOverlayTex};
}

QJsonObject asyncInitParams(const QString& effectKey, const QJsonObject& uniforms) {
    if (!hasAsyncInit(effectKey)) return {};
    // reference _compiledAsyncParams (fbe0ff3f): a node's compiled pass
    // uniforms supply its params, with the effect's globals defaults as the
    // last fallback, and _startAsyncInit draws an automation descriptor from
    // the param's definition default (3bae8ea0). Node-compiled values win
    // over host globals: setUniform() keeps both in sync for uniforms the
    // host sets, and a node's own DSL arguments must not be clobbered by an
    // unrelated global. seed and density are the non-alpha globals of all
    // three effects, and the only params they read.
    const QStringList read = {QStringLiteral("seed"), QStringLiteral("density")};
    const double densityDefault = effectKey == QStringLiteral("filter.scratches") ? 0.3 : 0.5;
    QJsonObject params;
    for (const QString& name : read) {
        const QJsonValue value = uniforms.value(name);
        // `?? spec.default` also takes the default for null, as JavaScript
        // does; an object is an automation descriptor (3bae8ea0).
        if (value.isObject() || value.isUndefined() || value.isNull()) {
            params.insert(name, name == QStringLiteral("seed") ? 1.0 : densityDefault);
        } else {
            params.insert(name, value);
        }
    }
    return params;
}

TraceResult runAsyncInit(const QString& effectKey, StrokeCanvas& canvas, const QJsonObject& params,
                         const std::function<bool()>& isCancelled,
                         const std::function<void(const QString&)>& onUpdate) {
    const AsyncInitFn fn = asyncInitFor(effectKey);
    if (!fn) return TraceResult::Failed;
    // The reference creates the canvas, clears it and uploads it once
    // before tracing.
    canvas.clear();
    if (onUpdate) onUpdate(kOverlayTex);
    std::function<void()> progress;
    if (onUpdate) progress = [&onUpdate] { onUpdate(kOverlayTex); };
    return fn(canvas, params, isCancelled, progress);
}

std::vector<std::uint8_t> generateAsyncOverlay(const QString& effectKey, QSize size,
                                               const QJsonObject& params) {
    if (size.width() <= 0 || size.height() <= 0) return {};
    StrokeCanvas canvas(size.width(), size.height());
    runAsyncInit(effectKey, canvas, params);
    return canvas.unpremultipliedRgba8();
}

QStringList asyncOverlayTextureIds(const Graph& graph) {
    QStringList ids;
    QSet<QString> seen;
    for (const Pass& pass : graph.passes) {
        if (pass.effectKey.isEmpty() || pass.nodeId.isEmpty() || seen.contains(pass.nodeId)) continue;
        seen.insert(pass.nodeId);
        for (const QString& name : asyncInitTextures(pass.effectKey)) {
            ids.append(pass.nodeId + QLatin1Char('_') + name);
        }
    }
    return ids;
}

// A background trace. effectKey, size and params belong to the render
// thread; the worker thread traces its own deep copies of them. The worker
// writes pixels, completed, done and its wait flag. The render thread reads
// pixels and completed only after it sees done.
//
// done is the worker's last access to the Job: it frees its canvas and its
// copies first, so after done it only returns. The render thread therefore
// never joins an ended worker (release()): a join waits until the worker
// thread has exited, and a worker at its lowered priority
// (lowerTraceThreadPriority) can wait for a CPU behind every rasterizer
// thread first. Only wait(), clear() and the destructor join.
struct AsyncOverlays::FrameGate {
    std::atomic<bool> rendering{false};
    std::atomic<std::uint64_t> serial{0};
    std::atomic<std::int64_t> credit{0};
    std::chrono::steady_clock::time_point started;
    const double cores = std::max(1u, std::thread::hardware_concurrency());

    std::int64_t ceiling() const {
        return static_cast<std::int64_t>((1e9 / 60.0) * cores / (3.0 * cores + 1.0));
    }
    void grant() {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started).count();
        // One aggregate share: its ideal frame-time cost is 1/(3N),
        // below the contract's 1/(2N) allowance for N hardware threads.
        const double share = cores / (3.0 * cores + 1.0);
        const auto earned = static_cast<std::int64_t>(elapsed * share);
        auto current = credit.load();
        while (!credit.compare_exchange_weak(current, std::min(ceiling(), current + earned))) {}
    }
};

struct AsyncOverlays::Job {
    QString effectKey;
    QSize size;
    QJsonObject params;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> done{false};
    std::atomic<bool> waiting{false};
    QSemaphore wake;
    std::chrono::steady_clock::time_point lastCheckpoint;
    std::int64_t lastCpu = -1;
    std::uint64_t lastSerial = 0;
    bool measured = false;
    bool lastRendering = false;
    bool completed = false; // traced to the end (not cancelled)
    // The overlay's rows in texture order, bottom row first: the worker
    // flips them, so the upload copies them as they are.
    std::vector<std::uint8_t> pixels;
    // The latest in-trace canvas, in texture order: the worker snapshots it
    // wherever the reference calls updateTexture (337ca631 coalesces those
    // calls per texture), the render thread uploads at most one per
    // rendered frame, and a superseded trace's pending snapshot is dropped
    // with the job. The mutex orders the worker's writes against the
    // render thread's take.
    std::mutex snapshotMutex;
    std::vector<std::uint8_t> snapshot;
    bool snapshotPending = false;
    // The worker's own budget for its snapshot cadence, in trace CPU time:
    // a full-canvas straight-alpha conversion costs about as much as the
    // trace spends between two checkpoints, so the worker takes at most one
    // snapshot per interval of its own CPU, whatever the host's pace. The
    // render thread still flushes a latest state every frame. Worker-only
    // field.
    static constexpr std::int64_t kSnapshotCpuInterval = 1000 * 1000 * 1000;
    std::int64_t lastSnapshotCpu = -1;

    // Moves the pending snapshot out, or reports none.
    bool takeSnapshot(std::vector<std::uint8_t>& out) {
        const std::lock_guard<std::mutex> lock(snapshotMutex);
        if (!snapshotPending) return false;
        snapshotPending = false;
        out = std::move(snapshot);
        snapshot.clear();
        return true;
    }

    // Re-baselines the CPU accounting after worker work the frame gate does
    // not budget: the snapshot copy is upload-path work (the reference does
    // it on the browser's upload path, not on the trace's own thread), so
    // the next checkpoint charges only the CPU spent after it.
    void rebaseCpu(FrameGate& gate) {
        lastSerial = gate.serial.load();
        lastRendering = gate.rendering.load();
        lastCheckpoint = std::chrono::steady_clock::now();
        lastCpu = traceCpuNanoseconds();
        measured = true;
    }
    std::thread thread;

    bool cancelledOrWait(FrameGate& gate) {
        const auto now = std::chrono::steady_clock::now();
        const auto cpu = traceCpuNanoseconds();
        const bool rendering = gate.rendering.load();
        const auto serial = gate.serial.load();
        if (measured && (lastRendering || rendering || serial != lastSerial)) {
            if (cpu >= 0 && lastCpu >= 0) {
                gate.credit.fetch_sub(std::max<std::int64_t>(0, cpu - lastCpu));
            } else {
                // A failed CPU clock must not turn descheduling into growing
                // debt. Bound the fallback to one frame's aggregate credit.
                const auto spent = std::min(gate.ceiling(), std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now - lastCheckpoint).count());
                auto current = gate.credit.load();
                while (!gate.credit.compare_exchange_weak(current,
                    std::max(std::min(current, -gate.ceiling()), current - spent))) {}
            }
        }
        const auto paused = [&] { return gate.rendering.load() && gate.credit.load() <= 0; };
        while (!cancelled.load(std::memory_order_acquire) && paused()) {
            waiting.store(true);
            if (!cancelled.load(std::memory_order_acquire) && paused()) wake.acquire();
            waiting.store(false);
        }
        lastSerial = gate.serial.load();
        lastRendering = gate.rendering.load();
        lastCheckpoint = std::chrono::steady_clock::now();
        lastCpu = traceCpuNanoseconds();
        measured = true;
        return cancelled.load(std::memory_order_acquire);
    }
    void resume() {
        if (waiting.exchange(false)) wake.release();
    }
    void cancel() {
        cancelled.store(true, std::memory_order_release);
        wake.release();
    }
    bool matches(const QString& key, QSize s, const QJsonObject& p) const {
        return effectKey == key && size == s && params == p;
    }
    void join() {
        if (thread.joinable()) thread.join();
    }
    // After done: lets the worker finish returning on its own.
    void release() {
        if (thread.joinable()) thread.detach();
    }
    ~Job() {
        cancel();
        join();
    }
};

namespace {

// A copy that shares no implicitly shared data with `value`. Every value
// stays exact, NaN and the infinities included (a JSON text round trip
// would turn them into null).
QJsonValue detachedCopy(const QJsonValue& value) {
    switch (value.type()) {
    case QJsonValue::String: {
        const QString text = value.toString();
        return QString(text.constData(), text.size());
    }
    case QJsonValue::Array: {
        QJsonArray copy;
        for (const QJsonValue& element : value.toArray()) copy.append(detachedCopy(element));
        return copy;
    }
    case QJsonValue::Object: {
        const QJsonObject object = value.toObject();
        QJsonObject copy;
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            copy.insert(QString(it.key().constData(), it.key().size()), detachedCopy(it.value()));
        }
        return copy;
    }
    default:
        return value; // null, bool, number, undefined: held by value
    }
}

// Reverses the row order of the RGBA8 `pixels` of `size`: the reference's
// flipY = true upload, done by a background trace's worker so the render
// thread copies nothing (Backend::uploadGeneratedTexture, bottomUp).
void flipRows(std::vector<std::uint8_t>& pixels, QSize size) {
    const std::size_t rowBytes = static_cast<std::size_t>(size.width()) * 4;
    if (size.height() <= 1 || pixels.size() != rowBytes * static_cast<std::size_t>(size.height())) return;
    for (int top = 0, bottom = size.height() - 1; top < bottom; ++top, --bottom) {
        std::uint8_t* const a = pixels.data() + static_cast<std::size_t>(top) * rowBytes;
        std::uint8_t* const b = pixels.data() + static_cast<std::size_t>(bottom) * rowBytes;
        std::swap_ranges(a, a + rowBytes, b);
    }
}

} // namespace

AsyncOverlays::AsyncOverlays() : m_frameGate(std::make_shared<FrameGate>()) {}

AsyncOverlays::~AsyncOverlays() {
    clear();
}

void AsyncOverlays::startJob(Job& job) {
    // The Job outlives this thread's last access to it: it joins the thread
    // before it is destroyed, or releases it after done.
    Job* const target = &job;
    // Deep copies, so no implicitly shared data crosses to the worker thread.
    QString effectKey = QString::fromUtf8(job.effectKey.toUtf8());
    QJsonObject params = detachedCopy(QJsonValue(job.params)).toObject();
    const QSize size = job.size;
    job.thread = std::thread([target, gate = m_frameGate, effectKey = std::move(effectKey), params = std::move(params), size]() mutable {
        lowerTraceThreadPriority();
        std::vector<std::uint8_t> pixels;
        bool completed = false;
        if (!target->cancelledOrWait(*gate)) {
            StrokeCanvas canvas(size.width(), size.height());
            // The reference uploads its canvas wherever updateTexture is
            // called; 337ca631 coalesces those calls per texture and
            // flushes the latest before each rendered frame. The worker
            // snapshots the canvas there, the latest state wins, and the
            // render thread uploads at most one snapshot per frame. While
            // an unconsumed snapshot is pending the copy is skipped: its
            // state still flushes this frame, and the canvas keeps tracing
            // instead of spending the trace's CPU on copies the frame
            // cannot consume.
            const auto onUpdate = [target, &canvas, &gate](const QString&) {
                if (target->cancelled.load(std::memory_order_acquire)) return;
                {
                    const std::lock_guard<std::mutex> lock(target->snapshotMutex);
                    if (target->snapshotPending) return;
                }
                const std::int64_t cpu = traceCpuNanoseconds();
                if (gate->rendering.load(std::memory_order_acquire)) {
                    return; // take it between frames, when the renderer is idle
                }
                if (target->lastSnapshotCpu >= 0 && cpu >= 0
                    && cpu - target->lastSnapshotCpu < target->kSnapshotCpuInterval) {
                    return;
                }
                std::vector<std::uint8_t> copy = canvas.unpremultipliedRgba8();
                flipRows(copy, target->size);
                target->lastSnapshotCpu = cpu;
                const std::lock_guard<std::mutex> lock(target->snapshotMutex);
                target->snapshotPending = true;
                target->snapshot = std::move(copy);
                // The copy is not the trace's own work: re-baseline the CPU
                // accounting so the next checkpoint charges only the CPU the
                // trace spends after it.
                target->rebaseCpu(*gate);
            };
            const TraceResult result = runAsyncInit(effectKey, canvas, params,
                                                    [target, &gate] { return target->cancelledOrWait(*gate); },
                                                    onUpdate);
            if (result != TraceResult::Cancelled && !target->cancelledOrWait(*gate)) {
                pixels = canvas.unpremultipliedRgba8();
                flipRows(pixels, size);
                completed = true;
            }
        }
        effectKey = QString();
        params = QJsonObject();
        target->pixels = std::move(pixels);
        target->completed = completed;
        target->done.store(true, std::memory_order_release); // the last access to *target
    });
}

void AsyncOverlays::retire(std::unique_ptr<Job> job) {
    if (!job) return;
    job->cancel();
    m_retired.push_back(std::move(job));
}

int AsyncOverlays::sync(Backend& backend, const Graph& graph, QSize size) {
    // Cancelled traces that have ended: released, not joined (Job).
    for (std::unique_ptr<Job>& job : m_retired) {
        if (job->done.load(std::memory_order_acquire)) job->release();
    }
    m_retired.erase(std::remove_if(m_retired.begin(), m_retired.end(),
                                   [](const std::unique_ptr<Job>& job) { return !job->thread.joinable(); }),
                    m_retired.end());

    int uploads = 0;
    QSet<QString> seen;
    QSet<QString> current; // async nodes whose overlay this object keeps
    for (const Pass& pass : graph.passes) {
        // reference initAsyncEffects: the first pass of each node decides.
        if (pass.effectKey.isEmpty() || pass.nodeId.isEmpty() || seen.contains(pass.nodeId)) continue;
        seen.insert(pass.nodeId);
        if (!hasAsyncInit(pass.effectKey) || size.width() <= 0 || size.height() <= 0) continue;

        QStringList textureIds;
        bool hostSupplied = false;
        for (const QString& name : asyncInitTextures(pass.effectKey)) {
            const QString texId = pass.nodeId + QLatin1Char('_') + name;
            textureIds.append(texId);
            if (backend.hostSuppliesTexture(texId)) hostSupplied = true;
        }
        // A host texture for the node's overlay takes precedence (backend.h).
        if (hostSupplied) continue;

        current.insert(pass.nodeId);
        const QJsonObject params = asyncInitParams(pass.effectKey, pass.uniforms);
        Node& node = m_nodes[pass.nodeId];
        bool uploaded = !node.textureIds.isEmpty();
        for (const QString& texId : textureIds) uploaded = uploaded && backend.hasGeneratedTexture(texId);
        const bool upToDate = uploaded && !node.placeholder && node.effectKey == pass.effectKey
            && node.size == size && node.params == params;

        // bottomUp: `pixels` holds its rows in texture order (Job::pixels).
        const auto upload = [&](const std::vector<std::uint8_t>& pixels, bool placeholder, bool bottomUp) {
            for (const QString& texId : node.textureIds) {
                if (!textureIds.contains(texId)) backend.removeGeneratedTexture(texId);
            }
            for (const QString& texId : textureIds) backend.uploadGeneratedTexture(texId, pixels, size, bottomUp);
            node.effectKey = pass.effectKey;
            node.size = size;
            node.params = params;
            node.placeholder = placeholder;
            node.textureIds = textureIds;
        };

        if (!m_background) {
            if (node.job && node.showingSnapshot) {
                // Left over from the background mode: put the last
                // non-snapshot upload back before the mode's own upload.
                node.showingSnapshot = false;
                for (const QString& texId : node.textureIds) backend.uploadGeneratedTexture(texId, node.completedPixels, node.size, true);
            }
            retire(std::move(node.job)); // left over from the background mode
            if (upToDate) continue;
            node.completedPixels = generateAsyncOverlay(pass.effectKey, size, params);
            node.showingSnapshot = false;
            upload(node.completedPixels, false, false);
            ++uploads;
            continue;
        }

        if (node.job && node.job->matches(pass.effectKey, size, params)) {
            if (!node.job->done.load(std::memory_order_acquire)) {
                // The assigned pipeline flushes the latest asyncInit update
                // before each rendered frame (337ca631): upload the trace's
                // latest snapshot, at most one upload per frame. The node's
                // recorded state stays the last non-snapshot upload, so a
                // change back to the drawn values still keeps that frame,
                // and a superseded trace restores it below.
                std::vector<std::uint8_t> latest;
                if (node.job->takeSnapshot(latest)) {
                    for (const QString& texId : textureIds) backend.uploadGeneratedTexture(texId, latest, size, true);
                    node.showingSnapshot = true;
                }
                continue; // keep the uploaded overlay: previous, placeholder or snapshot
            }
            std::unique_ptr<Job> job = std::move(node.job);
            job->release();
            if (job->completed) {
                node.completedPixels = std::move(job->pixels);
                node.showingSnapshot = false;
                upload(node.completedPixels, false, true);
                ++uploads;
                continue;
            }
            // Only a cancelled trace ends incomplete, and a node's current
            // trace is never cancelled; trace again below if it ever is.
        }
        if (node.job && node.showingSnapshot) {
            // A superseded trace showed a snapshot: put the last
            // non-snapshot upload back, which the reference's cancelled
            // trace also leaves in place until the new trace's cleared
            // canvas lands.
            node.showingSnapshot = false;
            for (const QString& texId : node.textureIds) backend.uploadGeneratedTexture(texId, node.completedPixels, node.size, true);
        }
        retire(std::move(node.job)); // superseded: its pixels are never uploaded
        if (upToDate) continue;
        // Before the first trace at this size (or of this effect) completes,
        // show a transparent overlay, the reference's cleared canvas, rather
        // than another size's texels.
        if (!uploaded || node.size != size || node.effectKey != pass.effectKey) {
            node.completedPixels.assign(static_cast<size_t>(size.width()) * static_cast<size_t>(size.height()) * 4, 0);
            node.showingSnapshot = false;
            upload(node.completedPixels, true, true);
        }
        auto job = std::make_unique<Job>();
        job->effectKey = pass.effectKey;
        job->size = size;
        job->params = params;
        startJob(*job);
        node.job = std::move(job);
    }

    for (auto it = m_nodes.begin(); it != m_nodes.end();) {
        if (current.contains(it->first)) {
            ++it;
            continue;
        }
        retire(std::move(it->second.job));
        for (const QString& texId : it->second.textureIds) backend.removeGeneratedTexture(texId);
        it = m_nodes.erase(it);
    }
    return uploads;
}

bool AsyncOverlays::pending() const {
    for (const auto& entry : m_nodes) {
        if (entry.second.job) return true;
    }
    return false;
}

void AsyncOverlays::beginRender() {
    m_frameGate->started = std::chrono::steady_clock::now();
    m_frameGate->rendering.store(true);
    m_frameGate->serial.fetch_add(1);
}

void AsyncOverlays::endRender() {
    if (m_frameGate->rendering.load()) m_frameGate->grant();
    m_frameGate->rendering.store(false);
    for (auto& entry : m_nodes) {
        if (entry.second.job) entry.second.job->resume();
    }
    for (auto& job : m_retired) job->resume();
}

void AsyncOverlays::wait() {
    const bool rendering = m_frameGate->rendering.load();
    endRender();
    for (auto& entry : m_nodes) {
        if (entry.second.job) entry.second.job->join();
    }
    if (rendering) beginRender();
}

void AsyncOverlays::clear() {
    for (auto& entry : m_nodes) {
        if (entry.second.job) entry.second.job->cancel();
    }
    m_nodes.clear();   // each Job joins its thread
    m_retired.clear();
}

QStringList AsyncOverlays::textureIds() const {
    QStringList ids;
    for (const auto& entry : m_nodes) ids.append(entry.second.textureIds);
    return ids;
}

} // namespace nm
