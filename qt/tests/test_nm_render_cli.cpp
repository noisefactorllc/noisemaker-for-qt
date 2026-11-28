// nm-render's command line: --help lists every mode and flag and exits 0;
// an unknown option, no arguments or no mode print the usage and exit 2; a
// malformed --external-texture value exits 2, and an asyncInit overlay id
// accepts a host PNG. A bad --time or --frames value exits 2 in --dsl and
// --graph mode, and fails its batch manifest item. The data root is found at
// NOISEMAKER_QT_DATA_ROOT, then in an install layout, then in the source
// tree (data_root.h); a wrong one is named.
// Qt may add its own diagnostics to standard error (for example
// "XDG_RUNTIME_DIR not set" on Linux), so stderr is searched, not matched
// from its start.
//
//   test_nm_render_cli <path to nm-render> <source data root (qt/noisemaker)>

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStringList>
#include <QTemporaryDir>

#include <cstdio>

namespace {

int g_failures = 0;

void check(bool condition, const char* description) {
    std::printf("%s: %s\n", condition ? "PASS" : "FAIL", description);
    if (!condition) ++g_failures;
}

struct Result {
    int exitCode = -1;
    QString out;
    QString err;
};

Result run(const QString& program, const QStringList& args) {
    QProcess process;
    process.start(program, args);
    Result result;
    if (!process.waitForFinished(60000) || process.exitStatus() != QProcess::NormalExit) return result;
    result.exitCode = process.exitCode();
    result.out = QString::fromUtf8(process.readAllStandardOutput());
    result.err = QString::fromUtf8(process.readAllStandardError());
    return result;
}

// Runs `program` in `workingDir` with NOISEMAKER_QT_DATA_ROOT set to
// `dataRootEnv`, or unset when that is empty.
Result runIn(const QString& program, const QStringList& args, const QString& workingDir, const QString& dataRootEnv) {
    QProcess process;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove(QStringLiteral("NOISEMAKER_QT_DATA_ROOT"));
    if (!dataRootEnv.isEmpty()) env.insert(QStringLiteral("NOISEMAKER_QT_DATA_ROOT"), dataRootEnv);
    process.setProcessEnvironment(env);
    process.setWorkingDirectory(workingDir);
    process.start(program, args);
    Result result;
    if (!process.waitForFinished(60000) || process.exitStatus() != QProcess::NormalExit) return result;
    result.exitCode = process.exitCode();
    result.out = QString::fromUtf8(process.readAllStandardOutput());
    result.err = QString::fromUtf8(process.readAllStandardError());
    return result;
}

bool copyTree(const QString& from, const QString& to) {
    QDirIterator it(from, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString source = it.next();
        const QString target = to + QLatin1Char('/') + QDir(from).relativeFilePath(source);
        if (!QDir().mkpath(QFileInfo(target).path()) || !QFile::copy(source, target)) return false;
    }
    return true;
}

// Stages <prefix>/bin/nm-render (with the DLLs beside it, for Windows) and,
// when `sourceDataRoot` is given, <prefix>/share/noisemaker-qt/noisemaker.
// Returns the staged executable, or an empty string on failure.
QString stageInstall(const QString& nmRender, const QString& prefix, const QString& sourceDataRoot) {
    const QFileInfo exe(nmRender);
    const QString bin = prefix + QStringLiteral("/bin");
    if (!QDir().mkpath(bin)) return QString();
    const QString staged = bin + QLatin1Char('/') + exe.fileName();
    if (!QFile::copy(nmRender, staged)) return QString();
    QFile::setPermissions(staged, QFile(nmRender).permissions());
    for (const QString& dll : QDir(exe.path()).entryList({QStringLiteral("*.dll")}, QDir::Files)) {
        if (!QFile::copy(exe.path() + QLatin1Char('/') + dll, bin + QLatin1Char('/') + dll)) return QString();
    }
    if (!sourceDataRoot.isEmpty()) {
        const QString data = prefix + QStringLiteral("/share/noisemaker-qt/noisemaker");
        for (const QString& dir : {QStringLiteral("effects"), QStringLiteral("shaders"), QStringLiteral("fonts"), QStringLiteral("share")}) {
            if (QDir(sourceDataRoot).exists(dir) && !copyTree(sourceDataRoot + QLatin1Char('/') + dir, data + QLatin1Char('/') + dir)) {
                return QString();
            }
        }
    }
    return staged;
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc != 3) {
        std::fprintf(stderr, "usage: test_nm_render_cli <path to nm-render> <source data root>\n");
        return 2;
    }
    const QString nmRender = QFileInfo(QString::fromLocal8Bit(argv[1])).absoluteFilePath();
    const QString sourceDataRoot = QFileInfo(QString::fromLocal8Bit(argv[2])).absoluteFilePath();
    const QStringList flags = {
        QStringLiteral("--dsl"),         QStringLiteral("--graph"),        QStringLiteral("--samples"),
        QStringLiteral("--batch-manifest"), QStringLiteral("--size"),      QStringLiteral("--out"),
        QStringLiteral("--time"),        QStringLiteral("--frames"),       QStringLiteral("--dump-tokens"),
        QStringLiteral("--dump-ast"),    QStringLiteral("--dump-validated"), QStringLiteral("--dump-graph"),
        QStringLiteral("--mesh"),        QStringLiteral("--help"),         QStringLiteral("--external-texture"),
        QStringLiteral("--audio-state"), QStringLiteral("--midi-state"),
    };

