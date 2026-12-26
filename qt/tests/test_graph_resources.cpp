#include "../noisemaker/runtime/audio_state.h"
#include "../noisemaker/runtime/graph_resources.h"
#include "../noisemaker/runtime/surface.h"

#include <cstdio>

namespace {
int failures = 0;
void check(bool ok, const char* message) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", message);
    if (!ok) ++failures;
}
}

int main() {
    nm::AudioState audio;
    const nm::AudioDevice device{QStringLiteral("mic"), QStringLiteral("Interface"), 2, true};
    const auto inventory = QStringLiteral("deviceInventory");
    audio.setDeviceInventory({});
    check(audio.snapshot().value(inventory).isObject(), "an empty inventory is still supplied");
    audio.setDeviceInventory({device});
    audio.clearDeviceInventory();
    check(!audio.snapshot().contains(inventory), "clearing removes the device inventory");
    audio.setDeviceInventory({device});
    check(audio.snapshot().value(inventory).toObject().value(QStringLiteral("Interface")) == device.id,
          "a later inventory is accepted");

    nm::Graph before;
    before.textures.insert(QStringLiteral("old"), nm::TextureSpec{});
    before.textures.insert(QStringLiteral("shared"), nm::TextureSpec{});
    nm::Pass pass;
    pass.effectKey = QStringLiteral("retired");
    pass.inputs.insert(QStringLiteral("feedback"), QStringLiteral("global_trail"));
    pass.outputs.insert(QStringLiteral("out"), QStringLiteral("global_trail"));
    before.passes.append(pass);
    nm::Pass common;
    common.effectKey = QStringLiteral("keep");
    before.passes.append(common);
    nm::Graph after;
    after.textures.insert(QStringLiteral("new"), nm::TextureSpec{});
    after.textures.insert(QStringLiteral("shared"), nm::TextureSpec{});
    after.passes.append(common);
    const auto key = [](const nm::Pass& p) { return QStringLiteral("2.x|") + p.effectKey; };
    const auto accepted = nm::detail::graphResources(before, key);
    const auto candidate = nm::detail::graphResources(after, key);
    check(accepted.differsFrom(candidate) && !accepted.differsFrom(accepted),
          "ownership changes trigger a swap even for anonymous graphs");
    check(accepted.surfaces.contains(QStringLiteral("global_trail#a"))
              && accepted.surfaces.contains(QStringLiteral("global_trail#b")),
          "a feedback graph owns both physical sides");
    check(candidate.surfaces.contains(QStringLiteral("global_o0"))
              && !candidate.surfaces.contains(QStringLiteral("global_trail#a")),
          "a swap retains base surfaces and drops obsolete feedback");

    QHash<QString, int> programs{{key(pass), 1}, {key(common), 2}, {QStringLiteral("2.x|aborted"), 3}};
    QVector<int> freed;
    const auto release = [&](int handle) { freed.append(handle); };
    nm::detail::retainPrograms(programs, accepted.programs, release);
    check(freed == QVector<int>{3} && programs.size() == 2, "rollback drops only the rejected shader");
    nm::detail::retainPrograms(programs, candidate.programs, release);
    check(freed == QVector<int>{3, 1} && programs.value(key(common)) == 2,
          "successful swap frees the retired program and retains shared shaders");
    QSet<QString> retired;
    accepted.releaseReplacedSurfaces(candidate, [&](const QString& id) { retired.insert(id); });
    check(retired == QSet<QString>{QStringLiteral("old"), QStringLiteral("global_trail#a"),
                                   QStringLiteral("global_trail#b")},
          "swap releases only the previous graph's unused textures");
    candidate.releaseReplacedSurfaces(candidate, [&](const QString&) { check(false, "repeated frame double release"); });
    const auto output = QStringLiteral("global_o0");
    const auto scratch = QStringLiteral("intermediate");
    QHash<QString, nm::GpuSurface> textures;
    textures.insert(output, nm::GpuSurface{11, 12, 4, 4, QStringLiteral("rgba8")});
    nm::detail::SurfaceSwap swap;
    QSet<unsigned int> deleted;
    const auto destroy = [&](const nm::GpuSurface& surface) { deleted.insert(surface.texture); };
    swap.begin(textures);
    check(swap.protects(output, textures[output]), "the accepted texture survives candidate allocation");
    textures[output].texture = 21;
    textures[scratch].texture = 31;
    check(!swap.protects(output, textures[output]), "an intermediate replacement is not the accepted texture");
    swap.finish(textures, false, destroy);
    check(textures.size() == 1 && textures[output].texture == 11 && deleted == QSet<unsigned int>{21, 31},
          "failed swap restores the accepted output and frees only candidate records");
    deleted.clear();
    swap.begin(textures);
    textures[output].texture = 41;
    swap.finish(textures, true, destroy);
    check(textures[output].texture == 41 && deleted == QSet<unsigned int>{11} && !swap.protects(output, textures[output]),
          "successful reshape frees the old texture once and keeps its replacement");
    return failures ? 1 : 0;
}
