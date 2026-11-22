#pragma once

#include <Geode/binding/GJGameLevel.hpp>
#include "core/Search.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pilot {

inline constexpr std::uint32_t NativeRouteFormat = 2;
inline constexpr char NativeRoutePolicy[] = "normal-prefix/seconds-boundary/sim-matched-input-steps/native-reset-seed-v4";

struct SavedRoute {
    Route actions;
    std::uint64_t seed = 0;
    std::uint64_t ticks = 0;
    std::string fingerprint;
    // Expected player position per route tick from the verification run.
    // Memory-only: filled by the study/verification, not serialized.
    std::vector<float> pathX;
    std::vector<float> pathY;
};

std::string levelFingerprint(GJGameLevel* level);
std::optional<SavedRoute> loadRoute(GJGameLevel* level);
bool saveRoute(GJGameLevel* level, SavedRoute const& route);
void forgetRoute(GJGameLevel* level);

} // namespace pilot