    const Result help = run(nmRender, {QStringLiteral("--help")});
    bool listsAll = help.out.startsWith(QStringLiteral("usage: nm-render"));
    for (const QString& flag : flags) {
        if (!help.out.contains(flag)) {
            std::printf("  --help does not mention %s\n", qPrintable(flag));
            listsAll = false;
        }
    }
    check(help.exitCode == 0 && listsAll && !help.err.contains(QStringLiteral("usage: nm-render")),
          "--help prints every mode and flag on standard output and exits 0");

    const Result unknown = run(nmRender, {QStringLiteral("--dsl"), QStringLiteral("x.dsl"), QStringLiteral("--bogus")});
    check(unknown.exitCode == 2 && unknown.err.contains(QStringLiteral("ERROR: unknown option --bogus"))
              && unknown.err.contains(QStringLiteral("usage: nm-render")) && unknown.out.isEmpty(),
          "an unknown option is named, the usage follows, and the exit status is 2");

    const Result none = run(nmRender, {});
    check(none.exitCode == 2 && none.err.contains(QStringLiteral("usage: nm-render")) && none.out.isEmpty(),
          "no arguments print the usage and exit 2");

    const Result noMode = run(nmRender, {QStringLiteral("--size"), QStringLiteral("8x8")});
    check(noMode.exitCode == 2 && noMode.err.contains(QStringLiteral("no mode"))
              && noMode.err.contains(QStringLiteral("usage: nm-render")),
          "options without a mode name the problem and exit 2");

    const Result missing = run(nmRender, {QStringLiteral("--dsl"), QStringLiteral("x.dsl")});
    check(missing.exitCode == 2 && missing.err.contains(QStringLiteral("--dsl, --size, and --out are required")),
          "a mode without its required options exits 2");

    const Result badTexture = run(nmRender, {QStringLiteral("--graph"), QStringLiteral("x.json"), QStringLiteral("--size"),
                                             QStringLiteral("8x8"), QStringLiteral("--out"), QStringLiteral("x.png"),
                                             QStringLiteral("--external-texture"), QStringLiteral("textTex_step_1")});
    check(badTexture.exitCode == 2
              && badTexture.err.contains(QStringLiteral("--external-texture expects <texId>=<png>")),
          "an --external-texture value without ID=PNG exits 2");

    const Result badDslTexture = run(nmRender, {QStringLiteral("--dsl"), QStringLiteral("x.dsl"), QStringLiteral("--size"),
                                                QStringLiteral("8x8"), QStringLiteral("--out"), QStringLiteral("x.png"),
                                                QStringLiteral("--external-texture"), QStringLiteral("textTex_step_1")});
    check(badDslTexture.exitCode == 2
              && badDslTexture.err.contains(QStringLiteral("--external-texture expects <texId>=<png>")),
          "--dsl also rejects an --external-texture value without ID=PNG with exit 2");

