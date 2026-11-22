#pragma once

#include <Geode/binding/GJGameLevel.hpp>
#include "core/Search.hpp"
#include <cstdint>
#include <optional>
#include <string>

namespace pilot {

inline constexpr std::uint32_t NativeRouteFormat = 2;
inline constexpr char NativeRoutePolicy[] = "normal-prefix/seconds-boundary/sim-matched-input-steps/native-reset-seed-v4";

struct SavedRoute {
    Route actions;
    std::uint64_t seed = 0;
    std::uint64_t ticks = 0;
    std::string fingerprint;
};

std::string levelFingerprint(GJGameLevel* level);
std::optional<SavedRoute> loadRoute(GJGameLevel* level);
bool saveRoute(GJGameLevel* level, SavedRoute const& route);
void forgetRoute(GJGameLevel* level);

} // namespace pilot
