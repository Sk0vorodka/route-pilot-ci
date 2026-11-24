#pragma once

#include "core/Search.hpp"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace pilot {

// processCommands receives seconds; the 60x motion delta is internal to update.
// A full step is 1/240 s; a Click-Between-Steps half step is 1/480 s.
// isLastTick only denotes the final substep of the display update.
inline constexpr float NativeTickSeconds = 1.f / 240.f;

inline bool isLogicalPhysicsTick(float dt, bool half, bool /*last*/) {
    return std::isfinite(dt) && dt > 0.f && !half;
}

inline bool isCompatiblePhysicsTick(float dt, bool half, bool /*last*/) {
    if (!std::isfinite(dt) || dt <= 0.f) return false;
    float const target = half ? NativeTickSeconds * .5f : NativeTickSeconds;
    return std::fabs(dt - target) <= NativeTickSeconds * .001f;
}

// One route tick per physics substep (1/240 s), not per native update frame:
// an update can carry several physics substeps. A full substep is one tick;
// two half substeps make one tick. Independent of Geode for unit testing.
class SubstepAccumulator {
public:
    void reset() { half_ = 0; }

    // Whether this substep should receive the current tick's mask.
    bool shouldInject(bool half) const { return !half || half_ == 0; }

    // Advance physics time by one substep. Returns how many route ticks
    // completed (0 or 1).
    int advance(bool half) {
        // A full boundary starts a fresh tick after a mode/boundary switch.
        // Never pair a later half-step with a stale half from before it.
        if (!half) { half_ = 0; return 1; }
        half_ ^= 1;
        return half_ == 0 ? 1 : 0; // second half completes the tick
    }

private:
    int half_ = 0;
};

class RouteCursor final {
public:
    static constexpr std::uint64_t MaxTicks = 240ull * 60 * 30;

    bool prepare(Route const& route, std::uint64_t expectedTicks) {
        std::uint64_t total = 0;
        for (auto const& action : route) {
            if (!action.ticks || action.mask > 63 ||
                (action.mask & 6) == 6 || (action.mask & 48) == 48 ||
                action.ticks > MaxTicks - total) return false;
            total += action.ticks;
        }
        if (!total || total != expectedTicks) return false;
        m_route = route;
        rewind();
        return true;
    }

    void rewind() { m_index = 0; m_offset = 0; m_tick = 0; }
    std::optional<std::uint8_t> mask() const {
        if (m_index == m_route.size()) return {};
        return m_route[m_index].mask;
    }
    bool consume() {
        if (m_index == m_route.size()) return false;
        ++m_tick;
        if (++m_offset == m_route[m_index].ticks) { ++m_index; m_offset = 0; }
        return true;
    }
    std::uint64_t tick() const { return m_tick; }

private:
    Route m_route;
    std::size_t m_index = 0;
    std::uint32_t m_offset = 0;
    std::uint64_t m_tick = 0;
};

} // namespace pilot