    // Data root lookup (data_root.h). Each case runs from an unrelated
    // working directory unless it says otherwise.
    {
        QTemporaryDir scratch;
        const QString program = scratch.path() + QStringLiteral("/p.dsl");
        QFile file(program);
        const bool written = file.open(QIODevice::WriteOnly)
                             && file.write("search synth\nnoise().write(o0)\nrender(o0)\n") > 0;
        file.close();
        const QString cwd = scratch.path() + QStringLiteral("/cwd");
        const bool haveCwd = QDir().mkpath(cwd);
        const QString png = scratch.path() + QStringLiteral("/out.png");
        const QStringList renderArgs = {QStringLiteral("--dsl"), program, QStringLiteral("--size"), QStringLiteral("16x16"),
                                        QStringLiteral("--out"), png};

        // NOISEMAKER_QT_DATA_ROOT overrides every other location, and a wrong
        // one names its effects directory instead of reporting unknown effects.
        const QString badRoot = scratch.path() + QStringLiteral("/no-data-root");
        const Result wrongDump = runIn(nmRender, {QStringLiteral("--dump-graph"), program}, cwd, badRoot);
        check(written && haveCwd && wrongDump.out.contains(QStringLiteral("\"ok\":false"))
                  && wrongDump.out.contains(QDir::cleanPath(badRoot + QStringLiteral("/effects"))),
              "a wrong NOISEMAKER_QT_DATA_ROOT: --dump-graph names <root>/effects");
        const Result wrongRender = runIn(nmRender, renderArgs, cwd, badRoot);
        check(wrongRender.exitCode == 1 && wrongRender.err.contains(QDir::cleanPath(badRoot + QStringLiteral("/effects"))),
              "a wrong NOISEMAKER_QT_DATA_ROOT: --dsl exits 1 naming <root>/effects");
        const Result envDump = runIn(nmRender, {QStringLiteral("--dump-graph"), program}, cwd, sourceDataRoot);
        check(envDump.out.contains(QStringLiteral("\"ok\":true")), "NOISEMAKER_QT_DATA_ROOT set to the data root: --dump-graph compiles");

        // An install layout: <prefix>/bin/nm-render finds
        // <prefix>/share/noisemaker-qt/noisemaker from any working directory.
        const QString installed = stageInstall(nmRender, scratch.path() + QStringLiteral("/prefix"), sourceDataRoot);
        const Result installedRender = runIn(installed, renderArgs, cwd, QString());
        check(!installed.isEmpty() && installedRender.exitCode == 0 && QFileInfo::exists(png),
              "an installed nm-render renders from an unrelated working directory");
        const QString bare = stageInstall(nmRender, scratch.path() + QStringLiteral("/bare"), QString());
        const Result bareRender = runIn(bare, renderArgs, cwd, QString());
        check(!bare.isEmpty() && bareRender.exitCode == 1 && bareRender.err.contains(QStringLiteral("no effect definitions")),
              "the same executable without the share/ data finds none (the install path was the one used)");

        // The source tree, run from the repository root.
        const QString repoRoot = QDir::cleanPath(sourceDataRoot + QStringLiteral("/../.."));
        const Result sourceDump = runIn(nmRender, {QStringLiteral("--dump-graph"), program}, repoRoot, QString());
        check(sourceDump.out.contains(QStringLiteral("\"ok\":true")), "the source tree's qt/noisemaker is found from the repository root");
    }

