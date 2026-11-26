#include "core/Search.hpp"
#include "Level.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>

namespace {
using namespace pilot;

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __func__ << ':' << __LINE__ << ": " << #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

class GdSim final : public Simulator {
public:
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
    std::shared_ptr<Snapshot> capture() override { return {}; }
    bool restore(std::shared_ptr<Snapshot> const&) override { return false; }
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

Result runCase(std::string const& levelString) {
    GdSim sim(levelString);
    SearchSettings settings;
    settings.prefixReplay = true;
    settings.repairWarmStart = true;
    settings.maxRunTicks = 2000;
    settings.maxSimTicks = 1'000'000;
    settings.maxWallTime = std::chrono::milliseconds(30'000);
    Search search(sim, settings);
    for (int i = 0; i < 100'000 && (search.status() == SearchStatus::Running ||
         search.status() == SearchStatus::Validating); ++i) {
        search.pump(std::size_t{64});
    }
    return {search.status(), search.stats(), search.solution()};
}
}

int main() {
    const std::string settings = "kA4,0;";
    auto wall = runCase(settings + "1,1,2,225,3,15;1,1,2,225,3,45;1,1,2,600,3,15;");
    CHECK(wall.status == SearchStatus::Solved);
    CHECK(wall.stats.bestProgress == 100.0f);
    CHECK(wall.stats.explored <= 32);
    CHECK(!wall.route.empty());
    std::cout << "Physical two-block wall: explored " << wall.stats.explored
              << ", ticks " << wall.stats.simulatedTicks << '\n';

    auto spikes = runCase(settings + "1,8,2,255,3,15;1,8,2,285,3,15;1,8,2,315,3,15;1,1,2,700,3,15;");
    CHECK(spikes.status == SearchStatus::Solved);
    CHECK(spikes.stats.bestProgress == 100.0f);
    CHECK(spikes.stats.explored <= 256);
    CHECK(!spikes.route.empty());
    std::cout << "Physical three-spike course: explored " << spikes.stats.explored
              << ", ticks " << spikes.stats.simulatedTicks << '\n';

    auto ship = runCase("kA2,1,kA4,0;1,8,2,300,3,15;1,8,2,450,3,285;1,8,2,600,3,15;1,8,2,750,3,285;1,1,2,900,3,15;");
    CHECK(ship.status == SearchStatus::Solved);
    CHECK(ship.stats.bestProgress == 100.0f);
    CHECK(ship.stats.explored <= 32);
    CHECK(!ship.route.empty());
    std::cout << "Physical straight-fly corridor: explored " << ship.stats.explored
              << ", ticks " << ship.stats.simulatedTicks << '\n';
    std::cout << "All Route Pilot gd-sim search tests passed\n";
}
