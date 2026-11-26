#pragma once

#include "core/Search.hpp"
#include "Level.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __func__ << ':' << __LINE__ << ": " << #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

namespace gd_sim_test {

using namespace pilot;

class GdSim final : public Simulator {
public:
    struct Saved final : Snapshot {
        explicit Saved(Level const& source) : levelCopy(source) {
            for (auto& player : levelCopy.gameStates) player.level = &levelCopy;
        }
        std::size_t retainedBytes() const noexcept override {
            return sizeof(*this) + levelCopy.gameStates.capacity() * sizeof(Player);
        }
        Level levelCopy;
    };

    explicit GdSim(std::string level) : levelString(std::move(level)) { reset(); }
    bool ready() const override { return true; }
    bool reset() override {
        level = std::make_unique<Level>(levelString);
        return true;
    }
    Observation observe() const override {
        auto const& player = level->gameStates.back();
        Observation result;
        result.alive = !player.dead;
        result.complete = level->length > 0 && player.pos.x >= level->length;
        result.progress = level->length > 0
            ? std::clamp<float>(player.pos.x / level->length * 100.0f, 0.0f, 100.0f)
            : 100.0f;
        result.x = player.pos.x;
        result.y = player.pos.y;
        result.vy = player.velocity;
        result.grounded = player.grounded;
        result.heldMask = player.button ? 1 : 0;
        switch (player.vehicle.type) {
            case VehicleType::Ship: result.mode = 1; break;
            case VehicleType::Ball: result.mode = 2; break;
            case VehicleType::Ufo: result.mode = 3; break;
            case VehicleType::Wave: result.mode = 4; break;
            default: result.mode = 0; break;
        }
        return result;
    }
    std::shared_ptr<Snapshot> capture() override { return std::make_shared<Saved>(*level); }
    bool restore(std::shared_ptr<Snapshot> const& snapshot) override {
        auto saved = std::dynamic_pointer_cast<Saved>(snapshot);
        if (!saved) return false;
        level = std::make_unique<Level>(saved->levelCopy);
        for (auto& player : level->gameStates) player.level = level.get();
        return true;
    }
    Observation step(std::uint8_t mask) override {
        level->runFrame((mask & 1) != 0);
        return observe();
    }

    std::string levelString;
    std::unique_ptr<Level> level;
};

struct Result {
    SearchStatus status;
    SearchStats stats;
    Route route;
};

inline Result runCase(std::string const& levelString) {
    GdSim sim(levelString);
    SearchSettings settings;
    settings.prefixReplay = true;
    settings.repairWarmStart = true;
    settings.maxRunTicks = 2000;
    settings.maxSimTicks = 1'000'000;
    settings.maxWallTime = std::chrono::milliseconds(5'000);
    Search search(sim, settings);
    for (int i = 0; i < 100'000 && (search.status() == SearchStatus::Running ||
         search.status() == SearchStatus::Validating); ++i) {
        search.pump(std::size_t{64});
    }
    return {search.status(), search.stats(), search.solution()};
}

struct ReplayResult {
    Observation observation;
    std::uint64_t ticks = 0;
    bool valid = false;
};

// Validate with a new simulator, independently of Search's own fresh replay.
inline ReplayResult replayRoute(std::string const& levelString, Route const& route) {
    GdSim sim(levelString);
    ReplayResult result;
    result.observation = sim.observe();
    if (route.empty()) {
        result.valid = result.observation.alive && result.observation.complete;
        return result;
    }

    for (std::size_t actionIndex = 0; actionIndex < route.size(); ++actionIndex) {
        auto const& action = route[actionIndex];
        if (action.mask > 1 || action.ticks == 0) return result;
        for (std::uint32_t tick = 0; tick < action.ticks; ++tick) {
            if (!result.observation.alive || result.observation.complete) return result;
            result.observation = sim.step(action.mask);
            ++result.ticks;
            const bool atEnd = actionIndex + 1 == route.size() && tick + 1 == action.ticks;
            if (!result.observation.alive || (result.observation.complete && !atEnd)) {
                return result;
            }
        }
    }
    result.valid = result.observation.alive && result.observation.complete;
    return result;
}

inline std::string object(int id, float x, float y, std::string const& extra = {}) {
    std::string result = "1," + std::to_string(id) +
        ",2," + std::to_string(x) + ",3," + std::to_string(y);
    if (!extra.empty()) result += ',' + extra;
    return result + ';';
}

// The distant, harmless block keeps Level's collision sections nonempty and
// supplies an end position without interfering with these short simulations.
inline std::string testLevel(std::string const& objects,
                             std::string const& settings = "kA4,0;") {
    return settings + objects + object(1, 600, -300);
}

inline bool near(double actual, double expected, double tolerance = 0.001) {
    return actual >= expected - tolerance && actual <= expected + tolerance;
}

} // namespace gd_sim_test