    // A host texture under an asyncInit overlay id replaces the traced
    // overlay (the parity-llvmpipe job passes the reference's own overlay).
    // With fibers alpha 1 over black the frame is the overlay itself, so the
    // output PNG equals the host PNG, rendered first by nm-render.
    {
        QTemporaryDir scratch;
        const auto writeDsl = [&](const QString& name, const QByteArray& source) {
            QFile file(scratch.path() + QLatin1Char('/') + name);
            return file.open(QIODevice::WriteOnly) && file.write(source) == source.size() ? file.fileName() : QString();
        };
        const QString solid = writeDsl(QStringLiteral("solid.dsl"), "search synth\nsolid(color: #c86432).write(o0)\nrender(o0)\n");
        const QString fibers = writeDsl(QStringLiteral("fibers.dsl"),
                                        "search filter, synth\nsolid(color: #000000).fibers(density: 1, alpha: 1).write(o0)\nrender(o0)\n");
        const QString hostPng = scratch.path() + QStringLiteral("/host.png");
        const QString outPng = scratch.path() + QStringLiteral("/out.png");
        const QStringList size = {QStringLiteral("--size"), QStringLiteral("32x32")};
        const Result host = runIn(nmRender, QStringList{QStringLiteral("--dsl"), solid, QStringLiteral("--out"), hostPng} + size,
                                  scratch.path(), sourceDataRoot);
        const Result replaced = runIn(nmRender,
                                      QStringList{QStringLiteral("--dsl"), fibers, QStringLiteral("--out"), outPng,
                                                  QStringLiteral("--external-texture"), QStringLiteral("node_1_overlayTex=") + hostPng}
                                          + size,
                                      scratch.path(), sourceDataRoot);
        QFile hostFile(hostPng);
        QFile outFile(outPng);
        const bool same = hostFile.open(QIODevice::ReadOnly) && outFile.open(QIODevice::ReadOnly)
                          && hostFile.readAll() == outFile.readAll();
        check(host.exitCode == 0 && replaced.exitCode == 0 && same,
              "--external-texture node_1_overlayTex replaces the fibers overlay with the host PNG");
        const Result absentNode = runIn(nmRender,
                                     QStringList{QStringLiteral("--dsl"), fibers, QStringLiteral("--out"), outPng,
                                                 QStringLiteral("--external-texture"), QStringLiteral("node_9_overlayTex=") + hostPng}
                                         + size,
                                     scratch.path(), sourceDataRoot);
        check(absentNode.exitCode == 1 && absentNode.err.contains(QStringLiteral("not sampled by this graph")),
              "an overlay id of a node the graph does not have exits 1");
    }

