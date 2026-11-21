#pragma once

#include <Geode/binding/GJGameLevel.hpp>
#include "core/Search.hpp"
#include <cstdint>
#include <optional>
#include <string>

namespace pilot {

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
