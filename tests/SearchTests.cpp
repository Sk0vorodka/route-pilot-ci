#include "core/Search.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>

namespace {

using namespace pilot;
using namespace std::chrono_literals;

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __func__ << ':' << __LINE__ << ": " << #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

struct World {
    Observation observation;
    std::uint32_t tick = 0;
    std::uint8_t held = 0;
    bool decoy = false;
};

struct Toy final : Simulator {
    struct Saved final : Snapshot {
        Saved(Toy& owner, World world) : owner(owner), world(world) {
            owner.peak = std::max(owner.peak, ++owner.live);
        }
        ~Saved() override { --owner.live; }
        std::size_t retainedBytes() const noexcept override { return owner.snapshotBytes; }
        Toy& owner;
        World world;
    };

    explicit Toy(std::function<void(World&, std::uint8_t)> transition)
        : transition(std::move(transition)) {}

    bool ready() const override { return available; }
    bool reset() override {
        world = {};
        world.observation = initial;
        ++resets;
        return resetWorks;
    }
    Observation observe() const override { return world.observation; }
    std::shared_ptr<Snapshot> capture() override {
        ++captures;
        return captureWorks ? std::make_shared<Saved>(*this, world) : nullptr;
    }
    bool restore(std::shared_ptr<Snapshot> const& snapshot) override {
        ++restores;
        auto* saved = dynamic_cast<Saved const*>(snapshot.get());
        if (!restoreWorks || saved == nullptr || &saved->owner != this) {
            return false;
        }
        world = saved->world;
        return true;
    }
    Observation step(std::uint8_t mask) override {
        CHECK(mask < masks.size());
        CHECK(world.observation.alive && !world.observation.complete);
        if (stepTime != 0ms) {
            std::this_thread::sleep_for(stepTime);
        }
        ++ticks;
        ++world.tick;
        maxRouteTicks = std::max(maxRouteTicks, world.tick);
        masks[mask] = true;
        transition(world, mask);
        world.held = mask;
        if (world.observation.complete) {
            ++completions;
            if (mismatch && completions == 2) {
                // The second completing step ever is the first candidate's
                // fresh-replay finish: it fails, while every later candidate
                // validates — tests cover both rejection and recovery.
                world.observation.complete = false;
            }
        }
        return world.observation;
    }