    // --time and --frames follow the export kit's rules: a number T with
    // 0 <= T < 1 and a positive integer. In --dsl and --graph mode a bad
    // value is a usage error (exit 2, no PNG, the value named). A bad batch
    // manifest item fails like one with a bad size: no PNG for it, its out
    // path named, exit 1, and the other items still render.
    {
        QTemporaryDir scratch;
        const QString program = scratch.path() + QStringLiteral("/p.dsl");
        QFile programFile(program);
        const bool programWritten = programFile.open(QIODevice::WriteOnly)
                                    && programFile.write("search synth\nnoise(seed: 3).write(o0)\nrender(o0)\n") > 0;
        programFile.close();
        const Result dump = runIn(nmRender, {QStringLiteral("--dump-graph"), program}, scratch.path(), sourceDataRoot);
        const QJsonObject envelope = QJsonDocument::fromJson(dump.out.toUtf8()).object();
        const QString graph = scratch.path() + QStringLiteral("/g.json");
        QFile graphFile(graph);
        const bool graphWritten = envelope.value(QStringLiteral("ok")).toBool() && graphFile.open(QIODevice::WriteOnly)
                                  && graphFile.write(QJsonDocument(envelope.value(QStringLiteral("out")).toObject()).toJson()) > 0;
        graphFile.close();
        check(programWritten && graphWritten, "the --time/--frames program and its exported graph are written");

        const QString png = scratch.path() + QStringLiteral("/o.png");
        const QList<QStringList> badValues = {
            {QStringLiteral("--time"), QStringLiteral("abc")},   {QStringLiteral("--time"), QStringLiteral("1.5")},
            {QStringLiteral("--time"), QStringLiteral("-0.2")},  {QStringLiteral("--time"), QStringLiteral("0,5")},
            {QStringLiteral("--time"), QStringLiteral("1")},     {QStringLiteral("--time"), QStringLiteral("nan")},
            {QStringLiteral("--frames"), QStringLiteral("0")},   {QStringLiteral("--frames"), QStringLiteral("-3")},
            {QStringLiteral("--frames"), QStringLiteral("abc")}, {QStringLiteral("--frames"), QStringLiteral("2.5")},
        };
        for (const QStringList& mode : {QStringList{QStringLiteral("--dsl"), program}, QStringList{QStringLiteral("--graph"), graph}}) {
            const QStringList base = mode + QStringList{QStringLiteral("--size"), QStringLiteral("16x16"), QStringLiteral("--out"), png};
            for (const QStringList& bad : badValues) {
                QFile::remove(png);
                const Result r = runIn(nmRender, base + bad, scratch.path(), sourceDataRoot);
                const QString named = QStringLiteral("ERROR: %1 must be ").arg(bad.at(0));
                const QString got = QStringLiteral("(got '%1')").arg(bad.at(1));
                const QByteArray description = (mode.at(0) + QLatin1Char(' ') + bad.join(QLatin1Char(' '))
                                                + QStringLiteral(" exits 2, writes no PNG and names the value"))
                                                   .toUtf8();
                check(r.exitCode == 2 && r.err.contains(named) && r.err.contains(got) && r.out.isEmpty()
                          && !QFileInfo::exists(png),
                      description.constData());
            }
            QFile::remove(png);
            const Result valid = runIn(nmRender, base + QStringList{QStringLiteral("--time"), QStringLiteral("0.25"),
                                                                    QStringLiteral("--frames"), QStringLiteral("8")},
                                       scratch.path(), sourceDataRoot);
            const QByteArray description = (mode.at(0) + QStringLiteral(" --time 0.25 --frames 8 renders and exits 0")).toUtf8();
            check(valid.exitCode == 0 && valid.out.contains(QStringLiteral("RENDERED")) && QFileInfo::exists(png),
                  description.constData());
        }

        struct Item {
            const char* out;
            const char* key;
            QJsonValue value;
        };
        const QList<Item> badItems = {
            {"frames-neg.png", "frames", -4},   {"frames-zero.png", "frames", 0},
            {"frames-frac.png", "frames", 2.5}, {"frames-string.png", "frames", QStringLiteral("8")},
            {"time-high.png", "time", 1.5},     {"time-neg.png", "time", -0.2},
            {"time-string.png", "time", QStringLiteral("0.5")},
        };
        QJsonArray manifest;
        const auto item = [&](const QString& out) {
            return QJsonObject{{QStringLiteral("graph"), graph},
                               {QStringLiteral("size"), QStringLiteral("16x16")},
                               {QStringLiteral("out"), scratch.path() + QLatin1Char('/') + out}};
        };
        for (const Item& bad : badItems) {
            QJsonObject entry = item(QString::fromLatin1(bad.out));
            entry.insert(QString::fromLatin1(bad.key), bad.value);
            manifest.append(entry);
        }
        QJsonObject timed = item(QStringLiteral("valid-timed.png"));
        timed.insert(QStringLiteral("time"), 0.25);
        timed.insert(QStringLiteral("frames"), 8);
        manifest.append(timed);
        manifest.append(item(QStringLiteral("valid-default.png")));
        const QString manifestPath = scratch.path() + QStringLiteral("/manifest.json");
        QFile manifestFile(manifestPath);
        const bool manifestWritten = manifestFile.open(QIODevice::WriteOnly)
                                     && manifestFile.write(QJsonDocument(manifest).toJson()) > 0;
        manifestFile.close();
        const Result batch = runIn(nmRender, {QStringLiteral("--batch-manifest"), manifestPath}, scratch.path(), sourceDataRoot);
        check(manifestWritten && batch.exitCode == 1, "a batch manifest with an invalid time or frames item exits 1");
        for (const Item& bad : badItems) {
            const QString out = scratch.path() + QLatin1Char('/') + QString::fromLatin1(bad.out);
            const QString named = QStringLiteral("ERROR %1: manifest item has invalid '%2'").arg(out, QString::fromLatin1(bad.key));
            const QByteArray description = (QStringLiteral("batch item ") + QString::fromLatin1(bad.out)
                                            + QStringLiteral(" writes no PNG and is named"))
                                               .toUtf8();
            check(batch.err.contains(named) && !QFileInfo::exists(out), description.constData());
        }
        for (const char* valid : {"valid-timed.png", "valid-default.png"}) {
            const QString out = scratch.path() + QLatin1Char('/') + QString::fromLatin1(valid);
            const QByteArray description = (QStringLiteral("batch item ") + QString::fromLatin1(valid)
                                            + QStringLiteral(" still renders"))
                                               .toUtf8();
            check(batch.out.contains(QStringLiteral("RENDERED ") + out) && QFileInfo::exists(out), description.constData());
        }

        // GAP-048 vendor verification: every rendered frame records the GL
        // implementation strings beside the RENDERED line, so a run log names
        // the GPU and driver that produced the graded pixels. The batch run
        // above rendered twice, so it carries two GLINFO lines, one per item.
        const int glinfoCount = batch.out.count(QLatin1String("GLINFO "));
        const QRegularExpression glinfoRe(QStringLiteral(
            "^GLINFO vendor=.+ renderer=.+ version=.+ glsl=.+$"));
        check(glinfoCount == 2, "each batch item prints one GLINFO record");
        if (glinfoCount > 0) {
            QRegularExpressionMatch glinfo;
            for (const QString& l : batch.out.split(QLatin1Char('\n'))) {
                if (l.startsWith(QLatin1String("GLINFO "))) { glinfo = glinfoRe.match(l); break; }
            }
            check(glinfo.hasMatch(), "the GLINFO record names vendor, renderer, version and GLSL");
        }

        // Recorded audio/MIDI signal fixture flags (--audio-state, --midi-state).
        const auto writeFile = [](const QString& path, const QByteArray& bytes) {
            QFile f(path);
            return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
        };
        const QString scopeDsl = scratch.path() + QStringLiteral("/scope.dsl");
        const QString badJson = scratch.path() + QStringLiteral("/bad-signal.json");
        const QString audioJson = scratch.path() + QStringLiteral("/scope.audio.json");
        QJsonArray wave;
        for (int i = 0; i < 128; ++i) wave.append(i % 2 == 0 ? 0.85 : 0.15);
        const bool wroteSignalFixtures =
            writeFile(scopeDsl, "search synth\nscope(thickness: 3).write(o0)\nrender(o0)\n")
            && writeFile(badJson, "{not json")
            && writeFile(audioJson, QJsonDocument(QJsonObject{{QStringLiteral("waveform"), wave}}).toJson());
        const QString scopeOut = scratch.path() + QStringLiteral("/scope.png");
        const Result goodAudio = runIn(
            nmRender,
            {QStringLiteral("--dsl"), scopeDsl, QStringLiteral("--size"), QStringLiteral("32x32"),
             QStringLiteral("--time"), QStringLiteral("0.25"), QStringLiteral("--frames"), QStringLiteral("2"),
             QStringLiteral("--audio-state"), audioJson, QStringLiteral("--out"), scopeOut},
            scratch.path(), sourceDataRoot);
        check(wroteSignalFixtures && goodAudio.exitCode == 0 && QFileInfo::exists(scopeOut),
              "--dsl --audio-state renders with a valid recorded audio fixture");
        const Result badAudio = runIn(
            nmRender,
            {QStringLiteral("--dsl"), scopeDsl, QStringLiteral("--size"), QStringLiteral("32x32"),
             QStringLiteral("--audio-state"), badJson, QStringLiteral("--out"),
             scratch.path() + QStringLiteral("/bad-audio.png")},
            scratch.path(), sourceDataRoot);
        check(badAudio.exitCode == 1 && badAudio.err.contains(QStringLiteral("invalid audio state fixture")),
              "malformed --audio-state fixture fails with exit 1");
    }

    std::printf("%s (%d failure%s)\n", g_failures == 0 ? "ALL PASS" : "FAILED", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
