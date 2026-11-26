#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pilot {

struct NativeCase {
    std::string name;
    std::string levelString;
    int expectedMode = -1; // GameSession::playerMode; -1 means any mode.
    bool platformer = false;
    bool twoPlayer = false;
    bool expectSolution = true;
    std::uint32_t maxRunTicks = 3000;
    std::uint64_t maxSimTicks = 300000;
    std::uint32_t maxWallMs = 15000;
};

std::vector<NativeCase> const& nativeCases();

} // namespace pilot
