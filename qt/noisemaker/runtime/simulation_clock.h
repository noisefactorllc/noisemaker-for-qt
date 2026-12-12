#pragma once

#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>

namespace nm {

// The host renders in normalized loop time. Simulation runs on the default
// animation grid, even when the host presents more or fewer frames.
class SimulationClock {
public:
    static constexpr int perLoop = 600;
    static constexpr double stepSize = 1.0 / perLoop;

    struct Tick {
        std::int64_t firstStep = 0;
        std::int64_t firstFrame = 0;
        int count = 0;
        bool start = false;
        double deltaTime = 0;

        double time(int offset) const {
            const auto index = (firstStep + offset) % perLoop;
            return double(index < 0 ? index + perLoop : index) / perLoop;
        }
    };

    void markEdit() { m_edit = true; }
    void seek(double time) {
        if (m_started && usable(time)) {
            m_time = time;
            m_step = gridStep(time);
        }
    }

    Tick advance(double time) {
        if (!usable(time)) return {};
        const bool edit = std::exchange(m_edit, false);
        const bool same = time <= m_time && m_time - time <= epsilon / perLoop;
        const bool wrap = !same && time < m_time;
        const auto step = gridStep(time);
        const auto due = same ? 0 : step - m_step + (wrap ? perLoop : 0);
        if (!m_started || due < 0 || due > 30) {
            m_started = true;
            m_time = time;
            m_step = step;
            m_frames = 1;
            return {step, 0, 1, true, 0};
        }
        Tick tick{m_step + 1, m_frames, int(due), false, same ? 0 : (wrap ? 1 : 0) + (time - m_time)};
        if (!same) {
            m_time = time;
            m_step = step;
        }
        if (edit && due == 0) tick.count = 1;
        m_frames += tick.count;
        return tick;
    }

private:
    static constexpr double epsilon = 1e-6;
    static bool usable(double time) { return std::isfinite(time) && std::abs(time * perLoop) < 9007199254740991.; }
    static std::int64_t gridStep(double time) { return std::int64_t(std::floor(time * perLoop + epsilon)); }

    bool m_started = false;
    bool m_edit = false;
    double m_time = 0;
    std::int64_t m_step = 0;
    std::int64_t m_frames = 0;
};

} // namespace nm