    std::function<void(World&, std::uint8_t)> transition;
    World world;
    Observation initial;
    std::array<bool, 64> masks{};
    std::chrono::milliseconds stepTime{0};
    std::size_t snapshotBytes = sizeof(Saved);
    std::size_t live = 0, peak = 0;
    std::size_t captures = 0, restores = 0, resets = 0, ticks = 0;
    std::size_t completions = 0;
    std::uint32_t maxRouteTicks = 0;
    bool available = true;
    bool mismatch = false;
    bool resetWorks = true;
    bool captureWorks = true;
    bool restoreWorks = true;
};

bool active(SearchStatus status) {
    return status == SearchStatus::Running || status == SearchStatus::Validating;
}

SearchStatus run(Search& search, std::size_t slice = 64) {
    for (int i = 0; i != 20'000 && active(search.status()); ++i) {
        const auto before = search.stats().simulatedTicks;
        search.pump(slice);
        CHECK(search.stats().simulatedTicks - before <= slice);
        if (search.status() != SearchStatus::Solved) {
            CHECK(search.solution().empty());
        }
    }
    CHECK(!active(search.status()));
    return search.status();
}

Toy exact(std::initializer_list<std::uint8_t> input) {
    return Toy{[input = std::vector<std::uint8_t>{input}](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        obs.progress = 100.0f * static_cast<float>(world.tick) / static_cast<float>(input.size());
        obs.alive = mask == input[world.tick - 1];
        obs.complete = obs.alive && world.tick == input.size();
    }};
}

void holdReleaseAndReplay() {
    auto sim = exact({1, 1, 1, 0, 0, 1});
    SearchSettings settings;
    settings.actionTicks = {0, 4, 2, 2}; // The engine must still try a one-tick action.
    settings.maxRunTicks = 6;
    Search search(sim, settings);
    CHECK(sim.resets == 0);
    CHECK(run(search, 1) == SearchStatus::Solved);
    CHECK(search.solution() == Route{{1, 3}, {0, 2}, {1, 1}});
    CHECK(sim.resets == 2 && sim.world.tick == 6);
    CHECK(search.stats().bestProgress == 100.0f);
    CHECK(search.stats().explored > 3);
    CHECK(search.stats().simulatedTicks == sim.ticks);
    CHECK(sim.live == 0 && search.stats().liveSnapshots == 0);

    auto same = exact({1, 1, 1, 0, 0, 1});
    Search unsliced(same, settings);
    CHECK(run(unsliced) == SearchStatus::Solved);
    CHECK(unsliced.solution() == search.solution());
    CHECK(unsliced.stats().simulatedTicks == search.stats().simulatedTicks);
}

void delayedTrap() {
    bool sawTrap = false;
    bool resumedAlternative = false;
    Toy sim{[&](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        if (world.tick == 1) {
            world.decoy = mask == 0;
        }
        if (world.decoy) {
            obs.progress = 80.0f + static_cast<float>(world.tick);
            obs.alive = world.tick < 4;
            sawTrap |= !obs.alive;
        } else {
            if (world.tick > 1 && sawTrap) {
                resumedAlternative = true;
            }
            obs.progress = 12.0f + static_cast<float>(world.tick);
            obs.alive = world.tick == 1 || mask == 0;
            obs.complete = obs.alive && world.tick == 5;
        }
    }};
    SearchSettings settings;
    settings.actionTicks = {1, 2, 4};
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(sawTrap && resumedAlternative);
    CHECK(search.solution() == Route{{1, 1}, {0, 4}});
}

void fairProgressBands() {
    Toy sim{[](World& world, std::uint8_t mask) {
        if (world.tick == 1) {
            world.decoy = mask == 0;
        }
        world.observation.progress = world.decoy ? 99.0f : 20.0f;
        world.observation.complete = world.tick == 2 && !world.decoy && mask == 0;
    }};
    SearchSettings settings;
    settings.actionTicks = {1};
    settings.maxSimTicks = 12;
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(search.solution() == Route{{1, 1}, {0, 1}});
    CHECK(search.stats().bestProgress == 99.0f);
}

void controls() {
    for (const auto settingsPair : {std::pair{false, false}, std::pair{false, true},
                                    std::pair{true, false}, std::pair{true, true}}) {
        const auto [platformer, twoPlayer] = settingsPair;
        Toy sim{[](World& world, std::uint8_t) { world.observation.alive = false; }};
        sim.initial.dual = true; // Shared dual must still use a single input set.
        SearchSettings settings;
        settings.platformer = platformer;
        settings.twoPlayer = twoPlayer;
        Search search(sim, settings);
        CHECK(run(search) == SearchStatus::Exhausted);
        for (std::size_t mask = 0; mask != sim.masks.size(); ++mask) {
            const auto p1 = mask & 7;
            const auto p2 = mask >> 3;
            CHECK(sim.masks[mask] == (p1 <= (platformer ? 5u : 1u) &&
                  (twoPlayer ? p2 <= (platformer ? 5u : 1u) : p2 == 0)));
        }
    }

    auto classic = exact({9, 8, 1});
    SearchSettings settings;
    settings.twoPlayer = true;
    Search classicSearch(classic, settings);
    CHECK(run(classicSearch) == SearchStatus::Solved);
    CHECK(classicSearch.solution() == Route{{9, 1}, {8, 1}, {1, 1}});

    auto platformer = exact({43, 20});
    settings.platformer = true;
    Search platformerSearch(platformer, settings);
    CHECK(run(platformerSearch) == SearchStatus::Solved);
    CHECK(platformerSearch.solution() == Route{{43, 1}, {20, 1}});
}

void snapshotAndMemoryBounds() {
    Toy sim{[](World& world, std::uint8_t mask) {
        world.observation.alive = mask == 1;
        world.observation.complete = world.observation.alive && world.tick == 2'048;
    }};
    SearchSettings settings;
    settings.actionTicks = {1};
    settings.maxSnapshots = 2;
    settings.maxMemoryBytes = 256 * 1024;
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(search.solution() == Route{{1, 2'048}});
    CHECK(sim.peak <= settings.maxSnapshots && sim.peak == search.stats().peakSnapshots);
    CHECK(sim.captures > 2'000 && sim.live == 0);
    CHECK(search.stats().peakMemoryBytes <= settings.maxMemoryBytes);
    CHECK(search.stats().memoryBytes == search.solution().capacity() * sizeof(Action));

    auto expensive = exact({1, 1});
    expensive.snapshotBytes = settings.maxMemoryBytes;
    Search memoryLimited(expensive, settings);
    CHECK(run(memoryLimited) == SearchStatus::BudgetExceeded);
    CHECK(expensive.captures == 1 && expensive.live == 0 && expensive.ticks == 0);
    CHECK(memoryLimited.stats().memoryBytes == 0);

    Toy branching{[](World&, std::uint8_t) {}};
    settings.maxRunTicks = 5;
    settings.actionTicks = {1, 2, 4};
    Search bounded(branching, settings);
    CHECK(run(bounded) == SearchStatus::BudgetExceeded);
    CHECK(branching.peak == 2 && branching.live == 0);
    CHECK(branching.maxRouteTicks == 5);
}

void snapshotLimitReportsPruning() {
    // With maxSnapshots == 1 the first explored mask can never be retained:
    // the active root still holds the only slot. Losing the winning branch
    // must be reported as a limit, not exhaustion; losing only the dead decoy
    // must still solve.
    const auto branchOutcome = [](std::uint8_t winningMask) {
        return [winningMask](World& world, std::uint8_t mask) {
            auto& obs = world.observation;
            if (world.tick == 1) {
                world.decoy = mask != winningMask;
                obs.progress = world.decoy ? 20.0f : 10.0f;
            } else {
                obs.alive = !world.decoy && mask != winningMask;
                obs.complete = obs.alive && world.tick == 2;
            }
        };
    };
    SearchSettings settings;
    settings.actionTicks = {1};
    settings.beamWidth = 4;
    settings.progressBuckets = 1;
    settings.maxSnapshots = 1;

    // Mask 0 is explored first, so with winningMask 0 the winner is the branch
    // that gets rejected and the search loses its only live route.
    Toy lostWinner{branchOutcome(0)};
    Search lostWinnerSearch(lostWinner, settings);
    CHECK(run(lostWinnerSearch, 1) == SearchStatus::BudgetExceeded);
    CHECK(lostWinner.peak == 1 && lostWinner.live == 0);
    CHECK(lostWinnerSearch.stats().memoryBytes == 0);

    // With winningMask 1 only the decoy is rejected; the winner still solves.
    Toy keptWinner{branchOutcome(1)};
    Search keptWinnerSearch(keptWinner, settings);
    CHECK(run(keptWinnerSearch, 1) == SearchStatus::Solved);
    CHECK(keptWinnerSearch.solution() == Route{{1, 1}, {0, 1}});
    CHECK(keptWinner.peak == 1 && keptWinner.live == 0);

    // Room for both snapshots: neither branch is ever rejected.
    settings.maxSnapshots = 2;
    Toy enoughSim{branchOutcome(0)};
    Search enough(enoughSim, settings);
    CHECK(run(enough, 1) == SearchStatus::Solved);
    CHECK(enough.solution() == Route{{0, 1}, {1, 1}});
    CHECK(enoughSim.peak == 2 && enoughSim.live == 0);
}

void memoryBudgetDuringSetup() {
    auto sim = exact({1, 0});
    SearchSettings settings;
    settings.maxMemoryBytes = 0;
    Search search(sim, settings);
    CHECK(search.status() == SearchStatus::BudgetExceeded);
    CHECK(search.pump(1u) == SearchStatus::BudgetExceeded);
    CHECK(search.stats().memoryBytes == 0 && search.stats().peakMemoryBytes == 0);
    CHECK(sim.resets == 0 && sim.captures == 0);

    // Fail later in setup too, after allocating the duration table.
    settings.maxMemoryBytes = 1024;
    settings.progressBuckets = 1024;
    Search partialSetup(sim, settings);
    CHECK(partialSetup.status() == SearchStatus::BudgetExceeded);
    CHECK(partialSetup.stats().peakMemoryBytes > 0 && partialSetup.stats().memoryBytes == 0);
}

void cancellationAndBudgets() {
    auto sim = exact({1, 1, 1, 1});
    Search search(sim);
    sim.available = false;
    CHECK(search.pump(1ms) == SearchStatus::Running);
    CHECK(sim.resets == 0);
    sim.available = true;
    CHECK(search.pump(0ms) == SearchStatus::Running);
    CHECK(search.pump(0u) == SearchStatus::Running);
    CHECK(sim.resets == 0);
    CHECK(search.pump(1u) == SearchStatus::Running);
    CHECK(sim.ticks == 1 && sim.live > 0);
    search.cancel();
    CHECK(search.pump(100u) == SearchStatus::Cancelled);
    CHECK(sim.ticks == 1 && sim.live == 0 && search.stats().memoryBytes == 0);

    auto tickSim = exact({1, 1});
    SearchSettings settings;
    settings.maxSimTicks = 4; // Finds a candidate, but cannot afford its replay.
    Search tickLimited(tickSim, settings);
    CHECK(run(tickLimited, 1) == SearchStatus::BudgetExceeded);
    CHECK(tickSim.ticks == 3 && tickSim.resets == 1);

    settings.maxSimTicks = 5;
    auto fits = exact({1, 1});
    Search exactlyEnough(fits, settings);
    CHECK(run(exactlyEnough, 1) == SearchStatus::Solved);
    CHECK(fits.ticks == 5 && fits.resets == 2);

    Toy slow{[](World& world, std::uint8_t) { world.observation.progress = 100.0f; }};
    settings.maxSimTicks = 100;
    settings.maxWallTime = 500ms;
    Search timeSliced(slow, settings);
    CHECK(timeSliced.pump(1u) == SearchStatus::Running);
    slow.stepTime = 8ms;
    const auto before = slow.ticks;
    CHECK(timeSliced.pump(2ms) == SearchStatus::Running);
    CHECK(slow.ticks <= before + 1);
    CHECK(timeSliced.solution().empty());

    Toy slower{[](World&, std::uint8_t) {}};
    settings.maxWallTime = 1ms;
    slower.stepTime = 8ms;
    Search timeLimited(slower, settings);
    CHECK(timeLimited.pump(100ms) == SearchStatus::BudgetExceeded);
    CHECK(slower.ticks <= 1 && slower.live == 0);
}

void validationAndFailures() {
    // Every completing candidate fails its fresh replay: the frontier drains
    // and the search reports exhaustion instead of a fatal validation error.
    auto sim = exact({1, 0});
    sim.mismatch = true;
    Search search(sim);
    bool sawValidation = false;
    bool sawRecovery = false;
    for (int i = 0; active(search.status()) && i != 100; ++i) {
        search.pump(1u);
        sawValidation |= search.status() == SearchStatus::Validating;
        sawRecovery |= sawValidation && search.status() == SearchStatus::Running;
        CHECK(search.solution().empty());
    }
    CHECK(sawValidation && sawRecovery);
    CHECK(search.status() == SearchStatus::Exhausted);
    CHECK(sim.resets == 2 && sim.world.tick == 2 && sim.live == 0);
    CHECK(search.stats().memoryBytes == 0);

    auto captureFailure = exact({1, 0});
    Search failedCapture(captureFailure);
    CHECK(failedCapture.pump(2u) == SearchStatus::Running);
    captureFailure.captureWorks = false;
    CHECK(run(failedCapture) == SearchStatus::SimulatorError);
    CHECK(captureFailure.live == 0);

    auto restoreFailure = exact({1, 0});
    restoreFailure.restoreWorks = false;
    Search failedRestore(restoreFailure);
    CHECK(run(failedRestore) == SearchStatus::SimulatorError);
    CHECK(restoreFailure.live == 0 && restoreFailure.ticks == 0);

    Toy alreadyComplete{[](World&, std::uint8_t) { CHECK(false); }};
    alreadyComplete.initial.complete = true;
    alreadyComplete.initial.progress = std::numeric_limits<float>::quiet_NaN();
    Search emptyRoute(alreadyComplete);
    CHECK(run(emptyRoute) == SearchStatus::Solved);
    CHECK(emptyRoute.solution().empty() && alreadyComplete.resets == 2);
    CHECK(emptyRoute.stats().bestProgress == 0.0f);
}

void rejectedCandidateKeepsSearching() {
    // The first candidate reaching 100% fails its fresh replay; the search
    // must drop it and continue until a later candidate validates.
    Toy twoRoutes{[](World& world, std::uint8_t) {
        auto& obs = world.observation;
        obs.alive = true;
        obs.progress = 50.0f * static_cast<float>(world.tick);
        obs.complete = world.tick == 2;
    }};
    twoRoutes.mismatch = true;
    Search search(twoRoutes);
    bool sawValidation = false;
    bool sawRecovery = false;
    for (int i = 0; active(search.status()) && i != 100; ++i) {
        search.pump(1u);
        sawValidation |= search.status() == SearchStatus::Validating;
        sawRecovery |= sawValidation && search.status() == SearchStatus::Running;
        if (search.status() != SearchStatus::Solved) {
            CHECK(search.solution().empty());
        }
    }
    CHECK(search.status() == SearchStatus::Solved);
    CHECK(sawValidation && sawRecovery);
    CHECK(search.solution() == Route{{0, 2}});
    CHECK(twoRoutes.resets == 3 && twoRoutes.world.tick == 2 && twoRoutes.live == 0);
    CHECK(search.stats().bestProgress == 100.0f);
}

} // namespace

int main() {
    holdReleaseAndReplay();
    delayedTrap();
    fairProgressBands();
    controls();
    snapshotAndMemoryBounds();
    memoryBudgetDuringSetup();
    snapshotLimitReportsPruning();
    cancellationAndBudgets();
    validationAndFailures();
    rejectedCandidateKeepsSearching();
    std::cout << "All Route Pilot search tests passed\n";
}
